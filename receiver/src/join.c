/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "join.h"

#include <stdlib.h>
#include <string.h>

#define FAR_S       10          /* 1/FAR_S s more than that: not a late packet */
#define HOLD_MAX_NS 50000000ull
#define QUIET_NS    100000000ull

struct join {
    int       streams, channels;
    size_t    row;              /* bytes per output frame */
    size_t    part;             /* bytes per frame of one stream */
    uint32_t  cap;              /* ring length in frames, a power of two */
    int32_t   far;
    uint64_t  hold_ns;
    uint64_t  all;              /* a bit per stream */
    uint8_t  *ring;
    uint64_t *present;          /* per ring frame, a bit per stream */

    int       started;
    uint32_t  next;             /* timestamp of the next frame to release */
    uint32_t  end[JOIN_MAX_STREAMS];   /* timestamp after the last received */
    uint64_t  active, jumped;
    uint64_t  pending_ns;       /* since when something has been waiting */
    int       pending;
    uint64_t  last_ok_ns;
    int32_t   window;           /* frames kept back for a later copy */
    uint64_t  window_ns;
};

struct join *join_create(int streams, int channels, int rate_hz, uint64_t hold_ns, uint64_t late_ns)
{
    if (streams < 1 || streams > JOIN_MAX_STREAMS || channels < 1
        || channels > 64 || rate_hz < 1000 || late_ns > 2000000000ull)
        return NULL;
    struct join *j = calloc(1, sizeof(*j));
    if (!j) return NULL;
    j->streams = streams;
    j->channels = channels;
    j->part = (size_t)channels * 3;
    j->row = j->part * (size_t)streams;
    j->far = rate_hz / FAR_S + (int32_t)(late_ns * (uint64_t)rate_hz / 1000000000ull);
    /* While one stream is waited for, the others move ahead; that must stay
     * well short of looking like a jump. */
    j->hold_ns = hold_ns < HOLD_MAX_NS ? hold_ns : HOLD_MAX_NS;
    j->all = streams == 64 ? ~0ull : (1ull << streams) - 1;
    j->active = j->all;
    for (j->cap = 4096; j->cap < (uint32_t)j->far * 2; ) j->cap *= 2;
    j->ring = calloc(j->cap, j->row);
    j->present = calloc(j->cap, sizeof(*j->present));
    if (!j->ring || !j->present) {
        join_destroy(j);
        return NULL;
    }
    return j;
}

void join_destroy(struct join *j)
{
    if (!j) return;
    free(j->ring);
    free(j->present);
    free(j);
}

void join_set_window(struct join *j, uint32_t frames, uint64_t quiet_ns)
{
    /* What is kept back must stay well inside the ring. */
    const uint32_t most = j->cap / 4;
    j->window = (int32_t)(frames < most ? frames : most);
    j->window_ns = quiet_ns;
}

/* Frames to keep back at `now_ns`: none once the streams have gone quiet,
 * so that the end of what was sent is played too. */
static int32_t kept(const struct join *j, uint64_t now_ns)
{
    if (j->window == 0 || (int64_t)(now_ns - j->last_ok_ns) >= (int64_t)j->window_ns) return 0;
    return j->window;
}

static void start_at(struct join *j, uint32_t ts)
{
    memset(j->present, 0, j->cap * sizeof(*j->present));
    j->started = 1;
    j->next = ts;
    for (int s = 0; s < j->streams; s++) j->end[s] = ts;
    j->active = j->all;
    j->jumped = 0;
    j->pending = 0;
}

enum join_result join_push(struct join *j, int stream, uint32_t ts,
                           const uint8_t *data, size_t frames, uint64_t now_ns)
{
    enum join_result res = JOIN_OK;
    if (stream < 0 || stream >= j->streams || frames == 0
        || frames > (size_t)j->cap / 4)
        return JOIN_DROPPED;
    const uint64_t bit = 1ull << stream;

    if (!j->started) start_at(j, ts);
    int32_t at = (int32_t)(ts - j->next);
    if (at > j->far || at < -j->far) {
        /* This stream is on another timeline. If it is the only one, leave
         * it out; once all have moved, or nothing else is arriving, follow. */
        j->jumped |= bit;
        if ((j->active & ~j->jumped) != 0 && now_ns - j->last_ok_ns < QUIET_NS) {
            j->active &= ~bit;
            return JOIN_DROPPED;
        }
        start_at(j, ts);
        at = 0;
        res = JOIN_RESTARTED;
    }
    j->last_ok_ns = now_ns;
    j->jumped &= ~bit;
    /* Even a packet that is too late shows the stream is back. */
    j->active |= bit;

    size_t skip = 0;
    if (at < 0) {
        skip = (size_t)-(int64_t)at;
        if (skip >= frames) return JOIN_DROPPED;
    }
    if (j->present[(ts + (uint32_t)skip) & (j->cap - 1)] & bit) return JOIN_COPY;
    for (size_t i = skip; i < frames; i++) {
        const uint32_t k = (ts + (uint32_t)i) & (j->cap - 1);
        memcpy(j->ring + k * j->row + (size_t)stream * j->part, data + i * j->part, j->part);
        j->present[k] |= bit;
    }
    const uint32_t end = ts + (uint32_t)frames;
    if ((int32_t)(end - j->end[stream]) > 0) j->end[stream] = end;
    if (!j->pending) {
        j->pending = 1;
        j->pending_ns = now_ns;
    }
    return res;
}

/* Frames that every stream in `set` has delivered. */
static int32_t delivered(const struct join *j, uint64_t set)
{
    int32_t n = INT32_MAX;
    for (int s = 0; s < j->streams; s++) {
        if (!(set >> s & 1)) continue;
        int32_t have = (int32_t)(j->end[s] - j->next);
        if (have < 0) have = 0;
        if (have < n) n = have;
    }
    return n == INT32_MAX ? 0 : n;
}

static uint64_t with_data(const struct join *j)
{
    uint64_t set = 0;
    for (int s = 0; s < j->streams; s++)
        if ((int32_t)(j->end[s] - j->next) > 0) set |= 1ull << s;
    return set;
}

size_t join_pop(struct join *j, uint64_t now_ns, uint8_t *out, size_t cap,
                uint32_t *ts, uint64_t *present)
{
    if (!j->started || !j->pending || cap == 0) return 0;
    int32_t ready = delivered(j, j->active);
    if (ready == 0) {
        if ((int64_t)(now_ns - j->pending_ns) < (int64_t)j->hold_ns) return 0;
        j->active = with_data(j);       /* stop waiting for the others */
        ready = delivered(j, j->active);
        if (ready == 0) {
            j->pending = 0;
            j->active = j->all;
            return 0;
        }
    }
    ready -= kept(j, now_ns);
    if (ready <= 0) return 0;
    const size_t max = (size_t)ready < cap ? (size_t)ready : cap;
    const uint64_t mask = j->present[j->next & (j->cap - 1)];
    size_t n = 0;
    for (; n < max; n++) {
        const uint32_t k = (j->next + (uint32_t)n) & (j->cap - 1);
        if (j->present[k] != mask) break;
        uint8_t *o = out + n * j->row;
        memcpy(o, j->ring + k * j->row, j->row);
        if (mask != j->all)
            for (int s = 0; s < j->streams; s++)
                if (!(mask >> s & 1)) memset(o + (size_t)s * j->part, 0, j->part);
        j->present[k] = 0;
    }
    *ts = j->next;
    *present = mask;
    j->next += (uint32_t)n;
    /* A stream left out must not fall so far behind that its end looks new. */
    for (int s = 0; s < j->streams; s++)
        if ((int32_t)(j->end[s] - j->next) < 0) j->end[s] = j->next;
    j->pending = with_data(j) != 0;
    j->pending_ns = now_ns;
    return n;
}

int64_t join_wait_ns(const struct join *j, uint64_t now_ns)
{
    if (!j->started || !j->pending) return -1;
    const int32_t ready = delivered(j, j->active);
    if (ready > 0) {
        const int32_t keep = kept(j, now_ns);
        if (ready > keep) return 0;
        /* Until the next packet, or until it is clear that none comes. */
        const int64_t quiet = (int64_t)(j->last_ok_ns + j->window_ns - now_ns);
        return quiet > 0 ? quiet : 0;
    }
    const int64_t left = (int64_t)(j->pending_ns + j->hold_ns - now_ns);
    return left > 0 ? left : 0;
}

uint64_t join_active(const struct join *j)
{
    return j->active;
}

void join_fill_dop(uint8_t *data, size_t frames, int streams, uint64_t present)
{
    int from = 0;
    while (from < streams && !(present >> from & 1)) from++;
    if (from == streams) return;
    for (size_t i = 0; i < frames; i++, data += streams * 3) {
        for (int s = 0; s < streams; s++) {
            if (present >> s & 1) continue;
            data[s * 3 + 0] = 0x69;
            data[s * 3 + 1] = 0x69;
            data[s * 3 + 2] = data[from * 3 + 2];
        }
    }
}
