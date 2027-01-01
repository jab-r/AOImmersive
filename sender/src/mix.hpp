#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* Room files, and folding the speakers a room lacks into the ones it has,
 * which happens with or without a room file.
 *
 * A room speaker fed by one file channel at 0 dB is a plain copy, bit for
 * bit. Only where a fold or an overall level change applies are samples
 * computed, and then rounded to 24 bits with TPDF dither.
 *
 * The automatic headroom of a fold is what every channel at full scale at
 * once would need, which music hardly ever does. A fold_level gives some of
 * it back while it plays, and the mixer then sees to it that nothing clips:
 * where a peak would, it turns the level down by as much, and leaves it
 * there until a second of silence. */

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct room_config {
    std::string layout;                        /* may be empty */
    bool auto_headroom = true;
    double headroom_db = 0.0;                  /* if not automatic */
    /* For a missing speaker: alternatives, the first that the room can play
     * wins. Each is a list of speaker and dB; an empty list means drop it. */
    using option = std::vector<std::pair<std::string, double>>;
    std::vector<std::pair<std::string, std::vector<option>>> folds;
    std::string correction;                    /* filters, see correct.hpp; may be empty */
    std::vector<std::string> correction_order; /* speakers of its channels, if given */
    std::string binaural;                      /* headphones: which filters, see binaural.hpp; may be empty */
};

/* See rooms/example.conf for the format. */
bool room_load(const std::string &path, room_config &out, std::string &err);

struct mix_term {
    int channel;      /* file channel, from 0 */
    double gain;
};

struct mix_plan {
    std::vector<std::vector<mix_term>> rows;   /* one per room speaker */
    double level_db = 0.0;                     /* applied to every speaker */
    double spare_db = 0.0;                     /* of it, automatic headroom: what a fold_level can give back */
    std::vector<std::string> notes;            /* what was folded where */
};

/* The room file's rules come first; a speaker they do not place goes by the
 * rules of rooms/example.conf, which are built in. False if a file speaker
 * is neither in the room nor placed by any of them. */
bool mix_make(const room_config &cfg, const std::vector<std::string> &file,
              const std::vector<std::string> &room, mix_plan &out, std::string &err);

/* Set by whoever listens to the user, read by the mixer as it runs. */
struct fold_level {
    std::atomic<double> headroom_db{NAN};      /* wanted in place of the automatic one; NAN: the automatic one */
    std::atomic<double> lowered_db{0.0};       /* by how much the mixer has turned it down for a peak */
};

class mixer {
public:
    /* With `level`, up to `spare_db` of the rows' level is given back. */
    mixer(std::vector<std::vector<mix_term>> rows, int file_channels, double spare_db = 0.0,
          fold_level *level = nullptr);

    /* `in` is interleaved L24; out[r] gets `frames` L24 samples. */
    void run(const uint8_t *in, int frames, uint8_t *const *out);

    uint64_t clipped() const { return clipped_; }

private:
    double dither();
    void run_lifted(const uint8_t *in, int frames, uint8_t *const *out, double want);

    double spare_ = 1.0;             /* how far the rows can be raised */
    fold_level *level_ = nullptr;
    double gain_ = 1.0;              /* on top of the rows, as it is now */
    double cap_ = 0.0;               /* the most that the peaks so far allow; 0: none yet */
    long quiet_ = 0;                 /* frames of silence in a row */
    std::vector<double> sums_;
    std::vector<std::vector<mix_term>> rows_;
    size_t file_row_;
    uint32_t rng_ = 0x2545F491u;
    uint64_t clipped_ = 0;
};
