/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* stream-tool: sends mono RTP streams and checks what ravenna-rx recorded.
 *
 *   stream-tool send IFACE_ADDR GROUP STREAMS SECONDS TSFILE [LOSE STOP [GROUP2 LOSE2 LATE_MS [OTHER]]]
 *   stream-tool check RAWFILE TSFILE SECONDS CH... [missing CH MIN MAX]
 *
 * `send` stamps packets with CLOCK_TAI, as a PTP-locked sender does. LOSE
 * drops every LOSE-th packet of stream 1; STOP stops stream 1 for the middle
 * third. The group of stream i is GROUP + i.
 *
 * With GROUP2 every packet is sent a second time, to GROUP2 + i and LATE_MS
 * later, as SMPTE ST 2022-7 has it. LOSE2 drops three in every LOSE2 of these
 * copies, of every stream, and never one whose first sending LOSE dropped if
 * the two numbers are the same. OTHER makes them another stream instead of
 * copies: another SSRC and other samples.
 *
 * `check` wants the recording to
 * hold, on every frame, the same instant of each listed stream. */

#include "rtp.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define PKT 48

static uint32_t value(int ch, uint32_t ts)
{
    uint32_t x = ts * 2654435761u ^ (uint32_t)(ch + 1) * 0x9E3779B1u;
    x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13;
    return (x & 0xFFFFFFu) | 1u;
}

/* Packet k of stream c, to group + c. */
static int packet(int fd, struct in_addr group, int c, int k, uint32_t ts, int other)
{
    uint8_t b[RTP_HDR_LEN + PKT * 3];
    rtp_hdr_build((struct rtp_hdr *)b, 98, (uint16_t)k, ts, (other ? 5000u : 1000u) + (uint32_t)c);
    for (uint32_t i = 0; i < PKT; i++) {
        const uint32_t v = value(other ? c + 100 : c, ts + i);
        uint8_t *p = b + RTP_HDR_LEN + i * 3;
        p[0] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v;
    }
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(5004) };
    to.sin_addr.s_addr = htonl(ntohl(group.s_addr) + (uint32_t)c);
    if (sendto(fd, b, sizeof(b), 0, (struct sockaddr *)&to, sizeof(to)) < 0) { perror("sendto"); return -1; }
    return 0;
}

static int do_send(int argc, char **a)
{
    const int streams = atoi(a[2]), packets = (int)(atof(a[3]) * 1000);
    const int lose = argc > 5 ? atoi(a[5]) : 0, stop = argc > 6 ? atoi(a[6]) : 0;
    const int copies = argc > 9, lose2 = copies ? atoi(a[8]) : 0, late = copies ? atoi(a[9]) : 0;
    const int other = argc > 10;
    struct in_addr g2 = { 0 };
    if (copies) inet_pton(AF_INET, a[7], &g2);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct in_addr ifa, g;
    const unsigned char one = 1, ttl = 0;
    inet_pton(AF_INET, a[0], &ifa);
    inet_pton(AF_INET, a[1], &g);
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa)) ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, 1) ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &one, 1)) { perror("setsockopt"); return 1; }
    struct timespec t;
    clock_gettime(CLOCK_TAI, &t);
    uint64_t ms = (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000 + 20;
    FILE *f = fopen(a[4], "w");
    if (!f) return 1;
    fprintf(f, "%u\n", (uint32_t)(ms * PKT));
    fclose(f);
    int64_t worst = 0;
    int stalls = 0, split = 0;
    for (int k = 0; k < packets + late; k++, ms++) {
        const uint32_t ts = (uint32_t)(ms * PKT);
        const struct timespec due = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000 };
        clock_nanosleep(CLOCK_TAI, TIMER_ABSTIME, &due, NULL);
        struct timespec b0;
        clock_gettime(CLOCK_TAI, &b0);
        for (int c = 0; c < streams && k < packets; c++) {
            if (c == 1 && lose && k % lose == lose / 2) continue;
            if (c == 1 && stop && k >= packets / 3 && k < packets * 2 / 3) continue;
            if (packet(fd, g, c, k, ts, 0) < 0) return 1;
        }
        /* The copies of what was sent LATE_MS ago. */
        for (int c = 0; c < streams && copies && k >= late; c++) {
            const int was = k - late;
            if (lose2 && was % lose2 >= 10 && was % lose2 < 13) continue;
            if (packet(fd, g2, c, was, ts - (uint32_t)(late * PKT), other) < 0) return 1;
        }
        clock_gettime(CLOCK_TAI, &t);
        const int64_t late = (int64_t)(t.tv_sec - due.tv_sec) * 1000000000 + t.tv_nsec - due.tv_nsec;
        if (late > worst) worst = late;
        stalls += late > 1000000;
        split += (int64_t)(t.tv_sec - b0.tv_sec) * 1000000000 + t.tv_nsec - b0.tv_nsec > 1000000;
    }
    printf("  sender: packets more than 1 ms late %d, worst %.2f ms; paused in "
           "the middle of a set %d times\n", stalls, (double)worst * 1e-6, split);
    return 0;
}

static int do_check(int argc, char **a)
{
    int ch[64], n = 0, i = 3, miss_ch = -1;
    long miss_min = 0, miss_max = 0;
    for (; i < argc && strcmp(a[i], "missing") != 0 && n < 64; i++) ch[n++] = atoi(a[i]);
    if (i + 3 < argc) { miss_ch = atoi(a[i + 1]); miss_min = atol(a[i + 2]); miss_max = atol(a[i + 3]); }
    FILE *f = fopen(a[1], "r");
    uint32_t ts = 0;
    if (!f || fscanf(f, "%u", &ts) != 1) { printf("no timestamp file\n"); return 1; }
    fclose(f);
    const long want = (long)(atof(a[2]) * 1000) * PKT;
    f = fopen(a[0], "rb");
    if (!f) { perror(a[0]); return 1; }
    long frames = 0, wrong = 0, missing[64] = { 0 };
    uint8_t row[64 * 3];
    while (fread(row, 3, (size_t)n, f) == (size_t)n) {
        for (int c = 0; c < n; c++) {
            const uint32_t v = (uint32_t)row[c * 3] | (uint32_t)row[c * 3 + 1] << 8 | (uint32_t)row[c * 3 + 2] << 16;
            if (v == value(ch[c], ts + (uint32_t)frames)) continue;
            if (v == 0) missing[c]++;
            else wrong++;
        }
        frames++;
    }
    fclose(f);
    int ok = frames == want && wrong == 0;
    printf("  %ld of %ld frames, wrong samples %ld, silent samples", frames, want, wrong);
    for (int c = 0; c < n; c++) {
        printf(" %ld", missing[c]);
        ok &= ch[c] == miss_ch ? missing[c] >= miss_min && missing[c] <= miss_max : missing[c] == 0;
    }
    printf(": %s\n", ok ? "ok" : "FAIL");
    return !ok;
}

int main(int argc, char **argv)
{
    if (argc >= 7 && strcmp(argv[1], "send") == 0) return do_send(argc - 2, argv + 2);
    if (argc >= 6 && strcmp(argv[1], "check") == 0) return do_check(argc - 2, argv + 2);
    fprintf(stderr, "usage: see the top of test/stream_tool.c\n");
    return 2;
}
