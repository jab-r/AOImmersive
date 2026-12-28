#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The messages between ravenna-rx --from and ravenna-tx --unicast.
 *
 * Wi-Fi loses multicast and holds it back, but repeats ordinary one-to-one
 * packets until they arrive. So a receiver can ask the sender for its own
 * copy of the channels it plays. It asks several times a second, and each
 * answer also carries the sender's PTP time, as in NTP:
 *
 *   receiver                        sender
 *     t1  --- request (channels) -->  t2
 *     t4  <-- reply (t1, t2, t3) ---  t3
 *         <-- RTP packets ----------
 *
 * The sender goes on sending while requests keep coming. It starts only
 * after a request has returned the cookie of an earlier reply, so a forged
 * source address cannot point the audio at somebody else.
 *
 * The audio is ordinary RTP (L24) from the same port, with all the channels
 * asked for interleaved in one stream, in the order asked.
 *
 * DSD is sent as DoP in that L24, or as it is (dsd_wire.h) to a receiver
 * that says it takes that. A sender from before this would read the saying
 * as "stop", so a receiver says it only once a reply has shown that the
 * sender knows it; and such a reply says which of the two is being sent.
 *
 * A sender with several sound cards runs a ravenna-tx for each, at the ports
 * from UNICAST_PORT up. "Find" asks one of them for the name of its card and
 * the group of each speaker. The question is as long as the longest answer,
 * so a forged source address gains nothing.
 *
 * A room is its receivers', and several senders may have it: the players of
 * two machines. Its receivers are with the one that plays. An answer to
 * "find" says when its sender has had nothing but silence to send for
 * UNICAST_IDLE_NS, and a receiver whose sender says so goes to another
 * sender of the room that does not. One that plays keeps its receivers. */

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UNICAST_PORT          5104
#define UNICAST_MAX_CH        64
#define UNICAST_PORTS         20               /* that a card can be at */
#define UNICAST_NAME          16               /* of a card, with the final 0 */
#define UNICAST_SPEAKER       8                /* likewise */
#define UNICAST_MAX_CARD      (12 + UNICAST_NAME + (4 + UNICAST_SPEAKER) * UNICAST_MAX_CH)
#define UNICAST_MAX_MSG       (24 + 4 * UNICAST_MAX_CH)
#define UNICAST_ASK_NS        125000000ull     /* between requests */
#define UNICAST_TIMEOUT_NS    3000000000ull    /* sender: no request, stop */
#define UNICAST_IDLE_NS       5000000000ull    /* sender: silence for this long, its receivers may go */
#define UNICAST_MAX_PAYLOAD   1400             /* bytes of audio in a packet */

enum unicast_status {
    UNICAST_OK,
    UNICAST_NOT_READY,     /* the sender has no PTP time yet */
    UNICAST_NO_CHANNEL,    /* a group asked for is not one it sends */
    UNICAST_FULL           /* too many receivers */
};

struct unicast_request {
    int            bye;    /* stop sending */
    int            native; /* takes DSD as it is; only to a sender whose reply had `knows` */
    uint32_t       seq;
    uint32_t       cookie; /* from the last reply; 0 at first */
    uint64_t       t1_ns;  /* receiver's own clock */
    int            channels;
    struct in_addr group[UNICAST_MAX_CH];    /* names the channels */
};

/* What a stream carries, said by its sender so that no receiver has to tell
 * it from the samples: in the replies below, and to those who listen to the
 * streams in FORMAT_WORD messages (discover.h). DoP is DSD in L24 samples;
 * KIND_DSD is DSD as it is (dsd_wire.h). */
enum stream_kind { KIND_NONE, KIND_PCM, KIND_DOP, KIND_DSD };

struct unicast_reply {
    enum unicast_status status;
    uint32_t seq;
    uint32_t cookie;
    uint32_t epoch;        /* changes when the sender's time may have jumped */
    uint32_t rate_hz;      /* of the frames that this receiver is sent */
    int      knows;        /* the sender knows `native` in a request */
    int      dsd_bytes;    /* native DSD is sent, with so many bytes of a channel in a frame; 0: L24 */
    int      others;       /* the sender knows of another receiver that plays this card; only with `knows` */
    uint64_t t1_ns;        /* copied from the request */
    uint64_t t2_ns, t3_ns; /* PTP time */
    /* What this receiver is sent, at the end of the message, where a receiver
     * from before it does not look; KIND_NONE from a sender from before it. */
    enum stream_kind kind;
    uint32_t serial;       /* goes up whenever the kind or the rate changes */
    int      from_known;   /* the first packet of this format has been sent, */
    uint32_t from_ts;      /* ... with this RTP timestamp */
};

struct unicast_card {
    uint32_t       seq;    /* copied from the question */
    char           name[UNICAST_NAME];       /* "" if it sends files */
    int            idle;   /* nothing to play at the moment */
    int            channels;
    struct in_addr group[UNICAST_MAX_CH];
    char           speaker[UNICAST_MAX_CH][UNICAST_SPEAKER];
};

/* Return the length of the message. */
size_t unicast_put_request(uint8_t out[UNICAST_MAX_MSG], const struct unicast_request *r);
size_t unicast_put_reply(uint8_t out[UNICAST_MAX_MSG], const struct unicast_reply *r);

/* Return 0, or -1 if it is not such a message. RTP never passes for one. */
int unicast_get_request(const uint8_t *p, size_t len, struct unicast_request *r);
int unicast_get_reply(const uint8_t *p, size_t len, struct unicast_reply *r);

size_t unicast_put_find(uint8_t out[UNICAST_MAX_CARD], uint32_t seq);
size_t unicast_put_card(uint8_t out[UNICAST_MAX_CARD], const struct unicast_card *c);
int unicast_get_find(const uint8_t *p, size_t len, uint32_t *seq);
int unicast_get_card(const uint8_t *p, size_t len, struct unicast_card *c);

/* The groups of the speakers in "L,R,-,C", which says what is on each channel
 * of a DAC, or of all if `speakers` is NULL. "-" is a channel that stays
 * silent, and so is, if `lenient`, a speaker that the card does not have.
 * `chan` gets for each channel of the DAC which of the groups is on it, or
 * -1, and `wide` how many channels that makes; both may be NULL. Returns how
 * many groups, which may be none, or -1 if the list cannot be. */
int unicast_card_map(const struct unicast_card *c, const char *speakers, int lenient,
                     struct in_addr group[UNICAST_MAX_CH], signed char chan[UNICAST_MAX_CH], int *wide);
/* The same without silent channels: -1 if the card does not have a speaker. */
int unicast_card_pick(const struct unicast_card *c, const char *speakers,
                      struct in_addr group[UNICAST_MAX_CH]);

#ifdef __cplusplus
}
#endif
