/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Recognising DoP, keeping it clean, and turning it into DSD formats. */

#include "dsd_sync.h"
#include "dsd_wire.h"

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

/* Native DSD in the packets, and DoP on either side of it: dsd_wire.h. */
static void wire(void)
{
    check(dsd_wire_bytes(176400) == 1 && dsd_wire_bytes(352800) == 2 && dsd_wire_bytes(705600) == 4
              && dsd_wire_bytes(5644800) == 32 && dsd_wire_bytes(192000) == 1 && dsd_wire_bytes(6144000) == 32,
          "bytes of a channel in a frame, from DSD64 to DSD2048");
    check(dsd_wire_bytes(88200) == 0 && dsd_wire_bytes(529200) == 0 && dsd_wire_bytes(11289600) == 0,
          "  and none for a rate that no DoP has");
    check(dsd_wire_rate(176400) == 352800 && dsd_wire_rate(5644800) == 352800 && dsd_wire_rate(192000) == 384000
              && dsd_wire_rate(768000) == 384000, "frames are counted at 352800 Hz, or 384000");
    int ok = 1;
    for (int w = 1; w <= 32; w *= 2) {
        const int rate = 176400 * w, tick = dsd_wire_tick(rate), bytes = 2 * tick;
        ok = ok && dsd_wire_dop_rate(352800, w) == rate && (bytes & (bytes - 1)) == 0 && bytes % 3 != 0
                && bytes % w == 0 && bytes <= 512 && tick * 3 <= 768;
    }
    check(ok, "a packet has a power of two of bytes for each channel");

    /* Three channels of DSD: byte t of channel c is t * 3 + c + 1, and
     * through the packets and back it is that again, at every rate. */
    enum { CH = 3, FRAMES = 64 };
    uint8_t dop[FRAMES * CH * 3], pkt[FRAMES * CH * 2], back[FRAMES * CH * 3];
    for (int i = 0; i < FRAMES; i++)
        for (int c = 0; c < CH; c++) {
            uint8_t *p = dop + (i * CH + c) * 3;
            p[0] = i & 1 ? 0xFA : 0x05;
            p[1] = (uint8_t)(2 * i * 3 + c + 1);
            p[2] = (uint8_t)((2 * i + 1) * 3 + c + 1);
        }
    for (int w = 1; w <= 32; w *= 2) {
        char what[64];
        /* As a sender lays it out: frame, channel, the frame's bytes. */
        for (int c = 0; c < CH; c++) {
            uint8_t one[FRAMES * 2];
            dsd_wire_from_dop(dop + c * 3, FRAMES, CH * 3, one, 1);
            for (int t = 0; t < FRAMES * 2; t++) pkt[(t / w * CH + c) * w + t % w] = one[t];
        }
        ok = 1;
        for (int t = 0; t < FRAMES * 2; t++)
            for (int c = 0; c < CH; c++) ok = ok && pkt[(t / w * CH + c) * w + t % w] == (uint8_t)(t * 3 + c + 1);
        snprintf(what, sizeof(what), "%d byte%s in a frame: in the order of time", w, w == 1 ? "" : "s");
        check(ok, what);
        check(dsd_wire_to_dop(pkt, sizeof(pkt), CH, w, 0, back) == FRAMES && memcmp(back, dop, sizeof(dop)) == 0,
              "  and back to the DoP it was");
    }
    dsd_wire_to_dop(pkt, sizeof(pkt), CH, 32, 7, back);
    check(back[0] == 0xFA && back[3 * CH] == 0x05 && back[1] == dop[1], "the markers go by the count of the frame");
    check(dsd_wire_to_dop(pkt, CH * 32 + 1, CH, 32, 0, back) == 0 && dsd_wire_to_dop(pkt, CH * 3, CH, 1, 0, back) == 0
              && dsd_wire_to_dop(pkt, 0, CH, 1, 0, back) == 0, "a payload that is not whole is refused");
    uint8_t plain[6] = { 0x05, 1, 2, 0, 0, 0 }, two[4];
    dsd_wire_from_dop(plain, 2, 3, two, 1);
    check(two[0] == 1 && two[1] == 2 && two[2] == 0x69 && two[3] == 0x69, "a sample without a marker is DSD silence");

    /* Timestamps. With two bytes or more they are multiplied, and that goes
     * round with them; with one they are halved, and it is counted on. */
    uint64_t n = 0;
    check(dsd_wire_dop_ts(0xFFFFFF00u, 2, &n, 0) == 0xFFFFFF00u && dsd_wire_dop_ts(0x90000000u, 4, &n, 0) == 0x20000000u
              && dsd_wire_dop_ts(3, 32, &n, 0) == 48 && n == 0, "timestamps of DSD128 and above");
    ok = 1;
    for (uint64_t at = 0x2FFFFFE00ull, k = 0; k < 8; k++, at += 256) {
        const uint64_t near = at + 352800 * 3;          /* a clock three seconds off */
        ok = ok && dsd_wire_dop_ts((uint32_t)at, 1, &n, near) == (uint32_t)(at / 2);
        ok = ok && dsd_wire_ts(at / 2, 1) == (uint32_t)at;
    }
    check(ok, "timestamps of DSD64, also where they go round");
    n = 0;
    check(dsd_wire_dop_ts(1000, 1, &n, 0) == 500 && dsd_wire_dop_ts(744, 1, &n, 0) == 372
              && dsd_wire_dop_ts(1256, 1, &n, 0) == 628, "  and without a clock, and out of order");
    check(dsd_wire_ts(0x180000000ull, 4) == 0xC0000000u && dsd_wire_ts(256, 32) == 16, "and a sender's, from its count");
}

#include "../src/dop_dacs.h"

static int listed(void)
{
    const struct dop_dac *a = dop_dac_find(0x2fc6, 0xf082), *b = dop_dac_find(0x2fc6, 0x0001),
                         *c = dop_dac_find(0x2972, 0x1234), *d = dop_dac_find(0x20b1, 0x0002),
                         *e = dop_dac_find(0x20b1, 0x3089), *f = dop_dac_find(0x2622, 0x0041);
    return a && strcmp(a->by, "tried") == 0 && !b            /* one that was tried; not its chip's other boxes */
        && c && c->product == 0 && strcmp(c->by, "kernel") == 0   /* a maker of DACs, any product */
        && !d && e && e->product == 0x3089                   /* not a chip maker's id as a whole, but a product of it */
        && f && f->product == 0x0041;                        /* a product's own row before its maker's */
}

int main(void)
{
    uint8_t a[64 * 6], b[64 * 6], n[64 * 4];

    check(listed(), "the DACs taken to play DoP: one tried, makers of DACs, no maker of chips as a whole");
    make(a, 64, 0xFA);
    check(dop_look(a, 64, 2) == DOP_DSD, "DoP is recognised");
    check(dop_look(a, DOP_LOOK_FRAMES - 1, 2) == DOP_UNKNOWN, "  but not from a few frames");
    memcpy(b, a, sizeof(b));
    for (int i = 0; i < 64; i++) memset(b + i * 6 + 3, 0, 3);
    check(dop_look(b, 64, 2) == DOP_DSD, "  also beside a silent channel");
    b[40 * 6 + 2] ^= 0xFF;
    check(dop_look(b, 64, 2) == DOP_DSD, "  and with one marker out of turn");
    b[40 * 6 + 2] = 0x12;
    check(dop_look(b, 64, 2) == DOP_PCM, "a sample with another byte on top: PCM");
    make(b, 64, 0xFA);
    make(b + 31 * 6, 33, 0xFA);        /* frame 30 has 0xFA on top as well */
    check(dop_look(b, 64, 2) == DOP_DSD, "markers that start again at a change of track: still DSD");
    memset(b + 31 * 6, 0, 5 * 6);
    check(dop_look(b, 64, 2) == DOP_DSD, "  also with zeros between");
    memset(b, 0, 40 * 6);
    check(dop_look(b, 64, 2) == DOP_DSD, "DoP after zeros in one piece is DSD");
    memset(b, 0, 60 * 6);
    check(dop_look(b, 64, 2) == DOP_UNKNOWN, "  a few samples of it do not tell yet");
    for (int i = 0; i < 64 * 2; i++) b[i * 3] = (uint8_t)i, b[i * 3 + 1] = 0x40, b[i * 3 + 2] = 0x05;
    check(dop_look(b, 64, 2) == DOP_PCM, "0x05 on top of every sample, not in turn: PCM");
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
    wire();
    printf("dop-test: %s\n", failures ? "FAIL" : "ALL PASS");
    return failures != 0;
}
