/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* si5345-test — checks the clock-steering arithmetic and register traffic
 * against a simulated register map. It does not talk to a real part. */

#include "clock_si5345.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static uint8_t g_reg[0x0B00];
static int g_writes, g_updates, g_fail_io;
static uint64_t g_latched_num;     /* numerator as of the last update bit */
static uint32_t g_latched_den;
static int g_n;

static uint64_t reg_num(int n)
{
    uint64_t v = 0;
    for (int i = 0; i < 6; i++) v |= (uint64_t)g_reg[0x0302 + 11 * n + i] << (8 * i);
    return v;
}

static uint32_t reg_den(int n)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)g_reg[0x0308 + 11 * n + i] << (8 * i);
    return v;
}

static int m_read(void *c, uint16_t r, uint8_t *v)
{
    (void)c;
    if (g_fail_io) return -1;
    *v = g_reg[r];
    return 0;
}

static int m_write(void *c, uint16_t r, uint8_t v)
{
    (void)c;
    if (g_fail_io) return -1;
    g_writes++;
    if (r == 0x030C + 11 * g_n) {
        /* Update bit: the part takes the divider now. It self-clears. */
        if (v & 1) {
            g_updates++;
            g_latched_num = reg_num(g_n);
            g_latched_den = reg_den(g_n);
        }
        return 0;
    }
    g_reg[r] = v;
    return 0;
}

static void load(int n, uint64_t num, uint32_t den)
{
    memset(g_reg, 0, sizeof(g_reg));
    for (int i = 0; i < 6; i++) g_reg[0x0302 + 11 * n + i] = (uint8_t)(num >> (8 * i));
    for (int i = 0; i < 4; i++) g_reg[0x0308 + 11 * n + i] = (uint8_t)(den >> (8 * i));
    g_n = n;
    g_writes = g_updates = g_fail_io = 0;
    g_latched_num = num;
    g_latched_den = den;
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    const struct si5345_io io = { m_read, m_write, NULL };
    struct si5345 s;

    /* The manual's own example: an integer divide of 30, already shifted. */
    for (int n = 0; n < 5; n++) {
        load(n, 64424509440ull, 2147483648u);
        CHECK(si5345_open(&s, &io, n) == 0);
        const double ratio0 = (double)g_latched_num / g_latched_den;
        CHECK(fabs(ratio0 - 30.0) < 1e-12);

        /* One numerator step is the finest change the part can make. */
        const double step = 1.0 / (double)s.base_num;
        CHECK(step < 2e-11);
        const double offs[] = { 0, 1e-9, -1e-9, 20e-6, -20e-6, 137.5e-6, 1e-3, -1e-3 };
        for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
            CHECK(si5345_set_offset(&s, offs[i]) == 0);
            /* Output frequency is proportional to den / num. */
            const double got = ratio0 / ((double)g_latched_num / g_latched_den) - 1.0;
            CHECK(fabs(got - offs[i]) <= step);
            CHECK(fabs(si5345_offset(&s) - offs[i]) <= step);
        }
        /* Out-of-range requests are clamped, not wrapped. */
        CHECK(si5345_set_offset(&s, 0.5) == 0);
        CHECK(fabs(si5345_offset(&s) - SI5345_MAX_OFFSET) <= step);
        CHECK(si5345_set_offset(&s, -0.5) == 0);
        CHECK(fabs(si5345_offset(&s) + SI5345_MAX_OFFSET) <= step);

        /* The same value twice is one write. */
        si5345_set_offset(&s, 5e-6);
        const int w = g_writes;
        si5345_set_offset(&s, 5e-6);
        CHECK(g_writes == w);

        CHECK(si5345_restore(&s) == 0);
        CHECK(g_latched_num == s.base_num && reg_num(n) == s.base_num);
    }

    /* An unshifted divider (30/1) is rescaled at open, ratio unchanged. */
    load(0, 30, 1);
    CHECK(si5345_open(&s, &io, 0) == 0);
    CHECK(g_updates == 1);
    CHECK(fabs((double)g_latched_num / g_latched_den - 30.0) < 1e-12);
    CHECK(s.base_num > (1ull << 34));
    CHECK(si5345_set_offset(&s, 1e-6) == 0);
    CHECK(fabs(si5345_offset(&s) - 1e-6) < 1e-10);

    /* A fractional divider that cannot be shifted is used as it is. */
    load(2, 0xABCDEF01234ull, 0xFEDCBA98u);
    CHECK(si5345_open(&s, &io, 2) == 0);
    CHECK(g_writes == 0);
    CHECK(si5345_set_offset(&s, -250e-6) == 0);
    CHECK(fabs(si5345_offset(&s) + 250e-6) < 1e-11);

    /* Integer-mode divider: refused, with a reason. */
    load(1, 64424509440ull, 2147483648u);
    g_reg[0x0A04] = 0x02;
    CHECK(si5345_open(&s, &io, 1) < 0 && strstr(s.err, "integer mode"));

    /* Blank device, bad index, bus failure. */
    load(0, 0, 0);
    CHECK(si5345_open(&s, &io, 0) < 0 && s.err[0]);
    CHECK(si5345_open(&s, &io, 5) < 0);
    load(0, 64424509440ull, 2147483648u);
    CHECK(si5345_open(&s, &io, 0) == 0);
    g_fail_io = 1;
    CHECK(si5345_set_offset(&s, 3e-6) < 0);
    CHECK(si5345_offset(&s) == 0.0);     /* a failed write is not recorded */

    printf(fails ? "si5345-test: %d FAILED\n" : "si5345-test: ALL PASS\n", fails);
    return fails != 0;
}
