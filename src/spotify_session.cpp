#include "spotify_session.h"

#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <string>
#include <utility>

using namespace winrt;
using namespace winrt::Windows::Media::Control;
using Status = GlobalSystemMediaTransportControlsSessionPlaybackStatus;

namespace {

double Sec(winrt::Windows::Foundation::TimeSpan d) {
    return std::chrono::duration<double>(d).count();
}

}  // namespace

double PlaybackState::PositionAt(winrt::clock::time_point now) const {
    double p = position;
    if (playing) p += Sec(now - at);
    if (track.duration > 0) p = std::min(p, track.duration);
    return std::max(p, 0.0);
}

void SpotifySession::Start(std::function<void()> onChange) {
    onChange_ = std::move(onChange);
    manager_ = Manager::RequestAsync().get();
    // Fires when any app's media session appears or goes, e.g. Spotify opens.
    manager_.SessionsChanged([this](auto const&, auto const&) { Attach(); });
    Attach();
}

PlaybackState SpotifySession::State() {
    std::lock_guard lock(mu_);
    return state_;
}

void SpotifySession::Poll() {
    bool reattach;
    {
        std::lock_guard lock(mu_);
        reattach = !session_ || broken_;
    }
    if (reattach) Attach();
    else Refresh();
}

void SpotifySession::Attach() {
    // Session-list changes arrive in bursts on different threads. Without
    // this lock a slower, older lookup could overwrite a newer one and leave
    // the watcher detached while Spotify is playing.
    std::lock_guard attachLock(attachMu_);
    Session found{nullptr};
    for (auto const& s : manager_.GetSessions()) {
        std::wstring id{s.SourceAppUserModelId()};
        for (auto& c : id) c = static_cast<wchar_t>(std::towlower(c));
        if (id.find(L"spotify") != std::wstring::npos) {
            found = s;
            break;
        }
    }

    Session::MediaPropertiesChanged_revoker media;
    Session::PlaybackInfoChanged_revoker playback;
    Session::TimelinePropertiesChanged_revoker timeline;
    if (found) {
        media = found.MediaPropertiesChanged(
            auto_revoke, [this](auto const&, auto const&) { Refresh(); });
        playback = found.PlaybackInfoChanged(
            auto_revoke, [this](auto const&, auto const&) { Refresh(); });
        timeline = found.TimelinePropertiesChanged(
            auto_revoke, [this](auto const&, auto const&) { Refresh(); });
    }
    {
        std::lock_guard lock(mu_);
        session_ = found;
        broken_ = false;
        std::swap(mediaRevoker_, media);
        std::swap(playbackRevoker_, playback);
        std::swap(timelineRevoker_, timeline);
        if (!found) {
            state_ = PlaybackState{};
            rawPosition_ = winrt::Windows::Foundation::TimeSpan{-1};
        }
    }
    // The previous subscriptions are released here, outside the lock.

    if (found) {
        Refresh();
    } else if (onChange_) {
        onChange_();
    }
}

void SpotifySession::Refresh() {
    {
        std::lock_guard lock(mu_);
        if (!session_) return;
        try {
            auto props = session_.TryGetMediaPropertiesAsync().get();
            auto tl = session_.GetTimelineProperties();
            auto info = session_.GetPlaybackInfo();
            auto now = winrt::clock::now();
            if (!props || !tl || !info) return;

            PlaybackState s = state_;
            s.running = true;
            s.track.artist = props.Artist();
            s.track.title = props.Title();
            s.track.album = props.AlbumTitle();
            s.track.duration = Sec(tl.EndTime());
            s.hasTimeline = tl.EndTime().count() > 0;
            s.playing = info.PlaybackStatus() == Status::Playing;

            bool fresh = tl.Position() != rawPosition_ || tl.LastUpdatedTime() != rawAt_;
            if (fresh) {
                rawPosition_ = tl.Position();
                rawAt_ = tl.LastUpdatedTime();
                s.position = Sec(tl.Position());
                s.at = tl.LastUpdatedTime();
            } else if (s.playing != state_.playing) {
                // Spotify sends no position with a pause or resume, so the
                // moment the event arrived is the best anchor: freeze where
                // our clock was on pause, restart it from there on resume.
                s.position = state_.PositionAt(now);
                s.at = now;
            }
            state_ = s;
        } catch (hresult_error const&) {
            broken_ = true;  // the session went away; the next Poll re-attaches
            return;
        }
    }
    if (onChange_) onChange_();
}
