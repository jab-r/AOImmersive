/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rx_socket.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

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
    const int one = 1, zero = 0, rcvbuf = 1 << 20;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Room for every stream's packets while playout waits for its start. */
    setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    /* Linux otherwise delivers groups that other programs joined, such as a
     * second ravenna-rx on this machine. */
    if (setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof(zero)) < 0 ||
        setsockopt(s->fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one)) < 0) {
        perror("setsockopt");
        return -1;
    }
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

ssize_t rx_socket_recv(struct rx_socket *s, uint8_t *buf, size_t len, struct in_addr *to)
{
    union {
        struct cmsghdr align;
        char           buf[CMSG_SPACE(sizeof(struct in_pktinfo))];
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
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi;
            memcpy(&pi, CMSG_DATA(c), sizeof(pi));
            *to = pi.ipi_addr;
        }
    }
    return n;
}
