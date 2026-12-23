/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "dop_dacs.h"

#include <stddef.h>

/* The "kernel" rows are the facts of Linux v6.18, sound/usb/quirks.c (commit
 * c83fc1396064): the ids for which snd_usb_interface_dsd_format_quirks()
 * gives a DSD format, and those of quirk_flags_table with a DSD flag. Linux
 * uses its rows for a whole maker only on a device that itself says it has a
 * mode for raw data; that cannot be seen from here, so such a row is taken as
 * it stands only for makers of DACs.
 *
 * Left out, on purpose:
 *   - ids of a maker of chips or drivers, or shared between makers, taken as
 *     a whole: 0x20b1 (XMOS), 0x2fc6 (Comtrue), 0x152a (Thesycon), 0x292b
 *     (ESS-based, Gustard), 0x18d1 (also every Android phone), 0x3842 (EVGA).
 *     They are on boxes that take no DSD at all. Single products of theirs
 *     are rows;
 *   - 0x23ba (Playback Designs): only its products below 0x0110, which a row
 *     cannot say;
 *   - interfaces that pass the sound on to another box, which may not take
 *     DoP: 0x16d0:0x071a (Amanero Combo384, also by its firmware),
 *     0x20a0:0x4143 (WaveIO), 0x29a2:0x0086 (Mutec MC3+ USB);
 *   - 0x16d0:0x0a23, which Linux does not name. */
static const struct dop_dac DACS[] = {
    { 0x2fc6, 0xf082, "tried", "iFi GO link 2 Max" },     /* 2026-12-23, DSD64 from a Mac, the DAC showing DSD */

    { 0x0644, 0x8043, "kernel", "TEAC UD-501, UD-501V2, UD-503, NT-503" },
    { 0x0644, 0x8044, "kernel", "Esoteric D-05X" },
    { 0x0644, 0x804a, "kernel", "TEAC UD-301" },
    { 0x0644, 0x806b, "kernel", "TEAC UD-701" },
    { 0x0d8c, 0x0316, "kernel", "Hegel HD12 DSD" },
    { 0x10cb, 0x0103, "kernel", "The Bit Opus #3" },
    { 0x139f, 0x5504, "kernel", "Nagra DAC" },
    { 0x154e, 0x1002, "kernel", "Denon DCD-1500RE" },
    { 0x154e, 0x1003, "kernel", "Denon DA-300USB" },
    { 0x154e, 0x3005, "kernel", "Marantz HD-DAC1" },
    { 0x154e, 0x3006, "kernel", "Marantz SA-14S1" },
    { 0x154e, 0x300b, "kernel", "Marantz SA-KI Ruby, SA-12" },
    { 0x16d0, 0x06b2, "kernel", "NuPrime DAC-10" },
    { 0x16d0, 0x06b4, "kernel", "NuPrime HD-AVP, HD-AVA" },
    { 0x16d0, 0x0733, "kernel", "Furutech ADL Stratos" },
    { 0x16d0, 0x09d8, "kernel", "NuPrime IDA-8" },
    { 0x16d0, 0x09db, "kernel", "NuPrime DAC-9" },
    { 0x16d0, 0x09dd, "kernel", "Encore mDSD" },
    { 0x16d0, 0x0ab1, "kernel", "PureAudio APA DAC" },
    { 0x16d0, 0xeca1, "kernel", "PureAudio Lotus DAC5, DAC5 SE, DAC5 Pro" },
    { 0x1852, 0x5062, "kernel", "Luxman D-08u" },
    { 0x1852, 0x5065, "kernel", "Luxman DA-06" },
    { 0x1db5, 0x0003, "kernel", "Bryston BDA3" },
    { 0x20b1, 0x3089, "kernel", "Mola-Mola DAC" },
    { 0x21b4, 0x0230, "kernel", "Ayre QB-9 Twenty" },
    { 0x21b4, 0x0232, "kernel", "Ayre QX-5 Twenty" },
    { 0x22e1, 0xca01, "kernel", "HDTA Serenade DSD" },
    { 0x249c, 0x9326, "kernel", "M2Tech Young MkIII" },
    { 0x2522, 0x0007, "kernel", "LH Labs Geek Out 1V5" },
    { 0x2522, 0x0009, "kernel", "LH Labs Geek Pulse X Infinity 2V0" },
    { 0x2522, 0x0012, "kernel", "LH Labs VI DAC Infinity" },
    { 0x2616, 0x0106, "kernel", "PS Audio NuWave DAC" },
    { 0x2622, 0x0041, "kernel", "Audiolab M-DAC+" },
    { 0x2622, 0x0061, "kernel", "LEAK Stereo 230" },
    { 0x262a, 0x9302, "kernel", "ddHiFi TC44C" },
    { 0x2772, 0x0230, "kernel", "Pro-Ject Pre Box S2 Digital" },
    { 0x278b, 0x5100, "kernel", "Rotel RC-1590" },
    { 0x27f7, 0x3002, "kernel", "Wyred 4 Sound DAC-2v2SE" },
    { 0x6b42, 0x0042, "kernel", "MSB Technology" },

    { 0x1511, 0, "kernel", "AURALiC" },
    { 0x21ed, 0, "kernel", "Accuphase" },
    { 0x22d9, 0, "kernel", "Oppo" },
    { 0x25ce, 0, "kernel", "Mytek" },
    { 0x2622, 0, "kernel", "IAG (Audiolab, LEAK and others)" },
    { 0x278b, 0, "kernel", "Rotel" },
    { 0x2972, 0, "kernel", "FiiO" },
    { 0x2ab6, 0, "kernel", "T+A" },
    { 0x2afd, 0, "kernel", "McIntosh" },
    { 0x2d87, 0, "kernel", "Cayin" },
    { 0x3336, 0, "kernel", "HEM" },
    { 0x3353, 0, "kernel", "Khadas" },
    { 0x35f4, 0, "kernel", "MSB Technology" },
    { 0xc502, 0, "kernel", "HiBy" },
};

const struct dop_dac *dop_dac_find(unsigned vendor, unsigned product)
{
    const struct dop_dac *maker = NULL;
    for (size_t i = 0; i < sizeof(DACS) / sizeof(DACS[0]); i++) {
        if (DACS[i].vendor != vendor) continue;
        if (DACS[i].product == product) return &DACS[i];
        if (DACS[i].product == 0) maker = &DACS[i];
    }
    return maker;
}
