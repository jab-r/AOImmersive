/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* clock-test: the receiver's clock sources against a simulated network, and
 * the unicast messages. "Error" is the receiver's time minus the sender's. */

#include "rx_clock.h"
#include "unicast.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define RATE 48000
#define SEC  1000000000ull

static int fails;

static double uniform(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return ((double)(x * 0x2545F4914F6CDD1Dull >> 12) + 0.5) / 4503599627370496.0;
}

static double expo(double mean) { return -mean * log(uniform()); }

/* The sender's PTP time as a function of the receiver's monotonic clock. */
#define EPOCH 1797382959000000000ull
static double crystal_ppm = 30.0;
static uint64_t ptp_at(uint64_t mono) { return EPOCH + mono + (uint64_t)(int64_t)((double)mono * crystal_ppm * 1e-6); }
static uint64_t mono_at(uint64_t ptp)
{
    return (uint64_t)((double)(ptp - EPOCH) / (1.0 + crystal_ppm * 1e-6));
}

/* CLOCK_TAI on the receiver: right until `fail_at`, then runs off. */
static uint64_t fail_at, heal_at;
static double fail_ppm, fail_step_ns;
static uint64_t tai(uint64_t mono)
{
    uint64_t t = ptp_at(mono);
    if (fail_at && mono >= fail_at && (!heal_at || mono < heal_at))
        t += (uint64_t)(int64_t)(fail_step_ns + (double)(mono - fail_at) * fail_ppm * 1e-6);
    return t;
}

static void check(const char *what, int ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

static double err_ms(const struct rx_clock *c, uint64_t mono)
{
    return (double)(int64_t)(rx_clock_at(c, mono) - ptp_at(mono)) * 1e-6;
}

static uint32_t ts_of(uint64_t ptp)
{
    return (uint32_t)(ptp / SEC * RATE + ptp % SEC * RATE / SEC);
}

/* A wired stream, 1000 packets a second, from monotonic time a to b. */
static void wired(struct rx_clock *c, uint64_t a, uint64_t b, double *worst)
{
    for (uint64_t k = a / 1000000; k < b / 1000000; k++) {
        const uint64_t ptp = EPOCH / SEC * SEC + k * 1000000;
        const uint64_t at = mono_at(ptp) + 60000 + (uint64_t)expo(40e3);
        rx_clock_packet(c, ts_of(ptp), at);
        if (worst && rx_clock_ready(c)) *worst = fmax(*worst, fabs(err_ms(c, at)));
    }
}

static void test_arrival(void)
{
    struct rx_clock c;
    double w = 0;

    printf("PTP is good\n");
    fail_at = 0;
    rx_clock_init(&c, RX_CLOCK_NONE, RATE, 5000000);
    c.automatic = 1;
    c.tai = tai;
    wired(&c, 10 * SEC, 130 * SEC, &w);
    check("stays on PTP", c.source == RX_CLOCK_PTP && c.changes == 1 && w < 1e-3);

    printf("PTP stops and the system clock runs off at 100 ppm, then returns\n");
    fail_at = 130 * SEC; fail_ppm = 100; fail_step_ns = 0; heal_at = 400 * SEC;
    w = 0;
    wired(&c, 130 * SEC, 300 * SEC, &w);
    printf("  source %s, worst error %.2f ms, now %.3f ms\n",
           c.source == RX_CLOCK_ARRIVAL ? "arrival" : "other", w, err_ms(&c, 300 * SEC));
    check("takes over from the stream", c.source == RX_CLOCK_ARRIVAL && c.changes == 2
          && w < 1.6 && fabs(err_ms(&c, 300 * SEC)) < 0.1);
    wired(&c, 300 * SEC, 420 * SEC, NULL);
    check("goes back to PTP", c.source == RX_CLOCK_PTP && c.changes == 3);

    printf("the system clock jumps by two seconds\n");
    fail_at = 420 * SEC; fail_ppm = 0; fail_step_ns = 2e9; heal_at = 0;
    w = 0;
    wired(&c, 420 * SEC, 430 * SEC, &w);
    check("takes over from the stream at once", c.source == RX_CLOCK_ARRIVAL && w < 0.7
          && fabs(err_ms(&c, 430 * SEC)) < 0.1);

    printf("no PTP at all: the system clock is 37 s and 80 ms off\n");
    fail_at = 1; fail_step_ns = -37.08e9;
    rx_clock_init(&c, RX_CLOCK_NONE, RATE, 5000000);
    c.automatic = 1;
    c.tai = tai;
    wired(&c, 10 * SEC, 10 * SEC + 200000000, NULL);
    check("not ready at first", !rx_clock_ready(&c));
    w = 0;
    wired(&c, 10 * SEC + 200000000, 70 * SEC, &w);
    /* The timestamps count from a wrapped start, so compare within a wrap. */
    const double off = fmod(err_ms(&c, 70 * SEC), 4294967296.0 / RATE * 1e3);
    printf("  behind the sender by the network's delay: %.3f ms\n", -off);
    check("plays by arrival", c.source == RX_CLOCK_ARRIVAL && fabs(off) < 0.2);

    printf("no PTP, but the system clock is only 20 ms off, and 100 ms are allowed\n");
    struct rx_clock n;
    fail_step_ns = 20e6;
    rx_clock_init(&n, RX_CLOCK_NONE, RATE, 100000000);
    n.automatic = 1;
    n.tai = tai;
    wired(&n, 10 * SEC, 30 * SEC, NULL);
    check("is not taken for PTP", n.source == RX_CLOCK_ARRIVAL && fabs(err_ms(&n, 30 * SEC)) < 0.2);

    printf("the stream stops for a minute\n");
    const double o2 = fmod(err_ms(&c, 130 * SEC), 4294967296.0 / RATE * 1e3);
    char d[128];
    rx_clock_describe(&c, 130 * SEC, d, sizeof(d));
    printf("  %s, moved %.3f ms\n", d, o2 - off);
    check("time runs on at the learned rate", fabs(o2 - off) < 0.3 && strstr(d, "on its own for 60 s") != NULL);
}

/* Requests over Wi-Fi as measured on 2026-12-16: 1 ms each way, usually a
 * little more, now and then tens of milliseconds. */
static double wifi_delay(void)
{
    double d = 0.95e6 + expo(0.25e6);
    if (uniform() < 0.04) d += expo(10e6);
    return d;
}

/* A busy channel: packets to the receiver wait for a turn, up to 30 ms. */
static double busy_delay(void) { return 1e6 + uniform() * 30e6; }

static void test_sender(int busy, double lim_first, double lim_rms, double lim_worst)
{
    printf("the sender's clock over %s Wi-Fi, ten runs of five minutes\n", busy ? "very busy" : "ordinary");
    double worst = 0, sum2 = 0, first = 0;
    long n = 0;
    for (int run = 0; run < 10; run++) {
        struct rx_clock c;
        rx_clock_init(&c, RX_CLOCK_SENDER, RATE, 100000000);
        c.tai = tai;
        crystal_ppm = run * 8.0 - 36.0;
        uint64_t ready = 0;
        for (uint64_t t1 = 10 * SEC; t1 < 310 * SEC; t1 += UNICAST_ASK_NS) {
            const uint64_t at = t1 + (uint64_t)wifi_delay(), back = at + 30000;
            const uint64_t t4 = back + (uint64_t)(busy ? busy_delay() : wifi_delay());
            rx_clock_reply(&c, t1, ptp_at(at), ptp_at(back), t4, 7);
            if (!rx_clock_ready(&c)) continue;
            const double e = err_ms(&c, t4);
            if (!ready) { ready = t4; first = fmax(first, fabs(e)); }
            if (t4 > ready + 60 * SEC) {
                worst = fmax(worst, fabs(e));
                sum2 += e * e;
                n++;
            }
        }
        if (!ready || ready > 12 * SEC) { printf("  not ready in time\n"); fails++; }
        if (run == 9) {
            const double e0 = err_ms(&c, 310 * SEC), e1 = err_ms(&c, 370 * SEC);
            printf("  a minute without replies: moved %.3f ms\n", e1 - e0);
            check("time runs on at the learned rate", fabs(e1 - e0) < (busy ? 1.0 : 0.3));
            /* The sender's clock jumps and says so. */
            uint64_t t1 = 370 * SEC;
            for (int k = 0; k < 24; k++, t1 += UNICAST_ASK_NS)
                rx_clock_reply(&c, t1, ptp_at(t1 + 1000000) + 300000000, ptp_at(t1 + 1030000) + 300000000,
                               t1 + 2030000, 8);
            check("follows a jump of the sender's clock", fabs(err_ms(&c, t1) - 300.0) < 0.5);
        }
    }
    const double rms = sqrt(sum2 / (double)n);
    printf("  error: %.2f ms at most at the start; after a minute %.3f ms RMS, %.3f worst\n", first, rms, worst);
    check("accuracy", first < lim_first && rms < lim_rms && worst < lim_worst);
    crystal_ppm = 30.0;
}

static void test_messages(void)
{
    uint8_t b[UNICAST_MAX_MSG + 1];
    struct unicast_request q = { .bye = 0, .seq = 5, .cookie = 0xDEADBEEF, .t1_ns = 0x0123456789ABCDEFull,
                                 .channels = 2 }, q2;
    q.group[0].s_addr = htonl(0xEF45010A);
    q.group[1].s_addr = htonl(0xEF45010B);
    size_t n = unicast_put_request(b, &q);
    int ok = unicast_get_request(b, n, &q2) == 0 && q2.seq == 5 && q2.cookie == q.cookie
        && q2.t1_ns == q.t1_ns && q2.channels == 2 && q2.group[1].s_addr == q.group[1].s_addr;
    for (size_t k = 0; k < n; k++) ok &= unicast_get_request(b, k, &q2) != 0;
    ok &= unicast_get_request(b, n + 1, &q2) != 0;
    struct unicast_reply r = { .status = UNICAST_NO_CHANNEL, .seq = 9, .cookie = 3, .epoch = 4, .rate_hz = 96000,
                               .t1_ns = 1, .t2_ns = 2ull << 40, .t3_ns = 3ull << 50 }, r2;
    n = unicast_put_reply(b, &r);
    ok &= unicast_get_reply(b, n, &r2) == 0 && r2.status == r.status && r2.rate_hz == 96000
        && r2.t2_ns == r.t2_ns && r2.t3_ns == r.t3_ns && r2.epoch == 4;
    for (size_t k = 0; k < n; k++) ok &= unicast_get_reply(b, k, &r2) != 0;
    ok &= unicast_get_request(b, n, &q2) != 0;
    q.channels = UNICAST_MAX_CH;
    ok &= unicast_put_request(b, &q) <= UNICAST_MAX_MSG && unicast_get_request(b, UNICAST_MAX_MSG, &q2) == 0;
    check("unicast messages", ok);
}

int main(void)
{
    test_messages();
    test_arrival();
    test_sender(0, 0.8, 0.06, 0.25);
    test_sender(1, 8.0, 0.4, 1.0);
    printf("clock-test: %s\n", fails ? "FAIL" : "ALL PASS");
    return fails != 0;
}
