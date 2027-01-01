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

/* Expand files and folders into a list of tracks. A folder gives its WAV,
 * AIFF, FLAC and M4A files in name order, each track once if it is there in
 * several formats; W64 files there are usually the whole album in one piece,
 * so they are used only if there is nothing else.
 * Returns false with a reason in `err`. */
bool find_tracks(const std::vector<std::string> &paths, std::vector<track> &out, std::string &err);

/* Whether they can follow each other without a gap: the same rate, channel
 * count and speaker mask. */
bool same_format(const audio_info &x, const audio_info &y);

/* Something done to the samples on their way into the buffer. */
class block_filter {
public:
    virtual ~block_filter() = default;
    virtual size_t block() const = 0;      /* frames per run(), at most 65536 */
    virtual int outputs() const = 0;
    virtual uint64_t tail() const = 0;     /* frames that still follow the last one */
    /* block() frames of interleaved L24: the file's channels in, outputs() out. */
    virtual void run(const uint8_t *in, uint8_t *out) = 0;
    virtual uint64_t clipped() const = 0;  /* may be called from another thread */
    /* The most that it has turned its level down for a peak, in dB; the same. */
    virtual double lowered_db() const { return 0.0; }
};

/* Where the sending thread gets its packets from. */
class feed {
public:
    virtual ~feed() = default;

    /* True once there is enough buffered to start. */
    virtual bool ready() const = 0;

    enum result { OK, UNDERRUN, END };

    /* Called from the sending thread; never blocks. Fills `frames` frames of
     * interleaved L24. END: there is no more. On UNDERRUN nothing is
     * consumed. */
    virtual result read(uint8_t *out, int frames) = 0;

    /* How much faster PTP time runs than this machine's, now and then. */
    virtual void clock_rate(double ppm) { (void)ppm; }
};

class player : public feed {
public:
    /* All tracks must have the same format. With a filter, which must outlive the player, read() gives its outputs
     * instead of the file's channels. */
    player(std::vector<track> tracks, bool loop, block_filter *filter = nullptr);
    ~player() override;
    player(const player &) = delete;
    player &operator=(const player &) = delete;

    bool ready() const override;

    /* True once everything has been read from the files. Not with `loop`. */
    bool loaded() const { return done_.load(); }

    /* At the end of the last file the rest is silence and the next call
     * returns END. */
    result read(uint8_t *out, int frames) override;

private:
    void run();
    void announce();
    uint64_t filter_block(uint64_t w, size_t frames);

    std::vector<track> tracks_;
    bool loop_;
    block_filter *filter_;
    size_t file_row_, row_;            /* bytes per frame, read and buffered */
    uint64_t cap_;                     /* frames */
    std::vector<uint8_t> buf_;
    std::vector<uint8_t> in_, out_;    /* one block for and from the filter */
    std::atomic<uint64_t> written_{0}, read_{0};
    std::atomic<bool> done_{false}, stop_{false};
    std::vector<std::pair<uint64_t, size_t>> starts_;   /* reader thread only */
    std::thread thread_;
};
