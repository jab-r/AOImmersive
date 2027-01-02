#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Headphones: the speakers of an album rendered for two ears while the files
 * are read ahead. The rendering is the Convolver project's, which has the
 * Open Audio Renderer (https://github.com/AOMediaCodec/oar) do it; what is
 * here is the level and the samples that are sent. Built only where both
 * projects are found; without them binaural_make() always fails, with the
 * reason. */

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

/* Whether this program was built with what renders, and if not, which
 * project it lacks. */
bool binaural_built();
const char *binaural_lacks();
