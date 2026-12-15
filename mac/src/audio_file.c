/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "audio_file.h"

#include <FLAC/metadata.h>
#include <FLAC/stream_decoder.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct audio_file {
    struct audio_info info;
    /* WAV and W64 */
    FILE    *fp;
    uint64_t left;                 /* frames not read yet */
    int      bytes;                /* per sample */
    /* FLAC */
    FLAC__StreamDecoder *dec;
    uint8_t *block;                /* the decoded block, as L24 */
    size_t   block_cap;
    long     block_frames, block_pos;
    int      failed;
    int      have_info;
};

static uint64_t le(const uint8_t *p, int n)
{
    uint64_t v = 0;
    while (n--) v = v << 8 | p[n];
    return v;
}

/* ---- WAV and W64 ------------------------------------------------------ */

static int parse_fmt(struct audio_file *f, const uint8_t *c, size_t len,
                     char *err, size_t err_len)
{
    int tag = (int)le(c, 2);
    const int bits = (int)le(c + 14, 2);
    f->info.channels = (int)le(c + 2, 2);
    f->info.rate_hz = (int)le(c + 4, 4);
    f->info.bits = bits;
    f->bytes = bits / 8;
    if (tag == 0xFFFE && len >= 40) {
        if (le(c + 18, 2) != (uint64_t)bits) tag = -1;   /* padded samples */
        else tag = (int)le(c + 24, 2);
        f->info.mask = (uint32_t)le(c + 20, 4);
    }
    if (tag != 1 || (bits != 16 && bits != 24)) {
        snprintf(err, err_len, "only 16-bit and 24-bit PCM is supported");
        return -1;
    }
    if (f->info.channels < 1 || f->info.rate_hz < 1
        || (int)le(c + 12, 2) != f->info.channels * f->bytes) {
        snprintf(err, err_len, "bad format chunk");
        return -1;
    }
    return 0;
}

/* Leaves the file at the first sample. W64 is WAV with 16-byte chunk names,
 * 64-bit sizes that include the chunk header, and 8-byte alignment. */
static int open_wav(struct audio_file *f, int w64, char *err, size_t err_len)
{
    const size_t name = w64 ? 16 : 4, head = w64 ? 24 : 8;
    const uint64_t align = w64 ? 8 : 2;
    uint64_t pos = w64 ? 40 : 12;
    uint8_t c[64];

    if (fseeko(f->fp, 0, SEEK_END) != 0) goto io;
    const uint64_t size = (uint64_t)ftello(f->fp);

    while (pos + head <= size) {
        if (fseeko(f->fp, (off_t)pos, SEEK_SET) != 0 || fread(c, head, 1, f->fp) != 1) goto io;
        uint64_t len = le(c + name, w64 ? 8 : 4);
        if (w64) {
            if (len < head) break;
            len -= head;
        }
        const uint64_t avail = size - pos - head;
        if (memcmp(c, "fmt ", 4) == 0 && len >= 16 && len <= avail) {
            const size_t n = len < sizeof(c) ? (size_t)len : sizeof(c);
            if (fread(c, n, 1, f->fp) != 1) goto io;
            if (parse_fmt(f, c, n, err, err_len) != 0) return -1;
        } else if (memcmp(c, "data", 4) == 0) {
            if (f->bytes == 0) break;
            if (len > avail) len = avail;     /* cut-off file */
            f->left = len / (uint64_t)(f->info.channels * f->bytes);
            f->info.frames = f->left;
            if (f->left == 0) break;
            return 0;
        }
        if (len > avail) break;
        pos += (head + len + align - 1) / align * align;
    }
    snprintf(err, err_len, "no usable audio data");
    return -1;
io:
    snprintf(err, err_len, "read error: %s", errno ? strerror(errno) : "cut off");
    return -1;
}

static long read_wav(struct audio_file *f, uint8_t *out, long frames)
{
    if ((uint64_t)frames > f->left) frames = (long)f->left;
    if (frames == 0) return 0;
    const size_t n = (size_t)frames * (size_t)f->info.channels;
    const size_t b = (size_t)f->bytes;
    /* Read into the end of the buffer, then expand or reorder forwards. */
    uint8_t *in = out + n * (3 - b);
    if (fread(in, b, n, f->fp) != n) return -1;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *s = in + i * b;
        const uint8_t hi = s[b - 1], mid = s[b - 2], lo = b == 3 ? s[0] : 0;
        out[i * 3 + 0] = hi;
        out[i * 3 + 1] = mid;
        out[i * 3 + 2] = lo;
    }
    f->left -= (uint64_t)frames;
    return frames;
}

/* ---- FLAC ------------------------------------------------------------- */

static FLAC__StreamDecoderWriteStatus flac_write(const FLAC__StreamDecoder *d,
                                                 const FLAC__Frame *fr,
                                                 const FLAC__int32 *const buf[],
                                                 void *user)
{
    struct audio_file *f = user;
    const int ch = (int)fr->header.channels;
    const long n = (long)fr->header.blocksize;
    const size_t need = (size_t)n * (size_t)ch * 3;
    (void)d;
    if (ch != f->info.channels || (int)fr->header.bits_per_sample != f->info.bits
        || (int)fr->header.sample_rate != f->info.rate_hz)
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    if (need > f->block_cap) {
        uint8_t *p = realloc(f->block, need);
        if (!p) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        f->block = p;
        f->block_cap = need;
    }
    const int shift = 24 - f->info.bits;
    uint8_t *o = f->block;
    for (long i = 0; i < n; i++) {
        for (int c = 0; c < ch; c++) {
            const uint32_t v = (uint32_t)buf[c][i] << shift;
            *o++ = (uint8_t)(v >> 16);
            *o++ = (uint8_t)(v >> 8);
            *o++ = (uint8_t)v;
        }
    }
    f->block_frames = n;
    f->block_pos = 0;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void flac_meta(const FLAC__StreamDecoder *d, const FLAC__StreamMetadata *m, void *user)
{
    struct audio_file *f = user;
    (void)d;
    if (m->type == FLAC__METADATA_TYPE_STREAMINFO) {
        f->info.rate_hz = (int)m->data.stream_info.sample_rate;
        f->info.channels = (int)m->data.stream_info.channels;
        f->info.bits = (int)m->data.stream_info.bits_per_sample;
        f->info.frames = m->data.stream_info.total_samples;
        f->have_info = 1;
    } else if (m->type == FLAC__METADATA_TYPE_VORBIS_COMMENT) {
        const int i = FLAC__metadata_object_vorbiscomment_find_entry_from(
            m, 0, "WAVEFORMATEXTENSIBLE_CHANNEL_MASK");
        if (i >= 0) {
            const FLAC__StreamMetadata_VorbisComment_Entry *e = &m->data.vorbis_comment.comments[i];
            const char *eq = memchr(e->entry, '=', e->length);
            if (eq) f->info.mask = (uint32_t)strtoul(eq + 1, NULL, 0);
        }
    }
}

static void flac_error(const FLAC__StreamDecoder *d, FLAC__StreamDecoderErrorStatus s, void *user)
{
    (void)d;
    (void)s;
    ((struct audio_file *)user)->failed = 1;
}

/* Channel order the FLAC format defines when no mask is given. */
static uint32_t flac_default_mask(int channels)
{
    static const uint32_t m[9] = { 0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F };
    return channels <= 8 ? m[channels] : 0;
}

static int open_flac(struct audio_file *f, const char *path, char *err, size_t err_len)
{
    f->dec = FLAC__stream_decoder_new();
    if (!f->dec) {
        snprintf(err, err_len, "out of memory");
        return -1;
    }
    FLAC__stream_decoder_set_metadata_respond(f->dec, FLAC__METADATA_TYPE_VORBIS_COMMENT);
    if (FLAC__stream_decoder_init_file(f->dec, path, flac_write, flac_meta, flac_error, f)
            != FLAC__STREAM_DECODER_INIT_STATUS_OK
        || !FLAC__stream_decoder_process_until_end_of_metadata(f->dec) || !f->have_info) {
        snprintf(err, err_len, "not a usable FLAC file");
        return -1;
    }
    if (f->info.bits > 24) {
        snprintf(err, err_len, "FLAC files of more than 24 bits are not supported");
        return -1;
    }
    if (f->info.mask == 0) f->info.mask = flac_default_mask(f->info.channels);
    f->failed = 0;
    return 0;
}

static long read_flac(struct audio_file *f, uint8_t *out, long frames)
{
    const size_t row = (size_t)f->info.channels * 3;
    long done = 0;
    while (done < frames) {
        if (f->block_pos == f->block_frames) {
            f->block_pos = f->block_frames = 0;
            if (FLAC__stream_decoder_get_state(f->dec) == FLAC__STREAM_DECODER_END_OF_STREAM) break;
            if (!FLAC__stream_decoder_process_single(f->dec) || f->failed) return -1;
            continue;
        }
        long n = f->block_frames - f->block_pos;
        if (n > frames - done) n = frames - done;
        memcpy(out + (size_t)done * row, f->block + (size_t)f->block_pos * row, (size_t)n * row);
        f->block_pos += n;
        done += n;
    }
    return done;
}

/* ---- common ----------------------------------------------------------- */

struct audio_file *audio_open(const char *path, struct audio_info *info,
                              char *err, size_t err_len)
{
    static const uint8_t w64_riff[16] = { 'r', 'i', 'f', 'f', 0x2E, 0x91, 0xCF, 0x11,
                                          0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00 };
    struct audio_file *f = calloc(1, sizeof(*f));
    uint8_t h[40];
    if (!f) return NULL;
    f->fp = fopen(path, "rb");
    if (!f->fp) {
        snprintf(err, err_len, "%s", strerror(errno));
        goto fail;
    }
    memset(h, 0, sizeof(h));
    errno = 0;
    const size_t got = fread(h, 1, sizeof(h), f->fp);
    int rc;
    if (got >= 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0) {
        rc = open_wav(f, 0, err, err_len);
    } else if (got == sizeof(h) && memcmp(h, w64_riff, 16) == 0 && memcmp(h + 24, "wave", 4) == 0) {
        rc = open_wav(f, 1, err, err_len);
    } else if (got >= 4 && (memcmp(h, "fLaC", 4) == 0 || memcmp(h, "ID3", 3) == 0)) {
        fclose(f->fp);
        f->fp = NULL;
        rc = open_flac(f, path, err, err_len);
    } else {
        snprintf(err, err_len, "not a WAV, W64 or FLAC file");
        rc = -1;
    }
    if (rc != 0) goto fail;
    *info = f->info;
    return f;
fail:
    audio_close(f);
    return NULL;
}

long audio_read(struct audio_file *f, uint8_t *out, long frames)
{
    return f->dec ? read_flac(f, out, frames) : read_wav(f, out, frames);
}

void audio_close(struct audio_file *f)
{
    if (!f) return;
    if (f->fp) fclose(f->fp);
    if (f->dec) FLAC__stream_decoder_delete(f->dec);
    free(f->block);
    free(f);
}
