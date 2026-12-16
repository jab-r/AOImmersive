/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "host_time.h"

#include <errno.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>

uint64_t host_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void host_wait_until_ns(uint64_t ns)
{
    const struct timespec t = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) { }
}

int host_make_thread_realtime(uint64_t period_ns)
{
    (void)period_ns;
    const struct sched_param p = { .sched_priority = 50 };
    if (sched_setscheduler(0, SCHED_FIFO, &p) != 0) {    /* 0: this thread */
        prctl(PR_SET_TIMERSLACK, 1ul, 0ul, 0ul, 0ul);    /* at least wake on time */
        return -1;
    }
    mlockall(MCL_CURRENT);    /* the audio buffer must not be paged out */
    return 0;
}
