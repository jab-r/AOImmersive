/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-rx — Ravenna / AES67 receiver that keeps playout on the PTP
 * timeline.
 *
 * One instance per DAC. It joins one RTP stream, or several mono streams
 * that become the channels of one DAC (L24 PCM; join.c), starts
 * playout at the PTP instant given by the stream's RTP timestamps plus a
 * link offset, and then holds that phase for as long as the stream plays:
 *
 *   measure   at random moments (dac_pos.h): when will the next sample
 *             reach the DAC, against when its timestamp says it should
 *   filter    sync_servo.c: averaged readings through a PI loop
 *   correct   asrc.c: band-limited interpolation, trimming the rate by the
 *             few ppm the DAC's crystal is off
 *
 * With --sync none the samples are passed through untouched, for a DAC
 * whose clock is itself steered from PTP.
 *
 * DSD comes as DoP in the L24, or as it is under a payload type of its own
 * (dsd_wire.h). That is made DoP where the packet arrives, at DoP's rate and
 * with DoP's timestamps, and all that follows knows DoP only.
 *
 * With --one-dac they are too, for a DAC that has no other to stay in step
 * with: it runs at its own speed, half a second of buffer takes up the
 * difference, and that is put right whenever there is silence. DSD, as DoP
 * in the stream, then reaches the DAC as it left the sender.
 *
 * The time comes from CLOCK_TAI disciplined to the stream's grandmaster
 * (ptp4l + phc2sys), or from the next best thing: rx_clock.c.
 * See docs/receiver.md. */

#include "asrc.h"
#include "clock_imxpll.h"
#include "clock_si5345.h"
#include "dac_pos.h"
#include "dsd_sync.h"
#include "dop_dacs.h"
#include "dsd_wire.h"
#include "conceal.h"
#include "copies.h"
#include "dac.h"
#include "discover.h"
#include "join.h"
#include "rate_find.h"
#include "rtp.h"
#include "rx_clock.h"
#include "rx_socket.h"
#include "sync_servo.h"
#include "find_card.h"
#include "unicast.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#define RX_BUF_BYTES          4096
#define MAX_CHANNELS          64
#define DEFAULT_PORT          5004
#define DEFAULT_RATE_HZ       48000
#define DEFAULT_DSD_PT        99              /* the payload type of native DSD; see dsd_wire.h */
#define DEFAULT_CHANNELS      1
#define DEFAULT_LINK_OFFSET_MS 5.0
#define DEFAULT_LATENCY_US    10000
#define FROM_LINK_OFFSET_MS   100.0           /* with --from */
#define ONE_LINK_OFFSET_MS    500.0           /* with --one-dac */
#define EXIT_RATE_CHANGED     3
#define LOOK_FIRST_NS         1500000000ull   /* at first: for a sender of the room that plays, before one that does not */
#define LOOK_EVERY_NS         1000000000ull   /* then: between looks at who plays to it */
#define LOOK_NS               600000000ull    /* a look: for all its senders to answer */
#define LOOK_GONE_NS          3000000000ull   /* with --iface: ours has not answered for this long, it has gone */
#define NOT_HERE_NS           3000000000ull   /* with --iface: ours plays and nothing has come for this long: its
                                               * streams do not get here, and it is asked for a copy instead */

#define SYNC_MAX_PPM          1000.0
#define SYNC_UPDATE_NS        100000000ull    /* servo step: 100 ms */
#define SYNC_LOG_NS           10000000000ull
#define HEALTH_EVERY_NS       1000000000ull   /* how it is doing, for the page of a sender */
#define HEALTH_LATE_NS        10000000000ull  /* "the latest a packet came" is of one to two of these */
#define SYNC_REPRIME_S        0.020           /* beyond this: restart playout */
#define ONE_REPRIME           0.7             /* with --one-dac, of the link offset */
#define ONE_FIX_S             0.001           /* less drift is left alone */
#define ONE_QUIET_S           0.050           /* silence before it is put right */
#define ONE_QUIET_LEVEL       16              /* of 2^23, -114 dB: dithered silence is below */
#define ONE_WAIT_NS           2000000000ull   /* between corrections, to measure again */
#define ONE_PCM_S             0.020           /* PCM for this long ends DSD */
#define ALONE_S               3.0             /* no other receiver for this long: alone again */
#define ALONE_QUIET_S         0.5             /* and silence for this long, to change in */
/* A sender still knows for a moment of a receiver that has stopped asking
 * without a word, and tells the one that starts in its place of it: of itself.
 * So "another receiver" from a sender counts once it has said so for this long. */
#define SAID_SETTLE_NS        (UNICAST_TIMEOUT_NS + 500000000ull)
#define ONE_ZERO_S            0.200           /* and so do zeros, which DSD never is */
#define SETTLE_DRIFT_S        0.0002          /* the DAC is steady when steps differ less than this, */
#define SETTLE_STEPS          2               /* ... so many times in a row */
#define SETTLE_MAX_STEPS      30
#define JUMP_MIN_S            0.0002          /* less is left to the servo */
#define JUMPS_MAX             3
#define SYNC_CHUNK_FRAMES     64
#define IN_FLIGHT_MAX         0.6             /* of the link offset; more blurs the readings */
#define START_LEAD_MAX_NS     1500000000ll
#define START_MARGIN_NS       2000000ll       /* time needed to get going */
#define START_SKIP_NS         1000000000ull   /* look this long for a start */
#define START_SPIN_NS         1000000ll       /* sleep only this last part */
#define REALIGN_RETRY_NS      5000000000ull
#define STREAM_LOG_NS         1000000000ull
#define ASK_AGAIN_NS          10000000000ull
#define RATE_FIND_NS          200000000ull    /* before playing; the sender starts with silence */
#define RATE_CHECK_NS         2000000000ull   /* while playing */
#define POLL_MAX_NS           200000000ll
/* A DAC that plays DoP, while nothing comes to play: see "Leaving DSD" in docs/receiver.md. */
#define HOLD_LOW_NS           10000000ll      /* queued less than this, or a quarter of the link offset: DSD's silence is put in, as much */
#define HOLD_MIN_NS           1500000ll       /* ...but not less than this, which the loop needs to be in time, up to half the offset */
#define HOLD_MAX_S            3.0             /* after this much of it the stream has ended */
#define LEAVE_IDLE_MS         250             /* of DSD's silence before the quiet PCM, for a DAC that had run dry */
#define SKEW_MS               10.0            /* ST 2022-7 class A: copies up to this far apart */
#define BLOCK_FRAMES          1024

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Only Linux keeps a clock on PTP time. Elsewhere this is the system's own
 * idea of the time, good for telling which second it is and never played by
 * (rx_clock.h, no_ptp). */
#ifdef CLOCK_TAI
#define HAVE_PTP_CLOCK 1
static uint64_t tai_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_TAI, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#else
#define HAVE_PTP_CLOCK 0
#define TAI_LESS_UTC_S 37
static uint64_t tai_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)(t.tv_sec + TAI_LESS_UTC_S) * 1000000000ull + (uint64_t)t.tv_nsec;
}
#endif

/* The machine's own crystal, which NTP does not touch. Every loop here reads
 * it on each of its turns, so a reading is also the sign that the receiver
 * is turning; see stuck(). */
static uint64_t mono_now_ns(void)
{
    struct timespec t;
    announce_alive();
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* The receiver has not read its clock for STUCK_S seconds while the machine
 * was awake: it is waiting in a call that does not return. Seen on a Mac that
 * had just woken, in the send of a request, for hours. Called from the thread
 * that announces. The receiver starts again as it does for a new room; what
 * it holds is given back by the system, but a clock part that it steered is
 * left where it was until the new start takes it over. */
#define STUCK_S 30.0

/* --settings FILE: what a sender's page has set is kept there and goes before
 * the same on the command line, so that it stays over a new start. The file
 * has a line for each: link_offset_ms=N, room=NAME, speakers=L,R,-, label=TEXT,
 * one_dac=1, dop=1. */
static char **g_argv;
static const char *g_settings;
static struct kept {
    double offset_ms;                      /* 0: none */
    int    has_speakers;
    char   speakers[160];
    int    has_room;                       /* also with "": in none, whatever --room says */
    char   room[32];
    char   label[32];
    int    one_dac;                        /* 1, 0, or -1: as the command line says */
    int    dop;                            /* likewise: the DAC takes DSD as DoP */
} g_kept = { .one_dac = -1, .dop = -1 };   /* what the file holds */
static double g_offset_ms;                 /* the one in use, as asked for */
static char g_speakers[160];               /* likewise, or "" */
static char g_room[32];
static int g_one_dac;
static int g_named;                        /* it plays speakers by their names, so they can be set */
static volatile sig_atomic_t g_set;        /* something was set: start again with it */
static volatile sig_atomic_t g_identify;   /* asked to say which box this is */
static const char *g_dac;
static int g_most;                         /* its channels, or 0 */

static void settings_read(const char *file, struct kept *k)
{
    FILE *f = fopen(file, "r");
    char line[256];
    memset(k, 0, sizeof(*k));
    k->one_dac = k->dop = -1;
    while (f && fgets(line, sizeof(line), f)) {
        double ms;
        line[strcspn(line, "\r\n")] = 0;
        if (sscanf(line, "link_offset_ms=%lf", &ms) == 1 && ms >= 0.25 && ms <= 1000.0) {
            k->offset_ms = ms;
        } else if (strncmp(line, "speakers=", 9) == 0 && line[9] && strlen(line + 9) < sizeof(k->speakers)) {
            snprintf(k->speakers, sizeof(k->speakers), "%s", line + 9);
            k->has_speakers = 1;
        } else if (strncmp(line, "room=", 5) == 0 && strlen(line + 5) < sizeof(k->room)) {
            snprintf(k->room, sizeof(k->room), "%s", line + 5);
            k->has_room = 1;
        } else if (strncmp(line, "label=", 6) == 0 && strlen(line + 6) < sizeof(k->label)) {
            snprintf(k->label, sizeof(k->label), "%s", line + 6);
        } else if (strcmp(line, "one_dac=1") == 0 || strcmp(line, "one_dac=0") == 0) {
            k->one_dac = line[8] == '1';
        } else if (strcmp(line, "dop=1") == 0 || strcmp(line, "dop=0") == 0) {
            k->dop = line[4] == '1';
        }
    }
    if (f) fclose(f);
}

static int settings_write(const struct kept *k)
{
    char tmp[1024];
    if (snprintf(tmp, sizeof(tmp), "%s.new", g_settings) >= (int)sizeof(tmp)) return -1;
    FILE *f = fopen(tmp, "w");
    int ok = f != NULL;
    if (ok && k->offset_ms > 0.0) ok = fprintf(f, "link_offset_ms=%.6g\n", k->offset_ms) > 0;
    if (ok && k->has_room) ok = fprintf(f, "room=%s\n", k->room) > 0;
    if (ok && k->has_speakers) ok = fprintf(f, "speakers=%s\n", k->speakers) > 0;
    if (ok && k->label[0]) ok = fprintf(f, "label=%s\n", k->label) > 0;
    if (ok && k->one_dac >= 0) ok = fprintf(f, "one_dac=%d\n", k->one_dac) > 0;
    if (ok && k->dop >= 0) ok = fprintf(f, "dop=%d\n", k->dop) > 0;
    if ((f && fclose(f) != 0) || !ok || rename(tmp, g_settings) != 0) {
        fprintf(stderr, "ravenna-rx: a sender's page set something, but %s cannot be written (%s); "
                        "staying as it is\n", g_settings, strerror(errno));
        return -1;
    }
    return 0;
}

/* Called from the thread that announces, see announce_settable(). */
static void set_kept(const struct set_msg *m)
{
    struct kept k = g_kept;
    if (g_set) return;
    if (m->identify) g_identify = 1;
    const int offset = m->link_offset_ms > 0.0 && fabs(m->link_offset_ms - g_offset_ms) >= 1e-6;
    const int room = m->has_room && strcasecmp(m->room, g_room) != 0;
    /* Speakers are a room's: in another one, those that come with it or none. */
    const int speakers = g_named && (m->has_speakers ? strcasecmp(m->speakers, g_speakers) != 0 : room && g_speakers[0]);
    const int label = m->has_label && strcmp(m->label, k.label) != 0;
    const int one = m->one_dac >= 0 && m->one_dac != g_one_dac;
    const int dop = m->dop != -1 && (m->dop == -2 ? -1 : m->dop) != g_kept.dop;
    if (!offset && !room && !speakers && !label && !one && !dop) return;
    if (offset) k.offset_ms = m->link_offset_ms;
    if (room) {
        snprintf(k.room, sizeof(k.room), "%s", m->room);
        k.has_room = 1;
    }
    if (speakers) {
        snprintf(k.speakers, sizeof(k.speakers), "%s", m->has_speakers ? m->speakers : "");
        k.has_speakers = k.speakers[0] != 0;
    }
    if (label) snprintf(k.label, sizeof(k.label), "%s", m->label);
    if (one) k.one_dac = m->one_dac;
    if (dop) k.dop = m->dop == -2 ? -1 : m->dop;
    if (settings_write(&k) != 0) return;
    if (label) {
        /* A name changes nothing that plays. */
        fprintf(stderr, "ravenna-rx: named \"%s\" from a sender's page; kept in %s\n", k.label, g_settings);
        announce_label(k.label);
    }
    if (offset)
        fprintf(stderr, "ravenna-rx: a link offset of %.6g ms was set from a sender's page (it was %.6g ms); kept in %s; "
                        "starting again with it\n", k.offset_ms, g_offset_ms, g_settings);
    if (room)
        fprintf(stderr, "ravenna-rx: put in %s%s from a sender's page (it was in %s%s); kept in %s; starting again there\n",
                k.room[0] ? "the room " : "no room", k.room, g_room[0] ? "the room " : "none", g_room, g_settings);
    if (speakers)
        fprintf(stderr, "ravenna-rx: the speakers %s were set from a sender's page (%s%s); kept in %s; "
                        "starting again with them\n", k.speakers[0] ? k.speakers : "(none)",
                g_speakers[0] ? "they were " : "none were set before", g_speakers, g_settings);
    if (one)
        fprintf(stderr, "ravenna-rx: set from a sender's page to %s; kept in %s; starting again so\n",
                k.one_dac ? "play at the DAC's own speed, bit for bit" : "keep step with other receivers", g_settings);
    if (dop)
        fprintf(stderr, "ravenna-rx: set from a sender's page to give the DAC DSD %s; kept in %s; starting again so\n",
                k.dop < 0 ? "as is known of it" : k.dop ? "as DoP, which it is said to take" : "in its own DSD format only",
                g_settings);
    g_kept = k;
    if (offset || room || speakers || one || dop) g_set = 1;
}

/* Which box is this, and which of its outputs is which: a quiet tone, on each
 * channel of the DAC in turn. The DAC must not be open. */
static void identify_now(void)
{
    const int ch = g_most > 0 ? g_most : 2, rate = 48000;
    long room = 0;
    int refused = 0;
    g_identify = 0;
    struct dac *d = dac_open(g_dac, ch, rate, 200000, &room, &refused);
    if (!d) {
        fprintf(stderr, "ravenna-rx: asked from a sender's page to sound, but the DAC cannot be opened for it\n");
        return;
    }
    fprintf(stderr, "ravenna-rx: asked from a sender's page to sound: a tone on each of the DAC's %d channels in turn\n", ch);
    static uint8_t buf[480 * MAX_CHANNELS * 3];
    int started = 0;
    for (int c = 0; c < ch && !g_stop && !g_set; c++) {
        for (int block = 0; block < 100; block++) {        /* a second: 0.7 s of tone and a pause */
            memset(buf, 0, sizeof(buf));
            for (int i = 0; block < 70 && i < 480; i++) {
                const int n = block * 480 + i;
                const double fade = n < 960 ? n / 960.0 : n > 70 * 480 - 960 ? (70 * 480 - n) / 960.0 : 1.0;
                const int32_t v = (int32_t)(sin(2.0 * M_PI * 440.0 * n / rate) * fade * 0.0316 * 8388607.0);
                uint8_t *at = buf + ((size_t)i * (size_t)ch + (size_t)c) * 3;
                at[0] = (uint8_t)v;
                at[1] = (uint8_t)(v >> 8);
                at[2] = (uint8_t)(v >> 16);
            }
            if (dac_write(d, buf, 480, (size_t)ch * 3) < 0) {
                c = ch;
                break;
            }
            if (!started && block == 9) {
                dac_start(d, 0);
                started = 1;
            }
            announce_alive();
        }
    }
    if (started) dac_drain(d);
    dac_close(d);
}

/* Before the receiver starts itself again: nothing it has open is to reach
 * the new start. They are marked to be closed by the exec and not closed here,
 * because a Mac's libraries guard descriptors of their own, and closing one
 * of those ends the program. */
static void leave_behind(void)
{
    for (int fd = 3; fd < 1024; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* For the places that wait before there is anything to play, for a room or
 * for its sender: there the new start needs nothing put back first. */
static void again_if_set(void)
{
    if (g_identify && !g_set && g_argv) identify_now();
    if (!g_set || !g_argv) return;
    leave_behind();
    execvp(g_argv[0], g_argv);
    perror("ravenna-rx: could not start again");
    _exit(EXIT_FAILURE);
}

static void stuck(double s)
{
    fprintf(stderr, "ravenna-rx: the receiver has not turned for %.0f s (a call that does not return); starting again\n", s);
    leave_behind();
    execvp(g_argv[0], g_argv);
    perror("ravenna-rx: could not start again");
    _exit(EXIT_FAILURE);
}

/* CLOCK_TAI at a recent monotonic time. */
static uint64_t tai_at(uint64_t mono_ns)
{
    uint64_t best = UINT64_MAX, tai = 0;
    /* An interruption between the readings would look like a jump. */
    for (int i = 0; i < 3 && best > 5000; i++) {
        const uint64_t a = mono_now_ns(), t = tai_now_ns(), b = mono_now_ns();
        if (b - a >= best) continue;
        best = b - a;
        tai = t - (a + (b - a) / 2 - mono_ns);
    }
    return tai;
}

static void sleep_ns(int64_t ns)
{
    const struct timespec wait = { (time_t)(ns / 1000000000ll), (long)(ns % 1000000000ll) };
#ifdef __linux__
    clock_nanosleep(CLOCK_MONOTONIC, 0, &wait, NULL);
#else
    nanosleep(&wait, NULL);
#endif
}

/* Wait until the socket has something, at most so long. Returns what poll()
 * would. */
static int wait_readable(int fd, int64_t ns)
{
    const struct timespec wait = { (time_t)(ns / 1000000000ll), (long)(ns % 1000000000ll) };
#ifdef __linux__
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    return ppoll(&pfd, 1, &wait, NULL);
#else
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    return pselect(fd + 1, &set, NULL, NULL, &wait, NULL);
#endif
}

static uint64_t play_now_ns(const struct rx_clock *c)
{
    return rx_clock_at(c, mono_now_ns());
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --iface IF --dac PCM --group ADDR [options]\n"
        "       %s --from HOST --dac PCM [--card NAME] [--speakers L,R] [options]\n"
        "       %s [--iface IF] --room NAME --dac PCM [--speakers L,R] [options]\n"
        "  --iface IF           network interface carrying the stream\n"
        "  --dac PCM            %s\n"
        "  --group ADDR         IPv4 multicast group of the stream; a unicast\n"
        "                       stream needs no --group. Several addresses,\n"
        "                       A,B[,C...], join mono streams: the first is the\n"
        "                       DAC's channel 1 and so on. The same address may\n"
        "                       be given twice\n"
        "  --from HOST[:PORT]   for Wi-Fi: ask the sender, `ravenna-tx --unicast`\n"
        "                       on HOST, for an own copy of the groups, and for\n"
        "                       the time. Needs no --iface, and takes the rate\n"
        "                       from the sender\n"
        "  --room NAME          play the room of that name, a sound card of\n"
        "                       whichever sender on this network has it. With\n"
        "                       --iface its streams are listened for, with PTP;\n"
        "                       without, the sender is asked for a copy of them,\n"
        "                       as with --from. Also spelled --card\n"
        "  --speakers L,R       (--room, --from) the DAC's channels, by the names that\n"
        "                       ravenna-tx prints; - is one that stays silent, as\n"
        "                       in L,R,-,-. Default: all, or the first that fit\n"
        "  --clock MODE         auto (default): PTP while it agrees with the\n"
        "                       stream, else the stream's own packets. ptp: only\n"
        "                       the system's TAI clock. sender: the time asked\n"
        "                       from the sender (the default with --from)\n"
        "  --port N             UDP port (default %d)\n"
        "  --channels N         channels in the stream, 1..%d (default %d). Not\n"
        "                       needed with several groups. With speakers by their\n"
        "                       names: the channels of a DAC that does not say\n"
        "  --rate HZ            play only this sample rate. Default: whatever the\n"
        "                       stream has, also when it changes (with --sync clock:\n"
        "                       %d)\n"
        "  --link-offset-ms N   playout delay after the RTP timestamp,\n"
        "                       0.25..1000 (default %.1f, or %.0f with --from).\n"
        "                       Same on every receiver that should be in phase\n"
        "  --sync MODE          resample (default): hold phase by trimming the\n"
        "                       rate with a band-limited interpolator, for DACs\n"
        "                       on their own crystal. DSD cannot be resampled:\n"
        "                       when the stream turns to DSD it is played bit for\n"
        "                       bit at the DAC's own speed, as with --one-dac, if\n"
        "                       no other receiver plays the sender's card, and\n"
        "                       else made anew to keep step (as --dop does); and\n"
        "                       resampled again when it turns to PCM. See --dsd.\n"
        "                       clock: leave samples untouched and steer the\n"
        "                       DAC's master clock instead; needs --si5345 or\n"
        "                       --imx-pll.\n"
        "                       none: leave samples untouched and correct\n"
        "                       nothing\n"
        "  --si5345 BUS,ADDR,N  (--sync clock) the Si5345/44/42 that makes the\n"
        "                       DAC's master clock: I2C bus device, 7-bit\n"
        "                       address, and which N divider feeds the audio\n"
        "                       outputs, e.g. /dev/i2c-1,0x68,0\n"
        "  --imx-pll N          (--sync clock) the DAC's clocks come from audio PLL\n"
        "                       1 (48 kHz family) or 2 (44.1 kHz family) of the\n"
        "                       i.MX 8M Plus this runs on; steer that. Needs root\n"
        "  --latency-us N       the DAC's buffer length (default twice the link\n"
        "                       offset). Must be at least the link offset\n"
        , prog, prog, prog, dac_help, DEFAULT_PORT, MAX_CHANNELS, DEFAULT_CHANNELS, DEFAULT_RATE_HZ,
        DEFAULT_LINK_OFFSET_MS, FROM_LINK_OFFSET_MS);
    fprintf(stderr,
        "  --dop                the stream is DSD carried as DoP (24-bit PCM with\n"
        "                       marker bytes); --rate is the carrier rate, 176400\n"
        "                       for DSD64. With --sync resample the DSD is decoded,\n"
        "                       interpolated and re-modulated; with --sync none it\n"
        "                       reaches the DAC bit for bit\n"
        "  --settings FILE      let a sender's page set this receiver's room, speakers,\n"
        "                       name, link offset and whether it plays as --one-dac:\n"
        "                       they are kept in FILE and go before the options.\n"
        "                       With --dac and nothing else, it waits to be given a\n"
        "                       room. --dac auto takes the DAC it finds\n"
        "  --no-conceal         play a lost packet as silence. Otherwise the sound\n"
        "                       before it is carried on through the gap, for up to\n"
        "                       10 ms, so that the loss does not click; see conceal.h\n"
        "  --one-dac            this DAC has no other to stay in phase with: leave\n"
        "                       samples untouched and let it run at its own speed.\n"
        "                       What that adds up to is put right in silence. The\n"
        "                       link offset is then %.0f ms. DSD (as DoP in the\n"
        "                       stream) is recognised and played bit for bit\n"
        "  --dsd MODE           how the DAC is given DSD. native: in its own DSD\n"
        "                       format; silence if it has none. dop: as DoP. Only\n"
        "                       for a DAC known to take it; others play noise.\n"
        "                       Without it: native, and as DoP if it has no DSD\n"
        "                       format and is a USB DAC on the receiver's list of\n"
        "                       those taken to play DoP (dop_dacs.c)\n"
        "  --dsd-payload-type N the RTP payload type that says a packet holds DSD as\n"
        "                       it is, not as DoP (default %d); such packets are\n"
        "                       made DoP on arrival, and --one-dac, --dop and --dsd\n"
        "                       apply as to DoP\n"
        "  --dsd-wire dop       say that DSD is taken as DoP only, for a sender that\n"
        "                       would send it as it is\n"
        "  --payload-type N     take only packets of this payload type, and those\n"
        "                       of --dsd-payload-type (default: any)\n"
        "  --iface2 IF          a second network, for the copies of the streams that\n"
        "                       a sender with --redundant makes (SMPTE ST 2022-7):\n"
        "                       what is lost on one way is taken from the other.\n"
        "                       Copies that arrive on --iface are found without\n"
        "                       this\n"
        "  --group2 ADDR[,...]  where the copies are sent, one for each of --group.\n"
        "                       Default: the second number of each one higher,\n"
        "                       239.70.1.10 for 239.69.1.10\n"
        "  --skew-ms N          how much later than the other a copy may arrive and\n"
        "                       still be used (default %.0f, at most half the link\n"
        "                       offset; without the option at most a quarter)\n"
        "  --single             do not look for copies\n"
        "  --rt-prio N          run SCHED_FIFO at priority N, 1..99 (default off)\n"
        "  --help\n",
        ONE_LINK_OFFSET_MS, DEFAULT_DSD_PT, SKEW_MS);
}

/* Everything between a received packet and the DAC. Exactly one of these is
 * in use: asrc (PCM, resampled), dsd (DoP, re-modulated), or neither
 * (samples passed through untouched). */
struct out_path {
    struct dac      *pcm;
    int              channels;
    int              dop;      /* the stream is DoP */
    struct asrc     *asrc;
    struct dsd_sync *dsd;
    struct dop_enc   enc;      /* DoP framing for what we generate */
    int              direct;   /* --one-dac */
    int              dsd_out;  /* ...and the DAC is open for DSD */
    int              bytes;    /* ...of its native format, per channel and frame; 0: DoP */
    int              gave_dop; /* DoP went to the DAC, and nothing was done since to take it out of DSD */
    int              little;
    double           per;      /* frames of the stream in one of the DAC's */
    int              carry;    /* a frame that waits for its pair */
    uint8_t          carried[MAX_CHANNELS * 3];
    int              wide;     /* the DAC's channels, if not each of ours is one of them; else 0 */
    signed char      chan[MAX_CHANNELS];   /* ...and which of ours is on each, or -1: silent */
};

/* dac_write() for a DAC with channels that are left silent, or with ours in
 * another order: each row is laid out anew. `row` is that of our channels. */
static long path_write(struct out_path *o, const uint8_t *p, size_t frames, size_t row)
{
    static uint8_t out[BLOCK_FRAMES * MAX_CHANNELS * 4];
    if (frames && !o->bytes && (o->dop || o->dsd_out) && (p[2] == 0x05 || p[2] == 0xFA)) o->gave_dop = 1;
    if (!o->wide) return dac_write(o->pcm, p, frames, row);
    const size_t one = row / (size_t)o->channels, to = one * (size_t)o->wide;
    long total = 0;
    while (frames) {
        const size_t n = frames < BLOCK_FRAMES ? frames : BLOCK_FRAMES;
        for (size_t f = 0; f < n; f++) {
            const uint8_t *in = p + f * row;
            uint8_t *at = out + f * to;
            /* Silence is zeros, but DSD's is a pattern, and DoP's has the
             * marker of its frame above it. */
            const int dop = one == 3 && (in[2] == 0x05 || in[2] == 0xFA) && (o->dop || o->dsd_out);
            for (int c = 0; c < o->wide; c++, at += one) {
                if (o->chan[c] >= 0) {
                    memcpy(at, in + (size_t)o->chan[c] * one, one);
                } else if (dop) {
                    at[0] = at[1] = 0x69;
                    at[2] = in[2];
                } else {
                    memset(at, one == 3 ? 0 : 0x69, one);
                }
            }
        }
        const long w = dac_write(o->pcm, out, n, to);
        if (w < 0) return w;
        total += w;
        p += n * row;
        frames -= n;
    }
    return total;
}

static int dop_rate(int rate_hz)
{
    return rate_hz >= 176400 && (rate_hz % 176400 == 0 || rate_hz % 192000 == 0);
}

/* Where the next frame handed to the DAC sits on the input timeline, in input
 * frames relative to the next input frame: the group delay of whatever
 * processing is in the path, or zero. */
static double path_offset(const struct out_path *o)
{
    if (o->asrc) return asrc_next_out_offset(o->asrc);
    if (o->dsd) {
        /* Two DSD frames per DoP frame; a held half frame goes out first. */
        return dsd_sync_next_out_offset(o->dsd) / 2.0
             - (o->enc.have_half ? 0.5 : 0.0) - (double)o->carry;
    }
    return -(double)o->carry;
}

static void path_reset(struct out_path *o)
{
    if (o->asrc) asrc_reset(o->asrc);
    if (o->dsd) dsd_sync_reset(o->dsd);
    dop_enc_init(&o->enc, o->channels);
    o->carry = 0;
}

static void path_set_ratio(struct out_path *o, double ratio)
{
    if (o->asrc) asrc_set_ratio(o->asrc, ratio);
    if (o->dsd) dsd_sync_set_ratio(o->dsd, ratio);
}

/* The same without any processing, and for a DAC that is open for DSD. */
static long play_direct(struct out_path *o, const uint8_t *in, size_t frames)
{
    static uint8_t buf[(BLOCK_FRAMES + 1) * MAX_CHANNELS * 3];
    static uint8_t native[(BLOCK_FRAMES + 1) * MAX_CHANNELS * 2];
    const size_t row = (size_t)o->channels * 3;
    long total = 0;

    for (size_t done = 0; done < frames; ) {
        const size_t n = frames - done < BLOCK_FRAMES ? frames - done : BLOCK_FRAMES;
        const size_t held = (size_t)o->carry;
        memcpy(buf, o->carried, held * row);
        if (in) memcpy(buf + held * row, in + done * row, n * row);
        else memset(buf + held * row, 0, n * row);
        done += n;
        long w;
        if (!o->dsd_out) {
            w = path_write(o, buf, n, row);
        } else {
            dop_clean(&o->enc, buf + held * row, n);
            size_t have = held + n;
            if (!o->bytes) {
                w = path_write(o, buf, have, row);
            } else {
                o->carry = o->bytes == 4 && (have & 1);
                have -= (size_t)o->carry;
                memcpy(o->carried, buf + have * row, (size_t)o->carry * row);
                w = path_write(o, native,
                              dop_to_native(buf, have, o->channels, o->bytes, o->little, native),
                              (size_t)(o->channels * o->bytes));
            }
        }
        if (w < 0) return w;
        total += (long)n;
    }
    return total;
}

static int is_quiet(const struct out_path *o, const uint8_t *pcm, size_t frames)
{
    if (o->dsd_out) return dop_is_idle(pcm, frames, o->channels);
    for (size_t i = 0; i < frames * (size_t)o->channels; i++, pcm += 3) {
        const int32_t v = (int32_t)((uint32_t)pcm[2] << 24 | (uint32_t)pcm[1] << 16 |
                                    (uint32_t)pcm[0] << 8) >> 8;
        if (v > ONE_QUIET_LEVEL || v < -ONE_QUIET_LEVEL) return 0;
    }
    return 1;
}

/* DoP that was made here, to a DAC that is open in a DSD format of its own. */
static long write_native(struct out_path *o, const uint8_t *dop, size_t n)
{
    static uint8_t buf[(SYNC_CHUNK_FRAMES + 5) * MAX_CHANNELS * 3];
    static uint8_t native[(SYNC_CHUNK_FRAMES + 5) * MAX_CHANNELS * 2];
    const size_t row = (size_t)o->channels * 3, held = (size_t)o->carry;
    memcpy(buf, o->carried, held * row);
    memcpy(buf + held * row, dop, n * row);
    size_t have = held + n;
    o->carry = o->bytes == 4 && (have & 1);
    have -= (size_t)o->carry;
    memcpy(o->carried, buf + have * row, (size_t)o->carry * row);
    return path_write(o, native, dop_to_native(buf, have, o->channels, o->bytes, o->little, native),
                      (size_t)(o->channels * o->bytes));
}

/* Send `frames` of S24_3LE (NULL = lost audio) to the DAC through the
 * path. Returns frames written to the DAC or a negative error. */
static long play(struct out_path *o, const uint8_t *in,
                              size_t frames)
{
    static const uint8_t zeros[SYNC_CHUNK_FRAMES * MAX_CHANNELS * 3];
    uint8_t out[(SYNC_CHUNK_FRAMES + 4) * MAX_CHANNELS * 3];
    uint8_t dsd_in[SYNC_CHUNK_FRAMES * MAX_CHANNELS];
    uint8_t dsd_out[(SYNC_CHUNK_FRAMES + 4) * MAX_CHANNELS];
    const size_t ch = (size_t)o->channels, row = ch * 3;
    long total = 0;

    if (o->direct) return play_direct(o, in, frames);
    for (size_t done = 0; done < frames; ) {
        size_t n = frames - done;
        if (n > SYNC_CHUNK_FRAMES / 2) n = SYNC_CHUNK_FRAMES / 2;
        const uint8_t *src = in ? in + done * row : NULL;
        long w;

        if (o->dsd) {
            /* DoP in, DoP out, DSD re-modulated in between. A packet that
             * is not DoP (a sender idling in PCM) is treated as lost. */
            size_t m;
            if (src && dop_check(src, n, o->channels)) {
                dop_unpack(src, n, o->channels, dsd_in);
                m = dsd_sync_process(o->dsd, dsd_in, 2 * n, dsd_out,
                                     SYNC_CHUNK_FRAMES + 4);
            } else {
                m = dsd_sync_process_gap(o->dsd, 2 * n, dsd_out,
                                         SYNC_CHUNK_FRAMES + 4);
            }
            const size_t made = dop_pack(&o->enc, dsd_out, m, out);
            w = o->bytes ? write_native(o, out, made) : path_write(o, out, made, row);
        } else if (o->asrc) {
            const size_t m = asrc_process_s24_3le(o->asrc, src, n, out,
                                                  SYNC_CHUNK_FRAMES + 4);
            w = path_write(o, out, m, row);
        } else if (o->dop && !src) {
            /* Untouched DoP: fill lost audio with DSD silence under
             * markers that carry on from the last real frame, so the DAC
             * stays in DSD mode. */
            dop_idle(&o->enc, n, out);
            w = path_write(o, out, n, row);
        } else {
            w = path_write(o, src ? src : zeros, n, row);
            if (o->dop && src) {
                const uint8_t last = src[(n - 1) * row + 2];
                o->enc.marker = (last == 0x05) ? 0xFA : 0x05;
            }
        }
        if (w < 0) return w;
        total += w;
        done += n;
    }
    return total;
}

/* Start the DAC at the instant its first queued frame is due. */
static void start_playout(struct dac *pcm, const struct rx_clock *clock, int64_t at_ns)
{
    const int64_t lead_ns = at_ns - (int64_t)play_now_ns(clock);
    int64_t late_ns = 0;
    if (lead_ns > 0 && lead_ns <= START_LEAD_MAX_NS) {
        sleep_ns(lead_ns);
        late_ns = (int64_t)play_now_ns(clock) - at_ns;      /* the sleep overshoots */
        if (late_ns < 0) late_ns = 0;
    }
    dac_start(pcm, late_ns);
}

/* Our side of the conversation in unicast.h. */
struct asking {
    const char            *host;
    struct unicast_request req;
    uint64_t               next_ns;      /* next request */
    uint64_t               heard_ns;     /* last reply, or last time we looked the name up */
    int                    rate_hz;      /* the sender's; 0: not heard from. Of DSD, that of the DoP it is made */
    int                    dsd_bytes;    /* it sends native DSD with so many bytes in a frame (dsd_wire.h); 0: L24 */
    int                    wire_rate;    /* ... whose frames are counted at this rate */
    int                    native;       /* ask for native DSD of a sender that knows the asking */
    int                    others;       /* it knows of another receiver of the card; -1: it does not say */
    unsigned               replies;
    uint64_t               others_ns;    /* since when it says that there is another; 0: it does not */
    enum stream_kind       kind;         /* what it says it sends; KIND_NONE: it does not say */
    int                    status;       /* last told to the user; -1: nothing */
    /* Without --group the sender is asked which groups these are. */
    int                    by_name;
    struct card_finder     find;
    const char            *speakers;
    char                   at[300];      /* where the card was found, HOST:PORT */
    int                    port;
    int                    check;        /* see whether it is still there */
    /* A room may be at several senders; see unicast.h. */
    int                    idle;         /* ours has nothing to play */
    int                    same;         /* ours has answered this look */
    int                    lost;         /* ours does not answer */
    int                    wired;        /* it is not asked for the streams, only looked for */
    uint64_t               look_ns;      /* next look at who plays to the room */
    uint64_t               until_ns;     /* end of this one */
    uint32_t               epoch;
    /* Without --from the card is asked for of everyone (discover.h). */
    int                    discover;
    struct in_addr         addr;         /* who has it */
    char                   names[160];   /* the speakers asked for, "L,R" */
    /* What is on each channel of the DAC (unicast_card_map()). */
    int                    lenient;      /* a speaker that the sender lacks stays silent */
    int                    most;         /* the DAC's channels; 0: not known */
    int                    wide;
    signed char            chan[UNICAST_MAX_CH];
    char                   first[160];   /* the speakers taken when none were asked for and not all fit */
    int                    said_none;
};

static const char *card_name(const struct asking *a)
{
    return a->find.card ? a->find.card : "";
}

/* Wait until the sender has told which groups to ask for. Returns -1 if it
 * does not have all the speakers. */
static int find_groups(struct asking *a)
{
    const uint64_t start_ns = mono_now_ns();
    char said[400] = "";
    for (;;) {
        struct unicast_card c;
        const uint64_t now = mono_now_ns();
        while (card_find(&a->find, now, &c, &a->port)) {
            if (!card_is(&a->find, &c)) continue;
            /* Of several senders with the room, the one that plays to it. */
            if (a->discover && c.idle && now - start_ns < LOOK_FIRST_NS) continue;
            a->idle = c.idle;
            if (!a->speakers && a->most > 0 && c.channels > a->most) {
                /* A room with more speakers than this DAC has channels, and
                 * nobody has said which are ours: the first ones, then. */
                a->first[0] = 0;
                for (int i = 0; i < a->most; i++)
                    snprintf(a->first + strlen(a->first), sizeof(a->first) - strlen(a->first), "%s%s", i ? "," : "",
                             c.speaker[i]);
                a->speakers = a->first;
                fprintf(stderr, "ravenna-rx: the room %s has %d speakers and the DAC %d channels; playing the first, "
                                "%s, until it is told which are its own\n", c.name, c.channels, a->most, a->first);
            }
            a->req.channels = unicast_card_map(&c, a->speakers, a->lenient, a->req.group, a->chan, &a->wide);
            if (a->req.channels < 0) {
                fprintf(stderr, "ravenna-rx: not all of --speakers %s are sent; there are:", a->speakers);
                for (int i = 0; i < c.channels; i++) fprintf(stderr, " %s", c.speaker[i]);
                fprintf(stderr, "\n");
                return -1;
            }
            if (a->req.channels == 0) {
                /* Another sender of the room may have them. */
                if (!a->said_none)
                    fprintf(stderr, "ravenna-rx: the room %s has none of this receiver's speakers (%s) at that sender; "
                                    "still asking\n", c.name, a->speakers);
                a->said_none = 1;
                continue;
            }
            /* As the sender spells them, and as they were asked for where it has none. */
            a->names[0] = 0;
            const char *asked = a->speakers;
            for (int w = 0; w < a->wide; w++) {
                const size_t len = asked ? strcspn(asked, ",") : 0, at = strlen(a->names);
                const char *name = "-";
                for (int k = 0; a->chan[w] >= 0 && k < c.channels; k++)
                    if (c.group[k].s_addr == a->req.group[a->chan[w]].s_addr) name = c.speaker[k];
                if (a->chan[w] >= 0 || !asked) {
                    snprintf(a->names + at, sizeof(a->names) - at, "%s%s", w ? "," : "", name);
                } else {
                    snprintf(a->names + at, sizeof(a->names) - at, "%s%.*s", w ? "," : "", (int)len, asked);
                    if (!(len == 1 && asked[0] == '-'))
                        fprintf(stderr, "ravenna-rx: the room %s has no speaker %.*s at that sender; channel %d of the "
                                        "DAC stays silent\n", c.name, (int)len, asked, w + 1);
                }
                if (asked) asked += len + (asked[len] != 0);
            }
            if (a->discover) {
                char ip[INET_ADDRSTRLEN];
                a->addr = a->find.addr;
                inet_ntop(AF_INET, &a->addr, ip, sizeof(ip));
                snprintf(a->at, sizeof(a->at), "%s:%d", ip, a->port);
                fprintf(stderr, "ravenna-rx: the room %s is at %s\n", card_name(a), a->at);
            } else {
                const char *colon = strrchr(a->host, ':');
                const int n = colon ? (int)(colon - a->host) : (int)strlen(a->host);
                snprintf(a->at, sizeof(a->at), "%.*s:%d", n, a->host, a->port);
            }
            a->host = a->at;
            card_finder_close(&a->find);
            return 0;
        }
        /* A room whose sender is idle is passed over at first, see above: it is
         * not missing, so nothing is said of it until it could have been taken. */
        if (!a->said_none && now - start_ns > (a->discover ? LOOK_FIRST_NS + 1000000000ull : 1000000000ull)) {
            char say[400];
            if (a->discover)
                snprintf(say, sizeof(say), "no sender on this network has a room %s%s%s",
                         card_name(a), a->find.seen[0] ? "; there are: " : "", a->find.seen);
            else if (a->find.why[0])
                snprintf(say, sizeof(say), "%s: %s", a->host, a->find.why);
            else if (a->find.seen[0])
                snprintf(say, sizeof(say), "%s has no sound card %s with --unicast; there are: %s", a->host,
                         card_name(a), a->find.seen);
            else
                snprintf(say, sizeof(say), "no answer from %s; is ravenna-tx running there, with --unicast, "
                         "and as new as this?", a->host);
            if (strcmp(say, said) != 0) fprintf(stderr, "ravenna-rx: %s; still asking\n", say);
            memcpy(said, say, sizeof(said));
        }
        struct pollfd p = { .fd = a->find.fd, .events = POLLIN };
        poll(&p, 1, 100);
        again_if_set();
    }
}

/* After the sender was away its cards may have changed. Returns 1 if ours is
 * another one now; 2 if ours has nothing to play and another sender plays to
 * the room; 3 if ours does not answer and another sender has the room. */
/* Whether this receiver is alone with its sender's card: 1, 0, or -2 while
 * it is too early to know. The sender says it to one that asks, and the
 * other receivers of the room are heard; what is not known counts as not. */
static int alone_now(const struct asking *a)
{
    const int heard = announce_others();
    const int said = a->host && a->replies ? a->others : -1;
    if (heard == 1) return 0;
    if (said == 1) return mono_now_ns() - a->others_ns < SAID_SETTLE_NS ? -2 : 0;
    return said == 0 || heard == 0 ? 1 : heard == -2 ? -2 : 0;
}

/* What the sender says the stream at this rate is: 1 DSD, 0 PCM, or -1 if it
 * says nothing that holds for it, or says that it does not know, and the
 * samples have to tell. A sender that is asked says it in its replies, with
 * the rate; one that is listened to says it to everyone, and what it said of
 * another rate is of before a change. */
static int stated_dsd(const struct asking *a, int rate_hz)
{
    struct format_msg f;
    if (a->host) return a->replies && a->kind != KIND_NONE && a->rate_hz == rate_hz ? a->kind != KIND_PCM : -1;
    if (!announce_format(&f) || f.kind == KIND_NONE) return -1;
    const int rate = f.kind == KIND_DSD ? dsd_wire_dop_rate(f.rate_hz, f.dsd_bytes) : f.rate_hz;
    return rate == rate_hz ? f.kind != KIND_PCM : -1;
}

static int has_moved(struct asking *a, uint64_t now_ns)
{
    struct unicast_card c;
    int port;
    if (a->discover && !a->check && now_ns >= a->look_ns) a->check = 1;
    if (a->check && !a->until_ns) a->until_ns = now_ns + LOOK_NS;
    /* One that is only listened to shows that it has gone by not answering here. */
    if (a->wired && a->check && !a->same && now_ns > a->until_ns + LOOK_GONE_NS) a->lost = 1;
    while (a->check && card_find(&a->find, now_ns, &c, &port)) {
        /* Asked of everyone, other senders answer too, with cards of their own. */
        const int there = !a->discover || a->find.addr.s_addr == a->addr.s_addr;
        if (!card_is(&a->find, &c)) {
            if (port == a->port && there) return 1;
            continue;
        }
        if (!there || port != a->port) {
            /* Another sender of the room. Ours keeps us while it answers and has something to play. */
            if (a->lost) return 3;
            if (a->idle && !c.idle) return 2;
            continue;
        }
        struct in_addr g[UNICAST_MAX_CH];
        if (unicast_card_map(&c, a->speakers, a->lenient, g, NULL, NULL) != a->req.channels
            || memcmp(g, a->req.group, sizeof(g[0]) * (size_t)a->req.channels) != 0) return 1;
        a->idle = c.idle;
        a->same = 1;
        if (a->wired) a->lost = 0;
    }
    /* Asked of everyone, the others are given time to answer as well. */
    if (a->check && a->same && (!a->discover || now_ns >= a->until_ns)) {
        a->check = a->same = 0;
        a->until_ns = 0;
        a->look_ns = now_ns + LOOK_EVERY_NS;
        card_finder_close(&a->find);
    }
    return 0;
}

static void ask(struct asking *a, const struct rx_socket *sk, uint64_t now_ns)
{
    uint8_t msg[UNICAST_MAX_MSG];
    a->req.seq++;
    a->req.t1_ns = mono_now_ns();
    /* A refused or unroutable request shows as silence soon enough. */
    (void)!send(sk->fd, msg, unicast_put_request(msg, &a->req), MSG_DONTWAIT);
    a->next_ns = now_ns + UNICAST_ASK_NS;
}

/* Returns 1 if the packet was a reply. */
static int heard(struct asking *a, struct rx_clock *clock, const uint8_t *buf, size_t len,
                 uint64_t at_ns)
{
    static const char *const say[] = {
        [UNICAST_OK] = "is sending",
        [UNICAST_NOT_READY] = "has no PTP time at the moment",
        [UNICAST_NO_CHANNEL] = "does not send one of these groups",
        [UNICAST_FULL] = "has too many receivers",
    };
    struct unicast_reply r;
    if (unicast_get_reply(buf, len, &r) != 0) return 0;
    if (a->by_name && ((a->replies && r.epoch != a->epoch) || r.status == UNICAST_NO_CHANNEL)) a->check = 1;
    a->epoch = r.epoch;
    a->req.cookie = r.cookie;
    a->heard_ns = at_ns;
    a->lost = 0;
    /* Native DSD is asked for of a sender that knows the asking; what
     * comes is made DoP on arrival, so that is the rate from here on. */
    a->req.native = a->native && r.knows;
    a->others = r.knows ? r.others : -1;
    a->dsd_bytes = dsd_wire_is_bytes(r.dsd_bytes) ? r.dsd_bytes : 0;
    a->wire_rate = (int)r.rate_hz;
    a->rate_hz = a->dsd_bytes ? dsd_wire_dop_rate((int)r.rate_hz, a->dsd_bytes) : (int)r.rate_hz;
    a->kind = r.status == UNICAST_OK ? r.kind : KIND_NONE;
    a->replies++;
    if (a->others != 1) a->others_ns = 0;
    else if (!a->others_ns) a->others_ns = mono_now_ns();
    if ((int)r.status != a->status) {
        a->status = (int)r.status;
        fprintf(stderr, "ravenna-rx: %s %s\n", a->host, say[r.status]);
    }
    if (r.status != UNICAST_NOT_READY) rx_clock_reply(clock, r.t1_ns, r.t2_ns, r.t3_ns, at_ns, r.epoch);
    return 1;
}

/* Ask now if it is time to, and look the sender up again if it has gone
 * quiet: its address may have changed. */
static void keep_asking(struct asking *a, struct rx_socket *sk, uint64_t now_ns)
{
    if (now_ns < a->next_ns) return;
    if (!sk->from || now_ns - a->heard_ns > ASK_AGAIN_NS) {
        char why[128];
        if (sk->from && (a->status != -1 || a->rate_hz == 0))
            fprintf(stderr, "ravenna-rx: no answer from %s; still asking\n", a->host);
        a->status = -1;
        if (sk->from && a->by_name) a->check = a->lost = 1;
        if (rx_socket_open_from(sk, a->host, UNICAST_PORT, why, sizeof(why)) < 0)
            fprintf(stderr, "ravenna-rx: %s: %s\n", a->host, why);
        a->heard_ns = mono_now_ns();
    }
    if (sk->from) ask(a, sk, now_ns);
}

/* Before a DAC that was given DoP is closed.
 *
 * Such a DAC knows DSD by the markers, and one at least does not let go of
 * it when they stop: closed in DoP, or after digital zero, it hissed for
 * seconds once it was opened again for PCM, whatever it was given then. What
 * takes it out of DSD is PCM that is not digital zero, at the rate it has;
 * a second of that was too little for that DAC and two were enough
 * (docs/receiver.md). So that is played here, behind what is still queued:
 * -1, 0 and +1 of 24 bits, three in four of them 0, as the resampler's
 * rounding gives for silence. The sender is asked meanwhile, or it would
 * forget this receiver; `a` is NULL where nothing is asked any more. */
static void leave_dop(struct out_path *o, int rate_hz, struct asking *a, const struct rx_socket *sk)
{
    static uint8_t buf[BLOCK_FRAMES * MAX_CHANNELS * 3];
    static uint32_t rng = 0x2545F491u;
    if (!o->pcm || !o->gave_dop) return;
    o->gave_dop = 0;
    const size_t row = (size_t)o->channels * 3;
    const uint64_t until_ns = mono_now_ns() + 2ull * DSD_LEAVE_MS * 1000000ull + 3000000000ull;
    long avail, delay;
    int running = dac_position(o->pcm, &avail, &delay) == 0, errors = 0;
    fprintf(stderr, "ravenna-rx: the DAC played DSD as DoP: %.1f s of quiet PCM %s, for it to let go of DSD\n",
            DSD_LEAVE_MS * 1e-3, running ? "behind it" : "behind a moment of DSD's silence, since it had run dry");
    /* One that ran dry, or had not begun, is given DSD first again: the
     * quiet PCM does its work only straight behind DSD. */
    long idle = running ? 0 : (long)((int64_t)rate_hz * LEAVE_IDLE_MS / 1000);
    if (!running) {
        dac_drop(o->pcm);
        dac_prepare(o->pcm);
    }
    for (long left = idle + (long)((int64_t)rate_hz * DSD_LEAVE_MS / 1000); left > 0 && mono_now_ns() < until_ns; ) {
        long n = left < BLOCK_FRAMES ? left : BLOCK_FRAMES;
        if (idle > 0 && n > idle) n = idle;
        if (!running && dac_avail(o->pcm) < n) {
            dac_start(o->pcm, 0);
            running = 1;
        }
        uint8_t *p = buf;
        if (idle > 0) {
            dop_idle(&o->enc, (size_t)n, buf);
        } else for (long i = 0; i < n * o->channels; i++, p += 3) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            const int32_t d = (int32_t)(rng >> 16) - (int32_t)(rng & 0xFFFFu);
            p[0] = d >= 32768 ? 0x01 : d < -32768 ? 0xFF : 0x00;
            p[1] = p[2] = d < -32768 ? 0xFF : 0x00;
        }
        const long w = path_write(o, buf, (size_t)n, row);
        if (w < 0) {
            if (w != -EPIPE || ++errors > 3) break;
            dac_prepare(o->pcm);
            running = 0;
            continue;
        }
        left -= w;
        if (idle > 0) idle -= w;
        const uint64_t now_ns = mono_now_ns();
        if (a && sk->from && now_ns >= a->next_ns) ask(a, sk, now_ns);
    }
    if (!running) dac_start(o->pcm, 0);
    dac_drain(o->pcm);
    o->gave_dop = 0;       /* the silence above set it again */
}

/* A receiver of many streams may not be allowed to listen for all their
 * copies as well. That matters only where there are copies. */
static void say_unjoined(const struct rx_socket *s)
{
    if (!s->unjoined) return;
    fprintf(stderr, "ravenna-rx: could not listen for %d of the copies of the streams (%s)%s\n", s->unjoined,
            strerror(s->unjoined_errno),
            s->unjoined_errno == ENOBUFS ? "; a higher net.ipv4.igmp_max_memberships allows more" : "");
}

/* Have the newest audio kept back for a copy that takes longer. Returns for
 * how many milliseconds: what was asked for, or the usual, as far as a
 * quarter of the link offset allows. */
static double keep_back(struct join *j, double asked_ms, double link_offset_ms, int rate_hz)
{
    double ms = asked_ms;
    if (ms == 0.0) ms = SKEW_MS < link_offset_ms / 4.0 ? SKEW_MS : link_offset_ms / 4.0;
    if (ms > link_offset_ms / 2.0) ms = link_offset_ms / 2.0;
    join_set_window(j, (uint32_t)(ms * rate_hz / 1000.0 + 0.5), (uint64_t)(ms * 2.0e6));
    return ms;
}

int main(int argc, char **argv)
{
    const char *iface = NULL, *dac = NULL, *group_s = NULL;
    struct asking from;
    memset(&from, 0, sizeof(from));
    from.status = -1;
    from.find.fd = -1;
    enum { CLOCK_AUTO, CLOCK_PTP, CLOCK_SENDER } clock_mode = CLOCK_AUTO;
    int clock_given = 0;
    int port = DEFAULT_PORT;
    int channels = 0;
    int rate_hz = DEFAULT_RATE_HZ;
    int rate_given = 0;
    int latency_us = 0;
    int rt_prio = 0;
    int sync_resample = 1;
    int sync_clock = 0;
    const char *si5345_spec = NULL;
    const char *imx_pll_s = NULL;
    int dop = 0;
    int one_dac = 0, dsd_dop = 0, dsd_given = 0, sync_given = 0;
    const struct dop_dac *listed = NULL;   /* the DAC is known to take DoP: for when it has no DSD format */
    int bridge = 1;                 /* carry the sound on where a packet is lost */
    double link_offset_ms = 0.0;
    const char *iface2 = NULL, *group2_s = NULL;
    double skew_ms = 0.0;      /* 0: not given */
    int single = 0;
    int asking = 0;            /* --asking: see NOT_HERE_NS */
    int dsd_pt = DEFAULT_DSD_PT, only_pt = 0;
    int takes_native = 1;

    static const struct option opts[] = {
        { "iface",          required_argument, 0, 'i' },
        { "dac",            required_argument, 0, 'd' },
        { "group",          required_argument, 0, 'g' },
        { "port",           required_argument, 0, 'p' },
        { "channels",       required_argument, 0, 'c' },
        { "rate",           required_argument, 0, 'r' },
        { "link-offset-ms", required_argument, 0, 1001 },
        { "sync",           required_argument, 0, 1002 },
        { "latency-us",     required_argument, 0, 1003 },
        { "rt-prio",        required_argument, 0, 1004 },
        { "dop",            no_argument,       0, 1005 },
        { "si5345",         required_argument, 0, 1006 },
        { "imx-pll",        required_argument, 0, 1011 },
        { "from",           required_argument, 0, 1007 },
        { "card",           required_argument, 0, 1012 },
        { "room",           required_argument, 0, 1012 },    /* the same, by the name it has for people */
        { "speakers",       required_argument, 0, 1013 },
        { "clock",          required_argument, 0, 1008 },
        { "one-dac",        no_argument,       0, 1009 },
        { "dsd",            required_argument, 0, 1010 },
        { "iface2",         required_argument, 0, 1014 },
        { "group2",         required_argument, 0, 1015 },
        { "skew-ms",        required_argument, 0, 1016 },
        { "single",         no_argument,       0, 1017 },
        { "no-conceal",     no_argument,       0, 1019 },
        { "settings",       required_argument, 0, 1020 },
        { "dsd-payload-type", required_argument, 0, 1021 },
        { "payload-type",   required_argument, 0, 1022 },
        { "dsd-wire",       required_argument, 0, 1023 },
        { "asking",         no_argument,       0, 1018 },    /* by itself: see NOT_HERE_NS */
        { "help",           no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };
    int o;
    while ((o = getopt_long(argc, argv, "i:d:g:p:c:r:h", opts, NULL)) != -1) {
        switch (o) {
        case 'i': iface = optarg; break;
        case 'd': dac = optarg; break;
        case 'g': group_s = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'c': channels = atoi(optarg); break;
        case 'r': rate_hz = atoi(optarg); rate_given = 1; break;
        case 1001: link_offset_ms = atof(optarg); break;
        case 1009: one_dac = 1; break;
        case 1010:
            if (strcmp(optarg, "native") != 0 && strcmp(optarg, "dop") != 0) {
                fprintf(stderr, "ravenna-rx: --dsd must be native or dop\n");
                return 2;
            }
            dsd_dop = strcmp(optarg, "dop") == 0;
            dsd_given = 1;
            break;
        case 1002:
            sync_given = 1;
            if (strcmp(optarg, "resample") == 0) {
                sync_resample = 1;
                sync_clock = 0;
            } else if (strcmp(optarg, "clock") == 0) {
                sync_resample = 0;
                sync_clock = 1;
            } else if (strcmp(optarg, "none") == 0) {
                sync_resample = 0;
                sync_clock = 0;
            } else {
                fprintf(stderr, "ravenna-rx: --sync must be resample, clock "
                                "or none\n");
                return 2;
            }
            break;
        case 1006: si5345_spec = optarg; break;
        case 1011: imx_pll_s = optarg; break;
        case 1003: latency_us = atoi(optarg); break;
        case 1004: rt_prio = atoi(optarg); break;
        case 1005: dop = 1; break;
        case 1007: from.host = optarg; break;
        case 1012: from.find.card = optarg; break;
        case 1013: from.speakers = optarg; break;
        case 1018: asking = 1; break;
        case 1021: dsd_pt = atoi(optarg); break;
        case 1022: only_pt = atoi(optarg); break;
        case 1023:
            if (strcmp(optarg, "dop") != 0 && strcmp(optarg, "native") != 0) {
                fprintf(stderr, "ravenna-rx: --dsd-wire must be dop or native\n");
                return 2;
            }
            takes_native = strcmp(optarg, "native") == 0;
            break;
        case 1014: iface2 = optarg; break;
        case 1015: group2_s = optarg; break;
        case 1016: skew_ms = atof(optarg); break;
        case 1017: single = 1; break;
        case 1019: bridge = 0; break;
        case 1020: g_settings = optarg; break;
        case 1008:
            clock_given = 1;
            if (strcmp(optarg, "auto") == 0) clock_mode = CLOCK_AUTO;
            else if (strcmp(optarg, "ptp") == 0) clock_mode = CLOCK_PTP;
            else if (strcmp(optarg, "sender") == 0) clock_mode = CLOCK_SENDER;
            else {
                fprintf(stderr, "ravenna-rx: --clock must be auto, ptp or sender\n");
                return 2;
            }
            break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }
    /* What a sender's page has set goes before the command line. */
    if (g_settings) {
        settings_read(g_settings, &g_kept);
        if (g_kept.has_room) {
            from.find.card = g_kept.room[0] ? g_kept.room : NULL;
            if (g_kept.room[0])
                fprintf(stderr, "ravenna-rx: the room is %s, as set from a sender's page (%s)\n", g_kept.room, g_settings);
        }
        if (g_kept.one_dac == 1 && (sync_given || dop))
            fprintf(stderr, "ravenna-rx: a sender's page set it to play at the DAC's own speed, which does not go "
                            "with --sync and --dop; left as it is\n");
        else if (g_kept.one_dac >= 0)
            one_dac = g_kept.one_dac;
    }
    static char dac_found[60];
    if (dac && strcmp(dac, "auto") == 0) {
        if (dac_auto(dac_found, sizeof(dac_found)) != 0) {
            fprintf(stderr, "ravenna-rx: --dac auto: no sound card that could be a DAC; looking again in a moment\n");
            sleep(5);
            return 1;
        }
        fprintf(stderr, "ravenna-rx: --dac auto: %s\n", dac_found);
        dac = dac_found;
    }
    /* A box that was told nothing but its DAC waits to be given a room. */
    const int homeless = g_settings && dac && !from.host && !group_s && !from.find.card
                         && (!iface || (g_kept.has_room && !g_kept.room[0]));
    /* A room by its name alone: whoever on the network has it is the sender.
     * With an interface its streams are listened for; without one, on Wi-Fi,
     * the sender is asked for a copy of them.
     *
     * A sender on Wi-Fi may have the room as well, and its streams do not get
     * to a receiver with an interface: multicast seldom passes an access
     * point. Such a receiver then starts itself again with --asking, which is
     * the room without the interface, for as long as it is with that sender;
     * going to another one, it starts as it was told to. */
    if (asking && iface && !from.host && !group_s && from.find.card) {
        iface = iface2 = NULL;
        group2_s = NULL;
        skew_ms = 0.0;
        single = 0;
    } else {
        asking = 0;
    }
    const int wired_room = iface && !from.host && !group_s && from.find.card;
    struct asking look;
    memset(&look, 0, sizeof(look));
    if (!iface && !from.host && !group_s && from.find.card && dac) {
        from.discover = 1;
        from.host = "the network";
    }
    if (((!iface && !from.host) || !dac) && !homeless) {
        usage(argv[0]);
        return 2;
    }
    if ((from.find.card || from.speakers) && (group_s || (!from.host && !from.find.card))) {
        fprintf(stderr, "ravenna-rx: --room and --speakers go instead of --group, and --speakers with --room or --from\n");
        return 2;
    }
    /* Where speakers go by their names, --channels is how many the DAC has,
     * for one that does not say: the speakers are on the first of them. */
    g_named = homeless || (!group_s && (from.host || from.find.card));
    const int dac_wide = g_named ? channels : 0;
    if (g_named) channels = 0;
    const int most = dac_wide ? dac_wide : dac_channels(dac);
    static char fitting[160];
    g_dac = dac;
    g_most = most;
    g_one_dac = one_dac;
    if (g_settings && g_kept.dop >= 0) {
        dsd_dop = g_kept.dop;
        dsd_given = 1;
        fprintf(stderr, "ravenna-rx: DSD goes to the DAC %s, as set from a sender's page (%s)\n",
                dsd_dop ? "as DoP" : "in its own DSD format only", g_settings);
    }
    unsigned usb_vendor = 0, usb_product = 0;
    if (!dsd_given && dac && dac_usb_ids(dac, &usb_vendor, &usb_product) == 0 &&
        (listed = dop_dac_find(usb_vendor, usb_product)) != NULL)
        fprintf(stderr, "ravenna-rx: the DAC (USB %04x:%04x, %s) is taken to play DSD as DoP where it has no DSD format "
                        "of its own: %s. --dsd native, or a sender's page, says otherwise\n",
                usb_vendor, usb_product, listed->what,
                strcmp(listed->by, "tried") == 0 ? "it was tried" : "Linux knows it to play DSD, which is not the same");
    snprintf(g_room, sizeof(g_room), "%s", card_name(&from));
    if (g_settings) {
        const double kept = g_kept.offset_ms;
        if (kept > 0.0) {
            fprintf(stderr, "ravenna-rx: the link offset is %.6g ms, as set from a sender's page (%s)\n", kept, g_settings);
            link_offset_ms = kept;
            if (latency_us && kept * 1000.0 > (double)latency_us) latency_us = 0;    /* as much as it needs */
        }
        if (g_kept.has_speakers && g_named) {
            fprintf(stderr, "ravenna-rx: the speakers are %s, as set from a sender's page (%s)\n", g_kept.speakers,
                    g_settings);
            /* Set for a DAC with more channels than the one that is here now. */
            snprintf(fitting, sizeof(fitting), "%s", g_kept.speakers);
            int n = 1;
            for (char *at = fitting; most > 0 && (at = strchr(at, ',')) != NULL; at++)
                if (n++ == most) {
                    fprintf(stderr, "ravenna-rx: the DAC has %d channels; left out: %s\n", most, at + 1);
                    *at = 0;
                    break;
                }
            from.speakers = fitting;
            from.lenient = 1;
        }
    }
    snprintf(g_speakers, sizeof(g_speakers), "%s", g_kept.has_speakers && g_named ? g_kept.speakers
                                                   : from.speakers ? from.speakers : "");
    from.most = most;
    if (one_dac) {
        if (sync_given || dop) {
            fprintf(stderr, "ravenna-rx: --one-dac goes without --sync and --dop\n");
            return 2;
        }
        sync_resample = 0;
        if (link_offset_ms == 0.0) link_offset_ms = ONE_LINK_OFFSET_MS;
    }
    if (from.host && !clock_given) clock_mode = CLOCK_SENDER;
    if (clock_mode == CLOCK_PTP && !HAVE_PTP_CLOCK) {
        fprintf(stderr, "ravenna-rx: --clock ptp needs Linux: this system keeps no clock on PTP time\n");
        return 2;
    }
    if (clock_mode == CLOCK_SENDER && !from.host) {
        fprintf(stderr, "ravenna-rx: --clock sender needs --from\n");
        return 2;
    }
    if (link_offset_ms == 0.0) link_offset_ms = from.host ? FROM_LINK_OFFSET_MS : DEFAULT_LINK_OFFSET_MS;
    if ((iface2 || group2_s || skew_ms != 0.0) && (from.host || single || (!group_s && !wired_room))) {
        fprintf(stderr, "ravenna-rx: --iface2, --group2 and --skew-ms are for copies of the streams of --group, "
                        "and go without --from and --single\n");
        return 2;
    }
    if (skew_ms < 0.0 || skew_ms > link_offset_ms / 2.0) {
        fprintf(stderr, "ravenna-rx: --skew-ms can be at most half the link offset, %.2f; a larger "
                        "--link-offset-ms, on every receiver, allows more\n", link_offset_ms / 2.0);
        return 2;
    }
    if (latency_us == 0) {
        latency_us = (int)(link_offset_ms * 2000.0);
        if (latency_us < DEFAULT_LATENCY_US) latency_us = DEFAULT_LATENCY_US;
    }
    struct rx_socket sk;
    memset(&sk, 0, sizeof(sk));
    if (group_s && rx_groups_parse(&sk, group_s) < 0) {
        fprintf(stderr, "ravenna-rx: --group must be an IPv4 multicast address, "
                        "or up to %d separated by commas\n", RX_MAX_GROUPS);
        return 2;
    }
    if (group_s && !from.host && !single && rx_copies_parse(&sk, group2_s) < 0) {
        fprintf(stderr, "ravenna-rx: --group2 must have a multicast address for each one of --group\n");
        return 2;
    }
    /* Say to whoever lists the receivers of this network what this one is,
     * and already while its room is not there yet. */
    struct endpoint me;
    memset(&me, 0, sizeof(me));
    if (gethostname(me.name, sizeof(me.name) - 1) != 0) me.name[0] = 0;
    snprintf(me.dac, sizeof(me.dac), "%s", dac);
    snprintf(me.card, sizeof(me.card), "%s", card_name(&from));
    snprintf(me.speakers, sizeof(me.speakers), "%s", from.speakers ? from.speakers : "");
    me.link_offset_ms = g_offset_ms = link_offset_ms;
    me.settable = g_settings != NULL;
    endpoint_id(me.id, dac);
    me.channels = most;
    me.given = from.speakers != NULL;
    me.native_dsd = takes_native;
    me.dop = dsd_dop || listed;
    snprintf(me.dop_by, sizeof(me.dop_by), "%s", dsd_given ? "set" : listed ? listed->by : "");
    from.native = takes_native;
    snprintf(me.sync, sizeof(me.sync), "%s", sync_clock ? "clock" : sync_resample ? "resample" : "none");
    if (g_settings) announce_settable(set_kept);
    if (announce_start(&me) != 0) perror("ravenna-rx: cannot say that it is here (continuing)");
    announce_label(g_kept.label);
    g_argv = argv;
    announce_watch(STUCK_S, stuck);
    if (homeless) {
        fprintf(stderr, "ravenna-rx: in no room yet; a sender's page can put it in one\n");
        while (!g_stop) {
            const struct timespec nap = { 0, 100000000 };
            announce_alive();
            again_if_set();
            nanosleep(&nap, NULL);
        }
        announce_stop();
        return 0;
    }

    const struct asking *named = NULL;     /* where the speakers' channels were found out */
    if (from.host && !group_s) {
        from.by_name = 1;
        from.find.host = from.discover ? NULL : from.host;
        if (find_groups(&from) != 0) return 1;
        sk.groups = from.req.channels;
        memcpy(sk.group, from.req.group, sizeof(sk.group[0]) * (size_t)sk.groups);
        snprintf(me.speakers, sizeof(me.speakers), "%s", from.names);
        named = &from;
    }
    if (wired_room) {
        /* Ask which streams the room's speakers are, then listen for them, and
         * go on looking at who plays to the room (unicast.h). */
        look = from;
        look.discover = look.by_name = look.wired = 1;
        look.host = "the network";
        look.find.host = NULL;
        look.find.fd = -1;
        if (find_groups(&look) != 0) return 1;
        sk.groups = look.req.channels;
        memcpy(sk.group, look.req.group, sizeof(sk.group[0]) * (size_t)sk.groups);
        snprintf(me.speakers, sizeof(me.speakers), "%s", look.names);
        named = &look;
        if (!single && rx_copies_parse(&sk, group2_s) < 0) {
            fprintf(stderr, "ravenna-rx: --group2 must have a multicast address for each speaker\n");
            return 2;
        }
    }
    if (from.host) snprintf(me.sender, sizeof(me.sender), "%s", from.host);
    for (int i = 0; i < sk.groups; i++) {
        char ip[INET_ADDRSTRLEN];
        const size_t n = strlen(me.groups);
        if (inet_ntop(AF_INET, &sk.group[i], ip, sizeof(ip)) && n + sizeof(ip) + 1 < sizeof(me.groups))
            snprintf(me.groups + n, sizeof(me.groups) - n, "%s%s", n ? "," : "", ip);
    }
    announce_text(&me);
    /* With --from the sender has already joined them, in one stream. */
    const int streams = sk.groups > 1 && !from.host ? sk.groups : 1;
    if (from.host) {
        if (channels != 0 && channels != sk.groups) {
            fprintf(stderr, "ravenna-rx: each group or speaker is one channel; leave --channels out\n");
            return 2;
        }
        channels = sk.groups;
        from.req.channels = sk.groups;
        memcpy(from.req.group, sk.group, sizeof(sk.group[0]) * (size_t)sk.groups);
    }
    if (streams > 1 && channels != 0 && channels != streams) {
        fprintf(stderr, "ravenna-rx: with several groups each is one mono "
                        "channel; leave --channels out\n");
        return 2;
    }
    if (streams > 1) channels = streams;
    else if (channels == 0) channels = DEFAULT_CHANNELS;
    if (channels < 1 || channels > MAX_CHANNELS) {
        fprintf(stderr, "ravenna-rx: --channels must be 1..%d\n", MAX_CHANNELS);
        return 2;
    }
    if (rate_hz < 8000 || rate_hz > 6144000) {
        fprintf(stderr, "ravenna-rx: --rate must be 8000..6144000\n");
        return 2;
    }
    /* A steered clock is set up for one rate. */
    const int follow = !rate_given && !sync_clock;
    if (dop && !from.host && !follow && !dop_rate(rate_hz)) {
        fprintf(stderr,
                "ravenna-rx: --dop needs --rate 176400 (DSD64), 352800 "
                "(DSD128), 705600 (DSD256) and so on\n");
        return 2;
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "ravenna-rx: --port must be 1..65535\n");
        return 2;
    }
    if (dsd_pt < 0 || dsd_pt > 127 || only_pt < 0 || only_pt > 127 || dsd_pt == only_pt) {
        fprintf(stderr, "ravenna-rx: --payload-type and --dsd-payload-type must be 0..127, and not the same\n");
        return 2;
    }
    if (!(link_offset_ms >= 0.25 && link_offset_ms <= 1000.0)) {
        fprintf(stderr, "ravenna-rx: --link-offset-ms must be 0.25..1000\n");
        return 2;
    }
    if (latency_us < 1000 || latency_us > 2000000) {
        fprintf(stderr, "ravenna-rx: --latency-us must be 1000..2000000\n");
        return 2;
    }
    if (rt_prio < 0 || rt_prio > 99) {
        fprintf(stderr, "ravenna-rx: --rt-prio must be 1..99\n");
        return 2;
    }
    if (sync_clock != (si5345_spec != NULL || imx_pll_s != NULL) || (si5345_spec && imx_pll_s)) {
        fprintf(stderr, "ravenna-rx: --sync clock goes with one of --si5345 and --imx-pll\n");
        return 2;
    }

    /* The steerable clock is opened first: if it is not there, nothing
     * else should start. */
    struct si5345 clk;
    memset(&clk, 0, sizeof(clk));
    struct si5345_io clk_io = { 0 };
    struct imxpll pll;
    memset(&pll, 0, sizeof(pll));
    const char *const clk_name = imx_pll_s ? "i.MX audio PLL" : "Si5345";
    if (imx_pll_s) {
        struct imxpll_io io;
        if (strlen(imx_pll_s) != 1 || imxpll_debugfs(&io, imx_pll_s[0] - '0') < 0) {
            fprintf(stderr, "ravenna-rx: --imx-pll must be 1 or 2\n");
            return 2;
        }
        if (imxpll_open(&pll, &io, rate_hz) < 0) {
            fprintf(stderr, "ravenna-rx: i.MX audio PLL %s: %s\n", imx_pll_s, pll.err);
            return 1;
        }
        fprintf(stderr, "ravenna-rx: steering i.MX audio PLL %s; one step is %.3f ppm\n",
                imx_pll_s, 1e6 / pll.steps);
    } else if (sync_clock) {
        char bus[128], why[200];
        int addr = 0, ndiv = 0;
        if (sscanf(si5345_spec, "%127[^,],%i,%d", bus, &addr, &ndiv) != 3 ||
            addr < 0x08 || addr > 0x77) {
            fprintf(stderr, "ravenna-rx: --si5345 wants BUS,ADDR,N, e.g. "
                            "/dev/i2c-1,0x68,0\n");
            return 2;
        }
        if (si5345_i2c_open(&clk_io, bus, addr, why, (int)sizeof(why)) < 0) {
            fprintf(stderr, "ravenna-rx: Si5345: %s\n", why);
            return 1;
        }
        if (si5345_open(&clk, &clk_io, ndiv) < 0) {
            fprintf(stderr, "ravenna-rx: Si5345: %s\n", clk.err);
            return 1;
        }
        fprintf(stderr,
                "ravenna-rx: steering Si5345 N%d on %s (0x%02x); one step is "
                "%.4f ppb\n", ndiv, bus, addr, 1e9 / (double)clk.base_num);
    }

    if (link_offset_ms * 1000.0 > (double)latency_us) {
        fprintf(stderr,
                "ravenna-rx: --link-offset-ms %.1f needs more queued audio "
                "than --latency-us %d holds; raise --latency-us\n",
                link_offset_ms, latency_us);
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int64_t link_ns = (int64_t)(link_offset_ms * 1.0e6);    /* less if --one-dac has to */
    struct rx_clock clock;
    rx_clock_init(&clock, clock_mode == CLOCK_SENDER ? RX_CLOCK_SENDER
                  : clock_mode == CLOCK_PTP ? RX_CLOCK_PTP : RX_CLOCK_NONE, rate_hz, link_ns);
    clock.automatic = clock_mode == CLOCK_AUTO;
    clock.tai = tai_at;
    clock.no_ptp = !HAVE_PTP_CLOCK;
    uint8_t buf[RX_BUF_BYTES];

    if (from.host) {
        /* Nothing can be opened before the sender has said what rate it
         * sends at. It starts sending when asked again. */
        while (!g_stop && from.rate_hz == 0) {
            again_if_set();
            struct in_addr to;
            uint64_t at;
            keep_asking(&from, &sk, mono_now_ns());
            if (sk.from) {
                struct pollfd pfd = { .fd = sk.fd, .events = POLLIN };
                poll(&pfd, 1, (int)(UNICAST_ASK_NS / 1000000));
                int second;
                const ssize_t n = rx_socket_recv(&sk, buf, sizeof(buf), &to, &at, &second);
                if (n > 0) heard(&from, &clock, buf, (size_t)n, at);
            } else {
                sleep(1);
            }
        }
        if (g_stop) return 0;
        if (rate_given && rate_hz != from.rate_hz) {
            fprintf(stderr, "ravenna-rx: %s sends at %d Hz, not --rate %d\n", from.host,
                    from.rate_hz, rate_hz);
            return 1;
        }
        rate_hz = from.rate_hz;
        clock.rate_hz = rate_hz;
        if (dop && !dop_rate(rate_hz)) {
            fprintf(stderr, "ravenna-rx: %s sends at %d Hz, which cannot be DoP\n", from.host, rate_hz);
            return 1;
        }
    } else if (rx_socket_open(&sk, iface, iface2, port) < 0) {
        return 1;
    }

    /* The DAC is opened in the main loop, once the rate is known. If it is
     * not there at all, say so now. */
    struct dac *pcm = NULL;
    long buf_frames = 0;
    if (follow && !from.host && dac_probe(dac) < 0) return 1;

    if (rt_prio > 0) {
#ifdef __APPLE__
        /* No fixed priorities for a program here; this is the nearest. */
        if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) != 0)
            perror("ravenna-rx: pthread_set_qos_class_self_np (continuing)");
#else
        struct sched_param sp = { .sched_priority = rt_prio };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
            perror("ravenna-rx: sched_setscheduler (continuing)");
        if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
            perror("ravenna-rx: mlockall (continuing)");
#endif
    }

    struct out_path path;
    memset(&path, 0, sizeof(path));
    path.channels = channels;
    if (named) {
        /* The DAC's channels: those of the speakers, and for a device that
         * cannot be opened with fewer than it has, the rest of them, silent. */
        int wide = named->wide, plain = 1;
        memcpy(path.chan, named->chan, sizeof(path.chan));
        if (most > wide && (dac_wide || strncmp(dac, "hw:", 3) == 0))
            while (wide < most) path.chan[wide++] = -1;
        for (int i = 0; i < wide; i++) plain = plain && path.chan[i] == i;
        if (wide != channels || !plain) path.wide = wide;
    }
    const int dac_ch = path.wide ? path.wide : channels;
    path.dop = dop;
    path.direct = one_dac;
    path.per = 1.0;
    dop_enc_init(&path.enc, channels);
    if (sync_resample && dop) {
        path.dsd = dsd_sync_create(channels);
    } else if (sync_resample) {
        path.asrc = asrc_create(channels);
    }
    if (sync_resample && !path.dsd && !path.asrc) {
        fprintf(stderr, "ravenna-rx: resampler alloc failed\n");
        return 1;
    }
    /* A stream that stops is waited for once, for half the link offset
     * (50 ms at most). The rest of the queued audio covers the network and
     * the write to the DAC. */
    const uint64_t hold_ns = (uint64_t)(link_offset_ms * 0.5e6);
    struct join *join = join_create(streams, channels / streams, rate_hz, hold_ns, (uint64_t)link_ns);
    /* Not for DoP that is played untouched: its samples are not sound. */
    struct conceal *mend = bridge && !dop ? conceal_create(streams, channels / streams, rate_hz) : NULL;
    uint8_t *block = malloc((size_t)BLOCK_FRAMES * (size_t)channels * 3);
    if (!join || !block) {
        fprintf(stderr, "ravenna-rx: out of memory\n");
        return 1;
    }
    /* A receiver that resamples changes its way for DSD, and back: see
     * "the way for DSD" where the DAC is opened. What it has of each: */
    const int auto_dsd = path.asrc != NULL;
    struct asrc *const asrc_kept = path.asrc;
    struct dsd_sync *dsd_kept = path.dsd;
    int direct = one_dac;      /* at the DAC's own speed, bit for bit: for good, or for this DSD */
    int dop_now = dop;         /* what is played is DoP that is made anew */
    int undecided = 0;         /* it waits to know whether it is alone */
    int level_wait = 0;        /* it is silent for DSD until the system leaves the samples' level alone */
    int correcting = path.asrc || path.dsd || sync_clock;
    if (auto_dsd || one_dac) {
        /* Other receivers, and what the sender says of its streams. */
        struct in_addr any;
        any.s_addr = htonl(INADDR_ANY);
        if (!from.host) announce_stream(me.card, sk.group[0]);
        announce_hear(any);
    }
    int clk_failed = 0;
    struct sync_servo servo;
    sync_servo_init(&servo, imx_pll_s ? IMXPLL_MAX_OFFSET * 1e6 : SYNC_MAX_PPM);
    struct dac_pos pos;
    dac_pos_init(&pos);
    uint64_t read_ns = 0;                  /* next phase reading */
    uint32_t next_ts = 0;                  /* timestamp of the next sample to be queued */
    uint64_t wrote_ns = 0;                 /* when the last one was */
    double err_sum = 0.0, err_sum2 = 0.0;  /* for the log: servo steps since the last line */
    int err_n = 0;
    /* A DAC may start on the crystal of the last rate and change over later,
     * and it may start late. So once it runs steadily, the error is put right
     * in one step; from then on the servo holds it. */
    int settling = 0, steps = 0, steady = 0, jumps = 0;
    double settle_sum = 0.0, settle_prev = 0.0;
    int settle_n = 0;
    uint64_t settle_ns = 0;
    int64_t jump = 0;                      /* frames to leave out, or less than 0: silence to put in */
    uint64_t held = 0;                     /* frames of DSD's silence put in since anything was played */

    char rate_s[16] = "auto";
    if (!follow || from.host) snprintf(rate_s, sizeof(rate_s), "%d", rate_hz);
    fprintf(stderr,
            "ravenna-rx: %s=%s group=%s port=%d dac=%s ch=%d rate=%s "
            "link_offset_ms=%.2f latency_us=%d format=%s sync=%s\n",
            from.host ? "from" : "iface", from.host ? from.host : iface, group_s ? group_s : from.by_name || wired_room ? "(by name)" : "(unicast)", port, dac, channels,
            rate_s, link_offset_ms, latency_us,
            dop ? "DoP" : "PCM",
            one_dac ? "none (one DAC)" : imx_pll_s ? "clock (i.MX audio PLL)" : sync_clock ? "clock (Si5345)" : !sync_resample ? "none"
                           : dop ? "resample (DSD re-modulated)" : "resample");
    if (path.wide)
        fprintf(stderr, "ravenna-rx: on the DAC's %d channels: %s%s\n", path.wide, me.speakers,
                path.wide > named->wide ? ", and the rest silent" : "");

    if (iface2 || group2_s) {
        fprintf(stderr, "ravenna-rx: copies of the streams (ST 2022-7) are taken from %s%s%s\n",
                group2_s ? group2_s : "the usual groups", iface2 ? " and from " : "", iface2 ? iface2 : "");
        say_unjoined(&sk);
    }

    const size_t row = (size_t)channels * 3;
    const size_t part = row / (size_t)streams;      /* one stream's share */
    const uint64_t all = join_active(join);

    int primed = 0;            /* playout started for this run of the stream */
    int aligned = 0;           /* ...and started at its presentation instant */
    int64_t start_ns = 0;      /* when the DAC is to be started; 0 = it was */
    int restart = 0;
    uint64_t sync_last_ns = 0, sync_log_ns = 0, realign_ns = 0;
    uint64_t seen = all, seen_log_ns = 0;
    unsigned clock_changes = 0;
    int said_clock = 0, said_flight = 0, rc = 0;
    int again = 0;                       /* go to another sender of the room */
    int sound = 0;                       /* ...after the tone that says which box this is */
    uint64_t last_rx_ns = 0;
    int ask_it = 0;                      /* ask this one for its streams, which do not get here */
    uint64_t plays_ns = 0;               /* with --iface: since when ours has had something to play; 0: it has not */
    int came = 0;                        /* a packet has, from it */
    int64_t age_min_ns = INT64_MAX, age_max_ns = INT64_MIN;    /* since the last log line */
    uint64_t log_ns = mono_now_ns(), lost_logged = 0;
    /* For the page of a sender: see announce_health(). The latest that a
     * packet came is of this stretch of time and the one before. */
    struct endpoint_health health = { .late_us = -1 };
    int64_t late_now_ns = INT64_MIN, late_before_ns = INT64_MIN;
    uint64_t health_ns = 0, late_since_ns = 0;
    uint64_t mended_frames = 0, mended_logged = 0;    /* of lost_frames: carried on, not silent */
    uint64_t skip_ns = 0, skipped = 0;     /* looking for a start since; frames passed over */
    uint64_t rx = 0, dropped = 0, lost_frames = 0, underruns = 0, restarts = 0;
    /* An underrun is said when it happens, and again when sound is back. */
    uint64_t ran_out_ns = 0, ran_out_skipped = 0;
    unsigned ran_out_again = 0;

    /* Copies of the streams: see copies.h. */
    static struct copies cp;
    copies_init(&cp, streams, iface2 || group2_s);
    int ways = 0;              /* 1 the streams, 2 their copies, 3 both: as last said */
    int two = 0;               /* copies have arrived, and the newest audio is kept back for them */
    uint64_t late_copies = 0, way_lost_logged[2] = { 0, 0 };
    uint64_t first_ns = 0;     /* when a packet last came the first way */
    uint64_t two_ns = 0;       /* when the first copy came */

    int open_rate = follow && !from.host ? 0 : rate_hz;    /* open the DAC at this one; 0: do not */
    int rate_ok = 0;           /* the DAC is open at the stream's rate; until then, silence */
    int refused_hz = 0;        /* the DAC does not do this one */
    int said_rate = 0;
    int refused_dsd = 0;
    int want_dsd = 0;          /* what the stream is, as far as is known */
    int open_dsd = 0;          /* what the DAC was last opened for */
    int said_dsd = -2;         /* what the sender said then; see stated_dsd() */
    uint64_t unlike = 0;       /* frames left out because they were not what the sender says */
    int mute = 0;              /* it is DSD, and the DAC would make noise of it */
    uint64_t pcm_frames = 0;   /* of PCM in a row while the DAC is open for DSD */
    uint64_t zero_frames = 0;  /* of zeros, likewise */
    uint64_t quiet = 0;        /* frames of silence in a row */
    uint64_t alone_frames = 0; /* frames in a row for which no other receiver was known of */
    int64_t fix = 0;           /* like `jump`, but only while it is silent */
    uint64_t fix_ns = 0;       /* not before */
    const double asked_ms = link_offset_ms;
    unsigned replies0 = 0;     /* before the last jump */
    /* Native DSD (dsd_wire.h). Without --from nothing says how many bytes
     * of a channel a frame has; two packets in a row do: the bytes of the
     * first for each channel, by the frames to the second. Three is L24
     * after all, under that payload type. */
    struct wire_seen { int have; uint16_t seq; uint32_t ts; size_t bytes; } *wire_last =
        calloc((size_t)streams, sizeof(*wire_last));
    int wire_bytes = 0;        /* 0: not known yet */
    uint64_t wire_count = 0;   /* see dsd_wire_dop_ts() */
    static uint8_t wire_dop[RX_BUF_BYTES / 2 * 3 + 3];
    struct rate_find *finds = calloc((size_t)streams, sizeof(*finds));
    if (!finds || !wire_last) {
        fprintf(stderr, "ravenna-rx: out of memory\n");
        return 1;
    }

    while (!g_stop) {
        if (g_set) {
            again = 1;
            break;
        }
        if (g_identify) {
            /* Not into music: only while nothing comes from the sender. */
            if (last_rx_ns && mono_now_ns() - last_rx_ns < 1000000000ull) {
                fprintf(stderr, "ravenna-rx: asked from a sender's page to sound, but it is playing; not now\n");
                g_identify = 0;
            } else {
                sound = again = 1;
                break;
            }
        }
        rx_clock_tick(&clock, mono_now_ns());
        announce_state(rate_ok ? rate_hz : 0, rate_hz > 0 ? lost_frames * 1000u / (uint64_t)rate_hz : 0,
                       clock.source == RX_CLOCK_PTP ? "PTP" : clock.source == RX_CLOCK_SENDER ? "sender"
                       : clock.source == RX_CLOCK_ARRIVAL ? "arrival" : clock.source == RX_CLOCK_HOLD ? "PTP, held" : "");
        {
            /* A sender's page is to say what becomes of DSD, and why nothing is heard. */
            const char *const does = undecided ? "" : mute ? "silent" : !path.dsd_out ? ""
                                   : direct ? "bit" : path.dsd ? "made" : "";
            if (strcmp(me.dsd, does) != 0) {
                snprintf(me.dsd, sizeof(me.dsd), "%s", does);
                announce_text(&me);
            }
        }
        if (mono_now_ns() - health_ns >= HEALTH_EVERY_NS) {
            health_ns = mono_now_ns();
            if (health_ns - late_since_ns >= HEALTH_LATE_NS) {
                late_since_ns = health_ns;
                late_before_ns = late_now_ns;
                late_now_ns = INT64_MIN;
            }
            const int64_t late = late_now_ns > late_before_ns ? late_now_ns : late_before_ns;
            health.underruns = underruns;
            health.restarts = restarts;
            health.mended_ms = rate_hz > 0 ? mended_frames * 1000u / (uint64_t)rate_hz : 0;
            health.late_us = late == INT64_MIN ? -1 : late < 0 ? 0 : late > 2000000000 ? 2000000 : (int)(late / 1000);
            announce_health(&health);
            if (level_wait && dac_level_untouched(dac) == 1) open_rate = rate_hz;
        }
        if (open_rate) {
            int refused = 0;
            /* What it is opened for is worked out before it is closed.
             * At a rate that DoP does not have the stream is not DSD, whatever
             * it was at its last rate: opened so, the DAC would be given the DSD
             * idle pattern for silence, which is noise to it at such a rate. */
            const int says = one_dac || auto_dsd ? stated_dsd(&from, open_rate) : -1;
            if (says >= 0) want_dsd = says;
            if (!dop_rate(open_rate)) want_dsd = 0;
            /* Whether a receiver that resamples is alone with its card, for DSD. */
            const int is_alone = auto_dsd && want_dsd ? alone_now(&from) : 0;
            /* A DAC that plays DoP and goes on with it at the same rate, as
             * when another receiver of the card has come or gone, stays in
             * DSD: nothing is played to take it out. */
            const int stays = path.gave_dop && want_dsd && open_rate == rate_hz && is_alone != -2;
            if (pcm) {
                /* With a long buffer the end of what was before is still in
                 * it, and the sender's pause is long enough to hear it out.
                 * A DAC that played DoP is taken out of DSD behind that. */
                if (path.gave_dop && !stays) leave_dop(&path, rate_hz, from.host ? &from : NULL, &sk);
                else if (direct && primed && aligned && !start_ns) dac_drain(pcm);
                dac_drop(pcm);
                dac_close(pcm);
                pcm = NULL;
            }
            rate_hz = open_rate;
            open_rate = 0;
            if (follow) fprintf(stderr, "ravenna-rx: the stream is at %d Hz\n", rate_hz);
            if (says != said_dsd && follow)
                fprintf(stderr, "ravenna-rx: %s\n", says < 0 ? "the sender does not say what the stream is; the samples tell"
                                                            : says ? "the sender says that the stream is DSD"
                                                                   : "the sender says that the stream is PCM");
            said_dsd = says;
            open_dsd = want_dsd;
            path.dsd_out = path.bytes = path.gave_dop = 0;
            held = 0;
            path.per = 1.0;
            mute = 0;
            pcm_frames = zero_frames = quiet = alone_frames = 0;
            fix = 0;
            /* The way for DSD, of a receiver that resamples: alone with its
             * card it plays the bits as they are, at the DAC's own speed, as
             * --one-dac does; with others it makes them anew to stay in step
             * with them (dsd_sync.h). PCM is resampled again. */
            int alone = 0;
            undecided = level_wait = 0;
            if (auto_dsd) {
                alone = is_alone == 1;
                undecided = is_alone == -2;
                direct = dop_now = 0;
                path.asrc = asrc_kept;
                path.dsd = NULL;
                path.direct = path.dop = 0;
            }
            if ((one_dac || auto_dsd) && want_dsd) {
                if (!dsd_dop && !undecided) {
                    pcm = dac_open_dsd(dac, dac_ch, rate_hz, latency_us, &buf_frames, &path.bytes,
                                       &path.little);
                    if (pcm) path.per = path.bytes / 2.0;
                }
                /* By the list: a DAC that was tried, as it was tried; one that is only
                 * inferred, while nothing on the way changes the level of the samples. */
                const int by_list = listed && !dsd_dop && !pcm && !undecided;
                const int level_ok = !by_list || strcmp(listed->by, "tried") == 0 || dac_level_untouched(dac) == 1;
                path.dsd_out = !undecided && (dsd_dop || pcm != NULL || (listed && level_ok));
                level_wait = !level_ok;
                if (path.dsd_out && auto_dsd && !alone && !dsd_kept && !(dsd_kept = dsd_sync_create(channels))) {
                    fprintf(stderr, "ravenna-rx: out of memory\n");
                    rc = 1;
                    break;
                }
                mute = !path.dsd_out;
                if (undecided)
                    fprintf(stderr, "ravenna-rx: the stream is DSD; silent for a moment, until it is known whether "
                                    "another receiver plays %s too\n", me.card);
                else if (mute && !level_ok)
                    fprintf(stderr, "ravenna-rx: the stream is DSD and %s is on the list of DACs taken to play DoP, but its "
                                    "volume in the system is not at full, which would make noise of DoP; silent. "
                                    "Set it to full, or say yes to DSD as DoP on a sender's page\n", dac);
                else if (mute)
                    fprintf(stderr, "ravenna-rx: the stream is DSD and %s has no DSD format for it; "
                                    "silent. If it is known to take DoP, use --dsd dop or say so on a sender's page\n", dac);
                else if (auto_dsd) {
                    path.asrc = NULL;
                    if (alone) {
                        direct = path.direct = 1;
                    } else {
                        dop_now = path.dop = 1;
                        path.dsd = dsd_kept;
                    }
                    fprintf(stderr, "ravenna-rx: the stream is DSD: %s\n",
                            alone ? "played bit for bit at the DAC's own speed, since no other receiver plays this card"
                                  : "made anew to keep step with other receivers (not the bits of the stream)");
                }
            }
            correcting = path.asrc || path.dsd || sync_clock;
            if (pcm) {
                /* Open for native DSD already. */
            } else if (follow && dop && !dop_rate(rate_hz)) {
                fprintf(stderr, "ravenna-rx: that cannot be DoP\n");
                refused = 1;
            } else if (!(pcm = dac_open(dac, dac_ch, rate_hz, latency_us, &buf_frames, &refused)) &&
                       !(follow && refused)) {
                rc = 1;
                break;
            }
            if (auto_dsd && !direct && link_offset_ms != asked_ms) {
                link_offset_ms = me.link_offset_ms = asked_ms;
                link_ns = (int64_t)(link_offset_ms * 1.0e6);
                announce_text(&me);
            }
            if (direct && pcm) {
                /* A USB DAC's driver has room for 1 MB, which is less than
                 * was asked for at high rates. Nobody else has to wait as
                 * long, so stay in the middle of what there is. */
                const double half_ms = (double)buf_frames * path.per * 500.0 / rate_hz;
                link_offset_ms = asked_ms < half_ms ? asked_ms : half_ms;
                link_ns = (int64_t)(link_offset_ms * 1.0e6);
                if (asked_ms > half_ms)
                    fprintf(stderr, "ravenna-rx: the DAC's buffer is short at this rate; "
                                    "the link offset is %.0f ms\n", link_offset_ms);
                me.link_offset_ms = link_offset_ms;
                announce_text(&me);
            }
            join_destroy(join);
            join = join_create(streams, channels / streams, rate_hz, hold_ns, (uint64_t)link_ns);
            conceal_destroy(mend);
            mend = bridge && !dop && !(auto_dsd && want_dsd)
                 ? conceal_create(streams, channels / streams, rate_hz) : NULL;
            if (!join) {
                fprintf(stderr, "ravenna-rx: out of memory\n");
                rc = 1;
                break;
            }
            if (two) keep_back(join, skew_ms, link_offset_ms, rate_hz);
            refused_hz = refused ? rate_hz : 0;
            refused_dsd = want_dsd;    /* a DAC may take DSD where it takes no PCM */
            rate_ok = !refused;
            if (refused) fprintf(stderr, "ravenna-rx: silent until the stream is at another rate\n");
            path.pcm = pcm;
            /* It is in DSD still, from before it was closed: said so, it is
             * taken out if this ends before any DoP has gone to it again. */
            if (stays && pcm && !path.bytes) path.gave_dop = 1;
            path_reset(&path);
            sync_servo_restart(&servo);
            dac_pos_init(&pos);
            clock.rate_hz = rate_hz;
            rx_clock_stream_jumped(&clock);
            wire_count = 0;
            memset(finds, 0, sizeof(*finds) * (size_t)streams);
            primed = aligned = restart = said_flight = 0;
            jump = 0;
            start_ns = 0;
            sync_last_ns = 0;
            skip_ns = 0;
            lost_logged = lost_frames;
            mended_logged = mended_frames;
            age_min_ns = INT64_MAX;
            age_max_ns = INT64_MIN;
            /* What came in meanwhile has gaps, and starting with it would
             * mean starting late. */
            struct in_addr to;
            uint64_t at_ns;
            ssize_t n;
            int second;
            while ((n = rx_socket_recv(&sk, buf, sizeof(buf), &to, &at_ns, &second)) >= 0)
                if (from.host) heard(&from, &clock, buf, (size_t)n, at_ns);
        }

        int64_t wait_ns = join_wait_ns(join, mono_now_ns());
        if (wait_ns < 0 || wait_ns > POLL_MAX_NS) wait_ns = POLL_MAX_NS;
        if (pcm && path.gave_dop && (path.dop || path.dsd_out) && !path.bytes && primed && !start_ns) {
            /* A DAC that plays DoP is not left to run dry, as it would in
             * the sender's pause before another format: digital zero, or a
             * stream that stops, leaves it in DSD, and the quiet PCM that
             * takes it out does so only straight behind DSD (leave_dop()).
             * So it is given DSD's silence while nothing comes, with the
             * markers carrying on. That counts as the stream's: if the same
             * stream goes on, as much of it is left out. So it is done only
             * when the queue has all but run out: what is queued is there
             * for packets that come late, and those are music. */
            int64_t low_ns = link_ns / 4 < HOLD_LOW_NS ? link_ns / 4 : HOLD_LOW_NS;
            if (low_ns < HOLD_MIN_NS) low_ns = HOLD_MIN_NS;
            if (low_ns > link_ns / 2) low_ns = link_ns / 2;     /* a queue shorter than that is never above it */
            long avail = 0, dly = 0;
            if (wait_ns > 0 && mono_now_ns() - wrote_ns >= (uint64_t)low_ns / 2 &&
                dac_position(pcm, &avail, &dly) == 0 &&
                (double)(buf_frames - avail) < (double)low_ns * 1e-9 * rate_hz) {
                const size_t n = ((size_t)((double)low_ns * 1e-9 * rate_hz) + 2) & ~(size_t)1;
                if (!held)
                    fprintf(stderr, "ravenna-rx: nothing to play: the DAC is given the silence of DSD meanwhile, "
                                    "which keeps it in DSD\n");
                if (play(&path, NULL, n) >= 0) {
                    held += n;
                    jump += (int64_t)n;
                }
                if ((double)held > HOLD_MAX_S * rate_hz) {
                    /* The stream has ended: out of DSD, as before a stop. */
                    leave_dop(&path, rate_hz, from.host ? &from : NULL, &sk);
                    if (mend) conceal_reset(mend);
                    dac_drop(pcm);
                    dac_prepare(pcm);
                    primed = 0;
                    path_reset(&path);
                    sync_servo_restart(&servo);
                    dac_pos_restart(&pos);
                    jump = fix = 0;
                    held = 0;
                    restart = 0;
                }
            }
            if (wait_ns > low_ns / 4) wait_ns = low_ns / 4;
        }
        if (from.host || wired_room) {
            struct asking *const a = from.host ? &from : &look;
            const uint64_t now = mono_now_ns();
            if (from.host) keep_asking(&from, &sk, now);
            const int moved = has_moved(a, now);
            if (moved >= 2) {
                fprintf(stderr, "ravenna-rx: %s %s, and another sender %s the room %s; going there\n", a->host,
                        moved == 2 ? "has nothing to play" : "does not answer", moved == 2 ? "plays to" : "has",
                        card_name(a));
                again = 1;
                break;
            }
            if (moved) {
                fprintf(stderr, "ravenna-rx: the sound cards of the sender have changed; stopping, start me again\n");
                rc = EXIT_RATE_CHANGED;
                break;
            }
            if (wired_room && !came) {
                if (look.idle) plays_ns = 0;
                else if (!plays_ns) plays_ns = now;
                if (plays_ns && now - plays_ns > NOT_HERE_NS) {
                    fprintf(stderr, "ravenna-rx: %s plays to the room %s, and its streams do not get here by multicast; "
                            "asking it for them instead, without PTP\n", look.at, card_name(&look));
                    ask_it = 1;
                    break;
                }
            }
            const int64_t next = from.host ? (int64_t)(from.next_ns - now) : wait_ns;
            if (next < wait_ns) wait_ns = next > 0 ? next : 0;
        }
        if (start_ns) {
            /* Go on receiving until just before the start. */
            const int64_t left = start_ns - (int64_t)play_now_ns(&clock) - START_SPIN_NS;
            if (left <= 0) {
                start_playout(pcm, &clock, start_ns);
                start_ns = 0;
            } else if (left < wait_ns) {
                wait_ns = left;
            }
        }
        if (primed && aligned && !start_ns && !restart &&
            mono_now_ns() - wrote_ns < (uint64_t)link_ns / 2) {
            const int64_t left = (int64_t)(read_ns - mono_now_ns());
            if (left < wait_ns) wait_ns = left > 0 ? left : 0;
        }
        if (wait_readable(sk.fd, wait_ns) < 0) {
            if (errno == EINTR) continue;
            perror("ravenna-rx: waiting for packets");
            break;
        }

        /* A phase reading: when the next sample handed to the DAC will reach
         * the DAC (now + queued frames) against when its timestamp says it
         * should (sampling instant + link offset). A late packet finds the
         * queue shorter by the same amount, so arrival jitter cancels.
         * Readings are not tied to the packets; dac_pos.h says why. But once
         * the stream stops the queue runs dry and they mean nothing: they
         * would spoil the learned rate for the next one. */
        if (primed && aligned && !restart && !jump && !fix && mono_now_ns() >= read_ns &&
            mono_now_ns() - wrote_ns < (uint64_t)link_ns / 2) {
            long dly = 0, avail = 0;
            read_ns = dac_pos_next_ns(&pos, mono_now_ns());
            if (dac_position(pcm, &avail, &dly) == 0) {
                const uint64_t now_ns = play_now_ns(&clock);
                const uint64_t ts_ns = rtp_ts_to_tai_ns(next_ts, rate_hz, now_ns);
                const double queued = path.per * dac_pos_queued(&pos, dly, buf_frames - avail);
                const double err_s =
                    (double)((int64_t)now_ns - (int64_t)ts_ns - link_ns) * 1e-9
                    + (queued - path_offset(&path)) / (double)rate_hz;
                if (settling) {
                    if (!settle_ns) settle_ns = now_ns;
                    settle_sum += err_s;
                    settle_n++;
                    if (now_ns - settle_ns >= SYNC_UPDATE_NS) {
                        const double mean = settle_sum / settle_n;
                        steady = steps > 0 && fabs(mean - settle_prev) < SETTLE_DRIFT_S ? steady + 1 : 0;
                        settle_prev = mean;
                        settle_sum = 0.0;
                        settle_n = 0;
                        settle_ns = now_ns;
                        steps++;
                        if (steady >= SETTLE_STEPS || steps >= SETTLE_MAX_STEPS) {
                            /* A queue that ran low had less in flight than
                             * there will be, so learn that anew, and look
                             * again after a step. */
                            dac_pos_init(&pos);
                            settling = steady && fabs(mean) > JUMP_MIN_S && jumps < JUMPS_MAX;
                            steps = steady = 0;
                            if (settling) {
                                jumps++;
                                /* An even number keeps DoP's markers in turn. */
                                jump = 2 * llround(mean * rate_hz / 2.0);
                                fprintf(stderr, "ravenna-rx: the DAC is %.2f ms %s; putting it right in one step\n",
                                        fabs(mean) * 1e3, mean > 0.0 ? "late" : "early");
                            }
                        }
                    }
                } else {
                    sync_servo_add(&servo, err_s);
                }

                if (settling || jump) {
                    sync_last_ns = 0;
                } else if (sync_last_ns == 0 || now_ns < sync_last_ns ||
                    now_ns - sync_last_ns > 20 * SYNC_UPDATE_NS) {
                    /* First reading, or the clock stepped. */
                    sync_last_ns = now_ns;
                    sync_log_ns = now_ns;
                    err_sum = err_sum2 = 0.0;
                    err_n = 0;
                } else if (now_ns - sync_last_ns >= SYNC_UPDATE_NS) {
                    const double dt_s = (double)(now_ns - sync_last_ns) * 1e-9;
                    sync_last_ns = now_ns;
                    /* Bit for bit at the DAC's own speed nothing follows the
                     * ratio: the error is only looked at. */
                    if (correcting) sync_servo_update(&servo, dt_s);
                    else sync_servo_watch(&servo, dt_s);
                    const double ratio = 1.0 + servo.offset;
                    err_sum += servo.mean_err_s;
                    err_sum2 += servo.mean_err_s * servo.mean_err_s;
                    err_n++;
                    path_set_ratio(&path, ratio);
                    if (sync_clock) {
                        /* Late means the DAC is slow: the same correction
                         * the resampler would apply, applied to the clock. */
                        const int cr = imx_pll_s ? imxpll_set_offset(&pll, servo.offset)
                                                 : si5345_set_offset(&clk, servo.offset);
                        if (cr < 0 && !clk_failed)
                            fprintf(stderr, "ravenna-rx: %s: %s; the clock is no longer steered\n",
                                    clk_name, imx_pll_s ? pll.err : "write failed");
                        clk_failed = cr < 0;
                    }
                    if (fabs(servo.mean_err_s) > (direct ? ONE_REPRIME * link_offset_ms * 1e-3 : SYNC_REPRIME_S)) {
                        fprintf(stderr,
                                "ravenna-rx: phase error %+.2f ms is too far "
                                "to slew; restarting on the timeline\n",
                                servo.mean_err_s * 1e3);
                        restart = 1;
                    } else if (now_ns - sync_log_ns >= SYNC_LOG_NS) {
                        sync_log_ns = now_ns;
                        /* Over all of the last ten seconds, not just now. */
                        const double mean = err_sum / err_n, rms = sqrt(err_sum2 / err_n);
                        const double vary = sqrt(fmax(0.0, err_sum2 / err_n - mean * mean));
                        health.has_err = 1;
                        health.err_us = (int)lround(fmax(-2e9, fmin(2e9, mean * 1e6)));
                        health.jitter_us = (int)lround(fmin(2e9, vary * 1e6));
                        health.trim_ppb = correcting ? (int)lround(servo.offset * 1e9) : 0;
                        health.locked = correcting && servo.locked && rms < SYNC_SERVO_LOCK_ERR_S;
                        if (correcting) {
                            fprintf(stderr,
                                    "ravenna-rx: sync err=%+.1f us, varying by %.1f us, "
                                    "trim=%+.2f ppm %s\n",
                                    mean * 1e6, vary * 1e6, servo.offset * 1e6,
                                    servo.locked && rms < SYNC_SERVO_LOCK_ERR_S ? "locked"
                                                                                : "acquiring");
                        } else if (direct) {
                            fprintf(stderr, "ravenna-rx: the DAC is %.2f ms %s\n",
                                    fabs(mean) * 1e3, mean > 0.0 ? "behind" : "ahead");
                        } else {
                            fprintf(stderr,
                                    "ravenna-rx: sync=none err=%+.1f us, varying by %.1f us "
                                    "(uncorrected)\n", mean * 1e6, vary * 1e6);
                        }
                        err_sum = err_sum2 = 0.0;
                        err_n = 0;
                        /* A driver that takes all there is, as a USB one
                         * does, has no steady amount in flight. */
                        const double flight_ms = pos.in_flight * path.per * 1e3 / rate_hz;
                        if (!said_flight && flight_ms > IN_FLIGHT_MAX * link_offset_ms) {
                            said_flight = 1;
                            fprintf(stderr,
                                    "ravenna-rx: the DAC's driver holds %.1f of the %.1f ms "
                                    "queued, which blurs the timing; a larger --link-offset-ms, "
                                    "on every receiver, would help\n", flight_ms, link_offset_ms);
                        }
                    }
                }
            }
        }

        /* Take everything that has arrived before deciding what is missing,
         * and judge that by the time before looking. */
        const uint64_t looked_ns = mono_now_ns();
        ssize_t n;
        struct in_addr to;
        uint64_t at_ns;
        int second;
        while ((n = rx_socket_recv(&sk, buf, sizeof(buf), &to, &at_ns, &second)) >= 0) {
            if (from.host && heard(&from, &clock, buf, (size_t)n, at_ns)) continue;
            uint8_t pt;
            uint16_t seq;
            uint32_t ssrc, pkt_ts;
            uint8_t *payload = buf + RTP_HDR_LEN;
            size_t bytes = (size_t)n > RTP_HDR_LEN ? (size_t)n - RTP_HDR_LEN : 0;
            if (bytes == 0 || rtp_hdr_parse((const struct rtp_hdr *)buf, &pt, &seq, &pkt_ts, &ssrc) < 0
                || (only_pt && pt != only_pt && pt != dsd_pt)) {
                dropped++;
                continue;
            }
            if (pt == dsd_pt) {
                const int each = channels / streams;
                int w = from.host ? from.dsd_bytes : wire_bytes;
                if (!from.host && !second) {
                    int i = 0;
                    while (i < streams - 1 && sk.group[i].s_addr != to.s_addr) i++;
                    struct wire_seen *const l = &wire_last[i];
                    const uint32_t step = pkt_ts - l->ts;
                    if (l->have && seq == (uint16_t)(l->seq + 1) && step > 0 && step < 65536
                        && l->bytes % ((size_t)each * step) == 0) {
                        const int found = (int)(l->bytes / (size_t)each / step);
                        if ((found == 3 || dsd_wire_is_bytes(found)) && found != wire_bytes) {
                            w = wire_bytes = found;
                            wire_count = 0;
                        }
                    }
                    *l = (struct wire_seen){ 1, seq, pkt_ts, bytes };
                }
                if (w == 0) continue;          /* not known yet, or the sender says it sends none */
                if (w != 3) {
                    /* With one byte in a frame the timestamp is halved, and
                     * the time of day says which half of its range that is in. */
                    uint64_t near = 0;
                    if (w == 1 && wire_count == 0) {
                        const uint64_t ns = rx_clock_ready(&clock) ? play_now_ns(&clock) : tai_now_ns();
                        const uint64_t hz = (uint64_t)(from.host ? from.wire_rate
                                                       : rate_ok && dsd_wire_bytes(rate_hz) ? dsd_wire_rate(rate_hz) : 352800);
                        near = ns / 1000000000ull * hz + ns % 1000000000ull * hz / 1000000000ull;
                    }
                    const uint32_t ts = dsd_wire_dop_ts(pkt_ts, w, &wire_count, near);
                    const size_t frames = bytes <= RX_BUF_BYTES ? dsd_wire_to_dop(payload, bytes, from.host ? channels : each,
                                                                                  w, ts, wire_dop) : 0;
                    if (frames == 0) {
                        dropped++;
                        continue;
                    }
                    payload = wire_dop;
                    bytes = frames * 3 * (size_t)(from.host ? channels : each);
                    pkt_ts = ts;
                }
            }
            if (bytes % part != 0) {
                dropped++;
                continue;
            }
            /* Which channels it is for. A group given twice feeds two. */
            uint64_t mine = 0;
            for (int i = 0; i < streams; i++) {
                if (streams > 1 && sk.group[i].s_addr != to.s_addr
                    && !(sk.copies && sk.group2[i].s_addr == to.s_addr))
                    continue;
                if (!sk.copies || copies_take(&cp, i, second, ssrc, seq, at_ns)) mine |= 1ull << i;
            }
            if (second && !mine) continue;       /* not a copy of these streams */
            if (second && !two) {
                two = 1;
                two_ns = at_ns;
                if (!iface2 && !group2_s) say_unjoined(&sk);
                fprintf(stderr, "ravenna-rx: copies of the streams are arriving too (ST 2022-7): what one way "
                                "loses is taken from the other, if it comes within %.2f ms\n",
                        keep_back(join, skew_ms, link_offset_ms, rate_hz));
            }
            /* The time and the rate are read from one way at a time: the
             * first, or the copies while that is down. */
            if (!second) first_ns = at_ns;
            const int lead = !second || at_ns - first_ns >= COPIES_QUIET_NS;
            rtp_swap24_inplace(payload, bytes / 3);
            rx++;
            came = 1;
            announce_packet(at_ns);
            last_rx_ns = mono_now_ns();
            if (rate_ok && lead) rx_clock_packet(&clock, pkt_ts, at_ns);
            else if (one_dac || auto_dsd) {
                /* Nothing is open, as when the DAC refused what was tried:
                 * what the stream is decides what is tried next. Of a stream
                 * whose rate is being found anew, what was said to everyone
                 * is of the rate before, and may be of the stream before:
                 * the samples tell until the DAC is opened, and what is said
                 * of the new rate counts there. */
                const int finding = !rate_ok && !from.host && follow && refused_hz != rate_hz;
                const int says = finding ? -1 : stated_dsd(&from, rate_hz);
                const enum dop_content c = dop_look(payload, bytes / part, channels / streams);
                if (says >= 0) want_dsd = says;
                else if (bytes / part >= DOP_LOOK_FRAMES) want_dsd = c == DOP_DSD;
            }
            if (rate_ok && lead && rx_clock_ready(&clock)) {
                const uint64_t t = rx_clock_at(&clock, at_ns);
                const int64_t age = (int64_t)(t - rtp_ts_to_tai_ns(pkt_ts, rate_hz, t));
                if (age < age_min_ns) age_min_ns = age;
                if (age > age_max_ns) age_max_ns = age;
                if (age > late_now_ns) late_now_ns = age;
            }
            for (int i = 0; i < streams; i++) {
                if (!(mine >> i & 1)) continue;
                const int found = from.host || !lead ? 0 : rate_find_add(&finds[i], pkt_ts, at_ns,
                                                                         rate_ok ? RATE_CHECK_NS : RATE_FIND_NS);
                if (found && !follow && found != rate_hz && !said_rate) {
                    said_rate = 1;
                    fprintf(stderr, "ravenna-rx: the stream is at %d Hz, not --rate %d\n", found, rate_hz);
                }
                if (found && follow && found == rate_hz && pcm) rate_ok = 1;
                else if (found && follow && (found != refused_hz || want_dsd != refused_dsd))
                    open_rate = found;
                const enum join_result r = join_push(join, i, pkt_ts, payload,
                                                     bytes / part, mono_now_ns());
                /* With two ways, the later copy of every packet is one too
                 * many, and is too late if the other came long before. */
                if (r == JOIN_COPY && !two) dropped++;
                if (r == JOIN_DROPPED) {
                    if (two) late_copies++;
                    else dropped++;
                }
                if (r == JOIN_RESTARTED) {
                    if (rate_ok)
                        fprintf(stderr, "ravenna-rx: the stream's timestamps "
                                        "jumped; restarting\n");
                    restart = 1;
                    rx_clock_stream_jumped(&clock);
                    wire_count = 0;
                    if (follow) {          /* it may have another rate now */
                        rate_ok = 0;
                        replies0 = from.replies;
                        memset(finds, 0, sizeof(*finds) * (size_t)streams);
                    }
                }
            }
        }
        if (from.host && follow) {
            if (from.rate_hz != rate_hz || (!pcm && want_dsd != refused_dsd)) open_rate = from.rate_hz;
            else if (pcm && from.replies != replies0) rate_ok = 1;
        }
        if (open_rate) continue;
        if (from.host && from.rate_hz != rate_hz) {
            fprintf(stderr, "ravenna-rx: %s now sends at %d Hz; stopping, start me again\n",
                    from.host, from.rate_hz);
            rc = EXIT_RATE_CHANGED;
            break;
        }

        if (rx_clock_ready(&clock) && (!said_clock || clock.changes != clock_changes)) {
            char d[192];
            rx_clock_describe(&clock, mono_now_ns(), d, sizeof(d));
            fprintf(stderr, "ravenna-rx: clock: %s%s\n", d,
                    clock.source == RX_CLOCK_ARRIVAL
                        ? "; the system's clock is not on the sender's PTP time"
                    : clock.source == RX_CLOCK_HOLD
                        ? ": it left its course further than a crystal can, as when the network holds PTP's packets" : "");
            /* A small difference is slewed; without a way to correct it,
             * only a fresh start puts it right. */
            if (said_clock && !correcting && !direct) restart = 1;
            said_clock = 1;
            wire_count = 0;
            clock_changes = clock.changes;
            sync_last_ns = 0;
        }
        if (mono_now_ns() - log_ns >= SYNC_LOG_NS) {
            log_ns = mono_now_ns();
            if (age_max_ns != INT64_MIN) {
                char d[192];
                rx_clock_describe(&clock, log_ns, d, sizeof(d));
                fprintf(stderr, "ravenna-rx: clock: %s; packets arrive %.1f to %.1f ms after their "
                                "timestamps, of %.1f ms allowed\n",
                        d, (double)age_min_ns * 1e-6, (double)age_max_ns * 1e-6, link_offset_ms);
                char how[64] = "";
                if (mended_frames != mended_logged)
                    snprintf(how, sizeof(how), ", %.1f ms of it bridged",
                             (double)(mended_frames - mended_logged) * 1e3 / rate_hz);
                mended_logged = mended_frames;
                if (lost_frames != lost_logged)
                    fprintf(stderr, "ravenna-rx: %.1f ms of audio missing since the last report%s%s\n",
                            (double)(lost_frames - lost_logged) * 1e3 / rate_hz, how,
                            age_max_ns > link_ns * 3 / 4 ? "; a larger --link-offset-ms, on every "
                                                           "receiver, would help" : "");
                lost_logged = lost_frames;
            }
            if (two && (cp.lost[0] != way_lost_logged[0] || cp.lost[1] != way_lost_logged[1])) {
                fprintf(stderr, "ravenna-rx: packets lost since the last report: %llu on the first way, %llu "
                                "among the copies\n",
                        (unsigned long long)(cp.lost[0] - way_lost_logged[0]),
                        (unsigned long long)(cp.lost[1] - way_lost_logged[1]));
                way_lost_logged[0] = cp.lost[0];
                way_lost_logged[1] = cp.lost[1];
            }
            age_min_ns = INT64_MAX;
            age_max_ns = INT64_MIN;
        }

        /* Not in the first moment, when one way has simply been first. */
        if (two && looked_ns - two_ns >= COPIES_QUIET_NS) {
            const int up = copies_up(&cp, looked_ns);
            if (up != ways && up != 0) {
                if (ways != 0 || up != 3)
                    fprintf(stderr, "ravenna-rx: %s\n",
                            up == 3 ? "the streams and their copies are both arriving again"
                            : up == 1 ? "the copies of the streams have stopped arriving; nothing covers a loss now"
                            : ways == 0 ? "only the copies are arriving, not the streams themselves; nothing "
                                          "covers a loss now"
                                        : "the streams have stopped arriving; playing their copies, and nothing "
                                          "covers a loss now");
                ways = up;
            }
        }

        uint32_t ts;
        uint64_t present;
        const size_t frames = join_pop(join, looked_ns, block, BLOCK_FRAMES,
                                       &ts, &present);
        if (frames == 0 || !rate_ok) continue;
        if (!rx_clock_ready(&clock)) continue;    /* a moment at the start */
        /* Every block goes through, so that it knows what came before a gap. */
        const size_t mended = mend && !mute ? conceal_run(mend, block, frames, present) : 0;
        if (present != all) {
            lost_frames += frames;
            mended_frames += mended;
            if (dop_now && present) join_fill_dop(block, frames, streams, present);
        }
        if (undecided && alone_now(&from) != -2) {
            open_rate = rate_hz;
            continue;
        }
        if (auto_dsd && dop_now && path.dsd) {
            /* It makes the DSD anew for receivers that are gone, or that the
             * first moments only seemed to show: bit for bit from the next silence. */
            quiet = !present || is_quiet(&path, block, frames) ? quiet + frames : 0;
            alone_frames = alone_now(&from) == 1 ? alone_frames + frames : 0;
            if ((double)alone_frames > ALONE_S * rate_hz && (double)quiet > ALONE_QUIET_S * rate_hz) {
                fprintf(stderr, "ravenna-rx: no other receiver plays this card any more\n");
                open_rate = rate_hz;
                continue;
            }
        }
        const int says = one_dac || auto_dsd ? stated_dsd(&from, rate_hz) : -1;
        int left_out = 0;
        if (says >= 0) {
            /* The sender says what it is: nothing is told from the samples. */
            const int is = says && dop_rate(rate_hz);
            if (is != open_dsd) {
                want_dsd = is;
                open_rate = rate_hz;
                continue;
            }
            /* Samples that are not what it says are of before or after a
             * change that it has not said yet: silence is better than DSD
             * played as PCM, or PCM as DSD. */
            const enum dop_content c = present ? dop_look(block, frames, channels) : DOP_UNKNOWN;
            if ((c == DOP_DSD) != is && c != DOP_UNKNOWN) {
                /* Silence takes their place, frame for frame: left out
                 * altogether, what follows them would be played early. */
                if (!unlike) fprintf(stderr, "ravenna-rx: samples that are not what the sender says the stream is; left out\n");
                unlike += frames;
                left_out = 1;
            } else {
                unlike = 0;
            }
        } else if (one_dac || auto_dsd) {
            /* It says nothing, or nothing any more, as when its lines to
             * everyone are lost: the samples tell, from what is open now. */
            const enum dop_content c = present ? dop_look(block, frames, channels) : DOP_UNKNOWN;
            pcm_frames = c == DOP_PCM && path.dsd_out ? pcm_frames + frames
                       : c == DOP_UNKNOWN ? pcm_frames : 0;
            if (present && frames >= DOP_LOOK_FRAMES)
                zero_frames = c == DOP_UNKNOWN && (path.dsd_out || mute) ? zero_frames + frames : 0;
            if ((c == DOP_DSD && !path.dsd_out && !mute) || (c == DOP_PCM && mute) ||
                (double)pcm_frames > ONE_PCM_S * rate_hz ||
                (double)zero_frames > ONE_ZERO_S * rate_hz) {
                want_dsd = c == DOP_DSD;
                open_rate = rate_hz;
                continue;
            }
        }
        if (streams > 1 && join_active(join) != seen &&
            mono_now_ns() - seen_log_ns >= STREAM_LOG_NS) {
            seen = join_active(join);
            seen_log_ns = mono_now_ns();
            for (int i = 0; i < streams; i++) {
                char a[INET_ADDRSTRLEN];
                if (!(seen >> i & 1))
                    fprintf(stderr, "ravenna-rx: channel %d (%s) is not "
                                    "arriving; playing silence there\n",
                            i + 1, inet_ntop(AF_INET, &sk.group[i], a, sizeof(a)));
            }
            if (seen == all)
                fprintf(stderr, "ravenna-rx: all channels are arriving\n");
        }

        if (primed && !aligned && !restart) {
            /* Started without a usable PTP time. Look again now and then;
             * once the clock makes sense, restart in phase. */
            const uint64_t now_ns = play_now_ns(&clock);
            if (now_ns - realign_ns >= REALIGN_RETRY_NS) {
                realign_ns = now_ns;
                const int64_t age_ns = (int64_t)now_ns -
                    (int64_t)rtp_ts_to_tai_ns(ts, rate_hz, now_ns);
                if (age_ns >= 0 && age_ns < link_ns) {
                    fprintf(stderr, "ravenna-rx: the time is now usable; "
                                    "restarting in phase\n");
                    restart = 1;
                }
            }
        }

        if (restart) {
            if (mend) conceal_reset(mend);
            dac_drop(pcm);
            dac_prepare(pcm);
            primed = 0;
            start_ns = 0;
            path_reset(&path);
            sync_servo_restart(&servo);
            dac_pos_restart(&pos);
            jump = fix = 0;
            restarts++;
            restart = 0;
            health.has_err = 0;
        }

        if (!primed) {
            /* After a dropout the first audio may be overdue already. Skip
             * ahead to some that can still start in phase. */
            const uint64_t now_ns = play_now_ns(&clock), mono = mono_now_ns();
            const int64_t lead_ns = (int64_t)rtp_ts_to_tai_ns(ts, rate_hz, now_ns) + link_ns
                                  - (int64_t)now_ns;
            if (!skip_ns) skip_ns = mono;
            if (lead_ns < START_MARGIN_NS && lead_ns > -START_LEAD_MAX_NS
                && mono - skip_ns < START_SKIP_NS) {
                skipped += frames;
                continue;
            }
            skip_ns = 0;
        }

        size_t skip = 0;
        if (primed && jump > 0) {
            skip = jump < (int64_t)frames ? (size_t)jump : frames;
            jump -= (int64_t)skip;
            if (skip == frames) continue;
        }

        /* Where it is silent nobody hears what is left out or put in. */
        int64_t add = 0;
        if (direct && primed && aligned && !start_ns) {
            const int silent = (!present && !mended) || mute || left_out || is_quiet(&path, block, frames);
            const int fixing = fix != 0;
            quiet = silent ? quiet + frames : 0;
            if (auto_dsd && (double)quiet > ONE_QUIET_S * rate_hz &&
                ((from.host && from.others == 1) || announce_others() == 1)) {
                /* Another receiver has come to this card: from the next sound on, in step with it. */
                fprintf(stderr, "ravenna-rx: another receiver plays this card now\n");
                open_rate = rate_hz;
                continue;
            }
            if (!silent) {
                fix = 0;
            } else if (!fix && servo.valid && mono_now_ns() >= fix_ns &&
                       (double)quiet > ONE_QUIET_S * rate_hz && fabs(servo.mean_err_s) > ONE_FIX_S) {
                fix = 2 * llround(servo.mean_err_s * rate_hz / 2.0);
                fprintf(stderr, "ravenna-rx: silence: the DAC was %.2f ms %s; putting it right\n",
                        fabs(servo.mean_err_s) * 1e3, fix > 0 ? "behind" : "ahead");
            }
            if (fix > 0) {
                skip = fix < (int64_t)frames ? (size_t)fix : frames;
                fix -= (int64_t)skip;
            } else if (fix < 0) {
                add = -fix < (int64_t)frames ? -fix : (int64_t)frames;
                fix += add;
            }
            if (!fix && (fixing || skip || add)) {
                /* Done, or the music goes on: measure anew. */
                sync_servo_restart(&servo);
                servo.valid = 0;
                sync_last_ns = 0;
                fix_ns = mono_now_ns() + ONE_WAIT_NS;
            }
            if (skip == frames) continue;
        }

        /* Where the first frame of this write sits on the input timeline,
         * relative to this block's first sample: the resampler's group
         * delay, or zero without it. */
        const double first_off = path_offset(&path);

        if (start_ns && (double)dac_avail(pcm) * path.per < (double)frames + 8.0) {
            /* No room left to queue more before the start. */
            start_playout(pcm, &clock, start_ns);
            start_ns = 0;
        }

        long w = 0;
        if (primed && jump < 0) {
            w = play(&path, NULL, (size_t)-jump);
            jump = 0;
        }
        if (w >= 0 && add) w = play(&path, NULL, (size_t)add);
        if (w >= 0) w = play(&path, (present || mended) && !mute && !left_out ? block + skip * row : NULL, frames - skip);
        if (w < 0) {
            if (w == -EPIPE) {
                underruns++;
                if (ran_out_ns) {
                    ran_out_again++;
                } else {
                    char why[160] = "";
                    if (age_max_ns != INT64_MIN)
                        snprintf(why, sizeof(why), "; packets were arriving up to %.1f ms after their timestamps, "
                                 "of %.1f ms allowed%s", (double)age_max_ns * 1e-6, link_offset_ms,
                                 age_max_ns > link_ns * 3 / 4 ? ": a larger --link-offset-ms would help" : "");
                    fprintf(stderr, "ravenna-rx: the DAC ran out of audio (an underrun)%s\n", why);
                    ran_out_ns = mono_now_ns();
                    ran_out_skipped = skipped;
                    ran_out_again = 0;
                }
                dac_prepare(pcm);
            } else if (dac_recover(pcm, w) < 0) {
                break;
            }
            primed = 0;
            start_ns = 0;
            path_reset(&path);
            sync_servo_restart(&servo);
            dac_pos_restart(&pos);
            jump = fix = 0;
            continue;
        }

        next_ts = ts + (uint32_t)frames;
        wrote_ns = mono_now_ns();
        held = 0;

        if (!primed && w > 0) {
            /* Hold the first audio in the prepared buffer until the instant
             * its first frame is due. */
            const uint64_t now_ns = play_now_ns(&clock);
            const int64_t target_ns =
                (int64_t)rtp_ts_to_tai_ns(ts, rate_hz, now_ns) + link_ns +
                (int64_t)(first_off * 1.0e9 / (double)rate_hz);
            const int64_t lead_ns = target_ns - (int64_t)now_ns;
            if (lead_ns > 0 && lead_ns <= START_LEAD_MAX_NS) {
                start_ns = target_ns;
                aligned = 1;
            } else {
                aligned = 0;
                realign_ns = now_ns;
                fprintf(stderr,
                        "ravenna-rx: playout instant is %.3f ms away; "
                        "starting now, NOT in phase.\n"
                        "  Slightly negative: raise --link-offset-ms.%s "
                        "Will retry.\n",
                        lead_ns / 1.0e6, clock.source == RX_CLOCK_PTP
                            ? " Otherwise CLOCK_TAI is not on the sender's PTP "
                              "clock (check ptp4l and phc2sys)." : "");
                start_playout(pcm, &clock, 0);
            }
            if (ran_out_ns) {
                char more[64] = "";
                if (ran_out_again) snprintf(more, sizeof(more), "; it ran out %u more time%s meanwhile",
                                            ran_out_again, ran_out_again == 1 ? "" : "s");
                fprintf(stderr, "ravenna-rx: playing again, %.0f ms after the DAC ran out; %.1f ms of audio were "
                                "left out to start in phase%s\n",
                        (double)(mono_now_ns() - ran_out_ns + (uint64_t)(aligned && lead_ns > 0 ? lead_ns : 0)) * 1e-6,
                        (double)(skipped - ran_out_skipped) * 1e3 / rate_hz, more);
                ran_out_ns = 0;
            }
            primed = 1;
            sync_last_ns = 0;
            settling = correcting && aligned;
            steps = steady = jumps = settle_n = 0;
            settle_sum = 0.0;
            settle_ns = 0;
        }
    }

    if (from.host) {
        from.req.bye = 1;
        ask(&from, &sk, mono_now_ns());
    }
    fprintf(stderr,
            "ravenna-rx: stopping; packets=%llu dropped=%llu "
            "lost_frames=%llu skipped=%llu underruns=%llu restarts=%llu trim=%+.2f ppm bridged_frames=%llu\n",
            (unsigned long long)rx, (unsigned long long)dropped,
            (unsigned long long)lost_frames, (unsigned long long)skipped,
            (unsigned long long)underruns,
            (unsigned long long)restarts, servo.offset * 1e6, (unsigned long long)mended_frames);
    if (two)
        fprintf(stderr, "ravenna-rx: two ways; first=%llu lost=%llu copies=%llu lost=%llu late=%llu not_copies=%llu\n",
                (unsigned long long)cp.packets[0], (unsigned long long)cp.lost[0],
                (unsigned long long)cp.packets[1], (unsigned long long)cp.lost[1],
                (unsigned long long)late_copies, (unsigned long long)cp.strangers);

    if (pcm) {
        /* What opens it next may be PCM: another sender's stream, or the sound that tells which box this is. */
        leave_dop(&path, rate_hz, NULL, &sk);
        dac_drop(pcm);
        dac_close(pcm);
    }
    announce_stop();
    close(sk.fd);
    free(finds);
    free(wire_last);
    join_destroy(join);
    conceal_destroy(mend);
    free(block);
    asrc_destroy(asrc_kept);
    dsd_sync_destroy(dsd_kept);
    if (imx_pll_s) {
        if (imxpll_restore(&pll) < 0)
            fprintf(stderr, "ravenna-rx: %s: %s; left off its nominal rate\n", clk_name, pll.err);
    } else if (sync_clock) {
        /* Leave the part as it was found, so that runs do not accumulate. */
        si5345_restore(&clk);
        si5345_i2c_close(&clk_io);
    }
    if (sound && !g_stop) identify_now();
    if (again || ask_it) {
        /* As if started again: everything is as it was found, and the room is looked for anew;
         * with --asking or, from there, without it. */
        char **to = calloc((size_t)argc + 2, sizeof(*to));
        int n = 0;
        for (int i = 0; to && i < argc; i++)
            if (strcmp(argv[i], "--asking") != 0) to[n++] = argv[i];
        if (to && ask_it) to[n++] = "--asking";
        leave_behind();
        execvp(argv[0], to ? to : argv);
        perror("ravenna-rx: could not start again");
        return EXIT_RATE_CHANGED;
    }
    return rc;
}
