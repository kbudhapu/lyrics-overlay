// Track watcher: follows the Spotify desktop app through the Windows media
// session and logs every track, playback and position report it publishes.
//
// For each new position report it also logs how far that report was from
// where our own clock (last report + elapsed time) said playback should be.
// That number is the sync accuracy the lyrics overlay will inherit.
//
// Usage: track_watcher.exe [seconds]   (no argument = run until Ctrl+C)

#define NOMINMAX
#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <mutex>
#include <string>
#include <utility>

using namespace winrt;
using namespace winrt::Windows::Media::Control;

using Session = GlobalSystemMediaTransportControlsSession;
using Manager = GlobalSystemMediaTransportControlsSessionManager;
using Status = GlobalSystemMediaTransportControlsSessionPlaybackStatus;
using TimeSpan = winrt::Windows::Foundation::TimeSpan;
using DateTime = winrt::Windows::Foundation::DateTime;

namespace {

// The last position Spotify reported, and when it reported it.
struct Anchor {
    bool valid = false;    // a timeline has been published for this track
    bool playing = false;
    std::string track;     // "artist - title"
    TimeSpan pos{};
    DateTime at{};
};

std::mutex g_logMu;
FILE* g_log = nullptr;

std::mutex g_mu;  // guards everything below
Manager g_mgr{nullptr};
Session g_session{nullptr};
Session::MediaPropertiesChanged_revoker g_revMedia;
Session::PlaybackInfoChanged_revoker g_revPlayback;
Session::TimelinePropertiesChanged_revoker g_revTimeline;
Anchor g_anchor;

void Log(const char* fmt, ...) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[2048];
    int n = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d  ", t.wHour, t.wMinute,
                     t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);

    std::lock_guard lock(g_logMu);
    puts(line);
    fflush(stdout);
    if (g_log) {
        fputs(line, g_log);
        fputc('\n', g_log);
        fflush(g_log);
    }
}

double Sec(TimeSpan d) { return std::chrono::duration<double>(d).count(); }

const char* StatusName(Status s) {
    switch (s) {
    case Status::Playing: return "playing";
    case Status::Paused:  return "paused";
    case Status::Stopped: return "stopped";
    case Status::Changing: return "changing";
    case Status::Opened:  return "opened";
    default:              return "closed";
    }
}

// Reads the session's current state, logs it, and re-anchors the clock.
void Snapshot(const char* why) {
    std::lock_guard lock(g_mu);
    if (!g_session) return;
    try {
        auto props = g_session.TryGetMediaPropertiesAsync().get();
        auto tl = g_session.GetTimelineProperties();
        auto info = g_session.GetPlaybackInfo();
        auto now = winrt::clock::now();
        if (!props || !tl || !info) return;

        Anchor a;
        a.track = to_string(props.Artist()) + " - " + to_string(props.Title());
        a.playing = info.PlaybackStatus() == Status::Playing;
        a.pos = tl.Position();
        a.at = tl.LastUpdatedTime();
        a.valid = tl.EndTime().count() > 0;
        const char* status = StatusName(info.PlaybackStatus());

        if (a.track != g_anchor.track) {
            Log("TRACK    %s | album: %s | length %.3fs", a.track.c_str(),
                to_string(props.AlbumTitle()).c_str(), Sec(tl.EndTime()));
        }
        if (!a.valid) {
            Log("%-8s %-8s no timeline published yet", why, status);
            g_anchor = a;
            return;
        }

        double age = Sec(now - a.at);
        double estimate = Sec(a.pos) + (a.playing ? age : 0.0);
        bool fresh = a.at != g_anchor.at || a.pos != g_anchor.pos;

        char note[96] = "";
        if (!fresh) {
            snprintf(note, sizeof note, " | no new position");
        } else if (g_anchor.valid && g_anchor.playing && a.track == g_anchor.track) {
            // Where our clock expected playback to be at the moment of this report.
            double predicted = Sec(g_anchor.pos) + Sec(a.at - g_anchor.at);
            double err = Sec(a.pos) - predicted;
            snprintf(note, sizeof note, " | %s %+.3fs",
                     std::fabs(err) > 1.0 ? "jump" : "clock error", err);
        }
        Log("%-8s %-8s reported %8.3fs, %6.3fs ago -> now %8.3fs%s", why, status,
            Sec(a.pos), age, estimate, note);
        g_anchor = a;
    } catch (hresult_error const& e) {
        Log("%-8s error 0x%08X %s", why, static_cast<unsigned>(e.code()),
            to_string(e.message()).c_str());
    }
}

Session FindSpotify(Manager const& mgr) {
    for (auto const& s : mgr.GetSessions()) {
        std::wstring id{s.SourceAppUserModelId()};
        for (auto& c : id) c = static_cast<wchar_t>(std::towlower(c));
        if (id.find(L"spotify") != std::wstring::npos) return s;
    }
    return nullptr;
}

// (Re)binds to Spotify's session. Called at start and whenever the set of
// media sessions changes, e.g. Spotify is opened or closed.
void Attach(bool first) {
    Session s = FindSpotify(g_mgr);
    Session::MediaPropertiesChanged_revoker media;
    Session::PlaybackInfoChanged_revoker playback;
    Session::TimelinePropertiesChanged_revoker timeline;
    if (s) {
        media = s.MediaPropertiesChanged(
            auto_revoke, [](auto const&, auto const&) { Snapshot("media"); });
        playback = s.PlaybackInfoChanged(
            auto_revoke, [](auto const&, auto const&) { Snapshot("playback"); });
        timeline = s.TimelinePropertiesChanged(
            auto_revoke, [](auto const&, auto const&) { Snapshot("timeline"); });
    }

    bool had;
    {
        std::lock_guard lock(g_mu);
        had = static_cast<bool>(g_session);
        g_session = s;
        std::swap(g_revMedia, media);
        std::swap(g_revPlayback, playback);
        std::swap(g_revTimeline, timeline);
        if (!s) g_anchor = Anchor{};
    }
    // The previous subscriptions are released here, outside the lock.

    if (s) {
        if (!had) Log("SESSION  found %s", to_string(s.SourceAppUserModelId()).c_str());
        Snapshot("attach");
    } else if (had) {
        Log("SESSION  Spotify closed");
    } else if (first) {
        Log("SESSION  Spotify is not running; waiting for it");
    }
}

void OpenLogNextToExe() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring p(path, n);
    auto slash = p.find_last_of(L'\\');
    if (slash == std::wstring::npos) return;
    p = p.substr(0, slash + 1) + L"track_watcher.log";
    _wfopen_s(&g_log, p.c_str(), L"a");
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    int seconds = argc > 1 ? atoi(argv[1]) : 0;

    try {
        init_apartment();
        OpenLogNextToExe();
        g_mgr = Manager::RequestAsync().get();
        g_mgr.SessionsChanged([](auto const&, auto const&) { Attach(false); });
        Attach(true);
    } catch (hresult_error const& e) {
        Log("startup error 0x%08X %s", static_cast<unsigned>(e.code()),
            to_string(e.message()).c_str());
        return 1;
    }

    if (seconds > 0) {
        Log("Watching for %d seconds.", seconds);
        Sleep(static_cast<DWORD>(seconds) * 1000);
    } else {
        Log("Watching. Press Ctrl+C to stop.");
        Sleep(INFINITE);
    }
    return 0;
}
