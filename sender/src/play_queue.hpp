#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Sound files that a player hands to the sender one by one, sent bit for bit
 * and without a gap between files of one kind, in place of what programs
 * play into the input for as long as there are any.
 *
 * The player connects to a socket in the file system and says, a line each:
 *
 *   start SECONDS        where in the first file to begin
 *   NAME                 a file, each time it is asked "next"; an empty line: no more
 *
 * and is told, as ravenna-play tells (sender/linux/ravenna_play.c):
 *
 *   next                                the name of the following file is wanted
 *   file N CHANNELS RATE BITS FRAMES    file N (from 0) begins
 *   at N SECONDS                        twice a second: about what is heard now
 *   end                                 all of it has been handed to the streams
 *   error WHY                           and nothing more is played
 *
 * A file is read some seconds ahead of what is sent, and the one that follows
 * is asked for and opened as soon as the one that plays has been read to its
 * end, so that a folder on the network can stall without being heard.
 *
 * A player that closes the connection stops its files at once; one that
 * connects takes the place of the one before. Both also while a file is being
 * opened, or waits for bytes of its own that are still to come (arriving.h).
 *
 * While there is a file named as the socket with ".files" after it, only
 * files are sent: what programs play is left out, and between the files
 * nobody plays, which the sender treats as it does an input that is quiet. */

#include "live.hpp"

#include <chrono>
#include <memory>
#include <string>


class play_queue : public live_source {
public:
    /* `inner` is what programs play, or null where there is no such input. */
    play_queue(const std::string &path, live_source *inner, std::string &err);
    ~play_queue() override;
    play_queue(const play_queue &) = delete;
    play_queue &operator=(const play_queue &) = delete;

    bool ok() const { return listen_ >= 0; }

    bool playing(live_format &f, int ms) override;
    bool open(const live_format &f, std::string &err) override;
    long read(uint8_t *out, long max) override;
    void close() override;
    void steer(double ppm) override;
    bool can_slow() const override;
    bool waits() const override { return files_; }
    uint64_t kind() const override;

private:
    void look(int ms);
    live_source *inner() const { return only_ ? nullptr : inner_; }
    bool line(std::string &out);
    void say(const std::string &text);
    void drop(const char *why);
    bool next(int ms);
    class ahead;
    bool take(std::unique_ptr<ahead> f);
    void prepare();

    std::string path_;
    live_source *inner_;
    int listen_ = -1, client_ = -1;
    unsigned player_ = 0;            /* counts the players that came: another one since, if it differs */
    std::string in_;                 /* what the player has said and is not read yet */
    bool asked_ = false, started_ = false;
    double start_s_ = 0.0;
    std::unique_ptr<ahead> file_;    /* the one that plays, or is to */
    std::unique_ptr<ahead> then_;    /* the one after it, opened early */
    bool no_more_ = false;           /* the player has said so, early */
    int rate_hz_ = 0, channels_ = 0, bits_ = 0;
    uint32_t mask_ = 0;
    std::string name_;
    int n_ = -1;                     /* which file of this player */
    uint64_t done_ = 0;              /* frames of it that were given */
    bool files_ = false;             /* what open() opened */
    bool taken_ = false;             /* another player has come since open() */
    bool only_ = false;              /* nothing but files is sent */
    std::chrono::steady_clock::time_point looked_{};
    std::chrono::steady_clock::time_point said_;
};
