/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* sync-bench — reproduces the figures quoted in docs/receiver.md.
 * Portable C; needs no audio hardware.
 *
 *   1. Resampler accuracy: a sine through the double-precision core,
 *      compared against the analytically exact resampled sine.
 *   2. The 24-bit path: total noise including quantisation and dither.
 *   3. Servo behaviour: a simulated DAC with a rate offset, a start error
 *      and noisy phase readings.
 *
 * Exits non-zero if a figure falls outside the documented bound. */

#include "asrc.h"
#include "sync_servo.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_fail;

static double tone_err_db(double fs, double f, double ppm)
{
    struct asrc *a = asrc_create(1);
    const double ratio = 1.0 + ppm * 1e-6;
    const double w = 2.0 * M_PI * f / fs;
    const double pos0 = asrc_next_out_offset(a);
    double in[48], out[64], pos = pos0, e2 = 0.0, s2 = 0.0;
    size_t n_in = 0, n_out = 0;

    asrc_set_ratio(a, ratio);
    while (n_in < 240000) {
        for (int i = 0; i < 48; i++) in[i] = sin(w * (double)(n_in + i));
        const size_t m = asrc_process_f64(a, in, 48, out, 64);
        n_in += 48;
        for (size_t j = 0; j < m; j++) {
            const double ideal = sin(w * pos);
            if (pos > 1000.0) {
                e2 += (out[j] - ideal) * (out[j] - ideal);
                s2 += ideal * ideal;
            }
            n_out++;
            pos = pos0 + (double)n_out * ratio;
        }
        /* The position the resampler reports must match the bookkeeping. */
        if (fabs((double)n_in + asrc_next_out_offset(a) - pos) > 1e-6) {
            printf("FAIL: reported output position drifted\n");
            g_fail = 1;
        }
    }
    asrc_destroy(a);
    return 10.0 * log10(e2 / s2);
}

static void bench_accuracy(void)
{
    const double rates[] = { 44100, 48000, 96000, 192000 };
    const double tones[] = { 100, 997, 5000, 10000, 15000, 19000, 20000 };
    const double ppms[] = { -200, -20, 0.5, 20, 50, 500 };
    double worst = -999.0;

    printf("Resampler error vs exact resampled sine (dB re tone), worst of "
           "6 ratio offsets\n");
    printf("%8s", "fs");
    for (unsigned j = 0; j < 7; j++) printf("%9.0f", tones[j]);
    printf("  Hz\n");
    for (unsigned i = 0; i < 4; i++) {
        printf("%8.0f", rates[i]);
        for (unsigned j = 0; j < 7; j++) {
            double w = -999.0;
            for (unsigned k = 0; k < 6; k++) {
                const double e = tone_err_db(rates[i], tones[j], ppms[k]);
                if (e > w) w = e;
            }
            printf("%9.1f", w);
            if (w > worst) worst = w;
        }
        printf("\n");
    }
    printf("worst: %.1f dB (bound -145)\n\n", worst);
    if (worst > -145.0) g_fail = 1;
}

static void bench_s24(void)
{
    struct asrc *a = asrc_create(1);
    const double ratio = 1.00002, w = 2.0 * M_PI * 997.0 / 48000.0;
    const double amp = 8388607.0 * 0.891;
    const double pos0 = asrc_next_out_offset(a);
    uint8_t in[48 * 3], out[64 * 3];
    double pos = pos0, e2 = 0.0;
    size_t n_in = 0, n_out = 0, cnt = 0;

    asrc_set_ratio(a, ratio);
    while (n_in < 480000) {
        for (int i = 0; i < 48; i++) {
            const int32_t v = (int32_t)lrint(amp * sin(w * (double)(n_in + i)));
            in[3 * i] = (uint8_t)(v & 0xFF);
            in[3 * i + 1] = (uint8_t)((v >> 8) & 0xFF);
            in[3 * i + 2] = (uint8_t)((v >> 16) & 0xFF);
        }
        const size_t m = asrc_process_s24_3le(a, in, 48, out, 64);
        n_in += 48;
        for (size_t j = 0; j < m; j++) {
            int32_t v = out[3 * j] | (out[3 * j + 1] << 8) |
                        (out[3 * j + 2] << 16);
            if (v & 0x800000) v -= 0x1000000;
            const double ideal = amp * sin(w * pos);
            if (pos > 1000.0) {
                e2 += (v - ideal) * (v - ideal);
                cnt++;
            }
            n_out++;
            pos = pos0 + (double)n_out * ratio;
        }
    }
    asrc_destroy(a);
    const double db = 10.0 * log10(e2 / (double)cnt /
                                   (8388608.0 * 8388608.0 / 2.0));
    printf("24-bit path, 997 Hz at -1 dBFS, +20 ppm: noise %.1f dBFS\n"
           "  (24-bit input quantisation + TPDF dither alone: -140.2; "
           "bound -139)\n\n", db);
    if (db > -139.0) g_fail = 1;
}

static void servo_case(double d_ppm, double e0_s, double noise_s)
{
    struct sync_servo s;
    const double d = d_ppm * 1e-6;
    double e = e0_s, r = 0.0, settle = -1.0, se = 0.0, sr = 0.0, sr2 = 0.0;
    int ns = 0;

    sync_servo_init(&s, 1000.0);
    for (int ms = 0; ms < 600000; ms++) {
        e -= (d + r) * 1e-3;
        const double nz = noise_s * (2.0 * rand() / (double)RAND_MAX - 1.0);
        sync_servo_add(&s, e + nz);
        if (ms % 100 == 99) r = sync_servo_update(&s, 0.1) - 1.0;
        if (fabs(e) > 1.0 / 48000.0) settle = -1.0;
        else if (settle < 0.0) settle = ms / 1000.0;
        if (ms >= 300000) {
            se += e * e;
            sr += r;
            sr2 += r * r;
            ns++;
        }
    }
    const double rm = sr / ns;
    const double err_rms = sqrt(se / ns) * 1e6;
    printf("  DAC %+5.0f ppm, start error %5.1f ms: within one 48 kHz sample "
           "after %5.1f s; then %.2f us RMS, trim %+.2f ppm, "
           "trim movement %.2f ppm RMS\n",
           d_ppm, e0_s * 1e3, settle, err_rms, rm * 1e6,
           sqrt(sr2 / ns - rm * rm) * 1e6);
    if (settle < 0.0 || settle > 60.0 || err_rms > 5.0) g_fail = 1;
}

static void bench_servo(void)
{
    printf("Servo simulation, +/-125 us uniform reading noise, 1 reading/ms\n");
    servo_case(20, 0, 125e-6);
    servo_case(-20, 3e-3, 125e-6);
    servo_case(100, 0, 125e-6);
    servo_case(-100, 3e-3, 125e-6);
    servo_case(300, 3e-3, 125e-6);
    printf("\n");
}

int main(void)
{
    bench_accuracy();
    bench_s24();
    bench_servo();
    printf("%s\n", g_fail ? "FAIL" : "PASS");
    return g_fail;
}
