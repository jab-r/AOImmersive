/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "binaural.hpp"

#ifdef HAVE_CONVOLVER
#include "headphones.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

const char *binaural_lacks()
{
#ifndef HAVE_CONVOLVER
    return "the Convolver project";
#else
    return headphones_built() ? nullptr : "the Open Audio Renderer";
#endif
}

bool binaural_built()
{
    return binaural_lacks() == nullptr;
}

namespace {

std::string refusal(const char *lacks)
{
    return std::string("the room file asks for headphones (binaural), but this ravenna-tx was built without ")
        + lacks + " (see docs/headphones.md)";
}

}  // namespace

#ifndef HAVE_CONVOLVER

std::unique_ptr<block_filter> binaural_make(const room_config &, const std::vector<track> &,
                                            const std::vector<std::string> &, fold_level *,
                                            std::vector<std::string> &, std::string &err)
{
    err = refusal(binaural_lacks());
    return nullptr;
}

#else

namespace {

/* Just under full scale, so that the dither cannot take a peak over it. */
constexpr double FULL = 8388606.0 / 8388608.0;

/* The level that an album is wanted at, as a factor: the room file's, or in
 * its place what a level file says now (follow_level() in tx.cpp). */
double level_wanted(double of_room, const fold_level *level)
{
    if (!level) return of_room;
    const double said = level->headroom_db.load(std::memory_order_relaxed);
    return std::isnan(said) ? of_room : std::pow(10.0, -std::max(0.0, said) / 20.0);
}

/* What Convolver's renderer gives for the album's channels, at the level of
 * the room, as the L24 that is sent. */
class binaural : public block_filter {
public:
    binaural(std::unique_ptr<headphones> ears, int inputs, int rate_hz, double want, fold_level *level)
        : r_(std::move(ears)), block_(r_->block()), ins_((size_t)inputs), row_(ins_ * 3), rate_hz_(rate_hz),
          want_(want), level_(level), gain_(want), in_(ins_ * block_), ears_(2 * block_)
    {
        for (size_t c = 0; c < ins_; c++) ip_.push_back(in_.data() + c * block_);
    }

    size_t block() const override { return block_; }
    int outputs() const override { return 2; }
    uint64_t tail() const override { return r_->tail(); }
    uint64_t clipped() const override { return clipped_.load(); }
    double lowered_db() const override { return lowered_db_.load(); }

    void run(const uint8_t *in, uint8_t *out) override
    {
        for (size_t c = 0; c < ins_; c++) {
            const uint8_t *s = in + c * 3;
            float *d = in_.data() + c * block_;
            for (size_t i = 0; i < block_; i++, s += row_)
                d[i] = (float)((int32_t)((uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8)
                               / 2147483648.0);
        }
        if (!r_->render(ip_.data(), ears_.data())) {    /* never seen; silence is better than what was there */
            memset(out, 0, block_ * 6);
            return;
        }

        double peak = 0.0;
        for (const float x : ears_) peak = std::max(peak, (double)std::fabs(x));
        const double want = level_wanted(want_, level_);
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

private:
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

    std::unique_ptr<headphones> r_;
    size_t block_, ins_, row_;
    int rate_hz_;
    double want_;                    /* the level of the room file, as a factor */
    fold_level *level_;
    double gain_;                    /* as it is now */
    bool started_ = false;
    double cap_ = 0.0;               /* the most that the peaks so far allow; 0: none yet */
    uint64_t quiet_ = 0;             /* frames of silence in a row */
    std::vector<float> in_;          /* one block of each channel of the album, one after another */
    std::vector<const float *> ip_;
    std::vector<float> ears_;        /* one block for the left ear, then one for the right */
    uint32_t rng_ = 0x2545F491u;
    std::atomic<uint64_t> clipped_{0};
    std::atomic<double> lowered_db_{0.0};
};

}  // namespace

std::unique_ptr<block_filter> binaural_make(const room_config &cfg, const std::vector<track> &tracks,
                                            const std::vector<std::string> &speakers, fold_level *level,
                                            std::vector<std::string> &notes, std::string &err)
{
    if (const char *lacks = binaural_lacks()) {
        err = refusal(lacks);
        return nullptr;
    }
    const audio_info &info = tracks[0].info;
    if (cfg.binaural != "direct" && cfg.binaural != "ambient" && cfg.binaural != "reverberant") {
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
    std::unique_ptr<headphones> ears = headphones_make(cfg.binaural, speakers, info.rate_hz, err);
    if (!ears) return nullptr;

    /* The renderer's own limiter is off: it would change the level from
     * moment to moment. Here the level only ever goes down for a peak, and
     * says so. */
    const double want = cfg.auto_headroom ? 1.0 : std::pow(10.0, -cfg.headroom_db / 20.0);
    /* Said as the album will start: at the level of a level file, if one is followed. */
    char line[200];
    snprintf(line, sizeof(line), "headphones: the Open Audio Renderer, %s filters of %.0f ms, %+.1f dB and down "
             "where a peak would clip", cfg.binaural.c_str(), 1e3 * (double)(ears->tail() + 1) / info.rate_hz,
             20.0 * std::log10(level_wanted(want, level)));
    notes.push_back(line);
    std::string names = "the album's speakers are:";
    for (const auto &s : speakers) names += " " + s;
    notes.push_back(names);
    for (const auto &s : ears->notes()) notes.push_back(s);
    return std::make_unique<binaural>(std::move(ears), info.channels, info.rate_hz, want, level);
}

#endif
