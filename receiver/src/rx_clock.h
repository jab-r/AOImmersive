#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The time that playout follows: the best of what this receiver has.
 *
 *   PTP       the system's CLOCK_TAI, kept on the grandmaster's time by
 *             ptp4l and phc2sys. Microseconds.
 *   SENDER    the sender's PTP time, asked for over the network (unicast.h).
 *             For Wi-Fi. Good to a fraction of the round trip.
 *   ARRIVAL   worked out from the stream itself: the packets that arrive
 *             soonest after their timestamps show what time it is at the
 *             sender, less the network's delay. Needs nothing but the
 *             stream.
 *
 * Whichever it is, if its readings stop, time runs on at the learned rate,
 * so playout never stops for want of a clock.
 *
 * "Monotonic" here is CLOCK_MONOTONIC_RAW: NTP changes the rate of the
 * ordinary one at will.
 *
 * In automatic mode PTP is used while it agrees with the stream. CLOCK_TAI
 * cannot say whether anybody is steering it, but the stream shows it: the
 * soonest packets keep arriving the same short time after their timestamps.
 * If that shifts, ARRIVAL takes over, set to the delay seen while PTP was
 * good, so that the change is small; and back again when PTP is.
 *
 *   HOLD      CLOCK_TAI as it ran while PTP was good, carried on by this
 *             machine's crystal. A network that holds PTP's packets for
 *             milliseconds has ptp4l steer the clock after them, by more in
 *             a second than a crystal moves in a day; the crystal cannot
 *             have done that, so it is believed and CLOCK_TAI is not, until
 *             CLOCK_TAI runs steadily again and the stream agrees with it.
 *             The stream's packets are held by the same network then, which
 *             is why ARRIVAL is no help.
 *
 * While PTP is good CLOCK_TAI is used as it is: HOLD only watches. */

#include <stddef.h>
#include <stdint.h>

/* A clock that runs steadily, learned from noisy readings: a Kalman filter
 * for its offset and rate. Each reading counts for as much as it is worth. */
struct steady {
    int      valid;
    uint64_t t0_ns, time_ns;    /* it was time_ns at monotonic t0_ns */
    double   rate;              /* how much faster than the monotonic clock */
    double   p00, p01, p11;     /* variances of time and rate, in ns */
    int      misfits;           /* readings in a row that cannot be noise */
};

enum rx_clock_source { RX_CLOCK_NONE, RX_CLOCK_PTP, RX_CLOCK_SENDER, RX_CLOCK_ARRIVAL, RX_CLOCK_HOLD };

#define RX_CLOCK_SNAPS 16

struct rx_clock {
    /* Set before use, after rx_clock_init(). */
    int      automatic;         /* PTP or ARRIVAL, as above */
    uint64_t (*tai)(uint64_t mono_ns);    /* CLOCK_TAI at a monotonic time */
    int      no_ptp;            /* ...which nothing keeps on PTP time: never play by it */

    enum rx_clock_source source;    /* NONE: no time yet */
    unsigned changes;           /* of source */
    int      rate_hz;
    int64_t  link_ns;

    /* SENDER */
    struct steady net;
    uint64_t net_open_ns;       /* start of the window; 0: none */
    uint64_t net_rtt_ns;        /* the quickest exchange of the window ... */
    uint64_t net_mono_ns, net_ptp_ns;    /* ... and its reading */
    double   rtt_floor_ns;
    int      net_n;             /* readings so far, up to a few */
    uint64_t reply_ns;          /* last reply */
    uint32_t epoch;

    /* ARRIVAL, and the watch on PTP */
    struct steady arr;
    uint64_t win_open_ns;
    int64_t  win_lead_ns;       /* the soonest packet of the window */
    uint64_t win_mono_ns, win_ts_ns;
    int64_t  win_age_ns;        /* its age by CLOCK_TAI */
    uint64_t packet_ns;         /* last packet */
    int64_t  tai_off_ns;        /* CLOCK_TAI less the monotonic clock, then */
    double   base_age_ns;       /* age of the soonest packets while PTP is good */
    int      base_n;
    int      votes;             /* windows in a row that speak for a change */

    /* HOLD, and its watch on CLOCK_TAI */
    struct steady sys;          /* CLOCK_TAI by the crystal, while PTP is good */
    struct steady snap[RX_CLOCK_SNAPS];    /* as it was in the seconds before */
    int      snap_i, sys_n;     /* readings in it, up to a few */
    uint64_t watch_ns, sys_open_ns;        /* last look; start of the window */
    uint64_t hold_ns;           /* since when */
    uint64_t held_ns;           /* how long the last one was that ended with PTP; 0: none */
    int64_t  held_dev_ns;       /* CLOCK_TAI ahead of the held time when it ended */
    int64_t  dev_ns, run_dev_ns;           /* CLOCK_TAI ahead of the held time: now, and when it became steady */
    int64_t  win_dev_ns;        /* the same at the soonest packet of the window */
    int      steady_n;          /* windows in a row in which CLOCK_TAI ran as a crystal does */
    int64_t  step_ns;           /* how far it moved against the held time in the last one */
    int      even_n;            /* windows in a row in which it moved as far as in the one before */
    int      against, astray;   /* windows in which the stream disagreed with CLOCK_TAI though steady, and with the held time */
};

void rx_clock_init(struct rx_clock *c, enum rx_clock_source source, int rate_hz, int64_t link_ns);

/* Call often, packets or none: it watches CLOCK_TAI. */
void rx_clock_tick(struct rx_clock *c, uint64_t mono_ns);

/* An audio packet with this timestamp arrived at `mono_ns`. */
void rx_clock_packet(struct rx_clock *c, uint32_t ts, uint64_t mono_ns);

/* The stream's timestamps jumped. */
void rx_clock_stream_jumped(struct rx_clock *c);

/* A reply to a request sent at t1 arrived at t4 (monotonic); the sender's
 * PTP time was t2 when the request reached it and t3 when it replied. */
void rx_clock_reply(struct rx_clock *c, uint64_t t1, uint64_t t2, uint64_t t3,
                    uint64_t t4, uint32_t epoch);

/* Whether there is a time to play by. */
int rx_clock_ready(const struct rx_clock *c);

/* That time, in TAI nanoseconds, at a monotonic time. */
uint64_t rx_clock_at(const struct rx_clock *c, uint64_t mono_ns);

/* For people: the source, how far it can be trusted, and for how long it
 * has been running without readings. */
void rx_clock_describe(const struct rx_clock *c, uint64_t mono_ns, char *out, size_t len);
