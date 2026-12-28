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

#include "unicast.h"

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
 * or on the usual one if that is 0. It can be sent with as well, by both
 * ways. Returns -1 with errno set. */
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
    char id[20];               /* which receiver this is: the same at every start, see endpoint_id() */
    int  channels;             /* that its DAC has; 0 if it does not say */
    char sync[12];             /* how it keeps step: "resample", "clock" or "none" */
    char label[32];            /* what its owner calls it, if anything; see announce_label() */
    int  given;                /* its speakers were said to it; if not, it took what there was */
    int  native_dsd;           /* it takes DSD as it is in the packets (dsd_wire.h), not only as DoP */
    int  dop;                  /* it gives its DAC DSD as DoP where the DAC has no DSD format of its own */
    char dop_by[8];            /* why, or why not: "set" (it was told), "tried" or "kernel" (dop_dacs.h); else "" */
    char dsd[12];              /* of a DSD stream: "bit" (played bit for bit), "made" (made anew to keep step),
                                * "silent" (the DAC cannot play it); else "" */
    int  has_health;           /* what follows is known */
    struct endpoint_health {
        uint64_t underruns;    /* times the DAC ran out of audio, since it started */
        uint64_t restarts;     /* times it began again on the timeline */
        uint64_t mended_ms;    /* of missing_ms: carried on over the gap, not silence */
        int  late_us;          /* the latest a packet came after its timestamp, of late; -1 if not known */
        int  has_err;          /* the three below were measured */
        int  err_us;           /* how far the DAC is from where it should be: the mean of ten seconds */
        int  jitter_us;        /* and by how much that varied */
        int  trim_ppb;         /* the correction for the DAC's crystal, in parts per 1e9 */
        int  locked;           /* it holds the phase */
    } health;
};

/* Sent to the address and port that a receiver's line came from. A receiver
 * that was started with a file to keep settings in takes them as its own
 * from then on. Only from its own network.
 *
 * For all the receivers of a room, the delay they play with:
 *   aoimmersive-set-1 {"card":"desk","link_offset_ms":500}
 * For one receiver, by its id, any of: the room it is in ("" for none), the
 * speaker on each channel of its DAC, with "-" for a channel that stays
 * silent ("" for none said), a name for it, whether it plays at its DAC's
 * own speed, and the delay:
 *   aoimmersive-set-1 {"to":"3f9c0a1b22d4e871","room":"theatre","speakers":"L,R,-,-",
 *                      "label":"front","one_dac":false,"link_offset_ms":300}
 * A receiver that is in no room yet is given one this way. And to find out
 * which box it is, and which of its outputs is which:
 *   aoimmersive-set-1 {"to":"3f9c0a1b22d4e871","identify":true} */
#define SET_WORD          "aoimmersive-set-1 "
#define SET_EVERY_NS      3000000000ull        /* a receiver takes none sooner after its start */

struct set_msg {
    double link_offset_ms;     /* 0: not said */
    int    has_speakers;
    char   speakers[160];
    int    has_room;
    char   room[32];
    int    has_label;
    char   label[32];
    int    one_dac;            /* 1, 0, or -1: not said */
    int    dop;                /* its DAC takes DSD as DoP: 1, 0, -2: go by what is known of the DAC; -1: not said */
    int    identify;
};

/* What such a message asks of the receiver `me`. Returns 1, or 0 if it is
 * none, not for this receiver, or asks what cannot be: a delay out of range,
 * a speaker's name that is not letters and digits, one named twice, or more
 * of them than the DAC has channels, a room's name that is none. */
int set_get(const char *msg, size_t len, const struct endpoint *me, struct set_msg *out);

/* The id of the receiver that plays to `dac` on this machine: 16 hex digits
 * made of the machine's own id and the DAC's name, from which neither can be
 * read. */
void endpoint_id(char out[20], const char *dac);

/* The line for it. Returns its length, at most DISCOVER_MAX. */
size_t endpoint_put(char out[DISCOVER_MAX + 1], const struct endpoint *e);

/* Of such a line, what a sender goes by: `id`, `card`, `sender` and
 * `native_dsd`; the rest of `e` is zero. Returns 1, or 0 if it is no such
 * line or says no id. */
int endpoint_get(const char *msg, size_t len, struct endpoint *e);

/* Say it every two seconds from a thread of its own, until announce_stop().
 * The strings are taken from `e`, and again with announce_text() when they
 * are known better; the rest is kept up with the calls below, which cost
 * next to nothing. Returns 0, or -1 if it cannot. */
int announce_start(const struct endpoint *e);
void announce_text(const struct endpoint *e);
/* The label is not among them: it is kept up with this, from any thread. */
void announce_label(const char *label);
/* From now on a SET_WORD message for this receiver calls set(), from the
 * thread that announces. */
void announce_settable(void (*set)(const struct set_msg *m));
void announce_packet(uint64_t mono_ns);        /* one arrived, by CLOCK_MONOTONIC_RAW */
void announce_state(int rate_hz, uint64_t missing_ms, const char *clock);
/* How it is doing. Never waits: what it cannot take at once it takes the next time. */
void announce_health(const struct endpoint_health *h);
void announce_stop(void);

/* What a sender's streams carry, said by it to everyone a few times a second
 * and at once when it changes, as a line of text like the others:
 *
 *   aoimmersive-format-1 {"card":"desk","group":"239.69.4.10","serial":7,
 *                         "channels":2,"kind":"dop","rate":176400,"from":123456}
 *
 * "group" is that of its first stream and "channels" how many streams
 * follow it, by which a receiver finds the line of the sender whose streams
 * it listens to: a room may be at a second sender, with streams of its own.
 * "kind" is "pcm", "dop" or "dsd"; "dsd" has
 * "dsd_bytes", the bytes of a channel in a frame (dsd_wire.h), and "rate" is
 * then that of those frames. "from" is the RTP timestamp of the first packet
 * of this format, once it is sent. A receiver that hears nothing of the kind
 * looks at the samples, as it must with another maker's sender.
 *
 * "kind" is "unknown" where the sender does not know it itself, as of a PCM
 * file at a rate that DoP has, which may hold DoP: that takes back what was
 * said before, at once, where saying nothing would leave it believed for
 * FORMAT_FRESH_NS. A sender says its line while its packets go out and for
 * FORMAT_AFTER_NS after the last, which is longer than its pause before
 * another format; then "unknown" for as long again, and after that nothing,
 * so that one that has stopped does not speak of what it last played. */
#define FORMAT_WORD       "aoimmersive-format-1 "
#define FORMAT_EVERY_NS   250000000ull
#define FORMAT_FRESH_NS   2000000000ull        /* older than this, a line says nothing */
#define FORMAT_AFTER_NS   1000000000ull        /* said for this long after the last packet */

struct format_msg {
    char             card[UNICAST_NAME];
    struct in_addr   group;
    int              channels;
    uint32_t         serial;
    enum stream_kind kind;
    int              rate_hz;
    int              dsd_bytes;
    int              from_known;
    uint32_t         from_ts;
};

/* KIND_NONE is "unknown". */
size_t format_put(char out[DISCOVER_MAX + 1], const struct format_msg *f);
/* Returns 1, or 0 if it is not such a message. */
int format_get(const char *msg, size_t len, struct format_msg *f);

/* A receiver that listens to streams: announce_hear() below has the thread
 * keep the last line of the sender whose streams include the one to this
 * group, and whose card this is unless `card` is empty, and
 * announce_format() gives it while it is fresh: 1, or 0 if there is none.
 * Its kind is KIND_NONE if the sender said that it does not know. Like a
 * SET_WORD message, a line counts only from a network this machine is on:
 * a receiver goes silent for what the line says the stream is not. */
void announce_stream(const char *card, struct in_addr group);
int announce_format(struct format_msg *f);

/* Whether it is alone with its card. announce_hear() has the same thread
 * listen, on the network of that address, to what other receivers say;
 * announce_others() is then 1 if one that plays the same card was heard in
 * the last OTHERS_GONE_NS, 0 if none was and it has listened for as long as
 * two of them take to say it, -2 if it has not yet, and -1 if it cannot
 * know: it does not listen, or has no card that it could be alone with. */
#define OTHERS_GONE_NS    10000000000ull
void announce_hear(struct in_addr on);
int announce_others(void);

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
