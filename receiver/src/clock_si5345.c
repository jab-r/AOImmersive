/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "clock_si5345.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Register map, Si5345/44/42 Rev. D Reference Manual, tables 15.110-15.113
 * and 15.162. Each N divider occupies 11 registers from 0x0302. */
#define REG_N_NUM(n)     (uint16_t)(0x0302 + 11 * (n))     /* 6 bytes, LSB first */
#define REG_N_DEN(n)     (uint16_t)(0x0308 + 11 * (n))     /* 4 bytes, LSB first */
#define REG_N_UPDATE(n)  (uint16_t)(0x030C + 11 * (n))     /* bit 0; N4: 0x0338 */
#define REG_N_PIBYP      0x0A04                            /* bit n: integer mode */
#define NUM_MAX          ((1ull << 44) - 1)

static int rd(struct si5345 *s, uint16_t reg, uint8_t *v)
{
    return s->io.read(s->io.ctx, reg, v);
}

static int wr(struct si5345 *s, uint16_t reg, uint8_t v)
{
    return s->io.write(s->io.ctx, reg, v);
}

static int write_num(struct si5345 *s, uint64_t num)
{
    for (int i = 0; i < 6; i++) {
        if (wr(s, (uint16_t)(REG_N_NUM(s->n) + i),
               (uint8_t)(num >> (8 * i))) < 0)
            return -1;
    }
    return 0;
}

static int update(struct si5345 *s)
{
    return wr(s, REG_N_UPDATE(s->n), 0x01);
}

int si5345_open(struct si5345 *s, const struct si5345_io *io, int n)
{
    memset(s, 0, sizeof(*s));
    if (n < 0 || n > 4) {
        snprintf(s->err, sizeof(s->err), "N divider index must be 0..4");
        return -1;
    }
    s->io = *io;
    s->n = n;

    uint8_t b = 0;
    uint64_t num = 0;
    uint32_t den = 0;
    for (int i = 0; i < 6; i++) {
        if (rd(s, (uint16_t)(REG_N_NUM(n) + i), &b) < 0) goto io_fail;
        num |= (uint64_t)b << (8 * i);
    }
    num &= NUM_MAX;
    for (int i = 0; i < 4; i++) {
        if (rd(s, (uint16_t)(REG_N_DEN(n) + i), &b) < 0) goto io_fail;
        den |= (uint32_t)b << (8 * i);
    }
    if (num == 0 || den == 0) {
        snprintf(s->err, sizeof(s->err),
                 "N%d reads as %llu/%u: divider not configured, or this is "
                 "not an Si534x", n, (unsigned long long)num, den);
        return -1;
    }
    if (rd(s, REG_N_PIBYP, &b) < 0) goto io_fail;
    if (b & (1u << n)) {
        snprintf(s->err, sizeof(s->err),
                 "N%d is in integer mode (N_PIBYP bit set) and cannot be "
                 "steered; regenerate the configuration with N%d fractional",
                 n, n);
        return -1;
    }

    /* Shift numerator and denominator left together as far as both allow.
     * The ratio is unchanged; the numerator's last bit becomes a finer
     * frequency step. */
    int shifted = 0;
    while (num <= NUM_MAX / 2 && den <= 0x7FFFFFFFu) {
        num <<= 1;
        den <<= 1;
        shifted = 1;
    }
    if (1.0 / (double)num > 1e-9) {
        snprintf(s->err, sizeof(s->err),
                 "N%d = %llu/%u cannot be scaled to sub-ppb steps",
                 n, (unsigned long long)num, den);
        return -1;
    }
    s->base_num = num;
    s->cur_num = num;
    s->den = den;
    if (shifted) {
        if (write_num(s, num) < 0) goto io_fail;
        for (int i = 0; i < 4; i++) {
            if (wr(s, (uint16_t)(REG_N_DEN(n) + i),
                   (uint8_t)(den >> (8 * i))) < 0)
                goto io_fail;
        }
        if (update(s) < 0) goto io_fail;
    }
    return 0;

io_fail:
    snprintf(s->err, sizeof(s->err), "I2C transfer failed");
    return -1;
}

int si5345_set_offset(struct si5345 *s, double offset)
{
    if (!(offset > -SI5345_MAX_OFFSET)) offset = -SI5345_MAX_OFFSET;
    if (offset > SI5345_MAX_OFFSET) offset = SI5345_MAX_OFFSET;
    /* f_out is proportional to den / num. */
    double want = (double)s->base_num / (1.0 + offset);
    if (want > (double)NUM_MAX) want = (double)NUM_MAX;
    const uint64_t num = (uint64_t)llround(want);
    if (num == s->cur_num) return 0;
    if (write_num(s, num) < 0 || update(s) < 0) return -1;
    s->cur_num = num;
    return 0;
}

double si5345_offset(const struct si5345 *s)
{
    return (double)s->base_num / (double)s->cur_num - 1.0;
}

int si5345_restore(struct si5345 *s)
{
    if (s->cur_num == s->base_num) return 0;
    if (write_num(s, s->base_num) < 0 || update(s) < 0) return -1;
    s->cur_num = s->base_num;
    return 0;
}

#ifdef __linux__

#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct i2c_ctx {
    int fd;
    int page;      /* page register as last written, or -1 */
};

/* Registers are 8-bit within a page; the page byte lives at 0x01 on every
 * page and has to be written whenever the page changes. */
static int i2c_page(struct i2c_ctx *c, uint16_t reg)
{
    const int page = reg >> 8;
    if (page == c->page) return 0;
    const uint8_t msg[2] = { 0x01, (uint8_t)page };
    if (write(c->fd, msg, 2) != 2) return -1;
    c->page = page;
    return 0;
}

static int i2c_read(void *ctx, uint16_t reg, uint8_t *val)
{
    struct i2c_ctx *c = ctx;
    const uint8_t r = (uint8_t)(reg & 0xFF);
    if (i2c_page(c, reg) < 0) return -1;
    if (write(c->fd, &r, 1) != 1) return -1;
    if (read(c->fd, val, 1) != 1) return -1;
    return 0;
}

static int i2c_write(void *ctx, uint16_t reg, uint8_t val)
{
    struct i2c_ctx *c = ctx;
    const uint8_t msg[2] = { (uint8_t)(reg & 0xFF), val };
    if (i2c_page(c, reg) < 0) return -1;
    if (write(c->fd, msg, 2) != 2) return -1;
    return 0;
}

int si5345_i2c_open(struct si5345_io *io, const char *bus, int addr,
                    char *err, int err_len)
{
    struct i2c_ctx *c = calloc(1, sizeof(*c));
    if (!c) {
        snprintf(err, (size_t)err_len, "out of memory");
        return -1;
    }
    c->page = -1;
    c->fd = open(bus, O_RDWR);
    if (c->fd < 0) {
        snprintf(err, (size_t)err_len, "open %s: %s", bus, strerror(errno));
        free(c);
        return -1;
    }
    /* Plain I2C_SLAVE, not the FORCE variant: if a kernel driver owns the
     * device, sharing it would corrupt that driver's idea of the page. */
    if (ioctl(c->fd, I2C_SLAVE, addr) < 0) {
        snprintf(err, (size_t)err_len,
                 "%s address 0x%02x: %s%s", bus, addr, strerror(errno),
                 errno == EBUSY ? " (a kernel driver owns the device; remove "
                                  "it from the device tree to steer it from "
                                  "here)" : "");
        close(c->fd);
        free(c);
        return -1;
    }
    io->read = i2c_read;
    io->write = i2c_write;
    io->ctx = c;
    return 0;
}

void si5345_i2c_close(struct si5345_io *io)
{
    struct i2c_ctx *c = io->ctx;
    if (!c) return;
    close(c->fd);
    free(c);
    io->ctx = NULL;
}

#else

int si5345_i2c_open(struct si5345_io *io, const char *bus, int addr,
                    char *err, int err_len)
{
    (void)io; (void)bus; (void)addr;
    snprintf(err, (size_t)err_len, "I2C clock steering needs Linux");
    return -1;
}

void si5345_i2c_close(struct si5345_io *io)
{
    (void)io;
}

#endif
