#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Playout phase servo for the receiver's sync resampler.
 *
 * Input: the playout phase error, in seconds — when a sample will reach
 * the DAC minus when its timestamp says it should. Positive means late.
 * The receiver takes one reading per packet.
 *
 * Output: the resampler ratio (input frames per output frame) that drives
 * the error to zero and holds it there.
 *
 * Readings are averaged over each update interval, then fed to a
 * critically damped PI loop. The loop runs wide until the error is small
 * ("acquire"), then narrows ("track") so that reading noise moves the
 * ratio by only a few parts per million. The integrator is the learned
 * DAC rate offset; it survives a stream restart, so a re-prime after an
 * xrun does not have to learn the crystal again. */

#define SYNC_SERVO_BW_ACQUIRE_HZ  0.08
#define SYNC_SERVO_BW_TRACK_HZ    0.02
#define SYNC_SERVO_LOCK_ERR_S     100e-6   /* below this for LOCK_HOLD_S: lock */
#define SYNC_SERVO_LOCK_HOLD_S    3.0
#define SYNC_SERVO_UNLOCK_ERR_S   1e-3     /* above this: back to acquire */

struct sync_servo {
    double max_offset;   /* clamp on |ratio - 1| */
    double integ;        /* learned rate offset */
    double offset;       /* current ratio - 1 */
    double acc;          /* sum of readings since the last update */
    int    n;            /* readings since the last update */
    double mean_err_s;   /* mean reading at the last update */
    double quiet_s;      /* time spent under LOCK_ERR_S */
    int    locked;
    int    valid;        /* mean_err_s holds a real measurement */
};

void sync_servo_init(struct sync_servo *s, double max_ppm);

/* Stream restarted: drop pending readings and re-acquire. The learned
 * rate offset is kept. */
void sync_servo_restart(struct sync_servo *s);

void sync_servo_add(struct sync_servo *s, double err_s);

/* Run one loop step over the readings added since the last call; dt_s is
 * the time since that call. Returns the new ratio. With no readings the
 * ratio is left where it was. */
double sync_servo_update(struct sync_servo *s, double dt_s);

/* The same where nothing follows the ratio, as while a DAC plays at its own
 * speed: the mean of the readings is taken, and the ratio and the rate
 * offset that was learned stay as they are. Fed to the loop, an error that
 * nothing puts right would take the offset to its limit, and what follows
 * the ratio next would begin that far off. */
void sync_servo_watch(struct sync_servo *s, double dt_s);
