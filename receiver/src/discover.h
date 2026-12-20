#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Finding each other without an address: what is said to everyone on the
 * networks a machine is on, at one port that every program of ours on a
 * machine listens at together.
 *
 *   A receiver that knows only the name of a sound card sends the "find" of
 *   unicast.h there. Every ravenna-tx --unicast that hears it answers from
 *   its own port with its card, so the answer says where it is.
 *
 *   Every receiver says there every two seconds what it is and how it is
 *   doing, as a line of text: ENDPOINT_WORD, a space, and a JSON object.
 *   Whoever wants to show the receivers of a network listens for that.
 *
 * It is sent as a broadcast and to a multicast group, on every interface,
 * since networks that drop the one often pass the other. It does not cross
 * routers: beyond one network, give the receiver the sender's name. */

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DISCOVER_PORT     5100
#define DISCOVER_GROUP    0xEF450001u          /* 239.69.0.1 */
#define DISCOVER_MAX      1400                 /* bytes of a message */
#define ENDPOINT_WORD     "aoimmersive-endpoint-1"
#define ENDPOINT_EVERY_NS 2000000000ull

/* A socket to send with. Returns -1 with errno set. */
int discover_socket(void);

/* Send to everyone, once by each way on each interface that is up. */
void discover_send(int fd, const void *msg, size_t len);

/* A socket that hears what is sent so, bound together with the others on
 * this machine. The group is joined on the interface with the address `on`,
 * or on the usual one if that is 0. Returns -1 with errno set. */
int discover_listen(struct in_addr on);

/* Whether `other` is on the network of this machine's address `mine`. */
int discover_same_net(struct in_addr mine, struct in_addr other);

/* What a receiver says of itself. Empty strings are left out. */
struct endpoint {
    char name[64];             /* of the machine */
    char dac[64];
    char card[32];             /* of the sender, if the receiver asked for it by name */
    char speakers[160];        /* "L,R", if it knows them */
    char groups[400];          /* "239.69.1.10,239.69.1.11" */
    char sender[64];           /* HOST:PORT that it asks, if it does */
    int  rate_hz;
    int  receiving;            /* packets are arriving */
    uint64_t missing_ms;       /* audio that did not arrive, since it started */
    uint64_t up_s;
    char clock[16];            /* "PTP", "sender", "arrival" or "" */
    double link_offset_ms;     /* the delay it plays with; 0 if not known yet */
    int  settable;             /* it takes SET_WORD messages and keeps what they say */
};

/* Sent to the address and port that a receiver's line came from:
 *   aoimmersive-set-1 {"card":"desk","link_offset_ms":500}
 * A receiver of that room which was started with a file to keep it in takes
 * the delay as its own from then on. Only from its own network. */
#define SET_WORD          "aoimmersive-set-1 "
#define SET_EVERY_NS      3000000000ull        /* a receiver takes none sooner after its start */

/* What such a message asks, or 0 if it is none, or not for `card`. */
double set_get(const char *msg, size_t len, const char *card);

/* The line for it. Returns its length, at most DISCOVER_MAX. */
size_t endpoint_put(char out[DISCOVER_MAX + 1], const struct endpoint *e);

/* Say it every two seconds from a thread of its own, until announce_stop().
 * The strings are taken from `e`, and again with announce_text() when they
 * are known better; the rest is kept up with the calls below, which cost
 * next to nothing. Returns 0, or -1 if it cannot. */
int announce_start(const struct endpoint *e);
void announce_text(const struct endpoint *e);
/* From now on a SET_WORD message for this receiver's room calls set(ms),
 * from the thread that announces. */
void announce_settable(void (*set)(double ms));
void announce_packet(uint64_t mono_ns);        /* one arrived, by CLOCK_MONOTONIC_RAW */
void announce_state(int rate_hz, uint64_t missing_ms, const char *clock);
void announce_stop(void);

/* The same thread watches the loop that does the work: announce_alive() is
 * called on every turn of it, and when none has come for limit_s seconds,
 * stuck(seconds) is called, once, from that thread. Time that the whole
 * machine slept is not counted. A send has been seen never to return on a
 * Mac that had just woken; nothing else notices that. */
void announce_alive(void);
void announce_watch(double limit_s, void (*stuck)(double s));

#ifdef __cplusplus
}
#endif
