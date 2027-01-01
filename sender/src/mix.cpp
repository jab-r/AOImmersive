/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "mix.hpp"

#include "speakers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace {

bool has(const std::vector<std::string> &v, const std::string &s)
{
    return std::find(v.begin(), v.end(), s) != v.end();
}

bool number(const std::string &s, double &v)
{
    char *end = nullptr;
    v = strtod(s.c_str(), &end);
    return end != s.c_str() && *end == 0 && std::isfinite(v);
}

std::string trim(const std::string &s)
{
    const size_t a = s.find_first_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

/* "L -3 Lss -3" or "drop" */
bool parse_option(const std::string &text, room_config::option &out, std::string &err)
{
    static const std::vector<std::string> known = layout_speakers("9.1.6");
    std::istringstream in(text);
    std::string name, db;
    if (trim(text) == "drop") return true;
    while (in >> name) {
        double v;
        if (!has(known, name)) {
            err = "unknown speaker '" + name + "'";
            return false;
        }
        if (!(in >> db) || !number(db, v) || v < -60.0 || v > 12.0) {
            err = "'" + name + "' needs a level in dB, -60 to 12";
            return false;
        }
        out.emplace_back(name, v);
    }
    if (out.empty()) err = "empty rule; write 'drop' to leave a speaker out";
    return !out.empty();
}

}  // namespace

bool room_load(const std::string &path, room_config &out, std::string &err)
{
    std::ifstream f(path);
    if (!f) {
        err = path + ": cannot open";
        return false;
    }
    std::string line;
    for (int n = 1; std::getline(f, line); n++) {
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        const std::string at = path + ":" + std::to_string(n) + ": ";
        const size_t colon = line.find(':');
        if (colon == std::string::npos) {
            err = at + "expected 'name: value'";
            return false;
        }
        const std::string key = trim(line.substr(0, colon)), value = trim(line.substr(colon + 1));
        if (key == "layout") {
            if (layout_speakers(value).empty()) {
                err = at + "unknown layout '" + value + "'";
                return false;
            }
            out.layout = value;
        } else if (key == "headroom") {
            out.auto_headroom = value == "auto";
            if (!out.auto_headroom && (!number(value, out.headroom_db)
                                       || out.headroom_db < 0.0 || out.headroom_db > 40.0)) {
                err = at + "headroom must be 'auto' or 0 to 40 dB";
                return false;
            }
        } else if (key == "correction") {
            if (value.empty()) {
                err = at + "correction needs a file or folder";
                return false;
            }
            /* A relative name is beside the room file. */
            out.correction = (std::filesystem::path(path).parent_path() / value).string();
        } else if (key == "binaural") {
            if (value != "direct" && value != "ambient" && value != "reverberant") {
                err = at + "binaural must be direct, ambient or reverberant";
                return false;
            }
            out.binaural = value;
        } else if (key == "correction-order") {
            std::istringstream names(value);
            out.correction_order.clear();
            for (std::string s; names >> s;) {
                if (!has(layout_speakers("9.1.6"), s) || has(out.correction_order, s)) {
                    err = at + "unknown or repeated speaker '" + s + "'";
                    return false;
                }
                out.correction_order.push_back(s);
            }
            if (out.correction_order.empty()) {
                err = at + "correction-order needs speaker names";
                return false;
            }
        } else if (has(layout_speakers("9.1.6"), key)) {
            for (const auto &r : out.folds) {
                if (r.first == key) {
                    err = at + "second rule for " + key;
                    return false;
                }
            }
            std::vector<room_config::option> options;
            for (size_t p = 0; p <= value.size();) {
                const size_t q = std::min(value.find('|', p), value.size());
                room_config::option o;
                std::string why;
                if (!parse_option(value.substr(p, q - p), o, why)) {
                    err = at + why;
                    return false;
                }
                options.push_back(o);
                p = q + 1;
            }
            out.folds.emplace_back(key, options);
        } else {
            err = at + "unknown setting or speaker '" + key + "'";
            return false;
        }
    }
    if (!out.binaural.empty()) {
        /* Headphones are two speakers, and no room. */
        if (out.layout.empty()) out.layout = "stereo";
        if (out.layout != "stereo") {
            err = path + ": binaural is for headphones, whose layout is stereo, not " + out.layout;
            return false;
        }
        if (!out.correction.empty()) {
            err = path + ": binaural is for headphones, which have no room to correct; take out correction";
            return false;
        }
    }
    return true;
}

/* Where the sound of a missing speaker goes if the room file does not say:
 * the rules of rooms/example.conf. */
const std::vector<std::pair<std::string, std::vector<room_config::option>>> &usual_folds()
{
    static const double h = -3.0;
    static const std::vector<std::pair<std::string, std::vector<room_config::option>>> rules = {
        {"Lw",  {{{"L", h}, {"Lss", h}}, {{"L", 0.0}}}},
        {"Rw",  {{{"R", h}, {"Rss", h}}, {{"R", 0.0}}}},
        {"Ltm", {{{"Ltf", h}, {"Ltr", h}}, {{"Lss", h}}, {{"L", h}}}},
        {"Rtm", {{{"Rtf", h}, {"Rtr", h}}, {{"Rss", h}}, {{"R", h}}}},
        {"Ltf", {{{"L", h}}}},
        {"Rtf", {{{"R", h}}}},
        {"Ltr", {{{"Lrs", h}}, {{"Lss", h}}, {{"L", h}}}},
        {"Rtr", {{{"Rrs", h}}, {{"Rss", h}}, {{"R", h}}}},
        {"Lrs", {{{"Lss", 0.0}}, {{"L", h}}}},
        {"Rrs", {{{"Rss", 0.0}}, {{"R", h}}}},
        {"Lss", {{{"Lrs", 0.0}}, {{"L", h}}}},
        {"Rss", {{{"Rrs", 0.0}}, {{"R", h}}}},
        {"C",   {{{"L", h}, {"R", h}}}},
        {"LFE", {{}}},
    };
    return rules;
}

bool mix_make(const room_config &cfg, const std::vector<std::string> &file,
              const std::vector<std::string> &room, mix_plan &out, std::string &err)
{
    const auto row_of = [&room](const std::string &s) {
        return (size_t)(std::find(room.begin(), room.end(), s) - room.begin());
    };
    out = mix_plan{};
    out.rows.resize(room.size());
    bool folded = false;
    for (size_t c = 0; c < file.size(); c++) {
        if (has(room, file[c])) {
            out.rows[row_of(file[c])].push_back({(int)c, 1.0});
            continue;
        }
        /* The room file's rule, and where it has none that fits, the usual one. */
        const room_config::option *use = nullptr;
        for (const auto *rules : {&cfg.folds, &usual_folds()}) {
            for (const auto &r : *rules) {
                if (use || r.first != file[c]) continue;
                for (const auto &o : r.second) {
                    if (std::all_of(o.begin(), o.end(), [&](const auto &t) { return has(room, t.first); })) {
                        use = &o;
                        break;
                    }
                }
            }
        }
        if (!use) {
            err = "the room has no " + file[c] + " and no speaker that could play it instead";
            return false;
        }
        std::string note = file[c] + (use->empty() ? " dropped" : " ->");
        for (const auto &t : *use) {
            char b[48];
            snprintf(b, sizeof(b), " %s %+g dB", t.first.c_str(), t.second);
            note += b;
            out.rows[row_of(t.first)].push_back({(int)c, std::pow(10.0, t.second / 20.0)});
            folded = true;
        }
        out.notes.push_back(note);
    }
    if (!folded) return true;          /* nothing is added up: leave the level alone */

    double level = std::pow(10.0, -cfg.headroom_db / 20.0);
    if (cfg.auto_headroom) {
        /* The most any speaker could get with every channel at full scale. */
        double worst = 1.0;
        for (const auto &row : out.rows) {
            double sum = 0.0;
            for (const auto &t : row) sum += t.gain;
            worst = std::max(worst, sum);
        }
        level = 1.0 / worst;
        out.spare_db = 20.0 * std::log10(worst);
    }
    if (level != 1.0)
        for (auto &row : out.rows)
            for (auto &t : row) t.gain *= level;
    out.level_db = 20.0 * std::log10(level);
    return true;
}

mixer::mixer(std::vector<std::vector<mix_term>> rows, int file_channels, double spare_db, fold_level *level)
    : spare_(std::pow(10.0, spare_db / 20.0)), level_(spare_db > 0.0 ? level : nullptr), rows_(std::move(rows)),
      file_row_((size_t)file_channels * 3)
{
}

/* The largest sample that dither cannot carry over the top. */
static const double FULL = 8388606.0;

/* The same sums, raised by `want` at most: by less where a peak would clip,
 * and then for as long as the music goes on. */
void mixer::run_lifted(const uint8_t *in, int frames, uint8_t *const *out, double want)
{
    const size_t rows = rows_.size();
    sums_.resize((size_t)frames * rows);
    double peak = 0.0;
    for (int i = 0; i < frames; i++, in += file_row_) {
        for (size_t r = 0; r < rows; r++) {
            double sum = 0.0;
            for (const auto &t : rows_[r]) {
                const uint8_t *s = in + (size_t)t.channel * 3;
                const int32_t v = (int32_t)((uint32_t)s[0] << 24 | (uint32_t)s[1] << 16
                                            | (uint32_t)s[2] << 8) >> 8;
                sum += v * t.gain;
            }
            sums_[(size_t)i * rows + r] = sum;
            peak = std::max(peak, std::fabs(sum));
        }
    }
    /* A pause between two albums: the next one starts afresh. */
    quiet_ = peak == 0.0 ? quiet_ + frames : 0;
    if (quiet_ >= 48000) cap_ = 0.0;
    if (peak * want > FULL && (cap_ == 0.0 || FULL / peak < cap_)) cap_ = FULL / peak;
    const double to = cap_ != 0.0 && cap_ < want ? cap_ : want;
    level_->lowered_db.store(to < want ? 20.0 * std::log10(want / to) : 0.0, std::memory_order_relaxed);

    /* Down at once if it must, by the sample that would clip; up slowly. */
    double from = gain_;
    int by = frames;
    if (to > from) {
        gain_ = std::min(to, from * std::pow(10.0, frames / 48000.0));    /* 20 dB in a second at 48 kHz */
    } else {
        gain_ = to;
        for (int i = 0; i < frames && by == frames; i++)
            for (size_t r = 0; r < rows; r++)
                if (std::fabs(sums_[(size_t)i * rows + r]) * from > FULL) by = i;
    }
    for (int i = 0; i < frames; i++) {
        const double g = i >= by ? gain_ : from + (gain_ - from) * ((double)i / by);
        for (size_t r = 0; r < rows; r++) {
            uint8_t *o = out[r] + i * 3;
            if (rows_[r].empty()) {
                memset(o, 0, 3);
                continue;
            }
            long v = std::lrint(sums_[(size_t)i * rows + r] * g + dither());
            if (v > 8388607 || v < -8388608) {
                v = v > 0 ? 8388607 : -8388608;
                clipped_++;
            }
            o[0] = (uint8_t)(v >> 16);
            o[1] = (uint8_t)(v >> 8);
            o[2] = (uint8_t)v;
        }
    }
}

/* Triangular, +-1 LSB of 24 bits: the sum of two uniform values. */
double mixer::dither()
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

void mixer::run(const uint8_t *in, int frames, uint8_t *const *out)
{
    if (level_) {
        const double headroom = level_->headroom_db.load(std::memory_order_relaxed);
        /* The automatic headroom is `spare_`; less of it raises the level. */
        const double want = std::isnan(headroom) ? 1.0
            : std::min(spare_, std::max(1.0, spare_ * std::pow(10.0, -std::max(0.0, headroom) / 20.0)));
        if (want != 1.0 || gain_ != 1.0) {
            run_lifted(in, frames, out, want);
            return;
        }
        cap_ = 0.0;
    }
    for (int i = 0; i < frames; i++, in += file_row_) {
        for (size_t r = 0; r < rows_.size(); r++) {
            const auto &row = rows_[r];
            uint8_t *o = out[r] + i * 3;
            if (row.empty()) {
                memset(o, 0, 3);
                continue;
            }
            if (row.size() == 1 && row[0].gain == 1.0) {
                memcpy(o, in + (size_t)row[0].channel * 3, 3);
                continue;
            }
            double sum = dither();
            for (const auto &t : row) {
                const uint8_t *s = in + (size_t)t.channel * 3;
                const int32_t v = (int32_t)((uint32_t)s[0] << 24 | (uint32_t)s[1] << 16
                                            | (uint32_t)s[2] << 8) >> 8;
                sum += v * t.gain;
            }
            long v = std::lrint(sum);
            if (v > 8388607 || v < -8388608) {
                v = v > 0 ? 8388607 : -8388608;
                clipped_++;
            }
            o[0] = (uint8_t)(v >> 16);
            o[1] = (uint8_t)(v >> 8);
            o[2] = (uint8_t)v;
        }
    }
}
