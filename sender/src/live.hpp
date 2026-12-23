#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Sends what other programs play, as it comes.
 *
 * The streams run on PTP time and cannot wait, so a little is kept in a
 * buffer. Nothing is resampled to keep it from running empty or over:
 * instead the input is told to run at PTP's speed, and the program that
 * plays into it follows, as it would follow any sound card. After a pause of
 * the streams there is more in the buffer than needed; then the input runs
 * slower until that is used up, which nobody hears. An input that cannot
 * run that slow has what is too much left out instead, in one piece. */

#include "dop.hpp"
#include "player.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

struct live_format {
    int rate_hz = 0;
    int channels = 0;
    std::string sample;        /* for people to read */
    bool dsd = false;          /* as DoP; playing() cannot know */
    uint32_t mask = 0;         /* its speakers, as in a WAV file; 0: the usual ones for so many */
};

/* Where the sound comes from. Only one thread at a time uses it. */
class live_source {
public:
    virtual ~live_source() = default;

    /* Wait up to `ms` for a program to play. True if one does, with its
     * format. */
    virtual bool playing(live_format &f, int ms) = 0;

    /* Start taking its sound. */
    virtual bool open(const live_format &f, std::string &err) = 0;

    /* Up to `max` frames of interleaved big-endian L24; waits for the next
     * few milliseconds of it. 0 or less: the program has stopped. */
    virtual long read(uint8_t *out, long max) = 0;

    virtual void close() = 0;

    /* Run this many parts per million faster than the system's clock. */
    virtual void steer(double ppm) = 0;

    /* Whether it can be made to run far slower, so that what is too much in
     * the buffer is used up. Where it cannot, that much is left out. */
    virtual bool can_slow() const { return true; }

    /* Whether its sound waits to be read, as a file's does: then no more is
     * read than the streams take, and nothing is ever left out. */
    virtual bool waits() const { return false; }

    /* Changes when what plays next has to be looked at anew although its
     * rate and channels are the same: other speakers, or another source. */
    virtual uint64_t kind() const { return 0; }

    /* Frames that were read to see what they are, for the next feed to
     * begin with. The source is open while there are any. */
    std::vector<uint8_t> held;
};

/* What programs play in one format. Where nobody plays, it is silence, so
 * that receivers stay in sync; END comes when a program plays in another
 * format, or DSD after PCM or the other way round, or when nobody has played
 * for `idle_s` seconds, if that is more than 0: silence without end is
 * thousands of packets a second to every port of the network. */
class live_feed : public feed {
public:
    live_feed(live_source &src, live_format f, block_filter *filter = nullptr, double idle_s = 0.0);
    ~live_feed() override;
    live_feed(const live_feed &) = delete;
    live_feed &operator=(const live_feed &) = delete;

    bool ready() const override { return true; }
    result read(uint8_t *out, int frames) override;
    void clock_rate(double ppm) override { clock_ppm_.store(ppm); }

    /* A program plays in another format, and the input is free for another
     * feed. This one still has sound to send. */
    bool other() const { return other_.load(std::memory_order_acquire); }

    /* It was that nobody played for long enough: the next program may be in
     * this format as well. */
    bool idle() const { return idle_.load(std::memory_order_acquire); }

private:
    void run();
    void let_go();
    bool take(const live_format &f);
    void put(const uint8_t *rows, uint64_t frames);
    void steer();

    live_source &src_;
    live_format f_;
    block_filter *filter_;
    size_t in_row_, row_;              /* bytes per frame, taken and buffered */
    uint64_t cap_, start_;             /* frames */
    std::vector<uint8_t> buf_, in_, out_;
    std::atomic<uint64_t> written_{0}, read_{0}, lost_{0};
    std::atomic<uint64_t> ended_{0};   /* everything before this frame can be played out */
    std::atomic<bool> heard_{false};   /* a program is, and the buffer is not filling up */
    std::atomic<double> clock_ppm_{0.0};
    std::atomic<bool> other_{false}, stop_{false}, idle_{false};
    double idle_s_;
    bool slow_ = false;
    uint64_t kind_;
    std::thread thread_;
};
