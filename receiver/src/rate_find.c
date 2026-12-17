/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rate_find.h"

#include <math.h>

#define MAX_RATE  6144000              /* DSD2048 as DoP */
#define TOLERANCE 0.015
#define SLACK_S   0.1                  /* packets may come this much early or late */
#define GIVE_UP_S 3.0

static int nearest(double rate)
{
    for (int m = 1; m <= 128; m *= 2) {
        if (fabs(rate / (44100.0 * m) - 1.0) < TOLERANCE) return 44100 * m;
        if (fabs(rate / (48000.0 * m) - 1.0) < TOLERANCE) return 48000 * m;
    }
    return 0;
}

int rate_find_add(struct rate_find *f, uint32_t ts, uint64_t at_ns, uint64_t over_ns)
{
    const double since_s = (double)(int64_t)(at_ns - f->last_ns) * 1e-9;
    const double step = (double)(int32_t)(ts - f->last_ts);
    const double took_s = (double)(int64_t)(at_ns - f->first_ns) * 1e-9;
    if (!f->running || step < -SLACK_S * MAX_RATE || step > (since_s + SLACK_S) * MAX_RATE
        || took_s > GIVE_UP_S) {
        f->running = 1;
        f->first_ts = ts;
        f->first_ns = at_ns;
    }
    f->last_ts = ts;
    f->last_ns = at_ns;
    if (at_ns - f->first_ns < over_ns || at_ns == f->first_ns) return 0;
    const int rate = nearest((double)(int32_t)(ts - f->first_ts) / took_s);
    if (rate) f->running = 0;
    return rate;
}
