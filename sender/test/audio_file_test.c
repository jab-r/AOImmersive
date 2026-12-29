/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* audio-file-test [FOLDER]: every sample of a WAV, W64, AIFF, FLAC or M4A file
 * must come out as the same value in big-endian L24, and unsupported files must
 * be refused. FOLDER has the alac-*.m4a files, which ffmpeg compressed.
 *
 * The same of a file that another thread still writes (arriving.h): it must
 * come out whole however slowly it arrives, and a file that stops arriving
 * must end the reading, not hold it. */

#include "arriving.h"
#include "arriving_writer.h"
#include "audio_file.h"

#include <FLAC/metadata.h>
#include <FLAC/stream_encoder.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAMES 70000

static int fails;

static void le(FILE *f, uint64_t v, int n)
{
    while (n--) { fputc((int)(v & 0xFF), f); v >>= 8; }
}

static uint32_t sample(int ch, uint32_t i, int bits)
{
    /* Walks through every 16-bit code, and the 24-bit extremes. */
    if (i == 0) return 1u << (bits - 1);
    return bits == 24 ? (i * 239u + (uint32_t)ch * 65537u) & 0xFFFFFFu
                      : (i + (uint32_t)ch * 257u) & ((1u << bits) - 1u);
}

/* W64 chunk names are the WAV name plus a fixed tail. */
static void chunk(FILE *f, int w64, const char *name, uint64_t len)
{
    static const uint8_t tail[12] = { 0xF3, 0xAC, 0xD3, 0x11, 0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A };
    fwrite(name, 1, 4, f);
    if (w64) fwrite(tail, 1, 12, f);
    le(f, w64 ? len + 24 : len, w64 ? 8 : 4);
}

static void make_wav(const char *path, int w64, int tag, int ch, int bits, uint32_t mask, int odd_chunk)
{
    static const uint8_t riff[12] = { 0x2E, 0x91, 0xCF, 0x11, 0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0, 0 };
    const uint32_t row = (uint32_t)(ch * bits / 8);
    FILE *f = fopen(path, "wb");
    if (!f) exit(1);
    if (w64) {
        fwrite("riff", 1, 4, f); fwrite(riff, 1, 12, f); le(f, 0, 8);
        fwrite("wave", 1, 4, f); fwrite("\xF3\xAC\xD3\x11\x8C\xD1\x00\xC0\x4F\x8E\xDB\x8A", 1, 12, f);
    } else {
        fwrite("RIFF", 1, 4, f); le(f, 0, 4); fwrite("WAVE", 1, 4, f);
    }
    if (odd_chunk) { chunk(f, w64, "junk", 3); fwrite("abc\0\0\0\0\0", 1, w64 ? 8 : 4, f); }
    chunk(f, w64, "fmt ", mask ? 40 : 16);
    le(f, mask ? 0xFFFE : (uint32_t)tag, 2); le(f, (uint32_t)ch, 2); le(f, 96000, 4);
    le(f, 96000u * row, 4); le(f, row, 2); le(f, (uint32_t)bits, 2);
    if (mask) {
        le(f, 22, 2); le(f, (uint32_t)bits, 2); le(f, mask, 4); le(f, (uint32_t)tag, 2);
        fwrite("\0\0\0\0\x10\0\x80\0\0\xAA\0\x38\x9B\x71", 1, 14, f);
    }
    chunk(f, w64, "data", (uint64_t)FRAMES * row);
    for (uint32_t i = 0; i < FRAMES; i++)
        for (int c = 0; c < ch; c++) le(f, sample(c, i, bits), bits / 8);
    fclose(f);
}

static void be(FILE *f, uint64_t v, int n)
{
    while (n--) fputc((int)(v >> (n * 8) & 0xFF), f);
}

/* `codec` is NULL for plain AIFF. The audio may come before the format. */
static void make_aiff(const char *path, const char *codec, int ch, int bits, int audio_first)
{
    const int b = (bits + 7) / 8, little = codec && strcmp(codec, "sowt") == 0;
    FILE *f = fopen(path, "wb");
    if (!f) exit(1);
    fwrite("FORM\0\0\0\0AIF", 1, 11, f); fputc(codec ? 'C' : 'F', f);
    fwrite("NAME\0\0\0\3abc\0", 1, 12, f);
    for (int part = 0; part < 2; part++) {
        if (part != audio_first) {
            fwrite("SSND", 1, 4, f); be(f, 8 + 6 + (uint64_t)FRAMES * (uint64_t)(ch * b), 4);
            be(f, 6, 4); be(f, 0, 4); be(f, 0, 6);
            for (uint32_t i = 0; i < FRAMES; i++)
                for (int c = 0; c < ch; c++) {
                    const uint32_t v = sample(c, i, bits) << (b * 8 - bits);
                    if (little) le(f, v, b); else be(f, v, b);
                }
            if (FRAMES * ch * b % 2) fputc(0, f);
        } else {
            fwrite("COMM", 1, 4, f); be(f, codec ? 24 : 18, 4);
            be(f, (uint64_t)ch, 2); be(f, FRAMES, 4); be(f, (uint64_t)bits, 2);
            be(f, 16383 + 16, 2); be(f, (uint64_t)96000 << (63 - 16), 8);
            if (codec) { fwrite(codec, 1, 4, f); be(f, 0, 2); }
        }
    }
    fclose(f);
}

/* ---- M4A, with uncompressed packets ---- */

static uint8_t box[2000000];
static size_t box_len;

static void put(uint64_t v, int n)
{
    while (n--) box[box_len++] = (uint8_t)(v >> (n * 8));
}
static size_t begin(const char *name)
{
    put(0, 4);
    memcpy(box + box_len, name, 4);
    box_len += 4;
    return box_len - 8;
}
static void end(size_t at)
{
    const size_t keep = box_len;
    const size_t len = box_len - at;
    box_len = at;
    put(len, 4);
    box_len = keep;
}

static int bit_n;

static void put_bits(uint32_t v, int n)
{
    while (n--) {
        if (bit_n == 0) box[box_len++] = 0;
        box[box_len - 1] |= (uint8_t)((v >> n & 1u) << (7 - bit_n));
        bit_n = (bit_n + 1) % 8;
    }
}

enum { M4A_GOOD, M4A_AAC, M4A_LONG_PACKET, M4A_SHORT_FILE };
#define PACKET 4096

/* Apple Lossless order: the centre first, the LFE last. */
static void make_m4a(const char *path, int ch, int bits, int how)
{
    static const int wav_place[9][8] = {
        { 0 }, { 0 }, { 0, 1 }, { 2, 0, 1 }, { 2, 0, 1, 3 }, { 2, 0, 1, 3, 4 },
        { 2, 0, 1, 4, 5, 3 }, { 2, 0, 1, 4, 5, 6, 3 }, { 2, 6, 7, 0, 1, 4, 5, 3 },
    };
    const uint32_t packets = (FRAMES + PACKET - 1) / PACKET;
    static uint32_t size[FRAMES / PACKET + 2];
    FILE *f = fopen(path, "wb");
    if (!f) exit(1);
    box_len = 0;
    size_t b = begin("ftyp"); put(0x4D344120, 4); put(0, 4); end(b);
    b = begin("mdat");
    const size_t start = box_len, rewind = box_len;
    static uint8_t all[FRAMES * 8 * 3 + 4096];
    size_t total = 0;
    for (uint32_t p = 0; p < packets; p++) {
        uint32_t n = FRAMES - p * PACKET < PACKET ? FRAMES - p * PACKET : PACKET;
        box_len = rewind;
        bit_n = 0;
        for (int c = 0; c < ch;) {
            const int pair = ch != 1 && c != 0 && c + 1 < ch && !(ch == 4 && c == 3) && !(ch == 7 && c == 5);
            const int two = pair || ch == 2;
            put_bits(two ? 1 : c == ch - 1 && c > 0 ? 3 : 0, 3);
            put_bits(0, 4 + 12);
            const int partial = n != PACKET || how == M4A_LONG_PACKET;
            put_bits((uint32_t)partial, 1); put_bits(0, 2); put_bits(1, 1);
            if (partial) put_bits(how == M4A_LONG_PACKET ? PACKET + 1 : n, 32);
            for (uint32_t i = 0; i < n; i++)
                for (int k = 0; k <= two; k++) put_bits(sample(wav_place[ch][c + k], p * PACKET + i, bits), bits);
            c += 1 + two;
        }
        put_bits(7, 3);
        size[p] = (uint32_t)(box_len - rewind);
        memcpy(all + total, box + rewind, size[p]);
        total += size[p];
    }
    box_len = rewind;
    box_len = b;
    put(8 + total, 4);
    box_len = rewind;
    fwrite(box, 1, box_len, f);
    fwrite(all, 1, how == M4A_SHORT_FILE ? total / 2 : total, f);

    /* The index: one chunk of three packets, then chunks of two. */
    box_len = 0;
    size_t moov = begin("moov"), trak = begin("trak"), mdia = begin("mdia");
    b = begin("mdhd"); put(0, 12); put(96000, 4); put(FRAMES, 4); put(0, 4); end(b);
    b = begin("hdlr"); put(0, 8); put(0x736F756E, 4); put(0, 13); end(b);
    size_t minf = begin("minf"), stbl = begin("stbl");
    b = begin("stsd"); put(0, 4); put(1, 4);
    size_t e = begin(how == M4A_AAC ? "mp4a" : "alac");
    put(1, 8); put(0, 8); put((uint64_t)ch, 2); put((uint64_t)bits, 2); put(0, 4); put(0, 4);
    size_t a = begin("alac");
    put(0, 4); put(PACKET, 4); put(0, 1); put((uint64_t)bits, 1); put(40, 1); put(10, 1); put(14, 1);
    put((uint64_t)ch, 1); put(255, 2); put(0, 4); put(0, 4); put(96000, 4);
    end(a); end(e); end(b);
    b = begin("stts"); put(0, 4); put(2, 4); put(packets - 1, 4); put(PACKET, 4);
    put(1, 4); put(FRAMES - (packets - 1) * PACKET, 4); end(b);
    b = begin("stsc"); put(0, 4); put(2, 4); put(1, 4); put(3, 4); put(1, 4); put(2, 4); put(2, 4); put(1, 4); end(b);
    b = begin("stsz"); put(0, 8); put(packets, 4);
    for (uint32_t p = 0; p < packets; p++) put(size[p], 4);
    end(b);
    const uint32_t chunks = 1 + (packets - 3 + 1) / 2;
    b = begin("stco"); put(0, 4); put(chunks, 4);
    size_t pos = start;
    for (uint32_t p = 0, c = 0; c < chunks; c++) {
        put(pos, 4);
        for (uint32_t i = 0; i < (c ? 2u : 3u) && p < packets; i++) pos += size[p++];
    }
    end(b); end(stbl); end(minf); end(mdia); end(trak); end(moov);
    fwrite(box, 1, box_len, f);
    fclose(f);
}

static void make_flac(const char *path, int ch, int bits, const char *mask)
{
    FLAC__StreamEncoder *e = FLAC__stream_encoder_new();
    FLAC__StreamMetadata *m = FLAC__metadata_object_new(FLAC__METADATA_TYPE_VORBIS_COMMENT);
    if (mask) {
        FLAC__StreamMetadata_VorbisComment_Entry en;
        FLAC__metadata_object_vorbiscomment_entry_from_name_value_pair(&en, "WAVEFORMATEXTENSIBLE_CHANNEL_MASK", mask);
        FLAC__metadata_object_vorbiscomment_append_comment(m, en, 0);
    }
    FLAC__stream_encoder_set_channels(e, (unsigned)ch);
    FLAC__stream_encoder_set_bits_per_sample(e, (unsigned)bits);
    FLAC__stream_encoder_set_sample_rate(e, 96000);
    FLAC__stream_encoder_set_metadata(e, &m, 1);
    if (FLAC__stream_encoder_init_file(e, path, NULL, NULL) != FLAC__STREAM_ENCODER_INIT_STATUS_OK) exit(1);
    FLAC__int32 row[8];
    for (uint32_t i = 0; i < FRAMES; i++) {
        for (int c = 0; c < ch; c++)
            row[c] = (FLAC__int32)(sample(c, i, bits) << (32 - bits)) >> (32 - bits);
        if (!FLAC__stream_encoder_process_interleaved(e, row, 1)) exit(1);
    }
    FLAC__stream_encoder_finish(e);
    FLAC__stream_encoder_delete(e);
    FLAC__metadata_object_delete(m);
}

static void good(const char *path, const char *what, int ch, int bits, uint32_t mask)
{
    struct audio_info in;
    char err[128] = "";
    struct audio_file *f = audio_open(path, &in, err, sizeof(err));
    if (!f) {
        printf("  %s, %d-bit, %d channels: %s FAIL\n", what, bits, ch, err);
        fails++;
        return;
    }
    long wrong = in.frames != FRAMES || in.channels != ch || in.rate_hz != 96000 || in.mask != mask || in.bits != bits;
    uint32_t pos = 0;
    static uint8_t o[1000 * 16 * 3];
    long n;
    while ((n = audio_read(f, o, 997)) > 0) {
        const uint8_t *s = o;
        for (long i = 0; i < n; i++, pos++)
            for (int c = 0; c < ch; c++, s += 3)
                if (((uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2]) != sample(c, pos, bits) << (24 - bits)) wrong++;
    }
    if (n < 0 || pos != FRAMES) wrong++;
    audio_close(f);

    /* Leaving frames out: a few, many, none, and more than there are. */
    static const uint32_t skips[] = { 3, 12345, 0, 31000, 1, 1000000 };
    long wrong_after = 0;
    f = audio_open(path, &in, err, sizeof(err));
    pos = 0;
    for (size_t k = 0; f && k < sizeof(skips) / sizeof(skips[0]); k++) {
        if (audio_skip(f, skips[k]) != 0) wrong_after++;
        pos += skips[k];
        n = audio_read(f, o, 700);
        if (pos >= FRAMES ? n != 0 : n != (FRAMES - pos < 700 ? (long)(FRAMES - pos) : 700)) wrong_after++;
        const uint8_t *s = o;
        for (long i = 0; i < n; i++, pos++)
            for (int c = 0; c < ch; c++, s += 3)
                if (((uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2]) != sample(c, pos, bits) << (24 - bits))
                    wrong_after++;
    }
    if (!f) wrong_after++;
    audio_close(f);
    printf("  %s, %d-bit, %2d channels: %ld wrong samples %s, %ld after leaving some out %s\n", what, bits, ch,
           wrong, wrong ? "FAIL" : "ok", wrong_after, wrong_after ? "FAIL" : "ok");
    fails += wrong != 0 || wrong_after != 0;
}

/* What the compressed files hold. */
static uint32_t curve(int ch, uint32_t i, int bits)
{
    const int64_t n = i;
    const int64_t v = ((n * n * (ch + 3) / 64 + n * (ch * 97 + 31)) & ((1 << (bits - 2)) - 1)) - (1 << (bits - 3));
    return (uint32_t)v << (24 - bits) & 0xFFFFFFu;
}

static void compressed(const char *folder, int ch, int bits, uint32_t frames, uint32_t mask)
{
    char path[512], err[128] = "";
    struct audio_info in;
    snprintf(path, sizeof(path), "%s/alac-%dch-%dbit.m4a", folder, ch, bits);
    struct audio_file *f = audio_open(path, &in, err, sizeof(err));
    if (!f) {
        printf("  %s: %s FAIL\n", path, err);
        fails++;
        return;
    }
    long wrong = in.frames != frames || in.channels != ch || in.bits != bits || in.rate_hz != 96000 || in.mask != mask;
    uint8_t row[8 * 3];
    uint32_t pos = 0;
    long n;
    for (; (n = audio_read(f, row, 1)) > 0; pos++)
        for (int c = 0; c < ch; c++)
            if (((uint32_t)row[c * 3] << 16 | (uint32_t)row[c * 3 + 1] << 8 | row[c * 3 + 2]) != curve(c, pos, bits)) wrong++;
    if (n < 0 || pos != frames) wrong++;
    audio_close(f);
    printf("  Apple Lossless, compressed, %d-bit, %2d channels: %ld wrong samples %s\n", bits, ch, wrong, wrong ? "FAIL" : "ok");
    fails += wrong != 0;
}

/* Every packet is damaged: silence of the right length, and a count. */
static void silenced(const char *path, const char *what)
{
    struct audio_info in;
    char err[128] = "";
    static uint8_t o[4096 * 8 * 3];
    struct audio_file *f = audio_open(path, &in, err, sizeof(err));
    long n = 0, frames = 0, loud = 0;
    while (f && (n = audio_read(f, o, 4096)) > 0) {
        frames += n;
        for (long i = 0; i < n * in.channels * 3; i++) loud += o[i] != 0;
    }
    const int ok = f && n == 0 && frames == FRAMES && loud == 0
                   && audio_damaged(f) == (FRAMES + PACKET - 1) / PACKET;
    printf("  %s: %s\n", what, ok ? "silence, ok" : "FAIL");
    fails += !ok;
    audio_close(f);
}

static void refused(const char *path, const char *what)
{
    struct audio_info in;
    char err[128] = "";
    struct audio_file *f = audio_open(path, &in, err, sizeof(err));
    const int ok = !f && err[0];
    printf("  %s: %s\n", what, ok ? "refused, ok" : "FAIL");
    fails += !ok;
    audio_close(f);
}

/* ---- A file that still arrives ------------------------------------------ */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static long wrong_in(const uint8_t *s, long n, uint32_t pos, int ch, int bits)
{
    long wrong = 0;
    for (long i = 0; i < n; i++, pos++)
        for (int c = 0; c < ch; c++, s += 3)
            if (((uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2]) != sample(c, pos, bits) << (24 - bits)) wrong++;
    return wrong;
}

/* `from` arrives as `to` in about a fifth of a second, and is read meanwhile:
 * from its start, and by a second reader from a place that is not there yet. */
static void arrives(const char *from, const char *to, const char *what, int ch, int bits, int says_length)
{
    struct writer w = { from, to, says_length, 40, 5, 0, 0, 0, 0 };
    struct audio_info in, in2;
    char err[128] = "", side[600];
    static uint8_t o[1000 * 16 * 3];
    long wrong = 0, n = 0;
    uint32_t pos = 0;
    const uint32_t far = 50000;

    begin_writing(&w);
    struct audio_file *f = audio_open(to, &in, err, sizeof(err));
    struct audio_file *g = f ? audio_open(to, &in2, err, sizeof(err)) : NULL;
    if (!f || !g) {
        printf("  %s, arriving: %s FAIL\n", what, err);
        fails++;
    } else {
        wrong += in.frames != FRAMES || in.channels != ch || in.bits != bits || in2.frames != FRAMES;
        if ((n = audio_read(f, o, 997)) != 997) wrong++;
        else wrong += wrong_in(o, n, pos, ch, bits);
        pos += n > 0 ? (uint32_t)n : 0;
        if (audio_skip(g, far) != 0 || audio_read(g, o, 700) != 700) wrong++;
        else wrong += wrong_in(o, 700, far, ch, bits);
        while ((n = audio_read(f, o, 997)) > 0) {
            wrong += wrong_in(o, n, pos, ch, bits);
            pos += (uint32_t)n;
        }
        if (n < 0 || pos != FRAMES) wrong++;
    }
    audio_close(f);
    audio_close(g);
    pthread_join(w.thread, NULL);
    side_of(to, side, sizeof(side));
    if (f && g) {
        printf("  %s, arriving%s: %ld wrong %s\n", what, says_length ? "" : " without its length said", wrong,
               wrong ? "FAIL" : "ok");
        fails += wrong != 0;
    }
    unlink(side);
    unlink(to);
}

static void *gives_up(void *arg)
{
    pause_ms(100);
    audio_give_up(arg);
    return NULL;
}

enum { STALLED, CUT_SHORT, GIVEN_UP, ALL_GIVEN_UP };

/* Half of `from` arrives as `to` and no more. Reading must end, as an error
 * or as an early end, without all of the file and without a long wait. */
static void stops(const char *from, const char *to, const char *what, int how)
{
    struct writer w = { from, to, 1, 20, 1, 10, how == CUT_SHORT, 0, 0 };
    struct audio_info in;
    char err[128] = "", side[600];
    static uint8_t o[1000 * 16 * 3];
    long n = 0, frames = 0;
    pthread_t other;
    int reason = 0;

    arriving_patience_ms = how == STALLED ? 150 : 30000;
    begin_writing(&w);
    const double t0 = now_s();
    struct audio_file *f = audio_open(to, &in, err, sizeof(err));
    if (f && how == GIVEN_UP && pthread_create(&other, NULL, gives_up, f) != 0) exit(1);
    if (how == ALL_GIVEN_UP) arriving_give_up_all();
    errno = 0;
    while (f && (n = audio_read(f, o, 997)) > 0) frames += n;
    reason = errno;
    const double took = now_s() - t0;
    if (f && how == GIVEN_UP) pthread_join(other, NULL);
    audio_close(f);
    pthread_join(w.thread, NULL);
    /* A file whose format is at its end cannot even be opened: that is an end too. */
    int ok = frames < FRAMES && took < 3.0;
    if (f && how == STALLED) ok = ok && n < 0 && reason == ETIMEDOUT && took >= 0.1;
    if (f && (how == GIVEN_UP || how == ALL_GIVEN_UP)) ok = ok && n < 0 && reason == ECANCELED;
    static const char *const name[] = { "arrives no more", "is cut short", "is given up by another thread",
                                        "is given up by the program" };
    printf("  %s, half of which is there and which %s: %s after %ld frames and %.2f s %s\n", what, name[how],
           !f ? "not opened" : n < 0 ? "an error" : "an end", frames, took, ok ? "ok" : "FAIL");
    fails += !ok;
    side_of(to, side, sizeof(side));
    unlink(side);
    unlink(to);
    arriving_patience_ms = 30000;
}

int main(int argc, char **argv)
{
    char p[] = "/tmp/audio-file-test-XXXXXX";
    const int fd = mkstemp(p);
    if (fd < 0) return 1;
    close(fd);
    make_wav(p, 0, 1, 1, 16, 0, 0);        good(p, "WAV", 1, 16, 0);
    make_wav(p, 0, 1, 16, 16, 0, 1);       good(p, "WAV", 16, 16, 0);
    make_wav(p, 0, 1, 12, 24, 0x2D63F, 1); good(p, "WAV with mask", 12, 24, 0x2D63F);
    make_wav(p, 1, 1, 12, 24, 0x2D63F, 1); good(p, "W64 with mask", 12, 24, 0x2D63F);
    make_wav(p, 1, 1, 2, 16, 0, 0);        good(p, "W64", 2, 16, 0);
    make_flac(p, 8, 24, NULL);             good(p, "FLAC", 8, 24, 0x63F);
    make_flac(p, 4, 24, "0x0603");         good(p, "FLAC with mask", 4, 24, 0x603);
    make_flac(p, 2, 16, NULL);             good(p, "FLAC", 2, 16, 0x3);
    make_flac(p, 2, 20, NULL);             good(p, "FLAC", 2, 20, 0x3);
    make_aiff(p, NULL, 2, 16, 0);          good(p, "AIFF", 2, 16, 0x3);
    make_aiff(p, NULL, 1, 24, 1);          good(p, "AIFF, audio first", 1, 24, 0x4);
    make_aiff(p, NULL, 2, 20, 0);          good(p, "AIFF", 2, 20, 0x3);
    make_aiff(p, NULL, 12, 24, 0);         good(p, "AIFF", 12, 24, 0);
    make_aiff(p, "NONE", 2, 24, 0);        good(p, "AIFF-C", 2, 24, 0x3);
    make_aiff(p, "sowt", 2, 16, 1);        good(p, "AIFF-C, little-endian", 2, 16, 0x3);
    make_aiff(p, "sowt", 2, 24, 0);        good(p, "AIFF-C, little-endian", 2, 24, 0x3);
    static const uint32_t alac_mask[9] = { 0, 0x4, 0x3, 0x7, 0x107, 0x37, 0x3F, 0x13F, 0xFF };
    for (int c = 1; c <= 8; c++) {
        make_m4a(p, c, 16, M4A_GOOD);      good(p, "Apple Lossless", c, 16, alac_mask[c]);
        make_m4a(p, c, 24, M4A_GOOD);      good(p, "Apple Lossless", c, 24, alac_mask[c]);
    }
    make_m4a(p, 2, 20, M4A_GOOD);          good(p, "Apple Lossless", 2, 20, 0x3);
    const char *folder = argc > 1 ? argv[1] : "test";
    compressed(folder, 2, 24, 5000, 0x3);
    compressed(folder, 6, 16, 4500, 0x3F);
    make_m4a(p, 2, 16, M4A_LONG_PACKET);   silenced(p, "Apple Lossless, packet longer than allowed");
    make_m4a(p, 2, 16, M4A_AAC);           refused(p, "AAC");
    make_m4a(p, 2, 16, M4A_SHORT_FILE);    refused(p, "cut-off M4A");
    make_aiff(p, "fl32", 2, 24, 0);        refused(p, "AIFF-C, floating point");
    make_aiff(p, NULL, 2, 8, 0);           refused(p, "8-bit AIFF");
    make_wav(p, 0, 3, 2, 32, 0, 0);        refused(p, "32-bit float");
    make_wav(p, 0, 1, 2, 32, 0, 0);        refused(p, "32-bit integer");
    if (truncate(p, 20) != 0) fails++;
    refused(p, "cut-off header");

    /* Files that another thread still writes. */
    char q[sizeof(p) + 8];
    snprintf(q, sizeof(q), "%s.in", p);
    for (int says = 1; says >= 0; says--) {
        make_wav(p, 0, 1, 2, 16, 0, 0);        arrives(p, q, "WAV", 2, 16, says);
        make_wav(p, 1, 1, 12, 24, 0x2D63F, 1); arrives(p, q, "W64", 12, 24, says);
        make_aiff(p, NULL, 2, 16, 0);          arrives(p, q, "AIFF", 2, 16, says);
        make_aiff(p, NULL, 1, 24, 1);          arrives(p, q, "AIFF, audio first", 1, 24, says);
        make_flac(p, 8, 24, NULL);             arrives(p, q, "FLAC", 8, 24, says);
        make_flac(p, 2, 16, NULL);             arrives(p, q, "FLAC", 2, 16, says);
        make_m4a(p, 2, 16, M4A_GOOD);          arrives(p, q, "Apple Lossless", 2, 16, says);
    }
    make_wav(p, 0, 1, 2, 16, 0, 0);
    stops(p, q, "WAV", STALLED);
    stops(p, q, "WAV", CUT_SHORT);
    stops(p, q, "WAV", GIVEN_UP);
    make_flac(p, 8, 24, NULL);              /* large enough for half of it to hold more than its start */
    stops(p, q, "FLAC", STALLED);
    stops(p, q, "FLAC", CUT_SHORT);
    stops(p, q, "FLAC", GIVEN_UP);
    make_m4a(p, 2, 16, M4A_GOOD);
    stops(p, q, "Apple Lossless", STALLED);
    stops(p, q, "Apple Lossless", CUT_SHORT);
    make_wav(p, 0, 1, 2, 16, 0, 0);
    stops(p, q, "WAV", ALL_GIVEN_UP);       /* the last: from here on nothing is waited for */

    unlink(p);
    refused(p, "missing file");
    printf("audio-file-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
