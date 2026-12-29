/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "play_queue.hpp"

extern "C" {
#include "audio_file.h"
}

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

constexpr double AHEAD_S = 0.25;        /* given and not heard yet, about: the feed's buffer */
constexpr int NEXT_MS = 1000;           /* for a player to name the following file */
constexpr int OPEN_STEP_MS = 50;        /* between two looks at the player, while a file is being opened */
constexpr size_t LINE_MAX_BYTES = 8192;

using clock_type = std::chrono::steady_clock;

}  // namespace

/* A file, read ahead of what is sent by a thread of its own: a folder on the
 * network stalls for longer than the streams can wait, and opening the file
 * that follows takes a moment as well.
 *
 * A file that another program still writes (arriving.h) keeps that thread
 * waiting for the bytes it needs, in reading and in going to where it is to
 * begin. Nobody else waits for them: open() and read() return after the time
 * they are given, and the file is given up when this is done with. */
class play_queue::ahead {
public:
    enum opened { not_yet, yes, no };

    ahead(const std::string &path, double start_s) : path_(path), start_s_(start_s), thread_([this] { run(); }) {}

    ~ahead()
    {
        {
            const std::lock_guard<std::mutex> g(m_);
            stop_ = true;
            if (f_) audio_give_up(f_);      /* or the join would last as long as the wait for bytes */
        }
        cv_.notify_all();
        thread_.join();
    }

    /* Whether it is open, after up to `ms` if it is not yet. `no`, with `err`, if it cannot be played. */
    opened open(int ms)
    {
        std::unique_lock<std::mutex> g(m_);
        cv_.wait_for(g, std::chrono::milliseconds(ms), [this] { return state_ != opening; });
        return state_ == opening ? not_yet : state_ == ready ? yes : no;
    }

    /* Up to `max` frames; 0 after `ms` without any, or at its end, which `end` tells. */
    long read(uint8_t *out, long max, int ms, bool &end)
    {
        std::unique_lock<std::mutex> g(m_);
        cv_.wait_for(g, std::chrono::milliseconds(ms), [this] { return have_.size() > at_ || done_ || state_ == failed; });
        const size_t frame = (size_t)info.channels * 3;
        const long n = frame ? (long)std::min((size_t)max, (have_.size() - at_) / frame) : 0;
        end = n == 0 && (done_ || state_ == failed);
        if (n > 0) {
            memcpy(out, have_.data() + at_, (size_t)n * frame);
            at_ += (size_t)n * frame;
            if (at_ >= have_.size() / 2) {
                have_.erase(have_.begin(), have_.begin() + (long)at_);
                at_ = 0;
            }
            g.unlock();
            cv_.notify_all();
        }
        return n;
    }

    /* All of it has been read from the file, or it cannot be read. */
    bool read_through()
    {
        const std::lock_guard<std::mutex> g(m_);
        return done_ || state_ == failed;
    }

    bool bad()
    {
        const std::lock_guard<std::mutex> g(m_);
        return state_ == failed || broken_;
    }

    const std::string &path() const { return path_; }

    audio_info info{};      /* once open */
    uint64_t from = 0;      /* the frame it begins at */
    std::string err;

private:
    enum state { opening, ready, failed };

    void run()
    {
        char why[160] = "";
        audio_info i{};
        audio_file *f = audio_open(path_.c_str(), &i, why, sizeof(why));
        uint64_t skip = 0;
        if (f) {
            /* Known to ~ahead() from here on, which ends a wait in it. Not before: a wait inside
             * audio_open() lasts until the file's writer goes on or gives up, or arriving.h does. */
            const std::lock_guard<std::mutex> g(m_);
            f_ = f;
            if (stop_) audio_give_up(f);
        }
        if (f && start_s_ > 0.0) {
            skip = (uint64_t)(start_s_ * i.rate_hz + 0.5);
            if (i.frames && skip > i.frames) skip = i.frames;
            if (audio_skip(f, skip) != 0) {
                shut(f);
                f = nullptr;
                snprintf(why, sizeof(why), "cannot be read from there");
            }
        }
        std::vector<uint8_t> piece;
        size_t most = 0;
        {
            const std::lock_guard<std::mutex> g(m_);
            info = i;
            from = skip;
            err = why;
            state_ = f ? ready : failed;
            if (f) {
                most = std::min((size_t)(AHEAD_BUFFER_S * i.rate_hz) * (size_t)i.channels * 3, AHEAD_BUFFER_BYTES);
                piece.resize((size_t)AHEAD_PIECE * (size_t)i.channels * 3);
            }
        }
        cv_.notify_all();
        while (f) {
            const long n = audio_read(f, piece.data(), AHEAD_PIECE);
            std::unique_lock<std::mutex> g(m_);
            if (n <= 0) {
                done_ = true;
                broken_ = n < 0;
                break;
            }
            have_.insert(have_.end(), piece.begin(), piece.begin() + n * (long)info.channels * 3);
            cv_.notify_all();
            cv_.wait(g, [&] { return stop_ || have_.size() - at_ < most; });
            if (stop_) break;
        }
        if (f) shut(f);
        cv_.notify_all();
    }

    void shut(audio_file *f)
    {
        {
            const std::lock_guard<std::mutex> g(m_);
            f_ = nullptr;       /* ~ahead() must not reach for it any more */
        }
        audio_close(f);
    }

    static constexpr double AHEAD_BUFFER_S = 8.0;
    static constexpr size_t AHEAD_BUFFER_BYTES = 64u << 20;
    static constexpr long AHEAD_PIECE = 4096;

    const std::string path_;
    const double start_s_;
    std::mutex m_;
    std::condition_variable cv_;
    state state_ = opening;
    bool stop_ = false, done_ = false, broken_ = false;
    audio_file *f_ = nullptr;       /* the file while the thread has it open, for ~ahead() to give up */
    std::vector<uint8_t> have_;
    size_t at_ = 0;          /* of have_: what has been given */
    std::thread thread_;     /* the last member: it uses the others */
};

play_queue::play_queue(const std::string &path, live_source *inner, std::string &err) : path_(path), inner_(inner)
{
    sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof(a.sun_path)) {
        err = "the name of the socket is too long";
        return;
    }
    memcpy(a.sun_path, path.c_str(), path.size());
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(path.c_str());       /* of a sender before this one */
    if (fd < 0 || bind(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) != 0 || listen(fd, 4) != 0) {
        err = path + ": " + strerror(errno);
        if (fd >= 0) ::close(fd);
        return;
    }
    chmod(path.c_str(), 0660);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    listen_ = fd;
}

play_queue::~play_queue()
{
    drop(nullptr);
    if (listen_ >= 0) {
        ::close(listen_);
        unlink(path_.c_str());
    }
}

void play_queue::say(const std::string &text)
{
    if (client_ < 0) return;
    const std::string l = text + "\n";
#ifdef MSG_NOSIGNAL
    (void)!send(client_, l.data(), l.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
#else
    (void)!send(client_, l.data(), l.size(), MSG_DONTWAIT);
#endif
}

/* The player is done with, and its file. */
void play_queue::drop(const char *why)
{
    if (why) say(why);
    if (client_ >= 0) ::close(client_);
    client_ = -1;
    file_.reset();
    then_.reset();
    no_more_ = false;
    in_.clear();
    asked_ = started_ = false;
    start_s_ = 0.0;
    n_ = -1;
}

/* Take a player that connects, and what the one there says; up to `ms`
 * if there is nothing yet. */
void play_queue::look(int ms)
{
    const auto now = clock_type::now();
    if (now - looked_ >= std::chrono::milliseconds(200)) {
        looked_ = now;
        only_ = access((path_ + ".files").c_str(), F_OK) == 0;
    }
    if (only_ && ms > 200) ms = 200;     /* to see it taken away */
    pollfd p[2] = {{listen_, POLLIN, 0}, {client_, POLLIN, 0}};
    if (poll(p, client_ >= 0 ? 2 : 1, ms) <= 0) return;
    if (p[0].revents & POLLIN) {
        const int fd = accept(listen_, nullptr, nullptr);
        if (fd >= 0) {
            drop(nullptr);
            taken_ = true;
            player_++;
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
            const int on = 1;
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
            client_ = fd;
            return;
        }
    }
    if (client_ >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
        char b[2048];
        const ssize_t n = recv(client_, b, sizeof(b), 0);
        if (n > 0) in_.append(b, (size_t)n);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR) || in_.size() > LINE_MAX_BYTES) drop(nullptr);
    }
}

bool play_queue::line(std::string &out)
{
    const size_t end = in_.find('\n');
    if (end == std::string::npos) return false;
    out = in_.substr(0, end);
    in_.erase(0, end + 1);
    return true;
}

/* The file that is being opened is the one that plays from here on. False if it cannot be played, or
 * if its player went, or another came, before it was open. */
bool play_queue::take(std::unique_ptr<ahead> f)
{
    /* Opening can last: a folder on the network, and a file that still arrives and is to begin at a
     * place that is not here yet. The player is looked at meanwhile, so that it can go or give way
     * to another, which gives the file up, and is not held for as long as that lasts. */
    const unsigned player = player_;
    for (;;) {
        const ahead::opened o = f->open(OPEN_STEP_MS);
        if (o == ahead::yes) break;
        if (o == ahead::no) {
            drop(("error " + f->path() + ": " + f->err).c_str());
            return false;
        }
        look(0);
        if (client_ < 0 || player_ != player) return false;
    }
    const std::string &l = f->path();
    rate_hz_ = f->info.rate_hz;
    channels_ = f->info.channels;
    bits_ = f->info.bits;
    mask_ = f->info.mask;
    name_ = l.substr(l.rfind('/') == std::string::npos ? 0 : l.rfind('/') + 1);
    done_ = f->from;
    n_++;
    char b[160];
    snprintf(b, sizeof(b), "file %d %d %d %d %llu", n_, f->info.channels, f->info.rate_hz, f->info.bits,
             (unsigned long long)f->info.frames);
    file_ = std::move(f);
    say(b);
    return true;
}

/* While the last seconds of a file play, ask for the one that follows and
 * have it opened, without waiting for either. */
void play_queue::prepare()
{
    if (then_ || no_more_ || client_ < 0 || !file_ || !file_->read_through()) return;
    if (!asked_) {
        say("next");
        asked_ = true;
        return;
    }
    std::string l;
    if (!line(l)) return;
    asked_ = false;
    if (l.empty()) no_more_ = true;
    else then_ = std::make_unique<ahead>(l, 0.0);
}

/* Have the file that is to play, if the player names one within `ms`.
 * False if there is none yet, or no more. */
bool play_queue::next(int ms)
{
    if (file_) return true;
    if (then_) return take(std::move(then_));
    if (no_more_) {
        drop("end");
        return false;
    }
    const auto until = clock_type::now() + std::chrono::milliseconds(ms);
    for (;;) {
        if (client_ < 0) return false;
        std::string l;
        if (!started_) {
            if (line(l)) {
                if (l.compare(0, 6, "start ") != 0) {
                    drop("error not understood");
                    return false;
                }
                start_s_ = std::max(0.0, atof(l.c_str() + 6));
                started_ = true;
                continue;
            }
        } else if (!asked_) {
            say("next");
            asked_ = true;
            continue;
        } else if (line(l)) {
            asked_ = false;
            if (l.empty()) {
                drop("end");
                return false;
            }
            return take(std::make_unique<ahead>(l, n_ < 0 ? start_s_ : 0.0));
        }
        const auto now = clock_type::now();
        if (now >= until) return false;
        look((int)std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count() + 1);
    }
}

bool play_queue::playing(live_format &f, int ms)
{
    look(0);
    if (client_ < 0) {
        if (inner()) return inner()->playing(f, ms);
        /* Only files, or no input: nothing until a player comes. The
         * sender follows PTP meanwhile, and starts with the first file. */
        look(ms);
        if (client_ < 0) return false;
    }
    /* While a player is there, what programs play is not sent. */
    if (!next(ms)) return false;
    f = live_format();
    f.rate_hz = rate_hz_;
    f.channels = channels_;
    f.mask = mask_;
    f.sample = "the file " + name_ + ": " + std::to_string(rate_hz_) + " Hz, " + std::to_string(channels_) + " channels, "
             + std::to_string(bits_) + " bits";
    return true;
}

uint64_t play_queue::kind() const
{
    return client_ >= 0 || files_ ? ((uint64_t)mask_ << 1) | 1u : (inner() ? inner_->kind() << 1 : 1);
}

bool play_queue::open(const live_format &f, std::string &err)
{
    if (client_ < 0 && !file_) {
        files_ = false;
        if (inner()) return inner_->open(f, err);
        err = "the player is gone";
        return false;
    }
    files_ = true;
    taken_ = false;
    said_ = clock_type::now();
    return true;
}

long play_queue::read(uint8_t *out, long max)
{
    if (!files_) {
        look(0);
        if (client_ >= 0) return 0;      /* a player has come: the files have the streams now */
        return inner() ? inner_->read(out, max) : 0;
    }
    look(0);
    long got = 0;
    while (got == 0) {
        /* A player that takes the place of another in the middle of a file
         * is another program: its files may be of another rate or kind, and
         * read on into this feed they would be noise. The feed ends here and
         * the next one begins with what the new player has. */
        if (taken_) return 0;
        if (!file_ && !next(NEXT_MS)) return 0;
        prepare();
        bool end = false;
        got = file_->read(out, max, 100, end);
        if (got > 0) break;
        if (!end) {
            /* The folder is slower than the music. Wait for it, unless the player has gone. */
            look(0);
            if (client_ < 0 || taken_) return 0;
            continue;
        }
        if (file_->bad()) {
            drop(("error " + name_ + ": " + (file_->err.empty() ? "read error" : file_->err)).c_str());
            return 0;
        }
        const int rate = rate_hz_, channels = channels_;
        const uint32_t mask = mask_;
        file_.reset();
        if (!next(NEXT_MS)) return 0;
        if (rate_hz_ != rate || channels_ != channels || mask_ != mask) return 0;
    }
    done_ += (uint64_t)got;
    const auto now = clock_type::now();
    if (now - said_ >= std::chrono::milliseconds(500)) {
        char b[80];
        snprintf(b, sizeof(b), "at %d %.2f", n_, std::max(0.0, (double)done_ / rate_hz_ - AHEAD_S));
        say(b);
        said_ = now;
    }
    return got;
}

void play_queue::close()
{
    /* A file that waits for a feed of its own kind stays. */
    if (!files_ && inner_) inner_->close();
    files_ = false;
}

void play_queue::steer(double ppm)
{
    /* A file is read as the streams take it, and has no speed of its own. */
    if (!files_ && inner_) inner_->steer(ppm);
}

bool play_queue::can_slow() const
{
    return files_ || !inner_ || inner_->can_slow();
}
