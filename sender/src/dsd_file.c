/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "dsd_file.h"

#include "arriving.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_CHANNELS 16
#define MAX_BLOCK    (1 << 20)     /* of one channel in a DSF; files have 4096 */

/* Speaker bits of WAVEFORMATEXTENSIBLE. */
#define FL  0x01u
#define FR  0x02u
#define FC  0x04u
#define LFE 0x08u
#define BL  0x10u
#define BR  0x20u

struct dsd_file {
    FILE    *f;
    int      dsf;                   /* else DSDIFF */
    int      channels, width;
    int      reverse;               /* the file has the oldest bit lowest */
    int      from[MAX_CHANNELS];    /* the file's channel that is ours */
    uint64_t data;                  /* where the sound begins in the file */
    uint64_t bytes;                 /* of one channel, as the file has them */
    uint64_t at;                    /* bytes of one channel read so far */
    uint64_t where;                 /* where the file is read next; UINT64_MAX: not known */
    /* DSF: a block of each channel in turn. */
    uint32_t block;
    uint8_t *held;                  /* block x channels */
    uint64_t held_at;               /* the first byte of a channel that is held; UINT64_MAX: none */
    uint8_t  turned[256];
};

static void say(char *err, size_t len, const char *text)
{
    if (err && len) snprintf(err, len, "%s", text);
}

static uint64_t le(const uint8_t *p, int n)
{
    uint64_t v = 0;
    while (n--) v = v << 8 | p[n];
    return v;
}

static uint64_t be(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = v << 8 | p[i];
    return v;
}

int dsd_named(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot && (!strcasecmp(dot, ".dsf") || !strcasecmp(dot, ".dff"));
}

/* The frame rate and the width for a bit rate; 0 if it is not a DSD rate. */
static int rate_of(uint32_t bit_rate, int *frame_rate, int *width)
{
    for (int base = 44100; base <= 48000; base += 3900)
        for (int w = 1; w <= DSD_MAX_WIDTH; w *= 2)
            if (bit_rate == (uint32_t)base * 64u * (uint32_t)w) {
                *frame_rate = base * 8;
                *width = w;
                return 1;
            }
    return 0;
}

static struct dsd_file *open_dsf(struct dsd_file *d, struct dsd_info *info, char *err, size_t len)
{
    uint8_t h[28 + 52 + 12];
    if (fread(h, 1, sizeof(h), d->f) != sizeof(h) || memcmp(h + 28, "fmt ", 4) != 0) {
        say(err, len, "is not a whole DSF file");
        return NULL;
    }
    const uint64_t fmt_len = le(h + 32, 8);
    const uint32_t id = (uint32_t)le(h + 44, 4), kind = (uint32_t)le(h + 48, 4);
    const uint32_t channels = (uint32_t)le(h + 52, 4), rate = (uint32_t)le(h + 56, 4);
    const uint32_t bits = (uint32_t)le(h + 60, 4), block = (uint32_t)le(h + 72, 4);
    const uint64_t samples = le(h + 64, 8);
    if (le(h + 4, 8) != 28 || fmt_len != 52 || id != 0 || memcmp(h + 80, "data", 4) != 0) {
        say(err, len, "is a DSF file of a kind that is not known here");
        return NULL;
    }
    if (channels < 1 || channels > MAX_CHANNELS || block < 1 || block > MAX_BLOCK || (bits != 1 && bits != 8)) {
        say(err, len, "is a DSF file with channels, blocks or bits that cannot be read");
        return NULL;
    }
    if (!rate_of(rate, &info->frame_rate_hz, &info->width)) {
        say(err, len, "has a rate that is not one of DSD64 to DSD2048");
        return NULL;
    }
    static const uint32_t masks[8] = { 0, FC, FL | FR, FL | FR | FC, FL | FR | BL | BR, FL | FR | FC | LFE,
                                       FL | FR | FC | BL | BR, FL | FR | FC | LFE | BL | BR };
    static const int count[8] = { 0, 1, 2, 3, 4, 4, 5, 6 };
    info->mask = kind < 8 && count[kind] == (int)channels ? masks[kind] : 0;
    d->dsf = 1;
    d->channels = (int)channels;
    d->reverse = bits == 1;
    d->block = block;
    d->data = sizeof(h);
    d->bytes = (samples + 7) / 8;
    /* No more than the file has, whatever it says. */
    const uint64_t there = le(h + 84, 8) >= 12 ? (le(h + 84, 8) - 12) / channels : 0;
    if (d->bytes > there) d->bytes = there;
    d->held = malloc((size_t)block * channels);
    d->held_at = UINT64_MAX;
    if (!d->held) {
        say(err, len, "needs more memory than there is");
        return NULL;
    }
    for (int i = 0; i < (int)channels; i++) d->from[i] = i;
    info->bit_rate_hz = rate;
    return d;
}

/* One of DSDIFF's names for a channel as a speaker bit; 0 if it is another. */
static uint32_t speaker(const uint8_t *id)
{
    static const struct { const char *id; uint32_t bit; } known[] = {
        { "SLFT", FL }, { "SRGT", FR }, { "MLFT", FL }, { "MRGT", FR },
        { "C   ", FC }, { "LFE ", LFE }, { "LS  ", BL }, { "RS  ", BR },
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!memcmp(id, known[i].id, 4)) return known[i].bit;
    return 0;
}

static struct dsd_file *open_dff(struct dsd_file *d, struct dsd_info *info, char *err, size_t len)
{
    uint8_t h[16];
    if (fread(h, 1, 16, d->f) != 16 || memcmp(h + 12, "DSD ", 4) != 0) {
        say(err, len, "is not a DSDIFF file of DSD");
        return NULL;
    }
    uint32_t rate = 0, mask = 0;
    int channels = 0, named = 1, plain = 0;
    uint64_t at = 16;
    for (;;) {
        if (fseeko(d->f, (off_t)at, SEEK_SET) != 0 || fread(h, 1, 12, d->f) != 12) {
            say(err, len, "is a DSDIFF file without sound");
            return NULL;
        }
        const uint64_t size = be(h + 4, 8);
        if (size > (UINT64_MAX >> 1)) {
            say(err, len, "is a DSDIFF file with a piece of impossible length");
            return NULL;
        }
        if (!memcmp(h, "DSD ", 4)) {
            d->data = at + 12;
            d->bytes = size;
            break;
        }
        if (!memcmp(h, "DST ", 4)) {
            say(err, len, "is compressed (DST), which is not read");
            return NULL;
        }
        if (!memcmp(h, "PROP", 4)) {
            uint8_t p[12 + 4 * MAX_CHANNELS + 2];
            uint64_t in = at + 16;                  /* after "SND " */
            const uint64_t end = at + 12 + size;
            while (in + 12 <= end && fseeko(d->f, (off_t)in, SEEK_SET) == 0 && fread(p, 1, 12, d->f) == 12) {
                const uint64_t n = be(p + 4, 8);
                if (n > end - in - 12) break;
                uint8_t *v = p + 12;
                const size_t want = n < sizeof(p) - 12 ? (size_t)n : sizeof(p) - 12;
                if (fread(v, 1, want, d->f) != want) break;
                if (!memcmp(p, "FS  ", 4) && want >= 4) rate = (uint32_t)be(v, 4);
                if (!memcmp(p, "CMPR", 4) && want >= 4) plain = !memcmp(v, "DSD ", 4);
                if (!memcmp(p, "CHNL", 4) && want >= 2) {
                    channels = (int)be(v, 2);
                    if (channels < 1 || channels > MAX_CHANNELS || want < 2 + 4 * (size_t)channels) {
                        say(err, len, "is a DSDIFF file with channels that cannot be read");
                        return NULL;
                    }
                    for (int c = 0; c < channels; c++) {
                        const uint32_t bit = speaker(v + 2 + 4 * c);
                        if (!bit || (mask & bit)) named = 0;
                        mask |= bit;
                        d->from[c] = c;
                    }
                    /* Ours is the order of the mask; the file names its own. */
                    if (named) {
                        int to = 0;
                        for (uint32_t bit = FL; bit <= BR; bit <<= 1)
                            for (int c = 0; c < channels; c++)
                                if (speaker(v + 2 + 4 * c) == bit) d->from[to++] = c;
                    }
                }
                in += 12 + n + (n & 1);
            }
        }
        at += 12 + size + (size & 1);
    }
    if (!channels || !plain) {
        say(err, len, plain ? "is a DSDIFF file that does not say its channels" : "is compressed, which is not read");
        return NULL;
    }
    if (!rate_of(rate, &info->frame_rate_hz, &info->width)) {
        say(err, len, "has a rate that is not one of DSD64 to DSD2048");
        return NULL;
    }
    d->channels = channels;
    d->bytes /= (uint64_t)channels;
    info->mask = named ? mask : 0;
    info->bit_rate_hz = rate;
    return d;
}

struct dsd_file *dsd_open(const char *path, struct dsd_info *info, char *err, size_t err_len)
{
    FILE *f = arriving_open(path, NULL);
    if (!f) {
        memset(info, 0, sizeof(*info));
        say(err, err_len, "cannot be opened");
        return NULL;
    }
    return dsd_open_stream(f, info, err, err_len);
}

struct dsd_file *dsd_open_stream(FILE *f, struct dsd_info *info, char *err, size_t err_len)
{
    memset(info, 0, sizeof(*info));
    struct dsd_file *d = calloc(1, sizeof(*d));
    if (!d) {
        say(err, err_len, "needs more memory than there is");
        fclose(f);
        return NULL;
    }
    d->f = f;
    uint8_t magic[4];
    if (fseeko(d->f, 0, SEEK_SET) != 0 || fread(magic, 1, 4, d->f) != 4) {
        say(err, err_len, "is too short to be a DSD file");
        dsd_close(d);
        return NULL;
    }
    rewind(d->f);
    struct dsd_file *ok = NULL;
    if (!memcmp(magic, "DSD ", 4)) ok = open_dsf(d, info, err, err_len);
    else if (!memcmp(magic, "FRM8", 4)) ok = open_dff(d, info, err, err_len);
    else say(err, err_len, "is neither a DSF nor a DSDIFF file");
    if (!ok) {
        dsd_close(d);
        return NULL;
    }
    for (int i = 0; i < 256; i++) {
        int r = 0;
        for (int b = 0; b < 8; b++) r |= ((i >> b) & 1) << (7 - b);
        d->turned[i] = (uint8_t)r;
    }
    d->width = info->width;
    d->where = UINT64_MAX;
    info->channels = d->channels;
    info->frames = (d->bytes + (uint64_t)d->width - 1) / (uint64_t)d->width;
    return d;
}

/* The next `n` bytes of every channel, to out[byte x channels + ours]; all of
 * them are there. Returns 0, or -1 on a read error. */
static int some(struct dsd_file *d, uint8_t *out, size_t n)
{
    const size_t ch = (size_t)d->channels;
    if (!d->dsf) {
        const uint64_t here = d->data + d->at * ch;
        if (d->where != here && fseeko(d->f, (off_t)here, SEEK_SET) != 0) return -1;
        d->where = UINT64_MAX;
        uint8_t in[MAX_CHANNELS * 256];
        for (size_t done = 0; done < n;) {
            const size_t now = n - done < 256 ? n - done : 256;
            if (fread(in, ch, now, d->f) != now) return -1;
            for (size_t i = 0; i < now; i++)
                for (size_t c = 0; c < ch; c++) out[(done + i) * ch + c] = in[i * ch + (size_t)d->from[c]];
            done += now;
        }
        d->at += n;
        d->where = here + n * ch;
        return 0;
    }
    for (size_t done = 0; done < n;) {
        const uint64_t first = d->at - d->at % d->block;
        if (d->held_at != first) {
            const size_t all = (size_t)d->block * ch;
            if (fseeko(d->f, (off_t)(d->data + first * ch), SEEK_SET) != 0) return -1;
            const size_t got = fread(d->held, 1, all, d->f);
            /* The last block of a file may be cut short where its sound ends. */
            if (got < all) {
                if (ferror(d->f)) return -1;
                memset(d->held + got, 0, all - got);
            }
            d->held_at = first;
        }
        const size_t in = (size_t)(d->at - first);
        const size_t now = n - done < d->block - in ? n - done : d->block - in;
        for (size_t c = 0; c < ch; c++) {
            const uint8_t *from = d->held + (size_t)d->from[c] * d->block + in;
            for (size_t i = 0; i < now; i++)
                out[(done + i) * ch + c] = d->reverse ? d->turned[from[i]] : from[i];
        }
        done += now;
        d->at += now;
    }
    return 0;
}

long dsd_read(struct dsd_file *d, uint8_t *out, long frames)
{
    const size_t ch = (size_t)d->channels, w = (size_t)d->width;
    uint8_t by_byte[MAX_CHANNELS * 1024];
    long done = 0;
    while (done < frames && d->at < d->bytes) {
        const uint64_t left = d->bytes - d->at;
        size_t want = (size_t)(frames - done) < 1024 / w ? (size_t)(frames - done) : 1024 / w;
        size_t n = want * w;
        if (left < n) {
            /* The file ends within a frame: silence for the rest of it. */
            n = (size_t)left;
            want = (n + w - 1) / w;
            memset(by_byte, DSD_SILENCE, want * w * ch);
        }
        if (some(d, by_byte, n) < 0) return -1;
        for (size_t f = 0; f < want; f++)
            for (size_t c = 0; c < ch; c++)
                for (size_t i = 0; i < w; i++) out[(f * ch + c) * w + i] = by_byte[(f * w + i) * ch + c];
        out += want * w * ch;
        done += (long)want;
    }
    return done;
}

int dsd_skip(struct dsd_file *d, uint64_t frames)
{
    const uint64_t left = d->bytes - d->at;
    const uint64_t bytes = frames > left / (uint64_t)d->width ? left : frames * (uint64_t)d->width;
    d->at += bytes;
    return 0;
}

void dsd_close(struct dsd_file *d)
{
    if (!d) return;
    if (d->f) fclose(d->f);
    free(d->held);
    free(d);
}
