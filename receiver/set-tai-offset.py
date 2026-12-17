#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Tell the kernel how far TAI is ahead of UTC, so that CLOCK_TAI is PTP time.

usage: sudo ./set-tai-offset.py [SECONDS]     default 37, right since 2017
       ./set-tai-offset.py show

It lasts until the next boot. 64-bit Linux only."""

import ctypes
import os
import struct
import sys

ADJ_TAI = 0x80
libc = ctypes.CDLL(None, use_errno=True)


def adjtimex(modes=0, constant=0):
    t = ctypes.create_string_buffer(208)    # struct timex
    struct.pack_into("I", t, 0, modes)
    struct.pack_into("q", t, 48, constant)
    if libc.adjtimex(t) < 0:
        sys.exit("adjtimex: " + os.strerror(ctypes.get_errno()))
    return struct.unpack_from("i", t, 160)[0]


arg = sys.argv[1] if len(sys.argv) > 1 else "37"
if arg != "show":
    if not arg.isdigit():
        sys.exit(__doc__)
    adjtimex(ADJ_TAI, int(arg))
print("TAI offset:", adjtimex())
