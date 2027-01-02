#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* RTP output: one mono L24 stream per channel, one multicast group each.
 *
 * All channels of a packet time carry the same RTP timestamp, which is what
 * keeps the speakers in phase with each other.
 *
 * Every packet can be sent twice (SMPTE ST 2022-7): the copy has the same
 * RTP header and payload, and goes to another group, from another interface
 * if there is one. A receiver takes whichever arrives.
 *
 * With a TTL of 0 the packets stay on this machine, for the programs on it
 * that have joined the groups. */

#include <netinet/in.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTP_OUT_MAX_CH      64
#define RTP_OUT_MAX_FRAMES  384   /* 1 ms at 384 kHz; twice that is too big for a packet */
#define RTP_OUT_HOME_GROUPS 16    /* that one socket is a member of (rtp_out.c); Linux allows it 20 */
#define RTP_OUT_HOMES       (2 * ((RTP_OUT_MAX_CH + RTP_OUT_HOME_GROUPS - 1) / RTP_OUT_HOME_GROUPS))

struct rtp_out {
    int                fd;
    int                channels;
    int                frames;        /* per packet */
    uint8_t            payload_type;
    uint8_t            dsd_payload_type;
    struct sockaddr_in dst[RTP_OUT_MAX_CH];
    int                fd2;           /* for the copies; -1: none, or fd itself */
    struct sockaddr_in dst2[RTP_OUT_MAX_CH];
    uint32_t           ssrc[RTP_OUT_MAX_CH];
    uint16_t           seq;           /* the same on every channel */
    uint64_t           send_errors;
    int                last_errno;    /* of the last failed send */
    uint64_t           copy_errors;   /* the same for the copies */
    int                copy_errno;
    int                home[RTP_OUT_HOMES];   /* Linux, TTL 0: members of the groups, so that packets stay here */
    int                homes;         /* how many of them are open */
};

struct rtp_out_cfg {
    struct in_addr if_addr;       /* local address of the interface */
    struct in_addr first_group;   /* channel i goes to first_group + i */
    int            port;
    int            channels;
    int            frames;
    int            payload_type;
    int            dsd_payload_type;  /* of packets with native DSD */
    int            ttl;
    int            dscp;
    int            loopback;      /* also deliver to this machine */
    int            copies;        /* send every packet a second time, */
    struct in_addr first_group2;  /* channel i to first_group2 + i, */
    struct in_addr if_addr2;      /* from this interface; 0: the same one */
};

/* Returns 0, or -1 with errno set. */
int rtp_out_open(struct rtp_out *o, const struct rtp_out_cfg *cfg);
void rtp_out_close(struct rtp_out *o);

/* Send one packet per channel. payload[i] is frames * 3 bytes of big-endian
 * L24 for channel i. */
void rtp_out_send(struct rtp_out *o, uint32_t timestamp,
                  const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3]);

/* The same for payloads that are DoP, sent as the DSD in them (dsd_wire.h):
 * two bytes for each frame, under the other payload type. `timestamp` is
 * that of the native stream. */
void rtp_out_send_dsd(struct rtp_out *o, uint32_t timestamp,
                      const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3]);

#ifdef __cplusplus
}
#endif
