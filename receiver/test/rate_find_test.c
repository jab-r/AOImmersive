/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* rate-find-test: the rate must be found, and never a wrong one, whatever
 * the timestamps start at and however unevenly the packets arrive. */

#include "rate_find.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define MS 1000000ull

static int fails;

static double rnd(void) { return rand() / (RAND_MAX + 1.0); }

/* Packets of 1 ms, as at 48 kHz; mostly prompt, some delayed by up to jitter_ms. */
static void run(int rate, double jitter_ms, double loss, uint64_t over_ns, double worst_s)
{
    int wrong = 0, missing = 0;
    double longest = 0.0;
    for (int t = 0; t < 2000; t++) {
        struct rate_find f = { 0 };
        const int frames = rate % 44100 == 0 ? 48 * (rate / 44100) : rate / 1000;
        uint32_t ts = (uint32_t)rand() * 5u + (t == 0 ? 0xFFFFFF00u : 0u);
        const uint64_t t0 = (uint64_t)(rnd() * 1e15);
        uint64_t prev = 0;
        int got = 0;
        double s = 0.0;
        for (int i = 0; !got && s < 3.0; i++, ts += (uint32_t)frames) {
            s = (double)i * frames / rate;
            uint64_t at = t0 + (uint64_t)(s * 1e9 + (rnd() < 0.1 ? rnd() * jitter_ms : rnd() * 0.1) * 1e6);
            if (at < prev) at = prev;          /* a queue keeps the order */
            prev = at;
            if (rnd() < loss) continue;
            got = rate_find_add(&f, ts, at, over_ns);
        }
        if (!got) missing++;
        else if (got != rate) wrong++;
        if (s > longest) longest = s;
    }
    const int ok = !wrong && !missing && longest <= worst_s;
    printf("  %6d Hz, delays up to %4.1f ms, %2.0f %% lost: %d wrong, %d not found, after %.2f s at most %s\n",
           rate, jitter_ms, loss * 100, wrong, missing, longest, ok ? "ok" : "FAIL");
    fails += !ok;
}

int main(void)
{
    for (int m = 1; m <= 16; m *= 2) {
        run(44100 * m, 1.0, 0.0, 200 * MS, 0.21);
        run(48000 * m, 1.0, 0.0, 200 * MS, 0.21);
    }
    run(44100, 10.0, 0.05, 200 * MS, 1.0);
    run(48000, 10.0, 0.05, 200 * MS, 1.0);
    run(44100, 30.0, 0.05, 2000 * MS, 2.6);
    run(48000, 30.0, 0.05, 2000 * MS, 2.6);

    /* 48 kHz, then a pause and 44.1 kHz on its own timeline. */
    struct rate_find f = { 0 };
    uint64_t at = 5 * MS;
    uint32_t ts = 123456;
    int got = 0, wrong = 0, n = 0;
    for (int i = 0; i < 150; i++, ts += 48, at += MS) got += rate_find_add(&f, ts, at, 200 * MS) != 0;
    ts += 1000000000u;
    at += 500 * MS;
    for (; n < 1000; n++, ts += 48, at += 48 * 1000000000ull / 44100) {
        const int r = rate_find_add(&f, ts, at, 200 * MS);
        if (r && r != 44100) wrong++;
        if (r) break;
    }
    const int ok = !got && !wrong && n < 200;
    printf("  from 48 to 44.1 kHz: found after %d packets %s\n", n, ok ? "ok" : "FAIL");
    fails += !ok;
    printf("rate-find-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
