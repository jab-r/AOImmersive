#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Plays a list of files into a memory buffer, seconds ahead of the sending
 * thread, so a slow disk or network share does not reach the streams.
 * Consecutive files join without a gap. */

#include "audio_file.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

struct track {
    std::string path;
    audio_info info;
};

/* Expand files and folders into a list of tracks. A folder gives its WAV and
 * FLAC files in name order; W64 files there are usually the whole album in
 * one piece, so they are used only if there is nothing else. Every track
 * must have the same rate, channel count and speaker mask as the first.
 * Returns false with a reason in `err`. */
bool find_tracks(const std::vector<std::string> &paths, std::vector<track> &out, std::string &err);

class player {
public:
    player(std::vector<track> tracks, bool loop);
    ~player();
    player(const player &) = delete;
    player &operator=(const player &) = delete;

    /* True once there is enough buffered to start. */
    bool ready() const;

    enum result { OK, UNDERRUN, END };

    /* Called from the sending thread; never blocks. Fills `frames` frames of
     * interleaved L24. At the end of the last file the rest is silence and
     * the next call returns END. On UNDERRUN nothing is consumed. */
    result read(uint8_t *out, int frames);

private:
    void run();
    void announce();

    std::vector<track> tracks_;
    bool loop_;
    size_t row_;                       /* bytes per frame */
    uint64_t cap_;                     /* frames */
    std::vector<uint8_t> buf_;
    std::atomic<uint64_t> written_{0}, read_{0};
    std::atomic<bool> done_{false}, stop_{false};
    std::vector<std::pair<uint64_t, size_t>> starts_;   /* reader thread only */
    std::thread thread_;
};
