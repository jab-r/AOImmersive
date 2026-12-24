#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* DSD in the packets as it is, not as DoP.
 *
 * A stream of native DSD counts frames at 352800 Hz (384000 Hz for DSD of
 * the 48 kHz family) whatever the DSD rate, and its RTP timestamps count
 * those. A frame has, for each channel in turn, W bytes: 1 for DSD64, 2 for
 * DSD128, 4 for DSD256, and so on to 32 for DSD2048. The bytes are in the
 * order of time and the oldest bit is the top bit of each. Up to DSD256 this
 * is meant to be what Merging's driver sends; it was read from its source
 * and not tried against Merging equipment.
 *
 * Inside the sender and the receiver DSD is DoP, in 24-bit samples at 1/16
 * of the DSD rate, and only the packets differ. Both forms carry the same
 * bits; a frame of DoP is two bytes of one channel.
 *
 * Receivers from before this take whatever comes for L24, which DSD would
 * make full-scale noise. They drop a packet whose length is not a multiple
 * of three bytes for each channel, so a packet of native DSD always has a
 * power of two of bytes for each channel, which never is. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSD_WIRE_MAX_BYTES  32      /* DSD2048 */

/* What leaving DSD costs. A DAC that was given DoP is given this much quiet
 * PCM before it is closed (leave_dop() in ravenna_rx.c), and a sender leaves
 * as much more time after DSD before the next program, so that nothing of
 * it is lost to that. */
#define DSD_LEAVE_MS        2500

/* Bytes of a channel in a frame for DSD that is DoP at this rate, or 0 if
 * no DoP has that rate. */
static inline int dsd_wire_bytes(int dop_rate_hz)
{
    for (int w = 1; w <= DSD_WIRE_MAX_BYTES; w *= 2)
        if (dop_rate_hz == 176400 * w || dop_rate_hz == 192000 * w) return w;
    return 0;
}

/* The rate that the frames of the stream are counted at. */
static inline int dsd_wire_rate(int dop_rate_hz)
{
    return dop_rate_hz % 192000 == 0 ? 384000 : 352800;
}

/* The rate of the DoP for a stream at this frame rate with `bytes`. */
static inline int dsd_wire_dop_rate(int rate_hz, int bytes)
{
    return rate_hz / 2 * bytes;
}

static inline int dsd_wire_is_bytes(int bytes)
{
    return bytes >= 1 && bytes <= DSD_WIRE_MAX_BYTES && (bytes & (bytes - 1)) == 0;
}

/* Frames of DoP that a sender puts in the packets of one moment: as native
 * DSD they are 256 bytes of a channel for DSD64 and 512 above. */
static inline int dsd_wire_tick(int dop_rate_hz)
{
    return dsd_wire_bytes(dop_rate_hz) == 1 ? 128 : 256;
}

/* The timestamp of a native stream for the DoP frame with this count. Only
 * exact for a frame that begins one of the stream's. */
static inline uint32_t dsd_wire_ts(uint64_t dop_frame, int bytes)
{
    return (uint32_t)(dop_frame * 2u / (uint64_t)bytes);
}

/* One channel: `frames` of DoP as big-endian L24 (marker, older byte, newer
 * byte), every `step` bytes, to 2 * frames bytes at `out`, every `to_step`.
 * A sample without a marker is DSD silence. */
static inline void dsd_wire_from_dop(const uint8_t *dop, size_t frames, size_t step, uint8_t *out, size_t to_step)
{
    for (size_t i = 0; i < frames; i++, dop += step) {
        const int marked = dop[0] == 0x05 || dop[0] == 0xFA;
        out[(2 * i) * to_step] = marked ? dop[1] : 0x69;
        out[(2 * i + 1) * to_step] = marked ? dop[2] : 0x69;
    }
}

/* A packet's payload of native DSD, `channels` interleaved with `bytes`
 * each in a frame, to DoP as big-endian L24, likewise interleaved. `first`
 * is the count of its first DoP frame, which decides the markers, so that
 * they take turns across packets and over what was lost. Returns the frames
 * of DoP, or 0 if the payload is not whole frames or an odd number of bytes
 * of a channel. `out` needs len / 2 * 3 bytes. */
static inline size_t dsd_wire_to_dop(const uint8_t *in, size_t len, int channels, int bytes, uint32_t first,
                                     uint8_t *out)
{
    const size_t ch = (size_t)channels, w = (size_t)bytes;
    if (len == 0 || len % (ch * w) != 0 || (len / ch) % 2 != 0) return 0;
    const size_t frames = len / ch / 2;
    for (size_t i = 0; i < frames; i++) {
        const uint8_t marker = (first + (uint32_t)i) & 1u ? 0xFA : 0x05;
        for (size_t c = 0; c < ch; c++) {
            const size_t a = 2 * i, b = 2 * i + 1;
            *out++ = marker;
            *out++ = in[(a / w * ch + c) * w + a % w];
            *out++ = in[(b / w * ch + c) * w + b % w];
        }
    }
    return frames;
}

/* The timestamp that the DoP has where the native stream has `ts`. With a
 * byte in a frame that is half of it, and the 32 bits of a timestamp do not
 * say which half of their range the result is in: `*count` keeps the
 * frames counted on from packet to packet, and starts next to `near`, the
 * count that the time of day gives (0 if there is none to go by). Set
 * `*count` to 0 before the first packet and where the stream begins anew. */
static inline uint32_t dsd_wire_dop_ts(uint32_t ts, int bytes, uint64_t *count, uint64_t near)
{
    if (bytes >= 2) return ts * (uint32_t)(bytes / 2);
    if (*count == 0) {
        const uint64_t base = near - (uint32_t)(near - ts + 0x80000000u) + 0x80000000u;
        *count = near < 0x100000000ull ? ts : base;
        if (*count == 0) *count = 0x100000000ull;
    } else {
        *count += (uint64_t)(int64_t)(int32_t)(ts - (uint32_t)*count);
    }
    return (uint32_t)(*count / 2);
}

#ifdef __cplusplus
}
#endif
