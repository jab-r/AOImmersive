#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Read WAV, W64, AIFF, FLAC and Apple Lossless (M4A) files as 24-bit samples
 * without changing a value, and DSD files (DSF, DSDIFF) as DoP without changing
 * a bit.
 *
 * Accepted: 16-bit and 24-bit PCM in WAV or Sony Wave64, 16-bit to 24-bit PCM
 * in AIFF or AIFF-C, and FLAC and Apple Lossless of up to 24 bits. Floating point and 32-bit files are refused, because they cannot
 * be sent as L24 without changing sample values.
 *
 * DSD is what dsd_file.h reads, DSD64 to DSD2048. Its frames are DoP: for each
 * channel a marker and two bytes of DSD, the older first; the marker is 0x05
 * for the file's first frame and 0xFA and 0x05 in turn from there. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct audio_info {
    int      rate_hz;
    int      channels;
    int      bits;
    uint32_t mask;      /* WAVEFORMATEXTENSIBLE speaker mask, 0 if unknown */
    uint64_t frames;    /* 0 if the file does not say (FLAC) */
    int      dsd;       /* the samples are DoP made of a DSD file: rate_hz is 1/16 of its rate, bits 24 */
};

struct audio_file;

/* Returns NULL with a reason in `err` if the file cannot be used.
 *
 * A file that another program still writes, and says so as arriving.h has it,
 * is read as far as it has arrived: opening, reading and skipping wait for the
 * bytes they need. If no more of it arrives, the wait ends as a read error. */
struct audio_file *audio_open(const char *path, struct audio_info *info,
                              char *err, size_t err_len);

/* Read up to `frames` frames of channel-interleaved big-endian L24, in the
 * file's channel order. Returns the number read, 0 at the end, -1 on a read
 * or decoding error. */
long audio_read(struct audio_file *f, uint8_t *out, long frames);

/* Leave out the next `frames` frames, or all that are left if there are
 * fewer. WAV, W64, AIFF and FLAC files are not read for it; Apple Lossless is
 * decoded and thrown away. Returns 0, or -1 on a read or decoding error. */
int audio_skip(struct audio_file *f, uint64_t frames);

/* From another thread, while this file is read or skipped in: a wait for
 * bytes that are still to come ends now as a read error, and none begins. The
 * file is still to be closed by the thread that reads it. */
void audio_give_up(struct audio_file *f);

/* Damaged pieces that were replaced by silence so far (M4A only). */
uint64_t audio_damaged(const struct audio_file *f);

void audio_close(struct audio_file *f);

#ifdef __cplusplus
}
#endif
