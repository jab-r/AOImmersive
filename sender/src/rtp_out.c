/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rtp_out.h"

#include "dsd_wire.h"
#include "rtp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

/* A socket that sends from this interface, or -1 with errno set. */
static int open_socket(const struct rtp_out_cfg *cfg, struct in_addr if_addr)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    const unsigned char ttl = (unsigned char)cfg->ttl;
    const unsigned char loop = cfg->loopback ? 1 : 0;
    const int tos = cfg->dscp << 2;
    const int sndbuf = 1 << 20;
    /* Bound to the interface's address, so the packets carry it as source. */
    struct sockaddr_in src;
    memset(&src, 0, sizeof(src));
    src.sin_family = AF_INET;
    src.sin_addr = if_addr;
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &if_addr, sizeof(if_addr)) != 0
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) != 0
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) != 0
        || setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0
        || setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0
        || bind(fd, (struct sockaddr *)&src, sizeof(src)) != 0) {
        const int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

#ifdef __linux__
/* Linux looks at the TTL of a multicast packet only on the packet's way to a
 * member of its group on this machine. With no such member, a packet with
 * TTL 0 goes out of the interface like any other, and every machine on that
 * network gets it; measured on Linux 6.8. (BSD and macOS drop it on the way
 * out, member or not.) So, for TTL 0 to keep packets on this machine, be a
 * member of every group on the interface they are sent from: on sockets that
 * are bound to nothing and therefore get none of the packets.
 * Returns 0, or -1 with errno set. */
static int stay_home(struct rtp_out *o, const struct sockaddr_in *dst, struct in_addr if_addr)
{
    int n = 0;
    for (int i = 0; i < o->channels; i++) {
        if (!IN_MULTICAST(ntohl(dst[i].sin_addr.s_addr))) continue;
        if (n++ % RTP_OUT_HOME_GROUPS == 0) {
            if (o->homes == RTP_OUT_HOMES) {
                errno = ENOBUFS;
                return -1;
            }
            const int fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) return -1;
            o->home[o->homes++] = fd;
        }
        struct ip_mreq m;
        memset(&m, 0, sizeof(m));
        m.imr_multiaddr = dst[i].sin_addr;
        m.imr_interface = if_addr;
        if (setsockopt(o->home[o->homes - 1], IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) != 0) return -1;
    }
    return 0;
}
#endif

int rtp_out_open(struct rtp_out *o, const struct rtp_out_cfg *cfg)
{
    memset(o, 0, sizeof(*o));
    o->fd = o->fd2 = -1;
    if (cfg->channels < 1 || cfg->channels > RTP_OUT_MAX_CH
        || cfg->frames < 1 || cfg->frames > RTP_OUT_MAX_FRAMES) {
        errno = EINVAL;
        return -1;
    }
    o->channels = cfg->channels;
    o->frames = cfg->frames;
    o->payload_type = (uint8_t)cfg->payload_type;
    o->dsd_payload_type = (uint8_t)cfg->dsd_payload_type;

    o->fd = open_socket(cfg, cfg->if_addr);
    if (o->fd < 0) return -1;
    if (cfg->copies && cfg->if_addr2.s_addr != 0 && cfg->if_addr2.s_addr != cfg->if_addr.s_addr) {
        o->fd2 = open_socket(cfg, cfg->if_addr2);
        if (o->fd2 < 0) {
            rtp_out_close(o);
            return -1;
        }
    } else if (cfg->copies) {
        o->fd2 = o->fd;
    }

    for (int i = 0; i < o->channels; i++) {
        o->dst[i].sin_family = AF_INET;
        o->dst[i].sin_port = htons((uint16_t)cfg->port);
        o->dst[i].sin_addr.s_addr = htonl(ntohl(cfg->first_group.s_addr) + (uint32_t)i);
        o->dst2[i] = o->dst[i];
        o->dst2[i].sin_addr.s_addr = htonl(ntohl(cfg->first_group2.s_addr) + (uint32_t)i);
    }
#ifdef __linux__
    /* If the packets cannot be kept here, they are not sent: the caller asked for that. */
    if (cfg->ttl == 0
        && (stay_home(o, o->dst, cfg->if_addr) != 0
            || (o->fd2 >= 0 && stay_home(o, o->dst2, o->fd2 != o->fd ? cfg->if_addr2 : cfg->if_addr) != 0))) {
        rtp_out_close(o);
        return -1;
    }
#endif
    if (getentropy(o->ssrc, (size_t)o->channels * sizeof(o->ssrc[0])) != 0
        || getentropy(&o->seq, sizeof(o->seq)) != 0) {
        rtp_out_close(o);
        return -1;
    }
    return 0;
}

void rtp_out_close(struct rtp_out *o)
{
    const int e = errno;
    if (o->fd2 >= 0 && o->fd2 != o->fd) close(o->fd2);
    if (o->fd >= 0) close(o->fd);
    o->fd = o->fd2 = -1;
    while (o->homes > 0) close(o->home[--o->homes]);
    errno = e;
}

/* One channel's packet, and its copy. */
static void send_one(struct rtp_out *o, int i, uint8_t payload_type, uint32_t timestamp, const uint8_t *data,
                     size_t len)
{
    struct rtp_hdr h;
    rtp_hdr_build(&h, payload_type, o->seq, timestamp, o->ssrc[i]);
    struct iovec iov[2] = {
        { &h, sizeof(h) },
        { (void *)(uintptr_t)data, len },
    };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_name = &o->dst[i];
    m.msg_namelen = sizeof(o->dst[i]);
    m.msg_iov = iov;
    m.msg_iovlen = 2;
    if (sendmsg(o->fd, &m, MSG_DONTWAIT) < 0) {
        o->send_errors++;
        o->last_errno = errno;
    }
    if (o->fd2 < 0) return;
    m.msg_name = &o->dst2[i];
    if (sendmsg(o->fd2, &m, MSG_DONTWAIT) < 0) {
        o->copy_errors++;
        o->copy_errno = errno;
    }
}

void rtp_out_send(struct rtp_out *o, uint32_t timestamp,
                  const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3])
{
    for (int i = 0; i < o->channels; i++)
        send_one(o, i, o->payload_type, timestamp, payload[i], (size_t)o->frames * 3u);
    o->seq++;
}

void rtp_out_send_dsd(struct rtp_out *o, uint32_t timestamp,
                      const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3])
{
    uint8_t dsd[RTP_OUT_MAX_FRAMES * 2];
    for (int i = 0; i < o->channels; i++) {
        dsd_wire_from_dop(payload[i], (size_t)o->frames, 3, dsd, 1);
        send_one(o, i, o->dsd_payload_type, timestamp, dsd, (size_t)o->frames * 2u);
    }
    o->seq++;
}
