/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "unicast.h"

#include <string.h>
#include <strings.h>

#define HEAD     8     /* "AOIU", version, type, two bytes of detail */
#define VERSION  1
#define REQUEST  1
#define REPLY    2
#define FIND     3
#define CARD     4
#define REQUEST_LEN  (HEAD + 16)
#define REPLY_LEN    (HEAD + 40)
#define FORMAT_LEN   12    /* after a reply: kind, flags, two spare bytes, serial, first timestamp */
#define FROM_KNOWN   1
#define CARD_LEN     (HEAD + 4 + UNICAST_NAME)
#define BYE          1     /* a request's first byte of detail */
#define NATIVE       2
#define KNOWS        0x80  /* a reply's second: the sender knows NATIVE, */
#define OTHERS       0x40  /* ... of another receiver of the card, */
#define DSD_BYTES    0x3F  /* ... and what it sends */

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
    uint8_t *p = head(out, REQUEST, (r->bye ? BYE : 0) | (r->native ? NATIVE : 0), r->channels);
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
    r->bye = (p[6] & BYE) != 0;
    r->native = (p[6] & NATIVE) != 0;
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
    uint8_t *p = head(out, REPLY, (int)r->status, (r->knows ? KNOWS : 0) | (r->knows && r->others ? OTHERS : 0) | (r->dsd_bytes & DSD_BYTES));
    p = put(p, r->seq, 4);
    p = put(p, r->cookie, 4);
    p = put(p, r->epoch, 4);
    p = put(p, r->rate_hz, 4);
    p = put(p, r->t1_ns, 8);
    p = put(p, r->t2_ns, 8);
    p = put(p, r->t3_ns, 8);
    if (r->kind != KIND_NONE) {
        p = put(p, (uint64_t)r->kind, 1);
        p = put(p, r->from_known ? FROM_KNOWN : 0, 1);
        p = put(p, 0, 2);
        p = put(p, r->serial, 4);
        p = put(p, r->from_known ? r->from_ts : 0, 4);
    }
    return (size_t)(p - out);
}

int unicast_get_reply(const uint8_t *p, size_t len, struct unicast_reply *r)
{
    if (!is(p, len, REPLY, REPLY_LEN)) return -1;
    memset(r, 0, sizeof(*r));
    if (p[6] > UNICAST_FULL) return -1;
    r->status = (enum unicast_status)p[6];
    r->knows = (p[7] & KNOWS) != 0;
    r->dsd_bytes = r->knows ? p[7] & DSD_BYTES : 0;
    r->others = r->knows && (p[7] & OTHERS) != 0;
    p += HEAD;
    r->seq = (uint32_t)get(&p, 4);
    r->cookie = (uint32_t)get(&p, 4);
    r->epoch = (uint32_t)get(&p, 4);
    r->rate_hz = (uint32_t)get(&p, 4);
    r->t1_ns = get(&p, 8);
    r->t2_ns = get(&p, 8);
    r->t3_ns = get(&p, 8);
    if (len >= REPLY_LEN + FORMAT_LEN && p[0] >= KIND_PCM && p[0] <= KIND_DSD) {
        r->kind = (enum stream_kind)p[0];
        r->from_known = (p[1] & FROM_KNOWN) != 0;
        p += 4;
        r->serial = (uint32_t)get(&p, 4);
        r->from_ts = (uint32_t)get(&p, 4);
    }
    return 0;
}

size_t unicast_put_find(uint8_t out[UNICAST_MAX_CARD], uint32_t seq)
{
    memset(out, 0, UNICAST_MAX_CARD);
    put(head(out, FIND, 0, 0), seq, 4);
    return UNICAST_MAX_CARD;
}

int unicast_get_find(const uint8_t *p, size_t len, uint32_t *seq)
{
    if (len != UNICAST_MAX_CARD || !is(p, len, FIND, UNICAST_MAX_CARD)) return -1;
    p += HEAD;
    *seq = (uint32_t)get(&p, 4);
    return 0;
}

static uint8_t *put_text(uint8_t *p, const char *s, size_t n)
{
    memset(p, 0, n);
    memcpy(p, s, strnlen(s, n - 1));
    return p + n;
}

/* Names are shown to the user, so nothing that a terminal would act on. */
static int get_text(const uint8_t **p, char *s, size_t n)
{
    memcpy(s, *p, n);
    *p += n;
    if (s[n - 1] != 0) return -1;
    for (; *s; s++)
        if (*s <= ' ' || *s > '~') return -1;
    return 0;
}

size_t unicast_put_card(uint8_t out[UNICAST_MAX_CARD], const struct unicast_card *c)
{
    uint8_t *p = put(head(out, CARD, c->idle != 0, c->channels), c->seq, 4);
    p = put_text(p, c->name, UNICAST_NAME);
    for (int i = 0; i < c->channels; i++) {
        p = put(p, ntohl(c->group[i].s_addr), 4);
        p = put_text(p, c->speaker[i], UNICAST_SPEAKER);
    }
    return (size_t)(p - out);
}

int unicast_get_card(const uint8_t *p, size_t len, struct unicast_card *c)
{
    if (!is(p, len, CARD, CARD_LEN)) return -1;
    memset(c, 0, sizeof(*c));
    c->idle = p[6] & 1;
    c->channels = p[7];
    if (c->channels < 1 || c->channels > UNICAST_MAX_CH
        || len != CARD_LEN + (4u + UNICAST_SPEAKER) * (size_t)c->channels) return -1;
    p += HEAD;
    c->seq = (uint32_t)get(&p, 4);
    if (get_text(&p, c->name, UNICAST_NAME) != 0) return -1;
    for (int i = 0; i < c->channels; i++) {
        c->group[i].s_addr = htonl((uint32_t)get(&p, 4));
        if (get_text(&p, c->speaker[i], UNICAST_SPEAKER) != 0) return -1;
    }
    return 0;
}

int unicast_card_map(const struct unicast_card *c, const char *speakers, int lenient,
                     struct in_addr group[UNICAST_MAX_CH], signed char chan[UNICAST_MAX_CH], int *wide)
{
    if (!speakers) {
        memcpy(group, c->group, sizeof(c->group[0]) * (size_t)c->channels);
        for (int i = 0; chan && i < c->channels; i++) chan[i] = (signed char)i;
        if (wide) *wide = c->channels;
        return c->channels;
    }
    int n = 0;
    for (int w = 0; w < UNICAST_MAX_CH; w++) {
        const size_t len = strcspn(speakers, ",");
        int i = 0;
        while (i < c->channels && (strlen(c->speaker[i]) != len
                                   || strncasecmp(c->speaker[i], speakers, len) != 0)) i++;
        if (len == 0) return -1;
        if ((len == 1 && speakers[0] == '-') || (i == c->channels && lenient)) {
            if (chan) chan[w] = -1;
        } else if (i == c->channels) {
            return -1;
        } else {
            if (chan) chan[w] = (signed char)n;
            group[n++] = c->group[i];
        }
        if (speakers[len] == 0) {
            if (wide) *wide = w + 1;
            return n;
        }
        speakers += len + 1;
    }
    return -1;
}

int unicast_card_pick(const struct unicast_card *c, const char *speakers,
                      struct in_addr group[UNICAST_MAX_CH])
{
    return unicast_card_map(c, speakers, 0, group, NULL, NULL);
}
