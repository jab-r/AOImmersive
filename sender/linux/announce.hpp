#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Announces the streams the way Ravenna equipment looks for them.
 *
 * Every stream is a service `_rtsp._tcp` of subtype `_ravenna_session` in
 * DNS-SD (Bonjour), named as the stream is. Who finds it there asks the RTSP
 * server at the service's port to DESCRIBE `/by-name/NAME` or `/by-id/N`,
 * and gets the stream's SDP: its group, format and PTP clock. When the SDP
 * changes, those still connected are sent the new one with ANNOUNCE.
 *
 * The clock in the SDP is ptp4l's grandmaster, which ptp4l is asked for
 * every two seconds. Until it has answered, nothing is announced: an SDP
 * without the clock would have a receiver play against the wrong one.
 *
 * None of this is needed by ravenna-rx, which finds senders by discover.h. */

#include "tx.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* PTP: who the grandmaster is, as ptp4l says at its management socket. */
struct ptp_parent {
    uint8_t grandmaster[8] = {};
    int domain = 0;

    bool operator==(const ptp_parent &o) const;
    bool operator!=(const ptp_parent &o) const { return !(*this == o); }
};

/* The request for it, and what is in an answer; false if `msg` is none. */
size_t ptp_parent_request(uint8_t *msg, size_t cap, uint16_t sequence);
bool ptp_parent_parse(const uint8_t *msg, size_t len, ptp_parent &p);

/* Asks at `path`, or where ptp4l usually listens if that is empty, and
 * waits up to `timeout_ms`. False with the reason in `err`. */
bool ptp_parent_ask(const std::string &path, int timeout_ms, ptp_parent &p, std::string &err);

/* What the SDP of one stream says. */
struct sdp_stream {
    std::string name;
    uint64_t id = 0;         /* of the session, */
    unsigned version = 0;    /* and of this description of it */
    in_addr origin{};        /* the sender's address */
    in_addr group{};
    in_addr group2{};        /* of the copies, */
    in_addr origin2{};       /* and where they come from, */
    bool copies = false;     /* if every packet is sent twice */
    int port = 5004;
    int payload_type = 98;
    int ttl = 15;
    int rate_hz = 48000;
    int frames = 48;         /* per packet */
    int dsd_bytes = 0;       /* native DSD with so many bytes of a channel in a frame (dsd_wire.h); 0: L24 */
    int dsd_payload_type = 99;
    ptp_parent clock;
};

std::string sdp_text(const sdp_stream &s);

/* The path of an RTSP request's URL, with %XX decoded: of
 * rtsp://host:554/by-name/A%20B it is /by-name/A B. */
std::string rtsp_path(const std::string &url);

/* DNS-SD. One implementation, which needs Avahi; without it make() gives
 * null and says in `err` what to install. */
class dnssd {
public:
    virtual ~dnssd() = default;
    static std::unique_ptr<dnssd> make(std::string &err);

    /* Registers every name as a Ravenna session at `port`, on `iface` only,
     * and keeps them registered. Where a name is taken on the network
     * already, another is chosen and `renamed` is told, from another thread.
     * `said` is told what a person should read, also from another thread. */
    virtual bool publish(const std::string &iface, const std::vector<std::string> &names, int port,
                         std::function<void(size_t, const std::string &)> renamed,
                         std::function<void(const std::string &)> said, std::string &err) = 0;
};

class announcer {
public:
    static constexpr int FIRST_PORT = 8554;    /* the first free of 16 from here, else any */
    static constexpr size_t MAX_CLIENTS = 16;

    ~announcer() { stop(); }

    /* `frames` per packet at the session's rate. `port` 0: see FIRST_PORT.
     * `ptp_socket` "": where ptp4l usually listens. Without `dns`, only the
     * RTSP server runs, and `no_dns` is why. False with the reason in `err`. */
    bool start(const tx_session &s, int frames, int port, const std::string &ptp_socket,
               std::unique_ptr<dnssd> dns, const std::string &no_dns, std::string &err);
    void stop();
    void rate_changed(int rate_hz, int frames, int dsd_bytes = 0);
    int port() const { return port_; }

private:
    struct client {
        int fd;
        std::string in;
    };

    void run();
    void look_at_clock();
    void changed();
    void read_from(client &c);
    bool answer(client &c, const std::string &head);
    std::string find(const std::string &path) const;
    std::string text(size_t i) const;
    static bool put(int fd, const std::string &text);

    int listen_fd_ = -1, wake_[2] = {-1, -1};
    int port_ = 0;
    std::string iface_, ptp_socket_, no_dns_;
    std::unique_ptr<dnssd> dns_;
    std::thread thread_;
    bool stop_ = false;                 /* under lock_ */
    bool published_ = false;
    bool have_clock_ = false;
    std::string told_;                  /* the last reason for not announcing */
    unsigned cseq_ = 0;
    std::vector<client> clients_;
    std::mutex lock_;                   /* streams_, also_, stop_ */
    std::vector<sdp_stream> streams_;
    std::vector<std::string> also_;     /* the names DNS-SD chose instead, if any */
};
