#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Measure what reaches a DAC's output, from a recording of it.

usage: dac_check.py tone FILE.wav [--hz F] [--rate HZ] [--seconds N] [--channels N] [--level DB]
       dac_check.py one RECORDING.wav [--hz F] [--channel N] [--skip S] [--csv FILE]
       dac_check.py two RECORDING.wav [--hz F] [--channels A,B] [--skip S] [--csv FILE]

tone  write a steady tone to play through the system
one   one DAC: how far the tone's timing wanders at its output
two   two DACs recorded together, one on each input of a recorder: the time
      between them, whether it stays, and what it does to their sum

Needs Python 3 and nothing else. The recording is a WAV file of 16, 24 or
32 bit integers. See docs/dac-check.md for how to record and what the
figures mean."""

import argparse
import array
import math
import struct
import sys
import wave

BLOCKS_A_SECOND = 10
SOUND_M_S = 343.0


def spoken_s(s):
    s = abs(s)
    if s < 1e-6:
        return '%.0f ns' % (s * 1e9)
    if s < 1e-3:
        return '%.1f us' % (s * 1e6)
    return '%.2f ms' % (s * 1e3)


def quantile(sorted_values, q):
    if not sorted_values:
        return 0.0
    return sorted_values[min(len(sorted_values) - 1, int(q * len(sorted_values)))]


# ---------------------------------------------------------------- tone

def cmd_tone(a, out=print):
    if a.rate % BLOCKS_A_SECOND or a.hz % BLOCKS_A_SECOND:
        sys.exit('the rate and the tone must be multiples of %d Hz' % BLOCKS_A_SECOND)
    if not 0 < a.hz < a.rate / 2:
        sys.exit('the tone must be below half the rate')
    peak = (2 ** 23 - 1) * 10 ** (a.level / 20.0)
    # One second holds a whole number of cycles, so it can be written again and again.
    second = bytearray()
    for i in range(a.rate):
        v = int(round(peak * math.cos(2 * math.pi * a.hz * i / a.rate)))
        second += struct.pack('<i', v)[:3] * a.channels
    with wave.open(a.file, 'wb') as w:
        w.setnchannels(a.channels)
        w.setsampwidth(3)
        w.setframerate(a.rate)
        for _ in range(a.seconds):
            w.writeframes(bytes(second))
    out('%s: %d Hz at %d dBFS, %d channel%s, 24 bits, %d Hz, %d s' % (
        a.file, a.hz, a.level, a.channels, '' if a.channels == 1 else 's', a.rate, a.seconds))


# ---------------------------------------------------------------- reading

def samples_of(raw, width):
    """The samples of some frames as an array of integers.

    Of 24 bits the upper 16 are taken, which is far more than a time needs."""
    if width == 2:
        s = array.array('h')
        s.frombytes(raw)
    elif width == 3:
        b = bytearray(len(raw) // 3 * 2)
        b[0::2] = raw[1::3]
        b[1::2] = raw[2::3]
        s = array.array('h')
        s.frombytes(bytes(b))
    elif width == 4:
        s = array.array('i')
        s.frombytes(raw)
    else:
        sys.exit('the recording has %d bits a sample; 16, 24 and 32 can be read' % (8 * width))
    if sys.byteorder == 'big':
        s.byteswap()
    return s


def phases(path, hz, channels, skip_s=0.0):
    """The tone's phase and size in each tenth of a second, for each channel asked.

    Returns the rate, and for each channel a list of (seconds, size), where
    seconds is how much later the tone is than one that began with the file,
    within one cycle, and size is its amplitude as a fraction of full scale."""
    try:
        w = wave.open(path, 'rb')
    except (wave.Error, EOFError) as e:
        sys.exit('%s: %s (a WAV file of integers is needed, not of floating point)' % (path, e))
    with w:
        rate, width, n_ch = w.getframerate(), w.getsampwidth(), w.getnchannels()
        if rate % BLOCKS_A_SECOND or hz % BLOCKS_A_SECOND:
            sys.exit('the rate and the tone must be multiples of %d Hz' % BLOCKS_A_SECOND)
        for c in channels:
            if not 0 <= c < n_ch:
                sys.exit('%s has %d channel%s, and channel %d was asked for' % (path, n_ch, '' if n_ch == 1 else 's', c + 1))
        block = rate // BLOCKS_A_SECOND
        # A block holds a whole number of cycles, so one table serves every block.
        cos_t = [math.cos(2 * math.pi * hz * i / rate) for i in range(block)]
        sin_t = [math.sin(2 * math.pi * hz * i / rate) for i in range(block)]
        full = float(2 ** (15 if width in (2, 3) else 31))
        w.readframes(int(skip_s * BLOCKS_A_SECOND) * block)
        found = [[] for _ in channels]
        while True:
            raw = w.readframes(block)
            if len(raw) < block * n_ch * width:
                break
            s = samples_of(raw, width)
            for k, c in enumerate(channels):
                x = s[c::n_ch]
                i_sum = sum(map(float.__mul__, cos_t, x))
                q_sum = sum(map(float.__mul__, sin_t, x))
                size = 2 * math.hypot(i_sum, q_sum) / block / full
                found[k].append((math.atan2(q_sum, i_sum) / (2 * math.pi * hz), size))
    return rate, found


def unwrapped(times, hz):
    """Times known within one cycle, made continuous."""
    cycle = 1.0 / hz
    result, turns, before = [], 0, None
    for t in times:
        if before is not None:
            if t - before > cycle / 2:
                turns -= 1
            elif before - t > cycle / 2:
                turns += 1
        before = t
        result.append(t + turns * cycle)
    return result


def line(values, step_s):
    """The straight line through evenly spaced values: (start, slope a second)."""
    n = len(values)
    if n < 2:
        return (values[0] if values else 0.0), 0.0
    mean_x = (n - 1) / 2.0
    mean_y = sum(values) / n
    sxx = sum((i - mean_x) ** 2 for i in range(n))
    sxy = sum((i - mean_x) * (v - mean_y) for i, v in enumerate(values))
    slope = sxy / sxx
    return mean_y - slope * mean_x, slope / step_s


def largest_change(values, over):
    """The largest difference between two values that are `over` steps apart."""
    if len(values) <= over:
        return 0.0
    return max(abs(values[i + over] - values[i]) for i in range(len(values) - over))


def heard(found, name):
    """Refuse a channel that has no tone to measure."""
    sizes = sorted(size for _, size in found)
    if not sizes:
        sys.exit('the recording is shorter than a tenth of a second')
    if quantile(sizes, 0.5) < 1e-4:
        sys.exit('%s has no tone of this frequency (below -80 dBFS): is it the right --hz and input?' % name)
    return 20 * math.log10(quantile(sizes, 0.5)), 20 * math.log10(max(sizes[0], 1e-9))


def write_csv(path, step_s, columns, names):
    with open(path, 'w') as f:
        f.write('seconds,' + ','.join(names) + '\n')
        for i in range(len(columns[0])):
            f.write('%.1f,' % (i * step_s) + ','.join('%.3f' % (c[i] * 1e6) for c in columns) + '\n')


# ---------------------------------------------------------------- one

def one_stats(times, hz):
    """Figures of one channel's tone: how far it is from a steady one."""
    step = 1.0 / BLOCKS_A_SECOND
    t = unwrapped(times, hz)
    start, slope = line(t, step)
    rest = [v - (start + slope * step * i) for i, v in enumerate(t)]
    ordered = sorted(abs(v) for v in rest)
    return {
        'seconds': len(t) * step,
        'ppm': -slope * 1e6,                     # a tone that comes earlier and earlier is fast
        'rms': math.sqrt(sum(v * v for v in rest) / len(rest)),
        'most': ordered[-1],
        'p99': quantile(ordered, 0.99),
        'in_1s': largest_change(rest, BLOCKS_A_SECOND),
        'in_10s': largest_change(rest, 10 * BLOCKS_A_SECOND),
        'rest': rest,
    }


def cmd_one(a, out=print):
    c = a.channel - 1
    rate, found = phases(a.file, a.hz, [c], a.skip)
    level, lowest = heard(found[0], 'channel %d' % a.channel)
    r = one_stats([t for t, _ in found[0]], a.hz)
    out('%s, channel %d: a tone of %d Hz at %.1f dBFS for %.0f s' % (a.file, a.channel, a.hz, level, r['seconds']))
    out('  speed against the recorder  %+.2f ppm' % r['ppm'])
    out('  away from a steady tone     rms %s, 99 in 100 under %s, most %s' % (
        spoken_s(r['rms']), spoken_s(r['p99']), spoken_s(r['most'])))
    out('  largest change              %s within 1 s, %s within 10 s' % (spoken_s(r['in_1s']), spoken_s(r['in_10s'])))
    if level - lowest > 3:
        out('  the tone fell to %.1f dBFS at some time: a gap, or a level that changed' % lowest)
    out('=> ' + one_verdict(r))
    if a.csv:
        write_csv(a.csv, 1.0 / BLOCKS_A_SECOND, [r['rest']], ['away_us'])
        out('   every tenth of a second is in ' + a.csv)


def one_verdict(r):
    mm = r['most'] * SOUND_M_S * 1e3
    if r['most'] < 2e-6:
        return 'steady: within %s, which is what recorders and DACs do by themselves' % spoken_s(r['most'])
    return 'the tone moves by up to %s against a steady one, the time sound takes for %.2f mm' % (spoken_s(r['most']), mm)


# ---------------------------------------------------------------- two

def two_stats(first, second, hz):
    """Figures of the time by which the second channel is later than the first."""
    step = 1.0 / BLOCKS_A_SECOND
    cycle = 1.0 / hz
    raw = [(b - a + cycle / 2) % cycle - cycle / 2 for a, b in zip(first, second)]
    d = unwrapped(raw, hz)
    start, slope = line(d, step)
    mean = sum(d) / len(d)
    ordered = sorted(d)
    rest = [v - (start + slope * step * i) for i, v in enumerate(d)]
    return {
        'seconds': len(d) * step,
        'mean': mean,
        'least': ordered[0],
        'most': ordered[-1],
        'drift': slope,                          # seconds a second
        'rms': math.sqrt(sum((v - mean) ** 2 for v in d) / len(d)),
        'rms_about_line': math.sqrt(sum(v * v for v in rest) / len(rest)),
        'in_1s': largest_change(d, BLOCKS_A_SECOND),
        'in_10s': largest_change(d, 10 * BLOCKS_A_SECOND),
        'between': d,
    }


def notch_hz(seconds):
    """Where two equal sounds this far apart first cancel."""
    return 1.0 / (2 * abs(seconds)) if seconds else float('inf')


def cmd_two(a, out=print):
    try:
        first, second = (int(v) - 1 for v in a.channels.split(','))
    except ValueError:
        sys.exit('--channels takes two numbers, such as 1,2')
    rate, found = phases(a.file, a.hz, [first, second], a.skip)
    levels = [heard(f, 'channel %d' % (c + 1))[0] for f, c in zip(found, (first, second))]
    r = two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], a.hz)
    out('%s: channel %d against channel %d, a tone of %d Hz at %.1f and %.1f dBFS for %.0f s' % (
        a.file, second + 1, first + 1, a.hz, levels[1], levels[0], r['seconds']))
    out('  channel %d is later by       %s on average, from %s to %s' % (
        second + 1, signed(r['mean']), signed(r['least']), signed(r['most'])))
    out('  it moves about that by      rms %s; %s within 1 s, %s within 10 s' % (
        spoken_s(r['rms']), spoken_s(r['in_1s']), spoken_s(r['in_10s'])))
    out('  and drifts by               %s a minute' % signed(r['drift'] * 60))
    worst = max(abs(r['least']), abs(r['most']))
    out('  as a distance               %.1f mm on average, %.1f mm at most' % (
        abs(r['mean']) * SOUND_M_S * 1e3, worst * SOUND_M_S * 1e3))
    out('  their sum first cancels at  %s on average, %s at worst' % (spoken_hz(notch_hz(r['mean'])), spoken_hz(notch_hz(worst))))
    out('=> ' + two_verdict(r, a.hz))
    if a.csv:
        write_csv(a.csv, 1.0 / BLOCKS_A_SECOND, [r['between']], ['later_us'])
        out('   every tenth of a second is in ' + a.csv)


def signed(s):
    return ('-' if s < 0 else '+') + spoken_s(s)


def spoken_hz(hz):
    if hz == float('inf'):
        return 'no frequency'
    if hz >= 1e5:
        return 'over 100 kHz'
    return '%.1f kHz' % (hz / 1e3) if hz >= 1000 else '%.0f Hz' % hz


def two_verdict(r, hz):
    span = r['most'] - r['least']
    said = []
    if abs(r['drift']) * 60 > 20e-6 and abs(r['drift']) * r['seconds'] > 0.6 * span:
        said.append('the two are not held together: one runs %.1f ppm faster than the other' % (abs(r['drift']) * 1e6))
    elif span < 20e-6:
        said.append('held together within %s' % spoken_s(span))
    else:
        said.append('held together, moving over %s' % spoken_s(span))
    said.append('a steady difference between two kinds of DAC is their own delay, not the network\'s')
    if span > 0.4 / hz:
        said.append('the difference came near half a cycle of the tone, so whole cycles may be miscounted: measure again with a lower --hz')
    return '; '.join(said)


# ---------------------------------------------------------------- main

def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, usage=argparse.SUPPRESS)
    sub = p.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('tone')
    s.add_argument('file')
    s.add_argument('--hz', type=int, default=1000)
    s.add_argument('--rate', type=int, default=48000)
    s.add_argument('--seconds', type=int, default=660)
    s.add_argument('--channels', type=int, default=2)
    s.add_argument('--level', type=float, default=-12.0, help='dBFS (-12)')
    s.set_defaults(run=cmd_tone)
    s = sub.add_parser('one')
    s.add_argument('file')
    s.add_argument('--hz', type=int, default=1000)
    s.add_argument('--channel', type=int, default=1)
    s.add_argument('--skip', type=float, default=0.0, help='leave out this many seconds of the beginning')
    s.add_argument('--csv', help='write the time of every tenth of a second here, in microseconds')
    s.set_defaults(run=cmd_one)
    s = sub.add_parser('two')
    s.add_argument('file')
    s.add_argument('--hz', type=int, default=1000)
    s.add_argument('--channels', default='1,2')
    s.add_argument('--skip', type=float, default=0.0)
    s.add_argument('--csv')
    s.set_defaults(run=cmd_two)
    a = p.parse_args(argv)
    a.run(a)


if __name__ == '__main__':
    main()
