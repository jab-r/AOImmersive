/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The announcements for Ravenna equipment, without Bonjour: what the SDP
 * says, and an RTSP client that asks for it while something that answers as
 * ptp4l does names one grandmaster and then another. */
#include "announce.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

static int failed;

static void check(const char *what, bool ok)
{
    printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    failed |= !ok;
}

static bool has(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

/* Answers GET PARENT_DATA_SET as ptp4l does, in domain 3. */
struct fake_ptp4l {
    std::string path;
    int fd = -1;
    std::atomic<bool> stop{false};
    std::atomic<int> last{0x56};     /* the grandmaster's last byte */
    std::thread thread;

    void start()
    {
        path = "/tmp/announce-test-" + std::to_string(getpid());
        unlink(path.c_str());
        fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", path.c_str());
        if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) perror("bind");
        thread = std::thread([this] {
            while (!stop.load()) {
                pollfd pf{fd, POLLIN, 0};
                if (poll(&pf, 1, 50) <= 0) continue;
                uint8_t in[256], out[128] = {};
                sockaddr_un from{};
                socklen_t len = sizeof(from);
                const ssize_t got = recvfrom(fd, in, sizeof(in), 0, reinterpret_cast<sockaddr *>(&from), &len);
                if (got < 54 || in[0] != 0x0D || (in[46] & 0x0F) != 0 || in[52] != 0x20 || in[53] != 0x02) continue;
                memcpy(out, in, 48);
                out[2] = 0;
                out[3] = 86;
                out[4] = 3;
                out[46] = 2;            /* RESPONSE */
                out[48] = 0;
                out[49] = 1;
                out[51] = 34;
                out[52] = 0x20;
                out[53] = 0x02;
                const uint8_t gm[8] = {0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, (uint8_t)last.load()};
                memcpy(out + 54 + 24, gm, 8);
                sendto(fd, out, 86, 0, reinterpret_cast<sockaddr *>(&from), len);
            }
        });
    }

    ~fake_ptp4l()
    {
        stop.store(true);
        if (thread.joinable()) thread.join();
        if (fd >= 0) close(fd);
        unlink(path.c_str());
    }
};

static int dial(int port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) perror("connect");
    return fd;
}

/* One whole RTSP message with its body, or "" after `ms`. */
static std::string message(int fd, std::string &held, int ms = 1000)
{
    for (;;) {
        const size_t end = held.find("\r\n\r\n");
        if (end != std::string::npos) {
            size_t body = 0;
            const size_t cl = held.find("Content-Length: ");
            if (cl != std::string::npos && cl < end) body = strtoul(held.c_str() + cl + 16, nullptr, 10);
            if (held.size() >= end + 4 + body) {
                const std::string m = held.substr(0, end + 4 + body);
                held.erase(0, end + 4 + body);
                return m;
            }
        }
        pollfd pf{fd, POLLIN, 0};
        char buf[4096];
        if (poll(&pf, 1, ms) <= 0) return "";
        const ssize_t got = recv(fd, buf, sizeof(buf), 0);
        if (got <= 0) return "";
        held.append(buf, (size_t)got);
    }
}

static std::string ask(int fd, std::string &held, const std::string &request)
{
    if (send(fd, request.data(), request.size(), MSG_NOSIGNAL) < 0) return "";
    return message(fd, held);
}

static void test_ptp()
{
    printf("what ptp4l is asked and answers\n");
    uint8_t msg[128];
    const size_t n = ptp_parent_request(msg, sizeof(msg), 0x1234);
    check("the request is a management GET of PARENT_DATA_SET", n == 54 && msg[0] == 0x0D && msg[3] == 54
          && msg[30] == 0x12 && msg[31] == 0x34 && msg[46] == 0 && msg[52] == 0x20 && msg[53] == 0x02);
    ptp_parent p;
    check("a request is no answer", !ptp_parent_parse(msg, n, p));
    uint8_t r[86] = {};
    memcpy(r, msg, 54);
    r[4] = 7;
    r[46] = 2;
    r[51] = 34;
    for (int i = 0; i < 8; i++) r[54 + 24 + i] = (uint8_t)(0xA0 + i);
    check("an answer gives the grandmaster and the domain", ptp_parent_parse(r, sizeof(r), p) && p.domain == 7
          && p.grandmaster[0] == 0xA0 && p.grandmaster[7] == 0xA7);
    check("a short one does not", !ptp_parent_parse(r, 80, p));
    r[53] = 0x00;
    check("nor one about something else", !ptp_parent_parse(r, sizeof(r), p));
    std::string err;
    check("nobody at the socket: said, within the time allowed",
          !ptp_parent_ask("/tmp/announce-test-nobody", 100, p, err) && has(err, "/tmp/announce-test-nobody"));
}

static sdp_stream stream()
{
    sdp_stream s;
    s.name = "AOImmersive ravenna 01 L";
    s.id = 170000000001ull;
    s.version = 2;
    inet_pton(AF_INET, "10.0.0.5", &s.origin);
    inet_pton(AF_INET, "239.69.1.10", &s.group);
    const uint8_t gm[8] = {0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, 0x56};
    memcpy(s.clock.grandmaster, gm, 8);
    return s;
}

static void test_sdp()
{
    printf("what the SDP says\n");
    sdp_stream s = stream();
    std::string t = sdp_text(s);
    check("origin, name and no end of the session",
          has(t, "v=0\r\no=- 170000000001 2 IN IP4 10.0.0.5\r\ns=AOImmersive ravenna 01 L\r\nt=0 0\r\n"));
    check("one mono L24 stream at its group and port",
          has(t, "m=audio 5004 RTP/AVP 98\r\nc=IN IP4 239.69.1.10/15\r\na=rtpmap:98 L24/48000/1\r\n"));
    check("from this sender only", has(t, "a=source-filter: incl IN IP4 239.69.1.10 10.0.0.5\r\n"));
    check("the grandmaster and domain, for the session and the stream",
          has(t, "t=0 0\r\na=clock-domain:PTPv2 0\r\na=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0\r\n")
          && has(t, "a=sync-time:0\r\na=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0\r\na=mediaclk:direct=0\r\n"));
    check("1 ms packets of 48 samples, to be received", has(t, "a=recvonly\r\na=ptime:1\r\na=framecount:48\r\n"));
    check("no second stream", !has(t, "a=group") && !has(t, "a=mid") && t.find("m=audio") == t.rfind("m=audio"));

    s.rate_hz = 44100;
    t = sdp_text(s);
    check("44.1 kHz: 48 samples are 1.09 ms", has(t, "L24/44100/1") && has(t, "a=ptime:1.09\r\na=framecount:48\r\n"));
    s.rate_hz = 768000;
    s.frames = 384;
    check("768 kHz: 384 samples are 0.5 ms", has(sdp_text(s), "a=ptime:0.5\r\na=framecount:384\r\n"));
    s.ttl = 0;
    s.clock.domain = 3;
    t = sdp_text(s);
    check("another domain; a TTL of 0 is written as 1", has(t, "239.69.1.10/1\r\n") && has(t, "PTPv2 3\r\n") && has(t, "-56:3\r\n"));

    s = stream();
    s.copies = true;
    inet_pton(AF_INET, "239.70.1.10", &s.group2);
    inet_pton(AF_INET, "10.1.0.5", &s.origin2);
    t = sdp_text(s);
    check("copies: two streams that are the same one",
          has(t, "a=group:DUP primary secondary\r\n") && has(t, "a=mid:primary\r\nm=audio 5004")
          && has(t, "c=IN IP4 239.70.1.10/15\r\n") && has(t, "a=source-filter: incl IN IP4 239.70.1.10 10.1.0.5\r\n")
          && t.compare(t.size() - 17, 17, "a=mid:secondary\r\n") == 0);

    check("the path of a URL, decoded", rtsp_path("rtsp://10.0.0.5:8554/by-name/A%20B%2f1") == "/by-name/A B/1"
          && rtsp_path("/by-id/2") == "/by-id/2" && rtsp_path("rtsp://host") == "/" && rtsp_path("/a%2") == "/a%2");
}

static void test_rtsp()
{
    printf("an RTSP client asks\n");
    tx_session s;
    s.iface = "lo";
    inet_pton(AF_INET, "127.0.0.1", &s.if_addr);
    s.rate_hz = 48000;
    s.port = 5004;
    s.payload_type = 98;
    s.ttl = 15;
    for (int i = 0; i < 2; i++) {
        tx_stream st;
        st.name = i ? "AOImmersive ravenna 02 R" : "AOImmersive ravenna 01 L";
        st.group.s_addr = htonl(0xEF45010Au + (uint32_t)i);
        st.group2.s_addr = 0;
        s.streams.push_back(st);
    }
    fake_ptp4l ptp;
    ptp.path = "/tmp/announce-test-" + std::to_string(getpid());
    announcer a;
    std::string err;
    check("it starts", a.start(s, 48, 0, ptp.path, nullptr, "not in this test", err) && a.port() > 0);
    announcer b;
    check("a second one takes another port", b.start(s, 48, 0, ptp.path, nullptr, "", err) && b.port() != a.port());
    b.stop();

    const int fd = dial(a.port());
    std::string held;
    const std::string url = "rtsp://127.0.0.1:" + std::to_string(a.port());
    const std::string left = "DESCRIBE " + url + "/by-name/AOImmersive%20ravenna%2001%20L RTSP/1.0\r\nCSeq: 7\r\nAccept: application/sdp\r\n\r\n";
    std::string r = ask(fd, held, left);
    check("before ptp4l has answered: 503, not an SDP without its clock",
          has(r, "RTSP/1.0 503 ") && has(r, "CSeq: 7\r\n") && !has(r, "v=0"));
    ptp.start();
    for (int i = 0; i < 40 && !has(r, " 200 "); i++) {
        usleep(100000);
        r = ask(fd, held, left);
    }
    check("after: the SDP of the stream by its name",
          has(r, "RTSP/1.0 200 OK\r\nCSeq: 7\r\nContent-Type: application/sdp\r\nContent-Length: ")
          && has(r, "s=AOImmersive ravenna 01 L\r\n") && has(r, "c=IN IP4 239.69.1.10/15\r\n")
          && has(r, "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:3\r\n") && has(r, "IN IP4 127.0.0.1\r\n"));
    r = ask(fd, held, "DESCRIBE /by-id/2 RTSP/1.0\r\ncseq: 8\r\n\r\n");
    check("and of the other by its number", has(r, " 200 OK\r\nCSeq: 8\r\n") && has(r, "s=AOImmersive ravenna 02 R\r\n")
          && has(r, "c=IN IP4 239.69.1.11/15\r\n"));
    check("a stream that is not there: 404", has(ask(fd, held, "DESCRIBE " + url + "/by-name/Other RTSP/1.0\r\nCSeq: 9\r\n\r\n"),
                                                 "RTSP/1.0 404 Not Found\r\nCSeq: 9\r\n"));
    check("OPTIONS", has(ask(fd, held, "OPTIONS * RTSP/1.0\r\nCSeq: 10\r\n\r\n"), "RTSP/1.0 200 OK\r\nCSeq: 10\r\nPublic: DESCRIBE"));
    check("SETUP is not for streams anyone may join: 405",
          has(ask(fd, held, "SETUP " + url + "/by-id/1 RTSP/1.0\r\nCSeq: 11\r\nTransport: RTP/AVP\r\n\r\n"), "RTSP/1.0 405 "));
    const std::string two = "OPTIONS * RTSP/1.0\r\nCSeq: 12\r\n\r\nGET_PARAMETER " + url + " RTSP/1.0\r\nCSeq: 13\r\nContent-Length: 4\r\n\r\nabcd";
    r = ask(fd, held, two);
    check("two requests at once, one with a body", has(r, "CSeq: 12\r\n") && has(message(fd, held), "CSeq: 13\r\n"));

    a.rate_changed(96000, 96);
    r = message(fd, held, 2000);
    const std::string r2 = message(fd, held, 2000);
    check("another rate: those connected are sent the new SDP of every stream",
          has(r, "ANNOUNCE " + url + "/by-name/AOImmersive%20ravenna%2001%20L RTSP/1.0\r\nCSeq: ") && has(r, "L24/96000/1\r\n")
          && has(r, "a=framecount:96\r\n") && has(r2, "ravenna%2002%20R RTSP/1.0") && has(r2, "L24/96000/1\r\n"));
    r = ask(fd, held, "RTSP/1.0 200 OK\r\nCSeq: 1\r\n\r\n" + left);
    check("its answer to that is taken for one; the version went up", has(r, " 200 OK\r\nCSeq: 7\r\n") && has(r, "L24/96000/1"));
    a.rate_changed(96000, 96);
    check("the same rate again: nothing", message(fd, held, 300).empty());

    ptp.last.store(0x99);
    r = message(fd, held, 4000);
    check("another grandmaster: sent as well", has(r, "ANNOUNCE ") && has(r, "FE-12-34-99:3\r\n"));
    (void)message(fd, held, 500);

    const int fd2 = dial(a.port());
    std::string held2;
    const std::string junk(10000, 'x');
    check("a client that sends no request is let go", ask(fd2, held2, junk).empty());
    close(fd2);
    check("and the first is still served", has(ask(fd, held, "OPTIONS * RTSP/1.0\r\nCSeq: 20\r\n\r\n"), "CSeq: 20\r\n"));
    close(fd);
    a.stop();
    check("stopped: nobody listens", [&] {
        const int f = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons((uint16_t)a.port());
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool refused = connect(f, reinterpret_cast<sockaddr *>(&to), sizeof(to)) != 0;
        close(f);
        return refused;
    }());
}

int main()
{
    test_ptp();
    test_sdp();
    test_rtsp();
    printf(failed ? "announce-test: FAILED\n" : "announce-test: ALL PASS\n");
    return failed;
}
