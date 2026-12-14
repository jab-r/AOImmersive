/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include "rtp.h"
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static uint64_t samples_at(uint64_t ns, int r) {
    return (ns / 1000000000ull) * (uint64_t)r + ((ns % 1000000000ull) * (uint64_t)r) / 1000000000ull;
}
static int64_t diff(uint64_t a, uint64_t b) { return (int64_t)(a - b); }
int main(void) {
    const int rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 1411200 };
    /* a few realistic TAI instants: 2026-12, plus ones straddling a 2^32-sample boundary */
    for (unsigned ri = 0; ri < sizeof rates / sizeof rates[0]; ri++) {
        int r = rates[ri];
        uint64_t period_ns = (uint64_t)((double)(1ull << 32) / r * 1e9);
        uint64_t nows[] = { 1797206400ull * 1000000000ull + 123456789ull,
                            1797206400ull * 1000000000ull,
                            0, 0, 0 };
        /* instants just after / just before / exactly near a wrap boundary */
        uint64_t k = (1797206400ull * 1000000000ull) / period_ns + 1;
        nows[2] = k * period_ns + 1000;          /* just past a wrap */
        nows[3] = k * period_ns - 1000;          /* just before a wrap */
        nows[4] = k * period_ns + 500000000ull;
        for (int ni = 0; ni < 5; ni++) {
            uint64_t now = nows[ni];
            /* packet sampled `age` ns ago (network delay) or slightly in the future (clock error) */
            const int64_t ages[] = { 0, 100000, 1000000, 5000000, 250000000, 2000000000ll, -200000, -50000000 };
            for (unsigned ai = 0; ai < sizeof ages / sizeof ages[0]; ai++) {
                uint64_t t_sample = now - (uint64_t)ages[ai];
                uint64_t n = samples_at(t_sample, r);
                uint32_t ts = (uint32_t)n;                 /* what a mediaclk:direct=0 talker stamps */
                uint64_t got = rtp_ts_to_tai_ns(ts, r, now);
                /* exact instant of sample n */
                uint64_t want = (n / (uint64_t)r) * 1000000000ull + ((n % (uint64_t)r) * 1000000000ull) / (uint64_t)r;
                CHECK(got == want);
                /* and within one sample period of the true sampling instant */
                int64_t d = diff(t_sample, got);
                CHECK(d >= 0 && d <= (int64_t)(1000000000ll / r) + 1);
            }
        }
    }
    /* two receivers with slightly different `now` agree exactly on the instant */
    {
        uint64_t now = 1797206400ull * 1000000000ull + 777;
        uint32_t ts = (uint32_t)samples_at(now - 800000, 48000);
        CHECK(rtp_ts_to_tai_ns(ts, 48000, now) == rtp_ts_to_tai_ns(ts, 48000, now + 3000000));
        CHECK(rtp_ts_to_tai_ns(ts, 48000, now) == rtp_ts_to_tai_ns(ts, 48000, now - 700000));
    }
    /* consecutive packets advance by exactly samples/rate */
    {
        uint64_t now = 1797206400ull * 1000000000ull;
        uint32_t ts = (uint32_t)samples_at(now, 48000);
        uint64_t a = rtp_ts_to_tai_ns(ts, 48000, now), b = rtp_ts_to_tai_ns(ts + 48, 48000, now);
        CHECK(b - a == 1000000);
        /* across the 32-bit wrap */
        uint64_t c = rtp_ts_to_tai_ns(0xfffffff0u, 48000, now), e = rtp_ts_to_tai_ns(0xfffffff0u + 48u, 48000, now);
        (void)c; (void)e;
    }
    {   /* wrap continuity: pick now right at a wrap, ts either side */
        int r = 48000; uint64_t wrap_samples = 5ull << 32;
        uint64_t now = (wrap_samples / r) * 1000000000ull + ((wrap_samples % r) * 1000000000ull) / r + 10;
        uint64_t a = rtp_ts_to_tai_ns(0xffffffd0u, r, now);  /* 48 samples before wrap */
        uint64_t b = rtp_ts_to_tai_ns(0x00000000u, r, now);
        CHECK(b - a == 1000000);
    }
    CHECK(rtp_ts_to_tai_ns(123, 0, 1) == 0);
    CHECK(rtp_ts_to_tai_ns(123, -1, 1) == 0);
    /* early epoch: no underflow when base < 2^32 samples */
    CHECK(rtp_ts_to_tai_ns(48000, 48000, 1500000000ull) == 1000000000ull);
    printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
    return fails != 0;
}
