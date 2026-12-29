/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dsd-file-test [FILE...]: every bit of a DSF or DSDIFF file must come out
 * where the streams have it, and files that cannot be played must be refused.
 * The files are made here. With FILE, says what each is and reads all of it. */

#include "arriving_writer.h"
#include "audio_file.h"
#include "dsd_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;

static void check(const char *what, int ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

/* The byte of a channel at a time, oldest bit the top bit: every value comes by. */
static uint8_t bits_at(int ch, uint64_t i)
{
    return (uint8_t)(i * 7u + (uint64_t)ch * 61u + (i >> 8));
}

static uint8_t turned(uint8_t v)
{
    uint8_t r = 0;
    for (int b = 0; b < 8; b++) r |= (uint8_t)(((v >> b) & 1) << (7 - b));
    return r;
}

static void le(FILE *f, uint64_t v, int n)
{
    while (n--) { fputc((int)(v & 0xFF), f); v >>= 8; }
}

static void be(FILE *f, uint64_t v, int n)
{
    while (n--) fputc((int)((v >> (8 * n)) & 0xFF), f);
}

/* `bytes` of each channel; `samples` is what the file says it has. */
static void write_dsf(const char *path, int channels, int kind, uint32_t rate, int bits, uint64_t bytes,
                      uint64_t samples, uint32_t block, int cut)
{
    FILE *f = fopen(path, "wb");
    const uint64_t blocks = (bytes + block - 1) / block;
    const uint64_t data = blocks * block * (uint64_t)channels;
    fwrite("DSD ", 1, 4, f); le(f, 28, 8); le(f, 92 + data, 8); le(f, 0, 8);
    fwrite("fmt ", 1, 4, f); le(f, 52, 8); le(f, 1, 4); le(f, 0, 4); le(f, (uint64_t)kind, 4);
    le(f, (uint64_t)channels, 4); le(f, rate, 4); le(f, (uint64_t)bits, 4); le(f, samples, 8); le(f, block, 4); le(f, 0, 4);
    fwrite("data", 1, 4, f); le(f, 12 + data, 8);
    for (uint64_t b = 0; b < blocks; b++)
        for (int c = 0; c < channels; c++)
            for (uint32_t i = 0; i < block; i++) {
                const uint64_t at = b * block + i;
                /* A writer that stops where the sound ends leaves the last block short. */
                if (cut && at >= bytes && c == channels - 1) break;
                const uint8_t v = at < bytes ? bits_at(c, at) : 0;
                fputc(bits == 1 ? turned(v) : v, f);
            }
    fclose(f);
}

/* `order`: for each channel of the file its name, and which of ours it is. */
static void write_dff(const char *path, int channels, const char *const *names, const int *ours, uint32_t rate,
                      uint64_t bytes, const char *cmpr, int odd_chunk)
{
    FILE *f = fopen(path, "wb");
    const uint64_t chnl = 2 + 4 * (uint64_t)channels;
    const uint64_t prop = 4 + (12 + 4) + (12 + chnl) + (12 + 4 + 14 + 0);
    const uint64_t extra = odd_chunk ? 12 + 3 + 1 : 0;
    const uint64_t data = bytes * (uint64_t)channels;
    fwrite("FRM8", 1, 4, f); be(f, 4 + (12 + 4) + extra + (12 + prop) + (12 + data + (data & 1)), 8); fwrite("DSD ", 1, 4, f);
    fwrite("FVER", 1, 4, f); be(f, 4, 8); be(f, 0x01050000, 4);
    if (odd_chunk) { fwrite("COMT", 1, 4, f); be(f, 3, 8); fwrite("abc", 1, 4, f); }      /* padded to an even length */
    fwrite("PROP", 1, 4, f); be(f, prop, 8); fwrite("SND ", 1, 4, f);
    fwrite("FS  ", 1, 4, f); be(f, 4, 8); be(f, rate, 4);
    fwrite("CHNL", 1, 4, f); be(f, chnl, 8); be(f, (uint64_t)channels, 2);
    for (int c = 0; c < channels; c++) fwrite(names[c], 1, 4, f);
    fwrite("CMPR", 1, 4, f); be(f, 4 + 14, 8); fwrite(cmpr, 1, 4, f); fputc(13, f); fwrite("not compressed", 1, 13, f);
    fwrite(strcmp(cmpr, "DSD ") ? "DST " : "DSD ", 1, 4, f); be(f, data, 8);
    for (uint64_t i = 0; i < bytes; i++)
        for (int c = 0; c < channels; c++) fputc(bits_at(ours[c], i), f);
    if (data & 1) fputc(0, f);
    fclose(f);
}

/* Reads all of it, `step` frames at a time, after leaving out `skip`. */
static int same(const char *path, int channels, int width, uint64_t bytes, uint32_t mask, long step, uint64_t skip)
{
    struct dsd_info info;
    char err[200] = "";
    struct dsd_file *d = dsd_open(path, &info, err, sizeof(err));
    if (!d) { printf("    %s\n", err); return 0; }
    const uint64_t frames = (bytes + (uint64_t)width - 1) / (uint64_t)width;
    int ok = info.channels == channels && info.width == width && info.frames == frames && info.mask == mask;
    if (!ok) printf("    channels %d, width %d, frames %llu, mask %x\n", info.channels, info.width,
                    (unsigned long long)info.frames, info.mask);
    ok = ok && dsd_skip(d, skip) == 0;
    uint8_t *buf = malloc((size_t)step * (size_t)width * (size_t)channels);
    uint64_t f = skip < frames ? skip : frames;
    long n;
    while ((n = dsd_read(d, buf, step)) > 0) {
        for (long i = 0; i < n && ok; i++, f++)
            for (int c = 0; c < channels && ok; c++)
                for (int b = 0; b < width && ok; b++) {
                    const uint64_t at = f * (uint64_t)width + (uint64_t)b;
                    const uint8_t want = at < bytes ? bits_at(c, at) : DSD_SILENCE;
                    const uint8_t got = buf[((size_t)i * (size_t)channels + (size_t)c) * (size_t)width + (size_t)b];
                    if (got != want) {
                        printf("    frame %llu, channel %d, byte %d: %02x, not %02x\n", (unsigned long long)f, c, b, got, want);
                        ok = 0;
                    }
                }
        if (!ok) break;
    }
    ok = ok && n == 0 && f == frames && dsd_read(d, buf, step) == 0;
    free(buf);
    dsd_close(d);
    return ok;
}

/* Through audio_file.h: DoP, two of a channel's bytes under a marker that goes
 * by the frame's count in the file. Read `step` frames at a time after
 * leaving out `skip`. */
static int same_dop(const char *path, int channels, uint32_t bit_rate, uint64_t bytes, long step, uint64_t skip)
{
    struct audio_info info;
    char err[200] = "";
    struct audio_file *a = audio_open(path, &info, err, sizeof(err));
    if (!a) { printf("    %s\n", err); return 0; }
    /* The file's last frame is filled up with silence, and so is an odd byte after that. */
    const uint64_t w = bit_rate / (bit_rate % 44100 ? 3072000u : 2822400u);
    const uint64_t frames = ((bytes + w - 1) / w * w + 1) / 2;
    int ok = info.dsd == 1 && info.channels == channels && info.bits == 24 && info.rate_hz == (int)(bit_rate / 16)
             && info.frames == frames;
    if (!ok) printf("    dsd %d, channels %d, bits %d, rate %d, frames %llu\n", info.dsd, info.channels, info.bits, info.rate_hz,
                    (unsigned long long)info.frames);
    ok = ok && audio_skip(a, skip) == 0;
    uint8_t *buf = malloc((size_t)step * (size_t)channels * 3);
    uint64_t f = skip < frames ? skip : frames;
    long n;
    while ((n = audio_read(a, buf, step)) > 0) {
        for (long i = 0; i < n && ok; i++, f++)
            for (int c = 0; c < channels && ok; c++) {
                const uint8_t *got = buf + ((size_t)i * (size_t)channels + (size_t)c) * 3;
                const uint8_t want[3] = { f & 1 ? 0xFA : 0x05, 2 * f < bytes ? bits_at(c, 2 * f) : DSD_SILENCE,
                                          2 * f + 1 < bytes ? bits_at(c, 2 * f + 1) : DSD_SILENCE };
                if (memcmp(got, want, 3)) {
                    printf("    frame %llu, channel %d: %02x %02x %02x, not %02x %02x %02x\n", (unsigned long long)f, c,
                           got[0], got[1], got[2], want[0], want[1], want[2]);
                    ok = 0;
                }
            }
        if (!ok) break;
    }
    ok = ok && n == 0 && f == frames && audio_read(a, buf, step) == 0;
    free(buf);
    audio_close(a);
    return ok;
}

static int refused(const char *path, const char *word)
{
    struct dsd_info info;
    char err[200] = "";
    struct dsd_file *d = dsd_open(path, &info, err, sizeof(err));
    if (d) { dsd_close(d); return 0; }
    if (!strstr(err, word)) printf("    said: %s\n", err);
    return strstr(err, word) != NULL;
}

static int listen_to(const char *path)
{
    struct dsd_info info;
    char err[200] = "";
    struct dsd_file *d = dsd_open(path, &info, err, sizeof(err));
    if (!d) { printf("%s: %s\n", path, err); return 1; }
    static uint8_t buf[4096 * 16];
    uint64_t frames = 0, quiet = 0;
    long n;
    while ((n = dsd_read(d, buf, (long)(sizeof(buf) / (size_t)(info.width * info.channels)))) > 0) {
        for (long i = 0; i < n * info.width * info.channels; i++) quiet += buf[i] == DSD_SILENCE || buf[i] == 0x00;
        frames += (uint64_t)n;
    }
    printf("%s: DSD%d, %d channels, mask 0x%x, %llu frames said and %llu read, %.1f s, %.2f %% of its bytes 0x69 or 0\n", path,
           (int)(info.bit_rate_hz / (uint32_t)(info.frame_rate_hz / 8)), info.channels, info.mask, (unsigned long long)info.frames,
           (unsigned long long)frames, (double)frames / info.frame_rate_hz,
           100.0 * (double)quiet / ((double)frames * info.width * info.channels + 1e-9));
    dsd_close(d);
    return n < 0 || frames != info.frames;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        int rc = 0;
        for (int i = 1; i < argc; i++) rc |= listen_to(argv[i]);
        return rc;
    }
    char dir[] = "/tmp/dsd-file-test-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    char p[300];
    snprintf(p, sizeof(p), "%s/t", dir);

    printf("DSF\n");
    write_dsf(p, 2, 2, 2822400, 1, 10000, 80000, 4096, 0);
    check("stereo DSD64, the oldest bit lowest in the file: turned", same(p, 2, 1, 10000, 0x3, 333, 0));
    write_dsf(p, 2, 2, 2822400, 8, 10000, 80000, 4096, 0);
    check("the oldest bit highest in the file: as it is", same(p, 2, 1, 10000, 0x3, 4096, 0));
    write_dsf(p, 2, 2, 5644800, 1, 10001, 80008, 4096, 0);
    check("DSD128 that ends within a frame: silence for the rest", same(p, 2, 2, 10001, 0x3, 100, 0));
    write_dsf(p, 6, 7, 11289600, 1, 9999, 79992, 4096, 0);
    check("5.1 DSD256", same(p, 6, 4, 9999, 0x3F, 77, 0));
    write_dsf(p, 2, 2, 2822400 * 32, 1, 70000, 560000, 4096, 0);
    check("DSD2048", same(p, 2, 32, 70000, 0x3, 50, 0));
    write_dsf(p, 2, 2, 3072000, 1, 5000, 40000, 4096, 0);
    {
        struct dsd_info info;
        struct dsd_file *d = dsd_open(p, &info, NULL, 0);
        check("DSD64 at 48 kHz times 64: frames at 384000", d && info.frame_rate_hz == 384000 && info.width == 1);
        dsd_close(d);
    }
    write_dsf(p, 2, 2, 2822400, 1, 10000, 80000, 4096, 1);
    check("a last block that is cut short", same(p, 2, 1, 10000, 0x3, 512, 0));
    write_dsf(p, 2, 2, 2822400, 1, 10000, 79997, 4096, 0);
    check("a count of bits that is not whole bytes", same(p, 2, 1, 10000, 0x3, 512, 0));
    write_dsf(p, 3, 0, 2822400, 1, 9000, 72000, 1000, 0);
    check("blocks of another size, channels that are not named", same(p, 3, 1, 9000, 0, 512, 0));
    write_dsf(p, 2, 2, 5644800, 1, 20000, 160000, 4096, 0);
    check("skipping, to within a block", same(p, 2, 2, 20000, 0x3, 64, 3001));
    check("skipping past the end", same(p, 2, 2, 20000, 0x3, 64, 1u << 30));
    write_dsf(p, 2, 2, 2822400 + 1, 1, 100, 800, 4096, 0);
    check("a rate that is not DSD's is refused", refused(p, "rate"));
    write_dsf(p, 2, 2, 2822400, 4, 100, 800, 4096, 0);
    check("bits in an unknown order are refused", refused(p, "bits"));

    printf("DSDIFF\n");
    static const char *const two[] = { "SLFT", "SRGT" };
    static const int same_order[] = { 0, 1, 2, 3, 4, 5 };
    write_dff(p, 2, two, same_order, 2822400, 10000, "DSD ", 0);
    check("stereo DSD64", same(p, 2, 1, 10000, 0x3, 333, 0));
    write_dff(p, 2, two, same_order, 5644800, 10001, "DSD ", 1);
    check("DSD128 that ends within a frame, after a piece of odd length", same(p, 2, 2, 10001, 0x3, 100, 0));
    /* As SACD has them: the surrounds before the centre. */
    static const char *const six[] = { "SLFT", "SRGT", "LS  ", "RS  ", "C   ", "LFE " };
    static const int six_ours[] = { 0, 1, 4, 5, 2, 3 };
    write_dff(p, 6, six, six_ours, 2822400, 9000, "DSD ", 0);
    check("5.1 with its channels in another order: put in ours", same(p, 6, 1, 9000, 0x3F, 500, 0));
    static const char *const odd[] = { "C000", "C001", "C002" };
    write_dff(p, 3, odd, same_order, 2822400, 9000, "DSD ", 0);
    check("channels that are numbered: the file's order, no speakers said", same(p, 3, 1, 9000, 0, 500, 0));
    write_dff(p, 2, two, same_order, 11289600, 40000, "DSD ", 0);
    check("skipping", same(p, 2, 4, 40000, 0x3, 64, 777));
    write_dff(p, 2, two, same_order, 2822400, 100, "DST ", 0);
    check("DST is refused", refused(p, "compressed"));

    printf("as DoP, through audio_file.h\n");
    write_dsf(p, 2, 2, 2822400, 1, 10000, 80000, 4096, 0);
    check("DSD64: 176400 frames a second of marker, older byte, newer byte", same_dop(p, 2, 2822400, 10000, 333, 0));
    write_dsf(p, 2, 2, 2822400, 1, 10001, 80008, 4096, 0);
    check("DSD64 with an odd byte at the end: paired with silence", same_dop(p, 2, 2822400, 10001, 128, 0));
    write_dsf(p, 6, 7, 11289600, 1, 20000, 160000, 4096, 0);
    check("5.1 DSD256, read a frame at a time", same_dop(p, 6, 11289600, 20000, 1, 0));
    write_dsf(p, 2, 2, 2822400 * 32, 1, 70001, 560008, 4096, 0);
    check("DSD2048 that ends within a frame of the file", same_dop(p, 2, 2822400 * 32, 70001, 1000, 0));
    write_dff(p, 6, six, six_ours, 5644800, 9000, "DSD ", 0);
    check("DSDIFF 5.1 DSD128", same_dop(p, 6, 5644800, 9000, 77, 0));
    write_dsf(p, 2, 2, 11289600, 1, 40000, 320000, 4096, 0);
    check("skipping an odd number of frames: the markers go by the file's count", same_dop(p, 2, 11289600, 40000, 64, 1001));
    check("skipping what is held, and then more", same_dop(p, 2, 11289600, 40000, 64, 3) && same_dop(p, 2, 11289600, 40000, 64, 131));
    write_dsf(p, 2, 2, 2822400, 1, 40000, 320000, 4096, 0);
    check("skipping in DSD64", same_dop(p, 2, 2822400, 40000, 64, 12345));
    check("skipping past the end", same_dop(p, 2, 2822400, 40000, 64, 1u << 30));
    write_dff(p, 2, two, same_order, 2822400, 100, "DST ", 0);
    {
        struct audio_info info;
        char err[200] = "";
        struct audio_file *a = audio_open(p, &info, err, sizeof(err));
        check("DST is refused there too, with the reason", !a && strstr(err, "compressed"));
        audio_close(a);
    }

    printf("while another thread still writes the file\n");
    {
        char q[sizeof(dir) + 16];
        snprintf(q, sizeof(q), "%s/arriving", dir);
        struct writer w = { p, q, 1, 40, 5, 0, 0, 0, 0 };
        write_dsf(p, 2, 2, 2822400, 1, 40000, 320000, 4096, 0);
        begin_writing(&w);
        check("a DSF file comes out whole, as DoP", same_dop(q, 2, 2822400, 40000, 333, 0));
        pthread_join(w.thread, NULL);
        begin_writing(&w);
        check("and from a place that is not there yet", same_dop(q, 2, 2822400, 40000, 64, 12345));
        pthread_join(w.thread, NULL);
        w.says_length = 0;
        begin_writing(&w);
        check("and without its length said", same_dop(q, 2, 2822400, 40000, 64, 12345));
        pthread_join(w.thread, NULL);
        write_dff(p, 6, six, six_ours, 5644800, 9000, "DSD ", 0);
        w.says_length = 1;
        begin_writing(&w);
        check("a DSDIFF file", same_dop(q, 6, 5644800, 9000, 77, 0));
        pthread_join(w.thread, NULL);
        unlink(q);
    }

    printf("others\n");
    FILE *f = fopen(p, "wb");
    fwrite("RIFF....WAVE", 1, 12, f);
    fclose(f);
    check("another kind of file is refused", refused(p, "neither"));
    check("one that is not there", refused("/nonexistent/x.dsf", "opened"));
    check("names", dsd_named("a/b.DSF") && dsd_named("x.dff") && !dsd_named("x.flac") && !dsd_named("dsf"));

    unlink(p);
    rmdir(dir);
    printf(fails ? "dsd-file-test: %d FAILED\n" : "dsd-file-test: ALL PASS\n", fails);
    return fails ? 1 : 0;
}
