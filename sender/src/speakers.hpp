#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Speaker names and room layouts.
 *
 * Files and rooms list speakers in different orders: a 7.1.4 WAV has the
 * rear pair before the side pair, the layouts here (and in
 * driver/provision.sh) have the sides first. So channels are matched by
 * speaker name, never by position. */

#include <cstdint>
#include <string>
#include <vector>

/* The speakers of a room layout, in stream order: "9.1.6", "7.1.6", "7.1.4",
 * "7.1", "5.1", "quad", "stereo", or a channel count for plain ch01, ch02...
 * Empty if the name is unknown. */
std::vector<std::string> layout_speakers(const std::string &layout);

/* The speaker of each file channel, from a WAVEFORMATEXTENSIBLE mask.
 * Empty if the mask does not describe `channels` known speakers. */
std::vector<std::string> mask_speakers(uint32_t mask, int channels);

/* The speakers of channels that nothing names, where no room can say either
 * (headphones): those of the layout with as many, "quad" to "9.1.6", in
 * stream order. Empty if there is none. */
std::vector<std::string> speakers_of_count(int channels);

/* A file's speakers in stream order. */
std::vector<std::string> in_stream_order(const std::vector<std::string> &speakers);
