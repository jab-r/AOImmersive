/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "unicast.h"

#include <string.h>

#define HEAD     8     /* "AOIU", version, type, two bytes of detail */
#define VERSION  1
#define REQUEST  1
#define REPLY    2
#define REQUEST_LEN  (HEAD + 16)
#define REPLY_LEN    (HEAD + 40)

static uint8_t *put(uint8_t *p, uint64_t v, int n)
{
    for (int i = n - 1; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; }
    return p + n;
}

static uint64_t get(const uint8_t **p, int n)
{
    uint64_t v = 0;
    while (n--) v = v << 8 | *(*p)++;
    return v;
}

static uint8_t *head(uint8_t *p, int type, int a, int b)
{
    memcpy(p, "AOIU", 4);
    p[4] = VERSION;
    p[5] = (uint8_t)type;
    p[6] = (uint8_t)a;
    p[7] = (uint8_t)b;
    return p + HEAD;
}

static int is(const uint8_t *p, size_t len, int type, size_t want)
{
    return len >= want && memcmp(p, "AOIU", 4) == 0 && p[4] == VERSION && p[5] == type;
}

size_t unicast_put_request(uint8_t out[UNICAST_MAX_MSG], const struct unicast_request *r)
{
    uint8_t *p = head(out, REQUEST, r->bye != 0, r->channels);
    p = put(p, r->seq, 4);
    p = put(p, r->cookie, 4);
    p = put(p, r->t1_ns, 8);
    for (int i = 0; i < r->channels; i++) p = put(p, ntohl(r->group[i].s_addr), 4);
    return (size_t)(p - out);
}

int unicast_get_request(const uint8_t *p, size_t len, struct unicast_request *r)
{
    if (!is(p, len, REQUEST, REQUEST_LEN)) return -1;
    memset(r, 0, sizeof(*r));
    r->bye = p[6];
    r->channels = p[7];
    if (r->channels < 1 || r->channels > UNICAST_MAX_CH
        || len != REQUEST_LEN + 4u * (size_t)r->channels) return -1;
    p += HEAD;
    r->seq = (uint32_t)get(&p, 4);
    r->cookie = (uint32_t)get(&p, 4);
    r->t1_ns = get(&p, 8);
    for (int i = 0; i < r->channels; i++) r->group[i].s_addr = htonl((uint32_t)get(&p, 4));
    return 0;
}

size_t unicast_put_reply(uint8_t out[UNICAST_MAX_MSG], const struct unicast_reply *r)
{
    uint8_t *p = head(out, REPLY, (int)r->status, 0);
    p = put(p, r->seq, 4);
    p = put(p, r->cookie, 4);
    p = put(p, r->epoch, 4);
    p = put(p, r->rate_hz, 4);
    p = put(p, r->t1_ns, 8);
    p = put(p, r->t2_ns, 8);
    p = put(p, r->t3_ns, 8);
    return (size_t)(p - out);
}

int unicast_get_reply(const uint8_t *p, size_t len, struct unicast_reply *r)
{
    if (!is(p, len, REPLY, REPLY_LEN)) return -1;
    memset(r, 0, sizeof(*r));
    if (p[6] > UNICAST_FULL) return -1;
    r->status = (enum unicast_status)p[6];
    p += HEAD;
    r->seq = (uint32_t)get(&p, 4);
    r->cookie = (uint32_t)get(&p, 4);
    r->epoch = (uint32_t)get(&p, 4);
    r->rate_hz = (uint32_t)get(&p, 4);
    r->t1_ns = get(&p, 8);
    r->t2_ns = get(&p, 8);
    r->t3_ns = get(&p, 8);
    return 0;
}
