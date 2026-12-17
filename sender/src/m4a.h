#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Apple Lossless in M4A (MP4) files, a packet at a time. AAC is refused: it
 * is lossy, so there are no original samples to send. Used by audio_file.c. */

#include "audio_file.h"

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct m4a;

/* `fp` stays the caller's, and must stay open. Returns NULL with a reason in
 * `err` if the file cannot be used. */
struct m4a *m4a_open(FILE *fp, struct audio_info *info, char *err, size_t err_len);

/* The next packet as channel-interleaved big-endian L24, in the order of the
 * speaker mask, valid until the next call. A damaged packet comes out as
 * silence. Returns its frames, 0 at the end, -1 on a read error. */
long m4a_next(struct m4a *m, const uint8_t **l24);

/* Damaged packets so far. */
uint64_t m4a_damaged(const struct m4a *m);

void m4a_close(struct m4a *m);

#ifdef __cplusplus
}
#endif
