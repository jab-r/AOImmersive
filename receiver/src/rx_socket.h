#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* The receive socket: one UDP port, any number of multicast groups. */

#define RX_MAX_GROUPS 64

struct rx_socket {
    int            fd;
    int            from;                    /* connected to one sender */
    int            groups;                  /* 0: unicast */
    struct in_addr group[RX_MAX_GROUPS];    /* one per stream; may repeat */
};

/* Parse "ADDR[,ADDR...]". Returns 0, or -1 if an address is not IPv4
 * multicast or there are too many. */
int rx_groups_parse(struct rx_socket *s, const char *list);

/* Bind the port and join every group on the interface. Returns 0 or -1 with
 * a message on stderr. */
int rx_socket_open(struct rx_socket *s, const char *iface, int port);

/* Instead: a socket that exchanges packets with one sender, HOST or
 * HOST:PORT (unicast.h). Calling it again looks the name up afresh. Returns
 * 0, or -1 with the reason in `why`. */
int rx_socket_open_from(struct rx_socket *s, const char *host, int port, char *why, size_t why_len);

/* Receive one waiting packet without blocking. `to` is the address it was
 * sent to, `at_ns` when it arrived, on CLOCK_MONOTONIC_RAW. Returns its length,
 * or -1 with errno (EAGAIN: none waiting). */
ssize_t rx_socket_recv(struct rx_socket *s, uint8_t *buf, size_t len, struct in_addr *to,
                       uint64_t *at_ns);
