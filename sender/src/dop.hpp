#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* DSD carried as DoP: each 24-bit sample holds 16 DSD bits under a marker
 * byte that is 0x05 and 0xFA in turn. It can only be sent as it is; any
 * change to the samples would make it noise. Samples here are big-endian. */

#include <cstdint>

constexpr int DOP_LOOK = 16;       /* frames that are enough to tell */

enum class content { UNKNOWN, PCM, DSD };

/* What interleaved frames are. Silence and less than DOP_LOOK frames do not
 * tell. A channel may be silent beside others with DSD.
 *
 * DoP is known by its marker bytes: every sample that is not zero has 0x05
 * or 0xFA on top, and they come in turn. The turn may break now and then:
 * where one track ends and the next begins the markers start again, and a
 * sound card that lost frames skips some. Zeros may stand before, between
 * and after. So a channel is DSD when it has DOP_LOOK / 2 marked samples or
 * more and the turn breaks in at most one of eight of them; it is PCM when a
 * sample that is not zero has another byte on top, or the markers do not
 * come in turn (a steady level can have 0x05 on top of every sample). */
inline content dop_look(const uint8_t *p, long frames, int channels)
{
    if (frames < DOP_LOOK) return content::UNKNOWN;
    bool dsd = false;
    for (int c = 0; c < channels; c++) {
        const uint8_t *s = p + c * 3;
        long marked = 0, breaks = 0;
        uint8_t last = 0;
        for (long i = 0; i < frames; i++, s += channels * 3) {
            if (!(s[0] | s[1] | s[2])) {
                last = 0;      /* after zeros either marker may come */
                continue;
            }
            if (s[0] != 0x05 && s[0] != 0xFA) return content::PCM;
            if (s[0] == last) breaks++;
            last = s[0];
            marked++;
        }
        if (breaks * 8 > marked) return content::PCM;
        dsd = dsd || marked >= DOP_LOOK / 2;
    }
    return dsd ? content::DSD : content::UNKNOWN;
}

/* One channel's packet, with an even number of frames: DSD silence where
 * there is none, and the markers in turn from packet to packet, whatever
 * happened in between. The DSD itself is left alone. */
inline void dop_finish(uint8_t *p, int frames)
{
    for (int i = 0; i < frames; i++, p += 3) {
        if (p[0] != 0x05 && p[0] != 0xFA) p[1] = p[2] = 0x69;
        p[0] = i & 1 ? 0xFA : 0x05;
    }
}
