#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The pretend PTP time shared by ptp-test-master and rtp-check: a fixed
 * function of mach_absolute_time, so both programs agree exactly and the
 * check measures the sender's true timing error. */

#include <mach/mach_time.h>
#include <math.h>
#include <stdint.h>

#define TEST_EPOCH_NS 1796000000123456789ull

static inline uint64_t test_host_ns(void)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

static inline uint64_t test_ptp_ns(uint64_t host_ns, double ppm)
{
    return TEST_EPOCH_NS + host_ns + (uint64_t)(int64_t)llrint((double)host_ns * ppm * 1e-6);
}
