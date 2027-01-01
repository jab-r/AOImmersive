/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "speakers.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace {

/* Stream order: the order of 9.1.6 in driver/provision.sh. */
const std::vector<std::string> ORDER = {
    "L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Lw", "Rw",
    "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr",
};

}  // namespace

std::vector<std::string> layout_speakers(const std::string &layout)
{
    if (layout == "9.1.6") return ORDER;
    if (layout == "7.1.6")
        return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs",
                "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr"};
    if (layout == "7.1.4")
        return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Ltf", "Rtf", "Ltr", "Rtr"};
    if (layout == "7.1") return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs"};
    if (layout == "5.1") return {"L", "R", "C", "LFE", "Lss", "Rss"};
    if (layout == "quad") return {"L", "R", "Lss", "Rss"};
    if (layout == "stereo") return {"L", "R"};

    char *end = nullptr;
    const long n = strtol(layout.c_str(), &end, 10);
    if (layout.empty() || *end != 0 || n < 1 || n > 64) return {};
    std::vector<std::string> v;
    for (long i = 1; i <= n; i++) {
        char b[32];
        snprintf(b, sizeof(b), "ch%02ld", i);
        v.emplace_back(b);
    }
    return v;
}

std::vector<std::string> mask_speakers(uint32_t mask, int channels)
{
    /* Bit 0 upwards; empty where this project has no such speaker. The
     * "left/right of centre" pair is where a file puts the wides. */
    static const char *const NAMES[18] = {
        "L", "R", "C", "LFE", "Lrs", "Rrs", "Lw", "Rw", "", "Lss", "Rss",
        "", "Ltf", "", "Rtf", "Ltr", "", "Rtr",
    };
    /* In 5.1 the surround pair may be marked as "back" or as "side"; both
     * mean the one surround pair, which a 7.1 room plays from the sides. */
    const bool one_pair = (mask & 0x634u) == 0x034u;

    std::vector<std::string> v;
    for (int b = 0; b < 32; b++) {
        if (!(mask >> b & 1u)) continue;
        if (b >= 18 || NAMES[b][0] == 0) return {};
        v.emplace_back(NAMES[one_pair && (b == 4 || b == 5) ? b + 5 : b]);
    }
    if ((int)v.size() != channels) return {};
    return v;
}

std::vector<std::string> speakers_of_count(int channels)
{
    for (const char *layout : {"quad", "5.1", "7.1", "7.1.4", "7.1.6", "9.1.6"}) {
        const auto v = layout_speakers(layout);
        if ((int)v.size() == channels) return v;
    }
    return {};
}

std::vector<std::string> in_stream_order(const std::vector<std::string> &speakers)
{
    std::vector<std::string> v;
    for (const auto &s : ORDER)
        if (std::find(speakers.begin(), speakers.end(), s) != speakers.end()) v.push_back(s);
    return v.size() == speakers.size() ? v : speakers;
}
