/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* What dac_coreaudio.c gives the device when its queue is empty or stopped:
 * the silence of DSD after DoP, zeros after anything else.
 *
 * Its I/O function is called here as CoreAudio calls it, with a queue and no
 * device, so this makes no sound and needs no DAC. macOS only. */

#include "../src/dac_coreaudio.c"

#define CH      2
#define MAX_IO  512

static int failures;

static void check(int ok, const char *what)
{
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

static struct dac *make(long cap)
{
    struct dac *d = calloc(1, sizeof(*d));
    if (!d) exit(2);
    d->channels = CH;
    d->row = CH * 3;
    d->rate = 176400.0;
    d->ns_per_tick = 1.0;
    d->cap = cap;
    d->ring = calloc((size_t)cap, d->row);
    if (!d->ring) exit(2);
    d->lock = OS_UNFAIR_LOCK_INIT;
    return d;
}

/* One request of CoreAudio's for n frames; what it got, as 24-bit samples. */
static void io(struct dac *d, size_t n, int32_t *got)
{
    static float buf[MAX_IO * CH];
    for (size_t i = 0; i < n * CH; i++) buf[i] = 0.5f;      /* not ours to leave as it is */
    AudioBufferList list;
    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = CH;
    list.mBuffers[0].mDataByteSize = (UInt32)(n * CH * sizeof(float));
    list.mBuffers[0].mData = buf;
    AudioTimeStamp t;
    memset(&t, 0, sizeof(t));
    t.mFlags = kAudioTimeStampHostTimeValid;
    t.mHostTime = d->start_host ? d->start_host : mach_absolute_time();     /* a start with nothing to skip */
    on_io(0, &t, NULL, NULL, &list, &t, d);
    for (size_t i = 0; i < n * CH; i++) got[i] = (int32_t)lrintf(buf[i] * 8388608.0f);
}

/* DoP frame k: the marker by k, and 16 bits that tell frame and channel. */
static int32_t dop_sample(unsigned k, int c)
{
    const uint32_t m = (k & 1) ? 0xFA : 0x05;
    return (int32_t)(m << 24 | ((k * 7u + (unsigned)c) & 0xFF) << 16 | ((k * 13u + 1u) & 0xFF) << 8) >> 8;
}

static int32_t pcm_sample(unsigned k, int c)
{
    return (int32_t)((k + (unsigned)c) % 3u) - 1;           /* -1, 0, 1: the words that lead out of DSD */
}

static void put(struct dac *d, unsigned from, unsigned frames, int32_t (*sample)(unsigned, int))
{
    static uint8_t rows[2048 * CH * 3];
    for (unsigned f = 0; f < frames; f++)
        for (int c = 0; c < CH; c++) {
            const int32_t v = sample(from + f, c);
            uint8_t *s = rows + ((size_t)f * CH + (size_t)c) * 3;
            s[0] = (uint8_t)v;
            s[1] = (uint8_t)(v >> 8);
            s[2] = (uint8_t)(v >> 16);
        }
    if (dac_write(d, rows, frames, CH * 3) != (long)frames) exit(2);
}

static int same(const int32_t *got, unsigned from, size_t frames, int32_t (*sample)(unsigned, int))
{
    for (size_t f = 0; f < frames; f++)
        for (int c = 0; c < CH; c++)
            if (got[f * CH + (size_t)c] != sample(from + (unsigned)f, c)) return 0;
    return 1;
}

static int zeros(const int32_t *got, size_t frames)
{
    for (size_t i = 0; i < frames * CH; i++)
        if (got[i]) return 0;
    return 1;
}

/* DSD silence in every channel, the markers in turn after `*marker`, which is left as the last. */
static int silence(const int32_t *got, size_t frames, unsigned *marker)
{
    for (size_t f = 0; f < frames; f++) {
        *marker ^= 0xFF;
        for (int c = 0; c < CH; c++)
            if (((uint32_t)got[f * CH + (size_t)c] & 0xFFFFFF) != (*marker << 16 | 0x6969)) return 0;
    }
    return 1;
}

int main(void)
{
    struct dac *d = make(4096);
    int32_t got[MAX_IO * CH];
    unsigned marker;

    io(d, 64, got);
    check(zeros(got, 64), "before anything is played: zeros");

    put(d, 0, 100, dop_sample);
    dac_start(d, 0);
    io(d, 64, got);
    int ok = same(got, 0, 64, dop_sample);
    io(d, 64, got);
    marker = 0xFA;                                          /* of frame 99 */
    check(ok && same(got, 64, 36, dop_sample), "DoP is played as it was queued");
    check(silence(got + 36 * CH, 28, &marker), "  and behind it, the queue empty: the silence of DSD");
    check(d->xrun && !d->running, "  which is still an empty queue to the receiver");
    io(d, 63, got);
    ok = silence(got, 63, &marker);
    io(d, 64, got);
    check(ok && silence(got, 64, &marker), "  the markers stay in turn from one request to the next");

    dac_prepare(d);
    put(d, 0, 50, dop_sample);
    io(d, 32, got);
    check(silence(got, 32, &marker), "  also while queued frames wait for their start");
    dac_start(d, 0);
    io(d, 20, got);
    ok = same(got, 0, 20, dop_sample);
    dac_drop(d);
    io(d, 64, got);
    marker = 0xFA;                                          /* of frame 19 */
    check(ok && silence(got, 64, &marker), "  and after the queue was dropped in the middle of DSD");

    /* The receiver's lead-out: PCM words behind the silence, then nothing. */
    dac_prepare(d);
    put(d, 0, 100, pcm_sample);
    dac_start(d, 0);
    io(d, 64, got);
    ok = same(got, 0, 64, pcm_sample);
    io(d, 64, got);
    check(ok && same(got, 64, 36, pcm_sample) && zeros(got + 36 * CH, 28), "after PCM the empty queue gives zeros");
    io(d, 64, got);
    check(zeros(got, 64), "  and goes on giving them");

    dac_prepare(d);
    put(d, 0, DOP_RUN - 1, dop_sample);
    dac_start(d, 0);
    io(d, 64, got);
    check(same(got, 0, DOP_RUN - 1, dop_sample) && zeros(got + (DOP_RUN - 1) * CH, 64 - (DOP_RUN - 1)),
          "a few frames of DoP are not yet a DAC in DSD: zeros");

    dac_prepare(d);
    put(d, DOP_RUN - 1, 1, dop_sample);
    dac_start(d, 0);
    io(d, 64, got);
    check(same(got, DOP_RUN - 1, 1, dop_sample) && zeros(got + CH, 63), "  nor do they count across zeros");

    /* Counted from one request to the next, where each takes less than the run. */
    dac_prepare(d);
    put(d, 0, DOP_RUN, dop_sample);
    dac_start(d, 0);
    ok = 1;
    for (unsigned k = 0; k + 5 <= DOP_RUN; k += 5) {
        io(d, 5, got);
        ok = ok && same(got, k, 5, dop_sample);
    }
    io(d, 5, got);
    marker = 0xFA;                                          /* of frame 15 */
    check(ok && same(got, DOP_RUN - 1, 1, dop_sample) && silence(got + CH, 4, &marker),
          "DOP_RUN frames of DoP, a few at a time: the silence of DSD");

    /* A marker in one channel only is music that happens to look like it. */
    dac_prepare(d);
    put(d, 0, 100, pcm_sample);
    for (unsigned f = 0; f < 100; f++) d->ring[(size_t)((d->wr - 100 + f) % (uint64_t)d->cap) * d->row + 2] = (f & 1) ? 0xFA : 0x05;
    dac_start(d, 0);
    io(d, 100, got);
    io(d, 64, got);
    check(zeros(got, 64), "markers in one channel only: zeros");

    /* Where the queue goes round its end. */
    dac_prepare(d);
    while (d->wr % (uint64_t)d->cap != (uint64_t)d->cap - 40) {
        put(d, 0, 1, pcm_sample);
        dac_prepare(d);
    }
    put(d, 0, 100, dop_sample);
    dac_start(d, 0);
    io(d, 100, got);
    ok = same(got, 0, 100, dop_sample);
    io(d, 64, got);
    marker = 0xFA;
    check(ok && silence(got, 64, &marker), "the same where the queue goes round its end");

    free(d->ring);
    free(d);
    printf("dac-idle-test: %s\n", failures ? "FAIL" : "ALL PASS");
    return failures != 0;
}
