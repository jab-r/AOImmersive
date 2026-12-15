/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "player.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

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

}  // namespace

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
            if (x == ".wav" || x == ".flac") tracks.push_back(e.path().string());
            else if (x == ".w64") albums.push_back(e.path().string());
        }
        auto &pick = tracks.empty() ? albums : tracks;
        if (ec || pick.empty()) {
            err = p + ": " + (ec ? ec.message() : "no WAV, FLAC or W64 files");
            return false;
        }
        std::sort(pick.begin(), pick.end());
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
        audio_close(a);
        if (!out.empty()) {
            const audio_info &x = out[0].info, &y = t.info;
            if (x.rate_hz != y.rate_hz || x.channels != y.channels || x.mask != y.mask) {
                err = f + ": sample rate or channels differ from " + out[0].path;
                return false;
            }
        }
        out.push_back(t);
    }
    return true;
}

player::player(std::vector<track> tracks, bool loop)
    : tracks_(std::move(tracks)), loop_(loop), row_((size_t)tracks_[0].info.channels * 3),
      cap_((uint64_t)(BUFFER_S * tracks_[0].info.rate_hz)), buf_((size_t)cap_ * row_)
{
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

void player::run()
{
    uint64_t w = 0;
    const auto nap = [this] {
        announce();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    };
    do {
        const uint64_t before = w;
        for (size_t i = 0; i < tracks_.size() && !stop_.load(); i++) {
            audio_info info;
            char err[128] = "";
            audio_file *a = audio_open(tracks_[i].path.c_str(), &info, err, sizeof(err));
            if (!a) {
                fprintf(stderr, "ravenna-tx: %s: %s; skipped\n", tracks_[i].path.c_str(), err);
                continue;
            }
            starts_.emplace_back(w, i);
            while (!stop_.load()) {
                const uint64_t space = cap_ - (w - read_.load(std::memory_order_acquire));
                if (space < (uint64_t)CHUNK) {
                    nap();
                    continue;
                }
                const uint64_t at = w % cap_;
                const long n = (long)std::min<uint64_t>(CHUNK, cap_ - at);
                const long got = audio_read(a, buf_.data() + at * row_, n);
                if (got < 0)
                    fprintf(stderr, "ravenna-tx: %s: read error; going to the next file\n",
                            tracks_[i].path.c_str());
                if (got <= 0) break;
                w += (uint64_t)got;
                written_.store(w, std::memory_order_release);
                announce();
            }
            audio_close(a);
        }
        if (w == before) break;      /* nothing playable: do not spin */
    } while (loop_ && !stop_.load());
    done_.store(true, std::memory_order_release);
    while (!stop_.load()) nap();
}
