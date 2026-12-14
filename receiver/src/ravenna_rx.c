/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-rx — Ravenna / AES67 receiver that keeps playout on the PTP
 * timeline.
 *
 * One instance per DAC. It joins one RTP multicast group (L24 PCM), starts
 * playout at the PTP instant given by the stream's RTP timestamps plus a
 * link offset, and then holds that phase for as long as the stream plays:
 *
 *   measure   each packet: when will the next sample reach the DAC, against
 *             when its timestamp says it should
 *   filter    sync_servo.c: averaged readings through a PI loop
 *   correct   asrc.c: band-limited interpolation, trimming the rate by the
 *             few ppm the DAC's crystal is off
 *
 * With --sync none the samples are passed through untouched, for a DAC
 * whose clock is itself steered from PTP.
 *
 * Needs CLOCK_TAI disciplined to the stream's grandmaster (ptp4l + phc2sys).
 * See docs/receiver.md. */

#include "asrc.h"
#include "rtp.h"
#include "sync_servo.h"

#include <alsa/asoundlib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RX_BUF_BYTES          4096
#define MAX_CHANNELS          64
#define DEFAULT_PORT          5004
#define DEFAULT_RATE_HZ       48000
#define DEFAULT_CHANNELS      1
#define DEFAULT_LINK_OFFSET_MS 5.0
#define DEFAULT_LATENCY_US    10000

#define SYNC_MAX_PPM          1000.0
#define SYNC_UPDATE_NS        100000000ull    /* servo step: 100 ms */
#define SYNC_LOG_NS           10000000000ull
#define SYNC_REPRIME_S        0.020           /* beyond this: restart playout */
#define SYNC_CHUNK_FRAMES     64
#define START_LEAD_MAX_NS     1500000000ll
#define REALIGN_RETRY_NS      5000000000ull

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint64_t tai_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_TAI, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --iface IF --dac PCM --group ADDR [options]\n"
        "  --iface IF           network interface carrying the stream\n"
        "  --dac PCM            ALSA playback device, e.g. hw:CARD=DAC,DEV=0\n"
        "  --group ADDR         IPv4 multicast group of the stream; a unicast\n"
        "                       stream needs no --group\n"
        "  --port N             UDP port (default %d)\n"
        "  --channels N         channels in the stream, 1..%d (default %d)\n"
        "  --rate HZ            sample rate (default %d)\n"
        "  --link-offset-ms N   playout delay after the RTP timestamp,\n"
        "                       0.25..1000 (default %.1f). Same on every\n"
        "                       receiver that should be in phase\n"
        "  --sync MODE          resample (default): hold phase by trimming the\n"
        "                       rate with a band-limited interpolator, for DACs\n"
        "                       on their own crystal.\n"
        "                       none: leave samples untouched, for DACs whose\n"
        "                       clock is PTP-steered\n"
        "  --latency-us N       ALSA buffer length (default %d). Must be at\n"
        "                       least the link offset\n"
        "  --rt-prio N          run SCHED_FIFO at priority N, 1..99 (default off)\n"
        "  --help\n",
        prog, DEFAULT_PORT, MAX_CHANNELS, DEFAULT_CHANNELS, DEFAULT_RATE_HZ,
        DEFAULT_LINK_OFFSET_MS, DEFAULT_LATENCY_US);
}

/* Write frames, retrying short writes. Returns frames written or a negative
 * ALSA error. */
static snd_pcm_sframes_t write_all(snd_pcm_t *pcm, const uint8_t *p,
                                   size_t frames, size_t row)
{
    snd_pcm_sframes_t total = 0;
    for (size_t off = 0; off < frames; ) {
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, p + off * row,
                                             (snd_pcm_uframes_t)(frames - off));
        if (w < 0) return w;
        if (w == 0) break;
        off += (size_t)w;
        total += w;
    }
    return total;
}

/* Send `frames` of S24_3LE (NULL = silence) to the DAC, through the
 * resampler when one is given. Returns frames written to ALSA or a negative
 * ALSA error. */
static snd_pcm_sframes_t play(snd_pcm_t *pcm, struct asrc *a,
                              const uint8_t *in, size_t frames, int channels)
{
    static const uint8_t zeros[SYNC_CHUNK_FRAMES * MAX_CHANNELS * 3];
    uint8_t out[(SYNC_CHUNK_FRAMES + 4) * MAX_CHANNELS * 3];
    const size_t row = (size_t)channels * 3;
    snd_pcm_sframes_t total = 0;

    for (size_t done = 0; done < frames; ) {
        size_t n = frames - done;
        if (n > SYNC_CHUNK_FRAMES) n = SYNC_CHUNK_FRAMES;
        const uint8_t *src = in ? in + done * row : zeros;
        snd_pcm_sframes_t w;
        if (a) {
            const size_t m = asrc_process_s24_3le(a, in ? src : NULL, n, out,
                                                  SYNC_CHUNK_FRAMES + 4);
            w = write_all(pcm, out, m, row);
        } else {
            w = write_all(pcm, src, n, row);
        }
        if (w < 0) return w;
        total += w;
        done += n;
    }
    return total;
}

int main(int argc, char **argv)
{
    const char *iface = NULL, *dac = NULL, *group_s = NULL;
    int port = DEFAULT_PORT;
    int channels = DEFAULT_CHANNELS;
    int rate_hz = DEFAULT_RATE_HZ;
    int latency_us = DEFAULT_LATENCY_US;
    int rt_prio = 0;
    int sync_resample = 1;
    double link_offset_ms = DEFAULT_LINK_OFFSET_MS;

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
        case 'r': rate_hz = atoi(optarg); break;
        case 1001: link_offset_ms = atof(optarg); break;
        case 1002:
            if (strcmp(optarg, "resample") == 0) {
                sync_resample = 1;
            } else if (strcmp(optarg, "none") == 0) {
                sync_resample = 0;
            } else {
                fprintf(stderr, "ravenna-rx: --sync must be resample or none\n");
                return 2;
            }
            break;
        case 1003: latency_us = atoi(optarg); break;
        case 1004: rt_prio = atoi(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }
    if (!iface || !dac) {
        usage(argv[0]);
        return 2;
    }
    if (channels < 1 || channels > MAX_CHANNELS) {
        fprintf(stderr, "ravenna-rx: --channels must be 1..%d\n", MAX_CHANNELS);
        return 2;
    }
    if (rate_hz < 8000 || rate_hz > 384000) {
        fprintf(stderr, "ravenna-rx: --rate must be 8000..384000\n");
        return 2;
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "ravenna-rx: --port must be 1..65535\n");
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
    if (link_offset_ms * 1000.0 > (double)latency_us) {
        fprintf(stderr,
                "ravenna-rx: --link-offset-ms %.1f needs more queued audio "
                "than --latency-us %d holds; raise --latency-us\n",
                link_offset_ms, latency_us);
        return 2;
    }

    /* Socket: bind the port, join the group on the named interface. */
    const unsigned ifindex = if_nametoindex(iface);
    if (ifindex == 0) {
        fprintf(stderr, "ravenna-rx: no such interface: %s\n", iface);
        return 1;
    }
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("socket");
        return 1;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (group_s) {
        struct ip_mreqn mreq;
        memset(&mreq, 0, sizeof(mreq));
        if (inet_pton(AF_INET, group_s, &mreq.imr_multiaddr) != 1 ||
            !IN_MULTICAST(ntohl(mreq.imr_multiaddr.s_addr))) {
            fprintf(stderr, "ravenna-rx: --group must be an IPv4 multicast "
                            "address\n");
            return 2;
        }
        mreq.imr_ifindex = (int)ifindex;
        if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                       sizeof(mreq)) < 0) {
            perror("setsockopt(IP_ADD_MEMBERSHIP)");
            return 1;
        }
    }

    /* ALSA: S24_3LE at the stream's rate; ALSA's own resampler stays off. */
    snd_pcm_t *pcm = NULL;
    int err = snd_pcm_open(&pcm, dac, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        fprintf(stderr, "ravenna-rx: snd_pcm_open(%s): %s\n", dac,
                snd_strerror(err));
        return 1;
    }
    err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S24_3LE,
                             SND_PCM_ACCESS_RW_INTERLEAVED,
                             (unsigned)channels, (unsigned)rate_hz,
                             0, (unsigned)latency_us);
    if (err < 0) {
        fprintf(stderr,
                "ravenna-rx: %s does not accept %d ch S24_3LE at %d Hz: %s\n"
                "  (see hardware/tier1-pi/asound.conf for a DAC that only "
                "takes stereo or 32-bit)\n",
                dac, channels, rate_hz, snd_strerror(err));
        return 1;
    }
    /* Playout is started by us at the presentation instant, not by ALSA
     * when the buffer fills. */
    {
        snd_pcm_uframes_t buf_sz = 0, per_sz = 0;
        snd_pcm_sw_params_t *sw;
        snd_pcm_sw_params_alloca(&sw);
        if (snd_pcm_get_params(pcm, &buf_sz, &per_sz) != 0 ||
            snd_pcm_sw_params_current(pcm, sw) != 0 ||
            snd_pcm_sw_params_set_start_threshold(pcm, sw, buf_sz + 1) != 0 ||
            snd_pcm_sw_params(pcm, sw) != 0) {
            fprintf(stderr, "ravenna-rx: could not disable ALSA autostart\n");
            return 1;
        }
    }

    if (rt_prio > 0) {
        struct sched_param sp = { .sched_priority = rt_prio };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
            perror("ravenna-rx: sched_setscheduler (continuing)");
        if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
            perror("ravenna-rx: mlockall (continuing)");
    }

    struct asrc *asrc = NULL;
    if (sync_resample) {
        asrc = asrc_create(channels);
        if (!asrc) {
            fprintf(stderr, "ravenna-rx: resampler alloc failed\n");
            return 1;
        }
    }
    struct sync_servo servo;
    sync_servo_init(&servo, SYNC_MAX_PPM);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    fprintf(stderr,
            "ravenna-rx: iface=%s group=%s port=%d dac=%s ch=%d rate=%d "
            "link_offset_ms=%.2f latency_us=%d sync=%s\n",
            iface, group_s ? group_s : "(unicast)", port, dac, channels,
            rate_hz, link_offset_ms, latency_us,
            sync_resample ? "resample" : "none");

    const size_t row = (size_t)channels * 3;
    const int64_t link_ns = (int64_t)(link_offset_ms * 1.0e6);
    uint8_t buf[RX_BUF_BYTES];

    int primed = 0;            /* playout started for this run of the stream */
    int aligned = 0;           /* ...and started at its presentation instant */
    int have_ts = 0;
    uint32_t next_ts = 0;      /* RTP timestamp expected on the next packet */
    uint32_t cur_ssrc = 0;
    uint64_t sync_last_ns = 0, sync_log_ns = 0, realign_ns = 0;
    uint64_t rx = 0, dropped = 0, lost_frames = 0, underruns = 0, restarts = 0;

    while (!g_stop) {
        struct pollfd pfd = { .fd = sock, .events = POLLIN };
        int pr = poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (pr == 0) continue;

        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            perror("recv");
            break;
        }
        if ((size_t)n <= RTP_HDR_LEN) {
            dropped++;
            continue;
        }
        uint8_t pt;
        uint16_t seq;
        uint32_t ts, ssrc;
        if (rtp_hdr_parse((const struct rtp_hdr *)buf, &pt, &seq, &ts,
                          &ssrc) < 0) {
            dropped++;
            continue;
        }
        (void)pt;
        (void)seq;
        const size_t payload_bytes = (size_t)n - RTP_HDR_LEN;
        if (payload_bytes % row != 0) {
            dropped++;
            continue;
        }
        const size_t frames = payload_bytes / row;
        uint8_t *payload = buf + RTP_HDR_LEN;
        rtp_swap24_inplace(payload, frames * (size_t)channels);

        int restart = 0;
        if (have_ts && ssrc != cur_ssrc) {
            fprintf(stderr, "ravenna-rx: new sender (SSRC changed)\n");
            restart = 1;
        }
        cur_ssrc = ssrc;

        /* The timestamp, not the sequence number, says where this packet
         * sits on the timeline. A positive step is lost audio and is played
         * as silence so that later samples keep their place; a negative
         * step is a duplicate or a reordered packet. */
        if (have_ts && !restart) {
            const int32_t step = (int32_t)(ts - next_ts);
            if (step < 0) {
                dropped++;
                continue;
            }
            if (step > 0) {
                lost_frames += (uint64_t)step;
                if (step > rate_hz / 4) {
                    restart = 1;
                } else if (primed) {
                    /* An ALSA error here resurfaces on the write below. */
                    (void)play(pcm, asrc, NULL, (size_t)step, channels);
                }
            }
        }
        have_ts = 1;
        next_ts = ts + (uint32_t)frames;

        /* One phase reading per packet: when the next sample handed to ALSA
         * will reach the DAC (now + queued frames) against when its
         * timestamp says it should (sampling instant + link offset). A late
         * packet finds the queue shorter by the same amount, so arrival
         * jitter cancels. */
        if (primed && aligned && !restart) {
            snd_pcm_sframes_t dly = 0;
            if (snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING &&
                snd_pcm_delay(pcm, &dly) == 0 && dly >= 0) {
                const uint64_t now_ns = tai_now_ns();
                const uint64_t ts_ns = rtp_ts_to_tai_ns(ts, rate_hz, now_ns);
                const double off = asrc ? asrc_next_out_offset(asrc) : 0.0;
                const double err_s =
                    (double)((int64_t)now_ns - (int64_t)ts_ns - link_ns) * 1e-9
                    + ((double)dly - off) / (double)rate_hz;
                sync_servo_add(&servo, err_s);

                if (sync_last_ns == 0 || now_ns < sync_last_ns ||
                    now_ns - sync_last_ns > 20 * SYNC_UPDATE_NS) {
                    /* First reading, or the clock stepped. */
                    sync_last_ns = now_ns;
                    sync_log_ns = now_ns;
                } else if (now_ns - sync_last_ns >= SYNC_UPDATE_NS) {
                    const double dt_s = (double)(now_ns - sync_last_ns) * 1e-9;
                    sync_last_ns = now_ns;
                    const double ratio = sync_servo_update(&servo, dt_s);
                    if (asrc) asrc_set_ratio(asrc, ratio);
                    if (fabs(servo.mean_err_s) > SYNC_REPRIME_S) {
                        fprintf(stderr,
                                "ravenna-rx: phase error %+.2f ms is too far "
                                "to slew; restarting on the timeline\n",
                                servo.mean_err_s * 1e3);
                        restart = 1;
                    } else if (now_ns - sync_log_ns >= SYNC_LOG_NS) {
                        sync_log_ns = now_ns;
                        if (asrc) {
                            fprintf(stderr,
                                    "ravenna-rx: sync err=%+.1f us "
                                    "trim=%+.2f ppm %s\n",
                                    servo.mean_err_s * 1e6,
                                    servo.offset * 1e6,
                                    servo.locked ? "locked" : "acquiring");
                        } else {
                            fprintf(stderr,
                                    "ravenna-rx: sync=none err=%+.1f us "
                                    "(uncorrected)\n",
                                    servo.mean_err_s * 1e6);
                        }
                    }
                }
            }
        } else if (primed && !aligned && !restart) {
            /* Started without a usable PTP time. Look again now and then;
             * once the clock makes sense, restart in phase. */
            const uint64_t now_ns = tai_now_ns();
            if (now_ns - realign_ns >= REALIGN_RETRY_NS) {
                realign_ns = now_ns;
                const int64_t age_ns = (int64_t)now_ns -
                    (int64_t)rtp_ts_to_tai_ns(ts, rate_hz, now_ns);
                if (age_ns >= 0 && age_ns < link_ns) {
                    fprintf(stderr, "ravenna-rx: PTP time now usable; "
                                    "restarting in phase\n");
                    restart = 1;
                }
            }
        }

        if (restart) {
            snd_pcm_drop(pcm);
            snd_pcm_prepare(pcm);
            primed = 0;
            if (asrc) asrc_reset(asrc);
            sync_servo_restart(&servo);
            restarts++;
        }

        /* Where the first frame of this write sits on the input timeline,
         * relative to this packet's first sample: the resampler's group
         * delay, or zero without it. */
        const double first_off = asrc ? asrc_next_out_offset(asrc) : 0.0;

        snd_pcm_sframes_t w = play(pcm, asrc, payload, frames, channels);
        if (w < 0) {
            if (w == -EPIPE) {
                underruns++;
                snd_pcm_prepare(pcm);
            } else {
                int r = snd_pcm_recover(pcm, (int)w, 1);
                if (r < 0) {
                    fprintf(stderr, "ravenna-rx: snd_pcm_recover: %s\n",
                            snd_strerror(r));
                    break;
                }
            }
            primed = 0;
            if (asrc) asrc_reset(asrc);
            sync_servo_restart(&servo);
            continue;
        }
        rx++;

        if (!primed && w > 0) {
            /* Hold the first audio in the prepared buffer and start the DAC
             * at the instant its first frame is due. */
            const uint64_t now_ns = tai_now_ns();
            const int64_t target_ns =
                (int64_t)rtp_ts_to_tai_ns(ts, rate_hz, now_ns) + link_ns +
                (int64_t)(first_off * 1.0e9 / (double)rate_hz);
            const int64_t lead_ns = target_ns - (int64_t)now_ns;
            if (lead_ns > 0 && lead_ns <= START_LEAD_MAX_NS) {
                struct timespec tgt = {
                    (time_t)(target_ns / 1000000000ll),
                    (long)(target_ns % 1000000000ll) };
                clock_nanosleep(CLOCK_TAI, TIMER_ABSTIME, &tgt, NULL);
                aligned = 1;
            } else {
                aligned = 0;
                realign_ns = now_ns;
                fprintf(stderr,
                        "ravenna-rx: playout instant is %.3f ms away; "
                        "starting now, NOT in phase.\n"
                        "  Slightly negative: raise --link-offset-ms. "
                        "Otherwise CLOCK_TAI is not on the sender's PTP "
                        "clock (check ptp4l and phc2sys). Will retry.\n",
                        lead_ns / 1.0e6);
            }
            int sr = snd_pcm_start(pcm);
            if (sr < 0)
                fprintf(stderr, "ravenna-rx: snd_pcm_start: %s\n",
                        snd_strerror(sr));
            primed = 1;
            sync_last_ns = 0;
        }
    }

    fprintf(stderr,
            "ravenna-rx: stopping; packets=%llu dropped=%llu "
            "lost_frames=%llu underruns=%llu restarts=%llu trim=%+.2f ppm\n",
            (unsigned long long)rx, (unsigned long long)dropped,
            (unsigned long long)lost_frames, (unsigned long long)underruns,
            (unsigned long long)restarts, servo.offset * 1e6);

    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    close(sock);
    asrc_destroy(asrc);
    return 0;
}
