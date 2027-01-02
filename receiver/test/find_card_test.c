/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* A receiver looks again and again at who plays to its room. Every look must
 * ask from the same port, and an answer that came too late for one look must not
 * be taken for an answer of the next. A stand-in for a sender's card answers
 * here, on this machine's own address. */

#include "find_card.h"

#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed;

static void check(const char *what, int ok)
{
    printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failed = 1;
}

/* The question that has arrived at the card: its number and where it came from. */
static int question(int card, uint32_t *seq, struct sockaddr_in *from)
{
    uint8_t msg[UNICAST_MAX_CARD + 1];
    struct pollfd p = { .fd = card, .events = POLLIN };
    if (poll(&p, 1, 1000) != 1) return -1;
    socklen_t len = sizeof(*from);
    const ssize_t n = recvfrom(card, msg, sizeof(msg), 0, (struct sockaddr *)from, &len);
    return n < 0 ? -1 : unicast_get_find(msg, (size_t)n, seq);
}

static void answer(int card, uint32_t seq, const struct sockaddr_in *to)
{
    struct unicast_card c;
    memset(&c, 0, sizeof(c));
    c.seq = seq;
    snprintf(c.name, sizeof(c.name), "den");
    c.channels = 1;
    c.group[0].s_addr = htonl(0xEF450A01u);
    snprintf(c.speaker[0], sizeof(c.speaker[0]), "L");
    uint8_t msg[UNICAST_MAX_CARD];
    const size_t len = unicast_put_card(msg, &c);
    sendto(card, msg, len, 0, (const struct sockaddr *)to, sizeof(*to));
}

/* Whether the finder takes an answer within a quarter of a second, without asking again. */
static int taken(struct card_finder *f, uint64_t now_ns, struct unicast_card *c)
{
    int port = 0;
    struct pollfd p = { .fd = f->fd, .events = POLLIN };
    poll(&p, 1, 250);
    return card_find(f, now_ns, c, &port);
}

int main(void)
{
    const int card = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at;
    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(at);
    if (card < 0 || bind(card, (const struct sockaddr *)&at, sizeof(at)) != 0
        || getsockname(card, (struct sockaddr *)&at, &len) != 0) {
        perror("find-card-test: a socket on this machine");
        return 1;
    }
    char host[64];
    snprintf(host, sizeof(host), "127.0.0.1:%d", ntohs(at.sin_port));

    struct card_finder f;
    memset(&f, 0, sizeof(f));
    f.fd = -1;
    f.host = host;
    f.card = "den";
    struct unicast_card c;
    struct sockaddr_in from1, from2, from3;
    uint32_t seq1 = 0, seq2 = 0, seq3 = 0;
    int port = 0;
    uint64_t now = 1000000000ull;

    printf("find-card-test: the looks of a receiver for its room\n");
    (void)card_find(&f, now, &c, &port);
    check("a look asks", question(card, &seq1, &from1) == 0);
    answer(card, seq1, &from1);
    check("and takes the answer", taken(&f, now + 1, &c) == 1 && card_is(&f, &c) && c.seq == seq1);

    /* The look is over; an answer to it comes late. */
    card_finder_rest(&f);
    answer(card, seq1, &from1);
    usleep(50000);
    now += 1600000000ull;
    check("the next look does not take an answer left from the one before", card_find(&f, now, &c, &port) == 0);
    check("it asks again", question(card, &seq2, &from2) == 0 && seq2 != seq1);
    check("from the same port", from2.sin_port == from1.sin_port && from1.sin_port != 0);
    answer(card, seq1, &from2);
    check("an answer to a question of the look before is passed over", taken(&f, now + 1, &c) == 0);
    answer(card, seq2, &from2);
    check("and the answer to its own is taken", taken(&f, now + 2, &c) == 1 && c.seq == seq2);

    /* A long look, as before the room is found: many questions, and the last
     * answers still count. */
    card_finder_rest(&f);
    now += 1600000000ull;
    uint32_t seq = 0;
    int asked = 0;
    for (int i = 0; i < 40; i++) {
        (void)card_find(&f, now, &c, &port);
        if (question(card, &seq, &from3) == 0) asked++;
        now += 250000000ull;
    }
    check("a long look keeps asking, still from the same port", asked == 40 && from3.sin_port == from1.sin_port);
    answer(card, seq, &from3);
    check("and takes an answer to its latest question", taken(&f, now - 1, &c) == 1 && c.seq == seq);

    /* Only the end of all looking gives the port up. */
    card_finder_close(&f);
    now += 1600000000ull;
    (void)card_find(&f, now, &c, &port);
    check("after closing, a look asks from a port of its own again", question(card, &seq3, &from3) == 0 && f.fd >= 0);
    card_finder_close(&f);
    close(card);

    printf("find-card-test: %s\n", failed ? "FAILED" : "ALL PASS");
    return failed;
}
