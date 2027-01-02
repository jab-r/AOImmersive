#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "unicast.h"

/* Finds one of the sound cards of a sender by name: asks at every port that
 * install-tx.sh gives them, as each card has a ravenna-tx of its own.
 * Without a host it asks everyone on the networks this machine is on
 * (discover.h), and `addr` is then whoever answered last. */
struct card_finder {
    const char    *host;       /* HOST, or HOST:PORT to ask only there; NULL: everyone */
    const char    *card;       /* NULL: whichever answers at the usual port */
    int            fd;         /* -1 before the first call */
    struct in_addr addr;
    int            first, ports;
    uint32_t       seq;
    uint64_t       next_ns;    /* next question */
    uint64_t       resolve_ns; /* next time to look up the host */
    uint32_t       since;      /* the first question of this look */
    char           seen[200];  /* names of the cards that have answered */
    char           why[128];   /* the host was not found: the reason */
};

/* Ask if it is time to, and take one answer, without waiting for it. Returns 1
 * with the card and the port it is at, whatever its name, or 0. */
int card_find(struct card_finder *f, uint64_t now_ns, struct unicast_card *c, int *port);

/* Whether it is the one wanted. */
int card_is(const struct card_finder *f, const struct unicast_card *c);

/* The end of a look, when another will follow: the socket is kept, so that every
 * look asks from the same port. A port for each look is a new flow, at every
 * machine that hears the question, for whatever keeps count of them there: a
 * firewall, or the content filter of macOS, which closes the idle ones in one go
 * every ten seconds and holds up that machine's sending while it does (see
 * docs/receiver.md, "A room by its name"). */
void card_finder_rest(struct card_finder *f);

void card_finder_close(struct card_finder *f);
