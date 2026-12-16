/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "host_time.h"

#include <mach/mach_init.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>

static mach_timebase_info_data_t timebase(void)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);    /* the system caches this */
    return tb;
}

uint64_t host_now_ns(void)
{
    const mach_timebase_info_data_t tb = timebase();
    return mach_absolute_time() * tb.numer / tb.denom;
}

void host_wait_until_ns(uint64_t ns)
{
    const mach_timebase_info_data_t tb = timebase();
    mach_wait_until(ns * tb.denom / tb.numer);
}

int host_make_thread_realtime(uint64_t period_ns)
{
    const mach_timebase_info_data_t tb = timebase();
    thread_time_constraint_policy_data_t p;
    p.period = (uint32_t)(period_ns * tb.denom / tb.numer);
    p.computation = p.period / 5;
    p.constraint = p.period / 2;
    p.preemptible = 1;
    return thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                             (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT)
        == KERN_SUCCESS ? 0 : -1;
}
