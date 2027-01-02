/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* binaural-test: headphones. The room file's setting, and the renderer from
 * files on disk to what the player hands to the sending thread: which ear
 * hears which speaker, that files join without a gap and the end is played
 * out, the level, and that nothing clips. */

#include "binaural.hpp"
#include "speakers.hpp"

#include <algorithm>
#include <chrono>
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

static std::string text(const std::string &name, const std::string &t)
{
    std::ofstream(dir / name) << t;
    return (dir / name).string();
}

static bool room_refused(const std::string &room_text, const char *says)
{
    room_config c;
    std::string err;
    const bool ok = !room_load(text("room.conf", room_text), c, err) && err.find(says) != std::string::npos;
    if (!ok) printf("  got '%s', not '%s'\n", err.c_str(), says);
    return ok;
}

static void le(std::string &s, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) s += (char)(v >> (8 * i) & 0xFF);
}

/* 24-bit values, interleaved. */
static std::string wav(const std::string &name, int rate, int ch, uint32_t mask, const std::vector<double> &v)
{
    std::string d, s = "RIFF";
    for (double x : v) le(d, (uint32_t)(int32_t)x, 3);
    le(s, (uint32_t)(60 + d.size()), 4);
    s += "WAVEfmt ";
    le(s, 40, 4);
    le(s, 0xFFFE, 2);
    le(s, (uint32_t)ch, 2);
    le(s, (uint32_t)rate, 4);
    le(s, (uint32_t)(rate * ch * 3), 4);
    le(s, (uint32_t)(ch * 3), 2);
    le(s, 24, 2);
    le(s, 22, 2);
    le(s, 24, 2);
    le(s, mask, 4);
    le(s, 1, 2);
    s += std::string("\0\0\0\0\x10\0\x80\0\0\xAA\0\x38\x9B\x71" "data", 18);
    le(s, (uint32_t)d.size(), 4);
    std::ofstream(dir / name, std::ios::binary) << s << d;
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
    std::vector<double> ear[2];               /* in LSB */
    std::vector<std::string> notes;
    std::string err;
};

/* As make_plan() in tx.cpp does it for an album of more than two channels. */
static result play(const std::string &room_text, const std::vector<std::string> &files,
                   std::vector<std::string> speakers = {}, fold_level *level = nullptr)
{
    result r;
    room_config c;
    std::vector<track> tracks;
    if (!room_load(text("room.conf", room_text), c, r.err) || !find_tracks(files, tracks, r.err)) return r;
    if (speakers.empty()) speakers = mask_speakers(tracks[0].info.mask, tracks[0].info.channels);
    r.filter = binaural_make(c, tracks, speakers, level, r.notes, r.err);
    if (!r.filter) return r;
    fflush(stdout);
    player pl(tracks, false, r.filter.get());
    std::vector<uint8_t> b(480 * 2 * 3);
    for (;;) {
        const auto got = pl.read(b.data(), 480);
        if (got == player::END) break;
        if (got == player::UNDERRUN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        for (size_t i = 0; i < 480 * 2; i++)
            r.ear[i % 2].push_back((int32_t)((uint32_t)b[i * 3] << 24 | (uint32_t)b[i * 3 + 1] << 16
                                             | (uint32_t)b[i * 3 + 2] << 8) >> 8);
    }
    return r;
}

static double rms(const std::vector<double> &v, size_t from, size_t to)
{
    double sq = 0.0;
    to = std::min(to, v.size());
    for (size_t i = from; i < to; i++) sq += v[i] * v[i];
    return to > from ? std::sqrt(sq / (double)(to - from)) : 0.0;
}

static double db(double ratio) { return 20.0 * std::log10(std::max(ratio, 1e-12)); }

static double peak(const result &r)
{
    double p = 0.0;
    for (const auto &e : r.ear)
        for (double x : e) p = std::max(p, std::fabs(x));
    return p;
}

/* The most that two results differ, from `from` on; huge if their lengths differ before `to`. */
static double differ(const result &x, const result &y, size_t from, size_t to)
{
    double most = 0.0;
    for (int e = 0; e < 2; e++) {
        if (x.ear[e].size() < to || y.ear[e].size() < to) return 1e9;
        for (size_t i = from; i < to; i++) most = std::max(most, std::fabs(x.ear[e][i] - y.ear[e][i]));
    }
    return most;
}

/* A burst of noise on each channel in turn, `slot` frames apart. */
static std::vector<double> walk(int channels, size_t slot, size_t len, double amp)
{
    std::vector<double> v(slot * (size_t)channels * (size_t)channels, 0.0);
    const auto burst = noise(len, amp);
    for (int c = 0; c < channels; c++)
        for (size_t i = 0; i < len; i++) v[((size_t)c * slot + i) * (size_t)channels + (size_t)c] = burst[i];
    return v;
}

/* For each speaker of a walk, how much louder the left ear hears it than the
 * right, in dB; printed. True if every left speaker is louder on the left by
 * `least` dB, its partner on the right by as much within `apart`, and those
 * in the middle are the same in both ears within `middle`. */
static bool sides(const result &r, const std::vector<std::string> &speakers, size_t slot, double least,
                  double apart, double middle)
{
    bool ok = r.filter != nullptr;
    std::vector<double> d(speakers.size(), 0.0);
    printf("  left ear over right, dB:");
    for (size_t k = 0; ok && k < speakers.size(); k++) {
        d[k] = db(rms(r.ear[0], k * slot, (k + 1) * slot) / std::max(rms(r.ear[1], k * slot, (k + 1) * slot), 1e-9));
        printf(" %s %+.2f", speakers[k].c_str(), d[k]);
    }
    printf("\n");
    for (size_t k = 0; ok && k < speakers.size(); k++) {
        const std::string &s = speakers[k];
        if (s[0] == 'L' && s != "LFE") {
            const size_t other = (size_t)(std::find(speakers.begin(), speakers.end(), "R" + s.substr(1))
                                          - speakers.begin());
            ok = d[k] >= least && other < speakers.size() && std::fabs(d[k] + d[other]) <= apart;
        } else if (s[0] != 'R') {
            ok = std::fabs(d[k]) <= middle;
        }
        if (!ok) printf("  %s is not where it should be\n", s.c_str());
    }
    return ok;
}

static bool refused(const std::string &room_text, const std::vector<track> &tracks,
                    const std::vector<std::string> &speakers, const char *says)
{
    room_config c;
    std::string err;
    std::vector<std::string> notes;
    if (!room_load(text("room.conf", room_text), c, err)) return false;
    const auto f = binaural_make(c, tracks, speakers, nullptr, notes, err);
    const bool ok = !f && err.find(says) != std::string::npos;
    if (!ok) printf("  got '%s', not '%s'\n", err.c_str(), says);
    return ok;
}

/* How much of one processor core the renderer takes for these speakers. */
static double load(const std::string &room_text, const std::vector<std::string> &speakers, int rate_hz)
{
    room_config c;
    std::string err;
    std::vector<std::string> notes;
    track t{"speed", {}};
    t.info.rate_hz = rate_hz;
    t.info.channels = (int)speakers.size();
    if (!room_load(text("room.conf", room_text), c, err)) return 1e9;
    const auto f = binaural_make(c, {t}, speakers, nullptr, notes, err);
    if (!f) return 1e9;
    const size_t row = speakers.size() * 3;
    std::vector<uint8_t> in(f->block() * row), out(f->block() * 6);
    for (auto &b : in) b = (uint8_t)rng();
    for (size_t i = 0; i < in.size(); i += 3) in[i] = (uint8_t)((int8_t)in[i] >> 3);     /* -18 dB */
    const size_t blocks = (size_t)(10.0 * rate_hz) / f->block();
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t b = 0; b < blocks; b++) f->run(in.data(), out.data());
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return took / ((double)(blocks * f->block()) / rate_hz);
}

int main()
{
    std::string name = (fs::temp_directory_path() / "binaural-test-XXXXXX").string();
    if (!mkdtemp(name.data())) return 2;
    dir = name;

    /* The room file. */
    room_config c;
    std::string err;
    check("binaural alone is a stereo room", room_load(text("room.conf", "binaural: ambient\nheadroom: 6\n"), c, err)
          && c.layout == "stereo" && c.binaural == "ambient" && !c.auto_headroom && c.headroom_db == 6.0);
    check("unknown filters are refused", room_refused("layout: stereo\nbinaural: loud\n", "direct, ambient or"));
    check("another layout is refused", room_refused("layout: 7.1.4\nbinaural: direct\n", "stereo"));
    check("room correction with it is refused",
          room_refused("layout: stereo\nbinaural: direct\ncorrection: filters\n", "correction"));

    if (const char *lacks = binaural_lacks()) {
        std::vector<std::string> notes;
        track t{"album", {}};
        t.info.rate_hz = 48000;
        t.info.channels = 12;
        const auto f = binaural_make(c, {t}, layout_speakers("7.1.4"), nullptr, notes, err);
        check((std::string("refused when built without ") + lacks).c_str(),
              !f && !binaural_built() && err.find(std::string("built without ") + lacks) != std::string::npos);
        fs::remove_all(dir);
        printf("binaural-test: %s\n", fails ? "FAIL" : "ALL PASS");
        return fails != 0;
    }
    const std::string DIRECT = "layout: stereo\nbinaural: direct\n", AMBIENT = "layout: stereo\nbinaural: ambient\n";
    const size_t SLOT = 24000, BURST = 4800;
    const double QUIET = 8388608.0 / 10.0;      /* -20 dB */

    /* 7.1.4 as a WAV file has it: the rears before the sides. */
    const std::vector<std::string> wav714 = {"L", "R", "C", "LFE", "Lrs", "Rrs", "Lss", "Rss", "Ltf", "Rtf", "Ltr", "Rtr"};
    const auto song = walk(12, SLOT, BURST, QUIET);
    const size_t N = song.size() / 12;
    const std::string a = wav("a.wav", 48000, 12, 0x2D63F, song);
    result r = play(DIRECT + "headroom: 12\n", {a});
    if (!r.err.empty()) printf("  %s\n", r.err.c_str());
    for (const auto &n : r.notes) printf("  %s\n", n.c_str());
    check("7.1.4: each speaker is on its side, its partner as far on the other, C and LFE in the middle",
          sides(r, wav714, SLOT, 1.0, 0.5, 0.1));
    const uint64_t tail = r.filter ? r.filter->tail() : 0;
    check("nothing clipped or turned down", r.filter && r.filter->clipped() == 0 && r.filter->lowered_db() == 0.0);

    /* The first sound of a speaker: the renderer adds no delay of its own. */
    size_t first = 0;
    const double top = std::max(rms(r.ear[0], 2 * SLOT, 2 * SLOT + BURST), 1.0);
    while (first < BURST && std::fabs(r.ear[0].size() > 2 * SLOT + first ? r.ear[0][2 * SLOT + first] : 0.0) < top / 10.0)
        first++;
    printf("  the centre speaker is heard %zu samples (%.1f ms) after it sounds\n", first, first / 48.0);
    check("no delay but the way to the ear", first < 240);

    /* 9.1.6 has no mask that a file could carry; the order of the streams. */
    const auto all = layout_speakers("9.1.6");
    const std::string b = wav("b.wav", 48000, 16, 0, walk(16, SLOT, BURST, QUIET));
    result r16 = play(AMBIENT + "headroom: 12\n", {b}, all);
    if (!r16.err.empty()) printf("  %s\n", r16.err.c_str());
    for (const auto &n : r16.notes) printf("  %s\n", n.c_str());
    check("9.1.6: the same, with wides and middle heights", sides(r16, all, SLOT, 1.0, 0.5, 0.1));

    /* 5.1: its one pair of surrounds is not at the sides of 7.1. */
    const auto five = walk(6, SLOT, BURST, QUIET);
    std::vector<double> seven(five.size() / 6 * 8, 0.0);
    for (size_t i = 0; i < five.size() / 6; i++)
        for (size_t ch = 0; ch < 6; ch++) seven[i * 8 + (ch < 4 ? ch : ch + 2)] = five[i * 6 + ch];
    result r5 = play(DIRECT + "headroom: 12\n", {wav("five.wav", 48000, 6, 0x3F, five)});
    result r7 = play(DIRECT + "headroom: 12\n", {wav("seven.wav", 48000, 8, 0x63F, seven)});
    if (!r5.err.empty() || !r7.err.empty()) printf("  %s %s\n", r5.err.c_str(), r7.err.c_str());
    const double fronts = differ(r5, r7, 0, 4 * SLOT), surrounds = differ(r5, r7, 4 * SLOT, 6 * SLOT);
    printf("  5.1 and 7.1 without rears: fronts differ by %.0f LSB at most, surrounds by %.0f\n", fronts, surrounds);
    check("5.1: the fronts as in 7.1, the surrounds further back", r5.filter && fronts <= 2.0 && surrounds > 1000.0
          && sides(r5, {"L", "R", "C", "LFE", "Lss", "Rss"}, SLOT, 1.0, 0.5, 0.1));

    /* Two files whose join is inside a block, and the same with silence after. */
    const size_t CUT = 100003;
    const std::string a1 = wav("a1.wav", 48000, 12, 0x2D63F, {song.begin(), song.begin() + (ptrdiff_t)CUT * 12});
    const std::string a2 = wav("a2.wav", 48000, 12, 0x2D63F, {song.begin() + (ptrdiff_t)CUT * 12, song.end()});
    result joined = play(DIRECT + "headroom: 12\n", {a1, a2});
    check("two files join without a gap, bit for bit", differ(r, joined, 0, N + tail) == 0.0);

    /* A click on every speaker in the last frame; then the same with a second of silence after it. */
    std::vector<double> last(4800 * 12, 0.0), longer(52800 * 12, 0.0);
    for (size_t ch = 0; ch < 12; ch++) last[4799 * 12 + ch] = longer[4799 * 12 + ch] = QUIET;
    for (const std::string &filters : {DIRECT, AMBIENT}) {
        result s = play(filters + "headroom: 12\n", {wav("last.wav", 48000, 12, 0x2D63F, last)});
        result l = play(filters + "headroom: 12\n", {wav("longer.wav", 48000, 12, 0x2D63F, longer)});
        const uint64_t t = s.filter ? s.filter->tail() : 0;
        double after = 0.0;
        for (size_t i = 4800 + t; i < l.ear[0].size(); i++)
            after = std::max(after, std::max(std::fabs(l.ear[0][i]), std::fabs(l.ear[1][i])));
        printf("  the sound of one sample lasts %llu more (%.1f ms); then at most %.0f LSB, which is the dither\n",
               (unsigned long long)t, t / 48.0, after);
        check("the end of an album is played out, and no further",
              s.filter && t > 100 && differ(s, l, 0, 4800 + t) == 0.0 && rms(s.ear[0], 4800, 4800 + t) > 10.0
              && after <= 1.0 && l.ear[0].size() > 4800 + t + 24000);
    }

    /* The level. */
    result low = play(DIRECT + "headroom: 24\n", {a});
    const double step = db(rms(r.ear[0], 0, N) / std::max(rms(low.ear[0], 0, N), 1e-9));
    printf("  headroom 12 and 24: %.3f dB apart\n", step);
    check("headroom is the level", std::fabs(step - 12.0) < 0.01);
    fold_level said;
    said.headroom_db.store(12.0);
    result told = play(DIRECT, {a}, {}, &said);
    check("the level that a level file says is the same as the room file's", differ(r, told, 0, N + tail) == 0.0);
    check("and it is the level that is said at the start", !told.notes.empty()
          && told.notes[0].find("-12.0 dB and down") != std::string::npos);

    /* Every speaker with the same loud sound: far more than the ears can take. */
    const auto one = noise(48000, 8388607.0 / 2);
    std::vector<double> loud(48000 * 12);
    for (size_t i = 0; i < loud.size(); i++) {
        const size_t f = i / 12;
        /* Quiet, loud, quiet: the peak is in the middle. */
        loud[i] = one[f] * (f >= 16000 && f < 32000 ? 1.0 : 0.25);
    }
    const std::string l = wav("loud.wav", 48000, 12, 0x2D63F, loud);
    result open = play(AMBIENT, {l});
    const double down = open.filter ? open.filter->lowered_db() : 0.0;
    printf("  every speaker at -6 dB with the same sound: turned down by %.1f dB, peak %.0f of 8388607, %llu clipped\n",
           down, peak(open), (unsigned long long)(open.filter ? open.filter->clipped() : 1));
    check("a peak that would clip turns the level down, and nothing clips",
          open.filter && open.filter->clipped() == 0 && down > 3.0 && peak(open) <= 8388607.0
          && peak(open) > 8388607.0 * 0.98);
    char fixed[64];
    snprintf(fixed, sizeof(fixed), "headroom: %.9f\n", down);
    result same = play(AMBIENT + fixed, {l});
    const double apart = differ(open, same, 36000, 48000);
    printf("  after the peak, against the same album with %.1f dB of headroom from the start: %.0f LSB apart at most\n",
           down, apart);
    check("the level stays down, at what the report says", same.filter && same.filter->lowered_db() < 0.001
          && apart <= 1.0);

    /* Other sample rates: a 1 kHz tone on the left speaker. */
    double at48[2] = {0.0, 0.0};
    bool rates = true;
    for (int rate : {48000, 44100, 88200, 96000, 192000}) {
        std::vector<double> tone((size_t)rate * 12, 0.0);
        for (size_t i = 0; i < (size_t)rate; i++) tone[i * 12] = QUIET * std::sin(2.0 * M_PI * 1000.0 * (double)i / rate);
        result t = play(AMBIENT + "headroom: 12\n", {wav("tone.wav", rate, 12, 0x2D63F, tone)});
        if (!t.filter) {
            printf("  %d Hz: %s\n", rate, t.err.c_str());
            rates = false;
            continue;
        }
        const double ears[2] = {rms(t.ear[0], (size_t)rate / 2, (size_t)rate), rms(t.ear[1], (size_t)rate / 2, (size_t)rate)};
        if (rate == 48000) at48[0] = ears[0], at48[1] = ears[1];
        const double dl = db(ears[0] / std::max(at48[0], 1e-9)), dr = db(ears[1] / std::max(at48[1], 1e-9));
        printf("  %6d Hz: blocks of %zu (%.1f ms), the end after %.1f ms, 1 kHz from the left %+.2f dB in the left "
               "ear and %+.2f dB in the right against 48000 Hz\n", rate, t.filter->block(),
               1e3 * (double)t.filter->block() / rate, 1e3 * (double)t.filter->tail() / rate, dl, dr);
        rates = rates && std::fabs(dl) < 0.2 && std::fabs(dr) < 0.2 && t.filter->block() * 1000 / (size_t)rate <= 24;
    }
    check("the same at 44100, 88200, 96000 and 192000 Hz", rates);

    /* What must be refused. */
    track dsd{a, {}};
    dsd.info.rate_hz = 176400;
    dsd.info.channels = 6;
    dsd.info.dsd = 1;
    check("DSD", refused(DIRECT, {dsd}, layout_speakers("5.1"), "DSD"));
    track album{a, {}};
    album.info.rate_hz = 48000;
    album.info.channels = 12;
    check("channels without names", refused(DIRECT, {album}, layout_speakers("5.1"), "no speaker names"));
    check("speakers it does not know", refused(DIRECT, {album}, layout_speakers("12"), "no place for"));

    const double l12 = load(DIRECT, layout_speakers("7.1.4"), 48000), l16 = load(AMBIENT, all, 48000),
        l192 = load(AMBIENT, all, 192000);
    printf("  of one processor core: 7.1.4 direct at 48000 Hz %.1f %%, 9.1.6 ambient %.1f %%, and at 192000 Hz %.1f %%\n",
           100.0 * l12, 100.0 * l16, 100.0 * l192);
    /* The figures are this machine's; only what could not be played at all fails. */
    if (l16 > 0.5 || l192 > 0.5) printf("  more than half a core: too much for this machine to be sure of\n");
    check("faster than the music plays", l12 < 1.0 && l16 < 1.0);

    fs::remove_all(dir);
    printf("binaural-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
