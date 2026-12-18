/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rx_socket.h"

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RCVBUF (8 << 20)     /* half a second of DSD512, counted as Linux does */
#define ENOUGH (1 << 20)     /* for a burst after a pause of the network */

/* Wi-Fi delivers in bursts, and what does not fit until it is read is lost.
 * Linux gives as much as net.core.rmem_max allows, which is little. */
static void set_rcvbuf(int fd)
{
    static int told;
    const int want = RCVBUF;
    int got = 0;
    socklen_t len = sizeof(got);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
    if (told || getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &len) != 0 || got >= ENOUGH) return;
    told = 1;
    fprintf(stderr, "ravenna-rx: the system holds only %d kB of incoming packets, too little for bursts at "
                    "high rates; install-rx.sh raises that, or: sysctl -w net.core.rmem_max=%d\n",
            got / 1024, RCVBUF);
}

int rx_groups_parse(struct rx_socket *s, const char *list)
{
    s->groups = 0;
    for (const char *p = list; ; ) {
        char one[INET_ADDRSTRLEN];
        const size_t n = strcspn(p, ",");
        if (n == 0 || n >= sizeof(one) || s->groups == RX_MAX_GROUPS) return -1;
        memcpy(one, p, n);
        one[n] = 0;
        struct in_addr *g = &s->group[s->groups];
        if (inet_pton(AF_INET, one, g) != 1 || !IN_MULTICAST(ntohl(g->s_addr))) return -1;
        s->groups++;
        if (p[n] == 0) return 0;
        p += n + 1;
    }
}

/* Have the kernel note when each packet arrives, so that it does not matter
 * when this program gets round to reading it. */
static void want_arrival_times(int fd)
{
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one));
}

int rx_socket_open_from(struct rx_socket *s, const char *host, int port, char *why, size_t why_len)
{
    char name[256], service[8];
    const char *colon = strrchr(host, ':');
    const size_t n = colon ? (size_t)(colon - host) : strlen(host);
    if (n == 0 || n >= sizeof(name)) {
        snprintf(why, why_len, "bad name");
        return -1;
    }
    memcpy(name, host, n);
    name[n] = 0;
    snprintf(service, sizeof(service), "%d", colon ? atoi(colon + 1) & 0xFFFF : port);

    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    const int e = getaddrinfo(name, service, &hints, &ai);
    if (e != 0) {
        snprintf(why, why_len, "%s", gai_strerror(e));
        return -1;
    }
    /* Connected, the socket takes packets from this sender only. */
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    const int tos = 34 << 2;
    if (fd < 0 || connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        snprintf(why, why_len, "%s", strerror(errno));
        if (fd >= 0) close(fd);
        freeaddrinfo(ai);
        return -1;
    }
    freeaddrinfo(ai);
    set_rcvbuf(fd);
    setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    want_arrival_times(fd);
    if (s->from) close(s->fd);
    s->fd = fd;
    s->from = 1;
    return 0;
}

int rx_socket_open(struct rx_socket *s, const char *iface, int port)
{
    const unsigned ifindex = if_nametoindex(iface);
    if (ifindex == 0) {
        fprintf(stderr, "ravenna-rx: no such interface: %s\n", iface);
        return -1;
    }
    s->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s->fd < 0) {
        perror("socket");
        return -1;
    }
    const int one = 1, zero = 0;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Room for every stream's packets while playout waits for its start. */
    set_rcvbuf(s->fd);
    /* Linux otherwise delivers groups that other programs joined, such as a
     * second ravenna-rx on this machine. */
    if (setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof(zero)) < 0 ||
        setsockopt(s->fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one)) < 0) {
        perror("setsockopt");
        return -1;
    }
    want_arrival_times(s->fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(s->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return -1;
    }
    for (int i = 0; i < s->groups; i++) {
        int again = 0;
        for (int k = 0; k < i; k++) again |= s->group[k].s_addr == s->group[i].s_addr;
        if (again) continue;
        struct ip_mreqn mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr = s->group[i];
        mreq.imr_ifindex = (int)ifindex;
        if (setsockopt(s->fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
            perror("setsockopt(IP_ADD_MEMBERSHIP)");
            if (i >= 20)
                fprintf(stderr, "  (more than 20 groups need a higher "
                                "net.ipv4.igmp_max_memberships)\n");
            return -1;
        }
    }
    return 0;
}

static int64_t clock_ns(clockid_t id)
{
    struct timespec t;
    clock_gettime(id, &t);
    return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
}

ssize_t rx_socket_recv(struct rx_socket *s, uint8_t *buf, size_t len, struct in_addr *to,
                       uint64_t *at_ns)
{
    union {
        struct cmsghdr align;
        char           buf[CMSG_SPACE(sizeof(struct in_pktinfo)) + CMSG_SPACE(sizeof(struct timespec))];
    } ctl;
    struct iovec iov = { buf, len };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl.buf;
    m.msg_controllen = sizeof(ctl.buf);
    const ssize_t n = recvmsg(s->fd, &m, MSG_DONTWAIT);
    to->s_addr = 0;
    if (n < 0) return n;
    const int64_t mono = clock_ns(CLOCK_MONOTONIC_RAW);
    *at_ns = (uint64_t)mono;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi;
            memcpy(&pi, CMSG_DATA(c), sizeof(pi));
            *to = pi.ipi_addr;
        }
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
            /* On CLOCK_REALTIME; what counts is how long ago it was. */
            struct timespec t;
            memcpy(&t, CMSG_DATA(c), sizeof(t));
            const int64_t ago = clock_ns(CLOCK_REALTIME)
                - ((int64_t)t.tv_sec * 1000000000ll + t.tv_nsec);
            if (ago > 0 && ago < 1000000000ll) *at_ns = (uint64_t)(mono - ago);
        }
    }
    return n;
}
