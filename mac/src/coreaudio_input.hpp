#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* What programs play into a loopback device (BlackHole).
 *
 * They play into its output and this takes it from its input. The device
 * has a clock whose speed can be set, so it is made to run at PTP's speed
 * and the programs follow it, as they follow any sound card: nothing is
 * resampled. Its speakers are those that Audio MIDI Setup's "Configure
 * Speakers" names.
 *
 * Unlike the loopback card of Linux it does not say whether a program
 * plays: it is taken at the rate it is set to for as long as that stays,
 * and where nobody plays, that is silence. */

#include "live.hpp"

#include <memory>
#include <string>

/* `device` is its name as Audio MIDI Setup shows it, or its UID. Null with a
 * reason in `err` if there is none or its clock cannot be set. */
std::unique_ptr<live_source> coreaudio_input_open(const std::string &device, std::string &err);
