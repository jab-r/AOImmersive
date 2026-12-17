#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The sample rate of an RTP stream, from the stream itself: how fast its
 * timestamps count against the arrival of its packets. 44.1 and 48 kHz are
 * 9 % apart, so a few milliseconds of network delay do no harm.
 *
 * Start with all zeros, also after a jump of the stream. */

#include <stdint.h>

struct rate_find {
    int      running;
    uint32_t first_ts, last_ts;
    uint64_t first_ns, last_ns;
};

/* A packet with this timestamp arrived at `at_ns`, on any monotonic clock.
 * Returns the rate in Hz once packets over at least `over_ns` (at most 2 s)
 * agree on one, and then starts afresh; otherwise 0. */
int rate_find_add(struct rate_find *f, uint32_t ts, uint64_t at_ns, uint64_t over_ns);
