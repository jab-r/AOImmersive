#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* What programs play into a loopback sound card (snd-aloop).
 *
 * They play into its device 0 and this takes it from device 1. The card
 * tells when a program starts and in which format, and lets its speed be
 * set in steps of 10 parts per million. */

#include "live.hpp"

#include <memory>
#include <string>

/* `card` is the card's name or number. Null with a reason in `err` if there
 * is no such card or it is another kind. */
std::unique_ptr<live_source> alsa_input_open(const std::string &card, std::string &err);
