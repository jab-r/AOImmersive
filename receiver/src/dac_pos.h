#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* How much audio is queued ahead of the DAC, from what ALSA says about it.
 *
 * A USB DAC's driver counts in steps of a millisecond. Asked once per 1 ms
 * packet, it is always caught at nearly the same point of its step, and
 * that point creeps as the two crystals drift: an error of up to a
 * millisecond that takes half a minute to come round, which no averaging
 * in between removes and the servo would follow.
 *
 * So the driver is asked at random moments, which turns the steps into
 * noise; and of its two figures the steadier one is used moment by moment:
 *
 *   fill    frames in ALSA's ring buffer
 *   delay   frames that have not been heard yet: the fill and what the
 *           driver has already passed on, which for USB is several ms
 *
 * The difference, the audio in flight, is constant in truth, so only its
 * long average is used. Where a driver has nothing in flight the result is
 * just the delay. */

#include <stdint.h>

#define DAC_POS_READ_NS    1000000u    /* mean time between readings */
#define DAC_POS_AVERAGE    30000       /* readings in the average */

struct dac_pos {
    double   in_flight;   /* frames, averaged */
    int      n;           /* readings in it so far */
    uint32_t rng;
};

void dac_pos_init(struct dac_pos *p);

/* Playout starts anew: what is in flight may differ. */
void dac_pos_restart(struct dac_pos *p);

/* One reading; returns the frames queued ahead of the DAC. */
double dac_pos_queued(struct dac_pos *p, long delay, long fill);

/* When to read next, given the time of this reading. */
uint64_t dac_pos_next_ns(struct dac_pos *p, uint64_t now_ns);
