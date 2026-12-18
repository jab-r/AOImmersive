/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* copies-test: a second copy of a stream is taken only when it is one, and
 * what each way loses is counted. */

#include "copies.h"
#include "rtp.h"

#include <stdio.h>

#define MS 1000000ull

static int fails;

static void check(const char *what, int ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    fails += !ok;
}

int main(void)
{
    struct copies c;
    uint64_t now = 5000 * MS;
    int ok;

    printf("where copies are sent\n");
    check("239.69.1.10 has its copy at 239.70.1.10", rtp_copy_group(0xEF45010Au) == 0xEF46010Au);
    check("and 239.255.1.10 at 239.254.1.10", rtp_copy_group(0xEFFF010Au) == 0xEFFE010Au);

    printf("a copy that was not announced\n");
    copies_init(&c, 2, 0);
    check("not taken while the stream itself is unheard", !copies_take(&c, 0, 1, 77, 10, now));
    ok = copies_take(&c, 0, 0, 77, 10, now);
    check("the stream is taken", ok);
    check("its copy is taken once the SSRC is seen to be the same", copies_take(&c, 0, 1, 77, 10, now));
    ok = copies_take(&c, 1, 0, 5, 1, now);
    check("another stream at the copy's address is not", ok && !copies_take(&c, 1, 1, 6, 1, now));
    check("two packets were refused", c.strangers == 2);

    printf("what each way loses\n");
    copies_init(&c, 1, 0);
    for (int k = 0; k < 1000; k++, now += MS) {
        const uint16_t seq = (uint16_t)(65000 + k);        /* wraps on the way */
        if (k % 100 != 50) copies_take(&c, 0, 0, 9, seq, now);
        if (k % 100 != 20 && k % 100 != 21) copies_take(&c, 0, 1, 9, seq, now);
    }
    check("the first way lost 10", c.lost[0] == 10);
    check("the second way lost 20", c.lost[1] == 20);
    check("both are up", copies_up(&c, now) == 3);

    printf("a packet that is only late is not lost\n");
    copies_take(&c, 0, 0, 9, (uint16_t)(65000 + 1001), now);
    copies_take(&c, 0, 0, 9, (uint16_t)(65000 + 1000), now);
    check("still 10", c.lost[0] == 10);

    printf("one way goes down\n");
    for (int k = 0; k < 2000; k++, now += MS) copies_take(&c, 0, 1, 9, (uint16_t)(65000 + 1000 + k), now);
    check("only the second is up", copies_up(&c, now) == 2);
    check("the sender starts anew: the copy alone is still taken", copies_take(&c, 0, 1, 1234, 7, now));
    check("and the stream, when it is back with the new SSRC", copies_take(&c, 0, 0, 1234, 8, now));
    check("no loss was counted for the new start", c.lost[0] == 10 && c.lost[1] == 20);

    printf("the sender starts anew with both ways up\n");
    ok = copies_take(&c, 0, 0, 4321, 100, now);
    check("the stream is taken", ok);
    check("and its copy", copies_take(&c, 0, 1, 4321, 100, now));

    printf("copies where the user said they are\n");
    copies_init(&c, 1, 1);
    check("taken though the stream itself is unheard", copies_take(&c, 0, 1, 77, 10, now));
    ok = copies_take(&c, 0, 0, 78, 10, now);
    check("the stream, with another SSRC, is taken", ok);
    check("and then what comes the second way is not", !copies_take(&c, 0, 1, 77, 11, now));

    printf(fails ? "copies-test: FAIL\n" : "copies-test: ALL PASS\n");
    return fails != 0;
}
