/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "find_card.h"

#include "discover.h"

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define ASK_NS      250000000ull
#define RESOLVE_NS  10000000000ull    /* its address may change */

static int resolve(struct card_finder *f)
{
    char name[256];
    const char *colon = strrchr(f->host, ':');
    const size_t n = colon ? (size_t)(colon - f->host) : strlen(f->host);
    f->first = colon ? atoi(colon + 1) & 0xFFFF : UNICAST_PORT;
    f->ports = colon || !f->card ? 1 : UNICAST_PORTS;
    f->why[0] = 0;
    if (n == 0 || n >= sizeof(name)) {
        snprintf(f->why, sizeof(f->why), "bad name");
        return -1;
    }
    memcpy(name, f->host, n);
    name[n] = 0;
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    const int e = getaddrinfo(name, NULL, &hints, &ai);
    if (e != 0) {
        snprintf(f->why, sizeof(f->why), "%s", gai_strerror(e));
        return -1;
    }
    f->addr = ((const struct sockaddr_in *)(const void *)ai->ai_addr)->sin_addr;
    freeaddrinfo(ai);
    return 0;
}

static void note(struct card_finder *f, const char *name)
{
    char list[sizeof(f->seen) + 4], one[UNICAST_NAME + 4];
    if (!name[0]) return;
    snprintf(list, sizeof(list), " %s ", f->seen);
    snprintf(one, sizeof(one), " %s ", name);
    const size_t n = strlen(f->seen);
    if (strstr(list, one) || n + strlen(name) + 2 > sizeof(f->seen)) return;
    snprintf(f->seen + n, sizeof(f->seen) - n, "%s%s", n ? " " : "", name);
}

int card_find(struct card_finder *f, uint64_t now_ns, struct unicast_card *c, int *port)
{
    if (now_ns >= f->next_ns) {
        const int first = f->next_ns == 0;
        f->next_ns = now_ns + ASK_NS;
        if (f->fd < 0 && (f->fd = discover_socket()) < 0) return 0;
        if (first) {
            /* What came after the look before answered that one. */
            uint8_t late[UNICAST_MAX_CARD + 1];
            while (recvfrom(f->fd, late, sizeof(late), MSG_DONTWAIT, NULL, NULL) >= 0) {}
            f->since = f->seq + 1;
        }
        if (f->host && now_ns >= f->resolve_ns) {
            if (resolve(f) != 0) return 0;
            f->resolve_ns = now_ns + RESOLVE_NS;
        }
        uint8_t msg[UNICAST_MAX_CARD];
        const size_t len = unicast_put_find(msg, ++f->seq);
        if (!f->host) {
            /* Each sender answers from the port of its card. */
            f->first = UNICAST_PORT;
            f->ports = f->card ? UNICAST_PORTS : 1;
            discover_send(f->fd, msg, len);
        }
        for (int i = 0; f->host && i < f->ports; i++) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof(to));
            to.sin_family = AF_INET;
            to.sin_addr = f->addr;
            to.sin_port = htons((uint16_t)(f->first + i));
            (void)!sendto(f->fd, msg, len, MSG_DONTWAIT, (const struct sockaddr *)&to, sizeof(to));
        }
    }
    if (f->fd < 0) return 0;
    uint8_t msg[UNICAST_MAX_CARD + 1];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n;
    while ((n = recvfrom(f->fd, msg, sizeof(msg), MSG_DONTWAIT, (struct sockaddr *)&from, &flen)) >= 0) {
        flen = sizeof(from);
        const int p = ntohs(from.sin_port);
        if ((f->host && from.sin_addr.s_addr != f->addr.s_addr) || p < f->first || p >= f->first + f->ports)
            continue;
        /* A slow answer to the question before is as good, if it was of this look. */
        if (unicast_get_card(msg, (size_t)n, c) != 0 || f->seq - c->seq > 8
            || c->seq - f->since >= 0x80000000u) continue;
        if (!f->host) f->addr = from.sin_addr;
        note(f, c->name);
        *port = p;
        return 1;
    }
    return 0;
}

int card_is(const struct card_finder *f, const struct unicast_card *c)
{
    return !f->card || strcasecmp(f->card, c->name) == 0;
}

void card_finder_rest(struct card_finder *f)
{
    f->seen[0] = 0;
    f->next_ns = f->resolve_ns = 0;
}

void card_finder_close(struct card_finder *f)
{
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
    f->seen[0] = 0;
    f->next_ns = f->resolve_ns = 0;
}
