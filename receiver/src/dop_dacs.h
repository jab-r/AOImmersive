#pragma once
/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/

/* USB DACs that are taken to play DSD sent as DoP, so that nobody has to say
 * it of them. Nothing can ask a DAC whether it takes DoP, and one that does
 * not plays it as noise; so a row is here on one of two grounds:
 *
 *   "tried"   it was heard to play DoP from this receiver;
 *   "kernel"  Linux gives it a DSD format of its own (sound/usb/quirks.c),
 *             from which DoP is inferred, not known.
 *
 * It matters where the DAC has no DSD format of its own to be given, which
 * is every DAC on a Mac; where it has one, that goes first. A receiver's
 * setting from a sender's page, and --dsd, go before the list both ways. */

struct dop_dac {
    unsigned    vendor, product;    /* product 0: every one of this maker */
    const char *by;                 /* "tried" or "kernel" */
    const char *what;
};

/* The row for these ids, an exact one before a maker's; NULL if there is none. */
const struct dop_dac *dop_dac_find(unsigned vendor, unsigned product);
