#include "lyrics.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <utility>

using namespace winrt;
using namespace winrt::Windows::Data::Json;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Web::Http;
namespace fs = std::filesystem;

namespace {

constexpr wchar_t kApi[] = L"https://lrclib.net/api";
constexpr wchar_t kUserAgent[] = L"LyricsOverlay/0.1";
constexpr double kDurationTolerance = 3.0;           // seconds
constexpr auto kHttpTimeout = std::chrono::seconds(10);
constexpr auto kMissRetryAfter = std::chrono::hours(72);

std::wstring Trim(std::wstring s) {
    auto space = [](wchar_t c) { return std::iswspace(c) != 0; };
    while (!s.empty() && space(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && space(s[i])) ++i;
    return s.substr(i);
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// "Song - Acoustic Version" -> "Song", "Song (Remastered 2011)" -> "Song".
std::wstring StripTitleSuffix(std::wstring t) {
    if (auto p = t.find(L" - "); p != std::wstring::npos && p > 0) t = t.substr(0, p);
    for (;;) {
        t = Trim(t);
        if (t.empty()) break;
        wchar_t open = t.back() == L')' ? L'(' : t.back() == L']' ? L'[' : 0;
        if (!open) break;
        auto p = t.rfind(open);
        if (p == std::wstring::npos || p == 0) break;
        t = t.substr(0, p);
    }
    return t;
}

// "A, B" -> "A".
std::wstring FirstArtist(std::wstring const& a) {
    auto p = a.find(L", ");
    return p == std::wstring::npos ? a : a.substr(0, p);
}

std::wstring Escape(std::wstring const& s) {
    return std::wstring{Uri::EscapeComponent(s)};
}

struct HttpResult {
    bool ok = false;  // the request completed (any status code)
    int status = 0;
    hstring body;
};

HttpResult HttpGet(std::wstring const& url) {
    HttpResult r;
    try {
        HttpClient client;
        client.DefaultRequestHeaders().UserAgent().ParseAdd(kUserAgent);
        auto op = client.GetAsync(Uri{url});
        if (op.wait_for(kHttpTimeout) != AsyncStatus::Completed) {
            op.Cancel();
            return r;
        }
        auto resp = op.GetResults();
        r.status = static_cast<int>(resp.StatusCode());
        if (r.status == 200) r.body = resp.Content().ReadAsStringAsync().get();
        r.ok = true;
    } catch (hresult_error const&) {
        // Offline, DNS failure, TLS failure: reported as !ok.
    }
    return r;
}

std::optional<std::wstring> SyncedLyricsOf(JsonObject const& o) {
    auto v = o.TryLookup(L"syncedLyrics");
    if (!v || v.ValueType() != JsonValueType::String) return std::nullopt;
    std::wstring s{v.GetString()};
    if (Trim(s).empty()) return std::nullopt;
    return s;
}

double DurationOf(JsonObject const& o) {
    auto v = o.TryLookup(L"duration");
    return v && v.ValueType() == JsonValueType::Number ? v.GetNumber() : 0.0;
}

// Outcome of one LRCLIB request.
struct Lookup {
    bool failed = false;  // network/server problem, as opposed to "not there"
    std::optional<std::wstring> lrc;
};

Lookup GetExact(TrackInfo const& t) {
    Lookup out;
    std::wstring url = std::wstring(kApi) + L"/get?artist_name=" + Escape(t.artist) +
                       L"&track_name=" + Escape(t.title) + L"&album_name=" +
                       Escape(t.album) + L"&duration=" +
                       std::to_wstring(std::lround(t.duration));
    auto r = HttpGet(url);
    if (!r.ok || (r.status != 200 && r.status != 404)) {
        out.failed = true;
        return out;
    }
    if (r.status == 404) return out;
    JsonObject o{nullptr};
    if (JsonObject::TryParse(r.body, o)) out.lrc = SyncedLyricsOf(o);
    return out;
}

// Searches by title and artist and keeps the synced result whose length is
// closest to the track's, which is what separates versions of the same song.
Lookup Search(std::wstring const& title, std::wstring const& artist, double duration) {
    Lookup out;
    std::wstring url = std::wstring(kApi) + L"/search?track_name=" + Escape(title) +
                       L"&artist_name=" + Escape(artist);
    auto r = HttpGet(url);
    if (!r.ok || r.status != 200) {
        out.failed = true;
        return out;
    }
    JsonArray arr{nullptr};
    if (!JsonArray::TryParse(r.body, arr)) return out;
    double best = kDurationTolerance;
    for (uint32_t i = 0; i < arr.Size(); ++i) {
        auto v = arr.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto o = v.GetObject();
        auto lrc = SyncedLyricsOf(o);
        if (!lrc) continue;
        double diff = std::fabs(DurationOf(o) - duration);
        if (diff <= best) {
            best = diff;
            out.lrc = std::move(lrc);
        }
    }
    return out;
}

std::wstring CacheKey(TrackInfo const& t) {
    std::string key = to_string(Lower(t.artist) + L"|" + Lower(t.title) + L"|" +
                                Lower(t.album) + L"|" +
                                std::to_wstring(std::lround(t.duration)));
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ull;
    }
    wchar_t buf[17];
    swprintf(buf, 17, L"%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::optional<std::wstring> ReadUtf8File(fs::path const& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return std::wstring{to_hstring(bytes)};
}

void WriteUtf8File(fs::path const& p, std::wstring const& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    std::string bytes = to_string(text);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool ParseTimeTag(std::wstring const& tag, double& seconds) {
    // mm:ss, mm:ss.xx or mm:ss:xx
    if (tag.empty() || !std::iswdigit(tag[0])) return false;
    auto colon = tag.find(L':');
    if (colon == std::wstring::npos || colon + 1 >= tag.size()) return false;
    if (!std::iswdigit(tag[colon + 1])) return false;
    std::wstring rest = tag.substr(colon + 1);
    std::replace(rest.begin(), rest.end(), L':', L'.');
    wchar_t* end = nullptr;
    long minutes = std::wcstol(tag.c_str(), &end, 10);
    if (end != tag.c_str() + colon) return false;
    double secs = std::wcstod(rest.c_str(), &end);
    if (*end != 0) return false;
    seconds = minutes * 60.0 + secs;
    return true;
}

}  // namespace

std::vector<LyricLine> ParseLrc(std::wstring const& lrc) {
    std::vector<LyricLine> lines;
    std::wistringstream in(lrc);
    std::wstring row;
    while (std::getline(in, row)) {
        std::vector<double> times;
        size_t pos = 0;
        while (pos < row.size() && row[pos] == L'[') {
            auto close = row.find(L']', pos);
            if (close == std::wstring::npos) break;
            double t;
            if (!ParseTimeTag(row.substr(pos + 1, close - pos - 1), t)) break;
            times.push_back(t);
            pos = close + 1;
        }
        if (times.empty()) continue;  // metadata such as [ar:...] or junk
        std::wstring text = Trim(row.substr(pos));
        for (double t : times) lines.push_back({t, text});
    }
    std::stable_sort(lines.begin(), lines.end(),
                     [](LyricLine const& a, LyricLine const& b) { return a.time < b.time; });
    return lines;
}

Lyrics GetLyrics(TrackInfo const& track, std::wstring const& cacheDir) {
    Lyrics out;
    std::error_code ec;
    fs::create_directories(cacheDir, ec);
    fs::path base = fs::path(cacheDir) / CacheKey(track);
    fs::path hitFile = base;
    hitFile += L".lrc";
    fs::path missFile = base;
    missFile += L".miss";

    if (auto cached = ReadUtf8File(hitFile)) {
        out.lines = ParseLrc(*cached);
        out.found = !out.lines.empty();
        out.source = "cache";
        if (out.found) return out;
    }
    if (fs::exists(missFile, ec)) {
        auto age = fs::file_time_type::clock::now() - fs::last_write_time(missFile, ec);
        if (!ec && age < kMissRetryAfter) {
            out.source = "cache (known miss)";
            return out;
        }
    }

    bool anyFailure = false;
    std::optional<std::wstring> lrc;
    std::string source;

    auto exact = GetExact(track);
    anyFailure |= exact.failed;
    if (exact.lrc) {
        lrc = std::move(exact.lrc);
        source = "LRCLIB exact match";
    }

    if (!lrc) {
        // Progressively looser title/artist spellings; duration guards each one.
        std::vector<std::pair<std::wstring, std::wstring>> tries;
        auto add = [&](std::wstring title, std::wstring artist) {
            auto pair = std::make_pair(std::move(title), std::move(artist));
            if (pair.first.empty() || pair.second.empty()) return;
            if (std::find(tries.begin(), tries.end(), pair) == tries.end())
                tries.push_back(std::move(pair));
        };
        std::wstring shortTitle = StripTitleSuffix(track.title);
        std::wstring firstArtist = FirstArtist(track.artist);
        add(track.title, track.artist);
        add(shortTitle, track.artist);
        add(track.title, firstArtist);
        add(shortTitle, firstArtist);

        for (auto const& [title, artist] : tries) {
            auto found = Search(title, artist, track.duration);
            anyFailure |= found.failed;
            if (found.lrc) {
                lrc = std::move(found.lrc);
                source = "LRCLIB search (" + to_string(artist + L" - " + title) + ")";
                break;
            }
        }
    }

    if (lrc) {
        out.lines = ParseLrc(*lrc);
        out.found = !out.lines.empty();
    }
    if (out.found) {
        out.source = source;
        WriteUtf8File(hitFile, *lrc);
        fs::remove(missFile, ec);
    } else if (anyFailure) {
        out.source = "network error";  // not cached, so it is retried next play
    } else {
        out.source = "not on LRCLIB";
        WriteUtf8File(missFile, L"");
    }
    return out;
}
