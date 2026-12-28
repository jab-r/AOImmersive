/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "unicast_server.hpp"

#include "discover.h"
#include "dsd_wire.h"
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

void unicast_server::set_dsd(int payload_type, bool allowed)
{
    dsd_payload_type_ = (uint8_t)payload_type;
    native_ok_ = allowed;
}

void unicast_server::set_rate(int rate_hz, int frames, int dsd_bytes)
{
    const std::lock_guard<std::mutex> g(lock_);
    if (rate_hz != rate_hz_.load() || dsd_bytes != dsd_bytes_.load()) {
        serial_++;
        from_known_ = false;
    }
    frames_ = frames;
    rate_hz_ = rate_hz;
    dsd_bytes_ = dsd_bytes;
    live_ns_ = host_now_ns();
}

void unicast_server::set_content(stream_kind kind)
{
    const std::lock_guard<std::mutex> g(lock_);
    live_ns_ = host_now_ns();
    if (kind == content_.load()) return;
    content_ = kind;
    serial_++;
    from_known_ = false;
}

void unicast_server::set_streams_native(bool native)
{
    const std::lock_guard<std::mutex> g(lock_);
    if (native == streams_native_.load()) return;
    streams_native_ = native;
    serial_++;
    from_known_ = false;
}

/* To those who listen to the streams: what they carry. Only while packets go
 * out, or are about to, and a moment longer: a sender that has stopped would
 * go on speaking of what it last played, and a room may be at another sender
 * too. What it does not know, or sends no more, it says as such, which takes
 * back what it said before; after that it says nothing. */
void unicast_server::tell_format(uint64_t now_ns)
{
    const uint32_t serial = serial_.load();
    const uint64_t live = live_ns_.load();
    if (!say_format_ || find_fd_ < 0 || rate_hz_.load() <= 0 || live == 0) return;
    const uint64_t quiet_ns = now_ns > live ? now_ns - live : 0;
    const int content = quiet_ns < FORMAT_AFTER_NS ? content_.load() : KIND_NONE;
    if (content == KIND_NONE && quiet_ns >= 2 * FORMAT_AFTER_NS) return;
    if (serial == told_serial_ && content == told_kind_ && now_ns - told_ns_ < FORMAT_EVERY_NS) return;
    format_msg f{};
    const int rate = rate_hz_.load(), bytes = dsd_bytes_.load();
    const bool native = content == KIND_DOP && streams_native_.load() && bytes > 0;
    const bool known = from_known_.load();
    const uint64_t count = from_count_.load();
    if (serial != serial_.load()) return;      /* it changed meanwhile: the next turn says it */
    snprintf(f.card, sizeof(f.card), "%s", card_.name);
    f.group = first_group_;
    f.channels = channels_;
    f.serial = serial;
    f.kind = content == KIND_NONE ? KIND_NONE : content == KIND_PCM ? KIND_PCM : native ? KIND_DSD : KIND_DOP;
    f.rate_hz = native ? dsd_wire_rate(rate) : rate;
    f.dsd_bytes = native ? bytes : 0;
    f.from_known = known && content != KIND_NONE;
    f.from_ts = native ? dsd_wire_ts(count, bytes) : (uint32_t)count;
    char line[DISCOVER_MAX + 1];
    discover_send(find_fd_, line, format_put(line, &f));
    told_serial_ = serial;
    told_kind_ = content;
    told_ns_ = now_ns;
}

/* A receiver says what it is: of those that listen to this card's streams,
 * whether they take native DSD. One that asks for a copy of its own says in
 * its requests what it takes. */
void unicast_server::hear(const uint8_t *msg, size_t len, uint64_t now_ns)
{
    endpoint e;
    if (len > 0 && endpoint_get(reinterpret_cast<const char *>(msg), len, &e)) {
        const auto it = std::find_if(listeners_.begin(), listeners_.end(),
                                     [&](const listener &l) { return l.id == e.id; });
        const bool ours = card_.name[0] && strcmp(e.card, card_.name) == 0;
        const listener l = {e.id, e.native_dsd != 0, e.sender[0] != 0, now_ns};
        if (ours && it != listeners_.end()) *it = l;
        else if (ours && listeners_.size() < 256) listeners_.push_back(l);
        else if (!ours && it != listeners_.end()) listeners_.erase(it);
    }
    bool all = true, any = false;
    for (size_t i = listeners_.size(); i-- > 0;) {
        if (now_ns - listeners_[i].seen_ns > LISTENER_GONE_NS) {
            listeners_.erase(listeners_.begin() + (long)i);
        } else if (!listeners_[i].asks) {
            any = true;
            all = all && listeners_[i].native;
        }
    }
    listeners_native_.store(all && any);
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
        tell_format(host_now_ns());
        if (poll(p, find_fd_ >= 0 ? 2 : 1, 50) > 0) {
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
                const bool here = n > 0 && from.sin_family == AF_INET && discover_same_net(if_addr_, from.sin_addr);
                if (here && unicast_get_find(msg, (size_t)n, &seq) == 0) answer(msg, (size_t)n, from, host_now_ns());
                else if (here) hear(msg, (size_t)n, host_now_ns());
            }
        }
        hear(nullptr, 0, host_now_ns());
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
    /* DSD goes as it is to a receiver that says it takes that. */
    const int rate = rate_hz_.load(), bytes = dsd_bytes_.load();
    const bool native = q.native && native_ok_;
    r.knows = 1;
    r.dsd_bytes = native ? bytes : 0;
    /* Whether the one that asks is alone with this card, by which it may
     * play at its DAC's own speed: not if two are heard to play it, two ask
     * for it, or one listens to the streams. What is said to everyone does
     * not always arrive, so each of the three counts. */
    size_t asking = 0;
    {
        /* Not one that said it is going, nor one that has stopped asking and
         * is not yet forgotten: a receiver that starts again asks from another
         * port, and would be told of itself. */
        const std::lock_guard<std::mutex> g(lock_);
        for (const receiver &x : receivers_)
            if (same(x.addr, from) || at_ns - x.seen_ns < ASKS_NS) asking++;
        if (std::none_of(receivers_.begin(), receivers_.end(), [&](const receiver &x) { return same(x.addr, from); }))
            asking++;
    }
    r.others = listeners_.size() >= 2 || asking >= 2 ||
               std::any_of(listeners_.begin(), listeners_.end(), [](const listener &l) { return !l.asks; });
    r.rate_hz = (uint32_t)(r.dsd_bytes ? dsd_wire_rate(rate) : rate);
    if (say_format_ && content_.load() != KIND_NONE) {
        const uint64_t count = from_count_.load();
        r.kind = content_.load() == KIND_PCM ? KIND_PCM : r.dsd_bytes ? KIND_DSD : KIND_DOP;
        r.serial = serial_.load();
        r.from_known = from_known_.load();
        r.from_ts = r.dsd_bytes ? dsd_wire_ts(count, r.dsd_bytes) : (uint32_t)count;
    }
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
            receiver fresh{from, want, at_ns, 0, 0, {}, native};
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
                it->native = native;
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

/* These receivers allow for delay, so late is better than never. */
void unicast_server::deliver(receiver &x, const uint8_t *pkt, size_t len)
{
    if (!x.held.empty() || !put(x.addr, pkt, len)) {
        if (x.held.size() < MAX_HELD) x.held.emplace_back(pkt, pkt + len);
        else errors_.fetch_add(1);
    }
}

void unicast_server::send(uint64_t count, const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3])
{
    /* Those who look for the room are told whether anything plays to it. */
    const uint64_t now_ns = host_now_ns();
    live_ns_.store(now_ns);
    if (now_ns - sound_ns_.load() > 100000000ull && sounds(payload, channels_, frames_)) sound_ns_.store(now_ns);
    const std::lock_guard<std::mutex> g(lock_);
    const int bytes = dsd_bytes_.load();
    if (!from_known_.load()) {
        from_count_ = count;
        from_known_ = true;
    }
    static uint8_t dsd[RTP_OUT_MAX_CH][RTP_OUT_MAX_FRAMES * 2];     /* of the sending thread */
    bool made = false;
    for (receiver &x : receivers_) {
        while (!x.held.empty() && put(x.addr, x.held.front().data(), x.held.front().size()))
            x.held.pop_front();
        const int ch = (int)x.channels.size();
        uint8_t pkt[RTP_HDR_LEN + std::max(UNICAST_MAX_PAYLOAD, UNICAST_MAX_CH * DSD_WIRE_MAX_BYTES)];
        if (bytes && x.native) {
            /* The DSD in the DoP, a power of two of bytes for each channel
             * in a packet, and whole frames; see dsd_wire.h. */
            if (!made)
                for (int c = 0; c < channels_; c++) dsd_wire_from_dop(payload[c], (size_t)frames_, 3, dsd[c], 1);
            made = true;
            const int all = 2 * frames_;
            int per = all;
            while (per > bytes && per * ch > UNICAST_MAX_PAYLOAD) per /= 2;
            for (int at = 0; at < all; at += per) {
                rtp_hdr_build(reinterpret_cast<rtp_hdr *>(pkt), dsd_payload_type_, x.seq++,
                              dsd_wire_ts(count, bytes) + (uint32_t)(at / bytes), x.ssrc);
                uint8_t *p = pkt + RTP_HDR_LEN;
                for (int i = at; i < at + per; i += bytes)
                    for (const int c : x.channels) {
                        memcpy(p, dsd[c] + i, (size_t)bytes);
                        p += bytes;
                    }
                deliver(x, pkt, (size_t)(p - pkt));
            }
            continue;
        }
        const int most = std::max(1, UNICAST_MAX_PAYLOAD / (ch * 3));
        for (int at = 0; at < frames_;) {
            const int n = std::min(most, frames_ - at);
            rtp_hdr_build(reinterpret_cast<rtp_hdr *>(pkt), payload_type_, x.seq++,
                          (uint32_t)count + (uint32_t)at, x.ssrc);
            uint8_t *p = pkt + RTP_HDR_LEN;
            for (int i = at; i < at + n; i++) {
                for (const int c : x.channels) {
                    const uint8_t *s = payload[c] + i * 3;
                    *p++ = s[0];
                    *p++ = s[1];
                    *p++ = s[2];
                }
            }
            deliver(x, pkt, (size_t)(p - pkt));
            at += n;
        }
    }
}
