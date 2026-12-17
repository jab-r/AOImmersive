/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* imxpll-test — checks the i.MX 8M Plus audio PLL steering against a
 * simulated PLL that behaves like each kernel's debugfs files do, from a
 * reading of their source. It does not talk to a real one. */

#include "clock_imxpll.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct { int m, p, s; int16_t k; } g_pll;
static int g_mainline, g_writes, g_fail_read, g_fail_write, g_ignore_write;
static int g_wrapped;        /* K ever overflowed */

static int m_read(void *c, const char *name, char *buf, size_t len)
{
    (void)c;
    if (g_fail_read) return -1;
    if (strcmp(name, "delta_k") == 0) {
        if (!g_mainline) return -1;
        snprintf(buf, len, "0\n");
        return 0;
    }
    snprintf(buf, len, "Mdiv: 0x%x; Pdiv: 0x%x; Sdiv: 0x%x; Kdiv: 0x%x\n",
             (unsigned)g_pll.m, (unsigned)g_pll.p, (unsigned)g_pll.s, (unsigned)(uint16_t)g_pll.k);
    return 0;
}

static int m_write(void *c, const char *name, const char *text)
{
    (void)c;
    if (g_fail_write || strcmp(name, "delta_k") != 0) return -1;
    g_writes++;
    if (g_ignore_write) return 0;
    long d = strtol(text, NULL, 0);
    if (g_mainline) {
        /* kstrtoll, clamp the step, clamp the sum */
        d = d < -32768 ? -32768 : d > 32767 ? 32767 : d;
        long k = g_pll.k + d;
        g_pll.k = (int16_t)(k < -32768 ? -32768 : k > 32767 ? 32767 : k);
    } else {
        /* kstrtoull refuses a sign; the sum is cut to 16 bits */
        if (text[0] == '-') return -1;
        const int step = (int16_t)(uint16_t)d;
        if (g_pll.k + step > 32767 || g_pll.k + step < -32768) g_wrapped = 1;
        g_pll.k = (int16_t)(uint16_t)(g_pll.k + step);
    }
    return 0;
}

static double hz(void)
{
    return 24e6 * (g_pll.m + g_pll.k / 65536.0) / (g_pll.p * (double)(1 << g_pll.s));
}

static void load(int pll, int mainline)
{
    /* The kernel's own settings for the two rates. */
    if (pll == 1) { g_pll.m = 262; g_pll.p = 2; g_pll.s = 3; g_pll.k = 9437; }
    else          { g_pll.m = 361; g_pll.p = 3; g_pll.s = 3; g_pll.k = 17511; }
    g_mainline = mainline;
    g_writes = g_fail_read = g_fail_write = g_ignore_write = g_wrapped = 0;
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    const struct imxpll_io io = { m_read, m_write, NULL };
    struct imxpll c;

    for (int mainline = 0; mainline < 2; mainline++) {
        for (int pll = 1; pll <= 2; pll++) {
            const double nominal = pll == 1 ? 393216000.0 : 361267200.0;
            const int rate = pll == 1 ? 48000 : 44100;
            const double step = pll == 1 ? 0.0583e-6 : 0.0423e-6;

            load(pll, mainline);
            const int k0 = g_pll.k;
            CHECK(fabs(hz() / nominal - 1.0) < step);
            CHECK(imxpll_open(&c, &io, rate) == 0);
            CHECK(g_writes == 0 && g_pll.k == k0);     /* already nominal: left alone */

            /* Up, down and through zero: writes are relative, so an error
             * in any one of them would show in all that follow. */
            const double offs[] = { 1e-6, -1e-6, 20e-6, -20e-6, 137.5e-6, 0,
                                    500e-6, -500e-6, 499e-6, 3e-9 };
            for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
                CHECK(imxpll_set_offset(&c, offs[i]) == 0);
                CHECK(fabs(hz() / nominal - 1.0 - offs[i]) <= step / 2 + 1e-12);
                CHECK(fabs(imxpll_offset(&c) - offs[i]) <= step / 2 + 1e-12);
            }

            /* Out-of-range requests are clamped, and never wrap K. */
            const double wild[] = { 0.5, -0.5, NAN, INFINITY, -INFINITY };
            for (unsigned i = 0; i < sizeof wild / sizeof wild[0]; i++) {
                CHECK(imxpll_set_offset(&c, wild[i]) == 0);
                CHECK(fabs(hz() / nominal - 1.0) <= IMXPLL_MAX_OFFSET + step);
            }

            /* Ten hours of small corrections do not add up to an error. */
            srand(1);
            for (int i = 0; i < 360000; i++) {
                const double o = 30e-6 + (rand() % 2001 - 1000) * 1e-9;
                if (imxpll_set_offset(&c, o) != 0 ||
                    fabs(hz() / nominal - 1.0 - o) > step / 2 + 1e-12) {
                    CHECK(!"drifted");
                    break;
                }
            }

            /* The same value twice is one write. */
            CHECK(imxpll_set_offset(&c, 5e-6) == 0);
            const int w = g_writes;
            CHECK(imxpll_set_offset(&c, 5e-6) == 0 && g_writes == w);

            /* The kernel set the PLL's rate anew in between. */
            g_pll.k = (int16_t)k0;
            CHECK(imxpll_set_offset(&c, 5e-6) == 0);
            CHECK(fabs(hz() / nominal - 1.0 - 5e-6) <= step / 2 + 1e-12);

            CHECK(imxpll_restore(&c) == 0 && g_pll.k == k0);

            /* A killed run leaves its correction; the next one removes it. */
            CHECK(imxpll_set_offset(&c, -500e-6) == 0);
            CHECK(imxpll_open(&c, &io, rate) == 0 && g_pll.k == k0);
            CHECK(!g_wrapped);

            /* The rate belongs to the other PLL. */
            CHECK(imxpll_open(&c, &io, pll == 1 ? 44100 : 48000) < 0 && strstr(c.err, "other audio PLL"));
            CHECK(imxpll_open(&c, &io, 50000 + 7) < 0);

            /* Higher rates of the same family. */
            CHECK(imxpll_open(&c, &io, rate * 4) == 0);

            /* Failures are reported. */
            g_pll.m++;
            CHECK(imxpll_set_offset(&c, 1e-6) < 0 && c.err[0]);
            g_pll.m--;
            g_ignore_write = 1;
            CHECK(imxpll_set_offset(&c, 7e-6) < 0);
            CHECK(fabs(imxpll_offset(&c)) <= step);     /* what is in effect, not what was asked */
            g_ignore_write = 0;
            g_fail_write = 1;
            CHECK(imxpll_set_offset(&c, 7e-6) < 0 && strstr(c.err, "root"));
            g_fail_write = 0;
            g_fail_read = 1;
            CHECK(imxpll_set_offset(&c, 7e-6) < 0);
            CHECK(imxpll_open(&c, &io, rate) < 0 && c.err[0]);
        }
    }

    struct imxpll_io files;
    CHECK(imxpll_debugfs(&files, 1) == 0 && imxpll_debugfs(&files, 2) == 0);
    CHECK(imxpll_debugfs(&files, 0) < 0 && imxpll_debugfs(&files, 3) < 0);

    printf(fails ? "imxpll-test: %d FAILED\n" : "imxpll-test: ALL PASS\n", fails);
    return fails != 0;
}
