#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-tx without the parts that depend on the platform: options, choice
 * of files and speakers, and the sending loop. A platform supplies PTP time
 * and, if it can, announces the streams. */

#include "live.hpp"
#include "ptp_track.h"

#include <getopt.h>
#include <netinet/in.h>

#include <cstdint>
#include <string>
#include <vector>

struct tx_stream {
    std::string name;
    in_addr group;
    in_addr group2;     /* of its copy, if tx_session::copies */
};

struct tx_session {
    std::string iface;
    in_addr if_addr;
    int rate_hz;
    int port;
    int payload_type;
    int ttl;
    bool copies = false;               /* every packet is sent twice (SMPTE ST 2022-7) */
    in_addr if_addr2{};                /* where the copies are sent from */
    std::vector<tx_stream> streams;    /* one mono stream per speaker */
};

class tx_platform {
public:
    tx_platform() { ptp_track_init(&track); }
    virtual ~tx_platform() = default;

    /* Options of this platform: long options without a short form, their
     * help text, and what to do with one. */
    virtual std::vector<option> options() const = 0;
    virtual const char *options_help() const = 0;

    /* Another way to call the program, for the top of the help. */
    virtual const char *usage_line() const { return ""; }

    virtual void set_option(const std::string &name, const char *value) = 0;

    /* Start following PTP and announce the streams; tx_die() on failure. */
    virtual void start(const tx_session &s) = 0;

    /* Where to take the sound of other programs, if an option asked for
     * that instead of files; else null. */
    virtual live_source *input() { return nullptr; }

    /* The sound card it listens to, or "". */
    virtual std::string card() const { return ""; }

    /* The streams are about to go on at another rate. */
    virtual void rate_changed(int rate_hz) { (void)rate_hz; }

    /* Called from the sending thread at least once per packet; must not
     * block. Feeds `track` when there is a new reading, and then sets
     * last_reading_ns. Returns true if the mapping jumped. */
    virtual bool poll() = 0;

    /* Why there is no steady PTP time yet. */
    virtual std::string waiting_for() const = 0;

    ptp_track track;
    uint64_t last_reading_ns = 0;    /* host time */
};

[[noreturn]] void tx_die(const std::string &msg);
long tx_parse_int(const char *opt, const char *s, long lo, long hi);

/* Frames in a packet at this rate, or 0 if the rate is not supported. */
int tx_packet_frames(int rate_hz);

int tx_main(int argc, char **argv, tx_platform &platform);
