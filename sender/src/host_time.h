#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* What the sender needs from the operating system's clock and scheduler:
 * mac/src/host_time_mac.c and sender/linux/host_time_linux.c. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A clock that never jumps, in nanoseconds. */
uint64_t host_now_ns(void);

/* Sleep until host_now_ns() reaches `ns`. */
void host_wait_until_ns(uint64_t ns);

/* Real-time scheduling for the calling thread, which wakes every
 * `period_ns`. Returns 0, or -1 if the system refused. */
int host_make_thread_realtime(uint64_t period_ns);

#ifdef __cplusplus
}
#endif
