/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* audio-file-test: every sample of a WAV, W64 or FLAC file must come out as
 * the same value in big-endian L24, and unsupported files must be refused. */

#include "audio_file.h"

#include <FLAC/metadata.h>
#include <FLAC/stream_encoder.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    printf("  %s, %d-bit, %2d channels: %ld wrong samples %s\n", what, bits, ch, wrong, wrong ? "FAIL" : "ok");
    fails += wrong != 0;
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

int main(void)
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
    make_wav(p, 0, 3, 2, 32, 0, 0);        refused(p, "32-bit float");
    make_wav(p, 0, 1, 2, 32, 0, 0);        refused(p, "32-bit integer");
    if (truncate(p, 20) != 0) fails++;
    refused(p, "cut-off header");
    unlink(p);
    refused(p, "missing file");
    printf("audio-file-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
