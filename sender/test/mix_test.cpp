/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* mix-test: the room file and the fold-down arithmetic. */

#include "mix.hpp"
#include "speakers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <unistd.h>

static int fails;

static void check(const char *what, bool ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

static bool load(const std::string &text, room_config &c, std::string &err)
{
    char p[] = "/tmp/mix-test-XXXXXX";
    close(mkstemp(p));
    std::ofstream(p) << text;
    c = room_config{};
    err.clear();
    const bool ok = room_load(p, c, err);
    unlink(p);
    return ok;
}

static void put(uint8_t *p, int32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

static int32_t get(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8) >> 8;
}

int main(int argc, char **argv)
{
    room_config c;
    std::string err;
    mix_plan p;

    check("good file", load("layout: 5.1 # x\nheadroom: 6\nC: L -3 R -3\nLFE: drop\n", c, err)
          && c.layout == "5.1" && !c.auto_headroom && c.folds.size() == 2 && c.folds[1].second[0].empty());
    check("wrong speaker refused", !load("Lx: L 0\n", c, err) && !load("C: Lx 0\n", c, err));
    check("missing level refused", !load("C: L\n", c, err) && !load("C: L -3 |\n", c, err));
    check("second rule refused", !load("C: L 0\nC: R 0\n", c, err));
    check("wrong layout refused", !load("layout: 4.2\n", c, err));
    check("error names the line", err.find(":1:") != std::string::npos);

    /* The example must cover every album layout in every room layout. */
    const std::vector<std::string> layouts = {"9.1.6", "7.1.6", "7.1.4", "7.1", "5.1", "quad", "stereo"};
    room_config ex;
    if (argc < 2 || !room_load(argv[1], ex, err)) {
        printf("  example room file: %s FAIL\n", err.c_str());
        return 1;
    }
    bool all = true, safe = true, exact = true;
    for (const auto &from : layouts) {
        for (const auto &to : layouts) {
            const auto f = layout_speakers(from), t = layout_speakers(to);
            if (!mix_make(ex, f, t, p, err)) {
                printf("  %s in %s: %s\n", from.c_str(), to.c_str(), err.c_str());
                all = false;
                continue;
            }
            for (const auto &r : p.rows) {
                double s = 0;
                for (const auto &x : r) s += x.gain;
                if (s > 1.0 + 1e-12) safe = false;
            }
            bool fits = true;
            for (const auto &s : f) fits &= std::find(t.begin(), t.end(), s) != t.end();
            if (fits)
                for (const auto &r : p.rows) exact &= r.empty() || (r.size() == 1 && r[0].gain == 1.0);
        }
    }
    /* Without a room file the same rules apply: they are built in. */
    bool same = true;
    const room_config none;
    for (const auto &from : layouts) {
        for (const auto &to : layouts) {
            mix_plan q;
            const auto f = layout_speakers(from), t = layout_speakers(to);
            if (!mix_make(none, f, t, q, err) || !mix_make(ex, f, t, p, err) || q.rows.size() != p.rows.size()
                || q.notes != p.notes || q.level_db != p.level_db) {
                printf("  %s in %s without a room file differs\n", from.c_str(), to.c_str());
                same = false;
                continue;
            }
            for (size_t r = 0; r < q.rows.size(); r++) {
                same &= q.rows[r].size() == p.rows[r].size();
                for (size_t k = 0; same && k < q.rows[r].size(); k++)
                    same &= q.rows[r][k].channel == p.rows[r][k].channel && q.rows[r][k].gain == p.rows[r][k].gain;
            }
        }
    }
    check("without a room file, the rules of the example apply", same);
    room_config own;
    check("a room file's rule comes before the built-in one",
          load("C: L 0\n", own, err) && mix_make(own, {"C", "LFE"}, layout_speakers("stereo"), p, err)
          && p.rows[0].size() == 1 && p.rows[1].empty());
    check("a rule that does not fit the room gives way to the built-in one",
          load("C: Lw 0\n", own, err) && mix_make(own, {"C"}, layout_speakers("stereo"), p, err)
          && p.rows[0].size() == 1 && p.rows[1].size() == 1);
    check("a room without L and R cannot take a centre", !mix_make(none, {"C"}, {"Lss", "Rss"}, p, err));
    mix_make(none, layout_speakers("7.1.4"), layout_speakers("stereo"), p, err);
    printf("  7.1.4 in stereo: %zu and %zu channels in L and R, level %.1f dB\n", p.rows[0].size(), p.rows[1].size(), p.level_db);
    check("example covers every album in every room", all);
    check("automatic headroom can never clip", safe);
    check("albums that fit are plain copies", exact);

    /* Alternatives: the first the room can play. */
    mix_make(ex, {"Ltm"}, layout_speakers("7.1.4"), p, err);
    check("middle height to the heights", !p.rows[8].empty() && !p.rows[10].empty() && p.rows[0].empty());
    mix_make(ex, {"Ltm"}, layout_speakers("stereo"), p, err);
    check("middle height to the front without heights", !p.rows[0].empty());

    /* Arithmetic: mean and noise of a dithered sum, and the clip count. */
    const int N = 200000;
    std::vector<uint8_t> in((size_t)N * 6), o0((size_t)N * 3), o1((size_t)N * 3);
    for (int i = 0; i < N; i++) {
        put(&in[(size_t)i * 6], -123456);
        put(&in[(size_t)i * 6 + 3], 1000003);
    }
    uint8_t *out[2] = {o0.data(), o1.data()};
    mixer m({{{0, 0.5}, {1, 0.25}}, {{1, 1.0}}}, 2);
    m.run(in.data(), N, out);
    double mean = 0, var = 0;
    bool copy = true;
    for (int i = 0; i < N; i++) {
        const double d = get(&o0[(size_t)i * 3]) - (-123456 * 0.5 + 1000003 * 0.25);
        mean += d / N;
        var += d * d / N;
        copy &= get(&o1[(size_t)i * 3]) == 1000003;
    }
    printf("  dithered sum: mean error %.4f LSB, noise %.3f LSB RMS\n", mean, std::sqrt(var));
    check("sum is right, with TPDF dither noise (0.5 LSB)", std::fabs(mean) < 0.01 && std::fabs(std::sqrt(var) - 0.5) < 0.01);
    check("untouched speaker is a copy", copy);

    put(&in[0], 8388607);
    put(&in[3], 8388607);
    put(&in[6], -8388608);
    put(&in[9], -8388608);
    mixer m2({{{0, 1.0}, {1, 1.0}}}, 2);
    m2.run(in.data(), 2, out);
    check("overload clips and is counted", get(&o0[0]) == 8388607 && get(&o0[3]) == -8388608 && m2.clipped() == 2);

    printf("mix-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
