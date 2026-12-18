/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-endpoints: prints what the receivers on this network say of
 * themselves (discover.h), a line each time one says it: its address and
 * the JSON object. The web player shows the same on its page.
 *
 *   ravenna-endpoints [SECONDS]     stop after so long; default: go on */

#include "discover.h"

#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

int main(int argc, char **argv)
{
    const struct in_addr any = { 0 };
    const int fd = discover_listen(any);
    if (fd < 0) {
        perror("ravenna-endpoints: port " "5100");
        return 1;
    }
    const double limit = argc > 1 ? atof(argv[1]) : 0.0;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (;;) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (limit > 0.0 && (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) * 1e-9 >= limit) return 0;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0) continue;
        char msg[DISCOVER_MAX + 1], ip[INET_ADDRSTRLEN];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        const ssize_t n = recvfrom(fd, msg, sizeof(msg) - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
        const size_t word = strlen(ENDPOINT_WORD);
        if (n <= (ssize_t)word || memcmp(msg, ENDPOINT_WORD " ", word + 1) != 0) continue;
        msg[n] = 0;
        /* Only what can be shown as it is. */
        int plain = 1;
        for (ssize_t i = 0; i < n; i++) plain &= (unsigned char)msg[i] >= 0x20 && msg[i] != 0x7F;
        if (plain && inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) printf("%s %s\n", ip, msg + word + 1);
    }
}
