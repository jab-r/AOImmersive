/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* phase-tool: makes the audio for, and compares the notes of, fake_dac.
 *
 *   phase-tool gen FILE.wav CHANNELS RATE SECONDS     a pulse every half second
 *   phase-tool compare A B SKIP_S LIMIT_US            how much later B is heard */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX 100000

static void le(FILE *f, uint32_t v, int n) { while (n--) { fputc((int)(v & 255), f); v >>= 8; } }

static int gen(const char *path, int ch, int rate, int seconds)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 2; }
    const uint32_t frames = (uint32_t)(rate * seconds), bytes = frames * (uint32_t)ch * 3;
    fputs("RIFF", f); le(f, 36 + bytes, 4); fputs("WAVEfmt ", f); le(f, 16, 4); le(f, 1, 2);
    le(f, (uint32_t)ch, 2); le(f, (uint32_t)rate, 4); le(f, (uint32_t)(rate * ch * 3), 4);
    le(f, (uint32_t)(ch * 3), 2); le(f, 24, 2); fputs("data", f); le(f, bytes, 4);
    for (uint32_t i = 0; i < frames; i++) {
        const double x = ((double)(i % (uint32_t)(rate / 2)) - rate / 4.0) / 8.0;
        const int32_t v = (int32_t)(4e6 * exp(-0.5 * x * x));
        for (int c = 0; c < ch; c++) le(f, (uint32_t)v, 3);
    }
    return fclose(f) != 0;
}

/* Pulses that were heard; those cut off before their time were not. */
static int load(const char *path, double *t, int *cuts)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(2); }
    char kind;
    double v;
    int n = 0;
    *cuts = 0;
    while (n < MAX && fscanf(f, " %c %lf", &kind, &v) == 2) {
        if (kind == 'p') t[n++] = v;
        else {
            (*cuts)++;
            while (n > 0 && t[n - 1] > v) n--;
        }
    }
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    static double a[MAX], b[MAX];
    if (argc == 6 && strcmp(argv[1], "gen") == 0)
        return gen(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
    if (argc != 6 || strcmp(argv[1], "compare") != 0) {
        fprintf(stderr, "usage: see the top of phase_tool.c\n");
        return 2;
    }
    int ca, cb;
    const int na = load(argv[2], a, &ca), nb = load(argv[3], b, &cb);
    const double skip = atof(argv[4]) * 1e9, limit = atof(argv[5]);
    double sum = 0, sum2 = 0, worst = 0;
    int n = 0, missing = 0;
    for (int i = 0, j = 0; i < na; i++) {
        if (a[i] < a[0] + skip) continue;
        while (j < nb && b[j] < a[i] - 0.2e9) j++;
        if (j == nb) break;
        if (b[j] > a[i] + 0.2e9) { missing++; continue; }
        const double us = (b[j] - a[i]) * 1e-3;
        sum += us;
        sum2 += us * us;
        if (fabs(us) > fabs(worst)) worst = us;
        n++;
    }
    if (n < 10) { printf("  FAIL: only %d pulses to compare (%d and %d heard)\n", n, na, nb); return 1; }
    const double mean = sum / n;
    const int ok = fabs(worst) <= limit;
    printf("  %s: %d pulses, %+.1f us on average, scatter %.1f us, worst %+.1f us; %d missing, %d cuts\n",
           ok ? "PASS" : "FAIL", n, mean, sqrt(fmax(0, sum2 / n - mean * mean)), worst, missing, cb);
    return !ok;
}
