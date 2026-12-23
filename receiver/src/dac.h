#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The sound card, as the receiver needs it: a queue that is filled first and
 * started by us at the instant its first frame is due, and that says how much
 * of it has not been heard yet.
 *
 *   dac_alsa.c        Linux
 *   dac_coreaudio.c   macOS
 *
 * Errors are negative errno values; -EPIPE means the queue ran dry. */

#include <stddef.h>
#include <stdint.h>

struct dac;

/* For --help: what --dac takes here. */
extern const char *const dac_help;

/* Whether there is such a device at all. Returns 0, or -1 with a message. */
int dac_probe(const char *name);

/* For --dac auto: the name of the DAC of a box that has one. The only USB
 * sound card, else the first card that is not a screen's. Returns 0, or -1
 * if there is none. */
int dac_auto(char *out, size_t len);

/* The USB vendor and product ids of the device, as it is named for
 * dac_open(), without opening it. Returns 0, or -1 if it is not a USB device
 * or they cannot be had. */
int dac_usb_ids(const char *name, unsigned *vendor, unsigned *product);

/* Whether samples reach the device as they are given: 1, or 0 if the system
 * may change their level on the way (a volume that is not at full, a mute),
 * or -1 if that cannot be asked. Asked anew each time it matters, since a
 * volume moves. DoP whose level is changed is noise. */
int dac_level_untouched(const char *name);

/* The most channels the device plays, or 0 if it does not say: one that
 * takes whatever it is given, or that is not there. */
int dac_channels(const char *name);

/* Open for S24_3LE at this rate, with room for `latency_us` of audio and
 * nothing resampled on the way. Returns NULL with a message; `refused` is
 * set if only this rate or channel count is the trouble. `buf_frames` is the
 * room there is. */
struct dac *dac_open(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                     int *refused);

/* Open in a DSD format of the DAC's own for DoP at `rate_hz`. `bytes` is the
 * size of one channel's sample in it and `little` its byte order. Returns
 * NULL, without a message, if there is none. */
struct dac *dac_open_dsd(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                         int *bytes, int *little);

/* Queue frames of `row` bytes each, waiting for room. Returns how many, or
 * an error. */
long dac_write(struct dac *d, const uint8_t *p, size_t frames, size_t row);

/* Start playing what is queued; it should have started `late_ns` ago, which
 * a DAC that can makes up for. Says so if it cannot start. */
void dac_start(struct dac *d, int64_t late_ns);

/* While it plays: `delay`, the frames that have not been heard yet, and
 * `avail`, the room left in the queue. Returns 0, or -1 if it is not playing
 * or does not say. dac_pos.h is about these two. */
int dac_position(struct dac *d, long *avail, long *delay);

/* The room left in the queue. */
long dac_avail(struct dac *d);

/* Play out what is queued. */
void dac_drain(struct dac *d);

/* Stop, and forget what is queued. */
void dac_drop(struct dac *d);

/* Ready to be filled again, after dac_drop() or -EPIPE. */
void dac_prepare(struct dac *d);

/* After another error of dac_write(). Returns 0 if playing can go on, or -1
 * with a message. */
int dac_recover(struct dac *d, long err);

void dac_close(struct dac *d);
