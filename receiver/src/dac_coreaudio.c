/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dac.h on macOS.
 *
 * CoreAudio asks for audio, a few milliseconds at a time, where ALSA is
 * handed it. So the queue is ours: dac_write() fills it and CoreAudio's
 * thread empties it, playing silence until dac_start() and after the queue
 * has run dry: zeros, or the silence of DSD where DoP was played last, see
 * note_given(). What CoreAudio asks for is heard some milliseconds later, so
 * the first request after dac_start() leaves out as much of the queue as
 * should have been heard by then. With every request CoreAudio says when that audio reaches the
 * hardware, which is what the delay is worked out from; between requests it
 * shrinks with the time.
 *
 * The device is shared with the rest of the system and takes 32-bit float,
 * which holds 24 bits exactly. Whether those reach the DAC unchanged is up
 * to the system's volume and to what else is playing. There is no DSD format
 * here; DoP is PCM as far as CoreAudio knows. */

#include "dac.h"

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define PERIOD_MAX     512         /* frames CoreAudio asks for at a time, at most, */
#define PERIOD_PART    8           /* ...and of the queue */
#define RATE_WAIT_MS   5000
#define STALE_NS       1000000000ll
#define DOP_RUN        16          /* frames with DoP markers in turn: the DAC is in DSD */

const char *const dac_help = "CoreAudio output device, by its name or UID, or\n"
                             "                       \"default\"";

struct dac {
    AudioObjectID       dev;
    AudioDeviceIOProcID proc;
    int                 io_on;
    int                 channels;
    size_t              row;
    double              rate;
    double              ns_per_tick;
    long                latency;      /* frames between the hardware taking a frame and the DAC */
    long                cap;          /* frames the queue holds */
    uint8_t            *ring;         /* S24_3LE */

    os_unfair_lock      lock;         /* for what follows */
    uint64_t            wr, rd;       /* frames ever queued and played */
    int                 running, xrun;
    uint64_t            start_host;   /* when the queue was to start; 0: playing since */
    uint64_t            end_host;     /* when the hardware takes frame `rd` */
    uint8_t             marker;       /* the DoP marker of the last frame the device got; 0: none */
    int                 marked;       /* frames with markers in turn up to it, DOP_RUN at most */
};

static OSStatus get(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                    UInt32 size, void *data)
{
    const AudioObjectPropertyAddress a = { sel, scope, 0 };
    return AudioObjectGetPropertyData(obj, &a, 0, NULL, &size, data);
}

static OSStatus set(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                    UInt32 size, const void *data)
{
    const AudioObjectPropertyAddress a = { sel, scope, 0 };
    return AudioObjectSetPropertyData(obj, &a, 0, NULL, size, data);
}

/* A list property; the caller frees it. `n` is its size in bytes. */
static void *get_list(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                      UInt32 *n)
{
    const AudioObjectPropertyAddress a = { sel, scope, 0 };
    *n = 0;
    if (AudioObjectGetPropertyDataSize(obj, &a, 0, NULL, n) != noErr || *n == 0) return NULL;
    void *p = malloc(*n);
    if (p && AudioObjectGetPropertyData(obj, &a, 0, NULL, n, p) != noErr) {
        free(p);
        p = NULL;
    }
    return p;
}

static int out_channels(AudioObjectID dev)
{
    UInt32 n;
    AudioBufferList *l = get_list(dev, kAudioDevicePropertyStreamConfiguration,
                                  kAudioObjectPropertyScopeOutput, &n);
    int ch = 0;
    for (UInt32 i = 0; l && i < l->mNumberBuffers; i++) ch += (int)l->mBuffers[i].mNumberChannels;
    free(l);
    return ch;
}

static void text(AudioObjectID dev, AudioObjectPropertySelector sel, char *out, size_t len)
{
    CFStringRef s = NULL;
    out[0] = 0;
    if (get(dev, sel, kAudioObjectPropertyScopeGlobal, sizeof(s), &s) != noErr || !s) return;
    if (!CFStringGetCString(s, out, (CFIndex)len, kCFStringEncodingUTF8)) out[0] = 0;
    CFRelease(s);
}

/* The device of that name, or 0. With `say`, the ones there are. */
static AudioObjectID find(const char *name, int say)
{
    AudioObjectID dev = 0;
    if (strcmp(name, "default") == 0) {
        if (get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice,
                kAudioObjectPropertyScopeGlobal, sizeof(dev), &dev) != noErr)
            dev = 0;
        if (dev || !say) return dev;
    }
    UInt32 n;
    AudioObjectID *all = get_list(kAudioObjectSystemObject, kAudioHardwarePropertyDevices,
                                  kAudioObjectPropertyScopeGlobal, &n);
    const UInt32 count = all ? n / (UInt32)sizeof(*all) : 0;
    for (UInt32 i = 0; i < count && !dev; i++) {
        char s[256], uid[256];
        if (out_channels(all[i]) == 0) continue;
        text(all[i], kAudioObjectPropertyName, s, sizeof(s));
        text(all[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        if (strcasecmp(s, name) == 0 || strcmp(uid, name) == 0) dev = all[i];
    }
    if (!dev && say) {
        fprintf(stderr, "ravenna-rx: no output device \"%s\". There are:\n", name);
        for (UInt32 i = 0; i < count; i++) {
            char s[256];
            const int ch = out_channels(all[i]);
            if (ch == 0) continue;
            text(all[i], kAudioObjectPropertyName, s, sizeof(s));
            fprintf(stderr, "  \"%s\" (%d channels)\n", s, ch);
        }
    }
    free(all);
    return dev;
}

int dac_probe(const char *name)
{
    return find(name, 1) ? 0 : -1;
}

/* What kind of device it is, for dac_auto(): 2 on USB, 1 another real one,
 * 0 none that a receiver should take by itself. A room of this Mac's sender
 * (mac/vad) is a sound device too, and the system may well play to it: a
 * receiver that played there would send its room what it plays. The same
 * goes for other devices that are no hardware. */
static int real(AudioObjectID dev)
{
    char uid[256];
    UInt32 how = 0;
    if (out_channels(dev) == 0) return 0;
    text(dev, kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
    if (strncmp(uid, "AOImmersive:", 12) == 0) return 0;
    if (get(dev, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, sizeof(how), &how) != noErr) return 0;
    if (how == kAudioDeviceTransportTypeVirtual || how == kAudioDeviceTransportTypeAggregate
        || how == kAudioDeviceTransportTypeUnknown) return 0;
    return how == kAudioDeviceTransportTypeUSB ? 2 : 1;
}

int dac_auto(char *out, size_t len)
{
    /* The one that the system plays to, if it is a real one; else a USB
     * device, else another real one. By its name, of which the receiver's
     * id is made. */
    AudioObjectID dev = find("default", 0);
    if (!dev || !real(dev)) {
        UInt32 n;
        AudioObjectID *all = get_list(kAudioObjectSystemObject, kAudioHardwarePropertyDevices,
                                      kAudioObjectPropertyScopeGlobal, &n);
        const UInt32 count = all ? n / (UInt32)sizeof(*all) : 0;
        int best = 0;
        dev = 0;
        for (UInt32 i = 0; i < count; i++) {
            const int kind = real(all[i]);
            if (kind > best) {
                best = kind;
                dev = all[i];
            }
        }
        free(all);
    }
    if (!dev) return -1;
    text(dev, kAudioObjectPropertyName, out, len);
    return out[0] ? 0 : -1;
}

/* CoreAudio has no property for the ids, but the model of a USB audio device
 * is its name and the two ids in hex, as "GO link 2 Max:2FC6:F082". So: a
 * device that is on USB, and the last two fields of its model, each of one
 * to four hex digits. Seen on one DAC, which macOS's own class driver
 * serves; a maker's driver may name its model otherwise, and then there are
 * no ids to be had. */
int dac_usb_ids(const char *name, unsigned *vendor, unsigned *product)
{
    const AudioObjectID dev = find(name, 0);
    UInt32 how = 0;
    char model[256];
    if (!dev || get(dev, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, sizeof(how), &how) != noErr
        || how != kAudioDeviceTransportTypeUSB)
        return -1;
    text(dev, kAudioDevicePropertyModelUID, model, sizeof(model));
    unsigned id[2];
    char *end = model + strlen(model);
    for (int i = 1; i >= 0; i--) {
        char *at = end;
        while (at > model && at[-1] != ':') at--;
        const size_t digits = (size_t)(end - at);
        if (at == model || digits < 1 || digits > 4 || strspn(at, "0123456789abcdefABCDEF") < digits) return -1;
        id[i] = (unsigned)strtoul(at, NULL, 16);
        end = at - 1;
        *end = 0;
    }
    *vendor = id[0];
    *product = id[1];
    return 0;
}

/* A device shows macOS a volume control or it does not; where the control
 * acts cannot be asked. Without one nothing sets a level. With one, of all
 * its outputs or of each, the level is as given when every one of them is
 * at full and nothing is muted: below that either the driver has scaled the
 * samples or the DAC will, and only a trial says whether that DAC still
 * knows DoP then. */
int dac_level_untouched(const char *name)
{
    const AudioObjectID dev = find(name, 0);
    if (!dev) return -1;
    const int channels = out_channels(dev);
    for (UInt32 el = 0; el <= (UInt32)channels; el++) {
        AudioObjectPropertyAddress a = {kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, el};
        UInt32 muted = 0, size = sizeof(muted);
        if (AudioObjectHasProperty(dev, &a)) {
            if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &muted) != noErr) return -1;
            if (muted) return 0;
        }
        a.mSelector = kAudioDevicePropertyVolumeScalar;
        Float32 level = 1.0f;
        size = sizeof(level);
        if (AudioObjectHasProperty(dev, &a)) {
            if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &level) != noErr) return -1;
            if (level < 1.0f) return 0;
        }
    }
    return 1;
}

int dac_channels(const char *name)
{
    const AudioObjectID dev = find(name, 0);
    const int has = dev ? out_channels(dev) : 0;
    return has >= 1 && has <= 64 ? has : 0;
}

/* Whether the device says it can run at this rate. */
static int has_rate(AudioObjectID dev, double rate)
{
    UInt32 n;
    AudioValueRange *r = get_list(dev, kAudioDevicePropertyAvailableNominalSampleRates,
                                  kAudioObjectPropertyScopeGlobal, &n);
    int ok = 0;
    for (UInt32 i = 0; r && i < n / sizeof(*r); i++)
        if (rate >= r[i].mMinimum - 0.5 && rate <= r[i].mMaximum + 0.5) ok = 1;
    free(r);
    return ok;
}

static int set_rate(AudioObjectID dev, double rate)
{
    Float64 now = 0.0;
    if (get(dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
            sizeof(now), &now) == noErr && fabs(now - rate) < 0.5)
        return 0;
    if (!has_rate(dev, rate)) return -1;
    const Float64 want = rate;
    if (set(dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
            sizeof(want), &want) != noErr)
        return -1;
    /* It takes the device a moment. */
    for (int ms = 0; ms < RATE_WAIT_MS; ms += 10) {
        if (get(dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                sizeof(now), &now) == noErr && fabs(now - rate) < 0.5)
            return 0;
        usleep(10000);
    }
    return -1;
}

/* Every output stream as 32-bit float, the way CoreAudio hands them to
 * programs unless a driver is unusual. */
static int all_float(AudioObjectID dev)
{
    UInt32 n;
    AudioObjectID *st = get_list(dev, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, &n);
    int ok = st != NULL;
    for (UInt32 i = 0; st && i < n / sizeof(*st); i++) {
        AudioStreamBasicDescription f;
        if (get(st[i], kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal,
                sizeof(f), &f) != noErr ||
            f.mFormatID != kAudioFormatLinearPCM || !(f.mFormatFlags & kAudioFormatFlagIsFloat) ||
            f.mBitsPerChannel != 32 || (f.mFormatFlags & kAudioFormatFlagIsBigEndian))
            ok = 0;
    }
    free(st);
    return ok;
}

/* Frames between the hardware taking a frame and the DAC, as the driver
 * says. */
static long out_latency(AudioObjectID dev)
{
    UInt32 v = 0, n;
    long frames = 0;
    if (get(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, sizeof(v), &v) == noErr)
        frames += (long)v;
    AudioObjectID *st = get_list(dev, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, &n);
    if (st && n >= sizeof(*st) &&
        get(st[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, sizeof(v), &v) == noErr)
        frames += (long)v;
    free(st);
    return frames;
}

/* A DAC that plays DoP must not get digital zero. To a DAC in DSD mode zeros
 * are neither DSD nor a way out of it: the iFi GO link 2 Max, given zeros
 * where this queue had run dry in the sender's pause and then taken to PCM,
 * hissed, also behind the PCM words that take it out of DSD cleanly
 * otherwise (docs/receiver.md, "Leaving DSD"). So while the last frames the
 * device got were DoP, an empty or stopped queue gives the silence of DSD
 * with the markers carrying on, until frames are queued again: more DSD, or
 * the PCM that leads out of it.
 *
 * DoP is known as dop_look() knows it, by 0x05 and 0xFA in turn on top of
 * the samples; here in every channel of DOP_RUN frames in a row, which music
 * does not do. `frame` is one that goes to the device now. */
static void note_given(struct dac *d, const uint8_t *frame)
{
    const uint8_t m = frame[2];
    int dop = m == 0x05 || m == 0xFA;
    for (int c = 1; dop && c < d->channels; c++) dop = frame[c * 3 + 2] == m;
    if (!dop) {
        d->marker = 0;
        d->marked = 0;
        return;
    }
    d->marked = d->marker == (uint8_t)(m ^ 0xFF) ? d->marked + (d->marked < DOP_RUN) : 1;
    d->marker = m;
}

static OSStatus on_io(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                      const AudioTimeStamp *in_time, AudioBufferList *out, const AudioTimeStamp *out_time,
                      void *ctx)
{
    struct dac *d = ctx;
    (void)dev;
    (void)in;
    (void)in_time;
    if (out->mNumberBuffers == 0 || out->mBuffers[0].mNumberChannels == 0) return noErr;
    const size_t n = out->mBuffers[0].mDataByteSize / (out->mBuffers[0].mNumberChannels * sizeof(float));
    const uint64_t at = (out_time->mFlags & kAudioTimeStampHostTimeValid) ? out_time->mHostTime
                                                                          : now->mHostTime;

    os_unfair_lock_lock(&d->lock);
    size_t take = 0;
    if (d->running && d->start_host) {
        const double late = (double)(int64_t)(at - d->start_host) * d->ns_per_tick * 1e-9 * d->rate
                          + (double)d->latency;
        const uint64_t fill = d->wr - d->rd, skip = late > 0.0 ? (uint64_t)(late + 0.5) : 0;
        d->rd += skip < fill ? skip : fill;
        d->start_host = 0;
    }
    if (d->running) {
        const uint64_t fill = d->wr - d->rd;
        take = fill < n ? (size_t)fill : n;
        if (take < n) {
            d->running = 0;
            d->xrun = 1;
        }
    }
    /* Of many frames the last DOP_RUN say as much as all of them. */
    for (size_t k = take < DOP_RUN ? take : DOP_RUN; k; k--)
        note_given(d, d->ring + (size_t)((d->rd + take - k) % (uint64_t)d->cap) * d->row);
    const size_t idle = d->marked == DOP_RUN ? n - take : 0;
    const uint8_t last = d->marker;
    int base = 0;
    for (UInt32 b = 0; b < out->mNumberBuffers; b++) {
        const int chs = (int)out->mBuffers[b].mNumberChannels;
        float *o = out->mBuffers[b].mData;
        memset(o, 0, out->mBuffers[b].mDataByteSize);
        for (int c = 0; c < chs && base + c < d->channels; c++) {
            size_t at_frame = (size_t)(d->rd % (uint64_t)d->cap);
            for (size_t f = 0; f < take; f++) {
                const uint8_t *s = d->ring + at_frame * d->row + (size_t)(base + c) * 3;
                const int32_t v = (int32_t)((uint32_t)s[2] << 24 | (uint32_t)s[1] << 16 |
                                            (uint32_t)s[0] << 8) >> 8;
                o[f * (size_t)chs + (size_t)c] = (float)v * (1.0f / 8388608.0f);
                if (++at_frame == (size_t)d->cap) at_frame = 0;
            }
            for (size_t f = 0; f < idle; f++) {
                const uint8_t m = (f & 1) ? last : (uint8_t)(last ^ 0xFF);
                const int32_t v = (int32_t)((uint32_t)m << 24 | 0x696900u) >> 8;
                o[(take + f) * (size_t)chs + (size_t)c] = (float)v * (1.0f / 8388608.0f);
            }
        }
        base += chs;
    }
    if (idle & 1) {
        d->marker = (uint8_t)(last ^ 0xFF);
    } else if (!idle && take < n) {
        d->marker = 0;      /* zeros went out: DoP begins from nothing again */
        d->marked = 0;
    }
    d->rd += take;
    d->end_host = at + (uint64_t)((double)n * 1e9 / d->rate / d->ns_per_tick);
    os_unfair_lock_unlock(&d->lock);
    return noErr;
}

struct dac *dac_open(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                     int *refused)
{
    /* Without this, changes of the device wait for a run loop we do not have. */
    static int once;
    if (!once) {
        CFRunLoopRef none = NULL;
        set(kAudioObjectSystemObject, kAudioHardwarePropertyRunLoop, kAudioObjectPropertyScopeGlobal,
            sizeof(none), &none);
        once = 1;
    }
    *refused = 0;
    const AudioObjectID dev = find(name, 1);
    if (!dev) return NULL;
    char label[256];
    text(dev, kAudioObjectPropertyName, label, sizeof(label));
    const int has = out_channels(dev);
    if (has < channels) {
        fprintf(stderr, "ravenna-rx: \"%s\" has %d channels, and the stream %d\n", label, has, channels);
        *refused = 1;
        return NULL;
    }
    if (set_rate(dev, rate_hz) < 0) {
        fprintf(stderr, "ravenna-rx: \"%s\" does not run at %d Hz\n", label, rate_hz);
        *refused = 1;
        return NULL;
    }
    if (!all_float(dev)) {
        fprintf(stderr, "ravenna-rx: \"%s\" does not take 32-bit float from CoreAudio\n", label);
        return NULL;
    }

    struct dac *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->dev = dev;
    d->channels = channels;
    d->row = (size_t)channels * 3;
    d->rate = rate_hz;
    d->lock = OS_UNFAIR_LOCK_INIT;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    d->ns_per_tick = (double)tb.numer / (double)tb.denom;

    /* Asked for little at a time, CoreAudio leaves most of the queue to us,
     * and a short link offset stays possible. */
    const long queue = (long)((double)rate_hz * latency_us / 1e6);
    UInt32 period = (UInt32)(queue / PERIOD_PART);
    AudioValueRange range = { 0.0, 0.0 };
    if (period > PERIOD_MAX) period = PERIOD_MAX;
    if (get(dev, kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal,
            sizeof(range), &range) == noErr) {
        if (period < (UInt32)range.mMinimum) period = (UInt32)range.mMinimum;
        if (period > (UInt32)range.mMaximum) period = (UInt32)range.mMaximum;
    }
    set(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, sizeof(period), &period);
    get(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, sizeof(period), &period);
    d->cap = queue > 4 * (long)period ? queue : 4 * (long)period;
    d->latency = out_latency(dev);
    d->ring = calloc((size_t)d->cap, d->row);
    if (!d->ring) {
        free(d);
        return NULL;
    }
    /* It runs from now on, playing silence until there is something. */
    if (AudioDeviceCreateIOProcID(dev, on_io, d, &d->proc) != noErr || AudioDeviceStart(dev, d->proc) != noErr) {
        fprintf(stderr, "ravenna-rx: \"%s\" could not be started\n", label);
        dac_close(d);
        return NULL;
    }
    d->io_on = 1;
    fprintf(stderr, "ravenna-rx: \"%s\": %d of its %d channels at %d Hz, asked for %u frames at a time, "
                    "%.1f ms from there to the DAC\n",
            label, channels, has, rate_hz, (unsigned)period, (double)d->latency * 1e3 / rate_hz);
    *buf_frames = d->cap;
    return d;
}

struct dac *dac_open_dsd(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                         int *bytes, int *little)
{
    (void)name;
    (void)channels;
    (void)rate_hz;
    (void)latency_us;
    (void)buf_frames;
    (void)bytes;
    (void)little;
    return NULL;
}

long dac_write(struct dac *d, const uint8_t *p, size_t frames, size_t row)
{
    if (row != d->row) return -EINVAL;
    size_t done = 0;
    while (done < frames) {
        os_unfair_lock_lock(&d->lock);
        if (d->xrun) {
            os_unfair_lock_unlock(&d->lock);
            return -EPIPE;
        }
        const size_t room = (size_t)d->cap - (size_t)(d->wr - d->rd);
        const size_t n = frames - done < room ? frames - done : room;
        const size_t at = (size_t)(d->wr % (uint64_t)d->cap);
        const size_t first = n < (size_t)d->cap - at ? n : (size_t)d->cap - at;
        memcpy(d->ring + at * row, p + done * row, first * row);
        memcpy(d->ring, p + (done + first) * row, (n - first) * row);
        d->wr += n;
        const int running = d->running;
        os_unfair_lock_unlock(&d->lock);
        done += n;
        if (done == frames) break;
        if (!running) break;       /* nothing makes room */
        usleep(500);
    }
    return (long)done;
}

void dac_start(struct dac *d, int64_t late_ns)
{
    os_unfair_lock_lock(&d->lock);
    if (!d->xrun && !d->running) {
        d->running = 1;
        d->start_host = mach_absolute_time() - (uint64_t)((double)late_ns / d->ns_per_tick);
    }
    os_unfair_lock_unlock(&d->lock);
}

/* Frames queued, counting the ones CoreAudio has taken but the hardware has
 * not: a figure that falls steadily, not by a request's worth at a time. */
static int queued(struct dac *d, double *frames)
{
    os_unfair_lock_lock(&d->lock);
    const int ok = d->running && d->end_host != 0;
    const uint64_t fill = d->wr - d->rd, end = d->end_host;
    os_unfair_lock_unlock(&d->lock);
    if (!ok) return -1;
    const double ahead_ns = (double)(int64_t)(end - mach_absolute_time()) * d->ns_per_tick;
    if (ahead_ns < -STALE_NS) return -1;       /* CoreAudio has stopped asking */
    *frames = (double)fill + ahead_ns * 1e-9 * d->rate;
    return 0;
}

int dac_position(struct dac *d, long *avail, long *delay)
{
    double q;
    if (queued(d, &q) < 0) return -1;
    *delay = lround(q) + d->latency;
    *avail = d->cap - lround(q);
    return *delay >= 0 ? 0 : -1;
}

long dac_avail(struct dac *d)
{
    os_unfair_lock_lock(&d->lock);
    const long room = d->cap - (long)(d->wr - d->rd);
    os_unfair_lock_unlock(&d->lock);
    return room;
}

void dac_drain(struct dac *d)
{
    for (int ms = 0; ms < 3000; ms++) {
        os_unfair_lock_lock(&d->lock);
        const int more = d->running && d->wr != d->rd;
        os_unfair_lock_unlock(&d->lock);
        if (!more) break;
        usleep(1000);
    }
}

void dac_drop(struct dac *d)
{
    os_unfair_lock_lock(&d->lock);
    d->running = 0;
    d->rd = d->wr;
    os_unfair_lock_unlock(&d->lock);
}

void dac_prepare(struct dac *d)
{
    os_unfair_lock_lock(&d->lock);
    d->running = 0;
    d->xrun = 0;
    d->rd = d->wr;
    os_unfair_lock_unlock(&d->lock);
}

int dac_recover(struct dac *d, long err)
{
    (void)d;
    fprintf(stderr, "ravenna-rx: the output device: %s\n", strerror((int)-err));
    return -1;
}

void dac_close(struct dac *d)
{
    if (d->io_on) AudioDeviceStop(d->dev, d->proc);
    if (d->proc) AudioDeviceDestroyIOProcID(d->dev, d->proc);
    free(d->ring);
    free(d);
}
