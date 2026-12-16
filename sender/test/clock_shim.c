/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Loaded into ravenna-tx by linux_stream_test.sh only. Gives it the pretend
 * PTP time of test_clock.h in place of CLOCK_TAI and of any PTP device, so
 * that rtp-check can judge its timing without PTP on the machine.
 *
 * TEST_PPM       speed of PTP time against the steady clock
 * TEST_JUMP_S    this long after the first reading, PTP time jumps ...
 * TEST_JUMP_MS   ... by this much */

#include "test_clock.h"

#include <dlfcn.h>
#include <stdlib.h>

static double env(const char *name)
{
    const char *v = getenv(name);
    return v ? atof(v) : 0.0;
}

int clock_gettime(clockid_t id, struct timespec *t)
{
    static int (*real)(clockid_t, struct timespec *);
    static uint64_t first;
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "clock_gettime");
    if (id != CLOCK_TAI && id >= 0) return real(id, t);

    struct timespec m;
    real(CLOCK_MONOTONIC, &m);
    const uint64_t host = (uint64_t)m.tv_sec * 1000000000ull + (uint64_t)m.tv_nsec;
    if (!first) first = host;
    uint64_t ptp = test_ptp_ns(host, env("TEST_PPM"));
    const double jump_s = env("TEST_JUMP_S");
    if (jump_s > 0.0 && (double)(host - first) * 1e-9 > jump_s)
        ptp += (uint64_t)(int64_t)(env("TEST_JUMP_MS") * 1e6);
    t->tv_sec = (time_t)(ptp / 1000000000ull);
    t->tv_nsec = (long)(ptp % 1000000000ull);
    return 0;
}
