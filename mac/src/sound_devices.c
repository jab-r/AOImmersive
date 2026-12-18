/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* sound-devices: what the page of ravenna-control needs to know of this
 * Mac's sound devices, and the two things it changes.
 *
 *   sound-devices                   the devices, as a JSON array
 *   sound-devices output NAME       programs play to this device from now on
 *   sound-devices volume NAME 0..1  the volume of a device's output
 *   sound-devices rooms             the rooms of the virtual audio device (install-vad.sh), such as "office=7.1.4;den=stereo"
 *   sound-devices rooms LIST        make them these, adding and taking away devices; "" for none
 *
 * NAME is a device's name as Audio MIDI Setup shows it, or its UID. */

#include <CoreAudio/CoreAudio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GLOBAL kAudioObjectPropertyScopeGlobal
#define OUT    kAudioObjectPropertyScopeOutput
#define IN     kAudioObjectPropertyScopeInput

static int get(AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 element,
               void *v, UInt32 size)
{
    const AudioObjectPropertyAddress a = { sel, scope, element };
    return AudioObjectGetPropertyData(o, &a, 0, NULL, &size, v) == noErr;
}

static void text(AudioObjectID o, AudioObjectPropertySelector sel, char *out, size_t n)
{
    CFStringRef s = NULL;
    out[0] = 0;
    if (!get(o, sel, GLOBAL, 0, &s, sizeof(s)) || !s) return;
    CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8);
    CFRelease(s);
}

static int channels(AudioObjectID dev, AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyAddress a = { kAudioDevicePropertyStreamConfiguration, scope, 0 };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) != noErr || size == 0) return 0;
    AudioBufferList *l = malloc(size);
    int n = 0;
    if (l && AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, l) == noErr)
        for (UInt32 i = 0; i < l->mNumberBuffers; i++) n += (int)l->mBuffers[i].mNumberChannels;
    free(l);
    return n;
}

/* The devices there are; the caller frees them. */
static AudioObjectID *devices(UInt32 *n)
{
    const AudioObjectPropertyAddress a = { kAudioHardwarePropertyDevices, GLOBAL, 0 };
    UInt32 size = 0;
    *n = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size) != noErr) return NULL;
    AudioObjectID *ids = malloc(size ? size : 1);
    if (!ids || AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids) != noErr) {
        free(ids);
        return NULL;
    }
    *n = size / (UInt32)sizeof(ids[0]);
    return ids;
}

static AudioObjectID find(const char *name)
{
    UInt32 n;
    AudioObjectID *ids = devices(&n), found = 0;
    for (UInt32 i = 0; i < n && !found; i++) {
        char s[256], uid[256];
        text(ids[i], kAudioObjectPropertyName, s, sizeof(s));
        text(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        if (strcmp(s, name) == 0 || strcmp(uid, name) == 0) found = ids[i];
    }
    free(ids);
    return found;
}

/* The element that a device's output volume is set at: all channels as
 * one, or else its first channel, with the others to follow; -1 if it has
 * no volume. */
static int volume_element(AudioObjectID dev)
{
    for (UInt32 e = 0; e <= 1; e++) {
        const AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar, OUT, e };
        Boolean can = 0;
        if (AudioObjectHasProperty(dev, &a) && AudioObjectIsPropertySettable(dev, &a, &can) == noErr && can) return (int)e;
    }
    return -1;
}

/* A device whose clock can be chosen is one that ravenna-tx --input may take. */
static int has_clock_choice(AudioObjectID dev)
{
    const AudioObjectPropertyAddress a = { kAudioObjectPropertyOwnedObjects, GLOBAL, 0 };
    AudioObjectID own[128];
    UInt32 size = sizeof(own);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, own) != noErr) return 0;
    for (UInt32 i = 0; i < size / sizeof(own[0]); i++) {
        AudioClassID c = 0;
        if (get(own[i], kAudioObjectPropertyClass, GLOBAL, 0, &c, sizeof(c)) && c == kAudioClockSourceControlClassID) return 1;
    }
    return 0;
}

/* A room of the project's virtual audio device (vad/vad.cpp), whose clock ravenna-tx sets. */
static int is_room(AudioObjectID dev)
{
    const AudioObjectPropertyAddress a = { 'aois', GLOBAL, 0 };
    return AudioObjectHasProperty(dev, &a);
}

/* The driver of the virtual audio device, or 0 if it is not installed. */
static AudioObjectID vad(void)
{
    const AudioObjectPropertyAddress a = { kAudioHardwarePropertyTranslateBundleIDToPlugIn, GLOBAL, 0 };
    CFStringRef id = CFSTR("org.aoimmersive.vad");
    AudioObjectID plugin = 0;
    UInt32 size = sizeof(plugin);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(id), &id, &size, &plugin) != noErr) return 0;
    return plugin;
}

static int rooms(const char *want)
{
    const AudioObjectPropertyAddress a = { 'aoir', GLOBAL, 0 };
    const AudioObjectID plugin = vad();
    char now[1024];
    if (!plugin || !AudioObjectHasProperty(plugin, &a)) {
        fprintf(stderr, "sound-devices: the virtual audio device is not installed: sudo mac/install-vad.sh\n");
        return 1;
    }
    if (want) {
        CFStringRef s = CFStringCreateWithCString(NULL, want, kCFStringEncodingUTF8);
        const OSStatus r = s ? AudioObjectSetPropertyData(plugin, &a, 0, NULL, sizeof(s), &s) : -1;
        if (s) CFRelease(s);
        if (r != noErr) {
            fprintf(stderr, "sound-devices: the rooms could not be set (%d)\n", (int)r);
            return 1;
        }
        /* The driver makes the devices after it has answered; a list that is wrong changes nothing. */
        for (int i = 0; i < 40; i++) {
            text(plugin, 'aoir', now, sizeof(now));
            if (strcmp(now, want) == 0) break;
            usleep(50000);
        }
        if (strcmp(now, want) != 0) {
            fprintf(stderr, "sound-devices: not a list of rooms: %s. One is NAME=LAYOUT, with letters and digits for the name "
                    "and stereo, quad, 5.1, 7.1, 7.1.4, 7.1.6 or 9.1.6 for the layout; more are joined by ';'\n", want);
            return 1;
        }
    }
    text(plugin, 'aoir', now, sizeof(now));
    printf("%s\n", now);
    return 0;
}

static void put_string(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p < 0x20) printf("\\u%04x", *p);
        else putchar(*p);
    }
    putchar('"');
}

static int list(void)
{
    UInt32 n;
    AudioObjectID *ids = devices(&n), now = 0;
    get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, GLOBAL, 0, &now, sizeof(now));
    printf("[");
    for (UInt32 i = 0; i < n; i++) {
        char name[256], uid[256];
        Float64 rate = 0.0;
        Float32 v = 0.0f;
        text(ids[i], kAudioObjectPropertyName, name, sizeof(name));
        text(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        get(ids[i], kAudioDevicePropertyNominalSampleRate, GLOBAL, 0, &rate, sizeof(rate));
        const int e = volume_element(ids[i]);
        printf("%s\n {\"name\":", i ? "," : "");
        put_string(name);
        printf(",\"uid\":");
        put_string(uid);
        printf(",\"inputs\":%d,\"outputs\":%d,\"rate\":%.0f,\"output\":%s,\"clock\":%s,\"room\":%s,\"volume\":",
               channels(ids[i], IN), channels(ids[i], OUT), rate, ids[i] == now ? "true" : "false",
               has_clock_choice(ids[i]) || is_room(ids[i]) ? "true" : "false", is_room(ids[i]) ? "true" : "false");
        if (e >= 0 && get(ids[i], kAudioDevicePropertyVolumeScalar, OUT, (UInt32)e, &v, sizeof(v))) printf("%.3f}", v);
        else printf("null}");
    }
    printf("\n]\n");
    free(ids);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 1) return list();
    if (argc <= 3 && strcmp(argv[1], "rooms") == 0) return rooms(argc == 3 ? argv[2] : NULL);
    const AudioObjectID dev = argc >= 3 ? find(argv[2]) : 0;
    if (argc >= 3 && !dev) {
        fprintf(stderr, "sound-devices: no device \"%s\"\n", argv[2]);
        return 1;
    }
    if (argc == 3 && strcmp(argv[1], "output") == 0) {
        const AudioObjectPropertyAddress a = { kAudioHardwarePropertyDefaultOutputDevice, GLOBAL, 0 };
        if (channels(dev, OUT) == 0 || AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof(dev), &dev) != noErr) {
            fprintf(stderr, "sound-devices: programs cannot play to \"%s\"\n", argv[2]);
            return 1;
        }
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "volume") == 0) {
        char *end = NULL;
        const double want = strtod(argv[3], &end);
        const int e = volume_element(dev);
        if (end == argv[3] || *end || !(want >= 0.0 && want <= 1.0)) {
            fprintf(stderr, "sound-devices: the volume is a number from 0 to 1\n");
            return 2;
        }
        if (e < 0) {
            fprintf(stderr, "sound-devices: \"%s\" has no volume to set\n", argv[2]);
            return 1;
        }
        const Float32 v = (Float32)want;
        int ok = 0;
        /* Channel by channel where there is no one volume for all. */
        for (UInt32 c = (UInt32)e; c <= (e ? (UInt32)channels(dev, OUT) : 0); c++) {
            const AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar, OUT, c };
            ok |= AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(v), &v) == noErr;
        }
        if (!ok) fprintf(stderr, "sound-devices: the volume of \"%s\" could not be set\n", argv[2]);
        return ok ? 0 : 1;
    }
    fprintf(stderr, "usage: sound-devices [output NAME | volume NAME 0..1 | rooms [LIST]]\n");
    return 2;
}
