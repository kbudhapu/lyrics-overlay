// Follows the Spotify desktop app through the Windows media session and keeps
// a clock of where playback is.
#pragma once

#include "lyrics.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>

#include <functional>
#include <mutex>

struct PlaybackState {
    bool running = false;      // Spotify has a media session
    bool hasTimeline = false;  // a position and length have been published
    bool playing = false;
    TrackInfo track;
    double position = 0;       // seconds, true at the moment `at`
    winrt::clock::time_point at{};

    // Where playback is at `now`: the last known position plus elapsed time.
    double PositionAt(winrt::clock::time_point now) const;
    double PositionNow() const { return PositionAt(winrt::clock::now()); }
};

class SpotifySession {
public:
    // `onChange` is called from a background thread after every state change.
    // The object must outlive the process's use of it (it is never detached).
    void Start(std::function<void()> onChange);
    PlaybackState State();

    // Safety net for missed events: re-reads Spotify's state, and looks for
    // its session again if there is none or the current one stopped working.
    // Call it every few seconds.
    void Poll();

private:
    using Session = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession;
    using Manager =
        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;

    void Attach();
    void Refresh();

    std::function<void()> onChange_;
    std::mutex attachMu_;  // one Attach at a time, so an older result cannot win
    std::mutex mu_;        // guards everything below
    bool broken_ = false;  // the session threw on its last read
    Manager manager_{nullptr};
    Session session_{nullptr};
    Session::MediaPropertiesChanged_revoker mediaRevoker_;
    Session::PlaybackInfoChanged_revoker playbackRevoker_;
    Session::TimelinePropertiesChanged_revoker timelineRevoker_;
    PlaybackState state_;
    // The last raw report from Spotify, to tell a new report from a repeat.
    winrt::Windows::Foundation::TimeSpan rawPosition_{-1};
    winrt::Windows::Foundation::DateTime rawAt_{};
};
