/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* join-test: several mono streams must come out as one, every sample at the
 * place its timestamp gives it, whatever the network does. */

#include "join.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000
#define PKT  48
#define MS   1000000ull
#define HOLD 1250000ull

static int fails;

static void check(const char *what, int ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

/* Never zero, and different for every channel and timestamp. */
static uint32_t value(int ch, uint32_t ts)
{
    uint32_t x = ts * 2654435761u ^ (uint32_t)(ch + 1) * 0x9E3779B1u;
    x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13;
    return (x & 0xFFFFFFu) | 1u;
}

struct sim {
    struct join *j;
    int       streams;
    int       begun;
    uint32_t  next;              /* expected timestamp */
    long      frames, wrong, order, missing[JOIN_MAX_STREAMS];
    long      restarts;
    uint64_t  worst_wait_ns, sent_ns;
};

static void send(struct sim *s, int stream, uint32_t ts, int frames, uint64_t now)
{
    uint8_t p[512 * 3];
    for (int i = 0; i < frames; i++) {
        const uint32_t v = value(stream, ts + (uint32_t)i);
        p[i * 3] = (uint8_t)v; p[i * 3 + 1] = (uint8_t)(v >> 8); p[i * 3 + 2] = (uint8_t)(v >> 16);
    }
    if (join_push(s->j, stream, ts, p, (size_t)frames, now) == JOIN_RESTARTED) {
        s->restarts++;
        s->begun = 0;
    }
}

static void drain(struct sim *s, uint64_t now)
{
    static uint8_t out[1024 * JOIN_MAX_STREAMS * 3];
    uint32_t ts;
    uint64_t have;
    size_t n;
    while ((n = join_pop(s->j, now, out, 1024, &ts, &have)) > 0) {
        if (s->begun && ts != s->next) s->order++;
        s->begun = 1;
        s->next = ts + (uint32_t)n;
        s->frames += (long)n;
        if (now - s->sent_ns > s->worst_wait_ns) s->worst_wait_ns = now - s->sent_ns;
        for (size_t i = 0; i < n; i++) {
            for (int c = 0; c < s->streams; c++) {
                const uint8_t *p = out + (i * (size_t)s->streams + (size_t)c) * 3;
                const uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
                const int there = (int)(have >> c & 1);
                if (!there) s->missing[c]++;
                if (v != (there ? value(c, ts + (uint32_t)i) : 0)) s->wrong++;
            }
        }
    }
}

static struct sim begin(int streams)
{
    struct sim s;
    memset(&s, 0, sizeof(s));
    s.streams = streams;
    s.j = join_create(streams, 1, RATE, HOLD, 0);
    if (!s.j) exit(1);
    return s;
}

static int clean(const struct sim *s, long frames)
{
    return s->frames == frames && s->wrong == 0 && s->order == 0;
}

int main(void)
{
    struct sim s;
    uint64_t t;

    /* The 32-bit timestamp wraps during this run. */
    s = begin(2);
    for (uint32_t k = 0; k < 1000; k++) {
        const uint32_t ts = 0xFFFFFFFFu - 20000u + k * PKT;
        t = s.sent_ns = (k + 1) * MS;
        send(&s, (int)(k & 1), ts, PKT, t);
        send(&s, (int)(~k & 1), ts, PKT, t + 100000);
        drain(&s, t + 100000);
    }
    check("two streams, across the timestamp wrap", clean(&s, 48000) && s.missing[0] + s.missing[1] == 0);
    check("released as soon as both are there", s.worst_wait_ns == 100000);
    join_destroy(s.j);

    /* Every 10th packet of stream 1 lost; every 50th of both. */
    s = begin(2);
    for (uint32_t k = 0; k < 1000; k++) {
        t = s.sent_ns = (k + 1) * MS;
        if (k % 50 != 20) send(&s, 0, k * PKT, PKT, t);
        if (k % 10 != 5 && k % 50 != 20) send(&s, 1, k * PKT, PKT, t);
        drain(&s, t);
        drain(&s, t + MS - 1);
    }
    check("losses leave silence of the right length, in that channel only",
          clean(&s, 48000) && s.missing[0] == 20 * PKT && s.missing[1] == 120 * PKT);
    join_destroy(s.j);

    /* Stream 1 stops for 2 s and comes back. */
    s = begin(2);
    uint64_t wait_dead = 0;
    for (uint32_t k = 0; k < 4000; k++) {
        t = s.sent_ns = (k + 1) * MS;
        send(&s, 0, k * PKT, PKT, t);
        drain(&s, t);
        if (k < 1000 || k >= 3000) send(&s, 1, k * PKT, PKT, t + 50000);
        drain(&s, t + 50000);
        if (k == 1010) s.worst_wait_ns = 0;
        if (k == 2990) wait_dead = s.worst_wait_ns;
        drain(&s, t + MS - 1);
    }
    check("a stream that stops does not silence the other", clean(&s, 4000 * PKT) && s.missing[0] == 0);
    check("...does not delay it", wait_dead == 0);
    check("...and is back within two packets", s.missing[1] >= 2000 * PKT && s.missing[1] <= 2002 * PKT);
    join_destroy(s.j);

    /* The longest wait allowed, while the other stream runs on. */
    s = begin(2);
    join_destroy(s.j);
    s.j = join_create(2, 1, RATE, 1000 * MS, 0);
    for (uint32_t k = 0; k < 1000; k++) {
        t = s.sent_ns = (k + 1) * MS;
        send(&s, 0, k * PKT, PKT, t);
        if (k < 500) send(&s, 1, k * PKT, PKT, t);
        drain(&s, t);
    }
    check("a long wait is not mistaken for a jump",
          clean(&s, 48000) && s.restarts == 0 && s.missing[0] == 0 && s.missing[1] == 500 * PKT);
    join_destroy(s.j);

    /* Judged by a time before the packet came in, nothing is missing yet. */
    s = begin(2);
    send(&s, 0, 0, PKT, 100 * MS);
    drain(&s, 99 * MS);
    const int early = s.frames == 0 && join_wait_ns(s.j, 99 * MS) == (int64_t)(MS + HOLD);
    drain(&s, 100 * MS + HOLD);
    check("an earlier clock reading does not end the wait", early && s.frames == PKT);
    join_destroy(s.j);

    /* Stream 1 misses the hold time once, then is merely second as usual. */
    s = begin(2);
    for (uint32_t k = 0; k < 1000; k++) {
        t = s.sent_ns = (k + 1) * 10 * MS;
        send(&s, 0, k * PKT, PKT, t);
        drain(&s, t);
        const uint64_t lag = k == 500 ? 3 * MS : 100000;
        drain(&s, t + lag - 1);
        send(&s, 1, k * PKT, PKT, t + lag);
        drain(&s, t + lag);
    }
    check("one late packet costs one packet", clean(&s, 48000) && s.missing[0] == 0 && s.missing[1] == PKT);
    join_destroy(s.j);

    /* Both senders jump to a new timeline; then only one does. */
    s = begin(2);
    for (uint32_t k = 0; k < 900; k++) {
        t = s.sent_ns = (k + 1) * MS;
        const uint32_t both = k >= 300 ? 10000000u : 0;
        send(&s, 0, both + k * PKT, PKT, t);
        send(&s, 1, both + k * PKT + (k >= 600 ? 900000u : 0), PKT, t);
        drain(&s, t);
    }
    check("a restarted sender is followed, once", s.restarts == 1 && s.wrong == 0);
    check("a stream on another timeline is left out, the other plays on",
          s.order == 0 && s.missing[0] <= PKT && s.missing[1] >= 299 * PKT);
    join_destroy(s.j);

    /* Packet sizes need not match. */
    s = begin(2);
    for (uint32_t k = 0; k < 1000; k++) {
        t = s.sent_ns = (k + 1) * MS;
        for (uint32_t q = 0; q < 8; q++) send(&s, 0, k * PKT + q * 6, 6, t);
        send(&s, 1, k * PKT, PKT, t);
        drain(&s, t);
    }
    check("different packet sizes", clean(&s, 48000) && s.missing[0] + s.missing[1] == 0);
    join_destroy(s.j);

    /* Eight streams with random loss, delay, reordering and duplicates. */
    srand(7);
    s = begin(8);
    static struct { uint64_t at; uint32_t k; int stream; } q[64];
    int nq = 0;
    uint32_t k = 0;
    long sent = 0;
    for (uint64_t us = 0; us < 60000000ull; us += 50) {
        if (us % 1000 == 0) {
            for (int c = 0; c < 8; c++) {
                const int copies = rand() % 100 < 2 ? 0 : rand() % 100 < 2 ? 2 : 1;
                sent += copies > 0;
                for (int d = 0; d < copies && nq < 64; d++) {
                    q[nq].at = us + (uint64_t)(rand() % 100 < 2 ? rand() % 4000 : rand() % 300);
                    q[nq].k = k;
                    q[nq++].stream = c;
                }
            }
            k++;
        }
        for (int i = 0; i < nq; ) {
            if (q[i].at > us) { i++; continue; }
            send(&s, q[i].stream, 4294000000u + q[i].k * PKT, PKT, us * 1000 + MS);
            q[i] = q[--nq];
        }
        drain(&s, us * 1000 + MS);
    }
    long heard = 0;
    for (int c = 0; c < 8; c++) heard += (s.frames - s.missing[c]) / PKT;
    printf("  eight streams, 2 %% lost, 2 %% late, 2 %% doubled, 60 s: %ld frames, wrong %ld, out of "
           "order %ld, %.1f %% of delivered packets played\n", s.frames, s.wrong, s.order, 100.0 * (double)heard / (double)sent);
    check("every sample is right or marked missing", s.wrong == 0 && s.order == 0 && s.restarts == 0
          && s.frames > 59990 * PKT && (double)heard > 0.97 * (double)sent);
    join_destroy(s.j);

    /* Two copies of every packet (SMPTE ST 2022-7): the first way loses
     * every 10th, and the copies come 8 ms later. Run 0 keeps nothing back,
     * run 1 keeps 10 ms. */
    for (int run = 0; run < 2; run++) {
        s = begin(2);
        if (run) join_set_window(s.j, 10 * PKT, 20 * MS);
        long copies = 0;
        long behind = 0;
        for (uint32_t k = 0; k < 1008; k++) {
            t = s.sent_ns = (k + 1) * MS;
            for (int c = 0; c < 2 && k < 1000; c++)
                if (k % 10 != 5) send(&s, c, k * PKT, PKT, t);
            for (int c = 0; c < 2 && k >= 8; c++) {
                uint8_t p[PKT * 3];
                for (uint32_t i = 0; i < PKT; i++) {
                    const uint32_t v = value(c, (k - 8) * PKT + i);
                    p[i * 3] = (uint8_t)v; p[i * 3 + 1] = (uint8_t)(v >> 8); p[i * 3 + 2] = (uint8_t)(v >> 16);
                }
                copies += join_push(s.j, c, (k - 8) * PKT, p, PKT, t + 1000) == JOIN_COPY;
            }
            drain(&s, t + 1000);
            if (k == 500) behind = 501 * PKT - s.frames;
        }
        drain(&s, t + 30 * MS);
        if (!run) {
            check("nothing kept back: a copy that comes 8 ms later is too late",
                  clean(&s, 48000) && s.missing[0] == 100 * PKT && s.missing[1] == 100 * PKT && copies == 0);
        } else {
            check("10 ms kept back: it fills the gap", clean(&s, 48000) && s.missing[0] + s.missing[1] == 0);
            check("the other copies are known as such", copies == 2 * 900);
            check("just 10 ms are kept back", behind == 10 * PKT);
            check("what is kept back is let go when the streams stop", s.frames == 48000);
        }
        join_destroy(s.j);
    }

    /* DoP: the silent channel carries markers, so the DAC stays in DSD. */
    uint8_t d[4 * 3 * 3] = { 0 };
    int ok = 1;
    for (int i = 0; i < 4; i++) d[(i * 3 + 1) * 3 + 2] = i & 1 ? 0xFA : 0x05;
    join_fill_dop(d, 4, 3, 1u << 1);
    for (int i = 0; i < 4; i++)
        for (int c = 0; c < 3; c++) {
            const uint8_t *p = d + (i * 3 + c) * 3;
            ok &= p[2] == (i & 1 ? 0xFA : 0x05) && (c == 1 || (p[0] == 0x69 && p[1] == 0x69));
        }
    check("missing DoP channels get DSD silence with the right markers", ok);

    printf("join-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
