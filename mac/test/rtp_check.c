/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* rtp-check: receive ravenna-tx's streams on the same Mac and check every
 * bit, every sequence number and the timing.
 *
 *   rtp-check gen FILE CHANNELS RATE SECONDS BITS     write a noise WAV
 *   rtp-check run IFACE GROUP CHANNELS RATE SECONDS PPM BITS|RAW
 *
 * `run` expects the sender to play a file from `gen`, and PTP time to come
 * from ptp-test-master with the same PPM. The expected samples are computed
 * here, not read through the sender's WAV code. The file starts at the first
 * packet that is not silent, and each packet's place in it follows from its
 * timestamp.
 *
 * With RAW, a path to interleaved big-endian 24-bit samples in stream order
 * (for example decoded by ffmpeg), the sender may play anything; the samples
 * must match that file. Checking starts one packet after the first sound. */

#include "test_clock.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_CH 64

static uint32_t noise(uint32_t ch, uint32_t frame)
{
    uint32_t x = frame * 2654435761u ^ (ch + 1u) * 0x9E3779B1u;
    x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13; x *= 0xC2B2AE35u; x ^= x >> 16;
    return x & 0xFFFFFFu;
}

static void le(FILE *f, uint32_t v, int n)
{
    while (n--) { fputc((int)(v & 0xFF), f); v >>= 8; }
}

static int gen(char **a)
{
    FILE *f = fopen(a[0], "wb");
    const uint32_t ch = (uint32_t)atoi(a[1]), rate = (uint32_t)atoi(a[2]);
    const uint32_t frames = (uint32_t)(atof(a[3]) * rate), b = (uint32_t)atoi(a[4]) / 8;
    if (!f) { perror(a[0]); return 1; }
    const uint32_t bytes = frames * ch * b;
    fwrite("RIFF", 1, 4, f); le(f, 36 + bytes, 4); fwrite("WAVEfmt ", 1, 8, f);
    le(f, 16, 4); le(f, 1, 2); le(f, ch, 2); le(f, rate, 4); le(f, rate * ch * b, 4);
    le(f, ch * b, 2); le(f, b * 8, 2); fwrite("data", 1, 4, f); le(f, bytes, 4);
    for (uint32_t i = 0; i < frames; i++)
        for (uint32_t c = 0; c < ch; c++) le(f, noise(c, i) >> (b == 2 ? 8 : 0), (int)b);
    return fclose(f) != 0;
}

static int cmp(const void *a, const void *b)
{
    const double d = *(const double *)a - *(const double *)b;
    return d < 0 ? -1 : d > 0;
}

static int run(char **a)
{
    const int ch = atoi(a[2]), rate = atoi(a[3]);
    const double seconds = atof(a[4]), ppm = atof(a[5]);
    const int bits = atoi(a[6]);
    uint32_t frames = (uint32_t)(seconds * rate);
    const uint8_t *raw = NULL;
    uint32_t skip = 0;
    if (strchr(a[6], '/')) {
        const int rf = open(a[6], O_RDONLY);
        struct stat st;
        if (rf < 0 || fstat(rf, &st) != 0 || st.st_size == 0) { perror(a[6]); return 1; }
        raw = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, rf, 0);
        if (raw == MAP_FAILED) { perror("mmap"); return 1; }
        close(rf);
        const uint64_t have = (uint64_t)st.st_size / (uint64_t)(ch * 3);
        if (have < frames) frames = (uint32_t)have;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, a[0], sizeof(ifr.ifr_name));
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ioctl(fd, SIOCGIFADDR, &ifr) != 0) { perror(a[0]); return 1; }
    const struct in_addr ifa = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
    struct in_addr g0;
    inet_pton(AF_INET, a[1], &g0);
    const int one = 1, rcv = 4 << 20;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    setsockopt(fd, IPPROTO_IP, IP_RECVDSTADDR, &one, sizeof(one));
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(5004) };
    if (bind(fd, (struct sockaddr *)&any, sizeof(any)) != 0) { perror("bind"); return 1; }
    for (int i = 0; i < ch; i++) {
        struct ip_mreq mr = { .imr_interface = ifa };
        mr.imr_multiaddr.s_addr = htonl(ntohl(g0.s_addr) + (uint32_t)i);
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr))) { perror("join"); return 1; }
    }
    struct timeval tv = { 60, 0 };   /* the sender waits for PTP first */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint32_t got[MAX_CH] = {0}, ts0 = 0, next_ts[MAX_CH] = {0};
    uint16_t seq[MAX_CH] = {0};
    int seen[MAX_CH] = {0}, have0 = 0;
    long lead = 0, pkts = 0, bad_samples = 0, samples = 0, seq_gaps = 0, ts_gaps = 0, ts0_diff = 0;
    const size_t cap = (size_t)(seconds * rate / 40 + 100);
    double *lat = malloc(cap * sizeof(double)), *gap = malloc(cap * sizeof(double));
    size_t nlat = 0, ngap = 0;
    uint64_t prev = 0;

    for (;;) {
        uint8_t b[2048], ctl[128];
        struct iovec iov = { b, sizeof(b) };
        struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
        const ssize_t n = recvmsg(fd, &m, 0);
        const uint64_t host = test_host_ns();
        if (n < 0) break;
        if (pkts == 0 && lead == 0) { tv.tv_sec = 2; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); }
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        if (!c || n < 12) continue;
        struct in_addr d;
        memcpy(&d, CMSG_DATA(c), sizeof(d));
        const uint32_t i = ntohl(d.s_addr) - ntohl(g0.s_addr);
        if (i >= (uint32_t)ch) continue;
        const uint16_t sq = (uint16_t)(b[2] << 8 | b[3]);
        const uint32_t ts = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
        const int ns = (int)(n - 12) / 3;
        if (!have0) {
            int loud = 0;
            for (int k = 12; k < n; k++) loud |= b[k];
            if (!loud) { lead++; continue; }
            ts0 = ts;
            have0 = 1;
            if (raw) {
                uint64_t z = 0;
                while (z < (uint64_t)frames * (uint64_t)ch * 3 && !raw[z]) z++;
                skip = (uint32_t)(z / (uint64_t)(ch * 3)) / (uint32_t)ns * (uint32_t)ns + (uint32_t)ns;
                ts0 += (uint32_t)ns;
            }
        }
        if ((int32_t)(ts - ts0) < 0) { lead++; continue; }
        pkts++;
        if (!seen[i]) {
            seen[i] = 1;
            if (ts != ts0) ts0_diff++;
        } else {
            if (sq != (uint16_t)(seq[i] + 1)) seq_gaps++;
            if (ts != next_ts[i]) ts_gaps++;
        }
        seq[i] = sq;
        next_ts[i] = ts + (uint32_t)ns;
        got[i] += (uint32_t)ns;
        for (int k = 0; k < ns; k++) {
            const uint32_t pos = skip + ts - ts0 + (uint32_t)k;
            const uint8_t *s = b + 12 + k * 3;
            const uint32_t v = (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
            uint32_t want = pos < frames ? noise(i, pos) : 0;
            if (bits == 16) want &= 0xFFFF00u;
            if (raw && pos < frames) {
                const uint8_t *r = raw + ((uint64_t)pos * (uint64_t)ch + i) * 3;
                want = (uint32_t)r[0] << 16 | (uint32_t)r[1] << 8 | r[2];
            }
            if (v != want) bad_samples++;
            samples++;
        }
        if (i == 0 && nlat < cap) {
            /* True PTP time now, minus the PTP time in the packet. */
            const uint64_t ptp = test_ptp_ns(host, ppm), r = (uint64_t)rate;
            const uint64_t cnt = ptp / 1000000000ull * r + ptp % 1000000000ull * r / 1000000000ull;
            const uint64_t full = cnt + (uint64_t)(int64_t)(int32_t)(ts - (uint32_t)cnt);
            const uint64_t t = full / r * 1000000000ull + full % r * 1000000000ull / r;
            lat[nlat++] = (double)(int64_t)(ptp - t) * 1e-3;
            if (prev) gap[ngap++] = (double)(host - prev) * 1e-3;
            prev = host;
        }
    }
    if (pkts == 0) { printf("rtp-check: no packets received\nFAIL\n"); return 1; }
    int missing = 0, short_ch = 0;
    for (int i = 0; i < ch; i++) { missing += !seen[i]; short_ch += got[i] + skip < frames; }
    printf("  %d channels, %ld packets, %ld samples: wrong samples %ld, sequence gaps %ld, "
           "timestamp gaps %ld, silent channels %d, cut short %d, unequal start %ld, "
           "lead-in packets %ld\n",
           ch, pkts, samples, bad_samples, seq_gaps, ts_gaps, missing, short_ch, ts0_diff, lead);
    printf("  arrival after timestamp, median of each tenth of the run:");
    for (int k = 0; k < 10; k++) {
        const size_t a0 = nlat * (size_t)k / 10, n0 = nlat * (size_t)(k + 1) / 10 - a0;
        double *t = malloc((n0 + 1) * sizeof(double));
        memcpy(t, lat + a0, n0 * sizeof(double));
        qsort(t, n0, sizeof(double), cmp);
        printf(" %.0f", n0 ? t[n0 / 2] : 0.0);
        free(t);
    }
    printf(" us\n");
    qsort(lat, nlat, sizeof(double), cmp);
    qsort(gap, ngap, sizeof(double), cmp);
    printf("  arrival after timestamp: median %.0f us, 0.1%% %.0f, 99.9%% %.0f, min %.0f, max %.0f\n",
           lat[nlat / 2], lat[nlat / 1000], lat[nlat - 1 - nlat / 1000], lat[0], lat[nlat - 1]);
    printf("  packet spacing: median %.0f us, 0.1%% %.0f, 99.9%% %.0f, max %.0f\n",
           gap[ngap / 2], gap[ngap / 1000], gap[ngap - 1 - ngap / 1000], gap[ngap - 1]);
    const int bad = bad_samples || seq_gaps || ts_gaps || missing || short_ch || ts0_diff;
    printf("%s\n", bad ? "FAIL" : "PASS");
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc == 7 && strcmp(argv[1], "gen") == 0) return gen(argv + 2);
    if (argc == 9 && strcmp(argv[1], "run") == 0) return run(argv + 2);
    fprintf(stderr, "usage: see the top of test/rtp_check.c\n");
    return 2;
}
