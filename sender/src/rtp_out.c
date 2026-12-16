/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "rtp_out.h"

#include "rtp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

int rtp_out_open(struct rtp_out *o, const struct rtp_out_cfg *cfg)
{
    memset(o, 0, sizeof(*o));
    o->fd = -1;
    if (cfg->channels < 1 || cfg->channels > RTP_OUT_MAX_CH
        || cfg->frames < 1 || cfg->frames > RTP_OUT_MAX_FRAMES) {
        errno = EINVAL;
        return -1;
    }
    o->channels = cfg->channels;
    o->frames = cfg->frames;
    o->payload_type = (uint8_t)cfg->payload_type;

    o->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (o->fd < 0) return -1;

    const unsigned char ttl = (unsigned char)cfg->ttl;
    const unsigned char loop = cfg->loopback ? 1 : 0;
    const int tos = cfg->dscp << 2;
    const int sndbuf = 1 << 20;
    if (setsockopt(o->fd, IPPROTO_IP, IP_MULTICAST_IF, &cfg->if_addr, sizeof(cfg->if_addr)) != 0
        || setsockopt(o->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) != 0
        || setsockopt(o->fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) != 0
        || setsockopt(o->fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0
        || setsockopt(o->fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
        rtp_out_close(o);
        return -1;
    }
    /* Bind to the interface's address so the packets carry it as source. */
    struct sockaddr_in src;
    memset(&src, 0, sizeof(src));
    src.sin_family = AF_INET;
    src.sin_addr = cfg->if_addr;
    if (bind(o->fd, (struct sockaddr *)&src, sizeof(src)) != 0) {
        rtp_out_close(o);
        return -1;
    }

    for (int i = 0; i < o->channels; i++) {
        o->dst[i].sin_family = AF_INET;
        o->dst[i].sin_port = htons((uint16_t)cfg->port);
        o->dst[i].sin_addr.s_addr = htonl(ntohl(cfg->first_group.s_addr) + (uint32_t)i);
    }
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
    if (o->fd >= 0) close(o->fd);
    o->fd = -1;
    errno = e;
}

void rtp_out_send(struct rtp_out *o, uint32_t timestamp,
                  const uint8_t (*payload)[RTP_OUT_MAX_FRAMES * 3])
{
    for (int i = 0; i < o->channels; i++) {
        struct rtp_hdr h;
        rtp_hdr_build(&h, o->payload_type, o->seq, timestamp, o->ssrc[i]);
        struct iovec iov[2] = {
            { &h, sizeof(h) },
            { (void *)(uintptr_t)payload[i], (size_t)o->frames * 3u },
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
    }
    o->seq++;
}
