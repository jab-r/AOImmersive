/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "player.hpp"

#include "dop.hpp"
#include "dsd_wire.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <tuple>

namespace fs = std::filesystem;

namespace {

constexpr double BUFFER_S = 8.0;
constexpr double START_S = 2.0;
constexpr long CHUNK = 4096;

std::string ext_of(const fs::path &p)
{
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return (char)tolower(c); });
    return e;
}

/* The formats of single tracks, the simplest to read first; -1: not one. */
int format_rank(const std::string &ext)
{
    static const char *const EXT[] = {".wav", ".aiff", ".aif", ".aifc", ".flac", ".m4a", ".dsf", ".dff"};
    for (int i = 0; i < (int)(sizeof(EXT) / sizeof(EXT[0])); i++)
        if (ext == EXT[i]) return i;
    return -1;
}

bool same_track(const std::string &a, const std::string &b)
{
    return fs::path(a).stem() == fs::path(b).stem();
}

bool by_name(const std::string &a, const std::string &b)
{
    const auto key = [](const std::string &s) {
        return std::make_tuple(fs::path(s).stem().string(), format_rank(ext_of(s)), s);
    };
    return key(a) < key(b);
}

}  // namespace

bool same_format(const audio_info &x, const audio_info &y)
{
    return x.rate_hz == y.rate_hz && x.channels == y.channels && x.mask == y.mask && !x.dsd == !y.dsd;
}

bool find_tracks(const std::vector<std::string> &paths, std::vector<track> &out, std::string &err)
{
    std::vector<std::string> files;
    for (const auto &p : paths) {
        std::error_code ec;
        if (!fs::is_directory(p, ec)) {
            files.push_back(p);
            continue;
        }
        std::vector<std::string> tracks, albums;
        for (const auto &e : fs::directory_iterator(p, ec)) {
            if (e.path().filename().string()[0] == '.') continue;
            const std::string x = ext_of(e.path());
            if (format_rank(x) >= 0) tracks.push_back(e.path().string());
            else if (x == ".w64") albums.push_back(e.path().string());
        }
        auto &pick = tracks.empty() ? albums : tracks;
        if (ec || pick.empty()) {
            err = p + ": " + (ec ? ec.message() : "no WAV, FLAC, AIFF, M4A, W64, DSF or DSDIFF files");
            return false;
        }
        std::sort(pick.begin(), pick.end(), by_name);
        /* The same track in several formats plays once. */
        pick.erase(std::unique(pick.begin(), pick.end(), same_track), pick.end());
        files.insert(files.end(), pick.begin(), pick.end());
    }
    for (const auto &f : files) {
        track t{f, {}};
        char e[128] = "";
        audio_file *a = audio_open(f.c_str(), &t.info, e, sizeof(e));
        if (!a) {
            err = f + ": " + e;
            return false;
        }
        /* A PCM file may hold DSD as DoP, and is then DSD like a DSD file. */
        if (!t.info.dsd && dsd_wire_bytes(t.info.rate_hz)) {
            std::vector<uint8_t> head((size_t)(4 * DOP_LOOK * t.info.channels) * 3);
            long n = 0, got;
            while (n < 4 * DOP_LOOK && (got = audio_read(a, head.data() + n * t.info.channels * 3, 4 * DOP_LOOK - n)) > 0)
                n += got;
            t.info.dsd = dop_look(head.data(), n, t.info.channels) == content::DSD;
        }
        audio_close(a);
        out.push_back(t);
    }
    return true;
}

player::player(std::vector<track> tracks, bool loop, block_filter *filter)
    : tracks_(std::move(tracks)), loop_(loop), filter_(filter),
      file_row_((size_t)tracks_[0].info.channels * 3),
      row_(filter ? (size_t)filter->outputs() * 3 : file_row_),
      cap_((uint64_t)(BUFFER_S * tracks_[0].info.rate_hz)), buf_((size_t)cap_ * row_)
{
    if (filter_) {
        in_.resize(filter_->block() * file_row_);
        out_.resize(filter_->block() * row_);
    }
    thread_ = std::thread([this] { run(); });
}

player::~player()
{
    stop_.store(true);
    thread_.join();
}

bool player::ready() const
{
    return done_.load() || (double)written_.load() >= START_S * tracks_[0].info.rate_hz;
}

player::result player::read(uint8_t *out, int frames)
{
    const uint64_t r = read_.load(std::memory_order_relaxed);
    const bool done = done_.load(std::memory_order_acquire);
    const uint64_t have = written_.load(std::memory_order_acquire) - r;
    const uint64_t want = (uint64_t)frames;
    if (have == 0 && done) return END;
    if (have < want && !done) return UNDERRUN;

    const uint64_t n = std::min(have, want), at = r % cap_, first = std::min(n, cap_ - at);
    memcpy(out, buf_.data() + at * row_, first * row_);
    memcpy(out + first * row_, buf_.data(), (n - first) * row_);
    memset(out + n * row_, 0, (want - n) * row_);
    read_.store(r + n, std::memory_order_release);
    return OK;
}

/* Print a track's name when it starts to play, not when it is loaded. */
void player::announce()
{
    while (!starts_.empty() && read_.load() > starts_.front().first) {
        const track &t = tracks_[starts_.front().second];
        const int s = t.info.rate_hz ? (int)(t.info.frames / (uint64_t)t.info.rate_hz) : 0;
        printf("ravenna-tx: playing %s (%d:%02d)\n",
               fs::path(t.path).filename().string().c_str(), s / 60, s % 60);
        fflush(stdout);
        starts_.erase(starts_.begin());
    }
}

/* Filter in_ and buffer the first `frames` frames. There must be space. */
uint64_t player::filter_block(uint64_t w, size_t frames)
{
    filter_->run(in_.data(), out_.data());
    const uint64_t at = w % cap_, first = std::min<uint64_t>(frames, cap_ - at);
    memcpy(buf_.data() + at * row_, out_.data(), first * row_);
    memcpy(buf_.data(), out_.data() + first * row_, (frames - first) * row_);
    written_.store(w + frames, std::memory_order_release);
    return w + frames;
}

void player::run()
{
    uint64_t w = 0;
    size_t held = 0;             /* frames in in_, waiting for a full block */
    const uint64_t step = filter_ ? filter_->block() : (uint64_t)CHUNK;
    const auto full = [&] { return cap_ - (w - read_.load(std::memory_order_acquire)) < step; };
    const auto nap = [this] {
        announce();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    };
    do {
        const uint64_t before = w + held;
        for (size_t i = 0; i < tracks_.size() && !stop_.load(); i++) {
            audio_info info;
            char err[128] = "";
            audio_file *a = audio_open(tracks_[i].path.c_str(), &info, err, sizeof(err));
            if (!a) {
                fprintf(stderr, "ravenna-tx: %s: %s; skipped\n", tracks_[i].path.c_str(), err);
                continue;
            }
            starts_.emplace_back(w + held, i);
            while (!stop_.load()) {
                if (full()) {
                    nap();
                    continue;
                }
                const uint64_t at = w % cap_;
                const long n = (long)std::min<uint64_t>(CHUNK, filter_ ? step - held : cap_ - at);
                const long got = audio_read(a, filter_ ? in_.data() + held * file_row_
                                                       : buf_.data() + at * row_, n);
                if (got < 0)
                    fprintf(stderr, "ravenna-tx: %s: read error; going to the next file\n",
                            tracks_[i].path.c_str());
                if (got <= 0) break;
                if (filter_) {
                    held += (size_t)got;
                    if (held == step) {
                        w = filter_block(w, held);
                        held = 0;
                    }
                } else {
                    w += (uint64_t)got;
                    written_.store(w, std::memory_order_release);
                }
                announce();
            }
            if (audio_damaged(a) > 0)
                fprintf(stderr, "ravenna-tx: %s: silence in place of %llu damaged packets\n",
                        tracks_[i].path.c_str(), (unsigned long long)audio_damaged(a));
            audio_close(a);
        }
        if (w + held == before) break;      /* nothing playable: do not spin */
    } while (loop_ && !stop_.load());
    /* What is left of the last block, and what the filter still has to say. */
    for (uint64_t left = filter_ && w + held > 0 ? held + filter_->tail() : 0; left > 0 && !stop_.load();) {
        if (full()) {
            nap();
            continue;
        }
        memset(in_.data() + held * file_row_, 0, in_.size() - held * file_row_);
        held = 0;
        const size_t n = (size_t)std::min<uint64_t>(left, step);
        w = filter_block(w, n);
        left -= n;
    }
    done_.store(true, std::memory_order_release);
    while (!stop_.load()) nap();
}
