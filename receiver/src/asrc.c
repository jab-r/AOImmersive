/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "asrc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Filter table: ASRC_PHASES + 1 rows of ASRC_TAPS coefficients. Row p is
 * the windowed sinc centred p / ASRC_PHASES of a sample after the centre
 * tap; coefficients for positions between rows are linearly interpolated.
 * The table is shared by every instance and built once. */
#define ASRC_PHASES      4096
#define ASRC_KAISER_BETA 16.7      /* ~160 dB stopband */
#define ASRC_CENTER      (ASRC_TAPS / 2 - 1)
#define ASRC_CHUNK       64        /* frames per S24 conversion chunk */
#define ASRC_MAX_CH      64

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double *g_table;

struct asrc {
    int      channels;
    int      w;          /* next write slot in each channel's history */
    double   ratio;
    double   mu;         /* next output, in samples after the centre tap */
    uint32_t rng;
    double  *hist;       /* channels * 2 * ASRC_TAPS, each slot mirrored */
};

static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    const double q = x * x / 4.0;
    for (int k = 1; k < 200; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) break;
    }
    return sum;
}

static int table_build(void)
{
    if (g_table) return 0;
    double *t = malloc(sizeof(double) * (size_t)(ASRC_PHASES + 1) * ASRC_TAPS);
    if (!t) return -1;
    const double half = ASRC_TAPS / 2.0;
    const double i0b = bessel_i0(ASRC_KAISER_BETA);
    for (int p = 0; p <= ASRC_PHASES; p++) {
        double *row = t + (size_t)p * ASRC_TAPS;
        const double mu = (double)p / ASRC_PHASES;
        double sum = 0.0;
        for (int k = 0; k < ASRC_TAPS; k++) {
            const double x = (double)(k - ASRC_CENTER) - mu;
            const double r = x / half;
            double win = 0.0;
            if (r > -1.0 && r < 1.0)
                win = bessel_i0(ASRC_KAISER_BETA * sqrt(1.0 - r * r)) / i0b;
            const double s = (fabs(x) < 1e-12) ? 1.0
                                               : sin(M_PI * x) / (M_PI * x);
            row[k] = s * win;
            sum += row[k];
        }
        /* Unit DC gain on every row, so level does not ripple with phase. */
        for (int k = 0; k < ASRC_TAPS; k++) row[k] /= sum;
    }
    g_table = t;
    return 0;
}

struct asrc *asrc_create(int channels)
{
    if (channels < 1 || channels > ASRC_MAX_CH) return NULL;
    if (table_build() < 0) return NULL;
    struct asrc *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->hist = calloc((size_t)channels * 2 * ASRC_TAPS, sizeof(double));
    if (!a->hist) {
        free(a);
        return NULL;
    }
    a->channels = channels;
    a->ratio = 1.0;
    a->rng = 0x9E3779B9u;
    return a;
}

void asrc_destroy(struct asrc *a)
{
    if (!a) return;
    free(a->hist);
    free(a);
}

void asrc_reset(struct asrc *a)
{
    memset(a->hist, 0,
           sizeof(double) * (size_t)a->channels * 2 * ASRC_TAPS);
    a->w = 0;
    a->mu = 0.0;
}

void asrc_set_ratio(struct asrc *a, double ratio)
{
    if (!(ratio >= 1.0 - ASRC_MAX_OFFSET)) ratio = 1.0 - ASRC_MAX_OFFSET;
    if (ratio > 1.0 + ASRC_MAX_OFFSET) ratio = 1.0 + ASRC_MAX_OFFSET;
    a->ratio = ratio;
}

double asrc_ratio(const struct asrc *a)
{
    return a->ratio;
}

double asrc_next_out_offset(const struct asrc *a)
{
    /* After the next push the centre tap sits ASRC_TAPS/2 frames behind
     * the frame just pushed, and the next output is mu after that. */
    return a->mu - (double)(ASRC_TAPS / 2);
}

size_t asrc_max_out(size_t n_in)
{
    return n_in + n_in / 128 + 2;
}

size_t asrc_process_f64(struct asrc *a, const double *in, size_t n_in,
                        double *out, size_t out_cap)
{
    const int ch = a->channels;
    double coef[ASRC_TAPS];
    size_t produced = 0;

    for (size_t i = 0; i < n_in; i++) {
        for (int c = 0; c < ch; c++) {
            double *h = a->hist + (size_t)c * 2 * ASRC_TAPS;
            const double v = in ? in[i * (size_t)ch + (size_t)c] : 0.0;
            h[a->w] = v;
            h[a->w + ASRC_TAPS] = v;
        }
        a->w = (a->w + 1) % ASRC_TAPS;

        while (a->mu < 1.0) {
            if (produced == out_cap) return produced;
            const double pos = a->mu * ASRC_PHASES;
            int p = (int)pos;
            if (p >= ASRC_PHASES) p = ASRC_PHASES - 1;
            const double f = pos - (double)p;
            const double *r0 = g_table + (size_t)p * ASRC_TAPS;
            const double *r1 = r0 + ASRC_TAPS;
            for (int k = 0; k < ASRC_TAPS; k++)
                coef[k] = r0[k] + f * (r1[k] - r0[k]);
            for (int c = 0; c < ch; c++) {
                /* Oldest-to-newest window of this channel's history. */
                const double *h = a->hist + (size_t)c * 2 * ASRC_TAPS + a->w;
                double acc = 0.0;
                for (int k = 0; k < ASRC_TAPS; k++) acc += h[k] * coef[k];
                out[produced * (size_t)ch + (size_t)c] = acc;
            }
            produced++;
            a->mu += a->ratio;
        }
        a->mu -= 1.0;
    }
    return produced;
}

static inline double rng_uniform(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return (double)x * (1.0 / 4294967296.0);
}

size_t asrc_process_s24_3le(struct asrc *a, const uint8_t *in, size_t n_in,
                            uint8_t *out, size_t out_cap)
{
    const size_t ch = (size_t)a->channels;
    double fin[ASRC_CHUNK * ASRC_MAX_CH];
    double fout[(ASRC_CHUNK + 4) * ASRC_MAX_CH];
    size_t produced = 0;

    for (size_t done = 0; done < n_in; ) {
        size_t n = n_in - done;
        if (n > ASRC_CHUNK) n = ASRC_CHUNK;
        if (in) {
            const uint8_t *p = in + done * ch * 3;
            for (size_t s = 0; s < n * ch; s++, p += 3) {
                int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                      ((uint32_t)p[2] << 16));
                if (v & 0x800000) v -= 0x1000000;
                fin[s] = (double)v;
            }
        }
        size_t cap = out_cap - produced;
        if (cap > ASRC_CHUNK + 4) cap = ASRC_CHUNK + 4;
        const size_t m = asrc_process_f64(a, in ? fin : NULL, n, fout, cap);
        uint8_t *q = out + produced * ch * 3;
        for (size_t s = 0; s < m * ch; s++, q += 3) {
            /* TPDF dither, +/- 1 LSB peak, then round to 24 bits. */
            const double d = rng_uniform(&a->rng) - rng_uniform(&a->rng);
            double v = floor(fout[s] + d + 0.5);
            if (v > 8388607.0) v = 8388607.0;
            if (v < -8388608.0) v = -8388608.0;
            const uint32_t u = (uint32_t)(int32_t)v;
            q[0] = (uint8_t)(u & 0xFF);
            q[1] = (uint8_t)((u >> 8) & 0xFF);
            q[2] = (uint8_t)((u >> 16) & 0xFF);
        }
        produced += m;
        done += n;
    }
    return produced;
}
