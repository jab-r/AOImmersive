/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ptp-track-test: the clock tracker against a simulated crystal and noisy
 * readings. */

#include "ptp_track.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int fails;

/* Not rand(), which differs between systems. */
static double uniform(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return ((double)(x * 0x2545F4914F6CDD1Dull >> 12) + 0.5) / 4503599627370496.0;
}

static double gauss(void)
{
    return sqrt(-2.0 * log(uniform())) * cos(2.0 * M_PI * uniform());
}

/* One reading, 125 ms after the last, with PTP ahead by `offset`. */
static int feed(struct ptp_track *t, uint64_t *host, uint64_t offset)
{
    *host += 125000000;
    return ptp_track_add(t, *host, *host + offset);
}

#define RUNS 20

/* The settled error is compared with what an alpha-beta filter of this
 * bandwidth leaves of white noise. A limit on one run's worst moment would
 * pass or fail by luck. */
static void run(double ppm, double noise_ns, double syncs_per_s)
{
    const uint64_t base = 1796000000000000000ull, t0 = 123456789000ull;
    double lock_s = 0, worst_locked = 0, worst = 0, sum2 = 0, worst_rt = 0, rate_err = 0;
    long cnt = 0;
    int ok = 1;
    const long n = (long)(300 * syncs_per_s);
    for (int i = 0; i < RUNS; i++) {
        struct ptp_track t;
        ptp_track_init(&t);
        double lock = -1;
        for (long k = 0; k < n; k++) {
            const double s = (double)k / syncs_per_s;
            const uint64_t host = t0 + (uint64_t)(s * 1e9);
            const uint64_t ptp = base + host + (uint64_t)llrint((double)(host - t0) * ppm * 1e-6);
            const int jumped = ptp_track_add(&t, host, ptp + (uint64_t)(int64_t)llrint(noise_ns * gauss()));
            if (jumped && k != 0) { printf("  unexpected step at %.1f s\n", s); fails++; }
            if (t.locked && lock < 0) lock = s;
            const double e = (double)(int64_t)(ptp_track_to_ptp(&t, host) - ptp);
            if (lock >= 0) worst_locked = fmax(worst_locked, fabs(e));
            if (s > 120) {
                worst = fmax(worst, fabs(e));
                sum2 += e * e;
                cnt++;
                const uint64_t h = host + 5000000;
                worst_rt = fmax(worst_rt, fabs((double)(int64_t)(ptp_track_to_host(&t, ptp_track_to_ptp(&t, h)) - h)));
            }
        }
        if (lock < 0) ok = 0;
        lock_s = fmax(lock_s, lock);
        rate_err = fmax(rate_err, fabs(t.rate * 1e6 - ppm));
    }
    const double r = exp(-2.0 * M_PI * PTP_TRACK_BW_MIN_HZ / syncs_per_s);
    const double a = 1.0 - r * r, b = (1.0 - r) * (1.0 - r);
    const double theory = noise_ns * sqrt((2 * a * a + b * (2 - 3 * a)) / (a * (4 - 2 * a - b)));
    const double rms = sqrt(sum2 / (double)cnt);
    ok = ok && lock_s < 60 && rms < 1.2 * theory && worst < 5 * theory && worst_locked < 2.5 * noise_ns
        && rate_err < 0.1 * noise_ns * 1e-3 && worst_rt <= 2;
    printf("  %+6.1f ppm, %3.0f us noise, %2.0f Sync/s, %d runs: locked by %4.1f s, never more than %5.1f us off after; "
           "settled %5.2f us RMS (theory %5.2f), %5.2f worst, rate within %4.2f ppm, round trip %.0f ns  %s\n",
           ppm, noise_ns * 1e-3, syncs_per_s, RUNS, lock_s, worst_locked * 1e-3, rms * 1e-3, theory * 1e-3,
           worst * 1e-3, rate_err, worst_rt, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

int main(void)
{
    run(20, 20e3, 8);
    run(-20, 20e3, 8);
    run(50, 50e3, 8);
    run(-50, 50e3, 1);

    /* A lone wild reading is ignored; a lasting one is a step. */
    struct ptp_track t;
    ptp_track_init(&t);
    uint64_t host = 1000000000ull;
    ptp_track_add(&t, host, host + 5000000000ull);
    for (int i = 0; i < 100; i++) feed(&t, &host, 5000000000ull);
    int j = feed(&t, &host, 5500000000ull);
    const uint64_t kept = ptp_track_to_ptp(&t, host) - host;
    if (j || llabs((long long)(kept - 5000000000ull)) > 100) { printf("  wild reading: FAIL\n"); fails++; }
    feed(&t, &host, 5000000000ull);
    j = 0;
    for (int i = 0; i < 3; i++) j += feed(&t, &host, 7000000000ull);
    if (j != 1 || t.steps != 2 || ptp_track_to_ptp(&t, host) - host != 7000000000ull) {
        printf("  step: FAIL\n");
        fails++;
    }
    printf("ptp-track-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
