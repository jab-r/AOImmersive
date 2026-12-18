/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* audio-dump: what ravenna-tx would send from files or folders, without
 * sending it.
 *
 *   audio-dump list PATH...          every track with its format and speakers
 *   audio-dump mix ROOMFILE LAYOUT SECONDS PATH...
 *                                    interleaved L24 as sent to each speaker
 *                                    of the room, on stdout; with
 *                                    AUDIO_DUMP_HEADROOM=dB, a mix gets that
 *                                    in place of the automatic headroom
 *   audio-dump raw SECONDS PATH...   interleaved L24 in file channel order,
 *                                    on stdout; 0 seconds means everything */

#include "mix.hpp"
#include "player.hpp"
#include "speakers.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv)
{
    const bool mixed = argc > 5 && strcmp(argv[1], "mix") == 0;
    room_config cfg;
    std::string room_err, layout;
    if (mixed) {
        if (!room_load(argv[2], cfg, room_err)) {
            fprintf(stderr, "audio-dump: %s\n", room_err.c_str());
            return 1;
        }
        layout = argv[3];
        argv += 2;
        argc -= 2;
    }
    const bool raw = mixed || (argc > 3 && strcmp(argv[1], "raw") == 0);
    if (!raw && !(argc > 2 && strcmp(argv[1], "list") == 0)) {
        fprintf(stderr, "usage: audio-dump list PATH... | audio-dump raw SECONDS PATH...\n");
        return 2;
    }
    std::vector<track> tracks;
    std::string err;
    if (!find_tracks(std::vector<std::string>(argv + (raw ? 3 : 2), argv + argc), tracks, err)) {
        fprintf(stderr, "audio-dump: %s\n", err.c_str());
        return 1;
    }
    for (const auto &t : tracks) {
        if (raw && !same_format(t.info, tracks[0].info)) {
            fprintf(stderr, "audio-dump: %s: not the same format as the first file\n", t.path.c_str());
            return 1;
        }
    }
    uint64_t left = raw ? (uint64_t)(atof(argv[2]) * tracks[0].info.rate_hz) : 0;
    if (left == 0) left = UINT64_MAX;
    mix_plan plan;
    const auto room = layout_speakers(layout);
    if (mixed && !mix_make(cfg, mask_speakers(tracks[0].info.mask, tracks[0].info.channels),
                           room, plan, err)) {
        fprintf(stderr, "audio-dump: %s\n", err.c_str());
        return 1;
    }
    for (const auto &n : plan.notes) fprintf(stderr, "%s\n", n.c_str());
    if (!cfg.correction.empty()) fprintf(stderr, "audio-dump: without the room correction\n");
    if (mixed) fprintf(stderr, "level %+.2f dB\n", plan.level_db);
    /* AUDIO_DUMP_HEADROOM: the dB that a mix gets in place of the automatic headroom. */
    static fold_level level;
    if (const char *h = getenv("AUDIO_DUMP_HEADROOM")) level.headroom_db.store(atof(h));
    mixer mix(plan.rows, tracks[0].info.channels, plan.spare_db, &level);
    double lowered = 0.0;
    for (const auto &t : tracks) {
        if (!raw) {
            std::string sp;
            for (const auto &s : mask_speakers(t.info.mask, t.info.channels)) sp += " " + s;
            printf("%d Hz %d-bit %llu frames:%s  %s\n", t.info.rate_hz, t.info.bits,
                   (unsigned long long)t.info.frames, sp.empty() ? " unnamed" : sp.c_str(), t.path.c_str());
            continue;
        }
        audio_info in;
        char e[128] = "";
        audio_file *f = audio_open(t.path.c_str(), &in, e, sizeof(e));
        if (!f) return 1;
        std::vector<uint8_t> b((size_t)in.channels * 3 * 4096);
        long n = 0;
        while (left > 0 && (n = audio_read(f, b.data(), left < 4096 ? (long)left : 4096)) > 0) {
            if (mixed) {
                static uint8_t one[64][4096 * 3];
                uint8_t *to[64];
                for (size_t r = 0; r < room.size(); r++) to[r] = one[r];
                mix.run(b.data(), (int)n, to);
                lowered = std::max(lowered, level.lowered_db.load());
                for (long i = 0; i < n; i++)
                    for (size_t r = 0; r < room.size(); r++) fwrite(one[r] + i * 3, 1, 3, stdout);
            } else if (fwrite(b.data(), (size_t)in.channels * 3, (size_t)n, stdout) != (size_t)n) return 1;
            left -= (uint64_t)n;
        }
        if (audio_damaged(f) > 0)
            fprintf(stderr, "audio-dump: %s: silence in place of %llu damaged packets\n",
                    t.path.c_str(), (unsigned long long)audio_damaged(f));
        audio_close(f);
        if (n < 0) {
            fprintf(stderr, "audio-dump: %s: read error\n", t.path.c_str());
            return 1;
        }
    }
    if (mixed) fprintf(stderr, "clipped %llu\n", (unsigned long long)mix.clipped());
    if (mixed && lowered > 0.0) fprintf(stderr, "turned down by %.1f dB for a peak\n", lowered);
    return 0;
}
