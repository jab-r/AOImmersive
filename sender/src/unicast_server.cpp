/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "unicast_server.hpp"

#include "discover.h"
#include "host_time.h"
#include "rtp.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {

bool same(const sockaddr_in &a, const sockaddr_in &b)
{
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

std::string name_of(const sockaddr_in &a)
{
    char b[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a.sin_addr, b, sizeof(b));
    return std::string(b) + ":" + std::to_string(ntohs(a.sin_port));
}

}  // namespace

void unicast_server::describe(const std::string &card, const std::vector<std::string> &speakers)
{
    snprintf(card_.name, sizeof(card_.name), "%s", card.c_str());
    for (size_t i = 0; i < speakers.size() && i < UNICAST_MAX_CH; i++)
        snprintf(card_.speaker[i], sizeof(card_.speaker[i]), "%s", speakers[i].c_str());
}

bool unicast_server::start(in_addr if_addr, int port, in_addr first_group, int channels, int rate_hz,
                           int frames, int payload_type, int dscp)
{
    first_group_ = first_group;
    channels_ = channels;
    rate_hz_ = rate_hz;
    frames_ = frames;
    payload_type_ = (uint8_t)payload_type;
    card_.channels = std::min(channels, UNICAST_MAX_CH);
    for (int i = 0; i < card_.channels; i++)
        card_.group[i].s_addr = htonl(ntohl(first_group.s_addr) + (uint32_t)i);
    receivers_.reserve(MAX_RECEIVERS);
    if (getentropy(&secret_, sizeof(secret_)) != 0 || getentropy(&epoch0_, sizeof(epoch0_)) != 0)
        return false;

    fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) return false;
    const int tos = dscp << 2, buf = 1 << 20;
    setsockopt(fd_, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr = if_addr;
    a.sin_port = htons((uint16_t)port);
    if (bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
        const int e = errno;
        close(fd_);
        fd_ = -1;
        errno = e;
        return false;
    }
    /* Without it the card is still found by those who know this machine. */
    if_addr_ = if_addr;
    find_fd_ = discover_listen(if_addr);
    if (find_fd_ < 0)
        fprintf(stderr, "ravenna-tx: receivers cannot find this card by its name alone: port %d: %s\n",
                DISCOVER_PORT, strerror(errno));
    thread_ = std::thread([this] { run(); });
    return true;
}

void unicast_server::stop()
{
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (fd_ >= 0) close(fd_);
    if (find_fd_ >= 0) close(find_fd_);
    fd_ = find_fd_ = -1;
}

void unicast_server::set_rate(int rate_hz, int frames)
{
    const std::lock_guard<std::mutex> g(lock_);
    frames_ = frames;
    rate_hz_ = rate_hz;
}

void unicast_server::set_clock(const ptp_track &t)
{
    const std::lock_guard<std::mutex> g(clock_lock_);
    clock_ = t;
}

/* Depends on the address only, so nothing has to be remembered about those
 * who have not proved theirs. */
uint32_t unicast_server::cookie_for(const sockaddr_in &a) const
{
    uint64_t x = secret_ ^ ((uint64_t)a.sin_addr.s_addr << 16 | a.sin_port);
    for (int i = 0; i < 3; i++) {
        x ^= x >> 32;
        x *= 0xD6E8FEB86659FD93ull;
        x += secret_;
    }
    x ^= x >> 32;
    return (uint32_t)x | 1u;    /* never 0 */
}

void unicast_server::run()
{
    host_make_thread_realtime(UNICAST_ASK_NS);
    while (!stop_.load()) {
        pollfd p[2] = {{fd_, POLLIN, 0}, {find_fd_, POLLIN, 0}};
        if (poll(p, find_fd_ >= 0 ? 2 : 1, 200) > 0) {
            uint8_t msg[std::max({UNICAST_MAX_MSG, UNICAST_MAX_CARD, DISCOVER_MAX}) + 1];
            sockaddr_in from{};
            socklen_t flen = sizeof(from);
            if (p[0].revents & POLLIN) {
                const ssize_t n = recvfrom(fd_, msg, sizeof(msg), MSG_DONTWAIT,
                                           reinterpret_cast<sockaddr *>(&from), &flen);
                const uint64_t at = host_now_ns();
                if (n > 0 && from.sin_family == AF_INET) answer(msg, (size_t)n, from, at);
            }
            if (p[1].revents & POLLIN) {
                flen = sizeof(from);
                const ssize_t n = recvfrom(find_fd_, msg, sizeof(msg), MSG_DONTWAIT,
                                           reinterpret_cast<sockaddr *>(&from), &flen);
                /* Asked of everyone: only "find" is answered, from the port of the
                 * card, and only on the network that the streams are sent on. */
                uint32_t seq;
                if (n > 0 && from.sin_family == AF_INET && unicast_get_find(msg, (size_t)n, &seq) == 0
                    && discover_same_net(if_addr_, from.sin_addr))
                    answer(msg, (size_t)n, from, host_now_ns());
            }
        }
        forget_silent(host_now_ns());
        /* For whoever watches the sender: the same that those who look for the room are told. */
        const bool idle = host_now_ns() - sound_ns_.load() > UNICAST_IDLE_NS;
        if (idle != said_idle_) {
            said_idle_ = idle;
            printf("ravenna-tx: %s plays to the room\n", idle ? "nothing" : "something");
            fflush(stdout);
        }
    }
}

void unicast_server::forget_silent(uint64_t now_ns)
{
    std::vector<sockaddr_in> gone;
    {
        const std::lock_guard<std::mutex> g(lock_);
        for (size_t i = receivers_.size(); i-- > 0;) {
            if (now_ns - receivers_[i].seen_ns < UNICAST_TIMEOUT_NS) continue;
            gone.push_back(receivers_[i].addr);
            receivers_.erase(receivers_.begin() + (long)i);
        }
    }
    for (const auto &a : gone) printf("ravenna-tx: receiver %s is gone\n", name_of(a).c_str());
    if (!gone.empty()) fflush(stdout);
}

void unicast_server::answer(const uint8_t *msg, size_t len, const sockaddr_in &from, uint64_t at_ns)
{
    uint32_t seq;
    if (unicast_get_find(msg, len, &seq) == 0) {
        uint8_t out[UNICAST_MAX_CARD];
        card_.seq = seq;
        card_.idle = at_ns - sound_ns_.load() > UNICAST_IDLE_NS;
        sendto(fd_, out, unicast_put_card(out, &card_), MSG_DONTWAIT,
               reinterpret_cast<const sockaddr *>(&from), sizeof(from));
        return;
    }
    unicast_request q;
    if (unicast_get_request(msg, len, &q) != 0) return;

    unicast_reply r{};
    r.seq = q.seq;
    r.cookie = cookie_for(from);
    r.rate_hz = (uint32_t)rate_hz_.load();
    r.t1_ns = q.t1_ns;
    r.status = UNICAST_OK;
    ptp_track clock;
    {
        const std::lock_guard<std::mutex> g(clock_lock_);
        clock = clock_;
    }
    r.epoch = epoch0_ + (uint32_t)clock.steps;
    if (!clock.locked) r.status = UNICAST_NOT_READY;

    std::vector<int> want;
    for (int i = 0; i < q.channels; i++) {
        const uint32_t ch = ntohl(q.group[i].s_addr) - ntohl(first_group_.s_addr);
        if (ch >= (uint32_t)channels_) r.status = UNICAST_NO_CHANNEL;
        want.push_back((int)ch);
    }

    if (q.cookie == r.cookie && (q.bye || r.status == UNICAST_OK)) {
        bool is_new = false;
        {
            receiver fresh{from, want, at_ns, 0, 0, {}};
            if (getentropy(&fresh.ssrc, sizeof(fresh.ssrc)) != 0) return;
            const std::lock_guard<std::mutex> g(lock_);
            const auto it = std::find_if(receivers_.begin(), receivers_.end(),
                                         [&](const receiver &x) { return same(x.addr, from); });
            if (q.bye) {
                if (it != receivers_.end()) it->seen_ns = at_ns - UNICAST_TIMEOUT_NS;
                return;
            }
            if (it != receivers_.end()) {
                it->seen_ns = at_ns;
                it->channels.swap(want);
            } else if (receivers_.size() < MAX_RECEIVERS) {
                receivers_.push_back(std::move(fresh));
                is_new = true;
            } else {
                r.status = UNICAST_FULL;
            }
        }
        if (is_new) {
            printf("ravenna-tx: sending %d channel%s to receiver %s\n", q.channels,
                   q.channels == 1 ? "" : "s", name_of(from).c_str());
            fflush(stdout);
        }
    }

    uint8_t out[UNICAST_MAX_MSG];
    r.t2_ns = ptp_track_to_ptp(&clock, at_ns);
    r.t3_ns = ptp_track_to_ptp(&clock, host_now_ns());
    sendto(fd_, out, unicast_put_reply(out, &r), MSG_DONTWAIT,
           reinterpret_cast<const sockaddr *>(&from), sizeof(from));
}

/* Returns false if the system has no room for the packet just now. */
bool unicast_server::put(const sockaddr_in &to, const uint8_t *pkt, size_t len)
{
    if (sendto(fd_, pkt, len, MSG_DONTWAIT, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) >= 0)
        return true;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) return false;
    errors_.fetch_add(1);
    return true;
}

/* Whether a packet time of audio has more in it than dither. */
static bool sounds(const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3], int channels, int frames)
{
    for (int c = 0; c < channels; c++)
        for (const uint8_t *p = payload[c], *end = p + frames * 3; p < end; p += 3) {
            const int32_t v = (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8) >> 8;
            if (v > 2 || v < -2) return true;
        }
    return false;
}

void unicast_server::send(uint32_t timestamp, const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3])
{
    /* Those who look for the room are told whether anything plays to it. */
    const uint64_t now_ns = host_now_ns();
    if (now_ns - sound_ns_.load() > 100000000ull && sounds(payload, channels_, frames_)) sound_ns_.store(now_ns);
    const std::lock_guard<std::mutex> g(lock_);
    for (receiver &x : receivers_) {
        /* These receivers allow for delay, so late is better than never. */
        while (!x.held.empty() && put(x.addr, x.held.front().data(), x.held.front().size()))
            x.held.pop_front();
        const int ch = (int)x.channels.size();
        const int most = std::max(1, UNICAST_MAX_PAYLOAD / (ch * 3));
        for (int at = 0; at < frames_;) {
            const int n = std::min(most, frames_ - at);
            uint8_t pkt[RTP_HDR_LEN + UNICAST_MAX_PAYLOAD];
            rtp_hdr_build(reinterpret_cast<rtp_hdr *>(pkt), payload_type_, x.seq++,
                          timestamp + (uint32_t)at, x.ssrc);
            uint8_t *p = pkt + RTP_HDR_LEN;
            for (int i = at; i < at + n; i++) {
                for (const int c : x.channels) {
                    const uint8_t *s = payload[c] + i * 3;
                    *p++ = s[0];
                    *p++ = s[1];
                    *p++ = s[2];
                }
            }
            if (!x.held.empty() || !put(x.addr, pkt, (size_t)(p - pkt))) {
                if (x.held.size() < MAX_HELD) x.held.emplace_back(pkt, p);
                else errors_.fetch_add(1);
            }
            at += n;
        }
    }
}
