/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-tx on Linux. PTP is left to linuxptp: ptp4l keeps a clock on PTP
 * time, or is itself the grandmaster on that clock, and this program reads
 * it. The clock is the network card's own (/dev/ptpN), or the system's
 * CLOCK_TAI where the card has none.
 *
 * Reading the clock directly also means that ptp4l, master or not, can run
 * on the same machine and port; a PTP follower would never hear it, because
 * ptp4l's packets are not looped back.
 *
 * The streams are announced as Ravenna sessions (announce.hpp). */

#include "alsa_input.hpp"
#include "announce.hpp"
#include "host_time.h"
#include "tx.hpp"

#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {

constexpr uint64_t READ_EVERY_NS = 125000000;
constexpr uint64_t SANE_NS = 1577836800ull * 1000000000ull;    /* 2020 */

/* The number of the interface's PTP hardware clock, or -1. */
int phc_of(const std::string &iface)
{
    ethtool_ts_info info{};
    info.cmd = ETHTOOL_GET_TS_INFO;
    ifreq ifr{};
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface.c_str());
    ifr.ifr_data = reinterpret_cast<char *>(&info);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    const int r = ioctl(fd, SIOCETHTOOL, &ifr);
    close(fd);
    return r == 0 ? info.phc_index : -1;
}

class linux_platform : public tx_platform {
public:
    linux_platform()
    {
        /* The readings are good to a few microseconds, so there is no noise
         * to wait out, and NTP may change the speed of host time at will. */
        track.lock_age_s = 1.0;
        track.lock_hold_s = 0.5;
        track.bw_min_hz = PTP_TRACK_BW_MAX_HZ;
    }

    ~linux_platform() override
    {
        if (fd_ >= 0) close(fd_);
    }

    std::vector<option> options() const override
    {
        return {{"ptp-clock", required_argument, nullptr, 0},
                {"input", required_argument, nullptr, 0},
                {"no-announce", no_argument, nullptr, 0},
                {"rtsp-port", required_argument, nullptr, 0},
                {"ptp-socket", required_argument, nullptr, 0}};
    }

    const char *options_help() const override
    {
        return
            "  --input CARD       send what other programs play into this loopback sound\n"
            "                     card (see install-tx.sh); the layout is stereo\n"
            "                     unless given\n"
            "  --ptp-clock C      the clock that ptp4l keeps on PTP time: a device such\n"
            "                     as /dev/ptp0, or `system` for the system clock's TAI\n"
            "                     time (default: the interface's own hardware clock)\n"
            "  --no-announce      do not announce the streams to Ravenna equipment\n"
            "  --rtsp-port N      the TCP port at which such equipment asks for a stream's\n"
            "                     SDP (default: the first free one from 8554)\n"
            "  --ptp-socket PATH  where ptp4l is asked who the grandmaster is, for the\n"
            "                     SDP (default /var/run/ptp4lro, its uds_ro_address)\n"
            "\n"
            "ptp4l must be running, as the grandmaster or following one; ravenna-tx\n"
            "reads the clock and cannot tell whether it is. The streams are announced\n"
            "over Bonjour as Ravenna sessions, with their SDP served over RTSP;\n"
            "ravenna-rx needs neither and finds senders by itself.\n";
    }

    const char *usage_line() const override
    {
        return "       ravenna-tx --iface IF [options] --input CARD\n";
    }

    void set_option(const std::string &name, const char *value) override
    {
        if (name == "ptp-clock") {
            name_ = value;
            return;
        }
        if (name == "no-announce") {
            announce_ = false;
            return;
        }
        if (name == "rtsp-port") {
            rtsp_port_ = (int)tx_parse_int("--rtsp-port", value, 1, 65535);
            return;
        }
        if (name == "ptp-socket") {
            ptp_socket_ = value;
            return;
        }
        std::string err;
        input_ = alsa_input_open(value, err);
        if (!input_) tx_die("--input: " + err);
        card_ = value;
    }

    live_source *input() override { return input_.get(); }
    std::string card() const override { return card_; }

    void start(const tx_session &s) override
    {
        if (name_.empty()) {
            const int n = phc_of(s.iface);
            if (n < 0)
                tx_die(s.iface + " has no PTP hardware clock; use --ptp-clock system if ptp4l or "
                       "phc2sys keeps the system clock on PTP time");
            name_ = "/dev/ptp" + std::to_string(n);
        }
        if (name_ == "system") {
            id_ = CLOCK_TAI;
            timex t{};
            if (adjtimex(&t) >= 0 && t.tai == 0)
                fprintf(stderr, "ravenna-tx: the system's TAI offset is not set; with ptp4l and "
                        "phc2sys running it would be 37 s\n");
        } else {
            fd_ = open(name_.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd_ < 0)
                tx_die(name_ + ": " + strerror(errno)
                       + (errno == EACCES ? "; run with sudo, or see docs/linux-sender.md" : ""));
            id_ = (clockid_t)((~(unsigned)fd_ << 3) | 3u);    /* the kernel's FD_TO_CLOCKID */
        }
        uint64_t host = 0, ptp = 0;
        if (!read_clock(host, ptp)) tx_die(name_ + ": not a clock: " + strerror(errno));
        printf("ravenna-tx: PTP time from %s\n", name_.c_str());
        if (!announce_) return;
        /* Without the announcements the streams are sent all the same. */
        std::string err, no_dns;
        std::unique_ptr<dnssd> dns = dnssd::make(no_dns);
        if (!announcer_.start(s, tx_packet_frames(s.rate_hz), rtsp_port_, ptp_socket_, std::move(dns), no_dns, err))
            fprintf(stderr, "ravenna-tx: the streams are not announced: %s\n", err.c_str());
    }

    void rate_changed(int rate_hz) override { announcer_.rate_changed(rate_hz, tx_packet_frames(rate_hz)); }
    void stream_changed(int rate_hz, int frames, int dsd_bytes) override
    {
        announcer_.rate_changed(rate_hz, frames, dsd_bytes);
    }

    bool poll() override
    {
        const uint64_t now = host_now_ns();
        if (now - last_try_ns_ < READ_EVERY_NS) return false;
        last_try_ns_ = now;
        uint64_t host = 0, ptp = 0;
        readable_ = read_clock(host, ptp);
        sane_ = readable_ && ptp >= SANE_NS;
        if (!sane_) return false;
        last_reading_ns = host;
        return ptp_track_add(&track, host, ptp) != 0;
    }

    std::string waiting_for() const override
    {
        if (!readable_) return name_ + " cannot be read";
        if (!sane_) return name_ + " has not been set; is ptp4l running?";
        return name_ + " is not steady yet";
    }

private:
    /* Reads the clock between two readings of host time, and keeps the
     * quickest of five tries. */
    bool read_clock(uint64_t &host, uint64_t &ptp) const
    {
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < 5; i++) {
            timespec t;
            const uint64_t a = host_now_ns();
            if (clock_gettime(id_, &t) != 0) return false;
            const uint64_t b = host_now_ns();
            if (b - a >= best) continue;
            best = b - a;
            host = a + (b - a) / 2;
            ptp = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
        }
        return true;
    }

    std::unique_ptr<live_source> input_;
    std::string card_;
    std::string name_;
    int fd_ = -1;
    clockid_t id_ = CLOCK_TAI;
    uint64_t last_try_ns_ = 0;
    bool readable_ = true, sane_ = true;
    bool announce_ = true;
    int rtsp_port_ = 0;
    std::string ptp_socket_;
    announcer announcer_;
};

}  // namespace

int main(int argc, char **argv)
{
    linux_platform platform;
    return tx_main(argc, argv, platform);
}
