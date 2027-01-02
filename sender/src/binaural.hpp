#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Headphones: the speakers of an album rendered for two ears by the Open
 * Audio Renderer (https://github.com/AOMediaCodec/oar), while the files are
 * read ahead. Built only where that project is found; without it
 * binaural_make() always fails, with the reason. */

#include "mix.hpp"
#include "player.hpp"

#include <memory>
#include <string>
#include <vector>

/* A renderer for these tracks, whose channels are `speakers`, with the
 * filters that `cfg` names. It gives two channels, the left ear first.
 *
 * The level begins at `headroom` of the room file, 0 dB for "auto", or at
 * what `level` says if it is given and says something. Nothing clips: where
 * a peak would, the level is turned down by as much, and left there until a
 * second of silence, as the mixer does for a fold.
 *
 * `notes` gets what the user should know. Null with a reason in `err` on
 * failure. */
std::unique_ptr<block_filter> binaural_make(const room_config &cfg, const std::vector<track> &tracks,
                                            const std::vector<std::string> &speakers, fold_level *level,
                                            std::vector<std::string> &notes, std::string &err);

/* Whether this program was built with the renderer. */
bool binaural_built();
