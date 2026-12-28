/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "discover.h"

#include <ifaddrs.h>
#include <net/if.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <uuid/uuid.h>
#endif

int discover_socket(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    return fd;
}

void discover_send(int fd, const void *msg, size_t len)
{
    struct ifaddrs *all = NULL;
    if (getifaddrs(&all) != 0) return;
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in to;
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = htons(DISCOVER_PORT);
        /* Nothing is done about one that fails: the next is sent soon. */
        if ((a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr) {
            to.sin_addr = ((const struct sockaddr_in *)(const void *)a->ifa_broadaddr)->sin_addr;
            (void)!sendto(fd, msg, len, MSG_DONTWAIT, (const struct sockaddr *)&to, sizeof(to));
        }
        if (a->ifa_flags & IFF_MULTICAST) {
            const struct in_addr mine = ((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr;
            if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &mine, sizeof(mine)) != 0) continue;
            to.sin_addr.s_addr = htonl(DISCOVER_GROUP);
            (void)!sendto(fd, msg, len, MSG_DONTWAIT, (const struct sockaddr *)&to, sizeof(to));
        }
    }
    freeifaddrs(all);
}

int discover_listen(struct in_addr on)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0), yes = 1;
    if (fd < 0) return -1;
    /* Every socket bound so gets what is sent to everyone. Linux shares a
     * port between accounts with this option alone; macOS wants the second. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef __APPLE__
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
    /* A sender says with it what its streams carry: without this the system
     * refuses the broadcast, and only the group would be told. */
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(DISCOVER_PORT);
    if (bind(fd, (const struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    /* Without the group the broadcasts still arrive. */
    struct ip_mreq m;
    m.imr_multiaddr.s_addr = htonl(DISCOVER_GROUP);
    m.imr_interface = on;
    (void)!setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m));
    return fd;
}

int discover_same_net(struct in_addr mine, struct in_addr other)
{
    struct ifaddrs *all = NULL;
    int same = 0;
    if (getifaddrs(&all) != 0) return 0;
    for (const struct ifaddrs *a = all; a && !same; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !a->ifa_netmask) continue;
        if (((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr != mine.s_addr) continue;
        const uint32_t mask = ((const struct sockaddr_in *)(const void *)a->ifa_netmask)->sin_addr.s_addr;
        same = (mine.s_addr & mask) == (other.s_addr & mask);
    }
    freeifaddrs(all);
    return same;
}

/* ,"key":"value" with what JSON cannot hold as it is left out. */
static size_t put_text(char *out, size_t at, const char *key, const char *value)
{
    if (!value[0]) return at;
    at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"%s\":\"", key);
    for (const unsigned char *p = (const unsigned char *)value; *p && at + 8 < DISCOVER_MAX; p++)
        if (*p >= 0x20 && *p != '"' && *p != '\\' && *p != 0x7F) out[at++] = (char)*p;
    out[at++] = '"';
    out[at] = 0;
    return at;
}

size_t endpoint_put(char out[DISCOVER_MAX + 1], const struct endpoint *e)
{
    size_t at = (size_t)snprintf(out, DISCOVER_MAX, "%s {\"receiving\":%s,\"rate\":%d,\"missing_ms\":%llu,\"up_s\":%llu",
                                 ENDPOINT_WORD, e->receiving ? "true" : "false", e->rate_hz,
                                 (unsigned long long)e->missing_ms, (unsigned long long)e->up_s);
    if (e->link_offset_ms > 0.0)
        at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"link_offset_ms\":%.6g,\"settable\":%s",
                               e->link_offset_ms, e->settable ? "true" : "false");
    at = put_text(out, at, "name", e->name);
    at = put_text(out, at, "dac", e->dac);
    at = put_text(out, at, "card", e->card);
    at = put_text(out, at, "speakers", e->speakers);
    at = put_text(out, at, "groups", e->groups);
    at = put_text(out, at, "sender", e->sender);
    at = put_text(out, at, "clock", e->clock);
    at = put_text(out, at, "id", e->id);
    at = put_text(out, at, "sync", e->sync);
    at = put_text(out, at, "label", e->label);
    at = put_text(out, at, "dsd", e->dsd);
    if (e->given) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"given\":true");
    if (e->native_dsd && at + 24 < DISCOVER_MAX) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"native_dsd\":true");
    if (e->dop && at + 16 < DISCOVER_MAX) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"dop\":true");
    if (at + 24 < DISCOVER_MAX) at = put_text(out, at, "dop_by", e->dop_by);
    if (e->channels > 0) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"channels\":%d", e->channels);
    if (e->has_health && at + 200 < DISCOVER_MAX) {
        const struct endpoint_health *h = &e->health;
        at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"underruns\":%llu,\"restarts\":%llu,\"mended_ms\":%llu",
                               (unsigned long long)h->underruns, (unsigned long long)h->restarts,
                               (unsigned long long)h->mended_ms);
        if (h->late_us >= 0) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"late_ms\":%.1f", h->late_us * 1e-3);
        if (h->has_err)
            at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"err_us\":%d,\"jitter_us\":%d,\"trim_ppm\":%.2f,\"locked\":%s",
                                   h->err_us, h->jitter_us, h->trim_ppb * 1e-3, h->locked ? "true" : "false");
    }
    out[at++] = '}';
    out[at] = 0;
    return at;
}

size_t format_put(char out[DISCOVER_MAX + 1], const struct format_msg *f)
{
    static const char *const kinds[] = { "unknown", "pcm", "dop", "dsd" };
    const uint32_t g = ntohl(f->group.s_addr);
    size_t at = (size_t)snprintf(out, DISCOVER_MAX, "%s{\"serial\":%u,\"kind\":\"%s\",\"rate\":%d,\"group\":\"%u.%u.%u.%u\"",
                                 FORMAT_WORD, (unsigned)f->serial, kinds[f->kind], f->rate_hz,
                                 g >> 24, g >> 16 & 255, g >> 8 & 255, g & 255);
    at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"channels\":%d", f->channels);
    if (f->kind == KIND_DSD) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"dsd_bytes\":%d", f->dsd_bytes);
    if (f->from_known) at += (size_t)snprintf(out + at, DISCOVER_MAX - at, ",\"from\":%u", (unsigned)f->from_ts);
    at = put_text(out, at, "card", f->card);
    out[at++] = '}';
    out[at] = 0;
    return at;
}

/* The value of "key" in a flat JSON object, after its colon and any spaces. */
static const char *value_of(const char *text, const char *key)
{
    char want[40];
    snprintf(want, sizeof(want), "\"%s\"", key);
    const char *at = strstr(text, want);
    if (!at) return NULL;
    at += strlen(want);
    while (*at == ' ') at++;
    if (*at++ != ':') return NULL;
    while (*at == ' ') at++;
    return at;
}

/* The text of "key", if it is a string with nothing in it that JSON writes
 * otherwise. Returns 0 if not. */
static int text_of(const char *text, const char *key, char *out, size_t len)
{
    const char *at = value_of(text, key);
    if (!at || *at++ != '"') return 0;
    size_t n = 0;
    for (; *at && *at != '"'; at++) {
        if (*at == '\\' || (unsigned char)*at < 0x20 || n + 1 >= len) return 0;
        out[n++] = *at;
    }
    out[n] = 0;
    return *at == '"';
}

/* "L,R,-,-": names of letters and digits, none twice, `most` at most. */
static int speakers_ok(const char *s, int most)
{
    int count = 0;
    for (const char *at = s;; ) {
        const size_t len = strcspn(at, ",");
        if (len == 0 || len > 7 || ++count > most) return 0;
        if (!(len == 1 && at[0] == '-')) {
            for (size_t i = 0; i < len; i++)
                if (!((at[i] >= '0' && at[i] <= '9') || (at[i] >= 'A' && at[i] <= 'Z') || (at[i] >= 'a' && at[i] <= 'z')))
                    return 0;
            for (const char *b = s; b < at; b += strcspn(b, ",") + 1)
                if (strcspn(b, ",") == len && strncasecmp(b, at, len) == 0) return 0;
        }
        if (at[len] == 0) return 1;
        at += len + 1;
    }
}

int set_get(const char *msg, size_t len, const struct endpoint *me, struct set_msg *out)
{
    const size_t word = strlen(SET_WORD);
    char text[DISCOVER_MAX + 1], who[64];
    memset(out, 0, sizeof(*out));
    if (len <= word || len > DISCOVER_MAX || memcmp(msg, SET_WORD, word) != 0) return 0;
    memcpy(text, msg + word, len - word);
    text[len - word] = 0;
    /* To this receiver by its id, or to all those of its room. */
    const int mine = text_of(text, "to", who, sizeof(who)) && me->id[0] && strcmp(who, me->id) == 0;
    if (!mine && !(!value_of(text, "to") && text_of(text, "card", who, sizeof(who)) && me->card[0]
                   && strcmp(who, me->card) == 0)) return 0;
    const char *at = value_of(text, "link_offset_ms");
    if (at) {
        char *end;
        const double ms = strtod(at, &end);
        if (end == at || !(ms >= 0.25 && ms <= 1000.0)) return 0;
        out->link_offset_ms = ms;
    }
    out->one_dac = out->dop = -1;
    /* The rest is asked of one box alone. */
    if (!mine) return !value_of(text, "speakers") && out->link_offset_ms > 0.0;
    if (value_of(text, "speakers")) {
        if (!text_of(text, "speakers", out->speakers, sizeof(out->speakers))
            || (out->speakers[0] && !speakers_ok(out->speakers, me->channels > 0 ? me->channels : 64))) return 0;
        out->has_speakers = 1;
    }
    if (value_of(text, "room")) {
        /* As install-tx.sh makes a sound card of it: letters and digits, a letter first. */
        if (!text_of(text, "room", out->room, sizeof(out->room)) || strlen(out->room) > 15) return 0;
        for (const char *p = out->room; *p; p++)
            if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (p > out->room && *p >= '0' && *p <= '9')))
                return 0;
        out->has_room = 1;
    }
    if (value_of(text, "label")) {
        if (!text_of(text, "label", out->label, sizeof(out->label))) return 0;
        out->has_label = 1;
    }
    if ((at = value_of(text, "one_dac")) != NULL) {
        if (strncmp(at, "true", 4) == 0) out->one_dac = 1;
        else if (strncmp(at, "false", 5) == 0) out->one_dac = 0;
        else return 0;
    }
    if ((at = value_of(text, "dop")) != NULL) {
        if (strncmp(at, "true", 4) == 0) out->dop = 1;
        else if (strncmp(at, "false", 5) == 0) out->dop = 0;
        else if (strncmp(at, "null", 4) == 0) out->dop = -2;
        else return 0;
    }
    at = value_of(text, "identify");
    out->identify = at && strncmp(at, "true", 4) == 0;
    return out->link_offset_ms > 0.0 || out->has_speakers || out->has_room || out->has_label || out->one_dac >= 0
           || out->dop != -1 || out->identify;
}

int format_get(const char *msg, size_t len, struct format_msg *f)
{
    const size_t word = strlen(FORMAT_WORD);
    char text[DISCOVER_MAX + 1], kind[8], group[20];
    unsigned a, b, c, d;
    memset(f, 0, sizeof(*f));
    if (len <= word || len > DISCOVER_MAX || memcmp(msg, FORMAT_WORD, word) != 0) return 0;
    memcpy(text, msg + word, len - word);
    text[len - word] = 0;
    const char *serial = value_of(text, "serial"), *rate = value_of(text, "rate");
    if (!serial || !rate || !text_of(text, "kind", kind, sizeof(kind))) return 0;
    f->kind = strcmp(kind, "pcm") == 0 ? KIND_PCM : strcmp(kind, "dop") == 0 ? KIND_DOP
            : strcmp(kind, "dsd") == 0 ? KIND_DSD : KIND_NONE;
    f->serial = (uint32_t)strtoul(serial, NULL, 10);
    f->rate_hz = atoi(rate);
    /* "unknown" is said, and takes back what was said before; any other word is no line. */
    if ((f->kind == KIND_NONE && strcmp(kind, "unknown") != 0) || f->rate_hz <= 0) return 0;
    if (!text_of(text, "group", group, sizeof(group)) || sscanf(group, "%u.%u.%u.%u", &a, &b, &c, &d) != 4
        || a > 255 || b > 255 || c > 255 || d > 255) return 0;
    f->group.s_addr = htonl(a << 24 | b << 16 | c << 8 | d);
    const char *at = value_of(text, "channels");
    f->channels = at ? atoi(at) : 1;
    if (f->channels < 1 || f->channels > UNICAST_MAX_CH) return 0;
    at = value_of(text, "dsd_bytes");
    f->dsd_bytes = at ? atoi(at) : 0;
    if ((f->kind == KIND_DSD) != (f->dsd_bytes > 0) || f->dsd_bytes > 32) return 0;
    if ((at = value_of(text, "from")) != NULL) {
        f->from_known = 1;
        f->from_ts = (uint32_t)strtoul(at, NULL, 10);
    }
    if (value_of(text, "card") && !text_of(text, "card", f->card, sizeof(f->card))) return 0;
    return 1;
}

int endpoint_get(const char *msg, size_t len, struct endpoint *e)
{
    const size_t word = strlen(ENDPOINT_WORD " ");
    char text[DISCOVER_MAX + 1];
    memset(e, 0, sizeof(*e));
    if (len <= word || len > DISCOVER_MAX || memcmp(msg, ENDPOINT_WORD " ", word) != 0) return 0;
    memcpy(text, msg + word, len - word);
    text[len - word] = 0;
    if (!text_of(text, "id", e->id, sizeof(e->id)) || !e->id[0]) return 0;
    if (value_of(text, "card") && !text_of(text, "card", e->card, sizeof(e->card))) return 0;
    if (value_of(text, "sender") && !text_of(text, "sender", e->sender, sizeof(e->sender))) return 0;
    const char *at = value_of(text, "native_dsd");
    e->native_dsd = at && strncmp(at, "true", 4) == 0;
    return 1;
}

void endpoint_id(char out[20], const char *dac)
{
    char machine[128] = "";
#ifdef __APPLE__
    uuid_t u;
    const struct timespec none = { 0, 0 };
    if (gethostuuid(u, &none) == 0) uuid_unparse(u, machine);
#else
    FILE *f = fopen("/etc/machine-id", "r");
    if (f) {
        if (!fgets(machine, sizeof(machine), f)) machine[0] = 0;
        fclose(f);
    }
#endif
    if (!machine[0] && gethostname(machine, sizeof(machine) - 1) != 0) machine[0] = 0;
    uint64_t h = 1469598103934665603ull;       /* FNV-1a */
    for (const char *p = "aoimmersive-rx "; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    for (const char *p = machine; *p && *p != '\n'; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    h = (h ^ '/') * 1099511628211ull;
    for (const char *p = dac; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    snprintf(out, 20, "%016llx", (unsigned long long)h);
}

/* Is `other` on a network that this machine is on? */
static int near(struct in_addr other)
{
    struct ifaddrs *all = NULL;
    int same = 0;
    if (getifaddrs(&all) != 0) return 0;
    for (const struct ifaddrs *a = all; a && !same; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !a->ifa_netmask) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        const uint32_t mine = ((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr;
        const uint32_t mask = ((const struct sockaddr_in *)(const void *)a->ifa_netmask)->sin_addr.s_addr;
        same = (mine & mask) == (other.s_addr & mask);
    }
    freeifaddrs(all);
    return same;
}

/* ---- The thread that says it ------------------------------------------ */

static struct {
    pthread_t        thread;
    int              running, fd;
    pthread_mutex_t  lock;
    struct endpoint  fixed;
    int              has_health;       /* under the lock, as `fixed` is */
    struct endpoint_health health;
    uint64_t         start_ns;
    atomic_int       stop;
    _Atomic uint64_t packet_ns;        /* 0: none yet */
    atomic_int       rate_hz;
    _Atomic uint64_t missing_ms;
    atomic_int       clock;            /* index into clocks[] */
    _Atomic uint64_t turns;            /* of the loop that is watched */
    _Atomic uint64_t limit_ns;         /* 0: not watched */
    void             (*stuck)(double);
    void             (*_Atomic set)(const struct set_msg *);
    atomic_int       hear_fd;          /* -1: it does not listen to other receivers */
    _Atomic uint64_t hear_ns;          /* since when it does */
    _Atomic uint64_t other_ns;         /* when one of the same card was last heard; 0: never */
    char             stream_card[UNICAST_NAME];    /* under the lock: FORMAT_WORD lines are kept of this card, if any, */
    struct in_addr   stream_group;                 /* ... whose streams include the one to this group */
    struct format_msg format;                      /* the last of them, */
    uint64_t         format_ns;                    /* ... and when it came; 0: none */
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .hear_fd = -1 };

static const char *const clocks[] = { "", "PTP", "sender", "arrival", "PTP, held" };

/* The clock that ravenna-rx times its packets by. CLOCK_MONOTONIC is another
 * one: on macOS by however long the machine has slept, on Linux by all that
 * its clock has been steered since it started. */
static uint64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void *say(void *arg)
{
    (void)arg;
    uint64_t seen = 0, still_ns = 0;
    while (!atomic_load(&g.stop)) {
        pthread_mutex_lock(&g.lock);
        struct endpoint e = g.fixed;
        e.has_health = g.has_health;
        e.health = g.health;
        pthread_mutex_unlock(&g.lock);
        char line[DISCOVER_MAX + 1];
        const uint64_t now = mono_ns(), last = atomic_load(&g.packet_ns);
        e.receiving = last != 0 && now - last < 1000000000ull;
        e.rate_hz = atomic_load(&g.rate_hz);
        e.missing_ms = atomic_load(&g.missing_ms);
        e.up_s = (now - g.start_ns) / 1000000000ull;
        snprintf(e.clock, sizeof(e.clock), "%s", clocks[atomic_load(&g.clock)]);
        discover_send(g.fd, line, endpoint_put(line, &e));
        /* In short naps, so that stopping does not wait. */
        for (int i = 0; i < 20 && !atomic_load(&g.stop); i++) {
            const uint64_t nap_ns = ENDPOINT_EVERY_NS / 20;
            const struct timespec nap = { 0, (long)nap_ns };
            const uint64_t before = mono_ns();
            nanosleep(&nap, NULL);
            /* Answers to what was said come to the same socket. */
            void (*const set)(const struct set_msg *) = atomic_load(&g.set);
            for (int k = 0; set && k < 8; k++) {
                char msg[DISCOVER_MAX + 1];
                struct sockaddr_in who;
                socklen_t wlen = sizeof(who);
                const ssize_t n = recvfrom(g.fd, msg, sizeof(msg), MSG_DONTWAIT, (struct sockaddr *)&who, &wlen);
                if (n <= 0) break;
                if (who.sin_family != AF_INET || !near(who.sin_addr)) continue;
                /* Each change starts the receiver again: not more often than this. */
                if (mono_ns() - g.start_ns < SET_EVERY_NS) continue;
                struct set_msg m;
                pthread_mutex_lock(&g.lock);
                const int ok = set_get(msg, (size_t)n, &g.fixed, &m);
                pthread_mutex_unlock(&g.lock);
                if (ok) set(&m);
            }
            /* Other receivers, to know whether this one is alone with its card. */
            const int hear_fd = atomic_load(&g.hear_fd);
            for (int k = 0; hear_fd >= 0 && k < 32; k++) {
                char msg[DISCOVER_MAX + 1];
                struct endpoint other;
                struct sockaddr_in who;
                socklen_t wlen = sizeof(who);
                const ssize_t n = recvfrom(hear_fd, msg, sizeof(msg), MSG_DONTWAIT, (struct sockaddr *)&who, &wlen);
                if (n <= 0) break;
                struct format_msg f;
                if (format_get(msg, (size_t)n, &f)) {
                    /* What a receiver is silent for: not from beyond its own networks. */
                    if (who.sin_family != AF_INET || !near(who.sin_addr)) continue;
                    pthread_mutex_lock(&g.lock);
                    /* Of the sender whose streams these are: another sender of
                     * the same room has groups of its own, and its line is
                     * about those. */
                    const uint32_t off = ntohl(g.stream_group.s_addr) - ntohl(f.group.s_addr);
                    if (g.stream_group.s_addr && off < (uint32_t)f.channels
                        && (!g.stream_card[0] || strcasecmp(f.card, g.stream_card) == 0)) {
                        g.format = f;
                        g.format_ns = mono_ns();
                    }
                    pthread_mutex_unlock(&g.lock);
                    continue;
                }
                if (!endpoint_get(msg, (size_t)n, &other)) continue;
                pthread_mutex_lock(&g.lock);
                const int same = g.fixed.card[0] && strcasecmp(other.card, g.fixed.card) == 0 &&
                                 strcmp(other.id, g.fixed.id) != 0;
                pthread_mutex_unlock(&g.lock);
                if (same) atomic_store(&g.other_ns, mono_ns());
            }
            /* The loop is stuck for as long as this thread ran and saw no
             * turn of it. A nap that took far longer than it should was the
             * machine asleep, or this thread kept waiting: not counted. */
            const uint64_t turns = atomic_load(&g.turns), limit = atomic_load(&g.limit_ns);
            const uint64_t took = mono_ns() - before;
            if (turns != seen || limit == 0) {
                seen = turns;
                still_ns = 0;
            } else {
                still_ns += took < 2 * nap_ns ? took : nap_ns;
                if (still_ns >= limit) {
                    g.stuck((double)still_ns * 1e-9);
                    still_ns = 0;
                }
            }
        }
    }
    return NULL;
}

int announce_start(const struct endpoint *e)
{
    if (g.running) return 0;
    g.fd = discover_socket();
    if (g.fd < 0) return -1;
    g.fixed = *e;
    g.start_ns = mono_ns();
    atomic_store(&g.stop, 0);
    if (pthread_create(&g.thread, NULL, say, NULL) != 0) {
        close(g.fd);
        return -1;
    }
    g.running = 1;
    return 0;
}

void announce_alive(void)
{
    atomic_fetch_add_explicit(&g.turns, 1, memory_order_relaxed);
}

void announce_watch(double limit_s, void (*stuck)(double s))
{
    g.stuck = stuck;
    atomic_store(&g.limit_ns, stuck ? (uint64_t)(limit_s * 1e9) : 0);
}

void announce_settable(void (*set)(const struct set_msg *m))
{
    atomic_store(&g.set, set);
}

void announce_hear(struct in_addr on)
{
    if (atomic_load(&g.hear_fd) >= 0) return;
    const int fd = discover_listen(on);
    if (fd < 0) return;
    atomic_store(&g.hear_ns, mono_ns());
    atomic_store(&g.hear_fd, fd);
}

void announce_stream(const char *card, struct in_addr group)
{
    pthread_mutex_lock(&g.lock);
    snprintf(g.stream_card, sizeof(g.stream_card), "%s", card ? card : "");
    g.stream_group = group;
    g.format_ns = 0;
    pthread_mutex_unlock(&g.lock);
}

int announce_format(struct format_msg *f)
{
    pthread_mutex_lock(&g.lock);
    const int fresh = g.format_ns && mono_ns() - g.format_ns < FORMAT_FRESH_NS;
    if (fresh) *f = g.format;
    pthread_mutex_unlock(&g.lock);
    return fresh;
}

int announce_others(void)
{
    if (atomic_load(&g.hear_fd) < 0) return -1;
    pthread_mutex_lock(&g.lock);
    const int named = g.fixed.card[0] != 0;
    pthread_mutex_unlock(&g.lock);
    if (!named) return -1;
    const uint64_t now = mono_ns(), other = atomic_load(&g.other_ns);
    if (other && now - other < OTHERS_GONE_NS) return 1;
    return now - atomic_load(&g.hear_ns) >= 2 * ENDPOINT_EVERY_NS + ENDPOINT_EVERY_NS / 2 ? 0 : -2;
}

void announce_text(const struct endpoint *e)
{
    pthread_mutex_lock(&g.lock);
    char label[sizeof(g.fixed.label)];
    memcpy(label, g.fixed.label, sizeof(label));
    g.fixed = *e;
    memcpy(g.fixed.label, label, sizeof(label));
    pthread_mutex_unlock(&g.lock);
}

void announce_label(const char *label)
{
    pthread_mutex_lock(&g.lock);
    snprintf(g.fixed.label, sizeof(g.fixed.label), "%s", label);
    pthread_mutex_unlock(&g.lock);
}

void announce_packet(uint64_t at_ns)
{
    atomic_store_explicit(&g.packet_ns, at_ns ? at_ns : 1, memory_order_relaxed);
}

void announce_state(int rate_hz, uint64_t missing_ms, const char *clock)
{
    int c = 0;
    for (int i = 1; i < (int)(sizeof(clocks) / sizeof(clocks[0])); i++)
        if (strcmp(clock, clocks[i]) == 0) c = i;
    atomic_store_explicit(&g.rate_hz, rate_hz, memory_order_relaxed);
    atomic_store_explicit(&g.missing_ms, missing_ms, memory_order_relaxed);
    atomic_store_explicit(&g.clock, c, memory_order_relaxed);
}

void announce_health(const struct endpoint_health *h)
{
    /* From the loop that plays: it does not wait for the thread that announces. */
    if (pthread_mutex_trylock(&g.lock) != 0) return;
    g.health = *h;
    g.has_health = 1;
    pthread_mutex_unlock(&g.lock);
}

void announce_stop(void)
{
    if (!g.running) return;
    atomic_store(&g.stop, 1);
    pthread_join(g.thread, NULL);
    close(g.fd);
    g.running = 0;
}
