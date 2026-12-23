/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dac.h on ALSA. A struct dac is a snd_pcm_t. */

#include "dac.h"

#include <alsa/asoundlib.h>
#include <stdio.h>
#include <string.h>

const char *const dac_help = "ALSA playback device, e.g. hw:CARD=DAC,DEV=0";

static snd_pcm_t *pcm_of(struct dac *d)
{
    return (snd_pcm_t *)d;
}

int dac_probe(const char *name)
{
    snd_pcm_t *pcm = NULL;
    const int err = snd_pcm_open(&pcm, name, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        fprintf(stderr, "ravenna-rx: snd_pcm_open(%s): %s\n", name, snd_strerror(err));
        return -1;
    }
    snd_pcm_close(pcm);
    return 0;
}

int dac_auto(char *out, size_t len)
{
    char first[64] = "", usb[64] = "";
    int usbs = 0;
    for (int card = -1; snd_card_next(&card) == 0 && card >= 0; ) {
        char ctl[16], path[64];
        snd_ctl_t *c = NULL;
        snd_ctl_card_info_t *info;
        snd_ctl_card_info_alloca(&info);
        snprintf(ctl, sizeof(ctl), "hw:%d", card);
        if (snd_ctl_open(&c, ctl, 0) < 0) continue;
        const int ok = snd_ctl_card_info(c, info) == 0;
        char id[40] = "", what[120] = "";
        if (ok) {
            snprintf(id, sizeof(id), "%s", snd_ctl_card_info_get_id(info));
            snprintf(what, sizeof(what), "%s %s", snd_ctl_card_info_get_driver(info), snd_ctl_card_info_get_name(info));
        }
        snd_ctl_close(c);
        /* Not a screen's sound, and not the card of a sender on this machine. */
        if (!ok || strstr(what, "HDMI") || strstr(what, "NVidia") || strstr(what, "Loopback")) continue;
        snprintf(path, sizeof(path), "/proc/asound/card%d/usbid", card);
        FILE *f = fopen(path, "r");
        if (f) {
            fclose(f);
            if (!usbs++) snprintf(usb, sizeof(usb), "%s", id);
        }
        if (!first[0]) snprintf(first, sizeof(first), "%s", id);
    }
    const char *id = usbs ? usb : first;
    if (!id[0]) return -1;
    if (usbs > 1) fprintf(stderr, "ravenna-rx: several USB sound cards; taking the first, %s. --dac names another\n", id);
    /* Through plug, which makes 24 bits of what the card takes and changes no sample. */
    snprintf(out, len, "plughw:CARD=%s,DEV=0", id);
    return 0;
}

int dac_usb_ids(const char *name, unsigned *vendor, unsigned *product)
{
    /* "hw:CARD=Audio,DEV=0", "plughw:1,0", "iec958:CARD=Audio": the card by its id or its number. */
    char id[64];
    const char *at = strstr(name, "CARD=");
    at = at ? at + 5 : strchr(name, ':') ? strchr(name, ':') + 1 : NULL;
    if (!at) return -1;
    snprintf(id, sizeof(id), "%s", at);
    id[strcspn(id, ",")] = 0;
    const int card = id[0] ? snd_card_get_index(id) : -1;
    if (card < 0) return -1;
    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%d/usbid", card);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    const int got = fscanf(f, "%x:%x", vendor, product);
    fclose(f);
    return got == 2 ? 0 : -1;
}

int dac_level_untouched(const char *name)
{
    /* The receiver opens the hardware, or plug over it, which changes no level. */
    (void)name;
    return 1;
}

int dac_channels(const char *name)
{
    /* Only the hardware itself has a number; a plugin takes any. */
    if (strncmp(name, "plughw:", 7) == 0) name += 4;
    if (strncmp(name, "hw:", 3) != 0) return 0;
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *hw;
    unsigned most = 0;
    if (snd_pcm_open(&pcm, name, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) return 0;
    snd_pcm_hw_params_alloca(&hw);
    if (snd_pcm_hw_params_any(pcm, hw) < 0 || snd_pcm_hw_params_get_channels_max(hw, &most) < 0) most = 0;
    snd_pcm_close(pcm);
    return most >= 1 && most <= 64 ? (int)most : 0;
}

/* Playout is started by us at the presentation instant, not by ALSA when
 * the buffer fills. */
static int no_autostart(snd_pcm_t *pcm, long *buf_frames)
{
    snd_pcm_uframes_t buf_sz = 0, per_sz = 0;
    snd_pcm_sw_params_t *sw;
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_get_params(pcm, &buf_sz, &per_sz) == 0 &&
        snd_pcm_sw_params_current(pcm, sw) == 0 &&
        snd_pcm_sw_params_set_start_threshold(pcm, sw, buf_sz + 1) == 0 &&
        snd_pcm_sw_params(pcm, sw) == 0) {
        *buf_frames = (long)buf_sz;
        return 0;
    }
    fprintf(stderr, "ravenna-rx: could not disable ALSA autostart\n");
    return -1;
}

/* ALSA's plugins do not know DSD, so plughw: becomes hw:. */
struct dac *dac_open_dsd(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                         int *bytes, int *little)
{
    static const struct { snd_pcm_format_t f; int bytes, little; } forms[] = {
        { SND_PCM_FORMAT_DSD_U32_BE, 4, 0 }, { SND_PCM_FORMAT_DSD_U32_LE, 4, 1 },
        { SND_PCM_FORMAT_DSD_U16_BE, 2, 0 }, { SND_PCM_FORMAT_DSD_U16_LE, 2, 1 },
        { SND_PCM_FORMAT_DSD_U8, 1, 0 },
    };
    snd_pcm_t *pcm = NULL;
    if (strncmp(name, "plughw:", 7) == 0) name += 4;
    if (snd_pcm_open(&pcm, name, SND_PCM_STREAM_PLAYBACK, 0) < 0) return NULL;
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        const unsigned rate = (unsigned)((int64_t)rate_hz * 2 / forms[i].bytes);
        snd_pcm_hw_params_t *hw;
        snd_pcm_hw_params_alloca(&hw);
        if (snd_pcm_hw_params_any(pcm, hw) < 0 ||
            snd_pcm_hw_params_set_format(pcm, hw, forms[i].f) < 0 ||
            snd_pcm_hw_params_set_channels(pcm, hw, (unsigned)channels) < 0 ||
            snd_pcm_hw_params_set_rate(pcm, hw, rate, 0) < 0 ||
            snd_pcm_set_params(pcm, forms[i].f, SND_PCM_ACCESS_RW_INTERLEAVED, (unsigned)channels,
                               rate, 0, (unsigned)latency_us) < 0 ||
            no_autostart(pcm, buf_frames) < 0)
            continue;
        *bytes = forms[i].bytes;
        *little = forms[i].little;
        fprintf(stderr, "ravenna-rx: DSD%d, as %s at %u Hz\n", rate_hz / 2756,
                snd_pcm_format_name(forms[i].f), rate);
        return (struct dac *)pcm;
    }
    snd_pcm_close(pcm);
    return NULL;
}

/* ALSA's own resampler stays off. */
struct dac *dac_open(const char *name, int channels, int rate_hz, int latency_us, long *buf_frames,
                     int *refused)
{
    snd_pcm_t *pcm = NULL;
    *refused = 0;
    int err = snd_pcm_open(&pcm, name, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        fprintf(stderr, "ravenna-rx: snd_pcm_open(%s): %s\n", name, snd_strerror(err));
        return NULL;
    }
    err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S24_3LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                             (unsigned)channels, (unsigned)rate_hz, 0, (unsigned)latency_us);
    if (err < 0) {
        fprintf(stderr,
                "ravenna-rx: %s does not accept %d ch S24_3LE at %d Hz: %s\n"
                "  (see hardware/tier1-pi/asound.conf for a DAC that only "
                "takes stereo or 32-bit)\n",
                name, channels, rate_hz, snd_strerror(err));
        *refused = 1;
    } else {
        if (no_autostart(pcm, buf_frames) == 0) return (struct dac *)pcm;
    }
    snd_pcm_close(pcm);
    return NULL;
}

long dac_write(struct dac *d, const uint8_t *p, size_t frames, size_t row)
{
    long total = 0;
    for (size_t off = 0; off < frames; ) {
        const snd_pcm_sframes_t w = snd_pcm_writei(pcm_of(d), p + off * row,
                                                   (snd_pcm_uframes_t)(frames - off));
        if (w < 0) return (long)w;
        if (w == 0) break;
        off += (size_t)w;
        total += (long)w;
    }
    return total;
}

void dac_start(struct dac *d, int64_t late_ns)
{
    (void)late_ns;
    const int r = snd_pcm_start(pcm_of(d));
    if (r < 0)
        fprintf(stderr, "ravenna-rx: snd_pcm_start: %s\n", snd_strerror(r));
}

int dac_position(struct dac *d, long *avail, long *delay)
{
    snd_pcm_sframes_t dly = 0, av = 0;
    if (snd_pcm_state(pcm_of(d)) != SND_PCM_STATE_RUNNING ||
        snd_pcm_avail_delay(pcm_of(d), &av, &dly) != 0 || dly < 0)
        return -1;
    *avail = (long)av;
    *delay = (long)dly;
    return 0;
}

long dac_avail(struct dac *d)
{
    return (long)snd_pcm_avail(pcm_of(d));
}

void dac_drain(struct dac *d)
{
    snd_pcm_drain(pcm_of(d));
}

void dac_drop(struct dac *d)
{
    snd_pcm_drop(pcm_of(d));
}

void dac_prepare(struct dac *d)
{
    snd_pcm_prepare(pcm_of(d));
}

int dac_recover(struct dac *d, long err)
{
    const int r = snd_pcm_recover(pcm_of(d), (int)err, 1);
    if (r < 0) {
        fprintf(stderr, "ravenna-rx: snd_pcm_recover: %s\n", snd_strerror(r));
        return -1;
    }
    return 0;
}

void dac_close(struct dac *d)
{
    snd_pcm_close(pcm_of(d));
}
