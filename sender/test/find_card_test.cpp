/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* A receiver looks for a sound card by name among two senders on this machine,
 * as ravenna-rx --from HOST --card NAME does, and without a host, by asking
 * everyone on the network, as ravenna-rx --card NAME does. And what a sender
 * says to everyone of its streams, it says while they go out and no longer. */
#include "unicast_server.hpp"

extern "C" {
#include "discover.h"
#include "find_card.h"
}
#include "host_time.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>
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
static int look(const char *host, const char *name, unicast_card &c, std::string *seen = nullptr,
                in_addr *at = nullptr)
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
    if (at) *at = f.addr;
    card_finder_close(&f);
    return found;
}

/* What a card's sender says to everyone of its streams, for so long: the kind
 * of its last line, or -2 if there was none. */
static int heard(int fd, const char *card, int ms)
{
    int kind = -2;
    const uint64_t end = host_now_ns() + (uint64_t)ms * 1000000ull;
    while (host_now_ns() < end) {
        char msg[DISCOVER_MAX + 1];
        const ssize_t n = recv(fd, msg, DISCOVER_MAX, MSG_DONTWAIT);
        format_msg f{};
        if (n <= 0) {
            usleep(2000);
            continue;
        }
        msg[n] = 0;
        if (format_get(msg, (size_t)n, &f) && strcmp(f.card, card) == 0) kind = f.kind;
    }
    return kind;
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
    signed char ch[UNICAST_MAX_CH];
    int wide = 0;
    check("a channel of the DAC left silent",
          unicast_card_map(&c, "L,-,C,-", 0, g, ch, &wide) == 2 && wide == 4 && ch[0] == 0 && ch[1] == -1 && ch[2] == 1
              && ch[3] == -1 && g[0].s_addr == g2.s_addr && ntohl(g[1].s_addr) == ntohl(g2.s_addr) + 2);
    check("a speaker it does not have, silent if that is allowed",
          unicast_card_map(&c, "L,Ltf,R", 0, g, ch, &wide) == -1
              && unicast_card_map(&c, "L,Ltf,R", 1, g, ch, &wide) == 2 && wide == 3 && ch[1] == -1 && ch[2] == 1
              && ntohl(g[1].s_addr) == ntohl(g2.s_addr) + 1);
    check("none of them: nothing to play", unicast_card_map(&c, "Ltf,Rtf", 1, g, ch, &wide) == 0 && wide == 2);
    check("all of them, each on its channel", unicast_card_map(&c, nullptr, 0, g, ch, &wide) == 6 && wide == 6 && ch[5] == 5);
    check("no such card: the others are named", look("127.0.0.1", "office", c, &seen) == 0
                                                     && (seen == "ravenna atmos" || seen == "atmos ravenna"));
    check("no name: the usual port", look("127.0.0.1", nullptr, c) == UNICAST_PORT);
    check("a port given", look("127.0.0.1:5107", nullptr, c) == UNICAST_PORT + 3);

    /* Whether anything plays to the room: its receivers go by it (unicast.h). */
    static uint8_t sound[2][RTP_OUT_MAX_FRAMES * 3];
    look("127.0.0.1", "ravenna", c);
    check("a sender that has sent nothing says it has nothing to play", c.idle == 1);
    sound[1][5] = 2;
    sound[0][3] = sound[0][4] = 0xFF;
    sound[0][5] = 0xFE;
    a.send(0, sound);
    look("127.0.0.1", "ravenna", c);
    check("nor has one that sends dither", c.idle == 1);
    sound[1][4] = 1;
    a.send(48, sound);
    look("127.0.0.1", "ravenna", c);
    check("one that sends sound has", c.idle == 0);
    look("127.0.0.1", "atmos", c);
    check("which the other sender has not", c.idle == 1);

    /* Without a host: on a network that this machine is on, if there is one. */
    in_addr net{};
    ifaddrs *all = nullptr;
    if (getifaddrs(&all) == 0) {
        for (const ifaddrs *i = all; i && !net.s_addr; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP)
                && (i->ifa_flags & IFF_BROADCAST) && !(i->ifa_flags & IFF_LOOPBACK))
                net = reinterpret_cast<const sockaddr_in *>(i->ifa_addr)->sin_addr;
        freeifaddrs(all);
    }
    if (!net.s_addr) {
        printf("  %-58s %s\n", "asking everyone", "left out: this machine is on no network");
    } else {
        unicast_server e, f;
        e.describe("find-test-a", {"L", "R"});
        f.describe("find-test-b", {"L", "R", "C"});
        if (!e.start(net, UNICAST_PORT + 12, g1, 2, 48000, 48, 98, 34) || !f.start(net, UNICAST_PORT + 13, g2, 3, 48000, 48, 98, 34)) {
            perror("ports on the network");
            return 1;
        }
        in_addr at{};
        check("asking everyone: a card by its name, and where it is",
              look(nullptr, "find-test-b", c, nullptr, &at) == UNICAST_PORT + 13 && c.channels == 3 && at.s_addr == net.s_addr);
        check("asking everyone: the other one", look(nullptr, "FIND-TEST-A", c) == UNICAST_PORT + 12 && c.channels == 2);
        check("asking everyone: no such card, the others are named",
              look(nullptr, "find-test-c", c, &seen) == 0 && seen.find("find-test-a") != std::string::npos
                  && seen.find("find-test-b") != std::string::npos);
        check("asking everyone: a sender on another network keeps quiet", look(nullptr, "atmos", c) == 0);
        check("the same network", discover_same_net(net, net) && !discover_same_net(net, me) && !discover_same_net(me, net));

        /* What a sender says to everyone of its streams (discover.h). */
        in_addr g3{};
        inet_pton(AF_INET, "239.69.250.9", &g3);
        unicast_server s;
        s.describe("find-test-s", {"L", "R"});
        const int ear = discover_listen(net);
        if (ear < 0 || !s.start(net, UNICAST_PORT + 14, g3, 2, 48000, 48, 98, 34)) {
            perror("a port on the network");
            return 1;
        }
        check("a sender that has sent nothing says nothing of its streams", heard(ear, "find-test-s", 400) == -2);
        s.set_content(KIND_PCM);
        s.send(0, sound);
        check("one that sends says what they are", heard(ear, "find-test-s", 400) == KIND_PCM);
        usleep(900000);
        check("a second after its last packet, that it does not know", heard(ear, "find-test-s", 500) == KIND_NONE);
        usleep(600000);
        char rest[DISCOVER_MAX + 1];
        while (recv(ear, rest, DISCOVER_MAX, MSG_DONTWAIT) > 0) {
        }
        check("and after another second nothing", heard(ear, "find-test-s", 600) == -2);
        s.send(48, sound);
        check("until it sends again", heard(ear, "find-test-s", 400) == KIND_PCM);
        close(ear);
    }
    endpoint here{};
    snprintf(here.name, sizeof(here.name), "a \"box\"\\\n");
    snprintf(here.speakers, sizeof(here.speakers), "L,R");
    here.rate_hz = 48000;
    here.receiving = 1;
    here.missing_ms = 12;
    char line[DISCOVER_MAX + 1];
    const size_t len = endpoint_put(line, &here);
    check("what a receiver says of itself",
          len == strlen(line) && std::string(line) == ENDPOINT_WORD " {\"receiving\":true,\"rate\":48000,\"missing_ms\":12,"
                                                      "\"up_s\":0,\"name\":\"a box\",\"speakers\":\"L,R\"}");
    memset(&here, 'x', sizeof(here));
    here.name[sizeof(here.name) - 1] = here.dac[sizeof(here.dac) - 1] = here.card[sizeof(here.card) - 1] = 0;
    here.speakers[sizeof(here.speakers) - 1] = here.groups[sizeof(here.groups) - 1] = 0;
    here.sender[sizeof(here.sender) - 1] = here.clock[sizeof(here.clock) - 1] = 0;
    here.id[sizeof(here.id) - 1] = here.sync[sizeof(here.sync) - 1] = here.label[sizeof(here.label) - 1] = 0;
    here.receiving = here.rate_hz = 0;
    check("the longest fits a packet", endpoint_put(line, &here) <= DISCOVER_MAX && line[strlen(line) - 1] == '}');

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
