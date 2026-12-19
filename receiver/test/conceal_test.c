/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Lost packets bridged: how close the bridge is to what was lost, that it
 * has no edges, and that everything else comes out as it went in. */
#include "conceal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(const char *what, int ok)
{
    printf("  %-68s %s\n", what, ok ? "ok" : "FAIL");
    fails |= !ok;
}

static uint32_t rng = 0x2545F491u;

static double noise(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng / 2147483648.0 - 1.0;
}

static void put(uint8_t *p, int32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
}

static int32_t get(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8) >> 8;
}

enum kind { SINE, CHORD, NOISE };

/* One channel of sound, as 24-bit samples. */
static int32_t *sound(enum kind k, int rate, size_t n)
{
    int32_t *x = malloc(n * sizeof(*x));
    for (size_t i = 0; i < n; i++) {
        const double t = (double)i / rate;
        double v = 0.0;
        if (k == SINE) v = 0.5 * sin(2 * M_PI * 1000.0 * t);
        else if (k == CHORD)
            v = 0.2 * sin(2 * M_PI * 220.0 * t) + 0.15 * sin(2 * M_PI * 277.2 * t + 1.0)
              + 0.12 * sin(2 * M_PI * 329.6 * t + 2.0) + 0.06 * sin(2 * M_PI * 1760.0 * t)
              + 0.03 * sin(2 * M_PI * 5274.0 * t) + 0.0005 * noise();
        else v = 0.25 * noise();
        x[i] = (int32_t)lrint(v * 8388607.0);
    }
    return x;
}

/* Run `x` through in packets of `pkt` frames, as one mono stream, with the
 * packets from `lose` on lost, `lost` of them. Returns what came out. */
static int32_t *run(const int32_t *x, size_t n, int rate, size_t pkt, size_t lose, size_t lost, size_t *filled)
{
    struct conceal *c = conceal_create(1, 1, rate);
    int32_t *y = malloc(n * sizeof(*y));
    uint8_t *block = malloc(pkt * 3);
    size_t f = 0;
    for (size_t at = 0, k = 0; at + pkt <= n; at += pkt, k++) {
        const int here = k < lose || k >= lose + lost;
        for (size_t i = 0; i < pkt; i++) put(block + i * 3, here ? x[at + i] : 0);
        f += conceal_run(c, block, pkt, here ? 1 : 0);
        for (size_t i = 0; i < pkt; i++) y[at + i] = get(block + i * 3);
    }
    if (filled) *filled = f;
    free(block);
    conceal_destroy(c);
    return y;
}

static double rms(const int32_t *a, const int32_t *b, size_t from, size_t to)
{
    double e = 0.0;
    for (size_t i = from; i < to; i++) {
        const double d = (double)a[i] - (b ? (double)b[i] : 0.0);
        e += d * d;
    }
    return sqrt(e / (double)(to - from));
}

static double step(const int32_t *a, size_t from, size_t to)
{
    double m = 0.0;
    for (size_t i = from; i < to; i++)
        if (fabs((double)a[i] - (double)a[i - 1]) > m) m = fabs((double)a[i] - (double)a[i - 1]);
    return m;
}

/* One lost packet at `rate`: the error over the gap and the cross-fade,
 * against the sound itself, in dB. */
static double one_gap(enum kind k, int rate, size_t pkt, const char *name)
{
    const size_t n = (size_t)rate, lose = n / pkt / 2, g0 = lose * pkt, g1 = g0 + pkt + (size_t)rate / 1000;
    int32_t *x = sound(k, rate, n);
    size_t filled;
    int32_t *y = run(x, n, rate, pkt, lose, 1, &filled);
    const double err = 20 * log10(rms(y, x, g0, g1) / rms(x, NULL, g0, g1) + 1e-12);
    int same = 1;
    for (size_t i = 0; i < n - n % pkt; i++)
        if ((i < g0 || i >= g1) && x[i] != y[i]) same = 0;
    printf("  %-34s the bridge is %6.1f dB from what was lost%s\n", name, err, same ? "" : "   CHANGED ELSEWHERE");
    fails |= !same;
    /* No edge: the largest step from one sample to the next is no more than
     * the sound itself makes anywhere. */
    if (step(y, g0, g1 + 1) > 1.05 * step(x, 1, n) + 2.0) {
        printf("  %-34s has an edge: a step of %.0f, the sound's largest is %.0f   FAIL\n", name,
               step(y, g0, g1 + 1), step(x, 1, n));
        fails = 1;
    }
    free(x);
    free(y);
    return err;
}

static void test_gaps(void)
{
    printf("one lost packet\n");
    check("a tone at 48 kHz: carried through, 50 dB under it",
          one_gap(SINE, 48000, 48, "1 kHz, 48 kHz") < -50.0);
    check("a chord with overtones and a little noise: 20 dB under",
          one_gap(CHORD, 48000, 48, "chord, 48 kHz") < -20.0);
    check("44.1 kHz", one_gap(CHORD, 44100, 48, "chord, 44.1 kHz") < -20.0);
    check("96 kHz", one_gap(CHORD, 96000, 96, "chord, 96 kHz") < -20.0);
    check("384 kHz", one_gap(CHORD, 384000, 384, "chord, 384 kHz") < -20.0);
    /* Noise cannot be predicted; the bridge must only do no harm. */
    const double e = one_gap(NOISE, 48000, 48, "noise, 48 kHz");
    check("noise: no louder than leaving it out, and no edge", e < 1.0);
}

static void test_against_silence(void)
{
    printf("against silence in the gap\n");
    const int rate = 48000;
    const size_t n = 48000, pkt = 48, lose = 500, g0 = lose * pkt, g1 = g0 + pkt;
    int32_t *x = sound(CHORD, rate, n);
    int32_t *y = run(x, n, rate, pkt, lose, 1, NULL);
    const double mute = step(x, g0, g0 + 1) > fabs((double)x[g0 - 1]) ? step(x, g0, g0 + 1) : fabs((double)x[g0 - 1]);
    printf("  silence would step by %.0f at the gap's start; the bridge steps by %.0f at most; the sound by %.0f\n",
           mute, step(y, g0, g1 + 40), step(x, 1, n));
    check("the bridge has no step larger than the sound's own", step(y, g0, g1 + 40) <= 1.05 * step(x, 1, n) + 2.0);
    check("its error is 20 dB under that of silence",
          rms(y, x, g0, g1) < 0.1 * rms(x, NULL, g0, g1));
    free(x);
    free(y);
}

static void test_long(void)
{
    printf("a long gap\n");
    const int rate = 48000;
    const size_t n = 48000, pkt = 48, lose = 400, g0 = lose * pkt;
    int32_t *x = sound(CHORD, rate, n);
    size_t filled;
    int32_t *y = run(x, n, rate, pkt, lose, 30, &filled);      /* 30 ms */
    check("2 ms in full", rms(y, x, g0, g0 + 96) < 0.2 * rms(x, NULL, g0, g0 + 96));
    check("quieter at 6 ms than at 3", rms(y, NULL, g0 + 264, g0 + 312) < rms(y, NULL, g0 + 120, g0 + 168));
    int silent = 1;
    for (size_t i = g0 + 480; i < g0 + 30 * pkt; i++) silent &= y[i] == 0;
    check("silent from 10 ms on", silent);
    check("counted as filled: the 10 ms and the fade back in", filled == 480 + 32);
    const size_t back = g0 + 30 * pkt;
    check("the stream fades in: no edge where it is back", fabs((double)y[back]) < 0.1 * rms(x, NULL, back, back + 480)
          && step(y, back, back + 64) <= 1.05 * step(x, 1, n) + 2.0);
    int same = 1;
    for (size_t i = back + 32; i < n; i++) same &= x[i] == y[i];
    check("and is itself again after 32 samples", same);
    free(x);
    free(y);

    /* Packets 500, 503 and 504: the second gap begins on what the first left. */
    x = sound(CHORD, rate, n);
    struct conceal *c = conceal_create(1, 1, rate);
    y = malloc(n * sizeof(*y));
    uint8_t block[48 * 3];
    for (size_t at = 0, k = 0; at + pkt <= n; at += pkt, k++) {
        const int here = !(k == 500 || k == 503 || k == 504);
        for (size_t i = 0; i < pkt; i++) put(block + i * 3, here ? x[at + i] : 0);
        conceal_run(c, block, pkt, here ? 1 : 0);
        for (size_t i = 0; i < pkt; i++) y[at + i] = get(block + i * 3);
    }
    const double e1 = 20 * log10(rms(y, x, 500 * pkt, 501 * pkt) / rms(x, NULL, 500 * pkt, 501 * pkt));
    const double e2 = 20 * log10(rms(y, x, 503 * pkt, 505 * pkt) / rms(x, NULL, 503 * pkt, 505 * pkt));
    printf("  three packets lost within 5 ms: the bridges are %.1f and %.1f dB from what was lost\n", e1, e2);
    check("each bridged without an edge; 2 ms are carried on less well than 1", e1 < -20.0 && e2 < -3.0
          && step(y, 500 * pkt, 506 * pkt) <= 1.05 * step(x, 1, n) + 2.0);
    conceal_destroy(c);
    free(x);
    free(y);
}

static void test_untouched(void)
{
    printf("what is left alone\n");
    const int rate = 48000;
    const size_t pkt = 48;
    struct conceal *c = conceal_create(2, 1, rate);
    uint8_t block[48 * 6], was[48 * 6];
    int same = 1, others = 1, bridged = 0;
    size_t filled = 0;
    for (size_t k = 0; k < 400; k++) {
        const uint64_t present = k == 300 ? 1 : 3;      /* the second stream loses one packet */
        for (size_t i = 0; i < pkt; i++) {
            const double t = (double)(k * pkt + i) / rate;
            put(block + i * 6, (int32_t)lrint(3e6 * sin(2 * M_PI * 440 * t)));
            put(block + i * 6 + 3, present == 3 ? (int32_t)lrint(2e6 * sin(2 * M_PI * 660 * t)) : 0);
        }
        memcpy(was, block, sizeof(block));
        const size_t f = conceal_run(c, block, pkt, present);
        filled += f;
        for (size_t i = 0; i < pkt; i++) {
            if (memcmp(block + i * 6, was + i * 6, 3) != 0) others = 0;
            if (k != 300 && k != 301 && memcmp(block + i * 6 + 3, was + i * 6 + 3, 3) != 0) same = 0;
            if (k == 300 && get(block + i * 6 + 3) != 0) bridged = 1;
        }
    }
    check("without a loss every sample is as it came", same);
    check("the stream that arrived is not touched while the other is bridged", others && bridged);
    check("filled: the packet and the cross-fade", filled == 48 + 32);
    conceal_destroy(c);

    c = conceal_create(1, 2, rate);
    memset(block, 0, sizeof(block));
    check("nothing before it: a gap at the very start stays silent",
          conceal_run(c, block, pkt, 0) == 0 && block[0] == 0 && block[100] == 0);
    for (size_t k = 0; k < 20; k++) {
        memset(block, 0, sizeof(block));
        conceal_run(c, block, pkt, 1);
    }
    check("silence before it: stays silent", conceal_run(c, block, pkt, 0) == 0);
    conceal_reset(c);
    uint8_t marker = 0x05;
    for (size_t k = 0; k < 40; k++) {
        for (size_t i = 0; i < pkt; i++, marker ^= 0xFF)
            for (int ch = 0; ch < 2; ch++) put(block + (i * 2 + (size_t)ch) * 3, (int32_t)((uint32_t)marker << 16 | 0x6969));
        conceal_run(c, block, pkt, 1);
    }
    memset(block, 0, sizeof(block));
    int zeros = conceal_run(c, block, pkt, 0) == 0;
    for (size_t i = 0; i < sizeof(block); i++) zeros &= block[i] == 0;
    check("DSD as DoP: never touched", zeros);
    for (size_t k = 0; k < 20; k++) {
        for (size_t i = 0; i < pkt * 2; i++) put(block + i * 3, (int32_t)lrint(1e6 * sin(0.1 * (double)(k * pkt * 2 + i))));
        conceal_run(c, block, pkt, 1);
    }
    conceal_reset(c);
    memset(block, 0, sizeof(block));
    check("after a reset there is nothing to carry on", conceal_run(c, block, pkt, 0) == 0);
    conceal_destroy(c);
    check("bad arguments", !conceal_create(0, 1, 48000) && !conceal_create(1, 0, 48000) && !conceal_create(1, 1, 10));
}

int main(void)
{
    test_gaps();
    test_against_silence();
    test_long();
    test_untouched();
    printf(fails ? "conceal-test: FAILED\n" : "conceal-test: ALL PASS\n");
    return fails;
}
