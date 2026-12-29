#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Read DSD files, DSF and DSDIFF (DFF), as the bytes that the streams carry,
 * without changing a bit.
 *
 * The streams have DSD in frames, 352800 of them a second (384000 for DSD at a
 * multiple of 48 kHz). A frame has `width` bytes for each channel, one channel
 * after the other: 1 for DSD64, 2 for DSD128, 4 for DSD256, and so on to 32
 * for DSD2048. The bytes are in the order of time, and the oldest bit of each
 * is its top bit.
 *
 * Accepted: DSF, with its bits in either order, and DSDIFF that is not
 * compressed. DST, the compression of SACD, is refused, and so is a rate that
 * is not 64 x 44100 or 64 x 48000 times a power of two. */

#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSD_SILENCE   0x69      /* what an idle DSD channel carries */
#define DSD_MAX_WIDTH 32        /* DSD2048 */

struct dsd_info {
    int      frame_rate_hz; /* 352800 or 384000 */
    int      width;         /* bytes of a channel in a frame */
    int      channels;
    uint32_t bit_rate_hz;   /* of one channel: 2822400 for DSD64 */
    uint32_t mask;          /* WAVEFORMATEXTENSIBLE speaker mask, 0 if unknown */
    uint64_t frames;        /* the last may be filled up with silence */
};

struct dsd_file;

/* Whether the name is one of a DSD file, by its ending. */
int dsd_named(const char *path);

/* Returns NULL with a reason in `err` if the file cannot be used. */
struct dsd_file *dsd_open(const char *path, struct dsd_info *info,
                          char *err, size_t err_len);

/* The same of a file that is open for reading, at any place; it is this
 * reader's from here on, and is closed by it, also when NULL is returned. */
struct dsd_file *dsd_open_stream(FILE *f, struct dsd_info *info,
                                 char *err, size_t err_len);

/* Read up to `frames` frames, each of width x channels bytes, in the order
 * FL FR C LFE BL BR where the file names its channels, else in the file's.
 * Returns the number read, 0 at the end, -1 on a read error. */
long dsd_read(struct dsd_file *f, uint8_t *out, long frames);

/* Leave out the next `frames` frames, or all that are left if there are
 * fewer. Returns 0, or -1 on a read error. */
int dsd_skip(struct dsd_file *f, uint64_t frames);

void dsd_close(struct dsd_file *f);

#ifdef __cplusplus
}
#endif
