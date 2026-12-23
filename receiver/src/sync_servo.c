/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "sync_servo.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double clampd(double v, double lim)
{
    if (v > lim) return lim;
    if (v < -lim) return -lim;
    return v;
}

void sync_servo_init(struct sync_servo *s, double max_ppm)
{
    memset(s, 0, sizeof(*s));
    s->max_offset = max_ppm * 1e-6;
}

void sync_servo_restart(struct sync_servo *s)
{
    s->acc = 0.0;
    s->n = 0;
    s->quiet_s = 0.0;
    s->locked = 0;
    s->valid = 0;
    s->offset = s->integ;
}

void sync_servo_add(struct sync_servo *s, double err_s)
{
    s->acc += err_s;
    s->n++;
}

void sync_servo_watch(struct sync_servo *s, double dt_s)
{
    if (s->n == 0 || !(dt_s > 0.0)) return;
    s->mean_err_s = s->acc / (double)s->n;
    s->acc = 0.0;
    s->n = 0;
    s->valid = 1;
}

double sync_servo_update(struct sync_servo *s, double dt_s)
{
    if (s->n == 0 || !(dt_s > 0.0)) return 1.0 + s->offset;

    const double err = s->acc / (double)s->n;
    s->acc = 0.0;
    s->n = 0;
    s->mean_err_s = err;
    s->valid = 1;

    if (fabs(err) < SYNC_SERVO_LOCK_ERR_S) {
        s->quiet_s += dt_s;
        if (s->quiet_s >= SYNC_SERVO_LOCK_HOLD_S) s->locked = 1;
    } else {
        s->quiet_s = 0.0;
        if (fabs(err) > SYNC_SERVO_UNLOCK_ERR_S) s->locked = 0;
    }

    /* With ratio = 1 + r and the DAC off by d, the error moves at
     * -(d + r) per second. r = kp*err + ki*integral(err) gives a second-
     * order loop; kp = 2*wn, ki = wn^2 is critical damping. */
    const double wn = 2.0 * M_PI * (s->locked ? SYNC_SERVO_BW_TRACK_HZ
                                              : SYNC_SERVO_BW_ACQUIRE_HZ);
    const double kp = 2.0 * wn;
    const double ki = wn * wn;

    s->integ = clampd(s->integ + ki * err * dt_s, s->max_offset);
    s->offset = clampd(s->integ + kp * err, s->max_offset);
    return 1.0 + s->offset;
}
