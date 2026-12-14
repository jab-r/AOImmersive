#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <stdint.h>

/* Steer a Skyworks (Silicon Labs) Si5345 / Si5344 / Si5342 output over I2C.
 *
 * The receiver's sync servo produces a rate correction in parts per
 * million. For a DAC whose master clock comes from one of these parts, the
 * correction is applied to the clock itself instead of to the samples: the
 * audio stays bit for bit, and the DAC runs at the PTP rate.
 *
 * Mechanism (Si5345/44/42 Rev. D Reference Manual, chapter 8, "DCO with
 * Direct Register Writes"): each output MultiSynth divides by
 * Nx_NUM / Nx_DEN, a 44-bit numerator over a 32-bit denominator. Writing a
 * new numerator and then the divider's update bit changes the output
 * frequency "without any glitches", in free-run or locked mode. The output
 * frequency is proportional to Nx_DEN / Nx_NUM, so a fractional change of
 * +x is a numerator of base / (1 + x).
 *
 * Requirements on the part's configuration, checked at open:
 *   - the divider must be in fractional mode (its N_PIBYP bit clear);
 *     changing that needs a soft reset and is left to the configuration;
 *   - the device must not be bound to the kernel's clk-si5341 driver, which
 *     keeps its own copy of the register page. */

#define SI5345_MAX_OFFSET 0.001     /* +/- 1000 ppm */

/* Register access. Returns 0, or negative on failure. `reg` is the full
 * 16-bit address: page in the high byte. */
struct si5345_io {
    int  (*read)(void *ctx, uint16_t reg, uint8_t *val);
    int  (*write)(void *ctx, uint16_t reg, uint8_t val);
    void  *ctx;
};

struct si5345 {
    struct si5345_io io;
    int      n;             /* which N divider, 0..4 */
    uint64_t base_num;      /* numerator for zero correction */
    uint32_t den;
    uint64_t cur_num;       /* last numerator written */
    char     err[160];      /* why open failed */
};

/* Read the divider, check it can be steered, and rescale numerator and
 * denominator (same ratio) so that one numerator step is well under a part
 * per billion. Returns 0, or negative with s->err set. */
int si5345_open(struct si5345 *s, const struct si5345_io *io, int n);

/* Apply a fractional frequency offset (+1e-6 = 1 ppm fast). Clamped to
 * SI5345_MAX_OFFSET. Returns 0, or negative on an I2C failure. */
int si5345_set_offset(struct si5345 *s, double offset);

/* The offset actually in effect after rounding. */
double si5345_offset(const struct si5345 *s);

/* Put the divider back to its base value. */
int si5345_restore(struct si5345 *s);

/* Linux I2C transport: `bus` is a path such as /dev/i2c-1, `addr` the 7-bit
 * address (0x68..0x6B). Returns 0, or negative with a message in err. On
 * other systems it always fails. */
int  si5345_i2c_open(struct si5345_io *io, const char *bus, int addr,
                     char *err, int err_len);
void si5345_i2c_close(struct si5345_io *io);
