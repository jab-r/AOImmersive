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
 * asked for interleaved in one stream, in the order asked. */

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UNICAST_PORT          5104
#define UNICAST_MAX_CH        64
#define UNICAST_MAX_MSG       (24 + 4 * UNICAST_MAX_CH)
#define UNICAST_ASK_NS        125000000ull     /* between requests */
#define UNICAST_TIMEOUT_NS    3000000000ull    /* sender: no request, stop */
#define UNICAST_MAX_PAYLOAD   1400             /* bytes of audio in a packet */

enum unicast_status {
    UNICAST_OK,
    UNICAST_NOT_READY,     /* the sender has no PTP time yet */
    UNICAST_NO_CHANNEL,    /* a group asked for is not one it sends */
    UNICAST_FULL           /* too many receivers */
};

struct unicast_request {
    int            bye;    /* stop sending */
    uint32_t       seq;
    uint32_t       cookie; /* from the last reply; 0 at first */
    uint64_t       t1_ns;  /* receiver's own clock */
    int            channels;
    struct in_addr group[UNICAST_MAX_CH];    /* names the channels */
};

struct unicast_reply {
    enum unicast_status status;
    uint32_t seq;
    uint32_t cookie;
    uint32_t epoch;        /* changes when the sender's time may have jumped */
    uint32_t rate_hz;
    uint64_t t1_ns;        /* copied from the request */
    uint64_t t2_ns, t3_ns; /* PTP time */
};

/* Return the length of the message. */
size_t unicast_put_request(uint8_t out[UNICAST_MAX_MSG], const struct unicast_request *r);
size_t unicast_put_reply(uint8_t out[UNICAST_MAX_MSG], const struct unicast_reply *r);

/* Return 0, or -1 if it is not such a message. RTP never passes for one. */
int unicast_get_request(const uint8_t *p, size_t len, struct unicast_request *r);
int unicast_get_reply(const uint8_t *p, size_t len, struct unicast_reply *r);

#ifdef __cplusplus
}
#endif
