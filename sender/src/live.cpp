/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "live.hpp"

#include "host_time.h"

#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstring>

namespace {

constexpr double BUFFER_S = 10.0;      /* holds the pause and lead-in at a change of rate */
constexpr double BUFFER_MIN_S = 4.0;   /* where that would take too much memory */
constexpr double BUFFER_BYTES = 128e6;
constexpr double START_S = 0.2;        /* buffered before a program is heard, and kept */
constexpr long CHUNK = 1024;
constexpr int WAIT_MS = 100;
constexpr int UNLIKE_MS = 20;      /* of the other kind, PCM or DSD, before it is taken for a change */
constexpr double PPM_PER_MS = 20.0;    /* puts the buffer right with a time constant of 50 s */
constexpr double STEER_MAX_PPM = 500.0;
constexpr double SLOW_PPM = -150000.0; /* to use up what is too much */
constexpr double SLOW_ABOVE_MS = 40.0;
constexpr double SLOW_UNTIL_MS = 5.0;

}  // namespace

live_feed::live_feed(live_source &src, live_format f, block_filter *filter, double idle_s)
    : src_(src), f_(std::move(f)), filter_(filter), in_row_((size_t)f_.channels * 3),
      row_(filter ? (size_t)filter->outputs() * 3 : in_row_),
      cap_((uint64_t)(std::clamp(BUFFER_BYTES / (double)row_ / f_.rate_hz, BUFFER_MIN_S, BUFFER_S) * f_.rate_hz)), start_((uint64_t)(START_S * f_.rate_hz)),
      buf_((size_t)cap_ * row_), idle_s_(idle_s), kind_(src.kind())
{
    in_.resize(std::max((size_t)CHUNK, filter ? filter->block() : 0) * in_row_);
    if (filter) {
        out_.resize(filter->block() * row_);
        start_ += filter->block();
    }
    thread_ = std::thread([this] { run(); });
}

live_feed::~live_feed()
{
    stop_.store(true);
    thread_.join();
}

feed::result live_feed::read(uint8_t *out, int frames)
{
    const uint64_t want = (uint64_t)frames;
    uint64_t r = read_.load(std::memory_order_relaxed);
    const bool other = other_.load(std::memory_order_acquire);
    const uint64_t ended = ended_.load(std::memory_order_acquire);
    uint64_t have = written_.load(std::memory_order_acquire) - r;

    /* More than is needed, from an input that cannot be slowed to use it up:
     * the oldest of it is left out. */
    if (!src_.can_slow() && have > start_ + (uint64_t)(SLOW_ABOVE_MS * 1e-3 * f_.rate_hz) && ended != r + have) {
        r += have - start_;
        have = start_;
        read_.store(r, std::memory_order_release);
    }

    if (have == 0 && other) return END;
    if (!heard_.load(std::memory_order_relaxed)) {
        if (have < start_ && !(have > 0 && ended == r + have)) {
            memset(out, 0, want * row_);
            return OK;
        }
        heard_.store(true, std::memory_order_release);
    }
    const bool last = ended == r + have;       /* nothing follows for now */
    if (have < want && !last) {
        heard_.store(false, std::memory_order_release);      /* fill up again */
        return UNDERRUN;
    }
    const uint64_t n = std::min(have, want), at = r % cap_, first = std::min(n, cap_ - at);
    memcpy(out, buf_.data() + at * row_, first * row_);
    memcpy(out + first * row_, buf_.data(), (n - first) * row_);
    memset(out + n * row_, 0, (want - n) * row_);
    read_.store(r + n, std::memory_order_release);
    if (last && n == have) heard_.store(false, std::memory_order_release);
    return OK;
}

void live_feed::put(const uint8_t *rows, uint64_t frames)
{
    const uint64_t w = written_.load(std::memory_order_relaxed);
    const uint64_t space = cap_ - (w - read_.load(std::memory_order_acquire));
    const uint64_t n = std::min(frames, space), at = w % cap_, first = std::min(n, cap_ - at);
    memcpy(buf_.data() + at * row_, rows, first * row_);
    memcpy(buf_.data(), rows + first * row_, (n - first) * row_);
    written_.store(w + n, std::memory_order_release);
    /* What an input that cannot wait gave before anybody listened is not missed. */
    if (n < frames && (src_.can_slow() || heard_.load(std::memory_order_relaxed))) lost_ += frames - n;
}

/* Nothing but the speed of the input keeps the buffer as full as it should be. */
void live_feed::steer()
{
    double ppm = clock_ppm_.load();
    if (heard_.load(std::memory_order_acquire)) {
        const uint64_t r = read_.load();       /* first, so that it is never ahead */
        const double over_ms = ((double)(written_.load() - r) - (double)start_) * 1e3 / f_.rate_hz;
        slow_ = src_.can_slow() && over_ms > (slow_ ? SLOW_UNTIL_MS : SLOW_ABOVE_MS);
        ppm -= over_ms * PPM_PER_MS;
    } else {
        slow_ = false;
    }
    src_.steer(slow_ ? SLOW_PPM : std::clamp(ppm, -STEER_MAX_PPM, STEER_MAX_PPM));
}

/* One program, from its start to its end. False if it turns out to be for
 * another feed. */
bool live_feed::take(const live_format &f)
{
    std::string err;
    steer();
    if (src_.held.empty() && !src_.open(f, err)) {
        fprintf(stderr, "ravenna-tx: input: %s\n", err.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(WAIT_MS));
        return true;
    }
    printf("ravenna-tx: input: a program plays, %s%s\n", f.sample.c_str(), f_.dsd ? ", DSD as DoP" : "");
    fflush(stdout);
    if (!src_.held.empty() && !filter_) {
        put(src_.held.data(), src_.held.size() / in_row_);
        src_.held.clear();
    }
    bool ours = true;
    std::vector<uint8_t> unlike;    /* pieces that look like the other kind; see below */
    const uint64_t lost = lost_.load();
    const size_t block = filter_ ? filter_->block() : 0;
    size_t held = 0;
    long got;
    while (!stop_.load()) {
        uint8_t *const to = in_.data() + held * in_row_;
        const long room = filter_ ? (long)(block - held) : CHUNK;
        if (!src_.held.empty()) {      /* with a filter, in pieces that fit */
            got = std::min(room, (long)(src_.held.size() / in_row_));
            const auto end = src_.held.begin() + got * (long)in_row_;
            std::copy(src_.held.begin(), end, to);
            src_.held.erase(src_.held.begin(), end);
        } else {
            /* A source that waits is read when there is room for it. */
            while (src_.waits() && !stop_.load()
                   && written_.load() - read_.load(std::memory_order_acquire) > start_ + (uint64_t)CHUNK)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (stop_.load()) break;
            if ((got = src_.read(to, room)) <= 0) break;
            const content c = dop_look(to, got, f_.channels);
            const bool other = c != content::UNKNOWN && (c == content::DSD) != f_.dsd;
            if (other) {
                /* One piece that looks like the other kind is not a change:
                 * where a program stopped and another began, DoP follows
                 * silence within a piece, or its markers miss a turn, and
                 * that reads as PCM. It is a change when it stays so for
                 * UNLIKE_MS; until then the pieces are kept, for whichever
                 * feed they turn out to be for. */
                unlike.insert(unlike.end(), to, to + (size_t)got * in_row_);
                if (!filter_ && unlike.size() / in_row_ < (size_t)f_.rate_hz * UNLIKE_MS / 1000) continue;
                src_.held.swap(unlike);
                unlike.clear();
                ours = false;
                break;
            }
            if (!unlike.empty()) {       /* it was nothing: on they go, before this piece */
                put(unlike.data(), unlike.size() / in_row_);
                unlike.clear();
            }
        }
        if (!filter_) put(in_.data(), (uint64_t)got);
        else if ((held += (size_t)got) == block) {
            filter_->run(in_.data(), out_.data());
            put(out_.data(), block);
            held = 0;
        }
        steer();
    }
    if (ours) {
        src_.close();
        src_.held.clear();
    }
    /* What is left of the last block, and what the filter still has to say. */
    for (uint64_t left = filter_ ? held + filter_->tail() : 0; left > 0 && !stop_.load();) {
        memset(in_.data() + held * in_row_, 0, (block - held) * in_row_);
        held = 0;
        filter_->run(in_.data(), out_.data());
        const uint64_t n = std::min<uint64_t>(left, block);
        put(out_.data(), n);
        left -= n;
    }
    ended_.store(written_.load(), std::memory_order_release);
    printf("ravenna-tx: input: %s\n", ours ? "the program stopped" : "the program changes between PCM and DSD");
    if (lost_.load() != lost)
        printf("ravenna-tx: input: %llu frames lost, the buffer was full\n",
               (unsigned long long)(lost_.load() - lost));
    fflush(stdout);
    return ours;
}

/* What was kept of a source across a change between PCM and DSD is of no use
 * once the program has stopped or plays something else. */
void live_feed::let_go()
{
    if (src_.held.empty()) return;
    src_.close();
    src_.held.clear();
    printf("ravenna-tx: input: the program stopped\n");
    fflush(stdout);
}

void live_feed::run()
{
    host_make_thread_realtime(5000000);
    uint64_t since_ns = host_now_ns();     /* nobody has played */
    while (!stop_.load()) {
        live_format f;
        if (!src_.playing(f, WAIT_MS)) {
            /* The program stopped just as it changed between PCM and DSD: the
             * source was kept open for what came next, and nothing does. Left
             * open, a sound card would take no other format from the next program. */
            let_go();
            if (idle_s_ > 0.0 && (double)(host_now_ns() - since_ns) > idle_s_ * 1e9) {
                idle_.store(true, std::memory_order_release);
                other_.store(true, std::memory_order_release);
                return;
            }
            continue;
        }
        if (f.rate_hz != f_.rate_hz || f.channels != f_.channels || src_.kind() != kind_) let_go();
        if (f.rate_hz != f_.rate_hz || f.channels != f_.channels || src_.kind() != kind_ || !take(f)) {
            other_.store(true, std::memory_order_release);
            return;
        }
        since_ns = host_now_ns();
    }
}
