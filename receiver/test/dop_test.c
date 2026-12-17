/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Recognising DoP, keeping it clean, and turning it into DSD formats. */

#include "dsd_sync.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

/* Frame i, channel c carries the 16 bits i * 2 + c + 0x1000. */
static void make(uint8_t *p, int frames, uint8_t marker)
{
    for (int i = 0; i < frames; i++, marker ^= 0xFF)
        for (int c = 0; c < 2; c++, p += 3) {
            const unsigned v = (unsigned)(i * 2 + c + 0x1000);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            p[2] = marker;
        }
}

int main(void)
{
    uint8_t a[64 * 6], b[64 * 6], n[64 * 4];

    make(a, 64, 0xFA);
    check(dop_look(a, 64, 2) == DOP_DSD, "DoP is recognised");
    check(dop_look(a, DOP_LOOK_FRAMES - 1, 2) == DOP_UNKNOWN, "  but not from a few frames");
    memcpy(b, a, sizeof(b));
    for (int i = 0; i < 64; i++) memset(b + i * 6 + 3, 0, 3);
    check(dop_look(b, 64, 2) == DOP_DSD, "  also beside a silent channel");
    b[40 * 6 + 2] ^= 0xFF;
    check(dop_look(b, 64, 2) == DOP_PCM, "one wrong marker: PCM");
    memset(b, 0, sizeof(b));
    check(dop_look(b, 64, 2) == DOP_UNKNOWN, "zeros do not tell");
    b[63 * 6] = 1;
    check(dop_look(b, 64, 2) == DOP_PCM, "PCM is recognised by a single bit");

    struct dop_enc e;
    dop_enc_init(&e, 2);
    const uint8_t first = e.marker;
    make(b, 64, 0xFA);
    memset(b + 10 * 6, 0, 5 * 6);
    dop_clean(&e, b, 64);
    int markers = 1, data = 1;
    for (int i = 0; i < 64; i++)
        for (int c = 0; c < 2; c++) {
            const uint8_t *p = b + i * 6 + c * 3, *q = a + i * 6 + c * 3;
            markers = markers && p[2] == (i & 1 ? first ^ 0xFF : first);
            data = data && (i >= 10 && i < 15 ? p[0] == 0x69 && p[1] == 0x69 : p[0] == q[0] && p[1] == q[1]);
        }
    check(markers, "cleaned: the markers take turns");
    check(data, "  lost frames are DSD silence, all others as they were");
    check(dop_is_idle(b + 10 * 6, 5, 2) && !dop_is_idle(b + 9 * 6, 6, 2), "DSD silence is told from DSD");

    static const struct { int bytes, little; const char *name; } forms[] = {
        { 1, 0, "to DSD_U8" }, { 2, 0, "to DSD_U16_BE" }, { 2, 1, "to DSD_U16_LE" },
        { 4, 0, "to DSD_U32_BE" }, { 4, 1, "to DSD_U32_LE" },
    };
    for (size_t k = 0; k < sizeof(forms) / sizeof(forms[0]); k++) {
        const size_t by = (size_t)forms[k].bytes;
        int ok = dop_to_native(a, 64, 2, forms[k].bytes, forms[k].little, n) == 128 / by;
        for (size_t t = 0; t < 128; t++)        /* the channel's bytes, oldest first */
            for (size_t c = 0; c < 2; c++) {
                const unsigned v = (unsigned)(t / 2 * 2 + c + 0x1000);
                const size_t in = forms[k].little ? by - 1 - t % by : t % by;
                ok = ok && n[(t / by * 2 + c) * by + in] == (uint8_t)(t & 1 ? v : v >> 8);
            }
        check(ok, forms[k].name);
    }
    printf("dop-test: %s\n", failures ? "FAIL" : "ALL PASS");
    return failures != 0;
}
