/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rx_clock.h"

#include "rtp.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MS               1000000ll
#define NET_WINDOW_NS    (2000 * (uint64_t)MS)    /* take the best exchange of each */
#define NET_FIRST_NS     (500 * (uint64_t)MS)
#define NET_SETTLE       4              /* readings before the quickest is known */
#define READING_NS       50e3           /* noise of the best reading there is */
#define RATE_SPREAD      100e-6         /* crystals are within this */
#define RATE_WANDER      2e-8           /* change of rate in a second */
#define MISFIT_SIGMAS    6.0
#define MISFITS          4
#define ARR_WINDOW_NS    (1000 * (uint64_t)MS)
#define ARR_FIRST_NS     (250 * (uint64_t)MS)
#define AGE_MIN_NS       (-1 * MS)      /* a packet cannot be much younger than this */
#define AGE_MAX_NS       (5 * MS)       /* nor, on a wire, the soonest much older */
#define AGE_SHIFT_NS     (1.0 * MS)     /* PTP is off if the age moves this far ... */
#define AGE_BACK_NS      (0.5 * MS)     /* ... and good again within this */
#define STEP_NS          (5 * MS)
#define BASE_WINDOWS     10
#define VOTES_LEAVE      3
#define VOTES_RETURN     5
#define HOLDOVER_NS      (5000 * (uint64_t)MS)
#define SYS_WINDOW_NS    (1000 * (uint64_t)MS)
#define SYS_READING_NS   85e3           /* six of them are the next: a misfit is a reason to hold */
#define HOLD_TRIP_NS     500000ll       /* CLOCK_TAI this far from where the crystal has it: not the crystal */
#define SYS_SETTLE       10             /* readings before its rate is known */
#define WATCH_NS         (100 * (uint64_t)MS)     /* between looks without packets */
#define WATCH_LOST_NS    (5000 * (uint64_t)MS)    /* not looked for this long: start again */
#define STEADY_STEP_NS   250000ll       /* from one second to the next, and ... */
#define STEADY_DRIFT_NS  300000ll       /* ... in all, for CLOCK_TAI to count as steady */
#define HOLD_RETURN      30             /* such seconds in a row */
#define EVEN_NS          100000ll       /* a second like the one before: nobody is steering it about */
#define EVEN_WINDOWS     5
#define HOLD_ASTRAY      60             /* seconds of the stream against the held time */
#define QUIET_NS         (2000 * (uint64_t)MS)    /* no packet for this long: no stream to ask */

void rx_clock_init(struct rx_clock *c, enum rx_clock_source source, int rate_hz, int64_t link_ns)
{
    memset(c, 0, sizeof(*c));
    c->source = source;
    c->rate_hz = rate_hz;
    c->link_ns = link_ns;
}

/* ---- a steady clock ---------------------------------------------------- */

static uint64_t steady_at(const struct steady *s, uint64_t mono_ns)
{
    const double dt = (double)(int64_t)(mono_ns - s->t0_ns);
    return s->time_ns + (mono_ns - s->t0_ns) + (uint64_t)(int64_t)llrint(dt * s->rate);
}

/* It was `time_ns` at `mono_ns`, give or take `sigma_ns`. */
static void steady_add(struct steady *s, uint64_t mono_ns, uint64_t time_ns, double sigma_ns)
{
    const double r = sigma_ns * sigma_ns;
    if (s->valid) {
        const double dt = (double)(int64_t)(mono_ns - s->t0_ns);
        if (dt <= 0.0) return;
        const double q = RATE_WANDER * RATE_WANDER * dt * 1e-9;
        s->time_ns = steady_at(s, mono_ns);
        s->t0_ns = mono_ns;
        s->p00 += dt * (2.0 * s->p01 + dt * (s->p11 + q / 3.0));
        s->p01 += dt * (s->p11 + q / 2.0);
        s->p11 += q;
        const double off = (double)(int64_t)(time_ns - s->time_ns), v = s->p00 + r;
        if (off * off <= MISFIT_SIGMAS * MISFIT_SIGMAS * v) {
            const double k0 = s->p00 / v, k1 = s->p01 / v;
            s->time_ns += (uint64_t)(int64_t)llrint(k0 * off);
            s->rate += k1 * off;
            s->p11 -= k1 * s->p01;
            s->p01 -= k0 * s->p01;
            s->p00 -= k0 * s->p00;
            s->misfits = 0;
            return;
        }
        if (++s->misfits < MISFITS) return;
    }
    /* The first reading, or the clock was set. The rate is still the best
     * guess. */
    s->valid = 1;
    s->t0_ns = mono_ns;
    s->time_ns = time_ns;
    s->p00 = r;
    s->p01 = 0.0;
    s->p11 = RATE_SPREAD * RATE_SPREAD;
    s->misfits = 0;
}

static void become(struct rx_clock *c, enum rx_clock_source s)
{
    if (c->source == s) return;
    c->held_ns = 0;
    if (c->source == RX_CLOCK_HOLD && s == RX_CLOCK_PTP) {
        c->held_ns = c->watch_ns - c->hold_ns;
        c->held_dev_ns = c->dev_ns;
    }
    c->source = s;
    c->changes++;
    c->votes = 0;
    c->against = c->astray = c->steady_n = c->even_n = 0;
    if (s == RX_CLOCK_PTP) {
        /* Learn CLOCK_TAI anew, wherever it is now; the rate is kept. */
        c->sys.valid = 0;
        c->sys_n = 0;
        c->sys_open_ns = 0;
        memset(c->snap, 0, sizeof(c->snap));
    }
}

/* ---- CLOCK_TAI against the crystal ------------------------------------- */

static int can_hold(const struct rx_clock *c)
{
    return c->sys.valid && c->sys_n >= SYS_SETTLE;
}

/* From here on, CLOCK_TAI's course as it was before the last seconds, which
 * may have begun to go wrong already. */
static void hold(struct rx_clock *c, uint64_t mono_ns, uint64_t tai)
{
    for (int k = 0; k < RX_CLOCK_SNAPS; k++) {
        const struct steady *o = &c->snap[(c->snap_i + k) % RX_CLOCK_SNAPS];
        if (o->valid) { c->sys = *o; break; }
    }
    c->hold_ns = mono_ns;
    c->dev_ns = c->run_dev_ns = (int64_t)(tai - steady_at(&c->sys, mono_ns));
    c->sys_open_ns = mono_ns;
    become(c, RX_CLOCK_HOLD);
}

/* It is `tai` at `mono_ns`. While PTP is good this learns how CLOCK_TAI runs
 * by the crystal; when CLOCK_TAI leaves that course further than a crystal
 * can, the course is held; and while held, it looks for CLOCK_TAI to run
 * steadily again. */
static void watch(struct rx_clock *c, uint64_t mono_ns, uint64_t tai)
{
    if (!c->automatic || c->no_ptp) return;
    /* A packet's time may be a little before the last look's. */
    const int back = mono_ns < c->watch_ns;
    const int lost = !back && c->watch_ns && mono_ns - c->watch_ns > WATCH_LOST_NS;
    if (!back) c->watch_ns = mono_ns;
    if (c->source == RX_CLOCK_PTP) {
        if (lost) {
            c->sys.valid = 0;
            c->sys_n = 0;
            c->sys_open_ns = 0;
        }
        if (c->sys.valid) {
            c->dev_ns = (int64_t)(tai - steady_at(&c->sys, mono_ns));
            if (can_hold(c) && (c->dev_ns > HOLD_TRIP_NS || c->dev_ns < -HOLD_TRIP_NS)) {
                hold(c, mono_ns, tai);
                return;
            }
        }
        if (back || (c->sys_open_ns && mono_ns - c->sys_open_ns < SYS_WINDOW_NS)) return;
        c->sys_open_ns = mono_ns;
        if (c->sys_n >= SYS_SETTLE) {
            c->snap[c->snap_i] = c->sys;
            c->snap_i = (c->snap_i + 1) % RX_CLOCK_SNAPS;
        }
        steady_add(&c->sys, mono_ns, tai, SYS_READING_NS);
        if (c->sys_n < SYS_SETTLE) c->sys_n++;
    } else if (c->source == RX_CLOCK_HOLD) {
        const int64_t dev = (int64_t)(tai - steady_at(&c->sys, mono_ns));
        if (!back && mono_ns - c->sys_open_ns >= SYS_WINDOW_NS) {
            const int64_t step = dev - c->dev_ns, drift = dev - c->run_dev_ns;
            c->sys_open_ns = mono_ns;
            /* Steered after held packets it moves now this way, now that. */
            const int64_t jerk = step - c->step_ns;
            c->even_n = !lost && jerk < EVEN_NS && jerk > -EVEN_NS ? c->even_n + 1 : 0;
            c->step_ns = step;
            if (lost || step > STEADY_STEP_NS || step < -STEADY_STEP_NS
                || drift > STEADY_DRIFT_NS || drift < -STEADY_DRIFT_NS) {
                c->steady_n = 0;
                c->run_dev_ns = dev;
            } else if (c->steady_n < HOLD_RETURN) {
                c->steady_n++;
            }
            c->dev_ns = dev;
            /* With no stream to ask, steadiness has to do. */
            if (c->steady_n >= HOLD_RETURN && mono_ns > c->packet_ns && mono_ns - c->packet_ns > QUIET_NS)
                become(c, RX_CLOCK_PTP);
        }
    }
}

void rx_clock_tick(struct rx_clock *c, uint64_t mono_ns)
{
    if (!c->automatic || c->no_ptp || !c->tai) return;
    if (c->source != RX_CLOCK_PTP && c->source != RX_CLOCK_HOLD) return;
    if (c->watch_ns && mono_ns - c->watch_ns < WATCH_NS) return;
    watch(c, mono_ns, c->tai(mono_ns));
}

/* ---- the sender's clock ------------------------------------------------ */

void rx_clock_reply(struct rx_clock *c, uint64_t t1, uint64_t t2, uint64_t t3,
                    uint64_t t4, uint32_t epoch)
{
    if (t4 < t1 || t3 < t2 || t4 - t1 < t3 - t2) return;
    const uint64_t rtt = (t4 - t1) - (t3 - t2);
    c->reply_ns = t4;
    if (epoch != c->epoch) {
        /* Its time may have jumped: what is in the window is void, and the
         * next reading may move the clock at once. */
        c->epoch = epoch;
        c->net_open_ns = 0;
        c->net.misfits = MISFITS;
    }
    if (!c->net_open_ns) {
        c->net_open_ns = t1;
        c->net_rtt_ns = UINT64_MAX;
    }
    if (rtt < c->net_rtt_ns) {
        c->net_rtt_ns = rtt;
        c->net_mono_ns = t1 + (t4 - t1) / 2;
        c->net_ptp_ns = t2 + (t3 - t2) / 2;
    }
    const uint64_t window = c->net.valid ? NET_WINDOW_NS : NET_FIRST_NS;
    if (t4 - c->net_open_ns < window) return;

    /* The two ways take equally long only when neither had to wait. How much
     * longer than the quickest exchange this one took tells how wrong it can
     * be: by half of that. The floor creeps up in case the path changed. */
    const double best = (double)c->net_rtt_ns;
    c->rtt_floor_ns = c->rtt_floor_ns == 0.0 ? best : fmin(c->rtt_floor_ns * 1.001, best);
    const double wait = c->net_n < NET_SETTLE ? best : best - c->rtt_floor_ns;
    if (c->net_n < NET_SETTLE) c->net_n++;
    steady_add(&c->net, c->net_mono_ns, c->net_ptp_ns, hypot(READING_NS, wait / 2.0));
    c->net_open_ns = 0;
}

/* ---- the stream's own packets ------------------------------------------ */

static int plausible(const struct rx_clock *c, int64_t age_ns)
{
    return age_ns >= AGE_MIN_NS && age_ns < AGE_MAX_NS && age_ns < c->link_ns;
}

/* One window's verdict on CLOCK_TAI. */
static void judge_ptp(struct rx_clock *c, uint64_t mono_ns, uint64_t tai)
{
    const double moved = fabs((double)c->win_age_ns - c->base_age_ns);
    if (c->source == RX_CLOCK_PTP) {
        const int bad = !plausible(c, c->win_age_ns) || (c->base_n == BASE_WINDOWS && moved > AGE_SHIFT_NS);
        c->votes = bad ? c->votes + 1 : 0;
        if (!bad && c->base_n < BASE_WINDOWS) {
            c->base_n++;
            c->base_age_ns += ((double)c->win_age_ns - c->base_age_ns) / c->base_n;
        }
        /* The stream and CLOCK_TAI have parted. If it is the network holding
         * packets, the stream's are late before PTP's have moved the clock
         * far, and the stream is the one not to follow: hold, and see. */
        if (c->votes >= VOTES_LEAVE) {
            if (can_hold(c)) hold(c, mono_ns, tai);
            else become(c, RX_CLOCK_ARRIVAL);
        }
    } else if (c->source == RX_CLOCK_ARRIVAL) {
        const int good = !c->no_ptp && plausible(c, c->win_age_ns) && (c->base_n == 0 || moved < AGE_BACK_NS);
        c->votes = good ? c->votes + 1 : 0;
        if (c->votes >= VOTES_RETURN) become(c, RX_CLOCK_PTP);
    } else if (c->source == RX_CLOCK_HOLD) {
        /* The stream on CLOCK_TAI, which is believed again once it runs
         * steadily and the stream agrees with it: PTP is back, or the
         * master's time was set and the sender's with it. Steady for long
         * and the stream against it: nothing keeps it on PTP time any more. */
        const int good = plausible(c, c->win_age_ns) && (c->base_n == 0 || moved < AGE_BACK_NS);
        c->votes = good ? c->votes + 1 : 0;
        const int steady = c->steady_n >= VOTES_RETURN;
        c->against = c->steady_n >= HOLD_RETURN && !good ? c->against + 1 : 0;
        /* And on the held time. Packets that are held come late and never
         * early, so one window that fits clears it; and while CLOCK_TAI is
         * being steered about, late packets say nothing against the held
         * time: the network is holding them. */
        const double held = (double)(c->win_age_ns - c->win_dev_ns) - c->base_age_ns;
        if (c->base_n < BASE_WINDOWS || fabs(held) <= AGE_SHIFT_NS) c->astray = 0;
        else if (c->even_n >= EVEN_WINDOWS) c->astray++;
        if (steady && c->votes >= VOTES_RETURN) become(c, RX_CLOCK_PTP);
        else if (c->arr.valid && (c->against >= VOTES_RETURN || c->astray >= HOLD_ASTRAY)) become(c, RX_CLOCK_ARRIVAL);
    }
}

void rx_clock_packet(struct rx_clock *c, uint32_t ts, uint64_t mono_ns)
{
    const uint64_t tai = c->tai(mono_ns);
    watch(c, mono_ns, tai);
    const int64_t age = (int64_t)(tai - rtp_ts_to_tai_ns(ts, c->rate_hz, tai));
    const int64_t off = (int64_t)(tai - mono_ns), step = off - c->tai_off_ns;
    const int stepped = c->packet_ns && (step > STEP_NS || step < -STEP_NS);
    c->packet_ns = mono_ns;
    c->tai_off_ns = off;
    /* Somebody set the clock. No need to wait and see; if the sender's time
     * jumped as well, the stream will show it. */
    if (stepped && c->automatic && c->source == RX_CLOCK_PTP && c->arr.valid)
        become(c, RX_CLOCK_ARRIVAL);
    if (c->source == RX_CLOCK_NONE && c->automatic && !c->no_ptp && plausible(c, age)) become(c, RX_CLOCK_PTP);

    /* Timestamps wrap around; count from the stream's own time once known. */
    const uint64_t ref = c->arr.valid ? steady_at(&c->arr, mono_ns) : tai;
    const uint64_t ts_ns = rtp_ts_to_tai_ns(ts, c->rate_hz, ref);
    const int64_t lead = (int64_t)(ts_ns - mono_ns);
    if (!c->win_open_ns || lead > c->win_lead_ns) {
        if (!c->win_open_ns) c->win_open_ns = mono_ns;
        c->win_lead_ns = lead;
        c->win_mono_ns = mono_ns;
        c->win_ts_ns = ts_ns;
        c->win_age_ns = age;
        c->win_dev_ns = c->source == RX_CLOCK_HOLD ? (int64_t)(tai - steady_at(&c->sys, mono_ns)) : 0;
    }
    if (mono_ns - c->win_open_ns < (c->arr.valid ? ARR_WINDOW_NS : ARR_FIRST_NS)) return;

    steady_add(&c->arr, c->win_mono_ns, c->win_ts_ns, READING_NS);
    c->win_open_ns = 0;
    if (c->automatic) {
        if (c->source == RX_CLOCK_NONE) become(c, RX_CLOCK_ARRIVAL);
        else judge_ptp(c, mono_ns, tai);
    }
}

void rx_clock_stream_jumped(struct rx_clock *c)
{
    c->arr.valid = 0;       /* the learned rate stays */
    c->win_open_ns = 0;
    c->votes = 0;
}

/* ---- reading it -------------------------------------------------------- */

int rx_clock_ready(const struct rx_clock *c)
{
    switch (c->source) {
    case RX_CLOCK_PTP:     return 1;
    case RX_CLOCK_SENDER:  return c->net.valid;
    case RX_CLOCK_ARRIVAL: return c->arr.valid;
    case RX_CLOCK_HOLD:    return c->sys.valid;
    default:               return 0;
    }
}

uint64_t rx_clock_at(const struct rx_clock *c, uint64_t mono_ns)
{
    if (c->source == RX_CLOCK_SENDER) return steady_at(&c->net, mono_ns);
    if (c->source == RX_CLOCK_ARRIVAL)
        return steady_at(&c->arr, mono_ns) + (uint64_t)(int64_t)llrint(c->base_age_ns);
    if (c->source == RX_CLOCK_HOLD) return steady_at(&c->sys, mono_ns);
    return c->tai(mono_ns);
}

void rx_clock_describe(const struct rx_clock *c, uint64_t mono_ns, char *out, size_t len)
{
    uint64_t last = mono_ns;
    switch (c->source) {
    case RX_CLOCK_PTP:
        snprintf(out, len, "the system's (PTP if phc2sys keeps it)");
        /* What the crystal made of it, if PTP is right now. */
        if (c->held_ns && mono_ns - c->watch_ns < HOLDOVER_NS) {
            const size_t n = strlen(out);
            snprintf(out + n, len - n, "; held for %.0f s before, and %.2f ms from it at the end",
                     (double)c->held_ns * 1e-9, (double)c->held_dev_ns * 1e-6);
            return;
        }
        break;
    case RX_CLOCK_SENDER:
        snprintf(out, len, "sender (within %.1f ms)", c->rtt_floor_ns * 0.5e-6);
        last = c->reply_ns;
        break;
    case RX_CLOCK_ARRIVAL:
        snprintf(out, len, "packet arrival");
        last = c->packet_ns;
        break;
    case RX_CLOCK_HOLD:
        snprintf(out, len, "PTP as it was %.0f s ago, kept by this machine's crystal; the system's clock is %.2f ms from it",
                 (double)(mono_ns - c->hold_ns) * 1e-9, (double)c->dev_ns * 1e-6);
        return;
    default:
        snprintf(out, len, "none yet");
        break;
    }
    if (mono_ns > last && mono_ns - last > HOLDOVER_NS) {
        const size_t n = strlen(out);
        snprintf(out + n, len - n, ", on its own for %.0f s", (double)(mono_ns - last) * 1e-9);
    }
}
