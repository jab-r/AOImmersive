#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The pretend PTP time shared by rtp-check and whatever gives the sender its
 * time (ptp-test-master on a Mac, clock_shim.c on Linux): a fixed function
 * of the machine's steady clock, so both agree exactly and the check
 * measures the sender's true timing error. */

#include <math.h>
#include <stdint.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

#define TEST_EPOCH_NS 1796000000123456789ull

static inline uint64_t test_host_ns(void)
{
#ifdef __APPLE__
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}

static inline uint64_t test_ptp_ns(uint64_t host_ns, double ppm)
{
    return TEST_EPOCH_NS + host_ns + (uint64_t)(int64_t)llrint((double)host_ns * ppm * 1e-6);
}
