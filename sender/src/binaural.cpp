/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "binaural.hpp"

#ifndef HAVE_OAR

bool binaural_built()
{
    return false;
}

std::unique_ptr<block_filter> binaural_make(const room_config &, const std::vector<track> &,
                                            const std::vector<std::string> &, fold_level *,
                                            std::vector<std::string> &, std::string &err)
{
    err = "the room file asks for headphones (binaural), but this ravenna-tx was built without the "
          "Open Audio Renderer (see docs/headphones.md)";
    return nullptr;
}

#else

extern "C" {    /* its headers do not say so themselves */
#include "oar.h"
#include "oar_base.h"
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

/* Just under full scale, so that the dither cannot take a peak over it. */
constexpr double FULL = 8388606.0 / 8388608.0;
constexpr double SILENT = 1e-7;       /* -140 dB: the end of a filter, for the tail */

/* A part of the album that the renderer takes as one piece. */
struct element {
    oar_layout_t layout;
    std::vector<std::string> speakers;     /* of its channels, in the renderer's order */
    uint32_t id = 0;
    std::vector<int> from;                 /* the file's channel for each, -1 for none */
    std::vector<float> data;               /* one block of each channel, one after another */
};

bool has(const std::vector<std::string> &v, const std::string &s)
{
    return std::find(v.begin(), v.end(), s) != v.end();
}

/* The elements that hold these speakers.
 *
 * The renderer has the one pair of surrounds of 5.1 further back (110
 * degrees) than the sides of 7.1 (90), so an album with sides and no rears
 * is given to its 5.1 family. Wides and middle heights are pairs of their
 * own beside 7.1.4, not its 9.1.6: that one has the LFE on the left. */
std::vector<element> elements_for(const std::vector<std::string> &file, std::string &err)
{
    std::vector<element> v;
    const bool rears = has(file, "Lrs") || has(file, "Rrs");
    const bool sides = has(file, "Lss") || has(file, "Rss");
    element base;
    if (sides && !rears) {
        base.layout = ck_oar_layout_514;
        base.speakers = {"L", "R", "C", "LFE", "Lss", "Rss", "Ltf", "Rtf", "Ltr", "Rtr"};
    } else {
        base.layout = ck_oar_layout_714;
        base.speakers = {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Ltf", "Rtf", "Ltr", "Rtr"};
    }
    v.push_back(base);
    if (has(file, "Lw") || has(file, "Rw")) {
        element e;
        e.layout = ck_oar_layout_stereo_f;
        e.speakers = {"Lw", "Rw"};
        v.push_back(e);
    }
    if (has(file, "Ltm") || has(file, "Rtm")) {
        element e;
        e.layout = ck_oar_layout_stereo_tpsi;
        e.speakers = {"Ltm", "Rtm"};
        v.push_back(e);
    }
    std::vector<bool> placed(file.size(), false);
    for (auto &e : v) {
        for (const auto &s : e.speakers) {
            const auto it = std::find(file.begin(), file.end(), s);
            e.from.push_back(it == file.end() ? -1 : (int)(it - file.begin()));
            if (it != file.end()) placed[(size_t)(it - file.begin())] = true;
        }
    }
    for (size_t i = 0; i < file.size(); i++) {
        if (!placed[i]) {
            err = "the renderer for headphones has no place for the speaker " + file[i];
            return {};
        }
    }
    return v;
}

/* 21 ms at 44.1 and 48 kHz, and as long at the rates above: the renderer's
 * work grows as its filters, which are longer there, are cut into more
 * blocks. */
size_t block_for(int rate_hz)
{
    size_t b = 1024;
    for (int r = rate_hz; r >= 88200 && b < 65536; r /= 2) b *= 2;
    return b;
}

class binaural : public block_filter {
public:
    binaural(oar_t *oar, std::vector<element> elements, size_t block, int inputs, int rate_hz, double want,
             fold_level *level)
        : oar_(oar), els_(std::move(elements)), block_(block), row_((size_t)inputs * 3), rate_hz_(rate_hz),
          want_(want), level_(level), gain_(want), ears_(2 * block)
    {
        for (auto &e : els_) e.data.assign(e.speakers.size() * block_, 0.0f);
    }

    ~binaural() override { oar_destroy(oar_); }

    size_t block() const override { return block_; }
    int outputs() const override { return 2; }
    uint64_t tail() const override { return tail_; }
    uint64_t clipped() const override { return clipped_.load(); }
    double lowered_db() const override { return lowered_db_.load(); }

    void run(const uint8_t *in, uint8_t *out) override
    {
        for (auto &e : els_) {
            for (size_t c = 0; c < e.speakers.size(); c++) {
                if (e.from[c] < 0) continue;
                const uint8_t *s = in + (size_t)e.from[c] * 3;
                float *d = e.data.data() + c * block_;
                for (size_t i = 0; i < block_; i++, s += row_)
                    d[i] = (float)((int32_t)((uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8)
                                   / 2147483648.0);
            }
        }
        if (!render()) {        /* it has never been seen to; silence is better than what was there */
            memset(out, 0, block_ * 6);
            return;
        }

        double peak = 0.0;
        for (const float x : ears_) peak = std::max(peak, (double)std::fabs(x));
        double want = want_;
        if (level_) {
            const double said = level_->headroom_db.load(std::memory_order_relaxed);
            if (!std::isnan(said)) want = std::pow(10.0, -std::max(0.0, said) / 20.0);
        }
        if (!started_) gain_ = want;       /* what was said before the music began */
        started_ = true;
        /* A pause between two albums: the next one starts afresh. */
        quiet_ = peak * 8388608.0 < 0.5 ? quiet_ + block_ : 0;
        if (quiet_ >= (uint64_t)rate_hz_) cap_ = 0.0;
        if (peak * want > FULL && (cap_ == 0.0 || FULL / peak < cap_)) cap_ = FULL / peak;
        const double to = cap_ != 0.0 && cap_ < want ? cap_ : want;
        const double lowered = to < want ? 20.0 * std::log10(want / to) : 0.0;
        if (level_) level_->lowered_db.store(lowered, std::memory_order_relaxed);
        if (lowered > lowered_db_.load(std::memory_order_relaxed)) lowered_db_.store(lowered);

        /* Down at once if it must, by the sample that would clip; up slowly. */
        const double from = gain_;
        size_t by = block_;
        if (to > from) {
            gain_ = std::min(to, from * std::pow(10.0, (double)block_ / rate_hz_));    /* 20 dB in a second */
        } else {
            gain_ = to;
            for (size_t i = 0; i < block_ && by == block_; i++)
                if (std::fabs(ears_[i]) * from > FULL || std::fabs(ears_[block_ + i]) * from > FULL) by = i;
        }
        uint64_t clipped = 0;
        for (size_t i = 0; i < block_; i++) {
            const double g = i >= by ? gain_ : from + (gain_ - from) * ((double)i / (double)by);
            for (size_t c = 0; c < 2; c++) {
                long v = std::lrint(ears_[c * block_ + i] * g * 8388608.0 + dither());
                if (v > 8388607 || v < -8388608) {
                    v = v > 0 ? 8388607 : -8388608;
                    clipped++;
                }
                *out++ = (uint8_t)(v >> 16);
                *out++ = (uint8_t)(v >> 8);
                *out++ = (uint8_t)v;
            }
        }
        if (clipped) clipped_.fetch_add(clipped);
    }

    /* How long the sound of one sample goes on, from a click on every
     * speaker; the renderer is silent again afterwards. False if it does not
     * render. */
    bool measure()
    {
        for (auto &e : els_)
            for (size_t c = 0; c < e.speakers.size(); c++) e.data[c * block_] = 0.5f;
        const size_t most = (size_t)(1.0 * rate_hz_) / block_ + 4;     /* no filter of it is a second long */
        uint64_t last = 0;
        for (size_t b = 0; b < most; b++) {
            if (!render()) return false;
            bool any = false;
            for (size_t i = 0; i < block_; i++) {
                if (std::fabs(ears_[i]) > SILENT || std::fabs(ears_[block_ + i]) > SILENT) {
                    last = b * block_ + i;
                    any = true;
                }
            }
            for (auto &e : els_) std::fill(e.data.begin(), e.data.end(), 0.0f);
            if (!any && b > 0) break;
        }
        tail_ = last;
        return last > 0;
    }

private:
    bool render()
    {
        for (auto &e : els_) {
            oar_audio_block_t in = {e.data.data(), (uint32_t)e.speakers.size(), (uint32_t)block_};
            if (oar_update_audio_element_data(oar_, e.id, &in) != ck_oar_ok) return false;
        }
        oar_audio_block_t out = {ears_.data(), 2, (uint32_t)block_};
        return oar_render(oar_, &out) == ck_oar_ok;
    }

    /* Triangular, +-1 LSB of 24 bits: the sum of two uniform values. */
    double dither()
    {
        double sum = 0.0;
        for (int i = 0; i < 2; i++) {
            rng_ ^= rng_ << 13;
            rng_ ^= rng_ >> 17;
            rng_ ^= rng_ << 5;
            sum += (double)rng_ / 4294967296.0 - 0.5;
        }
        return sum;
    }

    oar_t *oar_;
    std::vector<element> els_;
    size_t block_, row_;
    int rate_hz_;
    double want_;                    /* the level of the room file, as a factor */
    fold_level *level_;
    double gain_;                    /* as it is now */
    bool started_ = false;
    double cap_ = 0.0;               /* the most that the peaks so far allow; 0: none yet */
    uint64_t quiet_ = 0;             /* frames of silence in a row */
    uint64_t tail_ = 0;
    std::vector<float> ears_;        /* one block for the left ear, then one for the right */
    uint32_t rng_ = 0x2545F491u;
    std::atomic<uint64_t> clipped_{0};
    std::atomic<double> lowered_db_{0.0};
};

}  // namespace

bool binaural_built()
{
    return true;
}

std::unique_ptr<block_filter> binaural_make(const room_config &cfg, const std::vector<track> &tracks,
                                            const std::vector<std::string> &speakers, fold_level *level,
                                            std::vector<std::string> &notes, std::string &err)
{
    const audio_info &info = tracks[0].info;
    const int profile = cfg.binaural == "direct" ? ck_direct : cfg.binaural == "reverberant" ? ck_reverberant
        : cfg.binaural == "ambient" ? ck_ambient : -1;
    if (profile < 0) {
        err = "binaural must be direct, ambient or reverberant";
        return nullptr;
    }
    if ((int)speakers.size() != info.channels) {
        err = tracks[0].path + ": its " + std::to_string(info.channels) + " channels have no speaker names";
        return nullptr;
    }
    for (const auto &t : tracks) {
        if (t.info.dsd) {
            err = t.path + ": is DSD, which cannot be rendered for headphones";
            return nullptr;
        }
    }
    std::vector<element> els = elements_for(speakers, err);
    if (els.empty()) return nullptr;

    const size_t block = block_for(info.rate_hz);
    oar_config_t oc;
    memset(&oc, 0, sizeof(oc));
    oc.target_layout = ck_oar_layout_binaural;
    oc.samples_per_channel = (uint32_t)block;
    oc.sampling_rate = (uint32_t)info.rate_hz;
    oar_t *oar = oar_create(&oc);
    const int group = oar ? oar_add_audio_group(oar) : -1;
    bool ok = group >= 0;
    uint32_t id = 0;
    for (auto &e : els) {
        if (!ok) break;
        oar_audio_element_config_t ec;
        memset(&ec, 0, sizeof(ec));
        ec.type = ck_channel_based;
        ec.cbc.layout = e.layout;
        ec.parameters.flags = def_parameter_set_flag_iamf_element_rendering_config;
        ec.parameters.element_rendering_config.headphones_rendering_mode = ck_world_locked;
        ec.parameters.element_rendering_config.binaural_filter_profile = (oar_binaural_filter_profile_t)profile;
        e.id = ++id;
        ok = oar_add_audio_element(oar, (uint32_t)group, e.id, &ec) == ck_oar_ok
            && (size_t)oar_get_number_of_audio_element_channels(oar, e.id) == e.speakers.size();
    }
    /* Its limiter changes the level from moment to moment; here the level
     * only ever goes down for a peak, and says so. */
    ok = ok && oar_enable_limiter(oar, 0) == ck_oar_ok && oar_get_number_of_output_channels(oar) == 2;
    if (!ok) {
        if (oar) oar_destroy(oar);
        err = "the renderer for headphones does not start at " + std::to_string(info.rate_hz) + " Hz with "
            + std::to_string(info.channels) + " channels";
        return nullptr;
    }

    const double want = cfg.auto_headroom ? 1.0 : std::pow(10.0, -cfg.headroom_db / 20.0);
    auto b = std::make_unique<binaural>(oar, std::move(els), block, info.channels, info.rate_hz, want, level);
    if (!b->measure()) {
        err = "the renderer for headphones gives no sound";
        return nullptr;
    }

    char line[200];
    snprintf(line, sizeof(line), "headphones: the Open Audio Renderer, %s filters of %.0f ms, %+.1f dB and down "
             "where a peak would clip", cfg.binaural.c_str(), 1e3 * (double)(b->tail() + 1) / info.rate_hz,
             20.0 * std::log10(want));
    notes.push_back(line);
    std::string names = "the album's speakers are:";
    for (const auto &s : speakers) names += " " + s;
    notes.push_back(names);
    if (info.rate_hz > 48000)
        notes.push_back("its filters are made for 48000 Hz and fitted to " + std::to_string(info.rate_hz)
                        + " Hz: they pass nothing above 24 kHz");
    return b;
}

#endif
