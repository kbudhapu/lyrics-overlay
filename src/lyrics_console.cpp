// Prints the lyrics of whatever Spotify is playing, one line at a time, in
// time with the music. This is the overlay's data pipeline without the window.
//
// Usage: lyrics_console.exe [seconds]   (no argument = run until Ctrl+C)

#define NOMINMAX
#include <windows.h>

#include "lyrics.h"
#include "spotify_session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

using namespace winrt;
using Clock = std::chrono::steady_clock;

namespace {

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path, n < MAX_PATH ? n : 0);
    auto slash = p.find_last_of(L'\\');
    return slash == std::wstring::npos ? L"" : p.substr(0, slash + 1);
}

std::string Stamp(double seconds) {
    int total = static_cast<int>(seconds * 100 + 0.5);
    char buf[32];
    snprintf(buf, sizeof buf, "%d:%02d.%02d", total / 6000, (total / 100) % 60, total % 100);
    return buf;
}

bool SameTrack(TrackInfo const& a, TrackInfo const& b) {
    // Length is part of the identity: it is what picks the right version.
    return a.SameSong(b) && std::fabs(a.duration - b.duration) < 1.0;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    int seconds = argc > 1 ? atoi(argv[1]) : 0;
    auto deadline = Clock::now() + std::chrono::seconds(seconds);

    std::mutex mu;
    std::condition_variable cv;
    bool dirty = false;

    static SpotifySession session;
    try {
        init_apartment();
        session.Start([&] {
            {
                std::lock_guard lock(mu);
                dirty = true;
            }
            cv.notify_one();
        });
    } catch (hresult_error const& e) {
        printf("startup error 0x%08X %s\n", static_cast<unsigned>(e.code()),
               to_string(e.message()).c_str());
        return 1;
    }

    const std::wstring cacheDir = ExeDir() + L"cache";
    TrackInfo current;
    bool haveTrack = false;
    bool saidWaiting = false;
    Lyrics lyrics;
    int shown = -2;  // index of the line last printed; -1 = before the first

    for (;;) {
        {
            std::lock_guard lock(mu);
            dirty = false;
        }
        PlaybackState st = session.State();
        std::chrono::duration<double> wait = std::chrono::hours(24);

        if (!st.running) {
            if (!saidWaiting) printf("Waiting for Spotify...\n");
            saidWaiting = true;
            haveTrack = false;
        } else {
            saidWaiting = false;
            bool ready = st.hasTimeline && !st.track.title.empty();
            if (ready && (!haveTrack || !SameTrack(current, st.track))) {
                // A skip reports the new position ~80 ms before the new title.
                // Wait for the track to hold still so two songs are not mixed.
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                PlaybackState settled = session.State();
                if (!settled.running || !SameTrack(settled.track, st.track)) continue;
                current = st.track;
                haveTrack = true;
                shown = -2;
                printf("\nNow playing: %s - %s (%s)\n", to_string(current.artist).c_str(),
                       to_string(current.title).c_str(), Stamp(current.duration).c_str());
                auto t0 = Clock::now();
                lyrics = GetLyrics(current, cacheDir);
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              Clock::now() - t0).count();
                if (lyrics.found) {
                    printf("Lyrics: %zu lines, %s, %lld ms\n", lyrics.lines.size(),
                           lyrics.source.c_str(), static_cast<long long>(ms));
                } else {
                    printf("No lyrics: %s, %lld ms\n", lyrics.source.c_str(),
                           static_cast<long long>(ms));
                }
                continue;  // playback moved on during the fetch; read it again
            }

            if (haveTrack && lyrics.found) {
                double pos = st.PositionNow();
                auto next = std::upper_bound(
                    lyrics.lines.begin(), lyrics.lines.end(), pos,
                    [](double p, LyricLine const& l) { return p < l.time; });
                int idx = static_cast<int>(next - lyrics.lines.begin()) - 1;
                if (idx != shown) {
                    shown = idx;
                    if (idx >= 0 && !lyrics.lines[idx].text.empty()) {
                        auto const& line = lyrics.lines[idx];
                        double late = pos - line.time;
                        char note[32] = "joined mid-line";
                        if (late < 1.0) snprintf(note, sizeof note, "%+.0f ms", late * 1000);
                        printf("  [%s] %s   (%s)\n", Stamp(line.time).c_str(),
                               to_string(line.text).c_str(), note);
                    }
                }
                if (st.playing && next != lyrics.lines.end())
                    wait = std::chrono::duration<double>(std::max(0.0, next->time - pos));
            }
        }

        std::unique_lock lock(mu);
        if (seconds > 0) {
            auto wake = Clock::now() +
                        std::chrono::duration_cast<Clock::duration>(wait);
            cv.wait_until(lock, std::min(wake, deadline), [&] { return dirty; });
            if (Clock::now() >= deadline) break;
        } else {
            cv.wait_for(lock, wait, [&] { return dirty; });
        }
    }
    return 0;
}
