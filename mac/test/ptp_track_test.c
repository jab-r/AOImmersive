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

static double gauss(void)
{
    const double u = (rand() + 1.0) / ((double)RAND_MAX + 2.0);
    const double v = (rand() + 1.0) / ((double)RAND_MAX + 2.0);
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

/* One reading, 125 ms after the last, with PTP ahead by `offset`. */
static int feed(struct ptp_track *t, uint64_t *host, uint64_t offset)
{
    *host += 125000000;
    return ptp_track_add(t, *host, *host + offset);
}

static void run(double ppm, double noise_ns, double syncs_per_s)
{
    const uint64_t base = 1796000000000000000ull, t0 = 123456789000ull;
    struct ptp_track t;
    ptp_track_init(&t);
    double lock_s = -1, lock_rate_err = 0, worst_locked = 0, worst = 0, sum2 = 0, worst_rt = 0;
    long cnt = 0;
    const long n = (long)(300 * syncs_per_s);
    for (long k = 0; k < n; k++) {
        const double s = (double)k / syncs_per_s;
        const uint64_t host = t0 + (uint64_t)(s * 1e9);
        const uint64_t ptp = base + host + (uint64_t)llrint((double)(host - t0) * ppm * 1e-6);
        const int jumped = ptp_track_add(&t, host, ptp + (uint64_t)(int64_t)llrint(noise_ns * gauss()));
        if (jumped && k != 0) { printf("  unexpected step at %.1f s\n", s); fails++; }
        if (t.locked && lock_s < 0) {
            lock_s = s;
            lock_rate_err = fabs(t.rate * 1e6 - ppm);
        }
        if (lock_s >= 0) {
            const double e = fabs((double)(int64_t)(ptp_track_to_ptp(&t, host) - ptp));
            if (e > worst_locked) worst_locked = e;
        }
        if (s > 120) {
            const double e = (double)(int64_t)(ptp_track_to_ptp(&t, host) - ptp);
            if (fabs(e) > worst) worst = fabs(e);
            sum2 += e * e;
            cnt++;
            const double rt = fabs((double)(int64_t)(ptp_track_to_host(&t, ptp_track_to_ptp(&t, host + 5000000)) - (host + 5000000)));
            if (rt > worst_rt) worst_rt = rt;
        }
    }
    const double rms = sqrt(sum2 / (double)cnt);
    const int ok = lock_s >= 0 && worst < noise_ns && worst_locked < 1.5 * noise_ns && fabs(t.rate * 1e6 - ppm) < 1.0 && worst_rt <= 2;
    printf("  %+6.1f ppm, %4.0f us noise, %4.0f Sync/s: lock %5.1f s (rate off by %4.2f ppm, "
           "never more than %5.1f us off after); settled %5.2f us RMS, %5.2f us worst, rate %+7.2f ppm, round trip %.0f ns  %s\n",
           ppm, noise_ns * 1e-3, syncs_per_s, lock_s, lock_rate_err, worst_locked * 1e-3, rms * 1e-3, worst * 1e-3, t.rate * 1e6,
           worst_rt, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

int main(void)
{
    srand(1);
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
