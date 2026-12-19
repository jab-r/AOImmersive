#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The sender's side of unicast.h: gives receivers that ask, typically on
 * Wi-Fi, their own copy of the channels they play, and the time. */

#include "ptp_track.h"
#include "rtp_out.h"
#include "unicast.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class unicast_server {
public:
    static constexpr size_t MAX_RECEIVERS = 16;
    static constexpr size_t MAX_HELD = 200;     /* packets, per receiver */

    ~unicast_server() { stop(); }

    /* What to say to those who look for a sound card by name: before start(). */
    void describe(const std::string &card, const std::vector<std::string> &speakers);

    /* Returns false with errno set. */
    bool start(in_addr if_addr, int port, in_addr first_group, int channels, int rate_hz,
               int frames, int payload_type, int dscp);
    void stop();

    /* Between two send() calls: what follows has another rate. */
    void set_rate(int rate_hz, int frames);

    /* From the sending thread: the clock, whenever it has changed, and one
     * packet time of audio, as for rtp_out_send(). */
    void set_clock(const ptp_track &t);
    void send(uint32_t timestamp, const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3]);

    unsigned long long errors() const { return errors_.load(); }

private:
    struct receiver {
        sockaddr_in addr;
        std::vector<int> channels;
        uint64_t seen_ns;
        uint32_t ssrc;
        uint16_t seq;
        std::deque<std::vector<uint8_t>> held;  /* the system would not take them yet */
    };

    void run();
    void answer(const uint8_t *msg, size_t len, const sockaddr_in &from, uint64_t at_ns);
    uint32_t cookie_for(const sockaddr_in &a) const;
    bool put(const sockaddr_in &to, const uint8_t *pkt, size_t len);
    void forget_silent(uint64_t now_ns);

    int fd_ = -1;
    int find_fd_ = -1;       /* hears what is asked of everyone (discover.h) */
    in_addr if_addr_{};
    in_addr first_group_{};
    int channels_ = 0, frames_ = 0;
    std::atomic<int> rate_hz_{0};
    uint8_t payload_type_ = 0;
    uint64_t secret_ = 0;
    uint32_t epoch0_ = 0;
    unicast_card card_{};
    std::atomic<uint64_t> sound_ns_{0};      /* when there was last something to hear */
    bool said_idle_ = true;                  /* of the answering thread */
    std::atomic<bool> stop_{false};
    std::atomic<unsigned long long> errors_{0};
    std::thread thread_;

    std::mutex clock_lock_;
    ptp_track clock_{};
    std::mutex lock_;                  /* receivers_ */
    std::vector<receiver> receivers_;
};
