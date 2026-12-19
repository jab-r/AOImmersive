/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "conceal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define ORDER        32
#define FIT          960        /* samples the predictor is fitted to: 20 ms */
#define FIT_RATE     48000      /* at about this rate, whatever the stream's */
#define STEP_MAX     16
#define TAPS         8          /* on either side, to put the samples between back */
#define LOW          64         /* a ring of predicted samples: more than ORDER + 2 TAPS */
#define FULL_S       0.002      /* the prediction is played in full, */
#define GONE_S       0.010      /* and has faded to nothing */
#define FADE_S       0.00067    /* cross-fade into the stream that is back */
#define FADE_MIN     16

struct channel {
    int32_t *hist;              /* the last `len` samples that were played: a ring, */
    size_t   at;                /* written here next, */
    size_t   have;              /* and this many of them are real */
    double   a[ORDER + 1];      /* x[n] = -sum a[i] x[n-i] */
    double   low[LOW];          /* every step-th sample, as it was and as predicted: a ring; */
    long     low_m;             /* the newest in it, counted in steps from the last real sample, */
    size_t   out;               /* and how many samples were made from them since */
    int      model;             /* a[] is fitted and mem[] is running */
    size_t   gap;               /* frames predicted since the stream was last there */
    size_t   fade;              /* frames of cross-fade still to do */
};

struct conceal {
    int             streams, channels;
    size_t          len, full, gone, fade;
    size_t          step;       /* the predictor looks at every step-th sample */
    double         *sinc;       /* step * 2 TAPS: the samples between, from those */
    struct channel *ch;         /* streams * channels */
    double         *f, *b;      /* for the fit */
};

static int32_t get24(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8) >> 8;
}

static void put24(uint8_t *p, double v)
{
    const int32_t s = v >= 8388607.0 ? 8388607 : v <= -8388608.0 ? -8388608 : (int32_t)lrint(v);
    p[0] = (uint8_t)s;
    p[1] = (uint8_t)(s >> 8);
    p[2] = (uint8_t)(s >> 16);
}

struct conceal *conceal_create(int streams, int channels, int rate_hz)
{
    if (streams < 1 || streams > 64 || channels < 1 || channels > 64 || rate_hz < 1000) return NULL;
    struct conceal *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->streams = streams;
    c->channels = channels;
    /* A stream at a high rate is the same sound with more samples between.
     * Fitted to all of them the predictor would see 20 ms as one slow
     * curve; fitted to every step-th it sees what it sees at 48 kHz, and
     * each sample is then predicted from those a step apart. */
    c->step = (size_t)((rate_hz + FIT_RATE / 2) / FIT_RATE);
    if (c->step < 1) c->step = 1;
    if (c->step > STEP_MAX) c->step = STEP_MAX;
    c->len = FIT * c->step;
    c->full = (size_t)(FULL_S * rate_hz);
    c->gone = (size_t)(GONE_S * rate_hz);
    c->fade = (size_t)(FADE_S * rate_hz);
    if (c->fade < FADE_MIN) c->fade = FADE_MIN;
    const size_t n = (size_t)streams * (size_t)channels;
    c->ch = calloc(n, sizeof(*c->ch));
    c->f = calloc(FIT, sizeof(*c->f));
    c->b = calloc(FIT, sizeof(*c->b));
    c->sinc = calloc(c->step * 2 * TAPS, sizeof(*c->sinc));
    int ok = c->ch && c->f && c->b && c->sinc;
    for (size_t ph = 0; ok && ph < c->step; ph++) {
        /* A sample `ph` of `step` past one of the predicted ones, from the
         * TAPS before it and after: a sinc under a Hann window. */
        for (int k = 0; k < 2 * TAPS; k++) {
            const double x = (double)ph / (double)c->step - (double)(k - TAPS + 1);
            const double w = 0.5 + 0.5 * cos(M_PI * x / TAPS);
            c->sinc[ph * 2 * TAPS + (size_t)k] = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x) * w;
        }
    }
    for (size_t i = 0; ok && i < n; i++) ok = (c->ch[i].hist = calloc(c->len, sizeof(int32_t))) != NULL;
    if (!ok) {
        conceal_destroy(c);
        return NULL;
    }
    return c;
}

void conceal_destroy(struct conceal *c)
{
    if (!c) return;
    if (c->ch)
        for (size_t i = 0; i < (size_t)c->streams * (size_t)c->channels; i++) free(c->ch[i].hist);
    free(c->ch);
    free(c->f);
    free(c->b);
    free(c->sinc);
    free(c);
}

void conceal_reset(struct conceal *c)
{
    for (size_t i = 0; i < (size_t)c->streams * (size_t)c->channels; i++) {
        struct channel *h = &c->ch[i];
        h->have = 0;
        h->at = 0;
        h->model = 0;
        h->gap = 0;
        h->fade = 0;
    }
}

static void remember(const struct conceal *c, struct channel *h, int32_t v)
{
    h->hist[h->at] = v;
    h->at = h->at + 1 == c->len ? 0 : h->at + 1;
    if (h->have < c->len) h->have++;
}

/* The sample played `back` frames ago; 1 is the last. */
static int32_t past(const struct conceal *c, const struct channel *h, size_t back)
{
    return h->hist[(h->at + c->len - back) % c->len];
}

/* DoP has 0x05 and 0xFA in turn where PCM has its top byte. */
static int is_dop(const struct conceal *c, const struct channel *h)
{
    if (h->have < 4) return 0;
    for (size_t back = 1; back <= 4; back++) {
        const uint8_t top = (uint8_t)((uint32_t)past(c, h, back) >> 16);
        const uint8_t before = (uint8_t)((uint32_t)past(c, h, back + 1 > 4 ? back - 1 : back + 1) >> 16);
        if ((top != 0x05 && top != 0xFA) || before != (uint8_t)(top ^ 0xFF)) return 0;
    }
    return 1;
}

/* Fit the predictor to the history (Burg). False if there is nothing to
 * carry on: too little history, silence, or DoP. */
static int fit(struct conceal *c, struct channel *h)
{
    const size_t n = FIT;
    if (h->have < c->len || is_dop(c, h)) return 0;
    double energy = 0.0;
    for (size_t i = 0; i < n; i++) {
        c->f[i] = c->b[i] = (double)past(c, h, (n - i) * c->step);
        energy += c->f[i] * c->f[i];
    }
    if (energy <= 0.0) return 0;
    double *a = h->a, was[ORDER + 1];
    memset(a, 0, sizeof(h->a));
    a[0] = 1.0;
    for (size_t m = 1; m <= ORDER; m++) {
        double num = 0.0, den = 0.0;
        for (size_t i = m; i < n; i++) {
            num += c->f[i] * c->b[i - 1];
            den += c->f[i] * c->f[i] + c->b[i - 1] * c->b[i - 1];
        }
        /* Nothing left to predict: the lower orders say it all. */
        if (den <= energy * 1e-12) break;
        const double k = -2.0 * num / den;
        memcpy(was, a, sizeof(was));
        for (size_t i = 1; i < m; i++) a[i] = was[i] + k * was[m - i];
        a[m] = k;
        for (size_t i = n - 1; i >= m; i--) {
            const double fi = c->f[i], bi = c->b[i - 1];
            c->f[i] = fi + k * bi;
            c->b[i] = bi + k * fi;
        }
    }
    for (long m = 0; m > -LOW; m--) h->low[(size_t)(m + 16 * LOW) % LOW] = (double)past(c, h, 1 + (size_t)-m * c->step);
    h->low_m = 0;
    h->out = 0;
    return 1;
}

/* The next sample of the sound carried on. */
static double predict(const struct conceal *c, struct channel *h)
{
    const size_t j = ++h->out;                   /* samples after the last real one */
    const long at = (long)(j / c->step);
    const double *w = c->sinc + (j % c->step) * 2 * TAPS;
    while (h->low_m < at + TAPS) {
        double y = 0.0;
        for (long i = 1; i <= ORDER; i++) y -= h->a[i] * h->low[(size_t)(h->low_m + 1 - i + 16 * LOW) % LOW];
        if (y > 8388607.0) y = 8388607.0;
        if (y < -8388608.0) y = -8388608.0;
        h->low_m++;
        h->low[(size_t)(h->low_m + 16 * LOW) % LOW] = y;
    }
    double v = 0.0;
    for (int k = 0; k < 2 * TAPS; k++) v += w[k] * h->low[(size_t)(at + k - TAPS + 1 + 16 * LOW) % LOW];
    return v;
}

/* How much of the prediction is played, this many frames into a gap. */
static double level(const struct conceal *c, size_t at)
{
    if (at < c->full) return 1.0;
    if (at >= c->gone) return 0.0;
    return (double)(c->gone - at) / (double)(c->gone - c->full);
}

size_t conceal_run(struct conceal *c, uint8_t *block, size_t frames, uint64_t present)
{
    const size_t row = (size_t)c->streams * (size_t)c->channels * 3;
    size_t filled = 0;
    for (int s = 0; s < c->streams; s++) {
        const int here = (int)(present >> s & 1);
        for (int k = 0; k < c->channels; k++) {
            struct channel *h = &c->ch[s * c->channels + k];
            uint8_t *p = block + ((size_t)s * (size_t)c->channels + (size_t)k) * 3;
            if (!here) {
                if (h->gap == 0) h->model = fit(c, h);
                size_t done = 0;
                for (size_t i = 0; i < frames; i++, p += row) {
                    int32_t v = 0;
                    if (h->model && h->gap < c->gone) {
                        put24(p, predict(c, h) * level(c, h->gap));
                        v = get24(p);
                        done = i + 1;
                    }
                    h->gap++;
                    remember(c, h, v);
                }
                if (done > filled) filled = done;
                continue;
            }
            if (h->gap) {
                /* Back. Where the prediction was still playing, it is faded
                 * into the stream; after silence the stream fades in. */
                h->fade = h->model ? c->fade : 0;
            }
            for (size_t i = 0; i < frames; i++, p += row) {
                int32_t v = get24(p);
                if (h->fade) {
                    const double w = 1.0 - (double)h->fade / (double)(c->fade + 1);
                    const double y = predict(c, h) * level(c, h->gap);
                    put24(p, w * (double)v + (1.0 - w) * y);
                    v = get24(p);
                    h->fade--;
                    h->gap++;
                    if (i + 1 > filled) filled = i + 1;
                }
                remember(c, h, v);
            }
            if (!h->fade) {
                h->gap = 0;
                h->model = 0;
            }
        }
    }
    return filled;
}
