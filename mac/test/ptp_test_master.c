/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ptp-test-master: a minimal PTPv2 grandmaster for testing ravenna-tx on one
 * Mac. Two-step, end-to-end, software timestamps. Not for real use.
 *
 * Packets have TTL 0, so nothing leaves the machine. */

#include "test_clock.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static double g_ppm;
static int g_domain;
static const uint8_t g_id[8] = { 2, 0, 0, 0xFF, 0xFE, 0xAE, 0x67, 1 };

static void put(uint8_t *p, uint64_t v, int n)
{
    while (n--) { p[n] = (uint8_t)v; v >>= 8; }
}

static void put_ts(uint8_t *p, uint64_t ns)
{
    put(p, ns / 1000000000ull, 6);
    put(p + 6, ns % 1000000000ull, 4);
}

static void header(uint8_t *m, int type, int len, int flags, uint16_t seq, int log_int)
{
    memset(m, 0, (size_t)len);
    m[0] = (uint8_t)type;
    m[1] = 2;
    put(m + 2, (uint64_t)len, 2);
    m[4] = (uint8_t)g_domain;
    put(m + 6, (uint64_t)flags, 2);
    memcpy(m + 20, g_id, 8);
    put(m + 28, 1, 2);
    put(m + 30, seq, 2);
    m[33] = (uint8_t)log_int;
}

static int open_port(struct in_addr ifa, int port)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    const int one = 1;
    const unsigned char ttl = 0, loop = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    struct ip_mreq mr = { .imr_interface = ifa };
    inet_pton(AF_INET, "224.0.1.129", &mr.imr_multiaddr);
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one))
        || setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one))
        || bind(fd, (struct sockaddr *)&a, sizeof(a))
        || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr))
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa))
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl))
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop))) {
        perror("ptp-test-master: socket");
        exit(1);
    }
    return fd;
}

static void mcast(int fd, int port, const uint8_t *m, size_t len)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "224.0.1.129", &a.sin_addr);
    if (sendto(fd, m, len, 0, (struct sockaddr *)&a, sizeof(a)) < 0) perror("sendto");
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: ptp-test-master IFACE DOMAIN PPM [STEP_AFTER_S STEP_MS]\n");
        return 2;
    }
    g_domain = atoi(argv[2]);
    g_ppm = atof(argv[3]);
    const double step_after = argc > 5 ? atof(argv[4]) : 0;
    const double step_ms = argc > 5 ? atof(argv[5]) : 0;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, argv[1], sizeof(ifr.ifr_name));
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (ioctl(s, SIOCGIFADDR, &ifr) != 0) { perror(argv[1]); return 1; }
    close(s);
    const struct in_addr ifa = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
    const int ev = open_port(ifa, 319), gen = open_port(ifa, 320);

    const uint64_t start = test_host_ns();
    uint64_t next = start, reqs = 0, t_log = start;
    uint16_t seq = 0, aseq = 0;
    uint64_t jump = 0;
    uint8_t m[128];
    for (;;) {
        uint64_t now = test_host_ns();
        if (step_after > 0 && !jump && (double)(now - start) * 1e-9 > step_after)
            jump = (uint64_t)(step_ms * 1e6);
        if (now >= next) {
            next += 125000000;
            if (seq % 8 == 0) {
                header(m, 0xB, 64, 0x0008, aseq++, 0);
                put(m + 44, 37, 2);
                m[47] = 100;
                m[48] = 6; m[49] = 0x21; put(m + 50, 0x4E5D, 2);
                m[52] = 100;
                memcpy(m + 53, g_id, 8);
                m[63] = 0x20;
                mcast(gen, 320, m, 64);
            }
            header(m, 0, 44, 0x0200, seq, -3);
            const uint64_t t1 = test_ptp_ns(test_host_ns(), g_ppm) + jump;
            mcast(ev, 319, m, 44);
            header(m, 8, 44, 0, seq, -3);
            m[32] = 2;
            put_ts(m + 34, t1);
            mcast(gen, 320, m, 44);
            seq++;
        }
        struct pollfd pf[2] = { { ev, POLLIN, 0 }, { gen, POLLIN, 0 } };
        now = test_host_ns();
        poll(pf, 2, next > now ? (int)((next - now) / 1000000) + 1 : 0);
        if (pf[0].revents & POLLIN) {
            uint8_t r[256];
            const ssize_t n = recv(ev, r, sizeof(r), 0);
            const uint64_t t4 = test_ptp_ns(test_host_ns(), g_ppm) + jump;
            if (n >= 44 && (r[0] & 0xF) == 1 && r[4] == g_domain) {
                header(m, 9, 54, 0, (uint16_t)(r[30] << 8 | r[31]), 0);
                m[32] = 3;
                put_ts(m + 34, t4);
                memcpy(m + 44, r + 20, 10);
                mcast(gen, 320, m, 54);
                reqs++;
            }
        }
        if (pf[1].revents & POLLIN) recv(gen, m, sizeof(m), 0);
        if (test_host_ns() - t_log > 10000000000ull) {
            t_log = test_host_ns();
            printf("ptp-test-master: syncs=%u delay requests answered=%llu\n", seq, reqs);
            fflush(stdout);
        }
    }
}
