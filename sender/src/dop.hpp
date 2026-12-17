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
 * tell. A channel may be silent beside others with DSD. */
inline content dop_look(const uint8_t *p, long frames, int channels)
{
    if (frames < DOP_LOOK) return content::UNKNOWN;
    bool dsd = false;
    for (int c = 0; c < channels; c++) {
        const uint8_t *s = p + c * 3;
        bool zero = true, marked = s[0] == 0x05 || s[0] == 0xFA;
        uint8_t want = s[0];
        for (long i = 0; i < frames; i++, s += channels * 3) {
            zero = zero && !(s[0] | s[1] | s[2]);
            marked = marked && s[0] == want;
            want ^= 0xFF;
            if (!zero && !marked) return content::PCM;
        }
        dsd = dsd || marked;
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
