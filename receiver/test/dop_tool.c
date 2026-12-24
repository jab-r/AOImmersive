/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dop-tool: audio for one_dac_test.sh, and the check of what came out.
 *
 *   dop-tool gen FILE.wav RATE PARTS        stereo; PARTS is a string of
 *       d  2 s of noise as DoP      i  1 s of DSD silence
 *       p  2 s of noise as PCM      z  1 s of zeros
 *     A FILE.dsd has no header and holds d and i as DSD_U32_BE.
 *   dop-tool check RAW pcm|dop|native PARTS RATE MAX_LOST
 *       every frame of the noise in PARTS of that kind must be in RAW once
 *       and in order, with only silence in between. MAX_LOST is how many may
 *       be missing at the very start. A recording of DoP must end with the
 *       quiet PCM that takes a DAC out of DSD (leave_dop() in ravenna_rx.c),
 *       and have none of it before. */

#include "../src/dsd_wire.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t noise(uint32_t c, uint32_t i)
{
    uint32_t x = i * 2654435761u ^ (c + 1u) * 0x9E3779B1u;
    x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13; x *= 0xC2B2AE35u; x ^= x >> 16;
    return x & 0xFFFFFFu;
}

/* Neither looks like silence. */
static uint32_t pcm_of(uint32_t c, uint32_t i) { return noise(c, i) | 0x000100u; }
static uint32_t dsd_of(uint32_t c, uint32_t i)
{
    const uint32_t v = noise(c, i) & 0xFFFFu;
    return v == 0x6969u ? 0x6968u : v;
}

static void le(FILE *f, uint32_t v, int n) { while (n--) { fputc((int)(v & 255), f); v >>= 8; } }

static int gen(const char *path, uint32_t rate, const char *parts)
{
    FILE *f = fopen(path, "wb");
    uint32_t frames = 0, d = 0, p = 0, all = 0;
    if (!f) { perror(path); return 2; }
    const int native = strstr(path, ".dsd") != NULL;
    uint32_t pair[2] = {0, 0};
    for (const char *s = parts; *s; s++) frames += *s == 'd' || *s == 'p' ? 2 * rate : rate;
    if (!native) {
        fputs("RIFF", f); le(f, 36 + frames * 6, 4); fputs("WAVEfmt ", f); le(f, 16, 4); le(f, 1, 2);
        le(f, 2, 2); le(f, rate, 4); le(f, rate * 6, 4); le(f, 6, 2); le(f, 24, 2);
        fputs("data", f); le(f, frames * 6, 4);
    }
    for (const char *s = parts; *s; s++) {
        const uint32_t n = *s == 'd' || *s == 'p' ? 2 * rate : rate;
        for (uint32_t i = 0; i < n; i++, all++) {
            const uint32_t m = all & 1 ? 0xFA0000u : 0x050000u;
            for (uint32_t c = 0; native && c < 2; c++)
                pair[c] = pair[c] << 16 | (*s == 'd' ? dsd_of(c, d) : 0x6969u);
            for (uint32_t c = 0; native && (all & 1) && c < 2; c++)
                for (int b = 24; b >= 0; b -= 8) fputc((int)(pair[c] >> b & 255), f);
            for (uint32_t c = 0; !native && c < 2; c++)
                le(f, *s == 'd' ? m | dsd_of(c, d) : *s == 'i' ? m | 0x6969u : *s == 'p' ? pcm_of(c, p) : 0, 3);
            d += *s == 'd';
            p += *s == 'p';
        }
    }
    return fclose(f) != 0;
}

static int check(const char *path, const char *kind, const char *parts, uint32_t rate, uint32_t lost)
{
    const int native = strcmp(kind, "native") == 0, pcm = strcmp(kind, "pcm") == 0;
    FILE *f = fopen(path, "rb");
    uint32_t want = 0, next = 0, begun = 0, quiet = 0, wrong = 0, markers = 0, gaps = 0;
    uint32_t leave = 0, loud = 0, late = 0;    /* frames of that PCM, those of them that are not zero, DoP after it */
    uint8_t b[8], last = 0;
    if (!f) { perror(path); return 2; }
    for (const char *s = parts; *s; s++) want += *s == (pcm ? 'p' : 'd') ? 2 * rate : 0;
    uint32_t k = 0;
    for (;; k++) {
        uint32_t v[2];
        if (native) {                  /* DSD_U32_BE: two of ours in one */
            if (!(k & 1) && fread(b, 8, 1, f) != 1) break;
            const uint8_t *q = b + (k & 1) * 2;
            v[0] = (uint32_t)q[0] << 8 | q[1];
            v[1] = (uint32_t)q[4] << 8 | q[5];
        } else {
            if (fread(b, 6, 1, f) != 1) break;
            if (!pcm) {
                int32_t s[2];
                for (int c = 0; c < 2; c++)
                    s[c] = (int32_t)((uint32_t)b[c * 3] << 8 | (uint32_t)b[c * 3 + 1] << 16 |
                                     (uint32_t)b[c * 3 + 2] << 24) >> 8;
                if (s[0] >= -1 && s[0] <= 1 && s[1] >= -1 && s[1] <= 1) {
                    leave++;
                    loud += s[0] != 0 || s[1] != 0;
                    continue;
                }
                late += leave != 0;
            }
            for (int c = 0; c < 2; c++)
                v[c] = (uint32_t)b[c * 3] | (uint32_t)b[c * 3 + 1] << 8 | (pcm ? (uint32_t)b[c * 3 + 2] << 16 : 0);
            if (!pcm) {
                markers += (b[2] != 0x05 && b[2] != 0xFA) || b[5] != b[2] || (k && b[2] == last);
                last = b[2];
            }
        }
        if (v[0] == (pcm ? 0u : 0x6969u) && v[1] == v[0]) { quiet++; continue; }
        if (!begun) {
            while (next < lost && (v[0] != (pcm ? pcm_of(0, next) : dsd_of(0, next)) ||
                                   v[1] != (pcm ? pcm_of(1, next) : dsd_of(1, next)))) next++;
            begun = next + 1;
        }
        for (uint32_t c = 0; c < 2; c++) wrong += v[c] != (pcm ? pcm_of(c, next) : dsd_of(c, next));
        gaps += next % (2 * rate) != 0 && quiet != 0 && next + 1 != begun;
        quiet = 0;
        next++;
    }
    fclose(f);
    const int dop = !native && !pcm;
    const uint32_t out = (uint32_t)((uint64_t)rate * DSD_LEAVE_MS / 1000);
    const int left = !dop || (leave == out && loud > leave / 4 && !late);
    const int ok = begun && next == want && !wrong && !markers && !gaps && left;
    char end[120] = "";
    if (dop)
        snprintf(end, sizeof(end), ", %u of %u frames of quiet PCM at the end and %u of DoP after them", leave, out, late);
    printf("  %s: %u of %u frames, the first %u missing, %u samples wrong, %u gaps in the music, "
           "%u markers wrong%s: %s\n", kind, next, want, begun ? begun - 1 : want, wrong, gaps, markers, end,
           ok ? "ok" : "FAIL");
    return !ok;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "gen") == 0) return gen(argv[2], (uint32_t)atoi(argv[3]), argv[4]);
    if (argc == 7 && strcmp(argv[1], "check") == 0)
        return check(argv[2], argv[3], argv[4], (uint32_t)atoi(argv[5]), (uint32_t)atoi(argv[6]));
    fprintf(stderr, "usage: see dop_tool.c\n");
    return 2;
}
