/* Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
 * GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html) */
/* vad-test: loads the driver of the virtual audio device as the sound server
 * does, without installing it, and asks it what the server asks: rooms are
 * added and taken away, what is played into one comes back sample for
 * sample, and its clock runs faster when told to. The sound server itself,
 * and real programs playing, are not part of it.
 *
 * usage: vad-test AOImmersive.driver/Contents/MacOS/AOImmersive */

#include <CoreAudio/AudioServerPlugIn.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static int fails;
static void check(const char *what, bool ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

static AudioServerPlugInDriverRef drv;
static std::map<std::string, std::string> kept;

/* The sound server's side, as much as the driver uses. */
static OSStatus changed(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *) { return 0; }
static OSStatus copy_kept(AudioServerPlugInHostRef, CFStringRef key, CFPropertyListRef *out)
{
    char k[256];
    CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8);
    if (!kept.count(k)) return kAudioHardwareUnknownPropertyError;
    *out = CFStringCreateWithCString(nullptr, kept[k].c_str(), kCFStringEncodingUTF8);
    return 0;
}
static OSStatus write_kept(AudioServerPlugInHostRef, CFStringRef key, CFPropertyListRef value)
{
    char k[256], v[1024] = "";
    CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8);
    if (CFGetTypeID(value) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)value, v, sizeof(v), kCFStringEncodingUTF8);
    kept[k] = v;
    return 0;
}
static OSStatus delete_kept(AudioServerPlugInHostRef, CFStringRef) { return 0; }
static OSStatus reconfigure(AudioServerPlugInHostRef, AudioObjectID device, UInt64 action, void *info)
{
    return (*drv)->PerformDeviceConfigurationChange(drv, device, action, info);
}
static AudioServerPlugInHostInterface host = {changed, copy_kept, write_kept, delete_kept, reconfigure};

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector s, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
{
    return {s, scope, kAudioObjectPropertyElementMain};
}

static std::vector<AudioObjectID> ids(AudioObjectID of, AudioObjectPropertySelector s, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
{
    AudioObjectPropertyAddress a = addr(s, scope);
    UInt32 size = 0;
    if ((*drv)->GetPropertyDataSize(drv, of, 0, &a, 0, nullptr, &size) != 0) return {};
    std::vector<AudioObjectID> v(size / sizeof(AudioObjectID));
    UInt32 got = 0;
    if (size && (*drv)->GetPropertyData(drv, of, 0, &a, 0, nullptr, size, &got, v.data()) != 0) return {};
    v.resize(got / sizeof(AudioObjectID));
    return v;
}

static std::string text(AudioObjectID of, AudioObjectPropertySelector s)
{
    AudioObjectPropertyAddress a = addr(s);
    CFStringRef c = nullptr;
    UInt32 got = 0;
    if ((*drv)->GetPropertyData(drv, of, 0, &a, 0, nullptr, sizeof(c), &got, &c) != 0 || !c) return "?";
    char b[1024] = "";
    CFStringGetCString(c, b, sizeof(b), kCFStringEncodingUTF8);
    CFRelease(c);
    return b;
}

static OSStatus set_text(AudioObjectID of, AudioObjectPropertySelector s, const char *value)
{
    AudioObjectPropertyAddress a = addr(s);
    CFStringRef c = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    const OSStatus r = (*drv)->SetPropertyData(drv, of, 0, &a, 0, nullptr, sizeof(c), &c);
    CFRelease(c);
    return r;
}

/* The rooms, as "name:channels" in the driver's order, once it has made them. */
static std::string rooms_after(const char *list)
{
    set_text(kAudioObjectPlugInObject, 'aoir', list);
    usleep(300000);
    std::string out;
    for (AudioObjectID d : ids(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList)) {
        AudioObjectPropertyAddress a = addr(kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput);
        UInt32 size = 0, got = 0;
        (*drv)->GetPropertyDataSize(drv, d, 0, &a, 0, nullptr, &size);
        std::vector<char> b(size);
        (*drv)->GetPropertyData(drv, d, 0, &a, 0, nullptr, size, &got, b.data());
        const AudioChannelLayout *l = (const AudioChannelLayout *)b.data();
        out += (out.empty() ? "" : " ") + text(d, kAudioObjectPropertyName) + ":" + std::to_string(size ? l->mNumberChannelDescriptions : 0);
    }
    return out;
}

/* The seconds of the Mac's clock that one period of the device's takes. */
static double period_seconds(AudioObjectID device)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    Float64 sample = 0, first_sample = 0;
    UInt64 host_time = 0, first_host = 0, seed = 0;
    (*drv)->GetZeroTimeStamp(drv, device, 1, &first_sample, &first_host, &seed);
    sample = first_sample;
    for (int i = 0; i < 300 && sample == first_sample; i++) {      /* the start of a period */
        usleep(5000);
        (*drv)->GetZeroTimeStamp(drv, device, 1, &sample, &host_time, &seed);
    }
    first_sample = sample;
    first_host = host_time;
    for (int i = 0; i < 300 && sample == first_sample; i++) {
        usleep(5000);
        (*drv)->GetZeroTimeStamp(drv, device, 1, &sample, &host_time, &seed);
    }
    return (double)(host_time - first_host) * tb.numer / tb.denom * 1e-9 / ((sample - first_sample) / 16384.0);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: vad-test AOImmersive.driver/Contents/MacOS/AOImmersive\n");
        return 2;
    }
    void *lib = dlopen(argv[1], RTLD_NOW);
    void *(*factory)(CFAllocatorRef, CFUUIDRef) = lib ? (void *(*)(CFAllocatorRef, CFUUIDRef))dlsym(lib, "aoimmersive_vad") : nullptr;
    if (!factory) {
        fprintf(stderr, "vad-test: cannot load %s: %s\n", argv[1], dlerror());
        return 1;
    }
    kept["rooms"] = "attic=5.1";
    drv = (AudioServerPlugInDriverRef)factory(nullptr, kAudioServerPlugInTypeUUID);
    check("the driver loads and starts", drv && (*drv)->Initialize(drv, &host) == 0);
    usleep(300000);
    check("the rooms that were kept are there again", text(kAudioObjectPlugInObject, 'aoir') == "attic=5.1"
          && ids(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList).size() == 1);

    check("two rooms, each with its speakers", rooms_after("office=7.1.4;den=stereo") == "office:12 den:2" || rooms_after("office=7.1.4;den=stereo") == "den:2 office:12");
    check("they are kept", kept["rooms"] == "office=7.1.4;den=stereo");
    check("the list can be read", text(kAudioObjectPlugInObject, 'aoir') == "office=7.1.4;den=stereo");
    for (const char *bad : {"office=7.1.4;den=11.1", "Bad Name=stereo", "a=stereo;a=5.1", "office"})
        rooms_after(bad);
    check("a list that is wrong changes nothing", text(kAudioObjectPlugInObject, 'aoir') == "office=7.1.4;den=stereo" && kept["rooms"] == "office=7.1.4;den=stereo");

    AudioObjectID office = 0;
    for (AudioObjectID d : ids(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList))
        if (text(d, kAudioObjectPropertyName) == "office") office = d;
    check("a room's device says whose it is", office && text(office, kAudioDevicePropertyDeviceUID) == "AOImmersive:office"
          && text(office, kAudioObjectPropertyManufacturer) == "AOImmersive");
    {
        AudioObjectPropertyAddress a = addr(kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput);
        char b[1024] = {};
        UInt32 got = 0;
        (*drv)->GetPropertyData(drv, office, 0, &a, 0, nullptr, sizeof(b), &got, b);
        const AudioChannelLayout *l = (const AudioChannelLayout *)b;
        check("its speakers are named for programs that mix", l->mNumberChannelDescriptions == 12
              && l->mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Left
              && l->mChannelDescriptions[3].mChannelLabel == kAudioChannelLabel_LFEScreen
              && l->mChannelDescriptions[8].mChannelLabel == kAudioChannelLabel_VerticalHeightLeft
              && l->mChannelDescriptions[11].mChannelLabel == kAudioChannelLabel_TopBackRight);
    }

    const std::vector<AudioObjectID> out = ids(office, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    const std::vector<AudioObjectID> in = ids(office, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
    check("one stream each way", out.size() == 1 && in.size() == 1);
    if (out.size() == 1 && in.size() == 1) {
        AudioObjectPropertyAddress a = addr(kAudioStreamPropertyPhysicalFormat);
        AudioStreamBasicDescription f = {};
        UInt32 got = 0;
        (*drv)->GetPropertyData(drv, out[0], 0, &a, 0, nullptr, sizeof(f), &got, &f);
        check("32-bit float, 12 channels, 48 kHz", f.mSampleRate == 48000 && f.mChannelsPerFrame == 12 && f.mBitsPerChannel == 32
              && (f.mFormatFlags & kAudioFormatFlagIsFloat));

        AudioServerPlugInClientInfo client = {};
        client.mClientID = 1;
        client.mProcessID = getpid();
        check("a program can open it", (*drv)->AddDeviceClient(drv, office, &client) == 0 && (*drv)->StartIO(drv, office, 1) == 0);

        /* Every value of 24 bits is kept by a float; these are such values. */
        const UInt32 frames = 512, ch = 12;
        std::vector<float> played(frames * ch), heard(frames * ch, 9.0f);
        srand(7);
        for (auto &x : played) x = (float)((rand() % 16777216) - 8388608) / 8388608.0f;
        AudioServerPlugInIOCycleInfo cycle = {};
        bool same = true, silent = true;
        /* Across the end of the buffer too, which holds 65536 frames. */
        for (double at : {4096.0, 65536.0 - 100.0, 200000.0}) {
            cycle.mOutputTime.mSampleTime = at;
            cycle.mInputTime.mSampleTime = at;
            std::vector<float> copy = played;
            (*drv)->DoIOOperation(drv, office, out[0], 1, kAudioServerPlugInIOOperationWriteMix, frames, &cycle, copy.data(), nullptr);
            (*drv)->DoIOOperation(drv, office, in[0], 1, kAudioServerPlugInIOOperationReadInput, frames, &cycle, heard.data(), nullptr);
            same = same && memcmp(played.data(), heard.data(), frames * ch * 4) == 0;
        }
        check("what is played comes back sample for sample", same);
        for (double at : {200000.0 + 512.0, 200000.0 + 70000.0, 100.0}) {      /* not played yet, and too long ago */
            cycle.mInputTime.mSampleTime = at;
            std::fill(heard.begin(), heard.end(), 9.0f);
            (*drv)->DoIOOperation(drv, office, in[0], 1, kAudioServerPlugInIOOperationReadInput, frames, &cycle, heard.data(), nullptr);
            for (float x : heard) silent = silent && x == 0.0f;
        }
        check("what was not played is silence", silent);
        cycle.mInputTime.mSampleTime = 200000.0 + 256.0;
        (*drv)->DoIOOperation(drv, office, in[0], 1, kAudioServerPlugInIOOperationReadInput, frames, &cycle, heard.data(), nullptr);
        bool half = memcmp(&played[256 * ch], heard.data(), 256 * ch * 4) == 0;
        for (size_t i = 256 * ch; i < frames * ch; i++) half = half && heard[i] == 0.0f;
        check("and silence follows where the playing ends", half);

        const double usual = 16384.0 / 48000.0;
        const double plain = period_seconds(office);
        check("its clock is the Mac's", fabs(plain / usual - 1.0) < 20e-6);
        check("the speed can be set", set_text(office, 'aois', "5000") == 0 && fabs(atof(text(office, 'aois').c_str()) - 5000.0) < 1e-6);
        period_seconds(office);     /* the period in which it changed */
        const double fast = period_seconds(office);
        check("and then it runs that much faster", fabs(usual / fast - 1.005) < 20e-6);
        set_text(office, 'aois', "99999");
        check("no faster than one part in a hundred", fabs(atof(text(office, 'aois').c_str()) - 10000.0) < 1e-6);
        printf("    a period took %.6f s, then %.6f s; %.6f s is the rate's\n", plain, fast, usual);
        (*drv)->StopIO(drv, office, 1);
        (*drv)->RemoveDeviceClient(drv, office, &client);
    }

    check("a room is taken away, the other stays", rooms_after("den=stereo") == "den:2" && kept["rooms"] == "den=stereo");
    check("and all of them", rooms_after("") == "" && kept["rooms"] == "");
    printf("vad-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails ? 1 : 0;
}
