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
    /* Copies of the streams (SMPTE ST 2022-7), if copies is set: the group
     * of each, and a second interface on which everything is joined too. */
    int            copies;
    struct in_addr group2[RX_MAX_GROUPS];
    unsigned       ifindex2;                /* 0: none */
    int            unjoined, unjoined_errno;  /* copies that could not be listened for, and why */
};

/* Parse "ADDR[,ADDR...]". Returns 0, or -1 if an address is not IPv4
 * multicast or there are too many. */
int rx_groups_parse(struct rx_socket *s, const char *list);

/* Where copies of the groups are sent: `list` as for rx_groups_parse() and
 * as many, or NULL for the usual place, rtp_copy_group(). Returns 0 or -1. */
int rx_copies_parse(struct rx_socket *s, const char *list);

/* Bind the port and join every group on the interface; with copies, also
 * their groups, and all of them on `iface2` if that is not NULL. Returns 0
 * or -1 with a message on stderr. Groups of copies that cannot be joined
 * are left out and counted in `unjoined`. */
int rx_socket_open(struct rx_socket *s, const char *iface, const char *iface2, int port);

/* Instead: a socket that exchanges packets with one sender, HOST or
 * HOST:PORT (unicast.h). Calling it again looks the name up afresh. Returns
 * 0, or -1 with the reason in `why`. */
int rx_socket_open_from(struct rx_socket *s, const char *host, int port, char *why, size_t why_len);

/* Receive one waiting packet without blocking. `to` is the address it was
 * sent to, `at_ns` when it arrived, on CLOCK_MONOTONIC_RAW, and `second` is
 * set if it came the second way: on the second interface, or to a group of
 * copies that is not also a group of the streams. Returns its length, or -1
 * with errno (EAGAIN: none waiting). */
ssize_t rx_socket_recv(struct rx_socket *s, uint8_t *buf, size_t len, struct in_addr *to,
                       uint64_t *at_ns, int *second);
