/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "correct.hpp"

#ifndef HAVE_CONVOLVER

bool correct_built()
{
    return false;
}

std::unique_ptr<block_filter> correct_make(const room_config &, const std::vector<track> &,
                                           const std::vector<std::vector<mix_term>> &,
                                           const std::vector<std::string> &,
                                           std::vector<std::string> &, std::string &err)
{
    err = "the room file has a correction, but this ravenna-tx was built without the Convolver "
          "project (see docs/room-correction.md)";
    return nullptr;
}

#else

#include "speakers.hpp"

#include "convolver.hpp"
#include "samples.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>

namespace {

double sample(const uint8_t *s)
{
    return (int32_t)((uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8) / 2147483648.0;
}

class correction : public block_filter {
public:
    explicit correction(const filter_matrix &m)
        : conv_(m), block_(conv_.block()), ins_((size_t)m.inputs), outs_((size_t)m.outputs),
          tail_(m.length() ? m.length() - 1 : 0), in_(block_ * ins_), out_(block_ * outs_),
          pcm_(block_ * outs_)
    {
        for (size_t i = 0; i < ins_; i++) ip_.push_back(in_.data() + i * block_);
        for (size_t o = 0; o < outs_; o++) {
            op_.push_back(out_.data() + o * block_);
            /* A copy has nothing to round, and stays bit for bit. */
            round_.emplace_back((uint32_t)o + 1, !filters_is_copy(m, (int)o));
        }
    }

    size_t block() const override { return block_; }
    int outputs() const override { return (int)outs_; }
    uint64_t tail() const override { return tail_; }
    uint64_t clipped() const override { return clipped_.load(); }

    void run(const uint8_t *in, uint8_t *out) override
    {
        for (size_t i = 0; i < ins_; i++)
            for (size_t k = 0; k < block_; k++)
                in_[i * block_ + k] = sample(in + (k * ins_ + i) * 3);
        conv_.process(ip_.data(), op_.data());
        uint64_t clipped = 0;
        for (size_t o = 0; o < outs_; o++) {
            round_[o].run(op_[o], block_, pcm_.data() + o, outs_);
            clipped += round_[o].clipped();
        }
        clipped_.store(clipped);
        for (const int32_t v : pcm_) {
            *out++ = (uint8_t)(v >> 16);
            *out++ = (uint8_t)(v >> 8);
            *out++ = (uint8_t)v;
        }
    }

private:
    convolver conv_;
    size_t block_, ins_, outs_;
    uint64_t tail_;
    std::vector<double> in_, out_;
    std::vector<int32_t> pcm_;
    std::vector<const double *> ip_;
    std::vector<double *> op_;
    std::vector<quantizer> round_;
    std::atomic<uint64_t> clipped_{0};
};

size_t index_of(const std::vector<std::string> &v, const std::string &s)
{
    return (size_t)(std::find(v.begin(), v.end(), s) - v.begin());
}

/* The speaker of each channel of the configuration, which counts in WAV
 * order unless the room file says otherwise. */
bool channel_order(const room_config &cfg, const std::vector<std::string> &room,
                   std::vector<std::string> &out, std::string &err)
{
    static const std::vector<std::string> WAV = {
        "L", "R", "C", "LFE", "Lrs", "Rrs", "Lw", "Rw", "Lss", "Rss", "Ltf", "Rtf", "Ltr", "Rtr",
    };
    out = cfg.correction_order;
    if (!out.empty()) {
        if (std::is_permutation(out.begin(), out.end(), room.begin(), room.end())) return true;
        err = "correction-order must name every speaker of the room once";
        return false;
    }
    for (const auto &s : WAV)
        if (index_of(room, s) < room.size()) out.push_back(s);
    if (out.size() == room.size()) return true;
    err = "there is no standard channel order for these speakers; "
          "say which the correction uses with correction-order";
    return false;
}

bool has_dop(const track &t)
{
    constexpr long N = 64;
    audio_info info;
    char e[128];
    audio_file *a = audio_open(t.path.c_str(), &info, e, sizeof(e));
    if (!a) return false;        /* the player reports it */
    std::vector<uint8_t> raw((size_t)(N * info.channels) * 3);
    long n = 0, got;
    while (n < N && (got = audio_read(a, raw.data() + n * info.channels * 3, N - n)) > 0) n += got;
    audio_close(a);
    std::vector<double> v((size_t)(n * info.channels));
    for (size_t i = 0; i < v.size(); i++) v[i] = sample(&raw[i * 3]);
    return is_dop(v.data(), (size_t)n, info.channels);
}

}  // namespace

bool correct_built()
{
    return true;
}

std::unique_ptr<block_filter> correct_make(const room_config &cfg, const std::vector<track> &tracks,
                                           const std::vector<std::vector<mix_term>> &rows,
                                           const std::vector<std::string> &room,
                                           std::vector<std::string> &notes, std::string &err)
{
    const int n = (int)room.size();
    std::vector<std::string> order;
    filter_cfg fc;
    filter_matrix m;
    if (!channel_order(cfg, room, order, err)) return nullptr;
    if (!cfg_find(cfg.correction, tracks[0].info.rate_hz, n, fc, err)) return nullptr;
    if (fc.outputs != n) {
        err = fc.name + ": has " + std::to_string(fc.outputs) + " outputs for a room of "
            + std::to_string(n) + " speakers";
        return nullptr;
    }
    if (fc.mask && cfg.correction_order.empty()) {
        /* FF is an old way to write 7.1 with side speakers. */
        const auto named = mask_speakers(fc.mask == 0xFF ? 0x63F : fc.mask, n);
        if (named != order) {
            err = fc.name + ": its speaker mask does not fit the room; say which speakers its "
                "channels are with correction-order";
            return nullptr;
        }
    }
    for (const auto &t : tracks) {
        if (has_dop(t)) {
            err = t.path + ": is DSD (DoP), which room correction would destroy";
            return nullptr;
        }
    }
    if (!filters_load(fc, m, err)) return nullptr;
    /* Filters for the rate of the music are the first choice. Without them
     * those for another rate are resampled, and a note says so. */
    if (!filters_resample(m, tracks[0].info.rate_hz, err)) return nullptr;

    /* From file channels, through the fold-down, to room speakers. */
    filter_matrix all;
    all.rate_hz = m.rate_hz;
    all.inputs = tracks[0].info.channels;
    all.outputs = n;
    std::map<std::pair<int, int>, std::vector<double>> sum;     /* by out, in */
    for (const auto &c : m.cells) {
        const int out = (int)index_of(room, order[(size_t)c.out]);
        for (const auto &t : rows[index_of(room, order[(size_t)c.in])]) {
            auto &h = sum[{out, t.channel}];
            if (h.size() < c.h.size()) h.resize(c.h.size(), 0.0);
            for (size_t k = 0; k < c.h.size(); k++) h[k] += t.gain * c.h[k];
        }
    }
    for (auto &s : sum) all.cells.push_back({s.first.second, s.first.first, std::move(s.second)});

    const double level = cfg.auto_headroom ? filters_safe_level(all)
                                           : std::pow(10.0, -cfg.headroom_db / 20.0);
    filters_scale(all, level);

    char b[160];
    snprintf(b, sizeof(b), "%zu samples (%.0f ms), every speaker %+.1f dB for headroom", all.length(),
             1e3 * (double)all.length() / all.rate_hz, 20.0 * std::log10(level));
    notes.push_back("room correction: " + fc.name);
    notes.push_back(b);
    std::string names = "its channels are:";
    for (const auto &s : order) names += " " + s;
    notes.push_back(names);
    for (const auto &s : m.notes) notes.push_back(s);
    return std::make_unique<correction>(all);
}

#endif
