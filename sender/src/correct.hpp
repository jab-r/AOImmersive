#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Room correction: FIR filters from the Convolver project, applied while the
 * files are read ahead. Built only where that project is found; without it
 * correct_make() always fails, with the reason. */

#include "mix.hpp"
#include "player.hpp"

#include <memory>
#include <string>
#include <vector>

/* The filters of `cfg` for these tracks, with the fold-down `rows` (from
 * mix_make() without any headroom) worked into them, so that samples are
 * computed and rounded once. The level follows `headroom` of the room file,
 * for the fold-down and the filters together. `notes` gets what the user
 * should know. Null with a reason in `err` on failure. */
std::unique_ptr<block_filter> correct_make(const room_config &cfg, const std::vector<track> &tracks,
                                           const std::vector<std::vector<mix_term>> &rows,
                                           const std::vector<std::string> &room,
                                           std::vector<std::string> &notes, std::string &err);

/* Whether this program was built with the filters. */
bool correct_built();
