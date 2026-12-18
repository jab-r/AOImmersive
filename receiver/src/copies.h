#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Two copies of every stream, taking different ways through the network
 * (SMPTE ST 2022-7, seamless protection switching).
 *
 * The copies of a packet have the same RTP header and payload, and differ
 * only in where they are sent. join.h puts samples in their place by
 * timestamp whichever copy brings them, so what is left to do here is to
 * tell a copy from another stream that happens to be at that address, and
 * to count what each way loses.
 *
 * The standard has no way of saying that a stream has a copy; that is left
 * to a description of the stream, which this project's Linux sender does not
 * publish. So a receiver listens where the copy would be (rtp_copy_group()
 * in rtp.h) and takes what arrives there as a copy once it has seen it carry
 * the same SSRC as the stream itself. Where the user has said where the
 * copies are, they are taken at once, so that a receiver can start while
 * the first way is down. */

#include <stdint.h>

#define COPIES_MAX_STREAMS 64
#define COPIES_QUIET_NS    1000000000ull    /* without a packet: that way is down */

struct copies_way {
    int      known;
    uint32_t ssrc;
    uint16_t seq;          /* of the newest packet */
    uint64_t heard_ns;
};

struct copies {
    int               streams;
    int               trusted;                        /* the user said where the copies are */
    struct copies_way way[COPIES_MAX_STREAMS][2];
    uint8_t           is_copy[COPIES_MAX_STREAMS];    /* seen with the stream's SSRC */
    uint64_t          packets[2];                     /* taken, the first and the second way */
    uint64_t          lost[2];                        /* missing in the sequence numbers of each */
    uint64_t          strangers;                      /* came the second way and were no copies */
};

void copies_init(struct copies *c, int streams, int trusted);

/* A packet of `stream` came the first way (second = 0) or the second. Returns
 * 1 if it is to be played, 0 if it is not a copy of that stream. `now_ns` is
 * any monotonic clock. */
int copies_take(struct copies *c, int stream, int second, uint32_t ssrc, uint16_t seq, uint64_t now_ns);

/* Which ways bring packets now: 1 the first, 2 the second, 3 both. */
int copies_up(const struct copies *c, uint64_t now_ns);
