/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-tx on a Mac. RAVENNAKIT supplies the PTP follower and the RAVENNA
 * session announcements (Bonjour + RTSP + SDP); everything else is in
 * sender/src. */

#include "coreaudio_input.hpp"
#include "host_time.h"
#include "tx.hpp"

#include "ravennakit/core/log.hpp"
#include "ravennakit/core/net/interfaces/network_interface_config.hpp"
#include "ravennakit/ravenna/ravenna_node.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>

#include <cstdlib>
#include <memory>

namespace {

class mac_platform : public tx_platform {
public:
    ~mac_platform() override
    {
        if (node_) node_->unsubscribe_from_ptp_instance(&sub_).wait();
    }

    std::vector<option> options() const override
    {
        return {
            {"domain", required_argument, nullptr, 0},
            {"no-announce", no_argument, nullptr, 0},
            {"input", required_argument, nullptr, 0},
        };
    }

    const char *options_help() const override
    {
        return
            "  --input DEVICE     send what other programs play into this loopback\n"
            "                     device, such as \"BlackHole 16ch\"; its speakers are\n"
            "                     those that Audio MIDI Setup names, and the layout is\n"
            "                     stereo unless given\n"
            "  --domain N         PTP domain (default 0)\n"
            "  --no-announce      do not announce the streams over Bonjour\n"
            "\n"
            "A PTPv2 grandmaster must be running on the same network, and this Mac must\n"
            "be wired to it: Wi-Fi delays PTP packets too unevenly.\n";
    }

    const char *usage_line() const override
    {
        return "       ravenna-tx --iface IF [options] --input DEVICE\n";
    }

    void set_option(const std::string &name, const char *value) override
    {
        if (name == "domain") domain_ = (int)tx_parse_int("--domain", value, 0, 127);
        else if (name == "no-announce") announce_ = false;
        else if (name == "input") {
            std::string err;
            input_ = coreaudio_input_open(value, err);
            if (!input_) tx_die("--input: " + err);
        }
    }

    live_source *input() override { return input_.get(); }

    void start(const tx_session &s) override
    {
        auto net = rav::parse_network_interface_config_from_string(s.iface);
        if (!net) tx_die("unknown interface " + s.iface);
        if (s.copies && announce_) {
            /* The copies are announced as the second leg of each stream. */
            const std::string name2 = interface_of(s.if_addr2);
            const auto *second = rav::NetworkInterfaceList::get_system_interfaces().find_by_string(name2);
            if (!second) tx_die("cannot find the interface of the copies to announce them; use --no-announce");
            net->set_interface(rav::rank::secondary, second->get_identifier());
        }
        node_ = std::make_unique<rav::RavennaNode>();
        node_->set_network_interface_config(*net).wait();
        rav::ptp::Instance::Configuration ptp_cfg;
        ptp_cfg.domain_number = (uint8_t)domain_;
        if (const auto r = node_->set_ptp_instance_configuration(ptp_cfg).get(); !r)
            tx_die("PTP: " + r.error());
        node_->subscribe_to_ptp_instance(&sub_).wait();
        if (!announce_) return;

        rav::RavennaNode::Configuration nc;
        nc.enable_dnssd_session_advertisement = true;
        node_->set_configuration(nc).wait();
        for (const tx_stream &st : s.streams) {
            /* RAVENNAKIT announces the stream; it is never given audio, so
             * it sends no packets of its own. */
            const boost::asio::ip::address_v4 group(ntohl(st.group.s_addr));
            rav::RavennaSender::Configuration sc;
            sc.session_name = st.name;
            sc.audio_format.encoding = rav::AudioEncoding::pcm_s24;
            sc.audio_format.byte_order = rav::AudioFormat::ByteOrder::be;
            sc.audio_format.sample_rate = (uint32_t)s.rate_hz;
            sc.audio_format.num_channels = 1;
            sc.packet_time = packet_time(s.rate_hz, tx_packet_frames(s.rate_hz));
            sc.payload_type = (uint8_t)s.payload_type;
            sc.ttl = (uint8_t)s.ttl;
            sc.enabled = true;
            sc.destinations.push_back({rav::rank::primary, {group, (uint16_t)s.port}, true});
            if (s.copies) {
                const boost::asio::ip::address_v4 group2(ntohl(st.group2.s_addr));
                sc.destinations.push_back({rav::rank::secondary, {group2, (uint16_t)s.port}, true});
            }
            const auto r = node_->create_sender(sc).get();
            if (!r) tx_die(st.name + ": " + r.error());
            announced_.emplace_back(*r, sc);
        }
    }

    void rate_changed(int rate_hz) override { stream_changed(rate_hz, tx_packet_frames(rate_hz), 0); }

    /* RAVENNAKIT has no word for DSD in an announcement, and one that said
     * L24 would have a receiver of another maker play it as noise. So streams
     * of native DSD are not announced while they last. This project's
     * receivers do not go by these announcements. Called from a thread of its
     * own; RAVENNAKIT does the change in its own. */
    void stream_changed(int rate_hz, int frames, int dsd_bytes) override
    {
        if (!announced_.empty() && (dsd_bytes != 0) != unannounced_) {
            unannounced_ = dsd_bytes != 0;
            printf(unannounced_ ? "ravenna-tx: native DSD is not announced (RAVENNAKIT cannot say it); the streams are sent all the same\n"
                                : "ravenna-tx: the streams are announced again\n");
        }
        for (auto &[id, sc] : announced_) {
            sc.enabled = dsd_bytes == 0;
            if (dsd_bytes == 0) {
                sc.audio_format.sample_rate = (uint32_t)rate_hz;
                sc.packet_time = packet_time(rate_hz, frames);
            }
            if (const auto r = node_->update_sender_configuration(id, sc).get(); !r)
                fprintf(stderr, "ravenna-tx: %s: still announced as before: %s\n",
                        sc.session_name.c_str(), r.error().c_str());
        }
    }

    /* Takes a reading whenever RAVENNAKIT has corrected its clock. */
    bool poll() override
    {
        const auto &clock = sub_.get_local_clock();
        heard_ = clock.is_valid();
        if (!clock.is_calibrated() || clock.get_shift() == last_shift_) return false;
        last_shift_ = clock.get_shift();
        const uint64_t host = host_now_ns();
        last_reading_ns = host;
        return ptp_track_add(&track, host, clock.get_adjusted_time(host).to_nanoseconds()) != 0;
    }

    std::string waiting_for() const override
    {
        if (track.valid) return "PTP found, not steady yet";
        if (heard_) return "hearing a PTP grandmaster, but its packets arrive too unevenly to follow "
                           "(is this Mac on Wi-Fi?)";
        return "no PTP grandmaster heard";
    }

private:
    /* The packet time to announce: 1 ms as RAVENNAKIT counts it (48 frames
     * at 44.1 kHz), and less above 384 kHz, where a packet holds fewer
     * frames than that. At 705.6 kHz no packet time that RAVENNAKIT can
     * write gives the 384 frames that are sent; it announces 360. */
    static rav::aes67::PacketTime packet_time(int rate_hz, int frames)
    {
        rav::aes67::PacketTime t = rav::aes67::PacketTime::ms_1();
        while (t.framecount((uint32_t)rate_hz) > (uint32_t)frames && t.fraction.denominator < 64)
            t.fraction.denominator *= 2;
        return t;
    }

    static std::string interface_of(in_addr a)
    {
        std::string name;
        ifaddrs *all = nullptr;
        if (getifaddrs(&all) != 0) return name;
        for (const ifaddrs *i = all; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET
                && ((const sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == a.s_addr) {
                name = i->ifa_name;
                break;
            }
        freeifaddrs(all);
        return name;
    }

    std::unique_ptr<live_source> input_;
    int domain_ = 0;
    bool announce_ = true;
    bool heard_ = false;
    bool unannounced_ = false;
    double last_shift_ = 0.0;
    rav::ptp::Instance::Subscriber sub_;
    std::vector<std::pair<rav::Id, rav::RavennaSender::Configuration>> announced_;
    std::unique_ptr<rav::RavennaNode> node_;    /* after sub_, so it goes first */
};

}  // namespace

int main(int argc, char **argv)
{
    rav::set_log_level(getenv("RAV_LOG_LEVEL") ? getenv("RAV_LOG_LEVEL") : "ERROR");
    mac_platform platform;
    return tx_main(argc, argv, platform);
}
