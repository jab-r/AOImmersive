/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-tx: send WAV, W64 or FLAC files or a test tone from a Mac as mono
 * Ravenna / AES67 streams, one multicast group per speaker.
 *
 * RAVENNAKIT supplies the PTP follower and the RAVENNA session
 * announcements (Bonjour + RTSP + SDP). The audio packets are sent from
 * here, each at the PTP time in its own timestamp, with the sample values
 * untouched. Nothing is resampled: the PTP clock decides how fast the file
 * is read. */

#include "mix.hpp"
#include "player.hpp"
#include "ptp_track.h"
#include "rtp_out.h"
#include "speakers.hpp"

#include "ravennakit/core/log.hpp"
#include "ravennakit/core/net/interfaces/network_interface_config.hpp"
#include "ravennakit/ravenna/ravenna_node.hpp"

#include <arpa/inet.h>
#include <getopt.h>
#include <mach/mach_init.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <memory>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t NS = 1000000000ull;
constexpr uint64_t START_DELAY_NS = 50000000;   /* first packet after a (re)start */
constexpr int64_t LATE_NS = 1000000;            /* counted as late */
constexpr int64_t RESYNC_NS = 20000000;         /* too late to catch up: restart */
constexpr double PTP_LOST_S = 5.0;

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true); }

struct options {
    std::string iface;
    std::vector<std::string> paths;
    double tone_hz = 1000.0;
    double level_db = -20.0;
    std::string layout;
    std::string room;
    int rate_hz = 48000;
    std::string group = "239.69.1.10";
    int port = 5004;
    int payload_type = 98;
    int ttl = 15;
    int dscp = 34;
    int domain = 0;
    std::string name = "AOImmersive";
    bool announce = true;
    bool loop = false;
    bool loopback = false;
    double seconds = 0.0;
    double lead_in_s = 1.0;
};

void usage(FILE *f)
{
    fprintf(f,
        "usage: ravenna-tx --iface IF [options] FILE|FOLDER...\n"
        "       ravenna-tx --iface IF [options] --tone HZ\n"
        "Files are 16-bit or 24-bit WAV, W64 or FLAC. Several files, or a folder,\n"
        "play without gaps.\n"
        "\n"
        "  --iface IF         network interface, e.g. en0\n"
        "  --loop             repeat the files until stopped\n"
        "  --tone HZ          send a sine to every speaker\n"
        "  --level DB         tone level in dBFS (default -20)\n"
        "  --layout L         the speakers in the room: 9.1.6, 7.1.6, 7.1.4, 7.1, 5.1,\n"
        "                     quad, stereo or a channel count. Each speaker keeps its\n"
        "                     stream whatever is played; speakers the file does not\n"
        "                     have are silent. Default: just the file's own speakers,\n"
        "                     or 9.1.6 for a tone\n"
        "  --room FILE        a room file: the layout, and where to send the sound of\n"
        "                     speakers the room lacks (see rooms/example.conf).\n"
        "                     Without one, an album that does not fit is refused\n"
        "  --rate HZ          tone sample rate (default 48000)\n"
        "  --group ADDR       multicast group of the first channel; the rest follow\n"
        "                     (default 239.69.1.10)\n"
        "  --port N           UDP port (default 5004)\n"
        "  --payload-type N   RTP payload type (default 98)\n"
        "  --ttl N            multicast TTL; 0 keeps packets on this Mac (default 15)\n"
        "  --dscp N           DSCP of the audio packets (default 34)\n"
        "  --domain N         PTP domain (default 0)\n"
        "  --name PREFIX      stream name prefix (default AOImmersive)\n"
        "  --no-announce      do not announce the streams over Bonjour\n"
        "  --loopback         also deliver the streams to programs on this Mac\n"
        "  --lead-in S        silence sent first, so receivers are in sync before\n"
        "                     the audio starts (default 1)\n"
        "  --seconds S        stop after S seconds of audio\n"
        "\n"
        "A PTPv2 grandmaster must be running on the same network.\n");
}

[[noreturn]] void die(const std::string &msg)
{
    fprintf(stderr, "ravenna-tx: %s\n", msg.c_str());
    exit(1);
}

long parse_int(const char *opt, const char *s, long lo, long hi)
{
    char *end = nullptr;
    const long v = strtol(s, &end, 10);
    if (end == s || *end != 0 || v < lo || v > hi)
        die(std::string(opt) + " must be " + std::to_string(lo) + ".." + std::to_string(hi));
    return v;
}

double parse_double(const char *opt, const char *s, double lo, double hi)
{
    char *end = nullptr;
    const double v = strtod(s, &end);
    if (end == s || *end != 0 || !(v >= lo && v <= hi)) die(std::string(opt) + " is out of range");
    return v;
}

options parse_args(int argc, char **argv)
{
    static const option longopts[] = {
        {"iface", required_argument, nullptr, 'i'},
        {"loop", no_argument, nullptr, 'L'},
        {"tone", required_argument, nullptr, 't'},
        {"level", required_argument, nullptr, 'l'},
        {"layout", required_argument, nullptr, 'y'},
        {"room", required_argument, nullptr, 'R'},
        {"rate", required_argument, nullptr, 'r'},
        {"group", required_argument, nullptr, 'g'},
        {"port", required_argument, nullptr, 'p'},
        {"payload-type", required_argument, nullptr, 'P'},
        {"ttl", required_argument, nullptr, 'T'},
        {"dscp", required_argument, nullptr, 'q'},
        {"domain", required_argument, nullptr, 'd'},
        {"name", required_argument, nullptr, 'n'},
        {"no-announce", no_argument, nullptr, 'A'},
        {"loopback", no_argument, nullptr, 'b'},
        {"seconds", required_argument, nullptr, 's'},
        {"lead-in", required_argument, nullptr, 'I'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };
    options o;
    bool tone = false;
    int c;
    while ((c = getopt_long(argc, argv, "h", longopts, nullptr)) != -1) {
        switch (c) {
        case 'i': o.iface = optarg; break;
        case 'L': o.loop = true; break;
        case 't': o.tone_hz = parse_double("--tone", optarg, 1.0, 100000.0); tone = true; break;
        case 'l': o.level_db = parse_double("--level", optarg, -144.0, 0.0); break;
        case 'y': o.layout = optarg; break;
        case 'R': o.room = optarg; break;
        case 'r': o.rate_hz = (int)parse_int("--rate", optarg, 44100, 384000); break;
        case 'g': o.group = optarg; break;
        case 'p': o.port = (int)parse_int("--port", optarg, 1, 65535); break;
        case 'P': o.payload_type = (int)parse_int("--payload-type", optarg, 96, 127); break;
        case 'T': o.ttl = (int)parse_int("--ttl", optarg, 0, 255); break;
        case 'q': o.dscp = (int)parse_int("--dscp", optarg, 0, 63); break;
        case 'd': o.domain = (int)parse_int("--domain", optarg, 0, 127); break;
        case 'n': o.name = optarg; break;
        case 'A': o.announce = false; break;
        case 'b': o.loopback = true; break;
        case 's': o.seconds = parse_double("--seconds", optarg, 0.01, 1e7); break;
        case 'I': o.lead_in_s = parse_double("--lead-in", optarg, 0.0, 60.0); break;
        case 'h': usage(stdout); exit(0);
        default: usage(stderr); exit(2);
        }
    }
    o.paths.assign(argv + optind, argv + argc);
    if (o.iface.empty() || o.paths.empty() != tone) {
        usage(stderr);
        exit(2);
    }
    return o;
}

/* Frames in a 1 ms packet, or 0 if the rate is not supported. 44.1 kHz
 * rates use the packet size of the matching 48 kHz rate, as AES67 does. */
int packet_frames(int rate_hz)
{
    for (int m = 1; m <= 8; m *= 2)
        if (rate_hz == 48000 * m || rate_hz == 44100 * m) return 48 * m;
    return 0;
}

uint64_t host_now_ns()
{
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t;
        mach_timebase_info(&t);
        return t;
    }();
    return mach_absolute_time() * tb.numer / tb.denom;
}

void host_wait_until_ns(uint64_t ns)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    mach_wait_until(ns * tb.denom / tb.numer);
}

void make_thread_realtime(uint64_t period_ns)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    thread_time_constraint_policy_data_t p;
    p.period = (uint32_t)(period_ns * tb.denom / tb.numer);
    p.computation = p.period / 5;
    p.constraint = p.period / 2;
    p.preemptible = 1;
    if (thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS)
        fprintf(stderr, "ravenna-tx: could not get real-time priority\n");
}

/* PTP time of a sample count since the PTP epoch, and back. Split into
 * seconds and the rest, so the products stay inside 64 bits. */
uint64_t samples_to_ns(uint64_t n, uint64_t rate)
{
    return n / rate * NS + n % rate * NS / rate;
}

uint64_t ns_to_samples(uint64_t ns, uint64_t rate)
{
    return ns / NS * rate + ns % NS * rate / NS;
}

/* One packet for every room speaker: from the files, or a sine. */
class source {
public:
    source(const options &o, player *p, mixer *m, int file_channels)
        : p_(p), mix_(m), rows_((size_t)file_channels * 3 * RTP_OUT_MAX_FRAMES)
    {
        step_ = 2.0 * M_PI * o.tone_hz / o.rate_hz;
        amp_ = std::pow(10.0, o.level_db / 20.0) * 8388607.0;
    }

    bool ready() const { return !p_ || p_->ready(); }

    player::result fill(int channels, int frames, uint8_t (*out)[RTP_OUT_MAX_FRAMES * 3])
    {
        if (p_) {
            const player::result r = p_->read(rows_.data(), frames);
            uint8_t *to[RTP_OUT_MAX_CH];
            for (int ch = 0; ch < channels; ch++) {
                to[ch] = out[ch];
                if (r != player::OK) memset(out[ch], 0, (size_t)frames * 3);
            }
            if (r == player::OK) mix_->run(rows_.data(), frames, to);
            return r;
        }
        for (int i = 0; i < frames; i++) {
            const int32_t v = (int32_t)std::lrint(amp_ * std::sin(phase_));
            phase_ += step_;
            if (phase_ > 2.0 * M_PI) phase_ -= 2.0 * M_PI;
            for (int ch = 0; ch < channels; ch++) {
                out[ch][i * 3 + 0] = (uint8_t)(v >> 16);
                out[ch][i * 3 + 1] = (uint8_t)(v >> 8);
                out[ch][i * 3 + 2] = (uint8_t)v;
            }
        }
        return player::OK;
    }

private:
    player *p_;
    mixer *mix_;
    std::vector<uint8_t> rows_;
    double step_ = 0.0, amp_ = 0.0, phase_ = 0.0;
};

/* Takes a reading from RAVENNAKIT's clock whenever it has been corrected. */
class ptp_clock {
public:
    ptp_clock() { ptp_track_init(&track); }

    /* Returns true if the mapping jumped. */
    bool poll()
    {
        const auto &clock = sub.get_local_clock();
        if (!clock.is_calibrated() || clock.get_shift() == last_shift_) return false;
        last_shift_ = clock.get_shift();
        const uint64_t host = host_now_ns();
        last_reading_ns = host;
        return ptp_track_add(&track, host, clock.get_adjusted_time(host).to_nanoseconds()) != 0;
    }

    rav::ptp::Instance::Subscriber sub;
    ptp_track track;
    uint64_t last_reading_ns = 0;

private:
    double last_shift_ = 0.0;
};

void send_stream(const options &o, rtp_out &out, source &src, ptp_clock &clk)
{
    const auto rate = (uint64_t)o.rate_hz;
    const auto frames = (uint64_t)out.frames;
    const uint64_t max_packets = o.seconds > 0.0
        ? (uint64_t)std::ceil(o.seconds * o.rate_hz / (double)frames) : 0;
    uint64_t lead_in = (uint64_t)std::ceil(o.lead_in_s * o.rate_hz / (double)frames);
    static uint8_t payload[RTP_OUT_MAX_CH][RTP_OUT_MAX_FRAMES * 3];

    make_thread_realtime(samples_to_ns(frames, rate));

    printf("ravenna-tx: waiting for PTP (domain %d)\n", o.domain);
    fflush(stdout);
    uint64_t t_wait = host_now_ns();
    while (!g_stop.load() && !(clk.track.locked && src.ready())) {
        clk.poll();
        usleep(1000);
        if (host_now_ns() - t_wait > 15 * NS) {
            t_wait = host_now_ns();
            printf("ravenna-tx: still waiting: %s\n",
                   clk.track.locked ? "reading the first file" : clk.track.valid ? "PTP found, not steady yet" : "no PTP grandmaster heard");
            fflush(stdout);
        }
    }
    if (g_stop.load()) return;
    printf("ravenna-tx: PTP locked, Mac clock %+.2f ppm against it; sending\n",
           -clk.track.rate * 1e6);
    fflush(stdout);

    uint64_t n = 0;            /* sample count since the PTP epoch */
    bool restart = true;
    bool lost = false;
    uint64_t packets = 0, late = 0, restarts = 0, underruns = 0;
    int64_t worst_ns = 0;
    uint64_t t_log = host_now_ns();

    while (!g_stop.load() && (max_packets == 0 || packets < max_packets)) {
        if (clk.poll()) restart = true;
        if (restart) {
            const uint64_t ptp = ptp_track_to_ptp(&clk.track, host_now_ns()) + START_DELAY_NS;
            n = (ns_to_samples(ptp, rate) / frames + 1) * frames;
            restart = false;
            if (packets > 0) restarts++;   /* a jump before the audio does no harm */
        }
        const uint64_t due = ptp_track_to_host(&clk.track, samples_to_ns(n, rate));
        const int64_t behind = (int64_t)(host_now_ns() - due);
        if (behind > RESYNC_NS) {     /* the Mac slept or stalled */
            restart = true;
            continue;
        }
        const bool silent = lead_in > 0;
        if (silent) lead_in--;   /* payload is still all zeros */
        else {
            const player::result r = src.fill(out.channels, out.frames, payload);
            if (r == player::END) break;
            if (r == player::UNDERRUN) underruns++;   /* a packet of silence */
        }
        host_wait_until_ns(due);
        const int64_t lag = (int64_t)(host_now_ns() - due);
        if (lag > LATE_NS) late++;
        if (lag > worst_ns) worst_ns = lag;
        rtp_out_send(&out, (uint32_t)n, payload);
        n += frames;
        if (!silent) packets++;

        const uint64_t now = host_now_ns();
        const bool now_lost = (double)(now - clk.last_reading_ns) * 1e-9 > PTP_LOST_S;
        if (now_lost != lost) {
            lost = now_lost;
            printf("ravenna-tx: PTP %s\n",
                   lost ? "lost; continuing on the last known clock" : "is back");
            fflush(stdout);
        }
        if (now - t_log >= 10 * NS) {
            t_log = now;
            printf("ravenna-tx: packets=%llu late=%llu worst=%.2f ms restarts=%llu "
                   "underruns=%llu send_errors=%llu ptp err=%+.1f us rate=%+.2f ppm\n",
                   packets, late, (double)worst_ns * 1e-6, restarts, underruns, out.send_errors,
                   clk.track.last_err_ns * 1e-3, -clk.track.rate * 1e6);
            fflush(stdout);
            worst_ns = 0;
        }
    }
    printf("ravenna-tx: done: packets=%llu late=%llu restarts=%llu underruns=%llu send_errors=%llu%s%s\n",
           packets, late, restarts, underruns, out.send_errors,
           out.send_errors ? ", last: " : "", out.send_errors ? strerror(out.last_errno) : "");
}

}  // namespace

int main(int argc, char **argv)
{
    options o = parse_args(argc, argv);
    rav::set_log_level(getenv("RAV_LOG_LEVEL") ? getenv("RAV_LOG_LEVEL") : "ERROR");

    room_config cfg_room;
    if (!o.room.empty()) {
        std::string err;
        if (!room_load(o.room, cfg_room, err)) die(err);
        if (o.layout.empty()) o.layout = cfg_room.layout;
    }
    std::vector<track> tracks;
    std::vector<std::string> room, from;
    if (!o.paths.empty()) {
        std::string err;
        if (!find_tracks(o.paths, tracks, err)) die(err);
        o.rate_hz = tracks[0].info.rate_hz;
        from = mask_speakers(tracks[0].info.mask, tracks[0].info.channels);
    }
    if (!o.layout.empty()) {
        room = layout_speakers(o.layout);
        if (room.empty()) die("unknown layout " + o.layout);
    }
    mix_plan plan;
    if (!tracks.empty()) {
        const int n = tracks[0].info.channels;
        if (from.empty()) {
            /* The file does not name its speakers. */
            if (room.empty()) room = layout_speakers(std::to_string(n));
            if ((int)room.size() != n)
                die("the file has " + std::to_string(n) + " channels and does not say which "
                    "speakers they are; --layout must have the same number");
            from = room;
            printf("ravenna-tx: the file does not name its speakers; assuming the order below\n");
        } else if (room.empty()) {
            room = in_stream_order(from);
        } else if (o.layout.find_first_not_of("0123456789") == std::string::npos) {
            from = layout_speakers(std::to_string(n));    /* numbered streams: by position */
        }
        std::string err;
        if (!mix_make(cfg_room, from, room, plan, err))
            die(o.room.empty() ? "the album has speakers that layout " + o.layout
                    + " does not; use --room FILE to say where they should go (see rooms/example.conf)"
                    : err);
    } else if (room.empty()) {
        room = layout_speakers("9.1.6");
    }
    const int channels = (int)room.size();
    const int frames = packet_frames(o.rate_hz);
    if (frames == 0) die("unsupported sample rate " + std::to_string(o.rate_hz));
    if (tracks.empty() && o.tone_hz >= o.rate_hz / 2.0) die("--tone is above half the sample rate");

    rtp_out_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (inet_pton(AF_INET, o.group.c_str(), &cfg.first_group) != 1
        || !IN_MULTICAST(ntohl(cfg.first_group.s_addr))
        || !IN_MULTICAST(ntohl(cfg.first_group.s_addr) + (uint32_t)channels - 1u))
        die("--group must be a multicast address with room for every channel");

    const auto net = rav::parse_network_interface_config_from_string(o.iface);
    if (!net) die("unknown interface " + o.iface);
    const auto if_addr = net->get_interface_ipv4_address(rav::rank::primary);
    if (if_addr.is_unspecified()) die("interface " + o.iface + " has no IPv4 address");
    cfg.if_addr.s_addr = htonl(if_addr.to_uint());
    cfg.port = o.port;
    cfg.channels = channels;
    cfg.frames = frames;
    cfg.payload_type = o.payload_type;
    cfg.ttl = o.ttl;
    cfg.dscp = o.dscp;
    cfg.loopback = o.loopback;

    rtp_out out;
    if (rtp_out_open(&out, &cfg) != 0) die(std::string("RTP socket: ") + strerror(errno));

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    ptp_clock clk;
    {
        rav::RavennaNode node;
        node.set_network_interface_config(*net).wait();
        rav::ptp::Instance::Configuration ptp_cfg;
        ptp_cfg.domain_number = (uint8_t)o.domain;
        if (const auto r = node.set_ptp_instance_configuration(ptp_cfg).get(); !r)
            die("PTP: " + r.error());
        node.subscribe_to_ptp_instance(&clk.sub).wait();

        if (o.announce) {
            rav::RavennaNode::Configuration nc;
            nc.enable_dnssd_session_advertisement = true;
            node.set_configuration(nc).wait();
        }
        for (int i = 0; i < channels; i++) {
            char num[8];
            snprintf(num, sizeof(num), "%02d", i + 1);
            const std::string name = o.name + " " + num + " " + room[(size_t)i];
            const boost::asio::ip::address_v4 group(ntohl(cfg.first_group.s_addr) + (uint32_t)i);
            if (o.announce) {
                /* RAVENNAKIT announces the stream; it is never given audio,
                 * so it sends no packets of its own. */
                rav::RavennaSender::Configuration sc;
                sc.session_name = name;
                sc.audio_format.encoding = rav::AudioEncoding::pcm_s24;
                sc.audio_format.byte_order = rav::AudioFormat::ByteOrder::be;
                sc.audio_format.sample_rate = (uint32_t)o.rate_hz;
                sc.audio_format.num_channels = 1;
                sc.packet_time = rav::aes67::PacketTime::ms_1();
                sc.payload_type = (uint8_t)o.payload_type;
                sc.ttl = (uint8_t)o.ttl;
                sc.enabled = true;
                sc.destinations.push_back({rav::rank::primary, {group, (uint16_t)o.port}, true});
                if (const auto r = node.create_sender(sc).get(); !r) die(name + ": " + r.error());
            }
            printf("%-20s %s:%d", name.c_str(), group.to_string().c_str(), o.port);
            if (!plan.rows.empty()) {
                const auto &row = plan.rows[(size_t)i];
                printf(row.empty() ? "  silent" : "  file channel");
                for (size_t k = 0; k < row.size(); k++)
                    printf("%s %d", k ? " +" : "", row[k].channel + 1);
            }
            printf("\n");
        }
        printf("ravenna-tx: %d x mono L24 at %d Hz, %d samples per packet, from %s (%s)\n",
               channels, o.rate_hz, frames, o.iface.c_str(), if_addr.to_string().c_str());

        const int file_channels = tracks.empty() ? 0 : tracks[0].info.channels;
        std::unique_ptr<player> play;
        if (!tracks.empty()) play = std::make_unique<player>(tracks, o.loop);
        for (const auto &n : plan.notes) printf("ravenna-tx: %s\n", n.c_str());
        if (plan.level_db != 0.0)
            printf("ravenna-tx: every speaker %+.1f dB to make room for the mix\n", plan.level_db);
        mixer mix(plan.rows, file_channels);
        source src(o, play.get(), &mix, file_channels);
        std::thread sender([&] { send_stream(o, out, src, clk); });
        sender.join();
        if (mix.clipped())
            printf("ravenna-tx: %llu samples clipped; raise headroom in the room file\n", mix.clipped());

        node.unsubscribe_from_ptp_instance(&clk.sub).wait();
    }
    rtp_out_close(&out);
    return 0;
}
