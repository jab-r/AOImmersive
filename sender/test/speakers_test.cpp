/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* speakers-test: file channels must reach the right speaker whatever order
 * the file and the room list them in. */

#include "mix.hpp"
#include "speakers.hpp"

#include <cstdio>

static int fails;

static std::string join(const std::vector<std::string> &v)
{
    std::string s;
    for (const auto &x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

static void check(const char *what, const std::string &got, const std::string &want)
{
    const bool ok = got == want;
    printf("  %s: %s%s%s\n", what, got.c_str(), ok ? "  ok" : "  FAIL, want ", ok ? "" : want.c_str());
    fails += !ok;
}

static void check_route(const char *what, uint32_t mask, int ch, const char *layout, const std::string &want)
{
    mix_plan p;
    std::string s, err;
    if (!mix_make(room_config{}, mask_speakers(mask, ch), layout_speakers(layout), p, err)) s = "refused";
    else for (const auto &r : p.rows)
        s += (s.empty() ? "" : " ") + (r.empty() ? std::string("-") : std::to_string(r[0].channel + 1));
    check(what, s, want);
}

int main()
{
    check("14 channels without names", join(speakers_of_count(14)), join(layout_speakers("7.1.6")));
    check("13 channels without names", join(speakers_of_count(13)), "");
    check("7.1.4 file", join(mask_speakers(0x2D63F, 12)), "L R C LFE Lrs Rrs Lss Rss Ltf Rtf Ltr Rtr");
    check("7.1 file", join(mask_speakers(0x63F, 8)), "L R C LFE Lrs Rrs Lss Rss");
    check("5.1 file, back", join(mask_speakers(0x3F, 6)), "L R C LFE Lss Rss");
    check("5.1 file, side", join(mask_speakers(0x60F, 6)), "L R C LFE Lss Rss");
    check("quad file, side", join(mask_speakers(0x603, 4)), "L R Lss Rss");
    check("quad file, back", join(mask_speakers(0x33, 4)), "L R Lrs Rrs");
    check("7.1 file with wides", join(mask_speakers(0xFF, 8)), "L R C LFE Lss Rss Lw Rw");
    check("no mask", join(mask_speakers(0, 12)), "");
    check("mask with a speaker we do not name", join(mask_speakers(0x70F, 7)), "");
    check("7.1.4 in stream order", join(in_stream_order(mask_speakers(0x2D63F, 12))),
          join(layout_speakers("7.1.4")));
    check_route("7.1.4 file in a 7.1.4 room", 0x2D63F, 12, "7.1.4", "1 2 3 4 7 8 5 6 9 10 11 12");
    check_route("7.1.4 file in a 9.1.6 room", 0x2D63F, 12, "9.1.6", "1 2 3 4 7 8 5 6 - - 9 10 - - 11 12");
    check_route("7.1 file in a 9.1.6 room", 0x63F, 8, "9.1.6", "1 2 3 4 7 8 5 6 - - - - - - - -");
    check_route("quad file in a 7.1.4 room", 0x603, 4, "7.1.4", "1 2 - - 3 4 - - - - - -");
    /* The heights are added to the speakers below them, which keep their own channel first. */
    check_route("7.1.4 file in a 7.1 room", 0x2D63F, 12, "7.1", "1 2 3 4 7 8 5 6");
    check_route("7.1.4 file in a room of unnamed speakers", 0x2D63F, 12, "2", "refused");
    printf("speakers-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
