#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* For the tests of files that are read while they are written (arriving.h):
 * a thread that is the other program. */

#include "arriving.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void pause_ms(int ms)
{
    const struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

/* The other program's part: a copy of a file, written piece by piece, with
 * the file beside it that says so while it is written. */
struct writer {
    const char *from, *to;
    int says_length;        /* in the file beside it */
    int pieces, wait_ms;    /* so many, with a pause after each */
    int stops_after;        /* so many pieces and no more; 0: all of them */
    int cut;                /* having stopped: 1 says that this is all, 0 says nothing (a stall) */
    volatile int begun;     /* both files are there */
    pthread_t thread;
};

static void side_of(const char *path, char *out, size_t len)
{
    snprintf(out, len, "%s" ARRIVING_SUFFIX, path);
}

static void *writes(void *arg)
{
    struct writer *w = arg;
    char side[600];
    FILE *in = fopen(w->from, "rb");
    if (!in) exit(1);
    fseek(in, 0, SEEK_END);
    const long size = ftell(in);
    rewind(in);
    uint8_t *all = malloc((size_t)size);
    if (!all || fread(all, 1, (size_t)size, in) != (size_t)size) exit(1);
    fclose(in);

    side_of(w->to, side, sizeof(side));
    FILE *says = fopen(side, "w");
    if (!says) exit(1);
    if (w->says_length) fprintf(says, "%ld\n", size);
    fclose(says);
    const int fd = open(w->to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) exit(1);
    w->begun = 1;
    const long piece = size / w->pieces + 1;
    int n = 0;
    for (long at = 0; at < size && (!w->stops_after || n < w->stops_after); at += piece, n++) {
        const long now = size - at < piece ? size - at : piece;
        if (write(fd, all + at, (size_t)now) != now) exit(1);
        pause_ms(w->wait_ms);
    }
    close(fd);
    free(all);
    if (!w->stops_after || w->cut) unlink(side);
    return NULL;
}

static void begin_writing(struct writer *w)
{
    w->begun = 0;
    if (pthread_create(&w->thread, NULL, writes, w) != 0) exit(1);
    while (!w->begun) pause_ms(1);
}
