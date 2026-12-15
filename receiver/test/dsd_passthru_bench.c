/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dsd-passthru-bench — an experiment, not part of the receiver.
 *
 * Question: can DSD be corrected while most of the original bits pass
 * through untouched? The idea is a "pass-through re-quantiser": each output
 * bit is the original bit plus a small multi-bit correction, re-quantised
 * to 1 bit by an error-feedback noise shaper,
 *
 *     y = b + c + w        b: original bit, c: correction, w: shaped error
 *     v = sign(y)          the output bit
 *     e = v - y
 *
 * With c = 0 and the shaper at rest, v = b: the stream is unchanged.
 *
 * Stage A, below, tests the re-quantiser alone: no rate change, and a small
 * in-band correction (a tone at -40 dB added to a -6 dB tone of the same
 * frequency). It asks whether any noise-shaper order is both stable and as
 * quiet as full re-modulation (dsd-bench: about -117 dB).
 *
 * See docs/receiver.md, "What was tried", for the outcome. */

#include "dsd_measure.h"

#include <complex.h>
#include <stdio.h>
#include <string.h>

#define MAX_ORDER 7

struct shaper {
    int    order;
    double b[MAX_ORDER + 1], a[MAX_ORDER + 1];   /* (NTF num - den), den */
    double e[MAX_ORDER], w[MAX_ORDER];
};

/* Same construction as dsd_sync.c's modulator, for any order 1..7. */
static void shaper_design(struct shaper *s, int order, double h_inf)
{
    static const double zf[8][MAX_ORDER] = {
        {0}, {0}, {0.5773502692, -0.5773502692},
        {0, 0.7745966692, -0.7745966692},
        {0.3399810436, -0.3399810436, 0.8611363116, -0.8611363116},
        {0, 0.5384693101, -0.5384693101, 0.9061798459, -0.9061798459},
        {0.2386191861, -0.2386191861, 0.6612093865, -0.6612093865,
         0.9324695142, -0.9324695142},
        {0, 0.4058451514, -0.4058451514, 0.7415311856, -0.7415311856,
         0.9491079123, -0.9491079123},
    };
    double complex z0[MAX_ORDER], p[MAX_ORDER], pn[MAX_ORDER + 1],
                   pd[MAX_ORDER + 1];
    memset(s, 0, sizeof(*s));
    s->order = order;
    for (int k = 0; k < order; k++) z0[k] = cexp(I * zf[order][k] * M_PI / 64.0);
    double lo = 0.001, hi = 2.5;
    for (int it = 0; it < 60; it++) {
        const double wc = 0.5 * (lo + hi), W = tan(wc / 2.0);
        double peak = 0.0;
        for (int k = 1; k <= order; k++) {
            const double complex sp = W / cexp(I * M_PI * (2.0 * k + order - 1) / (2.0 * order));
            p[k - 1] = (1.0 + sp) / (1.0 - sp);
        }
        for (int i = 0; i <= 2048; i++) {
            const double complex z = cexp(I * M_PI * i / 2048.0);
            double complex g = 1.0;
            for (int k = 0; k < order; k++) g *= (z - z0[k]) / (z - p[k]);
            if (cabs(g) > peak) peak = cabs(g);
        }
        if (peak > h_inf) hi = wc; else lo = wc;
    }
    memset(pn, 0, sizeof(pn));
    memset(pd, 0, sizeof(pd));
    pn[0] = pd[0] = 1.0;
    for (int i = 0; i < order; i++) {
        for (int k = i + 1; k >= 1; k--) {
            pn[k] -= z0[i] * pn[k - 1];
            pd[k] -= p[i] * pd[k - 1];
        }
    }
    for (int k = 0; k <= order; k++) {
        s->a[k] = creal(pd[k]);
        s->b[k] = creal(pn[k]) - creal(pd[k]);
    }
}

struct stats { size_t flips, stuck; double max_u; int blew; };

/* One pass-through step. Returns the output bit (+1 / -1). */
static inline int shaper_step(struct shaper *s, int bit, double c,
                              struct stats *st)
{
    double w = 0.0;
    for (int k = 0; k < s->order; k++)
        w += s->b[k + 1] * s->e[k] - s->a[k + 1] * s->w[k];
    const double u = c + w, y = (double)bit + u;
    if (fabs(u) > st->max_u) st->max_u = fabs(u);
    if (!(fabs(u) < 1e3)) {
        st->blew = 1;
        memset(s->e, 0, sizeof(s->e));
        memset(s->w, 0, sizeof(s->w));
        return bit;
    }
    const int v = y >= 0.0 ? 1 : -1;
    if (v != bit) st->flips++;
    else if (fabs(u) > 1.0) st->stuck++;   /* wanted to flip, bit was already that way */
    memmove(s->e + 1, s->e, sizeof(double) * (MAX_ORDER - 1));
    memmove(s->w + 1, s->w, sizeof(double) * (MAX_ORDER - 1));
    s->e[0] = (double)v - y;
    s->w[0] = w;
    return v;
}

static void stage_a(int order, double h_inf, double corr_amp)
{
    const size_t n = 200000;
    const double f = 1000.0, w = 2 * M_PI * f / FS_DSD;
    uint8_t *d = make_dsd(f, 0.5, n), *o = calloc(n, 1);
    struct shaper s;
    struct stats st = { 0, 0, 0.0, 0 };
    shaper_design(&s, order, h_inf);
    for (size_t i = 0; i < n * 8; i++) {
        const int bit = (d[i / 8] & (0x80 >> (i % 8))) ? 1 : -1;
        /* In-phase correction: the tone should come out corr_amp louder. */
        const int v = shaper_step(&s, bit, corr_amp * sin(w * (double)i), &st);
        if (v > 0) o[i / 8] |= (uint8_t)(0x80 >> (i % 8));
    }
    struct result r = analyse(o, n, w, 0);
    printf("  order %d  H_inf %.2f  corr %5.3f: tone %+7.3f dB (want %+7.3f)  "
           "noise+dist %7.1f dB  bits changed %6.3f %%  blocked %6.3f %%  "
           "max|u| %8.2f%s\n",
           order, h_inf, corr_amp, r.tone_db, 20 * log10(0.5 + corr_amp),
           r.resid_db, 100.0 * (double)st.flips / (double)(n * 8),
           100.0 * (double)st.stuck / (double)(n * 8), st.max_u,
           st.blew ? "  UNSTABLE" : "");
    free(d);
    free(o);
}

int main(void)
{
    analysis_init();

    /* Sanity: zero correction must leave every bit alone. */
    {
        const size_t n = 50000;
        uint8_t *d = make_dsd(1000, 0.5, n);
        struct shaper s;
        struct stats st = { 0, 0, 0.0, 0 };
        shaper_design(&s, 7, 1.3);
        for (size_t i = 0; i < n * 8; i++)
            shaper_step(&s, (d[i / 8] & (0x80 >> (i % 8))) ? 1 : -1, 0.0, &st);
        printf("zero correction: %zu of %zu bits changed\n\n", st.flips, n * 8);
        free(d);
    }

    printf("Stage A: pass-through re-quantiser alone, 1 kHz at -6 dB, DSD64\n");
    printf("(source DSD measures about -121 dB; full re-modulation about -117 dB)\n");
    const double hs[] = { 1.1, 1.2, 1.3, 1.5 };
    for (int order = 1; order <= 7; order++) {
        for (unsigned i = 0; i < 4; i++) {
            if (order == 1 && i > 0) break;
            stage_a(order, hs[i], 0.005);
        }
    }
    return 0;
}
