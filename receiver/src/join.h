#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stddef.h>
#include <stdint.h>

/* Join several RTP streams into one interleaved stream, sample by sample.
 *
 * All streams come from senders on the same PTP timeline, so equal RTP
 * timestamps mean the same instant. Samples are placed by timestamp and
 * come out in order, every channel of a frame carrying the same timestamp.
 *
 * Audio is released as soon as every stream has delivered it. A stream that
 * has fallen silent is waited for once, for hold_ns, and then left out until
 * it sends again, so one dead stream neither stops nor delays the others.
 * Missing samples come out as zeros and are marked, so nothing that follows
 * moves.
 *
 * With one stream of any channel count this is the plain receive path. */

#define JOIN_MAX_STREAMS 64

enum join_result {
    JOIN_OK,
    JOIN_DROPPED,     /* too late, or off the timeline */
    JOIN_COPY,        /* these samples have been received already */
    JOIN_RESTARTED    /* the senders moved to a new timeline; the packet was
                       * taken as its first, and playout must start afresh */
};

struct join;

/* `channels` is per stream; hold_ns is limited to 50 ms. Packets may rightly
 * be late_ns late; only 100 ms beyond that is a jump. NULL on bad arguments
 * or allocation failure. */
struct join *join_create(int streams, int channels, int rate_hz, uint64_t hold_ns, uint64_t late_ns);
void         join_destroy(struct join *j);

/* Keep the newest `frames` back, so that a copy of a lost packet that takes
 * another way through the network (SMPTE ST 2022-7) can still fill the gap.
 * They are let go once no packet has arrived for `quiet_ns`. 0 frames: none
 * are kept, which is how it starts. */
void join_set_window(struct join *j, uint32_t frames, uint64_t quiet_ns);

/* Add one packet: interleaved 24-bit samples in any byte order. `now_ns` is
 * any monotonic clock. */
enum join_result join_push(struct join *j, int stream, uint32_t ts,
                           const uint8_t *data, size_t frames, uint64_t now_ns);

/* Take the next frames, at most `cap`. Returns how many (0: nothing is due),
 * with the timestamp of the first and a bit per stream that is present. The
 * bits are the same for the whole block.
 *
 * `now_ns` should be read before the last packets were collected: then a
 * packet that arrived while this program was not running is never mistaken
 * for a missing one. */
size_t join_pop(struct join *j, uint64_t now_ns, uint8_t *out, size_t cap,
                uint32_t *ts, uint64_t *present);

/* Nanoseconds until join_pop() will have something without another packet:
 * 0 = now, -1 = not until a packet arrives. */
int64_t join_wait_ns(const struct join *j, uint64_t now_ns);

/* A bit for every stream that is currently being waited for. */
uint64_t join_active(const struct join *j);

/* For DoP in S24_3LE, one channel per stream: give missing channels DSD
 * silence under the markers of the channels that are present, so that a DAC
 * stays in DSD mode. */
void join_fill_dop(uint8_t *data, size_t frames, int streams, uint64_t present);
