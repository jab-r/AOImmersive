/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "audio_file.h"

#include "arriving.h"
#include "dsd_file.h"
#include "m4a.h"

#include <FLAC/metadata.h>
#include <FLAC/stream_decoder.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DSD_CHANNELS 16         /* as many as dsd_file.c reads */
#define DOP_HELD     128        /* DoP frames made at a time: 256 bytes of each channel */

struct audio_file {
    struct audio_info info;
    FILE    *fp;                   /* as arriving_open() gives it: it may wait for bytes still to come */
    volatile int give_up;          /* audio_give_up(): such a wait is to end */
    /* WAV, W64 and AIFF */
    uint64_t left;                 /* frames not read yet */
    int      bytes;                /* per sample */
    int      big;                  /* most significant byte first */
    /* FLAC and Apple Lossless: one of these */
    FLAC__StreamDecoder *dec;
    struct m4a *m4a;
    const uint8_t *block;          /* the decoded block, as L24 */
    uint8_t *flac_block;
    size_t   flac_cap;
    long     block_frames, block_pos;
    uint64_t block_at;             /* FLAC: the file's frame that the block begins with */
    uint64_t next_at;              /* FLAC: the frame after the last one read */
    int      failed;
    int      have_info;
    /* DSF and DSDIFF: the file's DSD, as DoP */
    struct dsd_file *dsd;
    int      dsd_width;            /* bytes of a channel in one of the file's frames */
    uint64_t dsd_at;               /* DoP frames given out or left out so far */
    long     dop_frames, dop_pos;  /* of `dop` */
    uint8_t  dop[DOP_HELD * DSD_CHANNELS * 3];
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

static long read_pcm(struct audio_file *f, uint8_t *out, long frames)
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
        const uint8_t hi = f->big ? s[0] : s[b - 1], mid = f->big ? s[1] : s[b - 2];
        const uint8_t lo = b == 2 ? 0 : f->big ? s[2] : s[0];
        out[i * 3 + 0] = hi;
        out[i * 3 + 1] = mid;
        out[i * 3 + 2] = lo;
    }
    f->left -= (uint64_t)frames;
    return frames;
}

/* ---- AIFF ------------------------------------------------------------- */

static uint64_t be(const uint8_t *p, int n)
{
    uint64_t v = 0;
    while (n--) v = v << 8 | *p++;
    return v;
}

static int parse_comm(struct audio_file *f, const uint8_t *c, size_t len, int aifc,
                      uint64_t *frames, char *err, size_t err_len)
{
    f->info.channels = (int)be(c, 2);
    *frames = be(c + 2, 4);
    f->info.bits = (int)be(c + 6, 2);
    /* The rate is an 80-bit float: exponent, then 64 bits from 1.0 down. */
    const int exp = (int)be(c + 8, 2) - 16383;
    const uint64_t frac = be(c + 10, 8);
    f->info.rate_hz = exp >= 0 && exp < 31 ? (int)(frac >> (63 - exp)) : 0;
    f->big = 1;
    if (aifc) {
        if (len < 22) f->info.bits = 0;
        else if (memcmp(c + 18, "sowt", 4) == 0) f->big = 0;
        else if (memcmp(c + 18, "NONE", 4) != 0 && memcmp(c + 18, "twos", 4) != 0
                 && memcmp(c + 18, "in24", 4) != 0) f->info.bits = 0;
    }
    /* Fewer bits sit at the top of whole bytes, with zeros below. */
    if (f->info.bits < 16 || f->info.bits > 24) {
        snprintf(err, err_len, "only 16-bit to 24-bit PCM is supported");
        return -1;
    }
    if (f->info.channels < 1 || f->info.rate_hz < 1) {
        snprintf(err, err_len, "bad format chunk");
        return -1;
    }
    f->bytes = (f->info.bits + 7) / 8;
    /* AIFF defines these; with more channels the order is not certain. */
    static const uint32_t mask[4] = { 0, 0x4, 0x3, 0x7 };
    f->info.mask = f->info.channels <= 3 ? mask[f->info.channels] : 0;
    return 0;
}

/* Leaves the file at the first sample. The format may come after the audio. */
static int open_aiff(struct audio_file *f, int aifc, char *err, size_t err_len)
{
    uint64_t pos = 12, start = 0, bytes = 0, frames = 0;
    uint8_t c[32];

    if (fseeko(f->fp, 0, SEEK_END) != 0) goto io;
    const uint64_t size = (uint64_t)ftello(f->fp);

    while (pos + 8 <= size && (start == 0 || f->bytes == 0)) {
        if (fseeko(f->fp, (off_t)pos, SEEK_SET) != 0 || fread(c, 8, 1, f->fp) != 1) goto io;
        uint64_t len = be(c + 4, 4);
        const uint64_t avail = size - pos - 8;
        if (memcmp(c, "COMM", 4) == 0 && len >= 18 && len <= avail) {
            const size_t n = len < sizeof(c) ? (size_t)len : sizeof(c);
            if (fread(c, n, 1, f->fp) != 1) goto io;
            if (parse_comm(f, c, n, aifc, &frames, err, err_len) != 0) return -1;
        } else if (memcmp(c, "SSND", 4) == 0 && len >= 8 && avail >= 8) {
            if (fread(c, 8, 1, f->fp) != 1) goto io;
            const uint64_t skip = 8 + be(c, 4);
            if (len > avail) len = avail;     /* cut-off file */
            if (skip >= len) break;
            start = pos + 8 + skip;
            bytes = len - skip;
        }
        pos += 8 + len + (len & 1);
    }
    if (start != 0 && f->bytes != 0) {
        f->left = bytes / (uint64_t)(f->info.channels * f->bytes);
        if (f->left > frames) f->left = frames;
        f->info.frames = f->left;
        if (f->left != 0) {
            if (fseeko(f->fp, (off_t)start, SEEK_SET) != 0) goto io;
            return 0;
        }
    }
    snprintf(err, err_len, "no usable audio data");
    return -1;
io:
    snprintf(err, err_len, "read error: %s", errno ? strerror(errno) : "cut off");
    return -1;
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
    if (need > f->flac_cap) {
        uint8_t *p = realloc(f->flac_block, need);
        if (!p) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        f->flac_block = p;
        f->flac_cap = need;
    }
    const int shift = 24 - f->info.bits;
    uint8_t *o = f->flac_block;
    f->block = o;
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
    f->block_at = fr->header.number_type == FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER
        ? fr->header.number.sample_number : (uint64_t)fr->header.number.frame_number * (uint64_t)n;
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

/* The decoder reads through the FILE that is open, as it would through one of
 * its own, so that a file which still arrives is waited for (arriving.h). */
static FLAC__StreamDecoderReadStatus flac_read(const FLAC__StreamDecoder *d, FLAC__byte buf[], size_t *bytes,
                                               void *user)
{
    struct audio_file *f = user;
    (void)d;
    if (*bytes == 0) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    *bytes = fread(buf, 1, *bytes, f->fp);
    if (ferror(f->fp)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    return *bytes == 0 ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM : FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderSeekStatus flac_seek(const FLAC__StreamDecoder *d, FLAC__uint64 to, void *user)
{
    struct audio_file *f = user;
    (void)d;
    return fseeko(f->fp, (off_t)to, SEEK_SET) == 0 ? FLAC__STREAM_DECODER_SEEK_STATUS_OK
                                                   : FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
}

static FLAC__StreamDecoderTellStatus flac_tell(const FLAC__StreamDecoder *d, FLAC__uint64 *at, void *user)
{
    struct audio_file *f = user;
    const off_t here = ftello(f->fp);
    (void)d;
    if (here < 0) return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
    *at = (FLAC__uint64)here;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

/* Asked when the decoder looks for a place in the file, not when it plays. */
static FLAC__StreamDecoderLengthStatus flac_length(const FLAC__StreamDecoder *d, FLAC__uint64 *length, void *user)
{
    struct audio_file *f = user;
    const off_t here = ftello(f->fp);
    (void)d;
    if (here < 0 || fseeko(f->fp, 0, SEEK_END) != 0) return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    const off_t end = ftello(f->fp);
    if (end < 0 || fseeko(f->fp, here, SEEK_SET) != 0) return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    *length = (FLAC__uint64)end;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool flac_eof(const FLAC__StreamDecoder *d, void *user)
{
    (void)d;
    return feof(((struct audio_file *)user)->fp) ? true : false;
}

/* Channel order the FLAC format defines when no mask is given. */
static uint32_t flac_default_mask(int channels)
{
    static const uint32_t m[9] = { 0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F };
    return channels <= 8 ? m[channels] : 0;
}

/* The file is open, at any place. */
static int open_flac(struct audio_file *f, char *err, size_t err_len)
{
    f->dec = FLAC__stream_decoder_new();
    if (!f->dec) {
        snprintf(err, err_len, "out of memory");
        return -1;
    }
    FLAC__stream_decoder_set_metadata_respond(f->dec, FLAC__METADATA_TYPE_VORBIS_COMMENT);
    if (fseeko(f->fp, 0, SEEK_SET) != 0
        || FLAC__stream_decoder_init_stream(f->dec, flac_read, flac_seek, flac_tell, flac_length, flac_eof,
                                            flac_write, flac_meta, flac_error, f)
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

/* ---- common ----------------------------------------------------------- */

/* Decode the next block, which may turn out empty. 0 at the end, -1 on error. */
static int next_block(struct audio_file *f)
{
    if (f->m4a) {
        const long n = m4a_next(f->m4a, &f->block);
        if (n <= 0) return (int)n;
        f->block_frames = n;
        return 1;
    }
    if (FLAC__stream_decoder_get_state(f->dec) == FLAC__STREAM_DECODER_END_OF_STREAM) return 0;
    return FLAC__stream_decoder_process_single(f->dec) && !f->failed ? 1 : -1;
}

static long read_blocks(struct audio_file *f, uint8_t *out, long frames)
{
    const size_t row = (size_t)f->info.channels * 3;
    long done = 0;
    while (done < frames) {
        if (f->block_pos == f->block_frames) {
            f->block_pos = f->block_frames = 0;
            const int rc = next_block(f);
            if (rc < 0) return -1;
            if (rc == 0) break;
            continue;
        }
        long n = f->block_frames - f->block_pos;
        if (n > frames - done) n = frames - done;
        memcpy(out + (size_t)done * row, f->block + (size_t)f->block_pos * row, (size_t)n * row);
        f->block_pos += n;
        done += n;
    }
    f->next_at += (uint64_t)done;
    return done;
}

static int skip_pcm(struct audio_file *f, uint64_t frames)
{
    if (frames > f->left) frames = f->left;
    const uint64_t row = (uint64_t)f->info.channels * (uint64_t)f->bytes;
    /* In steps that fit a long, which fseek takes, whatever its size. */
    for (uint64_t left = frames * row; left > 0; ) {
        const long step = left > (1u << 30) ? (long)(1u << 30) : (long)left;
        if (fseek(f->fp, step, SEEK_CUR) != 0) return -1;
        left -= (uint64_t)step;
    }
    f->left -= frames;
    return 0;
}

static int skip_flac(struct audio_file *f, uint64_t frames)
{
    const uint64_t to = f->next_at + frames;
    /* Within the block that is there, nothing has to be looked for. */
    if (f->block_frames > 0 && to >= f->block_at && to < f->block_at + (uint64_t)f->block_frames) {
        f->block_pos = (long)(to - f->block_at);
        f->next_at = to;
        return 0;
    }
    if (f->info.frames != 0 && to >= f->info.frames) {
        /* The end: let the decoder find it, which costs no decoding to speak of. */
        f->block_pos = f->block_frames = 0;
        if (!FLAC__stream_decoder_seek_absolute(f->dec, f->info.frames - 1)) return -1;
        f->block_pos = f->block_frames;
        f->next_at = f->info.frames;
        return f->failed ? -1 : 0;
    }
    f->block_pos = f->block_frames = 0;
    if (!FLAC__stream_decoder_seek_absolute(f->dec, to) || f->failed) return -1;
    if (f->block_frames == 0 || to < f->block_at || to >= f->block_at + (uint64_t)f->block_frames) return -1;
    f->block_pos = (long)(to - f->block_at);
    f->next_at = to;
    return 0;
}

/* DSD as DoP: two of a channel's bytes under a marker, the older first. The
 * marker goes by the frame's count in the file, 0x05 for the first, so what is
 * read is the same whether it was skipped to or read to. Returns the frames
 * that are now held, 0 at the end, -1 on a read error. */
static long next_dop(struct audio_file *f)
{
    const int ch = f->info.channels, w = f->dsd_width;
    uint8_t in[2 * DOP_HELD * DSD_CHANNELS];
    long n = dsd_read(f->dsd, in, 2 * DOP_HELD / w);
    if (n <= 0) return n;
    if (w == 1 && (n & 1)) {            /* the file ends on an odd byte */
        memset(in + (size_t)n * (size_t)ch, DSD_SILENCE, (size_t)ch);
        n++;
    }
    const long frames = n * w / 2;
    uint8_t *out = f->dop;
    for (long i = 0; i < frames; i++) {
        const uint8_t marker = (f->dsd_at + (uint64_t)i) & 1 ? 0xFA : 0x05;
        for (int c = 0; c < ch; c++) {
            /* A frame of the file has all the bytes of one channel, then the next. */
            const uint8_t *b = w == 1 ? in + (size_t)(2 * i) * (size_t)ch + c
                                      : in + ((size_t)(2 * i / w) * (size_t)ch + (size_t)c) * (size_t)w + (size_t)(2 * i % w);
            *out++ = marker;
            *out++ = b[0];
            *out++ = w == 1 ? b[ch] : b[1];
        }
    }
    f->dop_frames = frames;
    f->dop_pos = 0;
    return frames;
}

static long read_dsd(struct audio_file *f, uint8_t *out, long frames)
{
    const size_t row = (size_t)f->info.channels * 3;
    long done = 0;
    while (done < frames) {
        if (f->dop_pos == f->dop_frames) {
            const long rc = next_dop(f);
            if (rc < 0) return -1;
            if (rc == 0) break;
        }
        long n = f->dop_frames - f->dop_pos;
        if (n > frames - done) n = frames - done;
        if (out) memcpy(out + (size_t)done * row, f->dop + (size_t)f->dop_pos * row, (size_t)n * row);
        f->dop_pos += n;
        f->dsd_at += (uint64_t)n;
        done += n;
    }
    return done;
}

/* Whole frames of the file are left out without reading them. */
static int skip_dsd(struct audio_file *f, uint64_t frames)
{
    const uint64_t held = (uint64_t)(f->dop_frames - f->dop_pos);
    if (frames <= held) return read_dsd(f, NULL, (long)frames) < 0 ? -1 : 0;
    frames -= held;
    f->dsd_at += held;
    f->dop_pos = f->dop_frames = 0;
    const uint64_t per = f->dsd_width == 1 ? 1 : (uint64_t)f->dsd_width / 2;     /* DoP frames in `whole` of the file's */
    const uint64_t whole = f->dsd_width == 1 ? 2 : 1;
    const uint64_t n = frames / per;
    if (dsd_skip(f->dsd, n * whole) != 0) return -1;
    f->dsd_at += n * per;
    return read_dsd(f, NULL, (long)(frames - n * per)) < 0 ? -1 : 0;
}

int audio_skip(struct audio_file *f, uint64_t frames)
{
    if (frames == 0) return 0;
    if (f->dsd) return skip_dsd(f, frames);
    if (f->dec) return skip_flac(f, frames);
    if (!f->m4a) return skip_pcm(f, frames);
    while (frames > 0) {
        if (f->block_pos == f->block_frames) {
            f->block_pos = f->block_frames = 0;
            const int rc = next_block(f);
            if (rc < 0) return -1;
            if (rc == 0) break;
            continue;
        }
        uint64_t n = (uint64_t)(f->block_frames - f->block_pos);
        if (n > frames) n = frames;
        f->block_pos += (long)n;
        frames -= n;
    }
    return 0;
}

struct audio_file *audio_open(const char *path, struct audio_info *info,
                              char *err, size_t err_len)
{
    static const uint8_t w64_riff[16] = { 'r', 'i', 'f', 'f', 0x2E, 0x91, 0xCF, 0x11,
                                          0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00 };
    struct audio_file *f = calloc(1, sizeof(*f));
    uint8_t h[40];
    if (!f) return NULL;
    f->fp = arriving_open(path, &f->give_up);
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
    } else if (got >= 12 && memcmp(h, "FORM", 4) == 0
               && (memcmp(h + 8, "AIFF", 4) == 0 || memcmp(h + 8, "AIFC", 4) == 0)) {
        rc = open_aiff(f, h[11] == 'C', err, err_len);
    } else if (got >= 12 && memcmp(h + 4, "ftyp", 4) == 0) {
        f->m4a = m4a_open(f->fp, &f->info, err, err_len);
        rc = f->m4a ? 0 : -1;
    } else if (got >= 4 && (memcmp(h, "fLaC", 4) == 0 || memcmp(h, "ID3", 3) == 0)) {
        rc = open_flac(f, err, err_len);
    } else if (got >= 4 && (memcmp(h, "DSD ", 4) == 0 || memcmp(h, "FRM8", 4) == 0)) {
        struct dsd_info d;
        FILE *fp = f->fp;
        f->fp = NULL;               /* the DSD reader's from here on */
        f->dsd = dsd_open_stream(fp, &d, err, err_len);
        rc = f->dsd ? 0 : -1;
        if (f->dsd) {
            f->dsd_width = d.width;
            f->info.rate_hz = (int)(d.bit_rate_hz / 16);
            f->info.channels = d.channels;
            f->info.bits = 24;
            f->info.mask = d.mask;
            f->info.frames = (d.frames * (uint64_t)d.width + 1) / 2;
            f->info.dsd = 1;
        }
    } else {
        snprintf(err, err_len, "not a WAV, W64, AIFF, FLAC, M4A, DSF or DSDIFF file");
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
    if (f->dsd) return read_dsd(f, out, frames);
    return f->dec || f->m4a ? read_blocks(f, out, frames) : read_pcm(f, out, frames);
}

uint64_t audio_damaged(const struct audio_file *f)
{
    return f->m4a ? m4a_damaged(f->m4a) : 0;
}

void audio_give_up(struct audio_file *f)
{
    f->give_up = 1;
}

void audio_close(struct audio_file *f)
{
    if (!f) return;
    if (f->dec) FLAC__stream_decoder_delete(f->dec);     /* before the file that it reads */
    if (f->fp) fclose(f->fp);
    m4a_close(f->m4a);
    dsd_close(f->dsd);
    free(f->flac_block);
    free(f);
}
