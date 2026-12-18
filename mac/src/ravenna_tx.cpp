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
        const auto net = rav::parse_network_interface_config_from_string(s.iface);
        if (!net) tx_die("unknown interface " + s.iface);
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
            sc.packet_time = rav::aes67::PacketTime::ms_1();
            sc.payload_type = (uint8_t)s.payload_type;
            sc.ttl = (uint8_t)s.ttl;
            sc.enabled = true;
            sc.destinations.push_back({rav::rank::primary, {group, (uint16_t)s.port}, true});
            const auto r = node_->create_sender(sc).get();
            if (!r) tx_die(st.name + ": " + r.error());
            announced_.emplace_back(*r, sc);
        }
    }

    void rate_changed(int rate_hz) override
    {
        for (auto &[id, sc] : announced_) {
            sc.audio_format.sample_rate = (uint32_t)rate_hz;
            if (const auto r = node_->update_sender_configuration(id, sc).get(); !r)
                fprintf(stderr, "ravenna-tx: %s: still announced at the old rate: %s\n",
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
    std::unique_ptr<live_source> input_;
    int domain_ = 0;
    bool announce_ = true;
    bool heard_ = false;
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
