/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dac-pos-test: the whole loop against a simulated USB DAC that counts in
 * steps of 1 ms, as measured on a real one, and against an ideal DAC. */

#include "dac_pos.h"
#include "sync_servo.h"

#include <math.h>
#include <stdio.h>

#define RATE    48000.0
#define FLIGHT  460         /* frames in flight */
#define SECONDS 300

static int fails;

static void check(const char *what, int ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

/* True phase error, worst after the first 100 s, in us. `steps`: the DAC
 * counts in steps. `old`: one reading per packet, and the delay as it is. */
static double worst_us(double ppm, int steps, int old)
{
    struct sync_servo s;
    struct dac_pos p;
    double err = 0.0, ratio = 1.0, worst = 0.0;
    uint64_t t = 0, last = 0;
    sync_servo_init(&s, 1000.0);
    dac_pos_init(&p);

    while (t < SECONDS * 1000000000ull) {
        const uint64_t next = old ? t + 1000000u : dac_pos_next_ns(&p, t);
        const double dt = (double)(next - t) * 1e-9;
        err -= (ppm * 1e-6 + (ratio - 1.0)) * dt;
        t = next;
        /* Frames queued in truth, and what the driver makes of them: it
         * learns of progress only at each millisecond of its own clock. */
        const double truth = 900.0 + err * RATE;
        const double ms = (double)t * 1e-6 * (1.0 + ppm * 1e-6);
        const double since = steps ? (ms - floor(ms)) * 48.0 : 0.0;
        const long delay = lround(truth + since);
        const long fill = steps ? delay - FLIGHT : delay;
        const double queued = old ? (double)delay : dac_pos_queued(&p, delay, fill);
        /* Half a step is the mean age of the count, the same on every DAC
         * of a kind. */
        sync_servo_add(&s, (queued - 900.0 - (steps ? 24.0 : 0.0)) / RATE);
        if (t - last >= 100000000u) {
            ratio = sync_servo_update(&s, (double)(t - last) * 1e-9);
            last = t;
        }
        if (t > 100000000000ull) worst = fmax(worst, fabs(err) * 1e6);
    }
    return worst;
}

int main(void)
{
    const double ppm[] = { 27.0, -15.0, 3.0, 100.0 };
    for (int i = 0; i < 4; i++) {
        const double before = worst_us(ppm[i], 1, 1), after = worst_us(ppm[i], 1, 0);
        printf("DAC %+.0f ppm, counting in 1 ms steps: worst %.0f us if read once per packet, %.0f us now\n",
               ppm[i], before, after);
        check("within 30 us", after < 30.0);
    }
    const double ideal = worst_us(27.0, 0, 0);
    printf("DAC that counts every frame: worst %.1f us\n", ideal);
    /* Whole frames cannot place it better than that. */
    check("within half a frame", ideal < 0.505e6 / RATE);

    struct dac_pos p;
    dac_pos_init(&p);
    int same = 1;
    for (long d = 0; d < 1000; d++) same &= dac_pos_queued(&p, d, d) == (double)d;
    check("nothing in flight: the delay itself", same);
    for (int i = 0; i < 1000; i++) dac_pos_queued(&p, 560, 100);
    dac_pos_restart(&p);
    check("a restart forgets what was in flight", dac_pos_queued(&p, 300, 200) == 300.0);

    /* A DAC that plays at its own speed, as for DSD bit for bit: an error
     * that nothing puts right, for a minute. What was learned before of the
     * DAC's rate is still there for the PCM that follows. */
    struct sync_servo s;
    sync_servo_init(&s, 1000.0);
    for (int i = 0; i < 600; i++) {
        sync_servo_add(&s, 20e-6);
        sync_servo_update(&s, 0.1);
    }
    const double learned = s.integ;
    for (int i = 0; i < 600; i++) {
        sync_servo_add(&s, -600e-6);
        sync_servo_watch(&s, 0.1);
    }
    check("watched only, the servo sees the error", s.valid && fabs(s.mean_err_s + 600e-6) < 1e-9);
    check("and keeps the rate it had learned", s.integ == learned && fabs(learned) < 100e-6);
    sync_servo_restart(&s);
    check("which is where the next stream begins", s.offset == learned);
    for (int i = 0; i < 600; i++) {
        sync_servo_add(&s, -600e-6);
        sync_servo_update(&s, 0.1);
    }
    check("fed to the loop, the same error would have taken it to the limit", fabs(s.integ + 1000e-6) < 1e-9);

    printf("dac-pos-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
