/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dsd-bench — measures the DSD rate-trim path (dsd_sync.c) and reproduces
 * the DSD figures in docs/receiver.md. Portable C; no audio hardware.
 *
 * Reference DSD64 is made from a sine with the project's own modulator,
 * passed through decode -> interpolate -> re-modulate, and analysed: the
 * bits are low-passed to 20 kHz, the tone is fitted and removed, and what
 * is left is noise plus distortion in the audio band. 0 dB is DSD full
 * scale (100 % modulation); SACD's reference level is -6 dB on this scale. */

#include "dsd_sync.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FS_DSD   2822400.0
#define AN_TAPS  8192
#define AN_DECIM 16

static int g_fail;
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

static void case_source(double f, double amp)
{
    const size_t n = 200000;
    uint8_t *d = make_dsd(f, amp, n);
    struct result r = analyse(d, n, 2 * M_PI * f / FS_DSD, 0);
    printf("  modulator alone    %6.0f Hz at %6.1f dB: tone %6.2f dB, "
           "noise+distortion %7.1f dB\n", f, 20 * log10(amp), r.tone_db,
           r.resid_db);
    free(d);
}

static double case_sync(double f, double amp, double ppm, double bound)
{
    const size_t n = 200000;
    const double ratio = 1.0 + ppm * 1e-6;
    uint8_t *d = make_dsd(f, amp, n);
    uint8_t *o = malloc(n + n / 64 + 64);
    struct dsd_sync *s = dsd_sync_create(1);
    dsd_sync_set_ratio(s, ratio);
    const double off = dsd_sync_next_out_offset(s);
    size_t m = 0;
    for (size_t i = 0; i < n; i += 48)
        m += dsd_sync_process(s, d + i, (n - i < 48) ? n - i : 48, o + m, 64);
    dsd_sync_destroy(s);
    /* Output bit k sits at input bit (off*8 + k*ratio). */
    const double w_in = 2 * M_PI * f / FS_DSD;
    struct result r = analyse(o, m, w_in * ratio, w_in * off * 8.0);
    printf("  trimmed %+6.0f ppm %6.0f Hz at %6.1f dB: tone %6.2f dB, "
           "noise+distortion %7.1f dB, timing error %+.2f bits\n",
           ppm, f, 20 * log10(amp), r.tone_db, r.resid_db, r.delay_bits);
    if (r.resid_db > bound || fabs(r.delay_bits) > (amp < 0.01 ? 4.0 : 0.5) ||
        fabs(r.tone_db - 20 * log10(amp)) > 0.05)
        g_fail = 1;
    free(d);
    free(o);
    return r.resid_db;
}

static void case_dop(void)
{
    enum { CH = 2, N = 1001 };
    uint8_t dsd[N * CH], pcm[(N / 2 + 2) * CH * 3], back[(N + 2) * CH];
    struct dop_enc e;
    for (int i = 0; i < N * CH; i++) dsd[i] = (uint8_t)(rand() & 0xFF);
    dop_enc_init(&e, CH);
    /* Odd-sized pieces, so frames straddle calls. */
    size_t w = dop_pack(&e, dsd, 333, pcm);
    w += dop_pack(&e, dsd + 333 * CH, 1, pcm + w * CH * 3);
    w += dop_pack(&e, dsd + 334 * CH, N - 334, pcm + w * CH * 3);
    int ok = (w == N / 2) && e.have_half && dop_check(pcm, w, CH);
    for (size_t f = 1; f < w && ok; f++)
        ok = pcm[f * CH * 3 + 2] != pcm[(f - 1) * CH * 3 + 2];
    dop_unpack(pcm, w, CH, back);
    ok = ok && memcmp(back, dsd, w * 2 * CH) == 0;
    dop_idle(&e, 4, pcm);
    ok = ok && dop_check(pcm, 4, CH) && pcm[0] == 0x69 && pcm[1] == 0x69;
    printf("DoP pack / unpack round trip: %s\n\n", ok ? "ok" : "FAIL");
    if (!ok) g_fail = 1;
}

int main(void)
{
    analysis_init();
    case_dop();

    printf("Reference modulator (7th order), DSD64, audio band 0-20 kHz\n");
    case_source(1000, 0.5);
    case_source(1000, 0.001);
    const double amps[] = { 0.5, 0.6, 0.7, 0.75, 0.8 };
    printf("  overload search at 1 kHz:");
    for (unsigned i = 0; i < 5; i++) {
        uint8_t *d = make_dsd(1000, amps[i], 200000);
        struct result r = analyse(d, 200000, 2 * M_PI * 1000 / FS_DSD, 0);
        printf("  %.2f -> %.0f dB", amps[i], r.resid_db);
        free(d);
    }
    printf("\n\nDecode -> interpolate -> re-modulate\n");
    case_sync(1000, 0.5, 0, -100);
    case_sync(1000, 0.5, 20, -100);
    case_sync(1000, 0.5, -200, -100);
    case_sync(1000, 0.5, 500, -100);
    case_sync(10000, 0.5, 20, -100);
    case_sync(19000, 0.5, 20, -100);
    case_sync(1000, 0.001, 20, -100);
    case_sync(1000, 0.708, 20, -100);
    case_sync(19000, 0.708, 20, -100);
    case_sync(1000, 0.75, 20, -100);

    /* Throughput: how many times faster than real time one channel of
     * DSD64 goes through the whole path on this machine, one core. */
    {
        const size_t n = 352800 * 4;
        uint8_t *d = malloc(n), *o = malloc(64);
        for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(rand() & 1 ? 0x69 : 0x96);
        struct dsd_sync *t = dsd_sync_create(1);
        dsd_sync_set_ratio(t, 1.00002);
        const clock_t c0 = clock();
        for (size_t i = 0; i < n; i += 48) dsd_sync_process(t, d + i, 48, o, 64);
        const double sec = (double)(clock() - c0) / CLOCKS_PER_SEC;
        printf("\nthroughput: 4 s of mono DSD64 in %.2f s of CPU "
               "(%.1fx real time on this machine)\n", sec, 4.0 / sec);
        dsd_sync_destroy(t);
        free(d);
        free(o);
    }

    /* A gap must not upset the modulator. */
    struct dsd_sync *s = dsd_sync_create(2);
    uint8_t in[96], out[200];
    memset(in, 0x69, sizeof(in));
    size_t m = dsd_sync_process(s, in, 48, out, 100);
    m += dsd_sync_process_gap(s, 48, out, 100);
    m += dsd_sync_process(s, in, 48, out, 100);
    dsd_sync_destroy(s);
    printf("\ngap handling: %zu frames out for 144 in\n", m);
    if (m != 144) g_fail = 1;

    printf("%s\n", g_fail ? "FAIL" : "PASS");
    return g_fail;
}
