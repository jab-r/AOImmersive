/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "copies.h"

#include <string.h>

#define GAP_MAX 1000     /* a larger step in the sequence numbers is a new start */

void copies_init(struct copies *c, int streams, int trusted)
{
    memset(c, 0, sizeof(*c));
    c->streams = streams < COPIES_MAX_STREAMS ? streams : COPIES_MAX_STREAMS;
    c->trusted = trusted;
}

static int alive(const struct copies_way *w, uint64_t now_ns)
{
    return w->known && (int64_t)(now_ns - w->heard_ns) < (int64_t)COPIES_QUIET_NS;
}

int copies_take(struct copies *c, int stream, int second, uint32_t ssrc, uint16_t seq, uint64_t now_ns)
{
    if (stream < 0 || stream >= c->streams) return 0;
    second = second != 0;
    struct copies_way *me = &c->way[stream][second], *other = &c->way[stream][!second];
    const int other_alive = alive(other, now_ns);

    if (second && !c->trusted && !c->is_copy[stream]) {
        if (!other_alive || other->ssrc != ssrc) {
            c->strangers++;
            return 0;
        }
        c->is_copy[stream] = 1;
    }
    if (other_alive && other->ssrc != ssrc) {
        /* Two streams, not two copies of one. The first way is the one that
         * was asked for; if it is that which has changed, the sender has
         * started anew and its copy follows in a moment. */
        if (second) {
            c->strangers++;
            return 0;
        }
        other->known = 0;
    }

    if (me->known && me->ssrc == ssrc && alive(me, now_ns)) {
        const int16_t step = (int16_t)(uint16_t)(seq - me->seq);
        if (step > 1 && step <= GAP_MAX) c->lost[second] += (uint64_t)(step - 1);
        else if (step < 0 && step >= -GAP_MAX && c->lost[second] > 0) c->lost[second]--;    /* only late */
        if (step > 0 || step < -GAP_MAX) me->seq = seq;
    } else {
        me->known = 1;
        me->ssrc = ssrc;
        me->seq = seq;
    }
    me->heard_ns = now_ns;
    c->packets[second]++;
    return 1;
}

int copies_up(const struct copies *c, uint64_t now_ns)
{
    int up = 0;
    for (int s = 0; s < c->streams; s++) {
        if (alive(&c->way[s][0], now_ns)) up |= 1;
        if (alive(&c->way[s][1], now_ns)) up |= 2;
    }
    return up;
}
