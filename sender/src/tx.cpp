/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-tx: send WAV, W64, AIFF, FLAC or M4A files or a test tone as mono
 * Ravenna / AES67 streams, one multicast group per speaker.
 *
 * Each packet is sent at the PTP time in its own timestamp, with the sample
 * values untouched unless the room lacks a speaker of the file, whose sound is
 * then folded into others, or a room file asks for a correction.
 * Nothing is resampled: the PTP clock decides how fast the file is read, and
 * when the next file has another rate, the streams pause and change to it.
 * Instead of files it can send what other programs play (live.hpp). */

#include "tx.hpp"

#include "arriving.h"
#include "binaural.hpp"
#include "correct.hpp"
#include "host_time.h"
#include "dop.hpp"
#include "dsd_wire.h"
#include "live.hpp"
#include "play_queue.hpp"
#include "mix.hpp"
#include "player.hpp"
#include "rtp.h"
#include "rtp_out.h"
#include "speakers.hpp"
#include "unicast_server.hpp"

#include <arpa/inet.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

void tx_die(const std::string &msg)
{
    fprintf(stderr, "ravenna-tx: %s\n", msg.c_str());
    exit(1);
}

long tx_parse_int(const char *opt, const char *s, long lo, long hi)
{
    char *end = nullptr;
    const long v = strtol(s, &end, 10);
    if (end == s || *end != 0 || v < lo || v > hi)
        tx_die(std::string(opt) + " must be " + std::to_string(lo) + ".." + std::to_string(hi));
    return v;
}

namespace {

constexpr uint64_t NS = 1000000000ull;
constexpr uint64_t START_DELAY_NS = 50000000;   /* first packet after a (re)start */
constexpr int64_t LATE_NS = 1000000;            /* counted as late */
/* Too late to catch up: restart. A restart leaves a hole of the stall and
 * START_DELAY_NS in the streams, which is a tick in DSD played bit for bit;
 * packets sent late in a burst are no loss to a receiver whose buffer is
 * longer than the stall, and to one whose buffer is shorter the stall was a
 * hole either way. So this is half a second, and only sleep and the like
 * restart the streams; see where the loop waits for how fast it catches up. */
constexpr int64_t RESYNC_NS = 500000000;
constexpr double PTP_LOST_S = 5.0;
constexpr uint64_t PAUSE_NS = 500000000ull;     /* for receivers to play out, before a change of format */
constexpr double LEAD_IN_S = 2.0;       /* for them to find the rate, and for the DAC to settle */
/* After DSD a receiver gives its DAC quiet PCM before it closes it, which a
 * DAC that played DoP needs to let go of DSD (leave_dop() in ravenna_rx.c).
 * The next program waits for that as well, or its beginning would be lost. */
constexpr double AFTER_DSD_S = DSD_LEAVE_MS * 1e-3;
constexpr double IDLE_STOP_S = 30.0;    /* an input nobody plays to: silence for this long, then nothing */
constexpr int PLATFORM_OPT = 1000;

std::atomic<bool> g_stop{false};

void on_signal(int)
{
    g_stop.store(true);
    arriving_give_up_all();     /* a file that still arrives is not waited for any more (play_queue.cpp) */
}

/* How much of a fold's automatic headroom is given back; see mix.hpp. */
fold_level g_level;
#define LEVEL_DIR "/run/aoimmersive"


/* The headroom that the user wants is the number in a file, which the web
 * player writes; without the file, or with anything else in it, it is the
 * automatic one. Looked at four times a second. */
void follow_level(const std::string &path)
{
    double said = 0.0;
    while (!g_stop.load()) {
        double db = NAN;
        if (FILE *f = fopen(path.c_str(), "r")) {
            char line[32];
            char *end = nullptr;
            if (fgets(line, sizeof(line), f)) {
                db = strtod(line, &end);
                if (end == line || !(db >= 0.0 && db <= 40.0)) db = NAN;
            }
            fclose(f);
        }
        const double was = g_level.headroom_db.exchange(db);
        if (!(was == db || (std::isnan(was) && std::isnan(db)))) {
            if (std::isnan(db)) printf("ravenna-tx: a mix gets the headroom that cannot clip again\n");
            else printf("ravenna-tx: a mix gets %.1f dB of headroom, and more where it would clip (%s)\n", db, path.c_str());
            fflush(stdout);
        }
        const double lowered = g_level.lowered_db.load();
        if (lowered > said + 0.5) {
            printf("ravenna-tx: the mix was turned down by %.1f dB, where it would have clipped\n", lowered);
            fflush(stdout);
        }
        if (lowered > said || lowered == 0.0) said = lowered;
        usleep(250000);
    }
}

/* What the web player's file says of a stereo room: the filters that an album
 * with more speakers than two is rendered with for headphones (binaural.hpp),
 * or "" for folding it down, which an empty or absent file says too. */
std::string headphones_said(const std::string &path)
{
    char line[32] = "";
    if (FILE *f = fopen(path.c_str(), "r")) {
        if (!fgets(line, sizeof(line), f)) line[0] = '\0';
        fclose(f);
    }
    std::string word(line);
    while (!word.empty() && isspace((unsigned char)word.back())) word.pop_back();
    return word == "direct" || word == "ambient" || word == "reverberant" ? word : "";
}

/* The choice is part of how this sender was set up, as a room file is. When
 * the file says another, the sender ends and whatever runs it, its service
 * for one, starts it anew with that: what a page that runs its senders itself
 * does by starting one with another room file. Looked at four times a second,
 * and believed at the second look, so that a file that is being replaced is
 * not taken for an empty one. */
void follow_headphones(const std::string &path, const std::string &chosen)
{
    std::string seen = chosen;
    while (!g_stop.load()) {
        usleep(250000);
        const std::string now = headphones_said(path);
        if (now != chosen && now == seen) {
            printf("ravenna-tx: albums with more speakers than two are now to be %s%s (%s); ending, to be started anew\n",
                   now.empty() ? "folded down" : "rendered for headphones, ", now.empty() ? "" : now.c_str(), path.c_str());
            fflush(stdout);
            on_signal(0);
            return;
        }
        seen = now;
    }
}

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
    std::string name;        /* "": AOImmersive, and the card if there is one */
    bool loop = false;
    bool loopback = false;
    int unicast_port = 0;    /* 0: off */
    std::string card;        /* that receivers find it by */
    std::string level_file;  /* where the headroom of a mix is said; see follow_level() */
    std::string headphones_file;     /* where a stereo room's rendering for headphones is said; see follow_headphones() */
    double idle_stop_s = IDLE_STOP_S;    /* an input that nobody plays to is sent as silence for this long; 0: for good */
    std::string play_socket; /* where a player hands over files; see play_queue.hpp */
    bool redundant = false;
    std::string iface2, group2;
    double seconds = 0.0;
    double lead_in_s = LEAD_IN_S;
    enum { WIRE_AUTO, WIRE_DOP, WIRE_NATIVE } dsd_wire = WIRE_AUTO;
    bool no_format = false;
    int dsd_payload_type = 0;    /* 0: the one after payload_type */
};

/* What the streams are at the moment, for the announcements: said by the
 * thread that sends, and passed on by another, which may wait. */
struct said_format {
    std::atomic<unsigned> version{0};
    std::atomic<int> rate_hz{0}, frames{0}, dsd_bytes{0};

    void say(int rate, int n, int bytes)
    {
        rate_hz = rate;
        frames = n;
        dsd_bytes = bytes;
        version++;
    }
};
said_format g_format;

void usage(FILE *f, const tx_platform &pf)
{
    fprintf(f,
        "usage: ravenna-tx --iface IF [options] FILE|FOLDER...\n"
        "       ravenna-tx --iface IF [options] --tone HZ\n"
        "%s"
        "Files are 16-bit or 24-bit WAV, W64, AIFF, FLAC or Apple Lossless (M4A), or\n"
        "DSD as DSF or DSDIFF (.dff, not DST), which is sent bit for bit; see --dsd-wire.\n"
        "Several files, or a folder, play without gaps, except where the sample rate\n"
        "or the channels change: there the streams pause for 2.5 seconds.\n"
        "\n"
        "  --iface IF         network interface, e.g. en0 or eth0\n"
        "  --loop             repeat the files until stopped\n"
        "  --tone HZ          send a sine to every speaker\n"
        "  --level DB         tone level in dBFS (default -20)\n"
        "  --layout L         the speakers in the room: 9.1.6, 7.1.6, 7.1.4, 7.1, 5.1,\n"
        "                     quad, stereo or a channel count. Each speaker keeps its\n"
        "                     stream whatever is played; speakers the file does not\n"
        "                     have are silent. Default: just the file's own speakers,\n"
        "                     or 9.1.6 for a tone\n"
        "  --room FILE        a room file: the layout, and where to send the sound of\n"
        "                     speakers the room lacks (see rooms/example.conf), and\n"
        "                     room correction filters, or headphones.\n"
        "                     Without one, the rules of the example are used\n"
        "  --rate HZ          tone sample rate (default 48000)\n"
        "  --group ADDR       multicast group of the first channel; the rest follow\n"
        "                     (default 239.69.1.10)\n"
        "  --port N           UDP port (default 5004)\n"
        "  --payload-type N   RTP payload type (default 98)\n"
        "  --dsd-wire HOW     how DSD is put in the packets. dop: as DoP in L24, which\n"
        "                     every receiver takes. native: as it is, at 352800 frames\n"
        "                     a second, for receivers that take that. auto (default):\n"
        "                     to each receiver with a copy of its own what it says it\n"
        "                     takes, and native in the streams only while every\n"
        "                     receiver heard listening to them says it takes it\n"
        "  --dsd-payload-type N  RTP payload type of native DSD (default: the one\n"
        "                     after --payload-type)\n"
        "  --ttl N            multicast TTL; 0 keeps packets on this machine\n"
        "                     (default 15)\n"
        "  --dscp N           DSCP of the audio packets (default 34)\n"
        "  --name PREFIX      stream name prefix (default AOImmersive, followed by the\n"
        "                     card's name if there is one, which keeps the streams of\n"
        "                     several senders apart where they are announced)\n"
        "  --unicast          also serve receivers that ask for a copy of their own\n"
        "                     and for the time: `ravenna-rx --from`, for Wi-Fi\n"
        "  --unicast-port N   the UDP port they ask at (default %d; implies --unicast)\n"
        "  --card NAME        what such receivers find this sender by, with --card NAME\n"
        "                     (default: the sound card of --input)\n"
        "  --level-file FILE  a file with the dB of headroom that a mix gets in place\n"
        "                     of the automatic one, read as it changes; where a peak\n"
        "                     would clip, the level is turned down by as much\n"
        "                     (default with --input: " LEVEL_DIR "/level-CARD)\n"
        "  --headphones-file FILE\n"
        "                     a file with the filters, direct, ambient or reverberant,\n"
        "                     that a stereo room renders an album of more speakers\n"
        "                     with for headphones; empty or absent, it is folded down.\n"
        "                     When the file says another, this sender ends, for its\n"
        "                     service to start it anew\n"
        "                     (default with --input: " LEVEL_DIR "/headphones-CARD)\n"
        "  --play-socket PATH a socket at which a player hands over sound files, which\n"
        "                     are sent in place of the input while there are any; see\n"
        "                     play_queue.hpp\n"
        "  --idle-stop S      with an input: when no program has played for S seconds,\n"
        "                     stop sending until one does; until then silence is\n"
        "                     sent, which keeps receivers in sync. 0: never stop\n"
        "                     (default 30)\n"
        "  --redundant        send every packet twice (SMPTE ST 2022-7): a receiver\n"
        "                     takes whichever copy arrives, so a packet is missed\n"
        "                     only if both are lost. The copies go to --group2\n"
        "  --iface2 IF        send the copies from this interface, into a second\n"
        "                     network (implies --redundant)\n"
        "  --group2 ADDR      group of the first channel's copies (default: --group\n"
        "                     with its second number one higher, where ravenna-rx\n"
        "                     looks for them; implies --redundant)\n"
        "  --loopback         also deliver the streams to programs on this machine\n"
        "  --lead-in S        silence sent first, so receivers are in sync before\n"
        "                     the audio starts (default 2)\n"
        "  --seconds S        stop after S seconds of audio\n"
        "%s"
        "\n"
        "Built in: room correction %s, headphones %s\n",
        pf.usage_line(), UNICAST_PORT, pf.options_help(), correct_built() ? "yes" : "no",
        binaural_built() ? "yes" : "no");
}

double parse_double(const char *opt, const char *s, double lo, double hi)
{
    char *end = nullptr;
    const double v = strtod(s, &end);
    if (end == s || *end != 0 || !(v >= lo && v <= hi)) tx_die(std::string(opt) + " is out of range");
    return v;
}

options parse_args(int argc, char **argv, tx_platform &pf)
{
    std::vector<option> longopts = {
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
        {"name", required_argument, nullptr, 'n'},
        {"loopback", no_argument, nullptr, 'b'},
        {"unicast", no_argument, nullptr, 'u'},
        {"unicast-port", required_argument, nullptr, 'U'},
        {"card", required_argument, nullptr, 'N'},
        {"level-file", required_argument, nullptr, 900},
        {"headphones-file", required_argument, nullptr, 904},
        {"idle-stop", required_argument, nullptr, 910},
        {"play-socket", required_argument, nullptr, 901},
        {"redundant", no_argument, nullptr, 'd'},
        {"iface2", required_argument, nullptr, 'j'},
        {"group2", required_argument, nullptr, 'G'},
        {"seconds", required_argument, nullptr, 's'},
        {"lead-in", required_argument, nullptr, 'I'},
        {"dsd-wire", required_argument, nullptr, 902},
        {"no-format", no_argument, nullptr, 920},     /* say nothing of the format, as a sender from before it did */
        {"dsd-payload-type", required_argument, nullptr, 903},
        {"help", no_argument, nullptr, 'h'},
    };
    const std::vector<option> extra = pf.options();
    for (size_t i = 0; i < extra.size(); i++) {
        longopts.push_back(extra[i]);
        longopts.back().flag = nullptr;
        longopts.back().val = PLATFORM_OPT + (int)i;
    }
    longopts.push_back({nullptr, 0, nullptr, 0});
    options o;
    bool tone = false;
    int c;
    while ((c = getopt_long(argc, argv, "h", longopts.data(), nullptr)) != -1) {
        switch (c) {
        case 'i': o.iface = optarg; break;
        case 'L': o.loop = true; break;
        case 't': o.tone_hz = parse_double("--tone", optarg, 1.0, 100000.0); tone = true; break;
        case 'l': o.level_db = parse_double("--level", optarg, -144.0, 0.0); break;
        case 'y': o.layout = optarg; break;
        case 'R': o.room = optarg; break;
        case 'r': o.rate_hz = (int)tx_parse_int("--rate", optarg, 44100, 6144000); break;
        case 'g': o.group = optarg; break;
        case 'p': o.port = (int)tx_parse_int("--port", optarg, 1, 65535); break;
        case 'P': o.payload_type = (int)tx_parse_int("--payload-type", optarg, 96, 127); break;
        case 'T': o.ttl = (int)tx_parse_int("--ttl", optarg, 0, 255); break;
        case 'q': o.dscp = (int)tx_parse_int("--dscp", optarg, 0, 63); break;
        case 'n': o.name = optarg; break;
        case 'b': o.loopback = true; break;
        case 'u': if (!o.unicast_port) o.unicast_port = UNICAST_PORT; break;
        case 'U': o.unicast_port = (int)tx_parse_int("--unicast-port", optarg, 1, 65535); break;
        case 900: o.level_file = optarg; break;
        case 904: o.headphones_file = optarg; break;
        case 920: o.no_format = true; break;
        case 910: o.idle_stop_s = parse_double("--idle-stop", optarg, 0.0, 86400.0); break;
        case 901: o.play_socket = optarg; break;
        case 902:
            if (strcmp(optarg, "auto") == 0) o.dsd_wire = options::WIRE_AUTO;
            else if (strcmp(optarg, "dop") == 0) o.dsd_wire = options::WIRE_DOP;
            else if (strcmp(optarg, "native") == 0) o.dsd_wire = options::WIRE_NATIVE;
            else tx_die("--dsd-wire must be auto, dop or native");
            break;
        case 903: o.dsd_payload_type = (int)tx_parse_int("--dsd-payload-type", optarg, 96, 127); break;
        case 'N':
            o.card = optarg;
            if (o.card.empty() || o.card.size() >= UNICAST_NAME
                || o.card.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
                       != std::string::npos)
                tx_die("--card takes up to 15 letters, digits, - and _");
            break;
        case 'd': o.redundant = true; break;
        case 'j': o.iface2 = optarg; o.redundant = true; break;
        case 'G': o.group2 = optarg; o.redundant = true; break;
        case 's': o.seconds = parse_double("--seconds", optarg, 0.01, 1e7); break;
        case 'I': o.lead_in_s = parse_double("--lead-in", optarg, 0.0, 60.0); break;
        case 'h': usage(stdout, pf); exit(0);
        default:
            if (c >= PLATFORM_OPT && c < PLATFORM_OPT + (int)extra.size()) {
                pf.set_option(extra[(size_t)(c - PLATFORM_OPT)].name, optarg);
                break;
            }
            usage(stderr, pf);
            exit(2);
        }
    }
    if (!o.dsd_payload_type) o.dsd_payload_type = o.payload_type < 127 ? o.payload_type + 1 : 96;
    if (o.dsd_payload_type == o.payload_type) tx_die("--dsd-payload-type must be another than --payload-type");
    o.paths.assign(argv + optind, argv + argc);
    if (o.iface.empty() || (pf.input() || !o.play_socket.empty() ? tone || !o.paths.empty() : o.paths.empty() != tone)) {
        usage(stderr, pf);
        exit(2);
    }
    return o;
}

/* Frames in a 1 ms packet, or 0 if the rate is not supported. 44.1 kHz
 * rates use the packet size of the matching 48 kHz rate, as AES67 does.
 * From 705.6 kHz on that would not fit an Ethernet packet, so there it is
 * less than 1 ms. The highest is DSD2048 as DoP. DSD has packets that can
 * be sent as native DSD as well (dsd_wire.h). */
int packet_frames(int rate_hz, bool dsd = false)
{
    if (dsd && dsd_wire_bytes(rate_hz)) return dsd_wire_tick(rate_hz);
    for (int m = 1; m <= 128; m *= 2)
        if (rate_hz == 48000 * m || rate_hz == 44100 * m) return std::min(48 * m, RTP_OUT_MAX_FRAMES);
    return 0;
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

/* One packet for every room speaker: from a feed, or a sine. */
class source {
public:
    source(const options &o, feed *p, mixer *m, int file_channels, bool dsd)
        : p_(p), mix_(m), dsd_(dsd), rows_((size_t)file_channels * 3 * RTP_OUT_MAX_FRAMES)
    {
        step_ = 2.0 * M_PI * o.tone_hz / o.rate_hz;
        amp_ = std::pow(10.0, o.level_db / 20.0) * 8388607.0;
    }

    bool ready() const { return !p_ || p_->ready(); }

    void clock_rate(double ppm) { if (p_) p_->clock_rate(ppm); }

    /* Whether packets are to be finished with dop_finish(). */
    bool dsd() const { return dsd_; }

    /* What it is known to be, to say to receivers. A file of PCM at a rate
     * that DoP has may hold DoP, which nobody looked for; what a program
     * plays is watched for that, and ends when it changes. */
    bool watched = false;
    stream_kind kind(int rate_hz) const
    {
        const bool dop_rate = rate_hz >= 176400 && (rate_hz % 176400 == 0 || rate_hz % 192000 == 0);
        return dsd_ ? KIND_DOP : !p_ || watched || !dop_rate ? KIND_PCM : KIND_NONE;
    }

    feed::result fill(int channels, int frames, uint8_t (*out)[RTP_OUT_MAX_FRAMES * 3])
    {
        if (p_) {
            const feed::result r = p_->read(rows_.data(), frames);
            uint8_t *to[RTP_OUT_MAX_CH];
            for (int ch = 0; ch < channels; ch++) {
                to[ch] = out[ch];
                if (r != feed::OK) memset(out[ch], 0, (size_t)frames * 3);
            }
            if (r == feed::OK) mix_->run(rows_.data(), frames, to);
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
        return feed::OK;
    }

private:
    feed *p_;
    mixer *mix_;
    bool dsd_;
    std::vector<uint8_t> rows_;
    double step_ = 0.0, amp_ = 0.0, phase_ = 0.0;
};

struct totals {
    unsigned long long packets = 0, late = 0, restarts = 0, underruns = 0;
    double seconds = 0.0;      /* of audio sent */
    uint64_t ended_ns = 0;     /* host time; 0: nothing sent yet */
    bool dsd = false;          /* what ended then was DSD */
};

/* Send one source to its end. After another one, that is a change of format. */
void send_stream(const options &o, rtp_out &out, unicast_server &uni, source &src, tx_platform &clk,
                 totals &sum)
{
    const bool change = sum.ended_ns != 0;
    const auto rate = (uint64_t)o.rate_hz;
    const auto frames = (uint64_t)out.frames;
    const uint64_t max_packets = o.seconds > 0.0
        ? (uint64_t)std::ceil(std::max(0.0, o.seconds - sum.seconds) * o.rate_hz / (double)frames) : 0;
    if (o.seconds > 0.0 && max_packets == 0) return;
    const double lead_in_s = change ? std::max(o.lead_in_s, LEAD_IN_S + (sum.dsd ? AFTER_DSD_S : 0.0)) : o.lead_in_s;
    uint64_t lead_in = (uint64_t)std::ceil(lead_in_s * o.rate_hz / (double)frames);
    static uint8_t payload[RTP_OUT_MAX_CH][RTP_OUT_MAX_FRAMES * 3];
    memset(payload, 0, sizeof(payload));

    /* DSD: as it is to those who take that, as DoP to the rest. For the
     * streams that is decided here, and goes back to DoP when a receiver
     * turns up that does not take it; see --dsd-wire. */
    const int dsd_bytes = src.dsd() && o.dsd_wire != options::WIRE_DOP ? dsd_wire_bytes(o.rate_hz) : 0;
    bool native = dsd_bytes && (o.dsd_wire == options::WIRE_NATIVE || uni.listeners_native());
    if (native) g_format.say(dsd_wire_rate(o.rate_hz), 2 * out.frames / dsd_bytes, dsd_bytes);
    else g_format.say(o.rate_hz, out.frames, 0);
    if (src.dsd())
        printf("ravenna-tx: DSD%d, in the streams %s\n", 64 * dsd_wire_bytes(o.rate_hz),
               native ? "as it is (native)"
               : o.dsd_wire == options::WIRE_DOP ? "as DoP"
               : "as DoP: no receiver is heard listening to them, or one that does not take it as it is");

    if (host_make_thread_realtime(samples_to_ns(frames, rate)) != 0)
        fprintf(stderr, "ravenna-tx: could not get real-time priority; packets may be late\n");

    if (!change) printf("ravenna-tx: waiting for PTP\n");
    fflush(stdout);
    while (change && !g_stop.load() && host_now_ns() - sum.ended_ns < PAUSE_NS) {
        clk.poll();
        usleep(1000);
    }
    uint64_t t_wait = host_now_ns();
    while (!g_stop.load() && !(clk.track.locked && src.ready())) {
        clk.poll();
        usleep(1000);
        if (host_now_ns() - t_wait > 15 * NS) {
            t_wait = host_now_ns();
            printf("ravenna-tx: still waiting: %s\n",
                   clk.track.locked ? "reading the first file" : clk.waiting_for().c_str());
            fflush(stdout);
        }
    }
    if (g_stop.load()) return;
    if (change) printf("ravenna-tx: now at %d Hz, %d samples per packet\n", o.rate_hz, out.frames);
    else printf("ravenna-tx: PTP locked, this machine's clock %+.2f ppm against it; sending\n",
                -clk.track.rate * 1e6);

    fflush(stdout);

    uni.set_rate(o.rate_hz, out.frames, dsd_bytes);
    uni.set_content(src.kind(o.rate_hz));
    uni.set_streams_native(native);
    uni.set_clock(clk.track);
    src.clock_rate(clk.track.rate * 1e6);

    uint64_t n = 0;            /* sample count since the PTP epoch */
    bool restart = true;
    bool lost = false;
    unsigned long long packets = 0, late = 0, restarts = 0, underruns = 0;
    int64_t worst_ns = 0;
    uint64_t t_log = host_now_ns();
    uint64_t sent_ns = 0;      /* when the last packet went out */

    while (!g_stop.load() && (max_packets == 0 || packets < max_packets)) {
        const uint64_t read_ns = clk.last_reading_ns;
        if (clk.poll()) restart = true;
        if (clk.last_reading_ns != read_ns) {
            uni.set_clock(clk.track);
            src.clock_rate(clk.track.rate * 1e6);
        }
        if (restart) {
            const uint64_t ptp = ptp_track_to_ptp(&clk.track, host_now_ns()) + START_DELAY_NS;
            n = (ns_to_samples(ptp, rate) / frames + 1) * frames;
            restart = false;
            if (packets > 0) restarts++;   /* a jump before the audio does no harm */
        }
        const uint64_t due = ptp_track_to_host(&clk.track, samples_to_ns(n, rate));
        const int64_t behind = (int64_t)(host_now_ns() - due);
        if (behind > RESYNC_NS) {     /* the machine slept or stalled */
            restart = true;
            continue;
        }
        const bool silent = lead_in > 0;
        if (silent) lead_in--;   /* payload is still all zeros */
        else {
            const feed::result r = src.fill(out.channels, out.frames, payload);
            if (r == feed::END) break;
            if (r == feed::UNDERRUN) underruns++;   /* a packet of silence */
        }
        if (src.dsd())
            for (int ch = 0; ch < out.channels; ch++) dop_finish(payload[ch], out.frames);
        /* What a stall left behind goes out at four times the stream's
         * rate at most, and not in one burst, which a socket's buffer or an
         * access point's queue would not hold. */
        const uint64_t paced = sent_ns + samples_to_ns((uint64_t)frames, rate) / 4;
        host_wait_until_ns(due > paced ? due : paced);
        sent_ns = host_now_ns();
        const int64_t lag = (int64_t)(sent_ns - due);
        if (lag > LATE_NS) late++;
        if (lag > worst_ns) worst_ns = lag;
        if (!native && silent && dsd_bytes && o.dsd_wire == options::WIRE_AUTO && uni.listeners_native()) {
            /* Before the music, there is nothing to hear of the change. */
            native = true;
            uni.set_streams_native(true);
            g_format.say(dsd_wire_rate(o.rate_hz), 2 * out.frames / dsd_bytes, dsd_bytes);
            printf("ravenna-tx: every receiver heard listening to the streams takes DSD as it is (native): so from here\n");
            fflush(stdout);
        }
        if (native && o.dsd_wire == options::WIRE_AUTO && !uni.listeners_native()) {
            native = false;
            uni.set_streams_native(false);
            g_format.say(o.rate_hz, out.frames, 0);
            printf("ravenna-tx: a receiver that listens to the streams does not take DSD as it is, or none is "
                   "heard any more: as DoP from here\n");
            fflush(stdout);
        }
        if (native) rtp_out_send_dsd(&out, dsd_wire_ts(n, dsd_bytes), payload);
        else rtp_out_send(&out, (uint32_t)n, payload);
        uni.send(n, payload);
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
                   packets, late, (double)worst_ns * 1e-6, restarts, underruns, (unsigned long long)out.send_errors,
                   clk.track.last_err_ns * 1e-3, -clk.track.rate * 1e6);
            fflush(stdout);
            worst_ns = 0;
        }
    }
    sum.packets += packets;
    sum.late += late;
    sum.restarts += restarts;
    sum.underruns += underruns;
    sum.seconds += (double)(packets * frames) / o.rate_hz;
    sum.ended_ns = host_now_ns();
    sum.dsd = src.dsd();
}

std::string address(in_addr a)
{
    char b[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a, b, sizeof(b));
    return b;
}

in_addr interface_address(const std::string &iface)
{
    ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0) tx_die(std::string("network interfaces: ") + strerror(errno));
    bool found = false, have = false;
    in_addr a{};
    for (const ifaddrs *i = list; i && !have; i = i->ifa_next) {
        if (iface != i->ifa_name) continue;
        found = true;
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        a = reinterpret_cast<const sockaddr_in *>(i->ifa_addr)->sin_addr;
        have = true;
    }
    freeifaddrs(list);
    if (!found) tx_die("unknown interface " + iface);
    if (!have) tx_die("interface " + iface + " has no IPv4 address");
    return a;
}

/* Tracks that follow each other without a gap. */
using part = std::vector<track>;

std::vector<part> split(const std::vector<track> &tracks)
{
    std::vector<part> v;
    for (const track &t : tracks) {
        if (v.empty() || !same_format(v.back()[0].info, t.info)) v.emplace_back();
        v.back().push_back(t);
    }
    return v;
}

bool untouched(const room_config &cfg, const mix_plan &plan);

bool numbered(const std::string &layout)
{
    return !layout.empty() && layout.find_first_not_of("0123456789") == std::string::npos;
}

/* Which file channels go to which speaker, and the room correction or the
 * renderer for headphones. If `room` is empty, these files decide it. False
 * with a reason in `err` if they cannot be played. */
bool make_plan(const options &o, const room_config &cfg, const part &tracks,
               std::vector<std::string> &room, mix_plan &plan, std::unique_ptr<block_filter> &filter,
               std::string &err)
{
    const audio_info &info = tracks[0].info;
    const std::string where = tracks[0].path + ": ";
    if (packet_frames(info.rate_hz) == 0) {
        err = where + "unsupported sample rate " + std::to_string(info.rate_hz);
        return false;
    }
    std::vector<std::string> from = mask_speakers(info.mask, info.channels);
    /* Headphones: more speakers than two are rendered for two ears. A stereo
     * or mono album goes the usual way, which leaves stereo as it is. */
    if (!cfg.binaural.empty() && info.channels > 2) {
        if (from.empty()) {
            from = speakers_of_count(info.channels);
            if (from.empty()) {
                err = where + "has " + std::to_string(info.channels) + " channels and does not say which "
                    "speakers they are; headphones need to know";
                return false;
            }
            plan.notes.push_back("the speakers are not named; assuming the order of the streams");
        }
        plan.rows = {{{0, 1.0}}, {{1, 1.0}}};
        filter = binaural_make(cfg, tracks, from, &g_level, plan.notes, err);
        return filter != nullptr;
    }
    if (from.empty()) {
        /* The file does not name its speakers. */
        if (room.empty()) room = layout_speakers(std::to_string(info.channels));
        if ((int)room.size() != info.channels) {
            err = where + "has " + std::to_string(info.channels) + " channels and does not say which "
                "speakers they are; --layout must have the same number";
            return false;
        }
        from = room;
        plan.notes.push_back("the speakers are not named; assuming the order of the streams");
    } else if (room.empty()) {
        room = in_stream_order(from);
    } else if (numbered(o.layout)) {
        from = layout_speakers(std::to_string(info.channels));    /* by position */
    }
    /* DSD must reach the receivers as it is. */
    const bool correct = !cfg.correction.empty() && !info.dsd;
    room_config folds = cfg;
    if (correct) {                   /* the level is set with the filters */
        folds.auto_headroom = false;
        folds.headroom_db = 0.0;
    }
    auto notes = plan.notes;
    if (!mix_make(folds, from, room, plan, err)) {
        err = where + err;
        return false;
    }
    plan.notes.insert(plan.notes.begin(), notes.begin(), notes.end());
    if (info.dsd && !untouched(cfg, plan)) {
        err = where + "is DSD, which can only be sent as it is: without the room file's correction, folding "
              "and levels";
        return false;
    }
    if (!correct) return true;
    filter = correct_make(cfg, tracks, plan.rows, room, plan.notes, err);
    return filter != nullptr;
}

/* A part that is being read and played. */
struct playing {
    mix_plan plan;
    std::unique_ptr<block_filter> filter;
    std::unique_ptr<player> play;       /* after filter, so they go first */
    std::unique_ptr<live_feed> live;    /* instead of play */
    std::unique_ptr<mixer> mix;
    int file_channels = 0;
    int rate_hz = 0;
    bool dsd = false;
    double idle_stop_s = 0.0;

    /* From `input` if there is one, else the files. */
    void start(const part &tracks, bool loop, live_source *input)
    {
        const int speakers = (int)plan.rows.size();
        file_channels = tracks[0].info.channels;
        rate_hz = tracks[0].info.rate_hz;
        auto rows = plan.rows;
        if (filter) {            /* the player's channels are the room's already */
            file_channels = speakers;
            for (int i = 0; i < speakers; i++) rows[(size_t)i] = {{i, 1.0}};
        }
        const audio_info &info = tracks[0].info;
        if (!input) dsd = info.dsd != 0;
        if (input) live = std::make_unique<live_feed>(*input, live_format{info.rate_hz, info.channels, "", dsd}, filter.get(), idle_stop_s);
        else play = std::make_unique<player>(tracks, loop, filter.get());
        mix = std::make_unique<mixer>(rows, file_channels, filter ? 0.0 : plan.spare_db, &g_level);
    }

    feed *source() const { return live ? static_cast<feed *>(live.get()) : play.get(); }

    void print() const
    {
        for (const auto &n : plan.notes) printf("ravenna-tx: %s\n", n.c_str());
        if (plan.level_db != 0.0)
            printf("ravenna-tx: every speaker %+.1f dB to make room for the mix\n", plan.level_db);
        fflush(stdout);
    }

    uint64_t clipped() const { return (mix ? mix->clipped() : 0) + (filter ? filter->clipped() : 0); }
    double lowered_db() const { return filter ? filter->lowered_db() : 0.0; }
};

/* The channels of a program that plays into the input, where the input has
 * no names for them: the order of a WAV file with as many. */
uint32_t usual_mask(int channels)
{
    switch (channels) {
    case 1: return 0x4;
    case 2: return 0x3;
    case 4: return 0x33;
    case 6: return 0x3F;
    case 8: return 0x63F;
    case 12: return 0x2D63F;
    default: return 0;
    }
}

/* DSD must reach the receivers as it is. */
bool untouched(const room_config &cfg, const mix_plan &plan)
{
    if (!cfg.correction.empty() || plan.level_db != 0.0) return false;
    for (const auto &row : plan.rows)
        if (row.size() > 1 || (row.size() == 1 && row[0].gain != 1.0)) return false;
    return true;
}

/* Wait for a program to play something the room can play. PTP is followed
 * meanwhile, so that the program is not kept waiting for that as well. */
part wait_for_input(const options &o, const room_config &cfg, live_source &in,
                    std::vector<std::string> &room, playing &p, tx_platform &clk)
{
    std::string told;
    uint64_t quiet_ns = 0;     /* since when no program plays, with the input still open */
    while (!g_stop.load()) {
        live_format f;
        clk.poll();
        if (!in.playing(f, 20)) {
            /* The input is open, with frames held, after what was played
             * changed between PCM and DSD. If the program stopped there,
             * nothing follows: let go, or a sound card stays in that format
             * and the next program cannot open it in another. */
            if (in.held.empty()) continue;
            const uint64_t now = host_now_ns();
            if (!quiet_ns) quiet_ns = now;
            if (now - quiet_ns < 200000000ull) continue;
            in.close();
            in.held.clear();
            printf("ravenna-tx: input: the program stopped\n");
            fflush(stdout);
            continue;
        }
        quiet_ns = 0;
        track t{"input", {}};
        t.info.rate_hz = f.rate_hz;
        t.info.channels = f.channels;
        t.info.mask = f.mask ? f.mask : usual_mask(f.channels);
        const part one{t};
        std::string err;
        if (in.held.empty()) {
            if (!in.open(f, err)) {
                if (err != told) fprintf(stderr, "ravenna-tx: input: %s\n", err.c_str());
                told = err;
                usleep(100000);
                continue;
            }
            const size_t row = (size_t)f.channels * 3;
            in.held.resize(1024 * row);
            const long got = in.read(in.held.data(), 1024);
            in.held.resize(got > 0 ? (size_t)got * row : 0);
            if (got <= 0) {
                in.close();
                continue;
            }
        }
        p.dsd = dop_look(in.held.data(), (long)(in.held.size() / ((size_t)f.channels * 3)), f.channels)
              == content::DSD;
        p.plan = mix_plan();
        /* Without the filters, which take long to load and cannot be used. */
        room_config plain = cfg;
        if (p.dsd) plain.correction.clear();
        if (p.dsd) plain.binaural.clear();
        p.filter = nullptr;
        if (make_plan(o, plain, one, room, p.plan, p.filter, err)) {
            if (!p.dsd || untouched(cfg, p.plan)) return one;
            err = "a program plays DSD, which can only be sent as it is: without the room file's "
                  "correction, folding and levels. Have the program do those, or send PCM";
        }
        in.close();
        in.held.clear();
        if (err != told) fprintf(stderr, "ravenna-tx: %s\n", err.c_str());
        told = err;
        usleep(100000);
    }
    return {};
}

}  // namespace

int tx_packet_frames(int rate_hz, bool dsd) { return packet_frames(rate_hz, dsd); }

int tx_main(int argc, char **argv, tx_platform &pf)
{
    options o = parse_args(argc, argv, pf);

    room_config cfg_room;
    if (!o.room.empty()) {
        std::string err;
        if (!room_load(o.room, cfg_room, err)) tx_die(err);
        /* Said now, and not when the first album of more than two channels comes. */
        if (!cfg_room.binaural.empty() && !binaural_built())
            tx_die(o.room + ": it asks for headphones (binaural), but this ravenna-tx was built without "
                   + binaural_lacks() + " (see docs/headphones.md)");
        if (o.layout.empty()) o.layout = cfg_room.layout;
    }
    std::vector<std::string> room;
    if (!o.layout.empty()) {
        room = layout_speakers(o.layout);
        if (room.empty()) tx_die("unknown layout " + o.layout);
    }
    live_source *input = pf.input();
    std::unique_ptr<play_queue> queue;
    if (!o.play_socket.empty()) {
        std::string err;
        queue = std::make_unique<play_queue>(o.play_socket, input, err);
        if (!queue->ok()) tx_die("--play-socket " + err);
        input = queue.get();
    }
    /* The web player's choice for a stereo room: as if the room file said
     * binaural. It is not followed where it could not hold. */
    if (o.headphones_file.empty() && !pf.card().empty())
        o.headphones_file = std::string(LEVEL_DIR "/headphones-") + pf.card();
    bool follows = false;
    if (!o.headphones_file.empty()) {
        const std::string said = headphones_said(o.headphones_file);
        const std::string why =
            !cfg_room.binaural.empty() ? "the room file says binaural itself"
            : !cfg_room.correction.empty() ? "the room file corrects a room of speakers"
            : !(room.empty() ? input != nullptr : room == layout_speakers("stereo")) ? "headphones are a stereo room"
            : !binaural_built() ? std::string("this ravenna-tx was built without ") + binaural_lacks()
            : "";
        follows = why.empty();
        if (follows) cfg_room.binaural = said;
        /* A card without --layout is a stereo room, which is asked of the room below. */
        if (follows && room.empty()) room = layout_speakers("stereo");
        if (follows && !said.empty())
            printf("ravenna-tx: albums with more speakers than two are rendered for headphones, %s (%s)\n",
                   said.c_str(), o.headphones_file.c_str());
        else if (!said.empty())
            printf("ravenna-tx: %s says %s, for headphones, but %s; it is not followed\n",
                   o.headphones_file.c_str(), said.c_str(), why.c_str());
        fflush(stdout);
    }
    std::vector<part> parts;
    auto now = std::make_unique<playing>();
    now->idle_stop_s = o.idle_stop_s;
    if (!cfg_room.correction.empty() && numbered(o.layout) && (input || !o.paths.empty()))
        tx_die("room correction needs a layout with speaker names, not a channel count");
    if (!cfg_room.binaural.empty() && room != layout_speakers("stereo"))
        tx_die("the room file is for headphones (binaural), which are stereo; --layout says " + o.layout);
    if (input) {
        if (room.empty()) room = layout_speakers("stereo");
    } else if (!o.paths.empty()) {
        std::vector<track> tracks;
        std::string err;
        if (!find_tracks(o.paths, tracks, err)) tx_die(err);
        parts = split(tracks);
        o.rate_hz = tracks[0].info.rate_hz;
        if (!make_plan(o, cfg_room, parts[0], room, now->plan, now->filter, err)) tx_die(err);

        /* Whatever is wrong with later files should show now, not in the
         * middle of the music. All files of one format are tried together. */
        std::vector<part> formats;
        for (size_t i = 1; i < parts.size(); i++) {
            const auto it = std::find_if(formats.begin(), formats.end(), [&](const part &f) {
                return same_format(f[0].info, parts[i][0].info);
            });
            if (it == formats.end()) formats.push_back(parts[i]);
            else it->insert(it->end(), parts[i].begin(), parts[i].end());
        }
        for (const part &f : formats) {
            playing trial;
            if (!make_plan(o, cfg_room, f, room, trial.plan, trial.filter, err)) tx_die(err);
        }
    } else {
        if (room.empty()) room = layout_speakers("9.1.6");
        if (!cfg_room.correction.empty()) printf("ravenna-tx: the tone is sent without room correction\n");
        if (packet_frames(o.rate_hz) == 0) tx_die("unsupported sample rate " + std::to_string(o.rate_hz));
        if (o.tone_hz >= o.rate_hz / 2.0) tx_die("--tone is above half the sample rate");
    }
    const int channels = (int)room.size();
    const int frames = packet_frames(o.rate_hz, !parts.empty() && parts[0][0].info.dsd);

    rtp_out_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (inet_pton(AF_INET, o.group.c_str(), &cfg.first_group) != 1
        || !IN_MULTICAST(ntohl(cfg.first_group.s_addr))
        || !IN_MULTICAST(ntohl(cfg.first_group.s_addr) + (uint32_t)channels - 1u))
        tx_die("--group must be a multicast address with room for every channel");

    cfg.if_addr = interface_address(o.iface);
    if (o.redundant) {
        cfg.copies = 1;
        cfg.first_group2.s_addr = htonl(rtp_copy_group(ntohl(cfg.first_group.s_addr)));
        if (!o.group2.empty()
            && (inet_pton(AF_INET, o.group2.c_str(), &cfg.first_group2) != 1
                || !IN_MULTICAST(ntohl(cfg.first_group2.s_addr))))
            tx_die("--group2 must be a multicast address");
        if (!IN_MULTICAST(ntohl(cfg.first_group2.s_addr) + (uint32_t)channels - 1u))
            tx_die("the group of the copies has no room for every channel; see --group2");
        cfg.if_addr2 = o.iface2.empty() ? cfg.if_addr : interface_address(o.iface2);
        /* To the same groups from the same interface they would not be
         * copies that a receiver can tell apart, only twice the load. */
        const uint32_t apart = ntohl(cfg.first_group2.s_addr) - ntohl(cfg.first_group.s_addr);
        if (cfg.if_addr2.s_addr == cfg.if_addr.s_addr
            && (apart < (uint32_t)channels || 0u - apart < (uint32_t)channels))
            tx_die("--group2 overlaps --group; from one interface the copies need groups of their own");
    }
    cfg.port = o.port;
    cfg.channels = channels;
    cfg.frames = frames;
    cfg.payload_type = o.payload_type;
    cfg.dsd_payload_type = o.dsd_payload_type;
    cfg.ttl = o.ttl;
    cfg.dscp = o.dscp;
    cfg.loopback = o.loopback;

    rtp_out out;
    if (rtp_out_open(&out, &cfg) != 0) tx_die(std::string("RTP socket: ") + strerror(errno));

    if (o.level_file.empty() && !pf.card().empty()) o.level_file = std::string(LEVEL_DIR "/level-") + pf.card();
    if (!o.level_file.empty()) std::thread(follow_level, o.level_file).detach();
    if (follows) std::thread(follow_headphones, o.headphones_file, cfg_room.binaural).detach();

    const std::string card = o.card.empty() ? pf.card() : o.card;
    if (o.name.empty()) o.name = card.empty() ? "AOImmersive" : "AOImmersive " + card;
    unicast_server uni;
    uni.describe(card, room);
    uni.set_dsd(o.dsd_payload_type, o.dsd_wire != options::WIRE_DOP);
    uni.say_format(!o.no_format);
    if (o.unicast_port
        && !uni.start(cfg.if_addr, o.unicast_port, cfg.first_group, channels, o.rate_hz, frames,
                      o.payload_type, o.dscp))
        tx_die("--unicast port " + std::to_string(o.unicast_port) + ": " + strerror(errno));

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    tx_session session;
    session.iface = o.iface;
    session.if_addr = cfg.if_addr;
    session.rate_hz = o.rate_hz;
    session.port = o.port;
    session.payload_type = o.payload_type;
    session.dsd_payload_type = o.dsd_payload_type;
    session.ttl = o.ttl;
    session.copies = cfg.copies != 0;
    session.if_addr2 = cfg.if_addr2;
    for (int i = 0; i < channels; i++) {
        char num[16];
        snprintf(num, sizeof(num), "%02d", i + 1);
        tx_stream st;
        st.name = o.name + " " + num + " " + room[(size_t)i];
        st.group.s_addr = htonl(ntohl(cfg.first_group.s_addr) + (uint32_t)i);
        st.group2.s_addr = htonl(ntohl(cfg.first_group2.s_addr) + (uint32_t)i);
        session.streams.push_back(st);
    }
    pf.start(session);
    /* What send_stream() says of the streams is announced from here. */
    std::atomic<bool> announced_all{false};
    std::thread announcing([&] {
        unsigned seen = g_format.version.load();
        while (!announced_all.load()) {
            const unsigned v = g_format.version.load();
            if (v != seen) {
                const int rate = g_format.rate_hz.load(), n = g_format.frames.load(), bytes = g_format.dsd_bytes.load();
                if (v == g_format.version.load()) {
                    seen = v;
                    if (bytes || n != packet_frames(rate)) pf.stream_changed(rate, n, bytes);
                    else pf.rate_changed(rate);
                }
            }
            usleep(20000);
        }
    });

    for (size_t i = 0; i < session.streams.size(); i++) {
        const tx_stream &st = session.streams[i];
        printf("%-20s %s:%d", st.name.c_str(), address(st.group).c_str(), o.port);
        if (session.copies) printf(" and %s:%d", address(st.group2).c_str(), o.port);
        if (!now->plan.rows.empty()) {
            const auto &row = now->plan.rows[i];
            printf(row.empty() ? "  silent" : "  file channel");
            for (size_t k = 0; k < row.size(); k++)
                printf("%s %d", k ? " +" : "", row[k].channel + 1);
        }
        printf("\n");
    }
    if (input)
        printf("ravenna-tx: %d x mono L24 from %s (%s), at the rate of the program that plays\n"
               "ravenna-tx: waiting for a program to play\n",
               channels, o.iface.c_str(), address(cfg.if_addr).c_str());
    else
        printf("ravenna-tx: %d x mono L24 at %d Hz, %d samples per packet, from %s (%s)\n",
               channels, o.rate_hz, frames, o.iface.c_str(), address(cfg.if_addr).c_str());
    if (session.copies)
        printf("ravenna-tx: every packet is sent twice (ST 2022-7), the copies from %s (%s)\n",
               o.iface2.empty() ? o.iface.c_str() : o.iface2.c_str(), address(cfg.if_addr2).c_str());
    fflush(stdout);

    if (parts.size() > 1)
        printf("ravenna-tx: the rate or the channels change on the way, %zu in all\n", parts.size() - 1);
    now->print();

    totals sum;
    uint64_t clipped = 0;
    double lowered_db = 0.0;
    if (!parts.empty()) now->start(parts[0], o.loop && parts.size() == 1, nullptr);
    for (size_t i = 0; now; i++) {
        if (input && i == 0) {
            const part p = wait_for_input(o, cfg_room, *input, room, *now, pf);
            if (p.empty()) break;
            now->start(p, false, input);
        }
        if (input || i > 0) {
            o.rate_hz = now->rate_hz;
            out.frames = packet_frames(o.rate_hz, now->dsd);
            now->print();
        }
        source src(o, now->source(), now->mix.get(), now->file_channels, now->dsd);
        src.watched = now->live != nullptr;
        std::atomic<bool> ended{false};
        std::thread sender([&] {
            send_stream(o, out, uni, src, pf, sum);
            ended.store(true);
        });
        /* Get the next part ready while the last seconds of this one play. */
        std::unique_ptr<playing> next;
        if (input) {
            /* A program that plays at another rate does not wait either. */
            while (!ended.load() && !now->live->other()) usleep(1000);
            if (now->live->idle()) {
                printf("ravenna-tx: no program has played for %g s: sending nothing until one does\n", o.idle_stop_s);
                fflush(stdout);
            }
            next = std::make_unique<playing>();
            next->idle_stop_s = o.idle_stop_s;
            const part p = now->live->other() ? wait_for_input(o, cfg_room, *input, room, *next, pf) : part();
            if (p.empty()) next = nullptr;
            else next->start(p, false, input);
        } else if (i + 1 < parts.size() || (o.loop && parts.size() > 1)) {
            while (!ended.load() && !now->play->loaded()) usleep(20000);
            if (!g_stop.load()) {
                const part &p = parts[(i + 1) % parts.size()];
                next = std::make_unique<playing>();
                std::string err;
                if (!make_plan(o, cfg_room, p, room, next->plan, next->filter, err)) tx_die(err);
                next->start(p, false, nullptr);
            }
        }
        sender.join();
        clipped += now->clipped();
        lowered_db = std::max(lowered_db, now->lowered_db());
        const bool enough = o.seconds > 0.0 && sum.seconds >= o.seconds;
        now = g_stop.load() || enough ? nullptr : std::move(next);
    }
    announced_all.store(true);
    announcing.join();
    if (uni.errors())
        printf("ravenna-tx: %llu packets to --from receivers could not be sent\n", uni.errors());
    printf("ravenna-tx: done: packets=%llu late=%llu restarts=%llu underruns=%llu send_errors=%llu%s%s\n",
           sum.packets, sum.late, sum.restarts, sum.underruns, (unsigned long long)out.send_errors,
           out.send_errors ? ", last: " : "", out.send_errors ? strerror(out.last_errno) : "");
    if (out.copy_errors)
        printf("ravenna-tx: %llu copies could not be sent, last: %s\n", (unsigned long long)out.copy_errors,
               strerror(out.copy_errno));
    if (clipped)
        printf("ravenna-tx: %llu samples clipped; raise headroom in the room file\n", (unsigned long long)clipped);
    if (lowered_db > 0.05)
        printf("ravenna-tx: headphones: turned down by %.1f dB, where a peak would have clipped; with that much more "
               "headroom in the room file the level stays the same\n", lowered_db);
    rtp_out_close(&out);
    return 0;
}
