/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The watch that the announcing thread keeps on the receiver's loop: nothing
 * while the loop turns, one call when it has not for the limit. */

#include "discover.h"

#include <stdatomic.h>
#include <stdio.h>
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
    printf("watch-test: %s\n", failed ? "FAIL" : "ALL PASS");
    return failed;
}
