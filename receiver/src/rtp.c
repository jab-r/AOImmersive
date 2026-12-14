/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rtp.h"

#include <arpa/inet.h>
#include <stddef.h>
#include <stdint.h>

void rtp_hdr_build(struct rtp_hdr *h,
                   uint8_t  payload_type,
                   uint16_t sequence,
                   uint32_t timestamp,
                   uint32_t ssrc)
{
    /* V=2 (bits 7-6), P=0, X=0, CC=0. M=0 (bits 7-1 are PT). */
    h->vpxcc     = (uint8_t)(RTP_VERSION << 6);
    h->mpt       = (uint8_t)(payload_type & 0x7F);
    h->sequence  = htons(sequence);
    h->timestamp = htonl(timestamp);
    h->ssrc      = htonl(ssrc);
}

int rtp_hdr_parse(const struct rtp_hdr *h,
                  uint8_t  *out_pt,
                  uint16_t *out_sequence,
                  uint32_t *out_timestamp,
                  uint32_t *out_ssrc)
{
    const uint8_t version = (uint8_t)(h->vpxcc >> 6);
    const uint8_t padding = (uint8_t)((h->vpxcc >> 5) & 1);
    const uint8_t extflag = (uint8_t)((h->vpxcc >> 4) & 1);
    const uint8_t cc      = (uint8_t)(h->vpxcc & 0x0F);
    if (version != RTP_VERSION) return -1;
    /* AOEther only accepts the plain-vanilla RTP header today — no CSRC
     * list, no header extension, no padding. AES67 talkers don't use
     * these in practice. */
    if (cc != 0 || extflag != 0 || padding != 0) return -1;
    if (out_pt)        *out_pt        = (uint8_t)(h->mpt & 0x7F);
    if (out_sequence)  *out_sequence  = ntohs(h->sequence);
    if (out_timestamp) *out_timestamp = ntohl(h->timestamp);
    if (out_ssrc)      *out_ssrc      = ntohl(h->ssrc);
    return 0;
}

void rtp_swap24_inplace(uint8_t *buf, size_t nsamples)
{
    /* L24 samples are 3 bytes each; swap byte[0] and byte[2] per sample. */
    for (size_t i = 0; i < nsamples; i++) {
        uint8_t *s = buf + i * 3u;
        const uint8_t tmp = s[0];
        s[0] = s[2];
        s[2] = tmp;
    }
}

void rtp_swap16_inplace(uint8_t *buf, size_t nsamples)
{
    for (size_t i = 0; i < nsamples; i++) {
        uint8_t *s = buf + i * 2u;
        const uint8_t tmp = s[0];
        s[0] = s[1];
        s[1] = tmp;
    }
}

uint64_t rtp_ts_to_tai_ns(uint32_t rtp_ts, int rate_hz, uint64_t now_tai_ns)
{
    if (rate_hz <= 0) return 0;
    const uint64_t r = (uint64_t)rate_hz;
    const uint64_t MOD = 1ull << 32;

    /* Sample count at `now`. Split seconds / nanoseconds so the product
     * stays well inside 64 bits (now_ns * rate would overflow). */
    uint64_t now_samples = (now_tai_ns / 1000000000ull) * r
                         + ((now_tai_ns % 1000000000ull) * r) / 1000000000ull;

    uint64_t base = now_samples & ~(MOD - 1u);
    uint64_t best = base | (uint64_t)rtp_ts;
    uint64_t bestd = (best > now_samples) ? best - now_samples
                                          : now_samples - best;
    if (base >= MOD) {
        uint64_t c = (base - MOD) | (uint64_t)rtp_ts;
        uint64_t d = (c > now_samples) ? c - now_samples : now_samples - c;
        if (d < bestd) { bestd = d; best = c; }
    }
    {
        uint64_t c = (base + MOD) | (uint64_t)rtp_ts;
        uint64_t d = (c > now_samples) ? c - now_samples : now_samples - c;
        if (d < bestd) { bestd = d; best = c; }
    }

    return (best / r) * 1000000000ull + ((best % r) * 1000000000ull) / r;
}
