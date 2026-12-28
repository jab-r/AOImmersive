/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "dsd_sync.h"

#include "asrc.h"

#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MOD_ORDER    7
#define MOD_OSR      64.0
#define MOD_H_INF    1.3     /* peak NTF gain: noise against overload margin */
#define MOD_RESET    8.0     /* quantiser input beyond this: overload, reset */
#define KAISER_BETA  16.7    /* ~160 dB stopband */
#define DEC_TAPS     (DSD_SYNC_DEC_BYTES * 8)
#define DEC_FC       0.196   /* decode filter corner, re the byte rate */
#define UP_LEN       (DSD_SYNC_UP_TAPS * 8)
#define GAP_DECAY_S  0.002   /* hold decay time constant, at DSD64 */
#define MAX_CH       64
#define CHUNK        64

/* Shared, built once. */
static int    g_ready;
static double g_mod_b[MOD_ORDER + 1];   /* NTF numerator minus denominator */
static double g_mod_a[MOD_ORDER + 1];   /* NTF denominator */
static double g_dec_tab[DSD_SYNC_DEC_BYTES][256];
static double g_up[8][DSD_SYNC_UP_TAPS];

struct dsd_mod {
    double e[MOD_ORDER];    /* past quantisation errors, newest first */
    double w[MOD_ORDER];    /* past shaped-error values, newest first */
};

struct dsd_sync {
    int            channels;
    int            dec_w;                 /* next write slot, decode history */
    int            up_w;                  /* next write slot, upsampler history */
    struct asrc   *asrc;
    uint8_t       *dec_hist;              /* channels * 2 * DEC_BYTES */
    double        *up_hist;               /* channels * 2 * UP_TAPS */
    double        *last;                  /* channels: last decoded level */
    struct dsd_mod *mod;                  /* channels */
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

/* Kaiser-windowed sinc low-pass; fc in cycles per sample; unit DC gain. */
static void lowpass(double *h, int n, double fc)
{
    const double mid = (n - 1) / 2.0, i0b = bessel_i0(KAISER_BETA);
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        const double x = (double)i - mid, r = x / (mid + 0.5);
        const double win = bessel_i0(KAISER_BETA * sqrt(1.0 - r * r)) / i0b;
        const double s = (fabs(x) < 1e-12) ? 2.0 * fc
                       : sin(2.0 * M_PI * fc * x) / (M_PI * x);
        h[i] = s * win;
        sum += h[i];
    }
    for (int i = 0; i < n; i++) h[i] /= sum;
}

/* Multiply out (z - r[0])...(z - r[n-1]); the result is real because the
 * roots come in conjugate pairs. */
static void poly_from_roots(const double complex *r, int n, double *c)
{
    double complex p[MOD_ORDER + 1] = { 1.0 };
    for (int i = 0; i < n; i++) {
        for (int k = i + 1; k >= 1; k--) p[k] -= r[i] * p[k - 1];
    }
    for (int k = 0; k <= n; k++) c[k] = creal(p[k]);
}

static void hp_poles(double wc, double complex *p)
{
    const double W = tan(wc / 2.0);
    for (int k = 1; k <= MOD_ORDER; k++) {
        const double complex s =
            cexp(I * M_PI * (2.0 * k + MOD_ORDER - 1) / (2.0 * MOD_ORDER));
        const double complex sh = W / s;
        p[k - 1] = (1.0 + sh) / (1.0 - sh);
    }
}

static double ntf_peak(const double complex *z0, double wc)
{
    double complex p[MOD_ORDER];
    double peak = 0.0;
    hp_poles(wc, p);
    for (int i = 0; i <= 2048; i++) {
        const double complex z = cexp(I * M_PI * (double)i / 2048.0);
        double complex g = 1.0;
        for (int k = 0; k < MOD_ORDER; k++) g *= (z - z0[k]) / (z - p[k]);
        if (cabs(g) > peak) peak = cabs(g);
    }
    return peak;
}

/* Noise-transfer function: zeros spread over the audio band at the
 * minimum-noise positions for order 7; poles from a Butterworth high-pass
 * whose corner is raised until the peak gain reaches MOD_H_INF. */
static void mod_design(void)
{
    static const double frac[MOD_ORDER] =
        { 0.0, 0.4058451514, -0.4058451514, 0.7415311856, -0.7415311856,
          0.9491079123, -0.9491079123 };
    double complex z0[MOD_ORDER], p[MOD_ORDER];
    double num[MOD_ORDER + 1], den[MOD_ORDER + 1];

    for (int k = 0; k < MOD_ORDER; k++)
        z0[k] = cexp(I * frac[k] * M_PI / MOD_OSR);
    double lo = 0.01, hi = 1.5;
    for (int i = 0; i < 60; i++) {
        const double mid = 0.5 * (lo + hi);
        if (ntf_peak(z0, mid) > MOD_H_INF) hi = mid;
        else lo = mid;
    }
    hp_poles(lo, p);
    poly_from_roots(z0, MOD_ORDER, num);
    poly_from_roots(p, MOD_ORDER, den);
    for (int k = 0; k <= MOD_ORDER; k++) {
        g_mod_a[k] = den[k];
        g_mod_b[k] = num[k] - den[k];
    }
}

static void tables_build(void)
{
    if (g_ready) return;
    mod_design();

    /* Decode filter at the DSD rate: flat to about 0.11 of the byte rate
     * (40 kHz for DSD64) and down 160 dB by 0.28 of it (98 kHz). That keeps
     * aliases out when one value is taken per byte, and it removes most of
     * the recording's own ultrasonic noise, which would otherwise eat the
     * re-modulator's overload margin. Folded into one table per byte
     * position: a lookup replaces eight multiplies. */
    double h[DEC_TAPS];
    lowpass(h, DEC_TAPS, DEC_FC / 8.0);
    for (int j = 0; j < DSD_SYNC_DEC_BYTES; j++) {
        for (int v = 0; v < 256; v++) {
            double acc = 0.0;
            for (int b = 0; b < 8; b++)
                acc += h[8 * j + b] * ((v & (0x80 >> b)) ? 1.0 : -1.0);
            g_dec_tab[j][v] = acc;
        }
    }

    /* Upsampler by 8: interpolation low-pass at the DSD rate, split into
     * eight phases of unit gain. */
    double u[UP_LEN];
    lowpass(u, UP_LEN, 0.5 / 8.0);
    for (int p = 0; p < 8; p++) {
        for (int k = 0; k < DSD_SYNC_UP_TAPS; k++)
            g_up[p][k] = 8.0 * u[8 * (DSD_SYNC_UP_TAPS - 1 - k) + p];
    }
    g_ready = 1;
}

/* One modulator step: returns +1 or -1. */
static inline int mod_step(struct dsd_mod *m, double u)
{
    double w = 0.0;
    for (int k = 0; k < MOD_ORDER; k++)
        w += g_mod_b[k + 1] * m->e[k] - g_mod_a[k + 1] * m->w[k];
    const double y = u + w;
    if (!(fabs(y) < MOD_RESET)) {
        /* Overload: start again from rest rather than oscillate. */
        memset(m, 0, sizeof(*m));
        return u >= 0.0 ? 1 : -1;
    }
    const int v = y >= 0.0 ? 1 : -1;
    memmove(m->e + 1, m->e, sizeof(double) * (MOD_ORDER - 1));
    memmove(m->w + 1, m->w, sizeof(double) * (MOD_ORDER - 1));
    m->e[0] = (double)v - y;
    m->w[0] = w;
    return v;
}

struct dsd_mod *dsd_mod_create(void)
{
    tables_build();
    return calloc(1, sizeof(struct dsd_mod));
}

void dsd_mod_destroy(struct dsd_mod *m)
{
    free(m);
}

void dsd_mod_run(struct dsd_mod *m, const double *in, size_t n_bytes,
                 uint8_t *out)
{
    for (size_t i = 0; i < n_bytes; i++) {
        unsigned byte = 0;
        for (int b = 0; b < 8; b++)
            byte = (byte << 1) | (mod_step(m, in[i * 8 + (size_t)b]) > 0);
        out[i] = (uint8_t)byte;
    }
}

struct dsd_sync *dsd_sync_create(int channels)
{
    if (channels < 1 || channels > MAX_CH) return NULL;
    tables_build();
    struct dsd_sync *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->channels = channels;
    s->asrc = asrc_create(channels);
    s->dec_hist = malloc((size_t)channels * 2 * DSD_SYNC_DEC_BYTES);
    s->up_hist = calloc((size_t)channels * 2 * DSD_SYNC_UP_TAPS,
                        sizeof(double));
    s->last = calloc((size_t)channels, sizeof(double));
    s->mod = calloc((size_t)channels, sizeof(struct dsd_mod));
    if (!s->asrc || !s->dec_hist || !s->up_hist || !s->last || !s->mod) {
        dsd_sync_destroy(s);
        return NULL;
    }
    dsd_sync_reset(s);
    return s;
}

void dsd_sync_destroy(struct dsd_sync *s)
{
    if (!s) return;
    asrc_destroy(s->asrc);
    free(s->dec_hist);
    free(s->up_hist);
    free(s->last);
    free(s->mod);
    free(s);
}

void dsd_sync_reset(struct dsd_sync *s)
{
    const size_t ch = (size_t)s->channels;
    /* 0x69 is DSD silence: equal ones and zeros. */
    memset(s->dec_hist, 0x69, ch * 2 * DSD_SYNC_DEC_BYTES);
    memset(s->up_hist, 0, sizeof(double) * ch * 2 * DSD_SYNC_UP_TAPS);
    memset(s->last, 0, sizeof(double) * ch);
    memset(s->mod, 0, sizeof(struct dsd_mod) * ch);
    s->dec_w = 0;
    s->up_w = 0;
    asrc_reset(s->asrc);
}

void dsd_sync_set_ratio(struct dsd_sync *s, double ratio)
{
    asrc_set_ratio(s->asrc, ratio);
}

double dsd_sync_next_out_offset(const struct dsd_sync *s)
{
    /* Decode filter centre: half its length. Upsampler: half its length,
     * in DSD bits, so an eighth of that in frames. */
    return asrc_next_out_offset(s->asrc)
         - (double)(DEC_TAPS - 1) / 16.0
         - (double)(UP_LEN - 1) / 16.0
         + 7.0 / 8.0;   /* a decoded value is taken at its byte's last bit */
}

size_t dsd_sync_max_out(size_t n_in)
{
    return asrc_max_out(n_in);
}

/* Interpolate `n` decoded frames and re-modulate what comes out. */
static size_t remodulate(struct dsd_sync *s, const double *mid, size_t n,
                         uint8_t *out, size_t out_cap)
{
    const size_t ch = (size_t)s->channels;
    double res[(CHUNK + 4) * MAX_CH];
    size_t cap = out_cap < CHUNK + 4 ? out_cap : CHUNK + 4;
    const size_t m = asrc_process_f64(s->asrc, mid, n, res, cap);

    for (size_t i = 0; i < m; i++) {
        for (size_t c = 0; c < ch; c++) {
            double *uh = s->up_hist + c * 2 * DSD_SYNC_UP_TAPS;
            double x = res[i * ch + c];
            if (x > DSD_SYNC_MAX_LEVEL) x = DSD_SYNC_MAX_LEVEL;
            if (x < -DSD_SYNC_MAX_LEVEL) x = -DSD_SYNC_MAX_LEVEL;
            uh[s->up_w] = x;
            uh[s->up_w + DSD_SYNC_UP_TAPS] = x;
            const double *win = uh + s->up_w + 1;   /* oldest to newest */
            unsigned byte = 0;
            for (int p = 0; p < 8; p++) {
                double acc = 0.0;
                for (int k = 0; k < DSD_SYNC_UP_TAPS; k++)
                    acc += win[k] * g_up[p][k];
                byte = (byte << 1) | (mod_step(&s->mod[c], acc) > 0);
            }
            out[i * ch + c] = (uint8_t)byte;
        }
        s->up_w = (s->up_w + 1) % DSD_SYNC_UP_TAPS;
    }
    return m;
}

size_t dsd_sync_process(struct dsd_sync *s, const uint8_t *in, size_t n_in,
                        uint8_t *out, size_t out_cap)
{
    const size_t ch = (size_t)s->channels;
    double mid[CHUNK * MAX_CH];
    size_t produced = 0;

    for (size_t done = 0; done < n_in; ) {
        size_t n = n_in - done;
        if (n > CHUNK) n = CHUNK;
        for (size_t i = 0; i < n; i++) {
            for (size_t c = 0; c < ch; c++) {
                uint8_t *dh = s->dec_hist + c * 2 * DSD_SYNC_DEC_BYTES;
                const uint8_t v = in[(done + i) * ch + c];
                dh[s->dec_w] = v;
                dh[s->dec_w + DSD_SYNC_DEC_BYTES] = v;
                const uint8_t *win = dh + s->dec_w + 1;   /* oldest to newest */
                double acc = 0.0;
                for (int j = 0; j < DSD_SYNC_DEC_BYTES; j++)
                    acc += g_dec_tab[j][win[j]];
                mid[i * ch + c] = acc;
                s->last[c] = acc;
            }
            s->dec_w = (s->dec_w + 1) % DSD_SYNC_DEC_BYTES;
        }
        produced += remodulate(s, mid, n, out + produced * ch,
                               out_cap - produced);
        done += n;
    }
    return produced;
}

size_t dsd_sync_process_gap(struct dsd_sync *s, size_t n_in,
                            uint8_t *out, size_t out_cap)
{
    const size_t ch = (size_t)s->channels;
    /* Per-frame decay; the time constant is set for DSD64's 352.8 kHz
     * frame rate and shortens in proportion at higher DSD rates. */
    const double k = exp(-1.0 / (GAP_DECAY_S * 352800.0));
    double mid[CHUNK * MAX_CH];
    size_t produced = 0;

    for (size_t done = 0; done < n_in; ) {
        size_t n = n_in - done;
        if (n > CHUNK) n = CHUNK;
        for (size_t i = 0; i < n; i++) {
            for (size_t c = 0; c < ch; c++) {
                s->last[c] *= k;
                mid[i * ch + c] = s->last[c];
            }
        }
        produced += remodulate(s, mid, n, out + produced * ch,
                               out_cap - produced);
        done += n;
    }
    /* What arrives next should not be filtered together with stale bits. */
    memset(s->dec_hist, 0x69, ch * 2 * DSD_SYNC_DEC_BYTES);
    return produced;
}

void dop_enc_init(struct dop_enc *e, int channels)
{
    memset(e, 0, sizeof(*e));
    e->channels = channels;
    e->marker = 0x05;
}

int dop_check(const uint8_t *pcm, size_t frames, int channels)
{
    for (size_t i = 0; i < frames * (size_t)channels; i++) {
        const uint8_t m = pcm[i * 3 + 2];
        if (m != 0x05 && m != 0xFA) return 0;
    }
    return frames > 0;
}

void dop_unpack(const uint8_t *pcm, size_t frames, int channels, uint8_t *dsd)
{
    const size_t ch = (size_t)channels;
    for (size_t f = 0; f < frames; f++) {
        for (size_t c = 0; c < ch; c++) {
            const uint8_t *p = pcm + (f * ch + c) * 3;
            dsd[(2 * f) * ch + c] = p[1];         /* earlier eight bits */
            dsd[(2 * f + 1) * ch + c] = p[0];     /* later eight bits */
        }
    }
}

static void dop_frame(struct dop_enc *e, const uint8_t *first,
                      const uint8_t *second, uint8_t *pcm)
{
    for (int c = 0; c < e->channels; c++) {
        pcm[c * 3] = second[c];
        pcm[c * 3 + 1] = first[c];
        pcm[c * 3 + 2] = e->marker;
    }
    e->marker = (e->marker == 0x05) ? 0xFA : 0x05;
}

size_t dop_pack(struct dop_enc *e, const uint8_t *dsd, size_t dsd_frames,
                uint8_t *pcm)
{
    const size_t ch = (size_t)e->channels;
    size_t written = 0, i = 0;

    if (e->have_half && dsd_frames > 0) {
        dop_frame(e, e->half, dsd, pcm);
        e->have_half = 0;
        written = 1;
        i = 1;
    }
    for (; i + 1 < dsd_frames; i += 2) {
        dop_frame(e, dsd + i * ch, dsd + (i + 1) * ch, pcm + written * ch * 3);
        written++;
    }
    if (i < dsd_frames) {
        memcpy(e->half, dsd + i * ch, ch);
        e->have_half = 1;
    }
    return written;
}

void dop_idle(struct dop_enc *e, size_t frames, uint8_t *pcm)
{
    uint8_t idle[64];
    memset(idle, 0x69, sizeof(idle));
    for (size_t f = 0; f < frames; f++)
        dop_frame(e, idle, idle, pcm + f * (size_t)e->channels * 3);
}

enum dop_content dop_look(const uint8_t *pcm, size_t frames, int channels)
{
    if (frames < DOP_LOOK_FRAMES) return DOP_UNKNOWN;
    int dsd = 0;
    for (int c = 0; c < channels; c++) {
        const uint8_t *p = pcm + c * 3;
        size_t marked = 0, breaks = 0;
        uint8_t last = 0;
        for (size_t i = 0; i < frames; i++, p += channels * 3) {
            if (!(p[0] | p[1] | p[2])) {
                last = 0;      /* after zeros either marker may come */
                continue;
            }
            if (p[2] != 0x05 && p[2] != 0xFA) return DOP_PCM;
            if (p[2] == last) breaks++;
            last = p[2];
            marked++;
        }
        if (breaks * 8 > marked) return DOP_PCM;
        dsd |= marked >= DOP_LOOK_FRAMES / 2;
    }
    return dsd ? DOP_DSD : DOP_UNKNOWN;
}

void dop_clean(struct dop_enc *e, uint8_t *pcm, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        for (int c = 0; c < e->channels; c++, pcm += 3) {
            if (pcm[2] != 0x05 && pcm[2] != 0xFA) pcm[0] = pcm[1] = 0x69;
            pcm[2] = e->marker;
        }
        e->marker ^= 0xFF;
    }
}

int dop_is_idle(const uint8_t *pcm, size_t frames, int channels)
{
    for (size_t i = 0; i < frames * (size_t)channels; i++, pcm += 3)
        if ((pcm[2] == 0x05 || pcm[2] == 0xFA) && (pcm[0] != 0x69 || pcm[1] != 0x69)) return 0;
    return 1;
}

size_t dop_to_native(const uint8_t *pcm, size_t frames, int channels, int bytes, int little,
                     uint8_t *out)
{
    const size_t ch = (size_t)channels, b = (size_t)bytes;
    const size_t n = frames * 2 / b;
    for (size_t i = 0; i < n; i++)
        for (size_t c = 0; c < ch; c++)
            for (size_t k = 0; k < b; k++) {
                const size_t at = i * b + (little ? b - 1 - k : k);    /* of the channel's bytes */
                *out++ = pcm[(at / 2 * ch + c) * 3 + (at & 1 ? 0 : 1)];
            }
    return n;
}
