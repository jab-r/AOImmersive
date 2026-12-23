/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* live_feed against a pretend program that plays numbered frames in real
 * time, at a speed that steer() sets on top of an error of its own. Every
 * frame must come out once and in order, with silence around it. */

#include "host_time.h"
#include "live.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int failures = 0;

void check(bool ok, const char *what, double got)
{
    printf("%-58s %12.1f  %s\n", what, got, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

void put24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

uint32_t get24(const uint8_t *p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }

class pretend : public live_source {
public:
    explicit pretend(double error_ppm) : error_(error_ppm) {}

    void play(int rate_hz, uint64_t frames)
    {
        rate_ = rate_hz;
        left_.store(frames);
        on_.store(true);
    }
    void wait_end() const { while (on_.load()) host_wait_until_ns(host_now_ns() + 1000000); }
    /* From here on, DSD as DoP: the same numbers, in 16 bits. */
    void dsd(bool on) { dsd_.store(on); }
    double steered() const { return ppm_.load(); }

    bool playing(live_format &f, int ms) override
    {
        if (!on_.load()) {
            host_wait_until_ns(host_now_ns() + (uint64_t)std::min(ms, 2) * 1000000);
            return false;
        }
        f.rate_hz = rate_;
        f.channels = 2;
        f.sample = "pretend";
        return true;
    }
    bool open(const live_format &, std::string &) override
    {
        t_ = (double)host_now_ns();
        return true;
    }
    long read(uint8_t *out, long max) override
    {
        const uint64_t left = left_.load();
        const long n = (long)std::min<uint64_t>({(uint64_t)max, (uint64_t)rate_ / 200, left});
        if (n == 0) {
            on_.store(false);
            return 0;
        }
        t_ += (double)n * 1e9 / (rate_ * (1.0 + (error_ + ppm_.load()) * 1e-6));
        host_wait_until_ns((uint64_t)t_);
        for (long i = 0; i < n; i++) {
            if (zeros_.load() > 0) {
                memset(out + i * 6, 0, 6);
                if (zeros_.fetch_sub(1) == 1) flip_ ^= 1;
                continue;
            }
            const uint32_t mark = (++count_ ^ flip_) & 1 ? 0x050000 : 0xFA0000;
            put24(out + i * 6, dsd_.load() ? mark | (count_ & 0xffff) : count_);
            put24(out + i * 6 + 3, dsd_.load() ? mark | (~count_ & 0xffff) : ~count_ & 0xffffff);
        }
        left_.store(left - (uint64_t)n);
        return n;
    }
    void close() override { closes++; }
    /* The next frames are silence, and after them the markers miss a turn:
     * as where one program stops and another begins in DSD. */
    void splice(int zeros) { zeros_.store(zeros); }
    /* The program is gone, whatever it still had to play. */
    void stop() { on_.store(false); }
    std::atomic<int> closes{0};
    void steer(double ppm) override { ppm_.store(ppm); }

private:
    double error_, t_ = 0.0;
    std::atomic<double> ppm_{0.0};
    int rate_ = 0;
    std::atomic<uint64_t> left_{0};
    std::atomic<bool> on_{false}, dsd_{false};
    uint32_t count_ = 0, flip_ = 0;
    std::atomic<int> zeros_{0};
};

/* Takes packets in real time, as the sending thread does. */
struct taker {
    live_feed &f;
    int rate, frames = 48;
    uint64_t next = host_now_ns();
    uint32_t last = 0;
    uint64_t good = 0, wrong = 0, underruns = 0;

    feed::result one()
    {
        uint8_t b[48 * 6];
        next += (uint64_t)frames * 1000000000ull / (uint64_t)rate;
        host_wait_until_ns(next);
        const feed::result r = f.read(b, frames);
        if (r == feed::UNDERRUN) underruns++;
        if (r != feed::OK) return r;
        for (int i = 0; i < frames; i++) {
            const uint32_t v = get24(b + i * 6);
            if (v == 0 && get24(b + i * 6 + 3) == 0) continue;
            if (v == last + 1 && get24(b + i * 6 + 3) == (~v & 0xffffff)) good++;
            else wrong++;
            last = v;
        }
        return r;
    }
    void run(double s)
    {
        for (const uint64_t end = next + (uint64_t)(s * 1e9); next < end;) one();
    }
};

}  // namespace

int main()
{
    constexpr int RATE = 48000;
    pretend src(+300.0);               /* a clock this bad would fill 0.3 ms a second */
    live_feed f(src, {RATE, 2, ""});
    f.clock_rate(-300.0);              /* and this is what the PTP clock says about it */
    taker t{f, RATE};

    t.run(0.3);
    check(t.good == 0 && t.underruns == 0, "silence while nobody plays, frames", (double)t.good);

    src.play(RATE, RATE * 2 + 17);
    t.run(3.0);
    check(t.good == RATE * 2 + 17 && t.wrong == 0, "a program of 96017 frames, frames that came out", (double)t.good);
    check(t.underruns == 0, "  underruns", (double)t.underruns);

    src.play(RATE, 100);
    t.run(0.5);
    check(t.good == RATE * 2 + 117 && t.wrong == 0, "one shorter than the buffer's start, frames", (double)t.good);

    src.play(RATE, RATE);
    t.run(1.5);
    check(t.good == RATE * 3 + 117 && t.wrong == 0, "another one", (double)t.good);

    /* A program that starts in another format ends the feed, but only after
     * everything before it has been heard. */
    src.play(RATE, RATE / 2);
    t.run(0.2);
    src.wait_end();
    src.play(96000, 96000);
    feed::result r = feed::OK;
    for (int i = 0; i < 1000 && r != feed::END; i++) r = t.one();
    check(r == feed::END, "a program at another rate ends it", r);
    check(t.good == RATE * 3 + 117 + RATE / 2 && t.wrong == 0, "  after all the frames of the one before", (double)t.good);

    /* The streams pause while a program plays, as at a change of rate. What
     * piles up is used up by slowing the program down. */
    {
        pretend src3(0.0);
        live_feed h(src3, {RATE, 2, ""});
        src3.play(RATE, RATE * 14);
        host_wait_until_ns(host_now_ns() + 2000000000ull);
        taker v{h, RATE};
        v.run(1.0);
        check(src3.steered() < -100000.0, "after a pause of 2 s the program runs slower, ppm", src3.steered());
        v.run(14.0);
        check(std::fabs(src3.steered()) < 500.0, "  until that is used up, ppm", src3.steered());
        check(v.underruns == 0 && v.wrong == 0, "  underruns and wrong frames", (double)(v.underruns + v.wrong));
        v.run(2.0);
        check(v.good == RATE * 14, "  frames that came out", (double)v.good);
    }

    /* DSD after PCM at the same rate ends the feed, and the next one gets
     * what was read to find that out. */
    {
        pretend src4(0.0);
        live_feed pcm(src4, {RATE, 2, ""});
        taker v{pcm, RATE};
        src4.play(RATE, RATE / 2);
        v.run(0.2);
        src4.wait_end();
        src4.dsd(true);
        src4.play(RATE, RATE);
        r = feed::OK;
        for (int i = 0; i < 1000 && r != feed::END; i++) r = v.one();
        check(r == feed::END && v.good == RATE / 2 && v.wrong == 0, "DSD after PCM ends it, after frames", (double)v.good);
        check(!src4.held.empty(), "  with frames left for the next feed", (double)(src4.held.size() / 6));
        live_feed dsd(src4, {RATE, 2, "", true});
        uint8_t b[48 * 6];
        uint32_t want = RATE / 2 + 1;
        uint64_t good = 0, wrong = 0, at = host_now_ns();
        for (int i = 0; i < 2000; i++) {
            host_wait_until_ns(at += 1000000);
            if (dsd.read(b, 48) != feed::OK) continue;
            for (int k = 0; k < 48; k++) {
                const uint32_t x = get24(b + k * 6);
                if (x == 0) continue;
                if ((x & 0xffff) == (want & 0xffff) && (x >> 16 == 0x05 || x >> 16 == 0xFA)) good++;
                else wrong++;
                want++;
            }
        }
        check(good == RATE && wrong == 0, "  which plays them all", (double)good);

        /* DSD in which silence is followed by DSD within a piece, with the
         * markers a turn out: one program stopped and another began. That is
         * no change to PCM, and nothing of it is lost. */
        {
            pretend src6(0.0);
            src6.dsd(true);
            live_feed d(src6, {RATE, 2, "", true});
            src6.play(RATE, RATE * 2);
            uint8_t b[48 * 6];
            uint64_t marked = 0, at = host_now_ns();
            feed::result worst = feed::OK;
            for (int i = 0; i < 2600; i++) {
                host_wait_until_ns(at += 1000000);
                if (i == 600) src6.splice(100);
                if (i == 1200) src6.splice(7);
                const feed::result got = d.read(b, 48);
                if (got == feed::END) worst = got;
                if (got != feed::OK) continue;
                for (int k = 0; k < 48; k++) marked += get24(b + k * 6) >> 16 == 0x05 || get24(b + k * 6) >> 16 == 0xFA;
            }
            check(worst != feed::END && !d.other(), "DSD after a moment of silence, its markers a turn out: no change", d.other());
            check(marked == (uint64_t)RATE * 2 - 107, "  and every frame of it comes out", (double)marked);
        }

        /* A program that stops just as it turned to DSD leaves the source
         * open with frames held; the next feed must let it go, or a sound
         * card stays in that format and takes no other. */
        {
            pretend src5(0.0);
            live_feed first(src5, {RATE, 2, ""});
            taker w{first, RATE};
            src5.play(RATE, RATE / 2);
            w.run(0.2);
            src5.wait_end();
            src5.dsd(true);
            src5.play(RATE, RATE);
            r = feed::OK;
            for (int i = 0; i < 1000 && r != feed::END; i++) r = w.one();
            src5.stop();
            const int closed = src5.closes.load();
            check(r == feed::END && !src5.held.empty(), "a program that stops as it turns to DSD: frames are held",
                  (double)(src5.held.size() / 6));
            live_feed next(src5, {RATE, 2, "", true});
            host_wait_until_ns(host_now_ns() + 200000000);
            check(src5.closes.load() == closed + 1, "  and the next feed closes the source", (double)(src5.closes.load() - closed));
        }

        /* Packets with a gap, finished as the sender does. */
        uint8_t p[8 * 3], q[8 * 3];
        for (int i = 0; i < 8; i++) put24(p + i * 3, (i & 1 ? 0x050000u : 0xFA0000u) | (uint32_t)(i + 1));
        memset(p + 4 * 3, 0, 2 * 3);
        memcpy(q, p, sizeof(q));
        dop_finish(q, 8);
        bool fine = true;
        for (int i = 0; i < 8; i++)
            fine = fine && get24(q + i * 3) == ((i & 1 ? 0xFA0000u : 0x050000u)
                                                | (i == 4 || i == 5 ? 0x6969u : (uint32_t)(i + 1)));
        check(fine, "a finished packet: markers in turn, DSD silence, DSD kept", fine);
    }

    /* An error that the PTP clock does not explain: only the buffer shows it. */
    pretend src2(+400.0);
    live_feed g(src2, {RATE, 2, ""});
    taker u{g, RATE};
    src2.play(RATE, RATE * 30);
    u.run(29.0);
    check(std::fabs(src2.steered() + 180.0) < 60.0, "after 29 s at +400 ppm, steered by ppm (-176 expected)", src2.steered());
    check(u.underruns == 0 && u.wrong == 0, "  underruns and wrong frames", (double)(u.underruns + u.wrong));

    /* Nobody plays for long enough: the feed ends, after the silence. */
    {
        pretend src5(0.0);
        live_feed q(src5, {RATE, 2, ""}, nullptr, 1.0);
        taker v{q, RATE};
        src5.play(RATE, RATE / 2);
        v.run(1.2);
        check(!q.other() && !q.idle(), "0.7 s after a program stopped, of 1 s allowed: still sending", q.other());
        src5.play(RATE, RATE / 2);
        v.run(1.3);
        check(!q.other(), "a program that plays again starts the wait anew", q.other());
        v.run(0.5);
        feed::result r = feed::OK;
        for (int i = 0; i < 400 && r == feed::OK; i++) r = v.one();
        check(q.other() && q.idle() && r == feed::END, "after 1 s without one: the feed ends", r == feed::END);
        check(v.wrong == 0 && v.good == (uint64_t)RATE, "  and every frame of both programs was sent first", (double)v.good);
        pretend src6(0.0);
        live_feed never(src6, {RATE, 2, ""});
        taker w{never, RATE};
        src6.play(RATE, RATE / 10);
        w.run(1.5);
        check(!never.other(), "without a limit it goes on for good", never.other());
    }

    printf("live-test: %s\n", failures ? "FAIL" : "ALL PASS");
    return failures ? 1 : 0;
}
