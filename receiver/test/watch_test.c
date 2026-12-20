/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The watch that the announcing thread keeps on the receiver's loop: nothing
 * while the loop turns, one call when it has not for the limit. */

#include "discover.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static atomic_int calls;
static _Atomic double said_s;

static void stuck(double s)
{
    atomic_store(&said_s, s);
    atomic_fetch_add(&calls, 1);
}

static void nap_ms(long ms)
{
    const struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

static int failed;

static void check(const char *what, int ok)
{
    printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failed = 1;
}

int main(void)
{
    struct endpoint me = { .name = "watch-test" };
    if (announce_start(&me) != 0) {
        /* A machine without a network to say it on cannot run the thread. */
        printf("watch-test: no socket to announce with; SKIPPED\n");
        return 0;
    }
    announce_watch(1.0, stuck);

    for (int i = 0; i < 25; i++) {      /* 2.5 s of a loop that turns */
        announce_alive();
        nap_ms(100);
    }
    check("a loop that turns is left alone", atomic_load(&calls) == 0);

    nap_ms(1600);                       /* and now it does not */
    const double s = atomic_load(&said_s);
    check("a loop that has stopped is noticed after the limit", atomic_load(&calls) == 1);
    check("and the time said is the limit, not more than a nap over", s >= 1.0 && s < 1.3);

    announce_alive();
    nap_ms(500);
    check("once it turns again nothing more is said", atomic_load(&calls) == 1);

    announce_watch(0.0, NULL);
    nap_ms(1500);
    check("unwatched, a stopped loop is nobody's business", atomic_load(&calls) == 1);

    announce_stop();

    /* The message that sets the delay of a room's receivers. */
#define SET(text, card) set_get(SET_WORD text, strlen(SET_WORD text), card)
    check("a delay set for the room is taken", SET("{\"card\":\"desk\",\"link_offset_ms\":500}", "desk") == 500.0);
    check("whichever comes first", SET("{\"link_offset_ms\":62.5,\"card\":\"desk\"}", "desk") == 62.5);
    check("with spaces as some write it", SET("{\"card\": \"desk\", \"link_offset_ms\": 300}", "desk") == 300.0);
    check("one for another room is not", SET("{\"card\":\"desk2\",\"link_offset_ms\":500}", "desk") == 0.0);
    check("nor by a receiver that is in no room", SET("{\"card\":\"\",\"link_offset_ms\":500}", "") == 0.0);
    check("nor one out of range", SET("{\"card\":\"desk\",\"link_offset_ms\":5000}", "desk") == 0.0
                                  && SET("{\"card\":\"desk\",\"link_offset_ms\":0}", "desk") == 0.0
                                  && SET("{\"card\":\"desk\",\"link_offset_ms\":\"x\"}", "desk") == 0.0);
    check("nor a line of another kind", set_get("aoimmersive-endpoint-1 {\"card\":\"desk\",\"link_offset_ms\":500}", 62, "desk") == 0.0);
    char line[DISCOVER_MAX + 1];
    struct endpoint e = { .name = "n", .card = "desk", .link_offset_ms = 500.0, .settable = 1 };
    endpoint_put(line, &e);
    check("a receiver says its delay and that it can be set", strstr(line, "\"link_offset_ms\":500,\"settable\":true") != NULL);
    e.link_offset_ms = 0.0;
    endpoint_put(line, &e);
    check("and says nothing of it while it is not known", strstr(line, "link_offset_ms") == NULL);

    printf("watch-test: %s\n", failed ? "FAIL" : "ALL PASS");
    return failed;
}
