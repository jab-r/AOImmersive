#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Shared by the DSD benches: making reference DSD64 from a sine, and
 * measuring a 1-bit stream (20 kHz low-pass, fit and remove the tone, what
 * is left is noise plus distortion in the audio band). */

#include "dsd_sync.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FS_DSD   2822400.0
#define AN_TAPS  8192
#define AN_DECIM 16

static double g_an[AN_TAPS];

static double i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 200; k++) { t *= x * x / 4 / k / k; s += t; }
    return s;
}

static void analysis_init(void)
{
    /* 20 kHz pass, 24 kHz stop, ~150 dB. */
    const double fc = 22000.0 / FS_DSD, beta = 15.0, mid = (AN_TAPS - 1) / 2.0;
    double sum = 0;
    for (int i = 0; i < AN_TAPS; i++) {
        const double x = i - mid, r = x / (mid + 0.5);
        g_an[i] = sin(2 * M_PI * fc * x) / (M_PI * x) *
                  i0(beta * sqrt(1 - r * r)) / i0(beta);
        sum += g_an[i];
    }
    for (int i = 0; i < AN_TAPS; i++) g_an[i] /= sum;
}

struct result { double tone_db, resid_db, delay_bits; };

/* Analyse n bytes of 1-bit data carrying a tone of w rad per bit whose
 * phase at bit 0 should be ph0. */
static struct result analyse(const uint8_t *d, size_t n, double w, double ph0)
{
    const size_t bits = n * 8, skip = 400000;
    float *x = malloc(bits * sizeof(float));
    for (size_t i = 0; i < bits; i++)
        x[i] = (d[i / 8] & (0x80 >> (i % 8))) ? 1.0f : -1.0f;
    const size_t m = (bits - skip - AN_TAPS) / AN_DECIM;
    double *y = malloc(m * sizeof(double));
    double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0;
    for (size_t j = 0; j < m; j++) {
        const float *p = x + skip + j * AN_DECIM;
        double acc = 0;
        for (int k = 0; k < AN_TAPS; k++) acc += p[k] * g_an[k];
        y[j] = acc;
        const double t = (double)(skip + j * AN_DECIM) + (AN_TAPS - 1) / 2.0;
        const double s = sin(w * t), c = cos(w * t);
        ss += s * s; sc += s * c; cc += c * c; ys += acc * s; yc += acc * c;
    }
    const double det = ss * cc - sc * sc;
    const double a = (ys * cc - yc * sc) / det, b = (yc * ss - ys * sc) / det;
    double r2 = 0;
    for (size_t j = 0; j < m; j++) {
        const double t = (double)(skip + j * AN_DECIM) + (AN_TAPS - 1) / 2.0;
        const double e = y[j] - a * sin(w * t) - b * cos(w * t);
        r2 += e * e;
    }
    struct result r;
    r.tone_db = 10 * log10((a * a + b * b) / 2 * 2);   /* peak re full scale */
    r.resid_db = 10 * log10(r2 / (double)m * 2);       /* re full-scale sine */
    double dph = atan2(b, a) - ph0;
    dph -= 2 * M_PI * floor(dph / (2 * M_PI) + 0.5);
    r.delay_bits = -dph / w;
    free(x);
    free(y);
    return r;
}

static uint8_t *make_dsd(double f, double amp, size_t n)
{
    struct dsd_mod *m = dsd_mod_create();
    uint8_t *d = malloc(n);
    double in[8];
    for (size_t i = 0; i < n; i++) {
        for (int b = 0; b < 8; b++)
            in[b] = amp * sin(2 * M_PI * f / FS_DSD * (double)(i * 8 + (size_t)b));
        dsd_mod_run(m, in, 1, d + i);
    }
    dsd_mod_destroy(m);
    return d;
}

