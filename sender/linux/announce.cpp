/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "announce.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

constexpr size_t MAX_REQUEST = 8192;
constexpr int CLOCK_EVERY_MS = 2000;
constexpr int CLOCK_WAIT_MS = 200;

/* IEEE 1588 management: GET of PARENT_DATA_SET, and the RESPONSE to it. */
constexpr size_t PTP_HEADER = 34, PTP_MANAGEMENT = 14, PTP_TLV = 6;
constexpr size_t PTP_PARENT_DATA = 32;
constexpr uint8_t PTP_MSG_MANAGEMENT = 0x0D;
constexpr uint16_t PTP_TLV_MANAGEMENT = 0x0001, PTP_ID_PARENT_DATA_SET = 0x2002;
constexpr uint8_t PTP_ACTION_GET = 0, PTP_ACTION_RESPONSE = 2;

void be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

std::string ip(in_addr a)
{
    char b[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a, b, sizeof(b));
    return b;
}

std::string lower(std::string s)
{
    for (char &c : s) c = (char)tolower((unsigned char)c);
    return s;
}

/* The value of a header in the head of a request, or "". */
std::string header(const std::string &head, const std::string &name)
{
    size_t at = head.find("\r\n");
    while (at != std::string::npos && at + 2 < head.size()) {
        const size_t end = head.find("\r\n", at + 2);
        const std::string line = head.substr(at + 2, end == std::string::npos ? end : end - at - 2);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && lower(line.substr(0, colon)) == name) {
            const size_t v = line.find_first_not_of(" \t", colon + 1);
            return v == std::string::npos ? "" : line.substr(v);
        }
        at = end;
    }
    return "";
}

/* A packet time as SDP has it: 1, 0.5, or 1.09 for 48 samples at 44.1 kHz. */
std::string ptime(int frames, int rate_hz)
{
    char b[32];
    snprintf(b, sizeof(b), "%.2f", frames * 1000.0 / rate_hz);
    std::string s = b;
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    return s;
}

}  // namespace

bool ptp_parent::operator==(const ptp_parent &o) const
{
    return domain == o.domain && memcmp(grandmaster, o.grandmaster, sizeof(grandmaster)) == 0;
}

size_t ptp_parent_request(uint8_t *msg, size_t cap, uint16_t sequence)
{
    const size_t len = PTP_HEADER + PTP_MANAGEMENT + PTP_TLV;
    if (cap < len) return 0;
    memset(msg, 0, len);
    msg[0] = PTP_MSG_MANAGEMENT;
    msg[1] = 2;                             /* PTP version */
    be16(msg + 2, (uint16_t)len);
    be16(msg + 30, sequence);
    msg[32] = 4;                            /* control: management */
    msg[33] = 0x7F;                         /* log message interval: none */
    memset(msg + PTP_HEADER, 0xFF, 10);     /* to every port of every clock */
    msg[PTP_HEADER + 12] = PTP_ACTION_GET;
    be16(msg + PTP_HEADER + PTP_MANAGEMENT, PTP_TLV_MANAGEMENT);
    be16(msg + PTP_HEADER + PTP_MANAGEMENT + 2, 2);    /* the id alone */
    be16(msg + PTP_HEADER + PTP_MANAGEMENT + 4, PTP_ID_PARENT_DATA_SET);
    return len;
}

bool ptp_parent_parse(const uint8_t *msg, size_t len, ptp_parent &p)
{
    const size_t tlv = PTP_HEADER + PTP_MANAGEMENT;
    if (len < tlv + PTP_TLV + PTP_PARENT_DATA) return false;
    if ((msg[0] & 0x0F) != PTP_MSG_MANAGEMENT || (msg[PTP_HEADER + 12] & 0x0F) != PTP_ACTION_RESPONSE) return false;
    if (be16(msg + tlv) != PTP_TLV_MANAGEMENT || be16(msg + tlv + 4) != PTP_ID_PARENT_DATA_SET) return false;
    if (be16(msg + tlv + 2) < 2 + PTP_PARENT_DATA) return false;
    p.domain = msg[4];
    memcpy(p.grandmaster, msg + tlv + PTP_TLV + 24, sizeof(p.grandmaster));
    return true;
}

bool ptp_parent_ask(const std::string &path, int timeout_ms, ptp_parent &p, std::string &err)
{
    static uint16_t sequence;
    /* The second needs rights that the first does not. */
    const std::vector<std::string> paths =
        path.empty() ? std::vector<std::string>{"/var/run/ptp4lro", "/var/run/ptp4l"} : std::vector<std::string>{path};
    for (const std::string &to : paths) {
        sockaddr_un there{};
        there.sun_family = AF_UNIX;
        if (to.size() >= sizeof(there.sun_path)) {
            err = to + ": too long for a socket";
            continue;
        }
        memcpy(there.sun_path, to.c_str(), to.size());
        const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            err = std::string("socket: ") + strerror(errno);
            return false;
        }
        /* ptp4l answers to the address it was asked from. One in the file
         * system would need a folder to write in; this kind needs none. */
        sockaddr_un here{};
        here.sun_family = AF_UNIX;
        const int n = snprintf(here.sun_path + 1, sizeof(here.sun_path) - 1, "ravenna-tx-%d", (int)getpid());
        const socklen_t here_len = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + (size_t)n);
        uint8_t msg[1500];
        const size_t len = ptp_parent_request(msg, sizeof(msg), ++sequence);
        bool ok = false;
        if (bind(fd, reinterpret_cast<sockaddr *>(&here), here_len) != 0
            || sendto(fd, msg, len, 0, reinterpret_cast<sockaddr *>(&there), sizeof(there)) < 0) {
            err = to + ": " + strerror(errno);
        } else {
            err = "ptp4l does not answer at " + to;
            timespec t0;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (;;) {
                timespec t;
                clock_gettime(CLOCK_MONOTONIC, &t);
                const long left = timeout_ms - ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
                pollfd pf{fd, POLLIN, 0};
                if (left <= 0 || poll(&pf, 1, (int)left) <= 0) break;
                const ssize_t got = recv(fd, msg, sizeof(msg), 0);
                if (got < 0) break;
                /* Others' answers arrive here too; ours has our number. */
                if ((size_t)got > PTP_HEADER && be16(msg + 30) == sequence && ptp_parent_parse(msg, (size_t)got, p)) {
                    ok = true;
                    break;
                }
            }
        }
        close(fd);
        if (ok) return true;
    }
    return false;
}

std::string sdp_text(const sdp_stream &s)
{
    char gm[32], num[64];
    snprintf(gm, sizeof(gm), "%02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X", s.clock.grandmaster[0], s.clock.grandmaster[1],
             s.clock.grandmaster[2], s.clock.grandmaster[3], s.clock.grandmaster[4], s.clock.grandmaster[5],
             s.clock.grandmaster[6], s.clock.grandmaster[7]);
    const std::string domain = std::to_string(s.clock.domain);
    const std::string clock = "a=clock-domain:PTPv2 " + domain + "\r\n";
    const std::string ref = "a=ts-refclk:ptp=IEEE1588-2008:" + std::string(gm) + ":" + domain + "\r\n";
    /* The RTP timestamp of a sample is its count since the PTP epoch. */
    const std::string media_clock = "a=mediaclk:direct=0\r\n";
    /* Native DSD is named by its rate, as Merging's driver names it up to
     * DSD256, and has a payload type of its own. */
    const std::string pt = std::to_string(s.dsd_bytes ? s.dsd_payload_type : s.payload_type);
    const std::string coding = s.dsd_bytes ? "DSD" + std::to_string(64 * s.dsd_bytes) : "L24";

    snprintf(num, sizeof(num), "%llu %u", (unsigned long long)s.id, s.version);
    std::string t = "v=0\r\no=- " + std::string(num) + " IN IP4 " + ip(s.origin) + "\r\n"
                  + "s=" + s.name + "\r\nt=0 0\r\n";
    if (s.copies) t += "a=group:DUP primary secondary\r\n";
    t += clock + ref + media_clock;
    for (int copy = 0; copy < (s.copies ? 2 : 1); copy++) {
        const std::string group = ip(copy ? s.group2 : s.group);
        t += "m=audio " + std::to_string(s.port) + " RTP/AVP " + pt + "\r\n"
           + "c=IN IP4 " + group + "/" + std::to_string(std::max(s.ttl, 1)) + "\r\n"
           + "a=rtpmap:" + pt + " " + coding + "/" + std::to_string(s.rate_hz) + "/1\r\n"
           + "a=source-filter: incl IN IP4 " + group + " " + ip(copy ? s.origin2 : s.origin) + "\r\n"
           + clock + "a=sync-time:0\r\n" + ref + media_clock
           + "a=recvonly\r\n"
           + "a=ptime:" + ptime(s.frames, s.rate_hz) + "\r\n"
           + "a=framecount:" + std::to_string(s.frames) + "\r\n";
        if (s.copies) t += copy ? "a=mid:secondary\r\n" : "a=mid:primary\r\n";
    }
    return t;
}

std::string rtsp_path(const std::string &url)
{
    std::string p = url;
    const size_t scheme = p.find("://");
    if (scheme != std::string::npos) {
        const size_t slash = p.find('/', scheme + 3);
        p = slash == std::string::npos ? "/" : p.substr(slash);
    }
    std::string out;
    for (size_t i = 0; i < p.size(); i++) {
        unsigned v;
        if (p[i] == '%' && i + 2 < p.size() && isxdigit((unsigned char)p[i + 1])
            && isxdigit((unsigned char)p[i + 2]) && sscanf(p.substr(i + 1, 2).c_str(), "%x", &v) == 1) {
            out += (char)v;
            i += 2;
        } else {
            out += p[i];
        }
    }
    return out;
}

bool announcer::start(const tx_session &s, int frames, int port, const std::string &ptp_socket,
                      std::unique_ptr<dnssd> dns, const std::string &no_dns, std::string &err)
{
    iface_ = s.iface;
    no_dns_ = no_dns;
    ptp_socket_ = ptp_socket;
    dns_ = std::move(dns);
    const auto now = (uint64_t)time(nullptr);
    for (size_t i = 0; i < s.streams.size(); i++) {
        sdp_stream st;
        st.name = s.streams[i].name;
        st.id = now * 100 + i + 1;
        st.origin = s.if_addr;
        st.group = s.streams[i].group;
        st.group2 = s.streams[i].group2;
        st.origin2 = s.if_addr2;
        st.copies = s.copies;
        st.port = s.port;
        st.payload_type = s.payload_type;
        st.dsd_payload_type = s.dsd_payload_type;
        st.ttl = s.ttl;
        st.rate_hz = s.rate_hz;
        st.frames = frames;
        streams_.push_back(st);
    }
    also_.assign(streams_.size(), "");

    for (int i = 0; listen_fd_ < 0; i++) {
        const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) {
            err = std::string("socket: ") + strerror(errno);
            return false;
        }
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        /* A port that was asked for, then the usual ones, then any. */
        const int trying = port ? port : i < 16 ? FIRST_PORT + i : 0;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr = s.if_addr;
        a.sin_port = htons((uint16_t)trying);
        socklen_t len = sizeof(a);
        if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0 && listen(fd, 8) == 0
            && getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) == 0) {
            listen_fd_ = fd;
            port_ = ntohs(a.sin_port);
            break;
        }
        const int e = errno;
        close(fd);
        if (port || trying == 0 || e != EADDRINUSE) {
            err = "RTSP port " + std::to_string(trying) + ": " + strerror(e);
            return false;
        }
    }
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) {
        err = std::string("pipe: ") + strerror(errno);
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    stop_ = false;
    thread_ = std::thread([this] { run(); });
    return true;
}

void announcer::stop()
{
    if (!thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> g(lock_);
        stop_ = true;
    }
    (void)!write(wake_[1], "s", 1);
    thread_.join();
    dns_.reset();       /* before what its callbacks use */
    for (const client &c : clients_) close(c.fd);
    clients_.clear();
    close(listen_fd_);
    close(wake_[0]);
    close(wake_[1]);
    listen_fd_ = -1;
}

void announcer::rate_changed(int rate_hz, int frames, int dsd_bytes)
{
    {
        std::lock_guard<std::mutex> g(lock_);
        if (streams_.empty() || (streams_[0].rate_hz == rate_hz && streams_[0].frames == frames
                                 && streams_[0].dsd_bytes == dsd_bytes)) return;
        for (sdp_stream &s : streams_) {
            s.rate_hz = rate_hz;
            s.frames = frames;
            s.dsd_bytes = dsd_bytes;
            s.version++;
        }
    }
    if (thread_.joinable()) (void)!write(wake_[1], "c", 1);
}

bool announcer::put(int fd, const std::string &text)
{
    /* The answers are small; who does not take one whole is let go. */
    return send(fd, text.data(), text.size(), MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)text.size();
}

/* The SDP of the stream at this path, under the name it is announced by. */
std::string announcer::find(const std::string &path) const
{
    for (size_t i = 0; i < streams_.size(); i++) {
        if (path == "/by-name/" + streams_[i].name || path == "/by-id/" + std::to_string(i + 1)
            || (!also_[i].empty() && path == "/by-name/" + also_[i]))
            return text(i);
    }
    return "";
}

std::string announcer::text(size_t i) const
{
    sdp_stream s = streams_[i];
    if (!also_[i].empty()) s.name = also_[i];
    return sdp_text(s);
}

/* Answers one request; false if the client is to be let go. */
bool announcer::answer(client &c, const std::string &head)
{
    const size_t eol = head.find("\r\n");
    const std::string line = head.substr(0, eol);
    if (line.compare(0, 5, "RTSP/") == 0) return true;     /* its answer to an ANNOUNCE of ours */
    const size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
    if (sp1 == std::string::npos || sp2 == sp1 || line.compare(sp2 + 1, 5, "RTSP/") != 0) return false;
    const std::string method = line.substr(0, sp1);
    const std::string cseq = header(head, "cseq");
    const std::string tail = (cseq.empty() ? "" : "CSeq: " + cseq + "\r\n");

    if (method == "OPTIONS" || method == "GET_PARAMETER" || method == "TEARDOWN") {
        return put(c.fd, "RTSP/1.0 200 OK\r\n" + tail + "Public: DESCRIBE, OPTIONS, GET_PARAMETER, TEARDOWN\r\n\r\n");
    }
    if (method != "DESCRIBE") {
        return put(c.fd, "RTSP/1.0 405 Method Not Allowed\r\n" + tail
                             + "Allow: DESCRIBE, OPTIONS, GET_PARAMETER, TEARDOWN\r\n\r\n");
    }
    std::string sdp;
    bool clock;
    {
        std::lock_guard<std::mutex> g(lock_);
        sdp = find(rtsp_path(line.substr(sp1 + 1, sp2 - sp1 - 1)));
        clock = have_clock_;
    }
    if (sdp.empty()) return put(c.fd, "RTSP/1.0 404 Not Found\r\n" + tail + "\r\n");
    if (!clock) return put(c.fd, "RTSP/1.0 503 Service Unavailable\r\n" + tail + "\r\n");
    return put(c.fd, "RTSP/1.0 200 OK\r\n" + tail + "Content-Type: application/sdp\r\nContent-Length: "
                         + std::to_string(sdp.size()) + "\r\n\r\n" + sdp);
}

void announcer::read_from(client &c)
{
    char buf[2048];
    const ssize_t got = recv(c.fd, buf, sizeof(buf), MSG_DONTWAIT);
    bool keep = got > 0 || (got < 0 && (errno == EAGAIN || errno == EINTR));
    if (got > 0) c.in.append(buf, (size_t)got);
    while (keep) {
        const size_t end = c.in.find("\r\n\r\n");
        if (end == std::string::npos) {
            keep = c.in.size() <= MAX_REQUEST;
            break;
        }
        const std::string head = c.in.substr(0, end + 2);
        const size_t body = (size_t)strtoul(header(head, "content-length").c_str(), nullptr, 10);
        if (body > MAX_REQUEST) keep = false;
        else if (c.in.size() < end + 4 + body) break;
        else {
            c.in.erase(0, end + 4 + body);
            keep = answer(c, head);
        }
    }
    if (!keep) {
        close(c.fd);
        c.fd = -1;
    }
}

/* Asks ptp4l; a clock that is new or has changed is one more version. */
void announcer::look_at_clock()
{
    ptp_parent p;
    std::string err;
    if (!ptp_parent_ask(ptp_socket_, CLOCK_WAIT_MS, p, err)) {
        if (!have_clock_ && err != told_) {
            printf("ravenna-tx: the streams are not announced yet: their SDP needs PTP's grandmaster, and %s\n", err.c_str());
            fflush(stdout);
            told_ = err;
        }
        return;     /* the last one known stays */
    }
    bool news = false;
    {
        std::lock_guard<std::mutex> g(lock_);
        if (!have_clock_ || streams_.empty() || streams_[0].clock != p) {
            for (sdp_stream &s : streams_) {
                s.clock = p;
                s.version++;
            }
            news = have_clock_;
            have_clock_ = true;
        }
    }
    if (news) changed();
    if (published_) return;
    published_ = true;
    std::vector<std::string> names;
    for (const sdp_stream &s : streams_) names.push_back(s.name);    /* the names never change */
    printf("ravenna-tx: RTSP at port %d: DESCRIBE /by-name/NAME gives a stream's SDP\n", port_);
    if (dns_) {
        if (!dns_->publish(iface_, names, port_,
                [this](size_t i, const std::string &name) {
                    std::lock_guard<std::mutex> g(lock_);
                    if (i < also_.size()) also_[i] = name;
                },
                [](const std::string &text) {
                    printf("ravenna-tx: %s\n", text.c_str());
                    fflush(stdout);
                }, err))
            printf("ravenna-tx: the streams are not announced over Bonjour: %s\n", err.c_str());
    } else {
        printf("ravenna-tx: the streams are not announced over Bonjour: %s\n", no_dns_.c_str());
    }
    fflush(stdout);
}

/* Tells those who are connected what the streams are now. */
void announcer::changed()
{
    std::vector<std::pair<std::string, std::string>> all;
    {
        std::lock_guard<std::mutex> g(lock_);
        if (!have_clock_) return;
        for (size_t i = 0; i < streams_.size(); i++)
            all.emplace_back(also_[i].empty() ? streams_[i].name : also_[i], text(i));
    }
    for (client &c : clients_) {
        for (const auto &[name, sdp] : all) {
            std::string url;
            for (const char ch : name) {
                char hex[8];
                if (isalnum((unsigned char)ch) || strchr("-_.~", ch)) url += ch;
                else {
                    snprintf(hex, sizeof(hex), "%%%02X", (unsigned)(unsigned char)ch);
                    url += hex;
                }
            }
            if (!put(c.fd, "ANNOUNCE rtsp://" + ip(streams_[0].origin) + ":" + std::to_string(port_) + "/by-name/" + url
                               + " RTSP/1.0\r\nCSeq: " + std::to_string(++cseq_)
                               + "\r\nContent-Type: application/sdp\r\nContent-Length: " + std::to_string(sdp.size())
                               + "\r\n\r\n" + sdp)) {
                close(c.fd);
                c.fd = -1;
                break;
            }
        }
    }
}

void announcer::run()
{
    timespec last{};
    bool first = true;
    for (;;) {
        {
            std::lock_guard<std::mutex> g(lock_);
            if (stop_) return;
        }
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const long since = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
        if (first || since >= CLOCK_EVERY_MS) {
            look_at_clock();
            clock_gettime(CLOCK_MONOTONIC, &last);
            first = false;
        }
        clients_.erase(std::remove_if(clients_.begin(), clients_.end(), [](const client &c) { return c.fd < 0; }),
                       clients_.end());
        std::vector<pollfd> fds{{listen_fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        for (const client &c : clients_) fds.push_back({c.fd, POLLIN, 0});
        if (poll(fds.data(), fds.size(), CLOCK_EVERY_MS / 4) <= 0) continue;
        for (size_t i = 2; i < fds.size(); i++)
            if (fds[i].revents) read_from(clients_[i - 2]);
        if (fds[1].revents) {
            char b[16];
            while (read(wake_[0], b, sizeof(b)) > 0) {}
            changed();
        }
        if (fds[0].revents) {
            const int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd >= 0 && clients_.size() >= MAX_CLIENTS) close(fd);
            else if (fd >= 0) clients_.push_back({fd, ""});
        }
    }
}
