/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Loaded into ravenna-tx by the loopback test only. RAVENNAKIT turns
 * multicast loopback off on its PTP sockets, which is right in normal use
 * but hides its delay requests from a test grandmaster on the same Mac.
 * This turns loopback on and sets TTL 0, so nothing leaves the machine. */

#include <netinet/in.h>
#include <sys/socket.h>

static int shim_setsockopt(int fd, int level, int name, const void *val, socklen_t len)
{
    const unsigned char on = 1, zero = 0;
    if (level == IPPROTO_IP && name == IP_MULTICAST_LOOP) {
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &zero, sizeof(zero));
        return setsockopt(fd, level, name, &on, sizeof(on));
    }
    if (level == IPPROTO_IP && name == IP_MULTICAST_TTL)
        return setsockopt(fd, level, name, &zero, sizeof(zero));
    return setsockopt(fd, level, name, val, len);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *to, *from; } interpose[] = {
    { (const void *)shim_setsockopt, (const void *)setsockopt },
};
