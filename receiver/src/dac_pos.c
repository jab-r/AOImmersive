/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "dac_pos.h"

void dac_pos_init(struct dac_pos *p)
{
    p->rng = 0x2545F491u;
    dac_pos_restart(p);
}

void dac_pos_restart(struct dac_pos *p)
{
    p->in_flight = 0.0;
    p->n = 0;
}

double dac_pos_queued(struct dac_pos *p, long delay, long fill)
{
    /* A plain mean at first, then an exponential one. */
    if (p->n < DAC_POS_AVERAGE) p->n++;
    p->in_flight += ((double)(delay - fill) - p->in_flight) / (double)p->n;
    return (double)fill + p->in_flight;
}

uint64_t dac_pos_next_ns(struct dac_pos *p, uint64_t now_ns)
{
    p->rng ^= p->rng << 13;
    p->rng ^= p->rng >> 17;
    p->rng ^= p->rng << 5;
    /* Evenly from half to one and a half times the mean: the moment within
     * a 1 ms step is then evenly spread too. */
    return now_ns + DAC_POS_READ_NS / 2 + p->rng % DAC_POS_READ_NS;
}
