#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stddef.h>
#include <stdint.h>

/* Bridge the gap that a lost packet leaves.
 *
 * Silence in place of a lost millisecond has an edge at either end, which is
 * heard as a click. Here the sound before the gap is carried on through it:
 * a linear predictor is fitted to the last 20 ms of every channel that is
 * missing (Burg's method) and run on, which continues whatever was sounding,
 * tones above all. When the stream is back, the first moment of it is
 * cross-faded with the prediction, so there is no edge there either.
 *
 * Only a short gap can be bridged honestly: the prediction is played in full
 * for 2 ms, then fades, and is silent from 10 ms on.
 *
 * What arrived is not changed, but for that cross-fade of under a millisecond
 * after a gap. DSD as DoP is never touched: its samples are not sound.
 *
 * Works on the blocks that join_pop() gives: interleaved 24-bit little-endian
 * samples, all streams side by side, missing ones as zeros. */

struct conceal;

/* `channels` is per stream. NULL on bad arguments or allocation failure. */
struct conceal *conceal_create(int streams, int channels, int rate_hz);
void            conceal_destroy(struct conceal *c);

/* What follows has nothing to do with what came before. */
void conceal_reset(struct conceal *c);

/* Look at one block, and fill in the streams that `present` has no bit for.
 * Returns the frames in which something was filled in, 0 if it was left as
 * it came. */
size_t conceal_run(struct conceal *c, uint8_t *block, size_t frames, uint64_t present);
