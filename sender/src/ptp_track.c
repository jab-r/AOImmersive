/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "ptp_track.h"

#include <math.h>
#include <string.h>

void ptp_track_init(struct ptp_track *t)
{
    memset(t, 0, sizeof(*t));
    t->lock_age_s = PTP_TRACK_LOCK_AGE_S;
    t->lock_hold_s = PTP_TRACK_LOCK_HOLD_S;
    t->bw_min_hz = PTP_TRACK_BW_MIN_HZ;
}

static double offset_at(const struct ptp_track *t, uint64_t host_ns)
{
    return t->off_ns + t->rate * (double)(int64_t)(host_ns - t->t0_ns);
}

int ptp_track_add(struct ptp_track *t, uint64_t host_ns, uint64_t ptp_ns)
{
    const int64_t diff = (int64_t)(ptp_ns - host_ns);

    if (t->valid) {
        const double pred = offset_at(t, host_ns);
        const double err = (double)(diff - t->base_ns) - pred;
        const double dt = (double)(int64_t)(host_ns - t->t0_ns) * 1e-9;
        if (!(dt > 0.0)) return 0;

        t->last_err_ns = err;
        if (fabs(err) > PTP_TRACK_STEP_ERR_NS) {
            /* One wild reading is noise; several in a row mean the
             * grandmaster changed or the machine slept. */
            if (++t->n_bad < PTP_TRACK_STEP_COUNT) return 0;
        } else {
            t->n_bad = 0;
            if (fabs(err) < PTP_TRACK_LOCK_ERR_NS) {
                t->quiet_s += dt;
                if (t->quiet_s >= t->lock_hold_s
                    && t->age_s >= t->lock_age_s) t->locked = 1;
            } else {
                t->quiet_s = 0.0;
            }
            t->age_s += dt;
            const double bw = fmin(fmax(PTP_TRACK_BW_AGE / t->age_s, t->bw_min_hz),
                                   PTP_TRACK_BW_MAX_HZ);
            const double wn = 2.0 * 3.14159265358979323846 * bw;
            const double r = exp(-wn * dt);
            t->off_ns = pred + (1.0 - r * r) * err;
            t->rate += (1.0 - r) * (1.0 - r) * err / (dt * 1e9);
            t->t0_ns = host_ns;
            return 0;
        }
    }

    /* First fix, or a jump. The learned rate belongs to this machine's crystal,
     * so it stays. */
    t->base_ns = diff;
    t->off_ns = 0.0;
    t->t0_ns = host_ns;
    t->n_bad = 0;
    t->quiet_s = 0.0;
    t->age_s = 0.0;
    t->locked = 0;
    t->valid = 1;
    t->steps++;
    return 1;
}

uint64_t ptp_track_to_ptp(const struct ptp_track *t, uint64_t host_ns)
{
    return host_ns + (uint64_t)(t->base_ns + (int64_t)llrint(offset_at(t, host_ns)));
}

uint64_t ptp_track_to_host(const struct ptp_track *t, uint64_t ptp_ns)
{
    /* Solve ptp = host + base + off + rate * (host - t0). */
    const int64_t d = (int64_t)(ptp_ns - (uint64_t)t->base_ns - t->t0_ns);
    const double x = ((double)d - t->off_ns) / (1.0 + t->rate);
    return t->t0_ns + (uint64_t)(int64_t)llrint(x);
}
