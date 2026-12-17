#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stddef.h>
#include <stdint.h>

/* Steer an audio PLL of an NXP i.MX 8M Plus, for a DAC that takes its
 * clock from the processor. Does what clock_si5345.h does, with no extra
 * chip.
 *
 * Mechanism (Linux drivers/clk/imx/clk-pll14xx.c): the PLL runs at
 *
 *     24 MHz * (M + K / 65536) / (P * 2^S)
 *
 * and the signed 16-bit K can be changed while it runs, without a reset.
 * One step is 0.058 ppm on PLL 1 (48 kHz family) and 0.042 ppm on PLL 2
 * (44.1 kHz family).
 *
 * The kernel offers this in debugfs, /sys/kernel/debug/audio_pll_monitor/
 * audio_pll1 and audio_pll2, in NXP's and DEBIX's kernels and in mainline
 * after 7.2:
 *
 *   pll_parameter  reads "Mdiv: 0x106; Pdiv: 0x2; Sdiv: 0x3; Kdiv: 0x24dd"
 *   delta_k        a number written here is ADDED to K
 *
 * Two traps, both handled here:
 *   - NXP's delta_k takes no minus sign (-5 is written 65531), mainline's
 *     needs it. Only mainline's can be read, which tells them apart.
 *   - NXP's wraps when K overflows, so the limit has to be ours. */

#define IMXPLL_MAX_OFFSET 0.0005    /* +/- 500 ppm; keeps K in range on both PLLs */

/* Access to the two files, by name. Both return 0, or negative on failure.
 * read leaves a terminated string in buf. */
struct imxpll_io {
    int  (*read)(void *ctx, const char *name, char *buf, size_t len);
    int  (*write)(void *ctx, const char *name, const char *text);
    void  *ctx;
};

struct imxpll {
    struct imxpll_io io;
    int    m, p, s;         /* dividers that are not touched */
    int    k;               /* K as last read */
    double steps;           /* M * 65536 + K at the nominal rate, unrounded */
    int    is_signed;       /* delta_k takes a minus sign */
    char   err[200];        /* why the last call failed */
};

/* Check that the PLL can be steered and runs at the rate that rate_hz
 * needs, and put it on its nominal rate: a run that was killed leaves its
 * last correction behind. Returns 0, or negative with c->err set. */
int imxpll_open(struct imxpll *c, const struct imxpll_io *io, int rate_hz);

/* Apply a fractional frequency offset (+1e-6 = 1 ppm fast). Clamped to
 * IMXPLL_MAX_OFFSET. Returns 0, or negative with c->err set. */
int imxpll_set_offset(struct imxpll *c, double offset);

/* The offset in effect, from K as it was last read. */
double imxpll_offset(const struct imxpll *c);

/* Back to the nominal rate. */
int imxpll_restore(struct imxpll *c);

/* The kernel's files for audio PLL 1 or 2. Needs no closing. Returns 0, or
 * negative if n is neither. */
int imxpll_debugfs(struct imxpll_io *io, int n);
