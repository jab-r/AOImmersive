#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stddef.h>
#include <stdint.h>

/* Near-unity asynchronous sample-rate converter.
 *
 * Purpose: hold a PTP-timestamped stream in phase on a DAC whose sample
 * clock cannot be steered (USB, or an I2S DAC on its own crystal). The
 * receiver's sync servo (common/sync_servo.h) measures how far playout has
 * moved from the presentation timeline and trims the ratio here by a few
 * parts per million.
 *
 * Method: band-limited interpolation, the same operation a DAC's
 * oversampling filter performs. Each output sample is the input waveform
 * reconstructed by a 128-tap Kaiser-windowed sinc and evaluated at an
 * instant that slides smoothly against the input grid. Nothing is dropped
 * or repeated, so there is no step in the output.
 *
 * It is not a general resampler: the ratio is limited to
 * 1 +/- ASRC_MAX_OFFSET, and the filter does not move its cutoff, so it
 * must not be used to convert between nominal rates.
 *
 * Measured figures (macOS, double precision, before requantisation) are
 * recorded in docs/receiver.md. */

#define ASRC_TAPS        128
#define ASRC_MAX_OFFSET  0.005     /* ratio clamp: +/- 5000 ppm */

struct asrc;

/* Returns NULL on bad arguments or allocation failure. channels 1..64. */
struct asrc *asrc_create(int channels);
void         asrc_destroy(struct asrc *a);

/* Clear the filter history and the fractional position. The ratio is
 * kept. Call when the output stream is restarted. */
void asrc_reset(struct asrc *a);

/* ratio = input frames consumed per output frame.
 * > 1 when the DAC runs slow against the stream, < 1 when it runs fast. */
void   asrc_set_ratio(struct asrc *a, double ratio);
double asrc_ratio(const struct asrc *a);

/* Position of the next output frame on the input timeline, in input
 * frames, measured from the next input frame to be pushed. Always
 * negative: about -ASRC_TAPS/2, the filter's group delay. */
double asrc_next_out_offset(const struct asrc *a);

/* Largest number of output frames n_in input frames can produce. */
size_t asrc_max_out(size_t n_in);

/* Interleaved double in, interleaved double out. Returns output frames
 * written; never more than out_cap. */
size_t asrc_process_f64(struct asrc *a, const double *in, size_t n_in,
                        double *out, size_t out_cap);

/* Interleaved S24_3LE in and out, the receiver's PCM format. The output
 * is requantised to 24 bits with TPDF dither. in == NULL feeds silence. */
size_t asrc_process_s24_3le(struct asrc *a, const uint8_t *in, size_t n_in,
                            uint8_t *out, size_t out_cap);
