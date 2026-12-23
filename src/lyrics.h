// Timed lyrics for a track: fetched from LRCLIB, cached on disk.
#pragma once

#include <string>
#include <vector>

struct TrackInfo {
    std::wstring artist;
    std::wstring title;
    std::wstring album;
    double duration = 0;  // seconds

    bool SameSong(TrackInfo const& o) const {
        return artist == o.artist && title == o.title && album == o.album;
    }
};

struct LyricLine {
    double time = 0;    // seconds from the start of the track
    std::wstring text;  // empty = instrumental gap
};

struct Lyrics {
    bool found = false;
    std::vector<LyricLine> lines;  // sorted by time
    std::string source;            // where the result came from, for logging
};

// Parses LRC text ("[mm:ss.xx] line") into lines sorted by time.
std::vector<LyricLine> ParseLrc(std::wstring const& lrc);

// Returns timed lyrics for the track, from the cache if present, otherwise
// from LRCLIB. Blocks on the network; call it off the UI thread.
Lyrics GetLyrics(TrackInfo const& track, std::wstring const& cacheDir);
