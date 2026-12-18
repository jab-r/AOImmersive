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

    /* A fold whose headroom is given back: 7.1.4 in stereo, in packets of 48. */
    {
        mix_plan fold;
        mix_make(none, layout_speakers("7.1.4"), layout_speakers("stereo"), fold, err);
        check("the automatic headroom is what can be given back", std::fabs(fold.spare_db + fold.level_db) < 1e-9 && fold.spare_db > 13.0);
        const int F = 48, P = 3000;
        std::vector<uint8_t> music((size_t)F * P * 36), a((size_t)F * P * 3), b(a), a2(a), b2(a);
        /* Quiet music, with one burst of every channel at full scale. */
        uint32_t r = 7;
        for (int i = 0; i < F * P; i++)
            for (int ch = 0; ch < 12; ch++) {
                r = r * 1664525u + 1013904223u;
                const bool burst = i >= F * 1000 + 17 && i < F * 1000 + 40;
                put(&music[((size_t)i * 12 + (size_t)ch) * 3], burst ? 8388607 : (int32_t)(r >> 12) % 400000 - 200000);
            }
        auto play = [&](mixer &mx, std::vector<uint8_t> &l, std::vector<uint8_t> &rr, int from, int to) {
            for (int k = from; k < to; k++) {
                uint8_t *o[2] = {&l[(size_t)k * F * 3], &rr[(size_t)k * F * 3]};
                mx.run(&music[(size_t)k * F * 36], F, o);
            }
        };
        fold_level lv;
        mixer plain(fold.rows, 12), same(fold.rows, 12, fold.spare_db, &lv);
        play(plain, a, b, 0, P);
        play(same, a2, b2, 0, P);
        check("with nothing asked for, a fold is as it was, bit for bit", a == a2 && b == b2 && same.clipped() == plain.clipped());

        lv.headroom_db.store(3.0);
        mixer up(fold.rows, 12, fold.spare_db, &lv);
        play(up, a2, b2, 0, 990);
        double gain = 0;
        for (int i = F * 900; i < F * 990; i++) gain += (double)get(&a2[(size_t)i * 3]) / get(&a[(size_t)i * 3]) / (F * 90);
        printf("  3 dB of headroom in place of %.1f: %+.2f dB\n", fold.spare_db, 20 * std::log10(gain));
        check("less headroom is that much louder", std::fabs(20 * std::log10(gain) - (fold.spare_db - 3.0)) < 0.05
              && lv.lowered_db.load() == 0.0);
        play(up, a2, b2, 990, 2000);
        bool smooth = true;
        int32_t top = 0;
        for (int i = F * 1000; i < F * 1001; i++) top = std::max(top, std::abs(get(&a2[(size_t)i * 3])));
        for (int i = F * 990 + 1; i < F * 1000 + 17; i++)    /* no step in the level before the burst */
            smooth &= std::abs(get(&a2[(size_t)i * 3]) - get(&a2[(size_t)(i - 1) * 3])) < 2000000;
        gain = 0;
        for (int i = F * 1900; i < F * 2000; i++) gain += (double)get(&a2[(size_t)i * 3]) / get(&a[(size_t)i * 3]) / (F * 100);
        printf("  after a burst at full scale: %+.2f dB, top %d, lowered by %.1f dB\n", 20 * std::log10(gain), top, lv.lowered_db.load());
        check("a peak that would clip does not, and turns the level down for good", up.clipped() == 0 && top > 8300000
              && smooth && std::fabs(20 * std::log10(gain)) < 0.05 && std::fabs(lv.lowered_db.load() - (fold.spare_db - 3.0)) < 0.05);
        /* A second of silence, and it starts afresh. */
        std::vector<uint8_t> hush((size_t)F * 36, 0), sink((size_t)F * 3);
        uint8_t *o[2] = {sink.data(), sink.data()};
        for (int k = 0; k < 1001; k++) up.run(hush.data(), F, o);
        play(up, a2, b2, 2000, 3000);
        gain = 0;
        for (int i = F * 2900; i < F * 3000; i++) gain += (double)get(&a2[(size_t)i * 3]) / get(&a[(size_t)i * 3]) / (F * 100);
        check("after a second of silence the level is back", std::fabs(20 * std::log10(gain) - (fold.spare_db - 3.0)) < 0.05);
        lv.headroom_db.store(NAN);
        play(up, a2, b2, 2000, 2002);
        play(up, a2, b2, 2002, 2100);
        bool back = true;
        for (int i = F * 2002; i < F * 2100; i++) back &= std::abs(get(&a2[(size_t)i * 3]) - get(&a[(size_t)i * 3])) <= 2;
        check("and asked for no more, it is the automatic one again", back);
        mixer fixed({{{0, 0.5}, {1, 0.5}}}, 2, 0.0, &lv);
        lv.headroom_db.store(0.0);
        fixed.run(in.data(), 2, out);
        check("a level that a room file set is left alone", get(&o0[0]) >= 8388606 && get(&o0[0]) <= 8388607);
    }

    printf("mix-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
