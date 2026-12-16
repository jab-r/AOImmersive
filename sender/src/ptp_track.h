#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* A smooth PTP clock on top of a stepping one.
 *
 * On the Mac, RAVENNAKIT's PTP follower corrects its clock by the full
 * measured error at every Sync message and does not learn the crystal's
 * rate, so its time moves in small jumps the size of the timestamping noise.
 * This tracker takes one reading per Sync, learns both the offset and the
 * rate, and gives a steady mapping between host time (host_now_ns) and PTP
 * time. On Linux the readings come straight from a clock and are almost
 * free of noise, so the tracker is told to settle sooner and stay quicker.
 *
 * It is a critically damped alpha-beta filter whose gains follow from the
 * time since the last reading, so the Sync rate does not matter. Its
 * bandwidth starts wide and narrows as 1/age, so both offset and rate
 * settle quickly and the noise then keeps averaging down. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PTP_TRACK_BW_MAX_HZ      0.5
#define PTP_TRACK_BW_MIN_HZ      0.02
#define PTP_TRACK_BW_AGE         0.5     /* bandwidth = this / age in seconds */
#define PTP_TRACK_LOCK_AGE_S     15.0    /* never lock sooner than this */
#define PTP_TRACK_LOCK_ERR_NS    200e3   /* below this for LOCK_HOLD_S: lock */
#define PTP_TRACK_LOCK_HOLD_S    5.0
#define PTP_TRACK_STEP_ERR_NS    2e6     /* above this, STEP_COUNT times: step */
#define PTP_TRACK_STEP_COUNT     3

struct ptp_track {
    /* Set by ptp_track_init() to the values above; change them after it. */
    double   lock_age_s;
    double   lock_hold_s;
    double   bw_min_hz;

    int      valid;
    int      locked;
    int      steps;       /* times the mapping jumped, the first fix included */
    int      n_bad;       /* consecutive readings beyond STEP_ERR_NS */
    uint64_t t0_ns;       /* host time of the last reading */
    int64_t  base_ns;     /* PTP minus host time, large constant part */
    double   off_ns;      /* PTP minus host time minus base_ns, at t0_ns */
    double   rate;        /* d(off)/dt: PTP seconds gained per host second */
    double   age_s;       /* time since the first fix or the last jump */
    double   quiet_s;
    double   last_err_ns; /* reading minus prediction, at the last reading */
};

void ptp_track_init(struct ptp_track *t);

/* Feed one reading: at host time `host_ns` the PTP time was `ptp_ns`.
 * Returns 1 if the mapping jumped, in which case anything scheduled with
 * the old mapping has to be rescheduled; 0 otherwise. */
int ptp_track_add(struct ptp_track *t, uint64_t host_ns, uint64_t ptp_ns);

uint64_t ptp_track_to_ptp(const struct ptp_track *t, uint64_t host_ns);
uint64_t ptp_track_to_host(const struct ptp_track *t, uint64_t ptp_ns);

#ifdef __cplusplus
}
#endif
