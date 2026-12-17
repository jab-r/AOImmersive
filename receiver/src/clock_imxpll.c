/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "clock_imxpll.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define REF_HZ      24000000.0
#define K_ONE       65536           /* K counts 1/65536ths of M */
#define K_MIN       (-32768)
#define K_MAX       32767
#define FOUND_MAX   (1.1 * IMXPLL_MAX_OFFSET)    /* a correction left by an earlier run */

static int read_pll(struct imxpll *c, int *m, int *p, int *s, int *k)
{
    char buf[128];
    unsigned um, up, us, uk;
    if (c->io.read(c->io.ctx, "pll_parameter", buf, sizeof(buf)) < 0) {
        snprintf(c->err, sizeof(c->err),
                 "cannot read pll_parameter; this needs root, debugfs, and a "
                 "kernel with audio_pll_monitor");
        return -1;
    }
    if (sscanf(buf, "Mdiv: %x; Pdiv: %x; Sdiv: %x; Kdiv: %x", &um, &up, &us, &uk) != 4 ||
        um == 0 || um > 1023 || up == 0 || up > 63 || us > 6 || uk > 0xFFFF) {
        snprintf(c->err, sizeof(c->err), "pll_parameter makes no sense: %.60s", buf);
        return -1;
    }
    *m = (int)um;
    *p = (int)up;
    *s = (int)us;
    *k = uk > K_MAX ? (int)uk - K_ONE : (int)uk;
    return 0;
}

int imxpll_open(struct imxpll *c, const struct imxpll_io *io, int rate_hz)
{
    memset(c, 0, sizeof(*c));
    c->io = *io;
    if (read_pll(c, &c->m, &c->p, &c->s, &c->k) < 0) return -1;

    const double nominal_hz = rate_hz % 8000 == 0 ? 393216000.0
                            : rate_hz % 11025 == 0 ? 361267200.0 : 0.0;
    if (nominal_hz == 0.0) {
        snprintf(c->err, sizeof(c->err), "%d Hz is in neither the 48 nor the 44.1 kHz family", rate_hz);
        return -1;
    }
    c->steps = nominal_hz / REF_HZ * c->p * (1 << c->s) * K_ONE;
    if (fabs(imxpll_offset(c)) > FOUND_MAX) {
        snprintf(c->err, sizeof(c->err),
                 "the PLL runs at %.0f Hz, but a rate of %d needs %.0f Hz; "
                 "is it the other audio PLL?",
                 (1.0 + imxpll_offset(c)) * nominal_hz, rate_hz, nominal_hz);
        return -1;
    }
    const double at = c->steps - (double)c->m * K_ONE;
    if (at - c->steps * IMXPLL_MAX_OFFSET < K_MIN ||
        at + c->steps * IMXPLL_MAX_OFFSET > K_MAX) {
        snprintf(c->err, sizeof(c->err),
                 "the PLL's dividers leave too little room to steer (M %d, P %d, S %d)",
                 c->m, c->p, c->s);
        return -1;
    }

    char buf[32];
    c->is_signed = c->io.read(c->io.ctx, "delta_k", buf, sizeof(buf)) == 0;
    return imxpll_set_offset(c, 0.0);
}

int imxpll_set_offset(struct imxpll *c, double offset)
{
    if (!(offset > -IMXPLL_MAX_OFFSET)) offset = -IMXPLL_MAX_OFFSET;
    if (offset > IMXPLL_MAX_OFFSET) offset = IMXPLL_MAX_OFFSET;
    const int want = (int)(llround(c->steps * (1.0 + offset)) - (long long)c->m * K_ONE);

    /* Writes are relative, so start from what K is now, not from what it
     * was left at: opening a sound card may set the PLL's rate anew. */
    int m, p, s;
    if (read_pll(c, &m, &p, &s, &c->k) < 0) return -1;
    if (m != c->m || p != c->p || s != c->s) {
        snprintf(c->err, sizeof(c->err), "something else changed the PLL to another rate");
        return -1;
    }
    const int delta = want - c->k;
    if (delta == 0) return 0;
    if (delta < K_MIN || delta > K_MAX) {
        snprintf(c->err, sizeof(c->err), "something else moved the PLL too far (K %d)", c->k);
        return -1;
    }
    char text[16];
    snprintf(text, sizeof(text), "%d", delta < 0 && !c->is_signed ? delta + K_ONE : delta);
    if (c->io.write(c->io.ctx, "delta_k", text) < 0) {
        snprintf(c->err, sizeof(c->err), "cannot write delta_k; this needs root");
        return -1;
    }
    if (read_pll(c, &m, &p, &s, &c->k) < 0) return -1;
    if (c->k != want) {
        snprintf(c->err, sizeof(c->err), "K is %d after it was set to %d", c->k, want);
        return -1;
    }
    return 0;
}

double imxpll_offset(const struct imxpll *c)
{
    return ((double)c->m * K_ONE + c->k) / c->steps - 1.0;
}

int imxpll_restore(struct imxpll *c)
{
    return imxpll_set_offset(c, 0.0);
}

static const char *const g_dir[2] = {
    "/sys/kernel/debug/audio_pll_monitor/audio_pll1",
    "/sys/kernel/debug/audio_pll_monitor/audio_pll2",
};

static int file_open(const char *dir, const char *name, int flags)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return open(path, flags | O_CLOEXEC);
}

static int file_read(void *ctx, const char *name, char *buf, size_t len)
{
    const int fd = file_open(ctx, name, O_RDONLY);
    if (fd < 0) return -1;
    const ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return 0;
}

static int file_write(void *ctx, const char *name, const char *text)
{
    const int fd = file_open(ctx, name, O_WRONLY);
    if (fd < 0) return -1;
    const size_t len = strlen(text);
    const ssize_t n = write(fd, text, len);
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
}

int imxpll_debugfs(struct imxpll_io *io, int n)
{
    if (n != 1 && n != 2) return -1;
    io->read = file_read;
    io->write = file_write;
    io->ctx = (void *)g_dir[n - 1];
    return 0;
}
