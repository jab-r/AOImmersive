/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* play_queue with the test as the player at its socket and as the streams
 * that take its sound, and with files that another thread still writes
 * (arriving.h): one that arrives while it plays, one that arrives no more,
 * and one that is to begin at a place that is not here yet. A player that
 * goes, or gives way to another, must not be held for as long as such a
 * file waits for its bytes; neither must the queue when it is done with. */

#include "arriving.h"
#include "play_queue.hpp"

#include <FLAC/stream_encoder.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr int RATE = 48000, CHANNELS = 2, ROW = CHANNELS * 3;
constexpr double SECONDS = 2.0;
constexpr size_t HEAD = 44;                          /* of a WAV file, before its sound */
constexpr size_t SECOND = (size_t)RATE * ROW;        /* of sound, in bytes */
constexpr int PATIENCE_MS = 4000;       /* of arriving.h here: what a wait lasts that nobody ends */
constexpr double SOON_S = 1.0;          /* within this, something is "at once" */

int failures = 0;

void check(bool ok, const char *what, const std::string &more = "")
{
    printf("  %s: %s%s%s\n", what, ok ? "ok" : "FAIL", more.empty() ? "" : "  ", more.c_str());
    if (!ok) failures++;
}

using clock_type = std::chrono::steady_clock;

double since(clock_type::time_point t) { return std::chrono::duration<double>(clock_type::now() - t).count(); }

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string seconds(const char *what, double s)
{
    char b[80];
    snprintf(b, sizeof(b), "%s %.2f s", what, s);
    return b;
}

void put32(std::vector<uint8_t> &v, uint32_t x)
{
    for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i)));
}

void put16(std::vector<uint8_t> &v, unsigned x)
{
    v.push_back((uint8_t)x);
    v.push_back((uint8_t)(x >> 8));
}

/* Sound that is told apart: 24 bits, as the queue is to give it, big-endian and without a header. */
std::vector<uint8_t> sound(unsigned seed)
{
    std::vector<uint8_t> v((size_t)(RATE * SECONDS) * ROW);
    uint32_t x = seed * 2654435761u + 1;
    for (uint8_t &byte : v) {
        x = x * 1664525u + 1013904223u;
        byte = (uint8_t)(x >> 24);
    }
    return v;
}

/* A WAV file of it. */
std::vector<uint8_t> wav(const std::vector<uint8_t> &sound)
{
    const uint32_t bytes = (uint32_t)sound.size();
    std::vector<uint8_t> v = {'R', 'I', 'F', 'F'};
    put32(v, 36 + bytes);
    v.insert(v.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put32(v, 16);
    put16(v, 1);
    put16(v, CHANNELS);
    put32(v, RATE);
    put32(v, RATE * ROW);
    put16(v, ROW);
    put16(v, 24);
    v.insert(v.end(), {'d', 'a', 't', 'a'});
    put32(v, bytes);
    for (size_t i = 0; i < sound.size(); i += 3) v.insert(v.end(), {sound[i + 2], sound[i + 1], sound[i]});
    return v;
}

std::vector<uint8_t> read_file(const std::string &path)
{
    std::vector<uint8_t> all;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) exit(1);
    uint8_t b[65536];
    for (size_t n; (n = fread(b, 1, sizeof(b), f)) > 0;) all.insert(all.end(), b, b + n);
    fclose(f);
    return all;
}

void write_file(const std::string &path, const std::vector<uint8_t> &all)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f || fwrite(all.data(), 1, all.size(), f) != all.size()) exit(1);
    fclose(f);
}

/* A FLAC file of it, made at `path` and taken away again. To go to a place in one, its reader reads there. */
std::vector<uint8_t> flac(const std::vector<uint8_t> &sound, const std::string &path)
{
    FLAC__StreamEncoder *e = FLAC__stream_encoder_new();
    if (!e) exit(1);
    FLAC__stream_encoder_set_channels(e, CHANNELS);
    FLAC__stream_encoder_set_bits_per_sample(e, 24);
    FLAC__stream_encoder_set_sample_rate(e, RATE);
    if (FLAC__stream_encoder_init_file(e, path.c_str(), nullptr, nullptr) != FLAC__STREAM_ENCODER_INIT_STATUS_OK) exit(1);
    std::vector<FLAC__int32> row(sound.size() / 3);
    for (size_t i = 0; i < row.size(); i++) {
        const uint32_t u = (uint32_t)sound[3 * i] << 16 | (uint32_t)sound[3 * i + 1] << 8 | sound[3 * i + 2];
        row[i] = (FLAC__int32)(u ^ 0x800000u) - 0x800000;
    }
    if (!FLAC__stream_encoder_process_interleaved(e, row.data(), (unsigned)(row.size() / CHANNELS))) exit(1);
    FLAC__stream_encoder_finish(e);
    FLAC__stream_encoder_delete(e);
    const std::vector<uint8_t> all = read_file(path);
    unlink(path.c_str());
    return all;
}

/* The other program: writes a file piece by piece, with the file beside it that says so and how long it
 * will be. `at_once` bytes are there from the start, and the rest comes at `pace` bytes each 10 ms; none
 * while that is 0, which is a writer that has stalled. */
class writer {
public:
    writer(const std::string &to, const std::vector<uint8_t> &all, size_t at_once, size_t pace)
        : to_(to), side_(to + ARRIVING_SUFFIX), all_(all), pace_(pace)
    {
        FILE *says = fopen(side_.c_str(), "w");
        if (!says) exit(1);
        fprintf(says, "%zu\n", all.size());
        fclose(says);
        fd_ = ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd_ < 0 || write(fd_, all.data(), at_once) != (ssize_t)at_once) exit(1);
        at_ = at_once;
        thread_ = std::thread([this] { run(); });
    }

    ~writer()
    {
        stop_.store(true);
        thread_.join();
        ::close(fd_);
        unlink(side_.c_str());
        unlink(to_.c_str());
    }

    void go_on(size_t pace) { pace_.store(pace); }
    bool arriving() const { return access(side_.c_str(), F_OK) == 0; }

private:
    void run()
    {
        while (!stop_.load() && at_ < all_.size()) {
            const size_t now = std::min(pace_.load(), all_.size() - at_);
            if (now && write(fd_, all_.data() + at_, now) != (ssize_t)now) exit(1);
            at_ += now;
            sleep_ms(10);
        }
        if (at_ == all_.size()) unlink(side_.c_str());      /* all of it is there */
    }

    const std::string to_, side_;
    const std::vector<uint8_t> all_;
    std::atomic<size_t> pace_;
    std::atomic<bool> stop_{false};
    size_t at_ = 0;
    int fd_ = -1;
    std::thread thread_;
};

/* A player comes to the queue's socket, says where to begin and names its one file, and no other. */
int new_player(const std::string &sock, double start_s, const std::string &file)
{
    sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", sock.c_str());
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) != 0) {
        perror("the queue's socket");
        exit(1);
    }
    char b[700];
    const int n = snprintf(b, sizeof(b), "start %.3f\n%s\n\n", start_s, file.c_str());
    if (write(fd, b, (size_t)n) != n) exit(1);
    return fd;
}

/* What the queue has told the player so far; `gone` if it has closed the connection. */
std::string told(int fd, bool *gone = nullptr)
{
    std::string all;
    char b[1024];
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    for (;;) {
        const ssize_t n = read(fd, b, sizeof(b));
        if (n > 0) {
            all.append(b, (size_t)n);
            continue;
        }
        if (gone) *gone = n == 0;
        return all;
    }
}

bool has(const std::string &all, const std::string &line) { return ("\n" + all).find("\n" + line) != std::string::npos; }

std::unique_ptr<play_queue> queue(const std::string &sock)
{
    std::string err;
    auto q = std::make_unique<play_queue>(sock, nullptr, err);
    if (!q->ok()) {
        fprintf(stderr, "play-queue-test: %s\n", err.c_str());
        exit(1);
    }
    return q;
}

/* Ask until a file plays, for up to `s`. */
bool plays(play_queue &q, live_format &f, double s)
{
    const auto t = clock_type::now();
    while (since(t) < s) {
        if (q.playing(f, 100)) {
            std::string err;
            return q.open(f, err);
        }
    }
    return false;
}

/* Take what plays as the streams do, to where the queue gives no more; at most `most` rows if that is not 0. */
std::vector<uint8_t> take(play_queue &q, size_t most = 0, const std::function<void()> &first = nullptr)
{
    std::vector<uint8_t> all, piece(4096 * ROW);
    for (;;) {
        const long want = most ? (long)std::min<size_t>(4096, most - all.size() / ROW) : 4096;
        if (want == 0) break;
        const long n = q.read(piece.data(), want);
        if (n <= 0) break;
        if (all.empty() && first) first();
        all.insert(all.end(), piece.begin(), piece.begin() + n * ROW);
    }
    return all;
}

/* Whether what was taken is the sound from `from_s` on: all of it, or so many rows. */
bool same(const std::vector<uint8_t> &got, const std::vector<uint8_t> &sound, double from_s, size_t rows = 0)
{
    const size_t at = (size_t)(from_s * RATE + 0.5) * ROW;
    const size_t want = rows ? rows * ROW : sound.size() - at;
    return got.size() == want && at + want <= sound.size() && memcmp(got.data(), sound.data() + at, want) == 0;
}

/* Do `what` after `ms`, in a thread of its own; ago() is how long ago it was done, or less than 0 if not yet. */
struct later {
    later(int ms, std::function<void()> what)
        : thread([this, ms, what] {
              sleep_ms(ms);
              what();
              at = clock_type::now();
              done.store(true);
          })
    {
    }
    ~later() { thread.join(); }
    double ago() const { return done.load() ? since(at) : -1.0; }
    clock_type::time_point at;
    std::atomic<bool> done{false};
    std::thread thread;
};

}  // namespace

int main()
{
    signal(SIGPIPE, SIG_IGN);
    arriving_patience_ms = PATIENCE_MS;
    char dir[] = "/tmp/play-queue-test-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    const std::string d = dir, sock = d + "/q", plain = d + "/plain.wav", comes = d + "/comes.wav", packed = d + "/comes.flac";
    const std::vector<uint8_t> a = sound(1), b = sound(2);
    const std::vector<uint8_t> a_wav = wav(a), b_wav = wav(b), b_flac = flac(b, packed);
    write_file(plain, a_wav);
    live_format f;

    printf("a file that is there\n");
    {
        auto q = queue(sock);
        const int p = new_player(sock, 0.0, plain);
        const bool on = plays(*q, f, 3.0);
        const std::vector<uint8_t> got = take(*q);
        const std::string said = told(p);
        check(on && f.rate_hz == RATE && f.channels == CHANNELS && same(got, a, 0.0), "all of it, bit for bit");
        check(has(said, "file 0 2 48000 24 96000") && has(said, "end"), "and the player is told");
        close(p);
    }

    printf("a file that still arrives\n");
    for (const bool is_flac : {false, true}) {
        auto q = queue(sock);
        const std::vector<uint8_t> &file = is_flac ? b_flac : b_wav;
        const std::string &name = is_flac ? packed : comes;
        writer w(name, file, file.size() / 20, file.size() / 100);      /* twice as fast as it plays */
        const int p = new_player(sock, 0.0, name);
        const auto t = clock_type::now();
        const bool on = plays(*q, f, 3.0);
        bool early = false;
        const std::vector<uint8_t> got = take(*q, 0, [&] { early = w.arriving(); });
        const double took = since(t);
        check(on && early, is_flac ? "FLAC: plays before all of it is here" : "WAV: plays before all of it is here");
        check(same(got, b, 0.0) && took > 0.5, "and all of it, bit for bit, as it comes", seconds("in", took));
        check(has(told(p), "end"), "to its end");
        close(p);
    }

    printf("one that arrives no more\n");
    {
        auto q = queue(sock);
        writer w(comes, b_wav, HEAD + SECOND, 0);
        const int p = new_player(sock, 0.0, comes);
        const bool on = plays(*q, f, 3.0);
        later goes(400, [p] { close(p); });
        const std::vector<uint8_t> got = take(*q);
        const double after = goes.ago();
        /* Not to the last byte: the reader gives whole pieces, and the last one waits for its rest. */
        check(on && got.size() > SECOND * 8 / 10 && got.size() <= SECOND && same(got, b, 0.0, got.size() / ROW),
              "what is here of it is played", seconds("of 1.00 s that are here,", (double)got.size() / SECOND));
        check(after >= 0.0 && after < SOON_S, "its player goes: the file is let go at once, not when the wait for its bytes ends",
              seconds("after", after));
    }
    {
        auto q = queue(sock);
        writer w(comes, b_wav, HEAD + SECOND, 0);
        const int p = new_player(sock, 0.0, comes);
        const bool on = plays(*q, f, 3.0);
        const std::vector<uint8_t> got = take(*q, SECOND / ROW / 2);
        const auto t = clock_type::now();
        q.reset();
        const double took = since(t);
        check(on && same(got, b, 0.0, SECOND / ROW / 2) && took < SOON_S, "the queue is done with while the file waits: at once",
              seconds("in", took));
        close(p);
    }

    /* A WAV file is not read to go to a place in it: it is open at once, and the wait is in the reading.
     * A FLAC file is read there: the wait is in the opening. */
    printf("one that is to begin where it is not here yet\n");
    {
        auto q = queue(sock);
        writer w(comes, b_wav, HEAD + SECOND / 5, 0);
        const int p = new_player(sock, 1.5, comes);
        const bool on = plays(*q, f, 3.0);
        later goes(400, [p] { close(p); });
        const std::vector<uint8_t> got = take(*q);
        const double after = goes.ago();
        check(on && got.empty() && after >= 0.0 && after < SOON_S, "WAV, and its player goes: at once", seconds("after", after));
    }
    {
        auto q = queue(sock);
        writer w(packed, b_flac, b_flac.size() / 10, 0);
        const int p = new_player(sock, 1.5, packed);
        later goes(400, [p] { close(p); });
        const auto t = clock_type::now();
        const bool on = q->playing(f, 1000);
        const double took = since(t), after = goes.ago();
        check(!on && took > 0.3 && after >= 0.0 && after < SOON_S, "FLAC, and its player goes: at once", seconds("after", after));
    }
    for (const bool is_flac : {false, true}) {
        auto q = queue(sock);
        const std::vector<uint8_t> &file = is_flac ? b_flac : b_wav;
        const std::string &name = is_flac ? packed : comes;
        writer w(name, file, file.size() / 10, 0);
        const int p = new_player(sock, 1.0, name);
        later more(400, [&] { w.go_on(file.size() / 10); });
        const auto t = clock_type::now();
        const bool on = plays(*q, f, 5.0);
        const std::vector<uint8_t> got = take(*q);
        const double took = since(t);
        check(on && took > 0.3 && same(got, b, 1.0), is_flac ? "FLAC, and it arrives: played from there, bit for bit"
                                                             : "WAV, and it arrives: played from there, bit for bit",
              seconds("in", took));
        close(p);
    }
    {
        auto q = queue(sock);
        writer w(packed, b_flac, b_flac.size() / 10, 0);
        const int first = new_player(sock, 1.5, packed);
        int other = -1;
        later comes_too(400, [&] { other = new_player(sock, 0.0, plain); });
        const auto t = clock_type::now();
        const bool on = q->playing(f, 1000);
        const double took = since(t), after = comes_too.ago();
        bool gone = false;
        told(first, &gone);
        check(!on && took > 0.3 && after >= 0.0 && after < SOON_S && gone, "FLAC, and another player comes: the first gives way at once",
              seconds("after", after));
        const bool then = plays(*q, f, 3.0);
        const std::vector<uint8_t> got = take(*q);
        check(then && same(got, a, 0.0), "and the other's file is played, bit for bit");
        close(first);
        if (other >= 0) close(other);
    }

    printf("the program is told to stop\n");
    {
        auto q = queue(sock);
        writer w(packed, b_flac, b_flac.size() / 10, 0);
        const int p = new_player(sock, 1.5, packed);
        later stops(400, [] { arriving_give_up_all(); });      /* as the sender's signal handler does; for good */
        const auto t = clock_type::now();
        const bool on = q->playing(f, 1000);
        const double took = since(t), after = stops.ago();
        check(!on && took > 0.3 && after >= 0.0 && after < SOON_S && has(told(p), "error "),
              "a file that waits is given up at once, and its player is told", seconds("after", after));
        close(p);
    }

    unlink(plain.c_str());
    rmdir(dir);
    printf("play-queue-test: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}
