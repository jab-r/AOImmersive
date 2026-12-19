/* Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
 * GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html) */
/* The AOImmersive virtual audio device (a virtual sound card) for macOS: one
 * sound device for each room, named after it and with the room's speakers.
 * What programs play into a room's device comes back out of it, sample for
 * sample, for ravenna-tx --input to send.
 *
 * It is one driver, installed once (install-vad.sh). Rooms are added and
 * taken away while it runs, by setting the property 'aoir' of the plug-in to
 * a list such as "office=7.1.4;den=stereo"; the list is kept by the sound
 * server, so the rooms are there again after a restart. A device's property
 * 'aois' is how much faster than the Mac's own clock it runs, in parts per
 * million: the sender sets it to keep the device in step with PTP. It adds
 * no volume control, which would change the samples.
 *
 * Built on libASPL. How a loopback's buffer is kept follows BlackHole
 * (https://github.com/ExistentialAudio/BlackHole), whose devices ravenna-tx
 * can take as well. */

#include <aspl/Driver.hpp>

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

const AudioObjectPropertySelector ROOMS = 'aoir';
const AudioObjectPropertySelector SPEED = 'aois';
const double MAX_PPM = 10000.0;
const UInt32 RING = 65536;      /* frames */
const UInt32 RATES[] = {44100, 48000, 88200, 96000, 176400, 192000};
const size_t MAX_ROOMS = 16;

struct speaker {
    const char *name;
    AudioChannelLabel label;
};

/* The names of sender/src/speakers.cpp, and what macOS calls them. Programs
 * such as Music mix for the speakers a device says it has. */
const speaker SPEAKERS[] = {
    {"L", kAudioChannelLabel_Left}, {"R", kAudioChannelLabel_Right}, {"C", kAudioChannelLabel_Center},
    {"LFE", kAudioChannelLabel_LFEScreen}, {"Lss", kAudioChannelLabel_LeftSurround},
    {"Rss", kAudioChannelLabel_RightSurround}, {"Lrs", kAudioChannelLabel_RearSurroundLeft},
    {"Rrs", kAudioChannelLabel_RearSurroundRight}, {"Lw", kAudioChannelLabel_LeftWide},
    {"Rw", kAudioChannelLabel_RightWide}, {"Ltf", kAudioChannelLabel_VerticalHeightLeft},
    {"Rtf", kAudioChannelLabel_VerticalHeightRight}, {"Ltm", kAudioChannelLabel_LeftTopMiddle},
    {"Rtm", kAudioChannelLabel_RightTopMiddle}, {"Ltr", kAudioChannelLabel_TopBackLeft},
    {"Rtr", kAudioChannelLabel_TopBackRight},
};

std::vector<std::string> layout_speakers(const std::string &layout)
{
    if (layout == "9.1.6") return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Lw", "Rw", "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr"};
    if (layout == "7.1.6") return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr"};
    if (layout == "7.1.4") return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Ltf", "Rtf", "Ltr", "Rtr"};
    if (layout == "7.1") return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs"};
    if (layout == "5.1") return {"L", "R", "C", "LFE", "Lss", "Rss"};
    if (layout == "quad") return {"L", "R", "Lss", "Rss"};
    if (layout == "stereo") return {"L", "R"};
    return {};
}

/* Letters and digits, beginning with a letter, 15 at most: as on Linux. */
bool room_name_ok(const std::string &s)
{
    if (s.empty() || s.size() > 15 || !isalpha((unsigned char)s[0])) return false;
    for (char c : s)
        if (!isalnum((unsigned char)c)) return false;
    return true;
}

/* "office=7.1.4;den=stereo" into names and layouts; false if any of it is wrong. */
bool parse_rooms(const std::string &text, std::vector<std::pair<std::string, std::string>> &out)
{
    out.clear();
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find(';', at);
        if (end == std::string::npos) end = text.size();
        const std::string one = text.substr(at, end - at);
        at = end + 1;
        if (one.empty()) continue;
        const size_t eq = one.find('=');
        if (eq == std::string::npos) return false;
        const std::string name = one.substr(0, eq), layout = one.substr(eq + 1);
        if (!room_name_ok(name) || layout_speakers(layout).empty()) return false;
        for (const auto &r : out)
            if (r.first == name) return false;
        out.emplace_back(name, layout);
    }
    return out.size() <= MAX_ROOMS;
}

std::string from_cf(CFStringRef s)
{
    char b[1024];
    if (!s || CFGetTypeID(s) != CFStringGetTypeID() || !CFStringGetCString(s, b, sizeof(b), kCFStringEncodingUTF8)) return "";
    return b;
}

CFStringRef to_cf(const std::string &s)
{
    return CFStringCreateWithCString(kCFAllocatorDefault, s.c_str(), kCFStringEncodingUTF8);
}

AudioStreamBasicDescription format_of(UInt32 rate, UInt32 channels)
{
    AudioStreamBasicDescription f = {};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBitsPerChannel = 32;
    f.mChannelsPerFrame = channels;
    f.mBytesPerFrame = 4 * channels;
    f.mFramesPerPacket = 1;
    f.mBytesPerPacket = 4 * channels;
    return f;
}

/* What is played, kept by its sample time until it is read. */
class loop : public aspl::ControlRequestHandler, public aspl::IORequestHandler {
public:
    explicit loop(UInt32 channels) : channels_(channels), ring_((size_t)RING * channels, 0.0f) {}

    OSStatus OnStartIO() override
    {
        std::fill(ring_.begin(), ring_.end(), 0.0f);
        written_.store(0.0, std::memory_order_relaxed);
        return kAudioHardwareNoError;
    }

    void OnWriteMixedOutput(const std::shared_ptr<aspl::Stream> &, Float64, Float64 timestamp, const void *bytes,
                            UInt32 count) override
    {
        const UInt32 frames = count / (4 * channels_);
        if (timestamp < 0 || frames > RING) return;
        copy((UInt64)timestamp, frames, [&](size_t ring_at, size_t done, size_t n) {
            memcpy(&ring_[ring_at * channels_], (const char *)bytes + done * 4 * channels_, n * 4 * channels_);
        });
        written_.store(timestamp + frames, std::memory_order_release);
    }

    void OnReadClientInput(const std::shared_ptr<aspl::Client> &, const std::shared_ptr<aspl::Stream> &, Float64,
                           Float64 timestamp, void *bytes, UInt32 count) override
    {
        const UInt32 frames = count / (4 * channels_);
        const double written = written_.load(std::memory_order_acquire);
        /* Nothing was played for these frames, or it was too long ago. */
        if (timestamp < 0 || frames > RING || timestamp >= written || timestamp + RING < written) {
            memset(bytes, 0, count);
            return;
        }
        copy((UInt64)timestamp, frames, [&](size_t ring_at, size_t done, size_t n) {
            memcpy((char *)bytes + done * 4 * channels_, &ring_[ring_at * channels_], n * 4 * channels_);
        });
        if (timestamp + frames > written) {
            const size_t have = (size_t)(written - timestamp);
            memset((char *)bytes + have * 4 * channels_, 0, (frames - have) * 4 * channels_);
        }
    }

private:
    template <typename F> void copy(UInt64 at, UInt32 frames, F f)
    {
        const size_t first = (size_t)(at % RING);
        const size_t n = std::min<size_t>(frames, RING - first);
        f(first, 0, n);
        if (n < frames) f(0, n, frames - n);
    }

    const UInt32 channels_;
    std::vector<float> ring_;
    std::atomic<double> written_{0.0};      /* the sample time after the last frame played */
};

class room_device : public aspl::Device {
public:
    room_device(std::shared_ptr<const aspl::Context> context, const aspl::DeviceParameters &params)
        : aspl::Device(std::move(context), params)
    {
        RegisterCustomProperty(
            SPEED, std::function<CFStringRef()>([this] { return to_cf(std::to_string(ppm_.load())); }),
            std::function<void(CFStringRef)>([this](CFStringRef v) {
                const double x = atof(from_cf(v).c_str());
                if (std::isfinite(x)) ppm_.store(std::max(-MAX_PPM, std::min(MAX_PPM, x)));
            }));
    }

protected:
    OSStatus StartIOImpl(UInt32 client, UInt32 start_count) override
    {
        const OSStatus status = aspl::Device::StartIOImpl(client, start_count);
        if (status == kAudioHardwareNoError && start_count == 0) {
            period_host_ = (double)mach_absolute_time();
            periods_ = 0;
        }
        return status;
    }

    /* The clock of the device: the Mac's, made faster or slower by 'aois'. */
    OSStatus GetZeroTimeStampImpl(UInt32, Float64 *sample_time, UInt64 *host_time, UInt64 *seed) override
    {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        const double ticks_per_second = 1e9 * (double)tb.denom / (double)tb.numer;
        const double frames = GetZeroTimeStampPeriod();
        const double now = (double)mach_absolute_time();
        for (;;) {
            const double period = ticks_per_second * frames / (GetNominalSampleRate() * (1.0 + ppm_.load() * 1e-6));
            if (now < period_host_ + period) break;
            period_host_ += period;
            periods_++;
        }
        *sample_time = (double)periods_ * frames;
        *host_time = (UInt64)period_host_;
        *seed = 1;
        return kAudioHardwareNoError;
    }

    /* The streams say the rate too. */
    OSStatus SetNominalSampleRateImpl(Float64 rate) override
    {
        const OSStatus status = aspl::Device::SetNominalSampleRateImpl(rate);
        if (status != kAudioHardwareNoError) return status;
        for (auto dir : {aspl::Direction::Output, aspl::Direction::Input}) {
            if (auto s = GetStreamByIndex(dir, 0)) {
                AudioStreamBasicDescription f = s->GetPhysicalFormat();
                f.mSampleRate = rate;
                s->SetPhysicalFormatAsync(f);
            }
        }
        return status;
    }

private:
    std::atomic<double> ppm_{0.0};
    double period_host_ = 0;
    UInt64 periods_ = 0;
};

std::shared_ptr<room_device> make_room(const std::shared_ptr<aspl::Context> &context, const std::string &name,
                                       const std::string &layout)
{
    const std::vector<std::string> speakers = layout_speakers(layout);
    const UInt32 channels = (UInt32)speakers.size();

    aspl::DeviceParameters p;
    p.Name = name;
    p.Manufacturer = "AOImmersive";
    p.DeviceUID = "AOImmersive:" + name;
    p.ModelUID = "AOImmersive:room:" + layout;
    p.SampleRate = 48000;
    p.ChannelCount = channels;
    p.EnableMixing = true;
    p.ZeroTimeStampPeriod = 16384;
    p.CanBeDefaultForSystemSounds = false;      /* a room is not where alerts belong */
    auto device = std::make_shared<room_device>(context, p);

    std::vector<AudioValueRange> rates;
    std::vector<AudioStreamRangedDescription> formats;
    for (UInt32 r : RATES) {
        rates.push_back({(Float64)r, (Float64)r});
        AudioStreamRangedDescription d = {};
        d.mFormat = format_of(r, channels);
        d.mSampleRateRange = {(Float64)r, (Float64)r};
        formats.push_back(d);
    }
    device->SetAvailableSampleRatesAsync(rates);

    std::vector<AudioChannelDescription> described;
    for (const auto &s : speakers) {
        AudioChannelDescription d = {};
        d.mChannelLabel = kAudioChannelLabel_Unknown;
        for (const auto &k : SPEAKERS)
            if (s == k.name) d.mChannelLabel = k.label;
        described.push_back(d);
    }
    device->SetPreferredChannelsAsync(described);

    for (auto dir : {aspl::Direction::Output, aspl::Direction::Input}) {
        aspl::StreamParameters sp;
        sp.Direction = dir;
        sp.Format = format_of(p.SampleRate, channels);
        auto stream = device->AddStreamAsync(sp);
        stream->SetAvailablePhysicalFormatsAsync(formats);
        stream->SetAvailableVirtualFormatsAsync(formats);
    }

    auto l = std::make_shared<loop>(channels);
    device->SetControlHandler(l);
    device->SetIOHandler(l);
    return device;
}

class rooms_plugin : public aspl::Plugin {
public:
    rooms_plugin(std::shared_ptr<aspl::Context> context, const aspl::PluginParameters &params)
        : aspl::Plugin(context, params), context_(std::move(context)),
          queue_(dispatch_queue_create("org.aoimmersive.vad.rooms", DISPATCH_QUEUE_SERIAL))
    {
        RegisterCustomProperty(ROOMS, std::function<CFStringRef()>([this] {
                                   std::lock_guard<std::mutex> lock(mutex_);
                                   return to_cf(said_);
                               }),
                               std::function<void(CFStringRef)>([this](CFStringRef v) { set(from_cf(v), true); }));
    }

    void set_storage(std::shared_ptr<aspl::Storage> storage) { storage_ = std::move(storage); }

    /* A list that is wrong changes nothing. The devices are made and taken
     * away apart from the request that asks for it. */
    void set(const std::string &text, bool keep)
    {
        std::vector<std::pair<std::string, std::string>> want;
        if (!parse_rooms(text, want)) return;
        dispatch_async(queue_, ^{
          std::string said;
          for (const auto &w : want) said += (said.empty() ? "" : ";") + w.first + "=" + w.second;
          for (auto it = devices_.begin(); it != devices_.end();) {
              bool stays = false;
              for (const auto &w : want) stays = stays || (w.first + "=" + w.second == it->first);
              if (stays) {
                  ++it;
              } else {
                  RemoveDevice(it->second);
                  it = devices_.erase(it);
              }
          }
          for (const auto &w : want) {
              const std::string key = w.first + "=" + w.second;
              if (devices_.count(key)) continue;
              auto d = make_room(context_, w.first, w.second);
              devices_[key] = d;
              AddDevice(d);
          }
          {
              std::lock_guard<std::mutex> lock(mutex_);
              said_ = said;
          }
          if (keep && storage_) storage_->WriteString("rooms", said);
        });
    }

private:
    std::shared_ptr<aspl::Context> context_;
    std::shared_ptr<aspl::Storage> storage_;
    dispatch_queue_t queue_;
    std::mutex mutex_;
    std::string said_;
    std::map<std::string, std::shared_ptr<room_device>> devices_;   /* by "name=layout"; the queue's */
};

/* The sound server's storage can be read only once the driver is initialized. */
class starter : public aspl::DriverRequestHandler {
public:
    std::weak_ptr<aspl::Driver> driver;
    std::shared_ptr<rooms_plugin> plugin;

    OSStatus OnInitialize() override
    {
        if (auto d = driver.lock()) {
            auto storage = d->GetStorage();
            plugin->set_storage(storage);
            const auto kept = storage->ReadString("rooms");
            if (kept.second) plugin->set(kept.first, false);
        }
        return kAudioHardwareNoError;
    }
};

std::shared_ptr<aspl::Driver> make_driver()
{
    auto context = std::make_shared<aspl::Context>();
    aspl::PluginParameters pp;
    pp.Manufacturer = "AOImmersive";
    auto plugin = std::make_shared<rooms_plugin>(context, pp);
    auto driver = std::make_shared<aspl::Driver>(context, plugin);
    auto s = std::make_shared<starter>();
    s->driver = driver;
    s->plugin = plugin;
    driver->SetDriverHandler(s);
    return driver;
}

}  // namespace

extern "C" void *aoimmersive_vad(CFAllocatorRef, CFUUIDRef type)
{
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return nullptr;
    static std::shared_ptr<aspl::Driver> driver = make_driver();
    return driver->GetReference();
}
