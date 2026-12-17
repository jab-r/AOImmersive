/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* fake_dac: LD_PRELOADed into ravenna-rx, a DAC with a crystal of its own.
 * It notes when the pulses that phase-tool puts in the audio would be heard,
 * so that receivers on one machine can be compared. Linux only.
 *
 *   FAKE_DAC_OUT   file for the notes: "p NS" a pulse, on CLOCK_MONOTONIC;
 *                  "x NS" playout was cut off then
 *   FAKE_DAC_PPM   how fast the crystal runs
 *   FAKE_DAC_STEP_MS  it tells its position in steps this long
 *   FAKE_DAC_OLD_MS   after it is opened it runs on for so long 8.8 % fast, on
 *                  the crystal of the 48 kHz rates
 *   FAKE_DAC_RAW   file name; .0, .1 and so on get what is written from each
 *                  opening to the next
 *   FAKE_DAC_DSD   it also takes DSD_U32_BE, up to this many frames a second
 *   FAKE_DAC_PCM   it takes PCM only up to this many frames a second
 *   FAKE_DAC_BYTES its buffer holds no more than this
 *   FAKE_TAI_AFTER_S, FAKE_TAI_PPM, FAKE_TAI_STEP_MS
 *                  that long after the start, CLOCK_TAI goes wrong */

#include <alsa/asoundlib.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define THRESHOLD 400000      /* of 2^23 */
#define QUIET     64          /* frames that end a pulse */

static struct {
    FILE    *out, *raw;
    int      opened;
    double   rate;            /* true frames a second */
    double   ahead;           /* frames it has played too many of at first */
    size_t   row;
    int64_t  size, written;
    uint64_t start_ns;
    snd_pcm_state_t state;
    double   sum, sum_t;      /* the pulse being heard */
    int      quiet, started;
} d;

static double env(const char *name)
{
    const char *s = getenv(name);
    return s ? atof(s) : 0.0;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

int clock_gettime(clockid_t id, struct timespec *t)
{
    static uint64_t first;
    const int r = (int)syscall(SYS_clock_gettime, id, t);
    if (id != CLOCK_TAI || env("FAKE_TAI_AFTER_S") == 0.0) return r;
    const uint64_t now = now_ns();
    if (!first) first = now;
    const double s = (double)(now - first) * 1e-9 - env("FAKE_TAI_AFTER_S");
    if (s < 0.0) return r;
    const int64_t ns = t->tv_nsec + (int64_t)(s * env("FAKE_TAI_PPM") * 1e3 + env("FAKE_TAI_STEP_MS") * 1e6);
    t->tv_sec += ns / 1000000000;
    t->tv_nsec = ns % 1000000000;
    if (t->tv_nsec < 0) { t->tv_nsec += 1000000000; t->tv_sec--; }
    return r;
}

static int64_t played(void)
{
    const double s = (double)(now_ns() - d.start_ns) * 1e-9, old = env("FAKE_DAC_OLD_MS") * 1e-3;
    return (int64_t)(s * d.rate + (s < old && d.ahead > 0.0 ? s * 0.088 * d.rate : d.ahead));
}

static void cut(void)
{
    if (d.state == SND_PCM_STATE_RUNNING) fprintf(d.out, "x %llu\n", (unsigned long long)now_ns());
    d.sum = d.sum_t = 0.0;
    d.written = 0;
}

static void look(void)
{
    if (d.state == SND_PCM_STATE_RUNNING && played() > d.written) {
        cut();
        d.state = SND_PCM_STATE_XRUN;
    }
}

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream, int mode)
{
    (void)name; (void)stream; (void)mode;
    d.out = fopen(getenv("FAKE_DAC_OUT"), "w");
    if (!d.out) return -errno;
    setvbuf(d.out, NULL, _IOLBF, 0);
    if (getenv("FAKE_DAC_RAW")) {
        char path[512];
        snprintf(path, sizeof(path), "%s.%d", getenv("FAKE_DAC_RAW"), d.opened++);
        d.raw = fopen(path, "wb");
    }
    *pcm = (snd_pcm_t *)&d;
    return 0;
}

int snd_pcm_set_params(snd_pcm_t *pcm, snd_pcm_format_t format, snd_pcm_access_t access, unsigned channels,
                       unsigned rate, int resample, unsigned latency_us)
{
    (void)pcm; (void)access; (void)resample;
    const int dsd = format == SND_PCM_FORMAT_DSD_U32_BE && rate <= env("FAKE_DAC_DSD");
    if (format != SND_PCM_FORMAT_S24_3LE && !dsd) return -EINVAL;
    if (!dsd && env("FAKE_DAC_PCM") > 0.0 && rate > env("FAKE_DAC_PCM")) return -EINVAL;
    d.rate = rate * (1.0 + env("FAKE_DAC_PPM") * 1e-6);
    d.row = channels * (dsd ? 4u : 3u);
    d.size = (int64_t)rate * latency_us / 1000000;
    if (env("FAKE_DAC_BYTES") > 0.0 && d.size * (int64_t)d.row > (int64_t)env("FAKE_DAC_BYTES"))
        d.size = (int64_t)env("FAKE_DAC_BYTES") / (int64_t)d.row;
    d.state = SND_PCM_STATE_PREPARED;
    return 0;
}

int snd_pcm_get_params(snd_pcm_t *pcm, snd_pcm_uframes_t *size, snd_pcm_uframes_t *period)
{
    (void)pcm;
    *size = (snd_pcm_uframes_t)d.size;
    *period = *size / 4;
    return 0;
}

/* For the DSD formats ravenna-rx asks what there is, and only then sets it. */
static snd_pcm_format_t asked;
int snd_pcm_hw_params_any(snd_pcm_t *p, snd_pcm_hw_params_t *h) { (void)p; (void)h; return 0; }
int snd_pcm_hw_params_set_format(snd_pcm_t *p, snd_pcm_hw_params_t *h, snd_pcm_format_t f)
{
    (void)p; (void)h;
    asked = f;
    return f == SND_PCM_FORMAT_DSD_U32_BE && env("FAKE_DAC_DSD") > 0.0 ? 0 : -EINVAL;
}
int snd_pcm_hw_params_set_channels(snd_pcm_t *p, snd_pcm_hw_params_t *h, unsigned c)
{
    (void)p; (void)h; (void)c;
    return 0;
}
int snd_pcm_hw_params_set_rate(snd_pcm_t *p, snd_pcm_hw_params_t *h, unsigned r, int dir)
{
    (void)p; (void)h; (void)dir;
    return asked == SND_PCM_FORMAT_DSD_U32_BE && r <= env("FAKE_DAC_DSD") ? 0 : -EINVAL;
}

int snd_pcm_sw_params_current(snd_pcm_t *p, snd_pcm_sw_params_t *s) { (void)p; (void)s; return 0; }
int snd_pcm_sw_params(snd_pcm_t *p, snd_pcm_sw_params_t *s) { (void)p; (void)s; return 0; }
int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *p, snd_pcm_sw_params_t *s, snd_pcm_uframes_t v)
{
    (void)p; (void)s; (void)v;
    return 0;
}

int snd_pcm_start(snd_pcm_t *pcm)
{
    (void)pcm;
    if (d.state != SND_PCM_STATE_PREPARED) return -EBADFD;
    d.start_ns = now_ns();
    /* Only the first time. */
    d.ahead = d.started++ ? 0.0 : env("FAKE_DAC_OLD_MS") * 1e-3 * 0.088 * d.rate;
    d.state = SND_PCM_STATE_RUNNING;
    /* The frames queued so far got their times before there were any. */
    if (d.sum != 0.0) d.sum_t += d.sum * (double)d.start_ns;
    return 0;
}

snd_pcm_state_t snd_pcm_state(snd_pcm_t *pcm) { (void)pcm; look(); return d.state; }

int snd_pcm_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *delay)
{
    (void)pcm;
    look();
    if (d.state == SND_PCM_STATE_XRUN) return -EPIPE;
    *delay = (snd_pcm_sframes_t)(d.written - (d.state == SND_PCM_STATE_RUNNING ? played() : 0));
    return 0;
}

/* Counts in steps of FAKE_DAC_STEP_MS of its own clock, like a USB DAC, with
 * 10 ms more in flight. Takes off the mean of the steps. */
int snd_pcm_avail_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *avail, snd_pcm_sframes_t *delay)
{
    const int r = snd_pcm_delay(pcm, delay);
    if (r < 0) return r;
    const double step = env("FAKE_DAC_STEP_MS") * 1e-3 * d.rate;
    int64_t flight = 0;
    if (step > 0.0 && d.state == SND_PCM_STATE_RUNNING) {
        *delay += (snd_pcm_sframes_t)(fmod((double)(now_ns() - d.start_ns) * 1e-9 * d.rate, step) - step / 2);
        flight = (int64_t)(d.rate * 0.010);
    }
    *avail = (snd_pcm_sframes_t)(d.size - (*delay - flight));
    return 0;
}

snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t *pcm)
{
    snd_pcm_sframes_t delay;
    const int r = snd_pcm_delay(pcm, &delay);
    return r < 0 ? r : (snd_pcm_sframes_t)d.size - delay;
}

static void hear(const uint8_t *f)
{
    const double v = (double)((int32_t)((uint32_t)f[0] << 8 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 24) >> 8);
    const double t = (d.state == SND_PCM_STATE_RUNNING ? (double)(d.start_ns % 1000000000000ull) : 0.0)
                   + ((double)d.written - d.ahead) * 1e9 / d.rate;
    if (v > THRESHOLD) {
        d.sum += v;
        d.sum_t += v * t;
        d.quiet = 0;
    } else if (d.sum > 0.0 && ++d.quiet == QUIET) {
        /* A pulse queued before the start has no time yet; leave it out. */
        if (d.state == SND_PCM_STATE_RUNNING && d.written > d.size)
            fprintf(d.out, "p %.0f\n", d.sum_t / d.sum + (double)(d.start_ns / 1000000000000ull) * 1e12);
        d.sum = d.sum_t = 0.0;
    }
}

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t frames)
{
    const uint8_t *p = buf;
    if (d.raw) {                       /* all that fits at once, for high rates */
        snd_pcm_uframes_t done = 0;
        while (done < frames) {
            const snd_pcm_sframes_t room = snd_pcm_avail(pcm);
            if (room < 0) return room;
            if (room == 0 && d.state != SND_PCM_STATE_RUNNING) return (snd_pcm_sframes_t)done;
            if (room == 0) { usleep(500); continue; }
            const size_t n = frames - done < (snd_pcm_uframes_t)room ? frames - done : (size_t)room;
            fwrite(p + done * d.row, d.row, n, d.raw);
            d.written += (int64_t)n;
            done += n;
        }
        return (snd_pcm_sframes_t)frames;
    }
    for (snd_pcm_uframes_t i = 0; i < frames; i++, p += d.row) {
        snd_pcm_sframes_t room;
        while ((room = snd_pcm_avail(pcm)) == 0) {
            if (d.state != SND_PCM_STATE_RUNNING) return (snd_pcm_sframes_t)i;
            usleep(500);
        }
        if (room < 0) return room;
        hear(p);
        d.written++;
    }
    return (snd_pcm_sframes_t)frames;
}

int snd_pcm_drain(snd_pcm_t *pcm)
{
    while (snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING) usleep(500);
    d.state = SND_PCM_STATE_SETUP;
    return 0;
}
int snd_pcm_drop(snd_pcm_t *pcm) { (void)pcm; cut(); d.state = SND_PCM_STATE_SETUP; return 0; }
int snd_pcm_prepare(snd_pcm_t *pcm) { (void)pcm; d.written = 0; d.state = SND_PCM_STATE_PREPARED; return 0; }
int snd_pcm_close(snd_pcm_t *pcm)
{
    (void)pcm;
    fclose(d.out);
    if (d.raw) fclose(d.raw);
    d.raw = NULL;
    return 0;
}
