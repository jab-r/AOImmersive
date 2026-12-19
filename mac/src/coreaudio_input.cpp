/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "coreaudio_input.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

constexpr double PERIOD_S = 0.005;
constexpr double RING_S = 0.5;
constexpr double QUIET_S = 2.0;            /* nothing but zeros for this long: no program plays */
constexpr int STOPPED_MS = 500;            /* nothing comes: the device has changed or gone */
constexpr double LOOK_EVERY_S = 0.2;       /* at the rate the device is set to */
constexpr double STEER_EVERY_S = 0.1;
/* BlackHole's control goes from 0 to 1, and a sample lasts
 * 1 - (value - 0.5) / 50 of what it should; so 1 % either way. */
constexpr double PITCH_MID = 0.5, PITCH_PER_ONE = 50.0, STEER_MAX = 0.0095;
constexpr char ADJUSTABLE[] = "Internal Adjustable";
constexpr AudioObjectPropertySelector SPEED = 'aois';      /* of vad/vad.cpp: parts per million, as text */

constexpr AudioObjectPropertyScope GLOBAL = kAudioObjectPropertyScopeGlobal;
constexpr AudioObjectPropertyScope IN = kAudioObjectPropertyScopeInput;
constexpr AudioObjectPropertyScope OUT = kAudioObjectPropertyScopeOutput;

double seconds()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

bool get(AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, void *v, UInt32 size)
{
    const AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
    return AudioObjectGetPropertyData(o, &a, 0, nullptr, &size, v) == noErr;
}

bool set(AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, const void *v, UInt32 size)
{
    const AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
    return AudioObjectSetPropertyData(o, &a, 0, nullptr, size, v) == noErr;
}

/* A property whose length varies, as bytes; empty if there is none. */
std::vector<uint8_t> get_all(AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(o, &a, 0, nullptr, &size) != noErr || size == 0) return {};
    std::vector<uint8_t> v(size);
    if (AudioObjectGetPropertyData(o, &a, 0, nullptr, &size, v.data()) != noErr) return {};
    v.resize(size);
    return v;
}

std::vector<AudioObjectID> ids(AudioObjectID o, AudioObjectPropertySelector sel)
{
    const std::vector<uint8_t> raw = get_all(o, sel, GLOBAL);
    std::vector<AudioObjectID> v(raw.size() / sizeof(AudioObjectID));
    if (!v.empty()) memcpy(v.data(), raw.data(), v.size() * sizeof(AudioObjectID));
    return v;
}

std::string text(CFStringRef s)
{
    char b[256] = "";
    if (s) CFStringGetCString(s, b, sizeof(b), kCFStringEncodingUTF8);
    return b;
}

std::string text(AudioObjectID o, AudioObjectPropertySelector sel)
{
    CFStringRef s = nullptr;
    if (!get(o, sel, GLOBAL, &s, sizeof(s)) || !s) return "";
    const std::string v = text(s);
    CFRelease(s);
    return v;
}

/* The channels of each of the device's streams on one side. */
std::vector<int> buffers(AudioObjectID dev, AudioObjectPropertyScope scope)
{
    const std::vector<uint8_t> raw = get_all(dev, kAudioDevicePropertyStreamConfiguration, scope);
    std::vector<int> v;
    if (raw.size() < offsetof(AudioBufferList, mBuffers)) return v;
    const auto *l = reinterpret_cast<const AudioBufferList *>(raw.data());
    for (UInt32 i = 0; i < l->mNumberBuffers; i++) v.push_back((int)l->mBuffers[i].mNumberChannels);
    return v;
}

int total(const std::vector<int> &v)
{
    int n = 0;
    for (const int c : v) n += c;
    return n;
}

/* One of the device's controls, by its class; 0 if it has none. */
AudioObjectID control(AudioObjectID dev, AudioClassID cls, AudioObjectPropertyScope scope = GLOBAL)
{
    for (const AudioObjectID o : ids(dev, kAudioObjectPropertyOwnedObjects)) {
        AudioClassID c = 0;
        AudioObjectPropertyScope s = 0;
        if (!get(o, kAudioObjectPropertyClass, GLOBAL, &c, sizeof(c)) || c != cls) continue;
        if (scope == GLOBAL || (get(o, kAudioControlPropertyScope, GLOBAL, &s, sizeof(s)) && s == scope)) return o;
    }
    return 0;
}

/* What each channel of the device is, as Audio MIDI Setup's "Configure
 * Speakers" has it; empty if it does not say. */
std::vector<AudioChannelLabel> labels(AudioObjectID dev, AudioObjectPropertyScope scope)
{
    std::vector<uint8_t> raw = get_all(dev, kAudioDevicePropertyPreferredChannelLayout, scope);
    std::vector<AudioChannelLabel> v;
    if (raw.size() < offsetof(AudioChannelLayout, mChannelDescriptions)) return v;
    const auto *l = reinterpret_cast<const AudioChannelLayout *>(raw.data());
    if (l->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelBitmap) {
        /* The bits are those of a WAV file's mask, and the labels count them from 1. */
        for (UInt32 b = 0; b < 18; b++)
            if (l->mChannelBitmap >> b & 1u) v.push_back(b + 1);
        return v;
    }
    if (l->mChannelLayoutTag != kAudioChannelLayoutTag_UseChannelDescriptions) {
        const AudioChannelLayoutTag tag = l->mChannelLayoutTag;
        UInt32 size = 0;
        if (AudioFormatGetPropertyInfo(kAudioFormatProperty_ChannelLayoutForTag, sizeof(tag), &tag, &size) != noErr)
            return v;
        raw.assign(size, 0);
        if (AudioFormatGetProperty(kAudioFormatProperty_ChannelLayoutForTag, sizeof(tag), &tag, &size, raw.data()) != noErr
            || size < offsetof(AudioChannelLayout, mChannelDescriptions))
            return v;
        l = reinterpret_cast<const AudioChannelLayout *>(raw.data());
    }
    const size_t room = (raw.size() - offsetof(AudioChannelLayout, mChannelDescriptions)) / sizeof(AudioChannelDescription);
    for (UInt32 i = 0; i < l->mNumberChannelDescriptions && i < room; i++)
        v.push_back(l->mChannelDescriptions[i].mChannelLabel);
    return v;
}

/* The speakers this project has, by the bit each has in a WAV file's mask. */
const char *const SPEAKER[18] = {"L", "R", "C", "LFE", "Lrs", "Rrs", "Lw", "Rw", "", "Lss", "Rss",
                                 "", "Ltf", "", "Rtf", "Ltr", "", "Rtr"};

/* The bit of a channel in a WAV file's mask, or -1 if this project has no
 * such speaker. `direct`: the layout has surrounds beside the listener of
 * their own, so that the plain ones are behind. `two_tops`: its only height
 * speakers are the pair overhead, which a room plays from its front pair. */
int bit_of(AudioChannelLabel l, bool direct, bool two_tops)
{
    switch (l) {
    case kAudioChannelLabel_Left: return 0;
    case kAudioChannelLabel_Right: return 1;
    case kAudioChannelLabel_Center: case kAudioChannelLabel_Mono: return 2;
    case kAudioChannelLabel_LFEScreen: return 3;
    case kAudioChannelLabel_RearSurroundLeft: return 4;
    case kAudioChannelLabel_RearSurroundRight: return 5;
    case kAudioChannelLabel_LeftWide: case kAudioChannelLabel_LeftCenter: return 6;
    case kAudioChannelLabel_RightWide: case kAudioChannelLabel_RightCenter: return 7;
    case kAudioChannelLabel_LeftSurroundDirect: return 9;
    case kAudioChannelLabel_RightSurroundDirect: return 10;
    case kAudioChannelLabel_LeftSurround: return direct ? 4 : 9;
    case kAudioChannelLabel_RightSurround: return direct ? 5 : 10;
    case kAudioChannelLabel_VerticalHeightLeft: return 12;
    case kAudioChannelLabel_VerticalHeightRight: return 14;
    case kAudioChannelLabel_LeftTopMiddle: return two_tops ? 12 : -1;
    case kAudioChannelLabel_RightTopMiddle: return two_tops ? 14 : -1;
    case kAudioChannelLabel_TopBackLeft: case kAudioChannelLabel_LeftTopRear: return 15;
    case kAudioChannelLabel_TopBackRight: case kAudioChannelLabel_RightTopRear: return 17;
    default: return -1;
    }
}

bool has(const std::vector<AudioChannelLabel> &v, AudioChannelLabel l)
{
    return std::find(v.begin(), v.end(), l) != v.end();
}

/* Floats to 24 bits. What fits is copied bit for bit, and CoreAudio's
 * floats hold 24 bits as they are. Once a program has sent something finer
 * it is rounded, with TPDF dither, until the input is opened again. */
class to_l24 {
public:
    void run(const float *in, uint8_t *out, size_t samples)
    {
        for (size_t i = 0; i < samples; i++, out += 3) {
            const double y = (double)in[i] * 8388608.0;
            const int32_t v = !fine_ && y == std::floor(y) && std::fabs(y) < 8388608.0 ? (int32_t)y : round(y);
            out[0] = (uint8_t)(v >> 16);
            out[1] = (uint8_t)(v >> 8);
            out[2] = (uint8_t)v;
        }
    }

    bool rounded() const { return fine_; }

private:
    double uniform()
    {
        rng_ ^= rng_ << 13;
        rng_ ^= rng_ >> 17;
        rng_ ^= rng_ << 5;
        return rng_ / 4294967296.0;
    }

    int32_t round(double v)
    {
        fine_ = true;
        if (!std::isfinite(v)) return 0;
        return (int32_t)std::clamp(std::floor(v + uniform() - uniform() + 0.5), -8388608.0, 8388607.0);
    }

    bool fine_ = false;
    uint32_t rng_ = 0x2545F491u;
};

class coreaudio_input : public live_source {
public:
    ~coreaudio_input() override
    {
        stop();
        /* As it was found, for the programs that use it after this one. */
        if (ours_) set_speed(0.0);
        if (pitch_) {
            const Float32 mid = (Float32)PITCH_MID;
            set(pitch_, kAudioStereoPanControlPropertyValue, GLOBAL, &mid, sizeof(mid));
        }
        if (clock_ && was_adjustable_ == 0) set(clock_, kAudioSelectorControlPropertyCurrentItem, GLOBAL, &fixed_, sizeof(fixed_));
    }

    bool start(const std::string &name, std::string &err)
    {
        /* Without this, changes of the device wait for a run loop that this program does not have. */
        CFRunLoopRef none = nullptr;
        set(kAudioObjectSystemObject, kAudioHardwarePropertyRunLoop, GLOBAL, &none, sizeof(none));

        std::string there;
        for (const AudioObjectID d : ids(kAudioObjectSystemObject, kAudioHardwarePropertyDevices)) {
            if (total(buffers(d, IN)) == 0) continue;
            const std::string n = text(d, kAudioObjectPropertyName);
            if (n == name || text(d, kAudioDevicePropertyDeviceUID) == name) dev_ = d;
            there += (there.empty() ? "" : ", ") + n;
        }
        if (!dev_) {
            err = "no device \"" + name + "\" to take sound from; there are: " + there;
            return false;
        }
        name_ = text(dev_, kAudioObjectPropertyName);

        /* A room of the project's own virtual audio device (vad/vad.cpp)
         * says its speed in a property, and has no volume to turn it down. */
        const AudioObjectPropertyAddress speed = {SPEED, GLOBAL, kAudioObjectPropertyElementMain};
        ours_ = AudioObjectHasProperty(dev_, &speed);
        if (ours_) {
            set_speed(0.0);
            return true;
        }

        /* Of others, BlackHole: the clock whose speed can be set, and the
         * control that sets it, which is there only while that clock is chosen. */
        clock_ = control(dev_, kAudioClockSourceControlClassID);
        UInt32 adjustable = 0;
        bool found = false;
        if (clock_) {
            const std::vector<AudioObjectID> items = ids(clock_, kAudioSelectorControlPropertyAvailableItems);
            UInt32 now = 0;
            get(clock_, kAudioSelectorControlPropertyCurrentItem, GLOBAL, &now, sizeof(now));
            for (const UInt32 item : items) {
                const AudioObjectPropertyAddress a = {kAudioSelectorControlPropertyItemName, GLOBAL, kAudioObjectPropertyElementMain};
                CFStringRef s = nullptr;
                UInt32 size = sizeof(s);
                if (AudioObjectGetPropertyData(clock_, &a, sizeof(item), &item, &size, &s) != noErr || !s) continue;
                if (text(s) == ADJUSTABLE) {
                    adjustable = item;
                    found = true;
                } else {
                    fixed_ = item;
                }
                CFRelease(s);
            }
            was_adjustable_ = found && now == adjustable;
            if (found) set(clock_, kAudioSelectorControlPropertyCurrentItem, GLOBAL, &adjustable, sizeof(adjustable));
        }
        for (int i = 0; found && i < 20 && !(pitch_ = control(dev_, kAudioStereoPanControlClassID)); i++) usleep(50000);
        if (!pitch_) {
            err = name_ + " has no clock whose speed can be set, and only such a device can be made to follow "
                          "PTP. The rooms of install-vad.sh have one, and BlackHole from its version 0.5 on";
            clock_ = 0;
            return false;
        }
        steer(0.0);

        /* The device turns down what goes through it, and then it is not what the program sent. */
        bool turned = false;
        for (const AudioObjectPropertyScope scope : {IN, OUT}) {
            const AudioObjectID level = control(dev_, kAudioVolumeControlClassID, scope);
            const AudioObjectID mute = control(dev_, kAudioMuteControlClassID, scope);
            Float32 v = 1.0f;
            UInt32 m = 0;
            if (level && get(level, kAudioLevelControlPropertyScalarValue, GLOBAL, &v, sizeof(v)) && v != 1.0f) {
                const Float32 full = 1.0f;
                turned |= set(level, kAudioLevelControlPropertyScalarValue, GLOBAL, &full, sizeof(full));
            }
            if (mute && get(mute, kAudioBooleanControlPropertyValue, GLOBAL, &m, sizeof(m)) && m) {
                const UInt32 off = 0;
                turned |= set(mute, kAudioBooleanControlPropertyValue, GLOBAL, &off, sizeof(off));
            }
        }
        if (turned)
            printf("ravenna-tx: input: the volume of %s was not at its top; it is now, so that what "
                   "programs play goes through as it is\n", name_.c_str());
        return true;
    }

    bool playing(live_format &f, int ms) override
    {
        Float64 rate = 0.0;
        const std::vector<int> in = buffers(dev_, IN);
        const int channels = total(in);
        if (!get(dev_, kAudioDevicePropertyNominalSampleRate, GLOBAL, &rate, sizeof(rate)) || rate < 1.0 || channels == 0) {
            usleep((useconds_t)ms * 1000);
            return false;
        }
        /* Programs play into the output, so its speakers are the ones meant. */
        std::vector<AudioChannelLabel> l = labels(dev_, OUT);
        if (l.empty()) l = labels(dev_, IN);
        l.resize(std::min((size_t)channels, l.size()));
        const bool direct = has(l, kAudioChannelLabel_LeftSurroundDirect) || has(l, kAudioChannelLabel_RightSurroundDirect);
        const bool two_tops = !has(l, kAudioChannelLabel_VerticalHeightLeft) && !has(l, kAudioChannelLabel_TopBackLeft)
                           && !has(l, kAudioChannelLabel_LeftTopRear);
        int of_bit[18];
        std::fill(std::begin(of_bit), std::end(of_bit), -1);
        std::string unknown;
        int unknowns = 0;
        for (size_t c = 0; c < l.size(); c++) {
            const int b = bit_of(l[c], direct, two_tops);
            if (b >= 0 && of_bit[b] < 0) of_bit[b] = (int)c;
            else if (b < 0 && l[c] != kAudioChannelLabel_Unused && l[c] != kAudioChannelLabel_Unknown)
                unknown += (unknowns++ ? ", " : "") + std::to_string(c + 1);
        }
        pick_.clear();
        f.mask = 0;
        std::string named;
        for (int b = 0; b < 18; b++) {
            if (of_bit[b] < 0) continue;
            pick_.push_back(of_bit[b]);
            f.mask |= 1u << b;
            named += std::string(named.empty() ? "" : " ") + SPEAKER[b];
        }
        std::string note;
        /* A room of the virtual audio device with a middle pair overhead,
         * 7.1.6 or 9.1.6: a mask has no word for that pair, but the room's
         * channels are in the order of its streams, and all are taken. */
        if (ours_ && !two_tops && (has(l, kAudioChannelLabel_LeftTopMiddle) || has(l, kAudioChannelLabel_RightTopMiddle))) {
            pick_.clear();
            for (int c = 0; c < channels; c++) pick_.push_back(c);
            f.mask = 0;
            named = "the room's speakers, in their order";
            unknown.clear();
        }
        if (pick_.empty()) {
            /* Not said: as a program would play to two speakers, or to one. */
            for (int c = 0; c < std::min(channels, 2); c++) pick_.push_back(c);
            f.mask = channels >= 2 ? 0x3u : 0x4u;
            named = channels >= 2 ? "L R" : "C";
            note = "its speakers are not named, so its first channels are taken; \"Configure Speakers\" in "
                   "Audio MIDI Setup names them";
        } else if (!unknown.empty()) {
            note = unknowns == 1 ? "its channel " + unknown + " is for a speaker that cannot be sent from an input, and is left out"
                                 : "its channels " + unknown + " are for speakers that cannot be sent from an input, and are left out";
        }
        if (note != noted_) {
            noted_ = note;
            if (!note.empty()) printf("ravenna-tx: input: %s: %s\n", name_.c_str(), note.c_str());
            fflush(stdout);
        }
        in_ = in;
        f.rate_hz = (int)std::lround(rate);
        f.channels = (int)pick_.size();
        f.dsd = false;
        f.sample = "whatever plays into " + name_ + ": " + std::to_string(f.rate_hz) + " Hz, " + std::to_string(f.channels)
                 + " of its " + std::to_string(channels) + " channels (" + named + ")";
        /* A device is there whether or not a program plays to it, and gives
         * zeros when none does: a program plays when there is anything else. */
        std::string err;
        if (!listen(f.rate_hz, err)) {
            if (err != refused_) fprintf(stderr, "ravenna-tx: input: %s\n", err.c_str());
            refused_ = err;
            usleep((useconds_t)ms * 1000);
            return false;
        }
        refused_.clear();
        for (int waited = 0; !sounds(); waited += 5) {
            if (waited >= ms) return false;
            usleep(5000);
        }
        return true;
    }

    /* Listens to the device from now on, whether or not anything is taken:
     * what a program begins with is then there when it is asked for. */
    bool listen(long rate, std::string &err)
    {
        if (proc_ && rate == rate_ && pick_ == heard_pick_ && in_ == heard_in_) return true;
        stop();
        rate_ = rate;
        const std::vector<uint8_t> streams = get_all(dev_, kAudioDevicePropertyStreams, IN);
        for (size_t i = 0; i + sizeof(AudioObjectID) <= streams.size(); i += sizeof(AudioObjectID)) {
            AudioObjectID s;
            AudioStreamBasicDescription d{};
            memcpy(&s, streams.data() + i, sizeof(s));
            if (!get(s, kAudioStreamPropertyVirtualFormat, GLOBAL, &d, sizeof(d))) continue;
            if (d.mFormatID != kAudioFormatLinearPCM || !(d.mFormatFlags & kAudioFormatFlagIsFloat) || d.mBitsPerChannel != 32
                || (d.mFormatFlags & kAudioFormatFlagIsBigEndian)) {
                err = name_ + " does not give 32-bit float, which every device should";
                return false;
            }
        }
        /* Where each channel taken is: its stream, and its place in a frame of that. */
        where_.clear();
        for (const int c : pick_) {
            int b = 0, at = c;
            while (b < (int)in_.size() && at >= in_[(size_t)b]) at -= in_[(size_t)b++];
            if (b == (int)in_.size()) {
                err = name_ + " has changed";
                return false;
            }
            where_.push_back({b, at});
        }
        period_ = std::max(16L, std::lround(PERIOD_S * rate_));
        AudioValueRange range{};
        if (get(dev_, kAudioDevicePropertyBufferFrameSizeRange, GLOBAL, &range, sizeof(range)))
            period_ = (long)std::clamp((double)period_, range.mMinimum, range.mMaximum);
        UInt32 frames = (UInt32)period_;
        set(dev_, kAudioDevicePropertyBufferFrameSize, GLOBAL, &frames, sizeof(frames));
        if (get(dev_, kAudioDevicePropertyBufferFrameSize, GLOBAL, &frames, sizeof(frames))) period_ = (long)frames;

        cap_ = (uint64_t)std::max(RING_S * rate_, 4.0 * (double)period_);
        ring_.assign((size_t)cap_ * pick_.size(), 0.0f);
        quiet_ = (uint64_t)(QUIET_S * rate_);
        written_.store(0);
        taken_.store(0);
        sound_at_.store(0);
        began_.store(0);
        read_ = closed_at_ = 0;
        lost_.store(0);
        told_lost_ = 0;
        heard_pick_ = pick_;
        heard_in_ = in_;
        if (AudioDeviceCreateIOProcID(dev_, on_io, this, &proc_) != noErr || !proc_) {
            proc_ = nullptr;
            err = name_ + " cannot be listened to";
            return false;
        }
        if (AudioDeviceStart(dev_, proc_) != noErr) {
            err = name_ + " cannot be started";
            stop();
            return false;
        }
        return true;
    }

    bool open(const live_format &f, std::string &err) override
    {
        close();
        if (!listen(f.rate_hz, err)) return false;
        /* From where the sound began, or where the last taking ended; no
         * further back than is sure to be there still. */
        const uint64_t w = written_.load(std::memory_order_acquire);
        read_ = std::max({began_.load(std::memory_order_acquire), closed_at_, w > cap_ / 2 ? w - cap_ / 2 : 0});
        taken_.store(read_, std::memory_order_release);
        lost_.store(0);
        told_lost_ = 0;
        convert_ = to_l24();
        told_ = false;
        looked_ = seconds();
        open_.store(true, std::memory_order_release);
        return true;
    }

    long read(uint8_t *out, long max) override
    {
        if (!proc_ || !open_.load(std::memory_order_relaxed) || max <= 0) return -1;
        /* Zeros for long enough: the program has stopped. The device is listened to still. */
        if (read_ >= sound_at_.load(std::memory_order_acquire) + quiet_) return 0;
        /* A few milliseconds of it at a time, as it comes. */
        const uint64_t want = (uint64_t)std::min(max, period_);
        uint64_t have = 0;
        for (int waited = 0; (have = written_.load(std::memory_order_acquire) - read_) < want; waited++) {
            if (waited >= STOPPED_MS) return 0;
            usleep(1000);
        }
        const double now = seconds();
        if (now - looked_ >= LOOK_EVERY_S) {
            /* Set to another rate, it is for another feed. */
            looked_ = now;
            Float64 rate = 0.0;
            if (!get(dev_, kAudioDevicePropertyNominalSampleRate, GLOBAL, &rate, sizeof(rate)) || std::lround(rate) != rate_) return 0;
            const uint64_t lost = lost_.load();
            if (lost != told_lost_) {
                fprintf(stderr, "ravenna-tx: input: this machine was too slow; %llu frames of it are missing\n",
                        (unsigned long long)(lost - told_lost_));
                told_lost_ = lost;
            }
        }
        const uint64_t n = std::min(have, (uint64_t)max);
        const size_t ch = pick_.size();
        const uint64_t at = read_ % cap_, first = std::min(n, cap_ - at);
        convert_.run(ring_.data() + at * ch, out, (size_t)first * ch);
        convert_.run(ring_.data(), out + first * ch * 3, (size_t)(n - first) * ch);
        read_ += n;
        taken_.store(read_, std::memory_order_release);
        if (convert_.rounded() && !told_) {
            told_ = true;
            printf("ravenna-tx: input: it has more than 24 bits and is rounded, with dither\n");
            fflush(stdout);
        }
        return (long)n;
    }

    /* Nothing is taken from here on; the device is listened to still. */
    void close() override
    {
        if (!open_.load(std::memory_order_relaxed)) return;
        closed_at_ = read_;
        open_.store(false, std::memory_order_release);
    }

    /* A room of the project's own device is slowed by the one part in a
     * hundred that its clock gives, and what is too much in the buffer is
     * used up over some minutes with nothing left out: the first seconds of
     * what a program plays after a silence are of that kind. Another
     * device's clock is not ours to hold back for so long. */
    bool can_slow() const override { return ours_; }

    void steer(double ppm) override
    {
        const double now = seconds();
        if (now - steered_ < STEER_EVERY_S) return;
        steered_ = now;
        /* Faster is a shorter sample. */
        const double x = std::clamp(ppm * 1e-6, -STEER_MAX, STEER_MAX);
        if (ours_) {
            set_speed(x * 1e6);
            return;
        }
        const Float32 value = (Float32)(PITCH_MID + PITCH_PER_ONE * x / (1.0 + x));
        if (value == value_) return;
        if (set(pitch_, kAudioStereoPanControlPropertyValue, GLOBAL, &value, sizeof(value))) value_ = value;
    }

private:
    void stop()
    {
        open_.store(false, std::memory_order_release);
        if (!proc_) return;
        AudioDeviceStop(dev_, proc_);
        AudioDeviceDestroyIOProcID(dev_, proc_);
        proc_ = nullptr;
    }

    /* Something other than zeros came within the last seconds. */
    bool sounds() const
    {
        const uint64_t s = sound_at_.load(std::memory_order_acquire);
        return s != 0 && written_.load(std::memory_order_acquire) - s < quiet_;
    }

    void set_speed(double ppm)
    {
        char b[40];
        snprintf(b, sizeof(b), "%.3f", ppm);
        CFStringRef s = CFStringCreateWithCString(nullptr, b, kCFStringEncodingUTF8);
        set(dev_, SPEED, GLOBAL, &s, sizeof(s));
        CFRelease(s);
    }

    struct place {
        int buffer, at;
    };

    static OSStatus on_io(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *in, const AudioTimeStamp *,
                          AudioBufferList *, const AudioTimeStamp *, void *ctx)
    {
        auto *self = static_cast<coreaudio_input *>(ctx);
        if (in->mNumberBuffers == 0 || in->mBuffers[0].mNumberChannels == 0) return noErr;
        const uint64_t frames = in->mBuffers[0].mDataByteSize / (in->mBuffers[0].mNumberChannels * sizeof(float));
        const size_t ch = self->where_.size();
        const uint64_t w = self->written_.load(std::memory_order_relaxed);
        /* While nothing is taken, the oldest is written over. */
        const uint64_t space = self->open_.load(std::memory_order_acquire)
                             ? self->cap_ - (w - self->taken_.load(std::memory_order_acquire)) : self->cap_;
        const uint64_t n = std::min(frames, space);
        bool sound = false;
        for (size_t c = 0; c < ch; c++) {
            const place p = self->where_[c];
            const AudioBuffer *b = (UInt32)p.buffer < in->mNumberBuffers ? &in->mBuffers[p.buffer] : nullptr;
            const bool there = b && b->mData && (UInt32)p.at < b->mNumberChannels
                            && b->mDataByteSize >= frames * b->mNumberChannels * sizeof(float);
            const float *from = there ? static_cast<const float *>(b->mData) + p.at : nullptr;
            const size_t step = there ? b->mNumberChannels : 0;
            uint64_t at = w % self->cap_;
            for (uint64_t i = 0; i < n; i++) {
                const float v = from ? from[(size_t)i * step] : 0.0f;
                self->ring_[(size_t)at * ch + c] = v;
                if (v != 0.0f) sound = true;
                if (++at == self->cap_) at = 0;
            }
        }
        if (sound) {
            if (w > self->sound_at_.load(std::memory_order_relaxed) + self->quiet_) self->began_.store(w, std::memory_order_release);
            self->sound_at_.store(w + n, std::memory_order_release);
        }
        self->written_.store(w + n, std::memory_order_release);
        if (n < frames) self->lost_.fetch_add(frames - n, std::memory_order_relaxed);
        return noErr;
    }

    AudioObjectID dev_ = 0, clock_ = 0, pitch_ = 0;
    bool ours_ = false;
    UInt32 fixed_ = 0;
    int was_adjustable_ = 0;
    std::string name_, noted_, refused_;
    std::vector<int> in_, pick_;       /* channels of each stream; the device's channel for each one sent */
    std::vector<int> heard_in_, heard_pick_;   /* those that are listened to */
    std::vector<place> where_;
    AudioDeviceIOProcID proc_ = nullptr;
    long rate_ = 0, period_ = 0;
    uint64_t cap_ = 1, read_ = 0, told_lost_ = 0, quiet_ = 0, closed_at_ = 0;
    std::atomic<bool> open_{false};    /* it is taken, not only listened to */
    std::atomic<uint64_t> sound_at_{0}, began_{0};     /* after the last frame that was not zeros; where such began */
    std::vector<float> ring_;          /* frames of the channels taken */
    std::atomic<uint64_t> written_{0}, taken_{0}, lost_{0};
    to_l24 convert_;
    bool told_ = false;
    double looked_ = 0.0, steered_ = -1.0;
    Float32 value_ = -1.0f;
};

}  // namespace

std::unique_ptr<live_source> coreaudio_input_open(const std::string &device, std::string &err)
{
    auto in = std::make_unique<coreaudio_input>();
    if (!in->start(device, err)) return nullptr;
    return in;
}
