/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* correct-test: room correction, from files on disk to what the player hands
 * to the sending thread, compared with the same sums done the slow way. */

#include "correct.hpp"
#include "speakers.hpp"
#ifdef HAVE_CONVOLVER
#include "filter_cfg.hpp"
#include "filters.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include <unistd.h>    // mkdtemp, on macOS

namespace fs = std::filesystem;

static int fails;
static fs::path dir;
static std::mt19937 rng(1);

static void check(const char *what, bool ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

static void le(std::string &s, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) s += (char)(v >> (8 * i) & 0xFF);
}

/* fmt 1: 24-bit values; fmt 3: 32-bit float. */
static std::string wav(const std::string &name, int rate, int ch, uint32_t mask, int fmt,
                       const std::vector<double> &v)
{
    const int bytes = fmt == 1 ? 3 : 4;
    std::string d, s = "RIFF";
    for (double x : v) {
        const float f = (float)x;
        uint32_t u = (uint32_t)(int32_t)x;
        if (fmt == 3) memcpy(&u, &f, 4);
        le(d, u, bytes);
    }
    le(s, (uint32_t)(60 + d.size()), 4);
    s += "WAVEfmt ";
    le(s, 40, 4);
    le(s, 0xFFFE, 2);
    le(s, (uint32_t)ch, 2);
    le(s, (uint32_t)rate, 4);
    le(s, (uint32_t)(rate * ch * bytes), 4);
    le(s, (uint32_t)(ch * bytes), 2);
    le(s, (uint32_t)(bytes * 8), 2);
    le(s, 22, 2);
    le(s, (uint32_t)(bytes * 8), 2);
    le(s, mask, 4);
    le(s, (uint32_t)fmt, 2);
    s += std::string("\0\0\0\0\x10\0\x80\0\0\xAA\0\x38\x9B\x71" "data", 18);
    le(s, (uint32_t)d.size(), 4);
    std::ofstream(dir / name, std::ios::binary) << s << d;
    return (dir / name).string();
}

static std::string text(const std::string &name, const std::string &t)
{
    std::ofstream(dir / name) << t;
    return (dir / name).string();
}

static std::vector<double> noise(size_t n, double amp)
{
    std::uniform_int_distribution<int32_t> d(-(int32_t)amp, (int32_t)amp);
    std::vector<double> v(n);
    for (double &x : v) x = d(rng);
    return v;
}

struct result {
    std::unique_ptr<block_filter> filter;
    std::vector<std::vector<double>> out;     /* [speaker][frame], in LSB */
    std::vector<std::string> notes;
    std::string err;
};

/* As tx_main() does it. */
static result play(const std::string &room_text, const std::vector<std::string> &files,
                   size_t stop_after = SIZE_MAX, bool loop = false)
{
    result r;
    room_config c;
    std::vector<track> tracks;
    if (!room_load(text("room.conf", room_text), c, r.err) || !find_tracks(files, tracks, r.err)) return r;
    const auto room = layout_speakers(c.layout);
    room_config folds = c;
    folds.auto_headroom = false;
    folds.headroom_db = 0.0;
    mix_plan p;
    if (!mix_make(folds, mask_speakers(tracks[0].info.mask, tracks[0].info.channels), room, p, r.err)) return r;
    r.filter = correct_make(c, tracks, p.rows, room, r.notes, r.err);
    if (!r.filter) return r;
    r.out.resize(room.size());
    fflush(stdout);
    player pl(tracks, loop, r.filter.get());
    std::vector<uint8_t> b(48 * room.size() * 3);
    while (r.out[0].size() < stop_after) {
        const auto got = pl.read(b.data(), 48);
        if (got == player::END) break;
        if (got == player::UNDERRUN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        for (size_t i = 0; i < 48 * room.size(); i++)
            r.out[i % room.size()].push_back((int32_t)((uint32_t)b[i * 3] << 24 | (uint32_t)b[i * 3 + 1] << 16
                                                       | (uint32_t)b[i * 3 + 2] << 8) >> 8);
    }
    return r;
}

static bool refused(const std::string &room_text, const std::string &file, const char *says)
{
    const result r = play(room_text, {file});
    const bool ok = !r.filter && r.err.find(says) != std::string::npos;
    if (!ok) printf("  got '%s', not '%s'\n", r.err.c_str(), says);
    return ok;
}

int main()
{
    std::string name = (fs::temp_directory_path() / "correct-test-XXXXXX").string();
    if (!mkdtemp(name.data())) return 2;
    dir = name;

    /* A 7.1 album in two files, whose join is inside a filter block. */
    const size_t A = 100003, B = 60001, N = A + B;
    const auto song = noise(N * 8, 8388607);
    const std::string a = wav("a.wav", 48000, 8, 0x63F, 1, {song.begin(), song.begin() + (ptrdiff_t)A * 8});
    const std::string b = wav("b.wav", 48000, 8, 0x63F, 1, {song.begin() + (ptrdiff_t)A * 8, song.end()});

    /* A unit impulse for each channel, channel n delayed by n + 1 ms. */
    wav("one.wav", 48000, 1, 0, 3, {1.0});
    std::string each;
    for (int i = 0; i < 8; i++) {
        const std::string n = std::to_string(i);
        each += "one.wav\n0\n" + n + ".0\n" + n + ".0\n";
    }
    const std::string delays = "0 0 0 0 0 0 0 0\n1 2 3 4 5 6 7 8\n";
    text("delay.cfg", "48000 8 8 63F\n" + delays + each);

#ifndef HAVE_CONVOLVER
    check("refused when built without Convolver", refused("layout: 7.1\ncorrection: delay.cfg\n", a, "built without"));
#else
    result r = play("layout: 7.1\ncorrection: delay.cfg\n", {a, b});
    /* The file has the rears on 4 and 5 and the sides on 6 and 7; the room
     * has them the other way round. */
    const size_t from[8] = {0, 1, 2, 3, 6, 7, 4, 5};
    const auto delayed = [&](const result &x, const size_t *delay_of, size_t total) {
        if (x.out.size() != 8 || x.out[0].size() < total) return false;
        for (size_t s = 0; s < 8; s++)
            for (size_t i = 0; i < x.out[s].size(); i++) {
                const size_t d = (delay_of[s] + 1) * 48;
                const double want = i >= d && i - d < N ? song[(i - d) * 8 + from[s]] : 0.0;
                if (x.out[s][i] != want) return false;
            }
        return true;
    };
    if (!r.err.empty()) printf("  %s\n", r.err.c_str());
    check("each speaker gets its own filter, bit for bit, without a gap and to the end",
          delayed(r, from, N + 8 * 48));

    /* The same filters, with a room file that says they are in stream order. */
    const size_t same[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    r = play("layout: 7.1\ncorrection: delay.cfg\ncorrection-order: L R C LFE Lss Rss Lrs Rrs\n", {a, b});
    check("correction-order is followed", delayed(r, same, N + 8 * 48));

    r = play("layout: 7.1\ncorrection: delay.cfg\n", {a, b}, 3 * N, true);
    bool loops = r.out.size() == 8 && r.out[0].size() >= 3 * N;
    for (size_t i = 48; loops && i < 3 * N; i++) loops = r.out[0][i] == song[(i - 48) % N * 8];
    check("repeating has no gap", loops);

    /* 7.1.4 folded into 5.1, where one filter feeds a second speaker too. */
    const size_t M = 5000, T = 700;
    const auto song2 = noise(M * 12, 8388607);
    const std::string c = wav("c.wav", 48000, 12, 0x2D63F, 1, song2);
    std::vector<double> ir(T * 6);
    for (size_t i = 0; i < ir.size(); i++) ir[i] = (float)(std::cos((double)(i * i % 977)) * std::exp(-(double)(i / 6) / 60.0) / 4);
    wav("ir.wav", 48000, 6, 0, 3, ir);
    std::string six = "48000 6 6 3F\n0 0 0 0 0 0\n0 0 0 0 0 0\n";
    for (int i = 0; i < 6; i++) {
        const std::string n = std::to_string(i);
        six += "ir.wav\n" + n + "\n" + n + ".0\n" + n + ".0" + (i == 0 ? " 3.5\n" : "\n");
    }
    text("six.cfg", six);
    const std::string rules = "layout: 5.1\ncorrection: six.cfg\nLtf: L -3\nRtf: R -3\nLtr: Lss -3\n"
        "Rtr: Rss -3\nLrs: Lss 0\nRrs: Rss 0\n";
    const double g = std::pow(10.0, -3.0 / 20.0);
    /* File: L R C LFE Lrs Rrs Lss Rss Ltf Rtf Ltr Rtr. Room: L R C LFE Lss Rss. */
    const std::vector<std::vector<std::pair<size_t, double>>> fold = {
        {{0, 1}, {8, g}}, {{1, 1}, {9, g}}, {{2, 1}}, {{3, 1}}, {{6, 1}, {4, 1}, {10, g}}, {{7, 1}, {5, 1}, {11, g}},
    };
    const auto folded = [&](size_t s, size_t i) {
        double v = 0.0;
        for (const auto &t : fold[s]) v += t.second * song2[i * 12 + t.first];
        return v;
    };
    const auto wanted = [&](size_t s, size_t i) {
        double v = 0.0;
        for (size_t k = i >= M ? i - M + 1 : 0; k < T && k <= i; k++) {
            v += ir[k * 6 + s] * folded(s, i - k);
            if (s == 3) v += 0.5 * ir[k * 6] * folded(0, i - k);
        }
        return v;
    };
    r = play(rules + "headroom: 30\n", {c});
    const double level = std::pow(10.0, -30.0 / 20.0);
    double worst = 0.0, sq = 0.0;
    size_t n = 0;
    for (size_t s = 0; s < r.out.size(); s++)
        for (size_t i = 0; i < std::min(r.out[s].size(), M + T - 1); i += 7, n++) {
            const double e = r.out[s][i] - level * wanted(s, i);
            worst = std::max(worst, std::fabs(e));
            sq += e * e;
        }
    const double rms = std::sqrt(sq / (double)std::max<size_t>(n, 1));
    printf("  fold-down and filters: error %.3f LSB RMS, %.3f at most, of %zu samples\n", rms, worst, n);
    check("only the dither differs", n > 4000 && worst <= 1.5 && std::fabs(rms - 0.5) < 0.02);
    check("nothing clipped", r.filter && r.filter->clipped() == 0);

    r = play(rules + "headroom: 0\n", {c});
    check("clipping is counted", r.filter && r.filter->clipped() > 0);
    r = play(rules, {c});
    double loud = 0.0, ratio = 0.0;
    size_t at = 0;
    for (size_t i = 0; r.filter && i < M; i++)
        if (std::fabs(r.out[4][i]) > loud) loud = std::fabs(r.out[4][at = i]);
    if (loud > 0.0) ratio = r.out[4][at] / wanted(4, at);
    printf("  automatic headroom: %+.1f dB\n", 20.0 * std::log10(ratio));
    check("automatic headroom turns down and never clips", r.filter && ratio < 1.0 && r.filter->clipped() == 0);

    /* Filters for another sample rate than the music's are resampled. A
     * filter of one sample stays one, so this album is still bit for bit,
     * each speaker as much later in time as before. */
    const size_t N2 = 20011;
    const auto song96 = noise(N2 * 8, 8388607);
    r = play("layout: 7.1\ncorrection: delay.cfg\n", {wav("d.wav", 96000, 8, 0x63F, 1, song96)});
    if (!r.err.empty()) printf("  %s\n", r.err.c_str());
    bool moved = r.out.size() == 8 && r.out[0].size() >= N2 + 8 * 96, told = false;
    for (size_t s = 0; moved && s < 8; s++)
        for (size_t i = 0; moved && i < r.out[s].size(); i++) {
            const size_t d = (from[s] + 1) * 96;
            moved = r.out[s][i] == (i >= d && i - d < N2 ? song96[(i - d) * 8 + from[s]] : 0.0);
        }
    for (const auto &n : r.notes) {
        if (n.find("48000 Hz") == std::string::npos) continue;
        printf("  %s\n", n.c_str());
        told = true;
    }
    check("delays for 48000 Hz on an album at 96000 Hz: bit for bit, and as long in time", moved);
    check("a note says that the filters were made for another rate", told);

    /* Filters of many samples: the same sound at 48000 and at 96000 Hz,
     * through the filters made for 48000 Hz, comes out the same. */
    const size_t H = 24000;
    std::vector<double> tones48(H * 6), tones96(2 * H * 6);
    for (size_t i = 0; i < 2 * H; i++)
        for (size_t ch = 0; ch < 6; ch++) {
            const double t = (double)i / 96000.0;
            const double v = std::round(1048576.0 * (std::sin(2.0 * M_PI * 400.0 * (double)(ch + 1) * t)
                                                   + std::sin(2.0 * M_PI * (3100.0 + 1700.0 * (double)ch) * t)));
            tones96[i * 6 + ch] = v;
            if (i % 2 == 0) tones48[i / 2 * 6 + ch] = v;
        }
    const std::string room51 = "layout: 5.1\ncorrection: six.cfg\nheadroom: 18\n";
    const result at48 = play(room51, {wav("t48.wav", 48000, 6, 0x3F, 1, tones48)});
    const result at96 = play(room51, {wav("t96.wav", 96000, 6, 0x3F, 1, tones96)});
    filter_cfg fc;
    filter_matrix fm;
    filter_resampling done;
    std::string why;
    if (!at48.err.empty() || !at96.err.empty()) printf("  %s %s\n", at48.err.c_str(), at96.err.c_str());
    if (!cfg_find((dir / "six.cfg").string(), 96000, 6, fc, why) || !filters_load(fc, fm, why)
        || !filters_resample(fm, 96000, why, &done))
        printf("  %s\n", why.c_str());
    for (const auto &n : at96.notes)
        if (n.find("48000 Hz") != std::string::npos) printf("  %s\n", n.c_str());
    worst = sq = 0.0;
    n = 0;
    for (size_t s = 0; s < at48.out.size() && s < at96.out.size(); s++)
        for (size_t i = 4000; i < H - 4000 && 2 * i + done.shift < at96.out[s].size() && i < at48.out[s].size(); i++, n++) {
            const double e = at96.out[s][2 * i + done.shift] - at48.out[s][i];
            worst = std::max(worst, std::fabs(e));
            sq += e * e;
        }
    printf("  filters for 48000 Hz on the same sound at 96000 Hz, %zu samples later: %.3f LSB RMS apart, %.3f at most, "
           "of %zu samples\n", done.shift, std::sqrt(sq / (double)std::max<size_t>(n, 1)), worst, n);
    check("resampled filters do the same to the music", n == 6 * (H - 8000) && done.shift > 0 && worst <= 3.0
          && std::sqrt(sq / (double)n) < 0.8);

    /* What must be refused. */
    const std::string order = "correction-order: ";
    check("wrong channel count", refused("layout: 7.1.4\ncorrection: delay.cfg\n", a, "12 input"));
    check("middle heights need an order", refused("layout: 7.1.6\ncorrection: delay.cfg\n", a, "correction-order"));
    check("incomplete order", refused("layout: 7.1\ncorrection: delay.cfg\n" + order + "L R C\n", a, "every speaker"));
    check("repeated speaker", refused("layout: 7.1\n" + order + "L R L\n", a, ":2:"));
    check("missing file", refused("layout: 7.1\ncorrection: none.cfg\n", a, "none.cfg"));
    text("quad.cfg", "48000 4 4 33\n0 0 0 0\n0 0 0 0\none.wav\n0\n0.0\n0.0\n");
    const std::string q = wav("q.wav", 48000, 4, 0x603, 1, noise(400, 9));
    check("mask of other speakers", refused("layout: quad\ncorrection: quad.cfg\n", q, "does not fit"));
    std::vector<double> dop(800);
    for (size_t i = 0; i < dop.size(); i++) dop[i] = (int32_t)((i / 8 % 2 ? 0xFA6969u : 0x056969u) << 8) >> 8;
    check("DSD", refused("layout: 7.1\ncorrection: delay.cfg\n", wav("e.wav", 48000, 8, 0x63F, 1, dop), "DoP"));
#endif

    fs::remove_all(dir);
    printf("correct-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
