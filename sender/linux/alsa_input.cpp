/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "alsa_input.hpp"

#ifndef HAVE_ALSA

std::unique_ptr<live_source> alsa_input_open(const std::string &, std::string &err)
{
    err = "this ravenna-tx was built without ALSA; install libasound2-dev and build it again";
    return nullptr;
}

#else

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

constexpr int DEVICE = 1;                  /* the other end of device 0 */
constexpr unsigned PERIOD_US = 5000;
constexpr unsigned BUFFER_US = 200000;
constexpr int NORMAL = 100000;             /* of the control "PCM Rate Shift 100000" */

/* Samples to 24 bits. What fits is copied bit for bit. Once a program has
 * sent something finer it is rounded, with TPDF dither, until it stops. */
class to_l24 {
public:
    explicit to_l24(snd_pcm_format_t f) : fmt_(f) {}

    void run(const uint8_t *in, uint8_t *out, size_t samples)
    {
        for (size_t i = 0; i < samples; i++, out += 3) {
            int32_t v = 0;
            switch (fmt_) {
            case SND_PCM_FORMAT_S16_LE:
                v = (int32_t)((uint32_t)in[2 * i + 1] << 24 | (uint32_t)in[2 * i] << 16) >> 8;
                break;
            case SND_PCM_FORMAT_S24_3LE:
                out[0] = in[3 * i + 2];
                out[1] = in[3 * i + 1];
                out[2] = in[3 * i];
                continue;
            case SND_PCM_FORMAT_S24_LE:
                memcpy(&v, in + 4 * i, 4);
                break;
            case SND_PCM_FORMAT_S32_LE:
                memcpy(&v, in + 4 * i, 4);
                v = !fine_ && !(v & 0xff) ? v >> 8 : round((double)v / 256.0);
                break;
            case SND_PCM_FORMAT_FLOAT_LE: {
                float x;
                memcpy(&x, in + 4 * i, 4);
                const double y = (double)x * 8388608.0;
                v = !fine_ && y == std::floor(y) && std::fabs(y) < 8388608.0 ? (int32_t)y : round(y);
                break;
            }
            default: break;
            }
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

    snd_pcm_format_t fmt_;
    bool fine_ = false;
    uint32_t rng_ = 0x2545F491u;
};

class alsa_input : public live_source {
public:
    ~alsa_input() override
    {
        close();
        if (ctl_) {
            set(shift_, NORMAL);
            snd_ctl_close(ctl_);
        }
        for (snd_ctl_elem_value_t *v : {active_, format_, rate_, channels_, shift_})
            if (v) snd_ctl_elem_value_free(v);
    }

    bool start(const std::string &card, std::string &err)
    {
        hw_ = "hw:" + card;
        int e = snd_ctl_open(&ctl_, hw_.c_str(), SND_CTL_NONBLOCK);
        if (e < 0) {
            ctl_ = nullptr;
            err = "no sound card " + card + ": " + snd_strerror(e) + " (see docs/linux-sender.md)";
            return false;
        }
        if (!find("PCM Slave Active", active_) || !find("PCM Slave Format", format_)
            || !find("PCM Slave Rate", rate_) || !find("PCM Slave Channels", channels_)
            || !find("PCM Rate Shift 100000", shift_)) {
            err = card + " is not a loopback card; only that can be made to follow PTP";
            return false;
        }
        if (set(shift_, NORMAL) < 0) {
            err = card + ": its speed cannot be set";
            return false;
        }
        snd_ctl_subscribe_events(ctl_, 1);
        return true;
    }

    bool playing(live_format &f, int ms) override
    {
        /* The card reports changes, so a start is seen at once. */
        if (!get(active_)) {
            if (snd_ctl_wait(ctl_, ms) > 0) {
                snd_ctl_event_t *ev;
                snd_ctl_event_alloca(&ev);
                while (snd_ctl_read(ctl_, ev) > 0) { }
            }
            if (!get(active_)) return false;
        }
        f.rate_hz = (int)get(rate_);
        f.channels = (int)get(channels_);
        pcm_format_ = (snd_pcm_format_t)get(format_);
        f.sample = std::string(snd_pcm_format_name(pcm_format_)) + " at " + std::to_string(f.rate_hz) + " Hz, "
                 + std::to_string(f.channels) + (f.channels == 1 ? " channel" : " channels");
        return true;
    }

    bool open(const live_format &f, std::string &err) override
    {
        switch (pcm_format_) {
        case SND_PCM_FORMAT_S16_LE: case SND_PCM_FORMAT_S24_3LE: case SND_PCM_FORMAT_S24_LE:
        case SND_PCM_FORMAT_S32_LE: case SND_PCM_FORMAT_FLOAT_LE: break;
        default:
            err = std::string("a program plays ") + snd_pcm_format_name(pcm_format_) + ", which cannot be sent";
            return false;
        }
        const std::string dev = hw_ + "," + std::to_string(DEVICE);
        int e = snd_pcm_open(&pcm_, dev.c_str(), SND_PCM_STREAM_CAPTURE, 0);
        if (e < 0) {
            pcm_ = nullptr;
            err = dev + ": " + snd_strerror(e);
            return false;
        }
        snd_pcm_hw_params_t *hw;
        snd_pcm_hw_params_alloca(&hw);
        unsigned buffer = BUFFER_US, period = PERIOD_US;
        if ((e = snd_pcm_hw_params_any(pcm_, hw)) < 0
            || (e = snd_pcm_hw_params_set_access(pcm_, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0
            || (e = snd_pcm_hw_params_set_format(pcm_, hw, pcm_format_)) < 0
            || (e = snd_pcm_hw_params_set_channels(pcm_, hw, (unsigned)f.channels)) < 0
            || (e = snd_pcm_hw_params_set_rate(pcm_, hw, (unsigned)f.rate_hz, 0)) < 0
            || (e = snd_pcm_hw_params_set_period_time_near(pcm_, hw, &period, nullptr)) < 0
            || (e = snd_pcm_hw_params_set_buffer_time_near(pcm_, hw, &buffer, nullptr)) < 0
            || (e = snd_pcm_hw_params(pcm_, hw)) < 0
            || (e = snd_pcm_hw_params_get_period_size(hw, &period_, nullptr)) < 0
            || (e = snd_pcm_start(pcm_)) < 0) {
            err = dev + ": " + f.sample + ": " + snd_strerror(e);
            close();
            return false;
        }
        bytes_ = (size_t)snd_pcm_format_physical_width(pcm_format_) / 8;
        channel_count_ = (size_t)f.channels;
        convert_ = to_l24(pcm_format_);
        told_ = false;
        return true;
    }

    long read(uint8_t *out, long max) override
    {
        if (!get(active_)) return 0;
        const auto n = std::min((snd_pcm_uframes_t)max, period_);
        raw_.resize(n * channel_count_ * bytes_);
        const snd_pcm_sframes_t got = snd_pcm_readi(pcm_, raw_.data(), n);
        if (got == -EPIPE) {
            fprintf(stderr, "ravenna-tx: input: this machine was too slow; some of it is missing\n");
            if (snd_pcm_prepare(pcm_) < 0 || snd_pcm_start(pcm_) < 0) return -1;
            return read(out, max);
        }
        if (got <= 0) return -1;
        convert_.run(raw_.data(), out, (size_t)got * channel_count_);
        if (convert_.rounded() && !told_) {
            told_ = true;
            printf("ravenna-tx: input: it has more than 24 bits and is rounded, with dither; "
                   "have the program send 24 bits\n");
            fflush(stdout);
        }
        return (long)got;
    }

    void close() override
    {
        if (pcm_) snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }

    void steer(double ppm) override
    {
        /* The control is the length of a sample, so faster is less. Its
         * steps are coarse; going to and fro gives what lies between. */
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        const double now = (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
        if (now - steered_ < 0.1) return;
        steered_ = now;
        const double want = NORMAL / (1.0 + ppm * 1e-6) - NORMAL + owed_;
        const long step = std::lround(want);
        owed_ = std::clamp(want - (double)step, -1.0, 1.0);
        if (step == step_) return;
        if (set(shift_, NORMAL + step) >= 0) step_ = step;
    }

private:
    bool find(const char *name, snd_ctl_elem_value_t *&v) const
    {
        snd_ctl_elem_value_malloc(&v);
        snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_PCM);
        snd_ctl_elem_value_set_name(v, name);
        snd_ctl_elem_value_set_device(v, DEVICE);
        return snd_ctl_elem_read(ctl_, v) >= 0;
    }

    /* Booleans, integers and, for the format, also an integer. */
    long get(snd_ctl_elem_value_t *v) const
    {
        return snd_ctl_elem_read(ctl_, v) < 0 ? 0 : snd_ctl_elem_value_get_integer(v, 0);
    }

    int set(snd_ctl_elem_value_t *v, long to) const
    {
        snd_ctl_elem_value_set_integer(v, 0, to);
        return snd_ctl_elem_write(ctl_, v);
    }

    std::string hw_;
    snd_ctl_t *ctl_ = nullptr;
    snd_pcm_t *pcm_ = nullptr;
    snd_ctl_elem_value_t *active_ = nullptr, *format_ = nullptr, *rate_ = nullptr, *channels_ = nullptr,
                         *shift_ = nullptr;
    snd_pcm_format_t pcm_format_ = SND_PCM_FORMAT_UNKNOWN;
    snd_pcm_uframes_t period_ = 0;
    size_t bytes_ = 0, channel_count_ = 0;
    std::vector<uint8_t> raw_;
    to_l24 convert_{SND_PCM_FORMAT_UNKNOWN};
    bool told_ = false;
    double steered_ = 0.0, owed_ = 0.0;
    long step_ = 0;
};

}  // namespace

std::unique_ptr<live_source> alsa_input_open(const std::string &card, std::string &err)
{
    auto in = std::make_unique<alsa_input>();
    if (!in->start(card, err)) return nullptr;
    return in;
}

#endif
