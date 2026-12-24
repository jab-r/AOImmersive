#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stddef.h>
#include <stdint.h>

/* Rate trim for DSD.
 *
 * A 1-bit stream cannot be interpolated directly, so holding DSD in phase on
 * a DAC with its own crystal takes three steps:
 *
 *   decode       low-pass the bits to a multi-bit signal at 1/8 of the DSD
 *                rate (352.8 kHz for DSD64), keeping everything below
 *                ~40 kHz and removing ultrasonic noise above ~100 kHz
 *   interpolate  the same band-limited interpolator PCM uses (asrc.c)
 *   re-modulate  upsample by 8 and requantise to 1 bit with a 7th-order
 *                sigma-delta modulator
 *
 * The output is DSD at the DAC's rate. It is NOT the original bitstream:
 * every bit is regenerated, and the modulator's noise is added to the
 * recording's own. Measured figures are in docs/receiver.md. Use it only
 * where the DAC clock cannot be steered; a PTP-steered DAC should get the
 * original bits (--sync none).
 *
 * Data layout: one byte per channel per frame, channel-interleaved, oldest
 * bit in the most significant position. One frame is 8 DSD bits. */

#define DSD_SYNC_DEC_BYTES  64    /* decode filter length, in input bytes */
#define DSD_SYNC_UP_TAPS    16    /* upsampler taps per output phase */
/* Modulator input clamp, re full scale. SACD allows peaks to 0.714
 * (+3.1 dB over its 50 % reference) and the modulator holds to 0.75. The
 * clamp sits well above that: a tighter one clips the ultrasonic noise
 * riding on a loud signal and measurably adds distortion. */
#define DSD_SYNC_MAX_LEVEL  0.90

struct dsd_sync;
struct dsd_mod;

struct dsd_sync *dsd_sync_create(int channels);
void             dsd_sync_destroy(struct dsd_sync *s);
void             dsd_sync_reset(struct dsd_sync *s);

/* ratio = input frames consumed per output frame, as for asrc. */
void dsd_sync_set_ratio(struct dsd_sync *s, double ratio);

/* Position of the next output frame on the input timeline, in frames
 * (bytes per channel), measured from the next input frame. Negative: the
 * group delay of the three stages. */
double dsd_sync_next_out_offset(const struct dsd_sync *s);

size_t dsd_sync_max_out(size_t n_in);

/* Returns output frames written, at most out_cap. */
size_t dsd_sync_process(struct dsd_sync *s, const uint8_t *in, size_t n_in,
                        uint8_t *out, size_t out_cap);

/* Lost input: advance the timeline by n_in frames with no data. The decoded
 * level is held and decays to silence, so the gap has no step at its start. */
size_t dsd_sync_process_gap(struct dsd_sync *s, size_t n_in,
                            uint8_t *out, size_t out_cap);

/* The modulator on its own, for tests and for making reference DSD.
 * `in` is n*8 samples at the DSD rate; `out` receives n bytes. */
struct dsd_mod *dsd_mod_create(void);
void            dsd_mod_destroy(struct dsd_mod *m);
void            dsd_mod_run(struct dsd_mod *m, const double *in, size_t n_bytes,
                            uint8_t *out);

/* DoP (DSD over PCM) framing, S24_3LE. Each 24-bit sample carries 16 DSD
 * bits under a marker byte that alternates 0x05 / 0xFA from frame to frame. */
struct dop_enc {
    int     channels;
    int     have_half;                /* one DSD frame is waiting for its pair */
    uint8_t half[64];
    uint8_t marker;
};

void   dop_enc_init(struct dop_enc *e, int channels);
/* True when every sample of `pcm` carries a DoP marker. */
int    dop_check(const uint8_t *pcm, size_t frames, int channels);
/* n PCM frames -> 2n DSD frames. */
void   dop_unpack(const uint8_t *pcm, size_t frames, int channels, uint8_t *dsd);
/* DSD frames -> PCM frames; an odd DSD frame is kept for the next call.
 * Returns PCM frames written. */
size_t dop_pack(struct dop_enc *e, const uint8_t *dsd, size_t dsd_frames,
                uint8_t *pcm);
/* n PCM frames of DSD silence with correct markers. */
void   dop_idle(struct dop_enc *e, size_t frames, uint8_t *pcm);

/* What S24_3LE frames are. Silence, and fewer than DOP_LOOK_FRAMES frames,
 * do not tell. A channel may be silent beside others with DSD.
 *
 * DoP is known by its marker bytes: every sample that is not zero has 0x05
 * or 0xFA on top, and they come in turn. The turn may break now and then,
 * as where one track ends and the next begins and the markers start again,
 * and zeros may stand before, between and after. A channel is DSD with
 * DOP_LOOK_FRAMES / 2 marked samples or more and a break in at most one of
 * eight; PCM when a sample that is not zero has another byte on top, or the
 * markers do not come in turn. The sender's dop_look() (sender/src/dop.hpp)
 * goes by the same rule. */
#define DOP_LOOK_FRAMES 16
enum dop_content { DOP_UNKNOWN, DOP_PCM, DOP_DSD };
enum dop_content dop_look(const uint8_t *pcm, size_t frames, int channels);

/* Make S24_3LE frames into clean DoP: DSD silence where there is no marker,
 * and the markers in turn. The DSD itself is left alone. */
void dop_clean(struct dop_enc *e, uint8_t *pcm, size_t frames);

/* True if the frames hold nothing but DSD silence, or no DSD at all. */
int dop_is_idle(const uint8_t *pcm, size_t frames, int channels);

/* DoP to the DSD formats of sound cards, `bytes` (1, 2 or 4) per channel
 * and frame, the oldest bits in the most significant ones. `frames` must be
 * even with 4. Returns the card's frames: 2 * frames / bytes. */
size_t dop_to_native(const uint8_t *pcm, size_t frames, int channels, int bytes, int little,
                     uint8_t *out);
