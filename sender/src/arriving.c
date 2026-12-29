/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE        /* fopencookie */
#endif
#include "arriving.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define STEP_MS 20          /* between two looks at a file that has no more yet */

int arriving_patience_ms = 30000;

static volatile sig_atomic_t g_give_up;

void arriving_give_up_all(void)
{
    g_give_up = 1;
}

struct arriving {
    int   fd;
    off_t at;               /* where the next read begins */
    off_t length;           /* of the whole file; -1 if the writer does not know */
    int   whole;            /* the side file is gone: what is there is all of it */
    const volatile int *give_up;
    char  side[];           /* the name of the side file */
};

/* A wait for the writer: how large the file was when it last grew, and when. */
struct patience {
    off_t    size;
    uint64_t since_ns;
};

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void begin_wait(struct patience *p)
{
    p->size = -1;
    p->since_ns = now_ns();
}

/* Whether the writer is done, which it says by taking the side file away. */
static int is_whole(struct arriving *a)
{
    struct stat st;
    if (!a->whole && stat(a->side, &st) != 0) a->whole = 1;
    return a->whole;
}

/* One step of a wait. -1 with errno when it is time to give up. */
static int wait_more(struct arriving *a, struct patience *p)
{
    struct stat st;
    if (g_give_up || (a->give_up && *a->give_up)) {
        errno = ECANCELED;
        return -1;
    }
    const uint64_t now = now_ns();
    if (fstat(a->fd, &st) == 0 && st.st_size != p->size) {
        p->size = st.st_size;
        p->since_ns = now;
    } else if (now - p->since_ns > (uint64_t)arriving_patience_ms * 1000000ull) {
        errno = ETIMEDOUT;
        return -1;
    }
    const struct timespec step = { 0, STEP_MS * 1000000L };
    nanosleep(&step, NULL);
    return 0;
}

/* Up to `n` bytes from where the file is read: as many as are there, after
 * waiting for the first. 0 at the end, -1 with errno. */
static long take(struct arriving *a, char *buf, size_t n)
{
    struct patience p;
    int last_look = 0;
    begin_wait(&p);
    for (;;) {
        const ssize_t got = pread(a->fd, buf, n, a->at);
        if (got > 0) {
            a->at += got;
            return (long)got;
        }
        if (got < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (last_look || (a->length >= 0 && a->at >= a->length)) return 0;
        if (is_whole(a)) {
            last_look = 1;      /* once more: the last bytes came before the side file went */
            continue;
        }
        if (wait_more(a, &p) != 0) return -1;
    }
}

/* Where the file ends, or will: -1 with errno if that cannot be waited for. */
static off_t end_of(struct arriving *a)
{
    struct patience p;
    struct stat st;
    begin_wait(&p);
    for (;;) {
        if (is_whole(a)) return fstat(a->fd, &st) == 0 ? st.st_size : -1;
        if (a->length >= 0) return a->length;
        if (wait_more(a, &p) != 0) return -1;
    }
}

/* Where a seek leads, which becomes where the file is read; -1 with errno. */
static off_t move(struct arriving *a, off_t offset, int whence)
{
    off_t from = 0;
    if (whence == SEEK_CUR) {
        from = a->at;
    } else if (whence == SEEK_END) {
        from = end_of(a);
        if (from < 0) return -1;
    } else if (whence != SEEK_SET) {
        errno = EINVAL;
        return -1;
    }
    if (offset < 0 && -offset > from) {
        errno = EINVAL;
        return -1;
    }
    a->at = from + offset;
    return a->at;
}

static int shut(void *cookie)
{
    struct arriving *a = cookie;
    const int rc = close(a->fd);
    free(a);
    return rc;
}

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)

static int bsd_read(void *cookie, char *buf, int n)
{
    return n > 0 ? (int)take(cookie, buf, (size_t)n) : 0;
}

static fpos_t bsd_seek(void *cookie, fpos_t offset, int whence)
{
    return (fpos_t)move(cookie, (off_t)offset, whence);
}

static FILE *as_file(struct arriving *a)
{
    return funopen(a, bsd_read, NULL, bsd_seek, shut);
}

#else

static ssize_t cookie_read(void *cookie, char *buf, size_t n)
{
    return take(cookie, buf, n);
}

static int cookie_seek(void *cookie, off64_t *offset, int whence)
{
    const off_t to = move(cookie, (off_t)*offset, whence);
    if (to < 0) return -1;
    *offset = to;
    return 0;
}

static FILE *as_file(struct arriving *a)
{
    const cookie_io_functions_t io = { cookie_read, NULL, cookie_seek, shut };
    return fopencookie(a, "rb", io);
}

#endif

FILE *arriving_open(const char *path, const volatile int *give_up)
{
    const size_t len = strlen(path) + sizeof(ARRIVING_SUFFIX);
    struct arriving *a = calloc(1, sizeof(*a) + len);
    if (!a) return NULL;
    snprintf(a->side, len, "%s" ARRIVING_SUFFIX, path);

    /* The side file is looked for first. The writer makes it before the file
     * and removes it after the file's last byte, so a file that is found
     * without one is whole, whenever the writer finished. */
    FILE *side = fopen(a->side, "r");
    if (!side) {
        free(a);
        return fopen(path, "rb");
    }
    long long length = -1;
    if (fscanf(side, "%lld", &length) != 1 || length < 0) length = -1;
    fclose(side);

    a->fd = open(path, O_RDONLY | O_CLOEXEC);
    if (a->fd < 0) {
        free(a);
        return NULL;
    }
    a->length = (off_t)length;
    a->give_up = give_up;
    FILE *f = as_file(a);
    if (!f) {
        const int e = errno;
        close(a->fd);
        free(a);
        errno = e;
    }
    return f;
}
