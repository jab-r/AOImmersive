/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* A receiver looks for a sound card by name among two senders on this machine,
 * as ravenna-rx --from HOST --card NAME does. */
#include "unicast_server.hpp"

extern "C" {
#include "find_card.h"
}
#include "host_time.h"

#include <arpa/inet.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

static int failed;

static void check(const char *what, bool ok)
{
    printf("  %-58s %s\n", what, ok ? "ok" : "FAIL");
    failed |= !ok;
}

/* The port of the card, or 0 after half a second. */
static int look(const char *host, const char *name, unicast_card &c, std::string *seen = nullptr)
{
    card_finder f{};
    f.host = host;
    f.card = name;
    f.fd = -1;
    const uint64_t end = host_now_ns() + 500000000ull;
    int port = 0, found = 0;
    while (!found && host_now_ns() < end) {
        if (card_find(&f, host_now_ns(), &c, &port)) found = card_is(&f, &c) ? port : 0;
        else usleep(1000);
    }
    if (seen) *seen = f.seen;
    card_finder_close(&f);
    return found;
}

int main()
{
    in_addr me{}, g1{}, g2{};
    inet_pton(AF_INET, "127.0.0.1", &me);
    inet_pton(AF_INET, "239.69.1.10", &g1);
    inet_pton(AF_INET, "239.69.2.10", &g2);
    unicast_server a, b;
    a.describe("ravenna", {"L", "R"});
    b.describe("atmos", {"L", "R", "C", "LFE", "Lss", "Rss"});
    if (!a.start(me, UNICAST_PORT, g1, 2, 48000, 48, 98, 34) || !b.start(me, UNICAST_PORT + 3, g2, 6, 48000, 48, 98, 34)) {
        perror("ports on 127.0.0.1");
        return 1;
    }
    unicast_card c;
    std::string seen;
    in_addr g[UNICAST_MAX_CH];
    check("the first card", look("127.0.0.1", "ravenna", c) == UNICAST_PORT && c.channels == 2);
    check("another one, with gaps in the ports, in capitals",
          look("127.0.0.1", "ATMOS", c) == UNICAST_PORT + 3 && c.channels == 6 && strcmp(c.name, "atmos") == 0);
    check("all its speakers", unicast_card_pick(&c, nullptr, g) == 6 && ntohl(g[5].s_addr) == ntohl(g2.s_addr) + 5);
    check("some of them, in the order asked, one twice",
          unicast_card_pick(&c, "Rss,lss,C,C", g) == 4 && ntohl(g[0].s_addr) == ntohl(g2.s_addr) + 5
              && ntohl(g[1].s_addr) == ntohl(g2.s_addr) + 4 && ntohl(g[2].s_addr) == ntohl(g2.s_addr) + 2
              && g[3].s_addr == g[2].s_addr);
    check("a speaker it does not have", unicast_card_pick(&c, "L,Ltf", g) == -1 && unicast_card_pick(&c, "L,", g) == -1
                                            && unicast_card_pick(&c, "", g) == -1 && unicast_card_pick(&c, "Ls", g) == -1);
    check("no such card: the others are named", look("127.0.0.1", "office", c, &seen) == 0
                                                     && (seen == "ravenna atmos" || seen == "atmos ravenna"));
    check("no name: the usual port", look("127.0.0.1", nullptr, c) == UNICAST_PORT);
    check("a port given", look("127.0.0.1:5107", nullptr, c) == UNICAST_PORT + 3);

    uint8_t m[UNICAST_MAX_CARD];
    unicast_card full{}, d;
    full.channels = UNICAST_MAX_CH;
    strcpy(full.name, "fifteen-letters");
    size_t n = unicast_put_card(m, &full);
    bool ok = n == UNICAST_MAX_CARD && unicast_get_card(m, n, &d) == 0 && strcmp(d.name, full.name) == 0;
    for (size_t k = 0; k < n; k++) ok &= unicast_get_card(m, k, &d) != 0;
    m[14] = 27;    /* Esc */
    ok &= unicast_get_card(m, n, &d) != 0;
    uint32_t seq;
    n = unicast_put_find(m, 7);
    ok &= n >= UNICAST_MAX_CARD && unicast_get_find(m, n, &seq) == 0 && seq == 7 && unicast_get_find(m, n - 1, &seq) != 0;
    check("messages: longest, cut off, with control characters", ok);
    printf("%s\n", failed ? "FAIL" : "PASS");
    return failed;
}
