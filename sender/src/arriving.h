#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* A file that is read while another program still writes it: a track that a
 * UPnP app named, on its way from a media server (player/upnp_renderer.py).
 *
 * The writer says so with a file beside it, named as the file with
 * ".arriving" after it. That one is there before the file itself and is
 * removed after the file's last byte is written, or when the writer gives up.
 * It holds the length that the whole file will have, in bytes as a decimal
 * number, or nothing if the writer does not know.
 *
 * While it is there, a read at the end of what has arrived waits for more.
 * Once it is gone, what is there is all of it. A file without one is read as
 * any file is. */

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARRIVING_SUFFIX ".arriving"

/* As fopen(path, "rb"), and nothing else for a file that is not arriving.
 *
 * For one that is, a read waits for bytes that are still to come, and a seek
 * to the end goes to where the end will be: at once if the length is known,
 * and else when the file is complete. A wait ends as a read error when the
 * file has not grown for arriving_patience_ms (errno ETIMEDOUT), and at once
 * when *give_up is not 0 (ECANCELED), which another thread may set while this
 * one reads; `give_up` may be NULL. */
FILE *arriving_open(const char *path, const volatile int *give_up);

/* Every wait in this program ends now, and none begins. For a program that
 * is told to stop; may be called from a signal handler. */
void arriving_give_up_all(void);

/* How long a file may stay as it is before a read gives up: 30 s. The writer
 * gives up sooner than that, so this is for a writer that is gone. */
extern int arriving_patience_ms;

#ifdef __cplusplus
}
#endif
