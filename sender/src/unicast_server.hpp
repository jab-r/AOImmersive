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

    /* Before start(): the payload type of native DSD (dsd_wire.h), and
     * whether a receiver that asks for it gets it. */
    void set_dsd(int payload_type, bool allowed);

    /* Between two send() calls: what follows has another rate. With
     * `dsd_bytes` it is DoP, of DSD with so many bytes of a channel in a
     * frame of the native stream. */
    void set_rate(int rate_hz, int frames, int dsd_bytes = 0);

    /* The format is said to receivers, so that none has to tell it from the
     * samples (unicast.h, discover.h): with set_rate(), what follows, and
     * whenever it changes, whether the streams carry DSD as it is. KIND_DOP
     * is DSD here, however it is sent; KIND_NONE is said of what the sender
     * does not know itself, such as a PCM file at a rate that DoP has, which
     * may hold DoP. To everyone it is said only while packets go out and a
     * moment longer (discover.h); what is not known is said as such, which
     * takes back what was said before. say_format(false), before start(),
     * says nothing, as a sender from before this. */
    void set_content(stream_kind kind);
    void set_streams_native(bool native);
    void say_format(bool say) { say_format_ = say; }

    /* From the sending thread: the clock, whenever it has changed, and one
     * packet time of audio, as for rtp_out_send(). `count` is that of its
     * first sample since the PTP epoch, of which the timestamp is made. */
    void set_clock(const ptp_track &t);
    void send(uint64_t count, const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3]);

    /* Whether those who listen to the streams of this card, as far as they
     * are heard saying what they are (discover.h), all take native DSD:
     * false if none is heard. From any thread. */
    bool listeners_native() const { return listeners_native_.load(); }

    unsigned long long errors() const { return errors_.load(); }

private:
    struct receiver {
        sockaddr_in addr;
        std::vector<int> channels;
        uint64_t seen_ns;
        uint32_t ssrc;
        uint16_t seq;
        std::deque<std::vector<uint8_t>> held;  /* the system would not take them yet */
        bool native = false;                    /* it takes DSD as it is */
    };
    struct listener {
        std::string id;
        bool native;
        bool asks;           /* for a copy of its own: it listens to no stream */
        uint64_t seen_ns;
    };
    static constexpr uint64_t LISTENER_GONE_NS = 10000000000ull;
    static constexpr uint64_t ASKS_NS = 8 * UNICAST_ASK_NS;   /* no request for this long: it does not ask now */

    void run();
    void answer(const uint8_t *msg, size_t len, const sockaddr_in &from, uint64_t at_ns);
    uint32_t cookie_for(const sockaddr_in &a) const;
    bool put(const sockaddr_in &to, const uint8_t *pkt, size_t len);
    void forget_silent(uint64_t now_ns);
    void hear(const uint8_t *msg, size_t len, uint64_t now_ns);
    void deliver(receiver &x, const uint8_t *pkt, size_t len);
    void tell_format(uint64_t now_ns);

    int fd_ = -1;
    int find_fd_ = -1;       /* hears what is asked of everyone (discover.h) */
    in_addr if_addr_{};
    in_addr first_group_{};
    int channels_ = 0, frames_ = 0;
    std::atomic<int> rate_hz_{0};
    uint8_t payload_type_ = 0;
    uint8_t dsd_payload_type_ = 0;
    bool native_ok_ = false;
    std::atomic<int> dsd_bytes_{0};
    bool say_format_ = true;
    std::atomic<int> content_{KIND_NONE};        /* what is sent: KIND_DOP is DSD, */
    std::atomic<bool> streams_native_{false};    /* ... in the streams as it is */
    std::atomic<uint32_t> serial_{1};            /* of the format */
    std::atomic<bool> from_known_{false};        /* its first packet has gone out, */
    std::atomic<uint64_t> from_count_{0};        /* ... with this count */
    std::atomic<uint64_t> live_ns_{0};           /* when a packet last went out, or what follows was said; 0: never */
    uint32_t told_serial_ = 0;                   /* of the answering thread: what it last said to everyone, */
    int told_kind_ = -1;                         /* ... of which kind; -1: nothing yet, */
    uint64_t told_ns_ = 0;                       /* ... and when */
    std::vector<listener> listeners_;        /* of the answering thread */
    std::atomic<bool> listeners_native_{false};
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
