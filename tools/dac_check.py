#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Measure what reaches a DAC's output, from a recording of it.

usage: dac_check.py tone FILE.wav [--hz F] [--low F] [--rate HZ] [--seconds N] [--channels N] [--level DB]
       dac_check.py one RECORDING.wav [--hz F] [--channel N] [--skip S] [--csv FILE] [--note TEXT]
       dac_check.py two RECORDING.wav... [--hz F] [--low F] [--channels A,B] [--skip S] [--csv FILE] [--note TEXT]

       dac_check.py quiet FILE.wav [--hz F] [--rate HZ] [--level DB]
       dac_check.py spurs RECORDING.wav... [--hz F] [--packets HZ] [--also HZ]... [--channel N] [--note TEXT]
       dac_check.py pan FILE.wav [--rate HZ]
       dac_check.py image RECORDING.wav [--channels A,B] [--csv FILE] [--note TEXT]

quiet write silence and then one tone that is away from the rate of packets
spurs what there is in an output at the rate of the packets and its
      multiples, in silence, under the tone and beside it
pan   write sounds that are placed between left and right, by level and
      by time, each made of tones from 40 Hz to 20 kHz
image where those sounds are at the outputs, against where they were made
tone  write a steady tone to play through the system, with a low one under
      it by which whole cycles and the polarity are told
one   one DAC: how far the tone's timing wanders at its output
two   two DACs recorded together, one on each input of a recorder: the time
      between them, whether it stays, and what it does to their sum; of
      several recordings, a table

Needs Python 3 and nothing else. The recording is a WAV file of 16, 24 or
32 bit integers. See docs/dac-check.md for how to record and what the
figures mean."""

import argparse
import array
import math
import struct
import sys
import time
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
    if a.low and (a.low % BLOCKS_A_SECOND or not 0 < a.low < a.hz):
        sys.exit('the low tone must be a multiple of %d Hz below the other; --low 0 leaves it out' % BLOCKS_A_SECOND)
    # With a low tone each has half, so that the two together reach the level.
    peak = (2 ** 23 - 1) * 10 ** (a.level / 20.0) / (2 if a.low else 1)
    # One second holds a whole number of cycles, so it can be written again and again.
    second = bytearray()
    for i in range(a.rate):
        v = peak * math.cos(2 * math.pi * a.hz * i / a.rate)
        if a.low:
            v += peak * math.cos(2 * math.pi * a.low * i / a.rate)
        v = int(round(v))
        second += struct.pack('<i', v)[:3] * a.channels
    with wave.open(a.file, 'wb') as w:
        w.setnchannels(a.channels)
        w.setsampwidth(3)
        w.setframerate(a.rate)
        for _ in range(a.seconds):
            w.writeframes(bytes(second))
    out('%s: %s, peaks at %d dBFS, %d channel%s, 24 bits, %d Hz, %d s' % (
        a.file, '%d Hz and %d Hz' % (a.hz, a.low) if a.low else '%d Hz' % a.hz,
        a.level, a.channels, '' if a.channels == 1 else 's', a.rate, a.seconds))


# ---------------------------------------------------------------- reading

def samples_of(raw, width, all_bits=False):
    """The samples of some frames as an array of integers.

    Of 24 bits the upper 16 are taken, which is far more than a time needs,
    unless all are asked for: then they come as the upper 24 of 32."""
    if width == 3 and all_bits:
        b = bytearray(len(raw) // 3 * 4)
        b[1::4] = raw[0::3]
        b[2::4] = raw[1::3]
        b[3::4] = raw[2::3]
        s = array.array('i')
        s.frombytes(bytes(b))
    elif width == 2:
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


def has_tone(found):
    sizes = sorted(size for _, size in found)
    return bool(sizes) and quantile(sizes, 0.5) >= 1e-4


def heard(found, name):
    """Refuse a channel that has no tone to measure."""
    sizes = sorted(size for _, size in found)
    if not sizes:
        sys.exit('the recording is shorter than a tenth of a second')
    if not has_tone(found):
        sys.exit('%s has no tone of this frequency (below -80 dBFS): is it the right --hz and input?' % name)
    return 20 * math.log10(quantile(sizes, 0.5)), 20 * math.log10(max(sizes[0], 1e-9))


def write_note(recording, note, lines):
    """Keep a report beside its recording, with what the user says of it."""
    path = recording + '.txt'
    with open(path, 'w') as f:
        f.write('%s\nmeasured %s\n\n%s\n' % (note, time.strftime('%Y-%m-%d %H:%M'), '\n'.join(lines)))
    return path


def noting(a, out):
    """What to print with, and what to call when all is printed."""
    if not a.note:
        return out, lambda: None
    lines = []

    def both(text):
        lines.append(text)
        out(text)
    return both, lambda: out('   kept in ' + write_note(a.file if isinstance(a.file, str) else a.file[0], a.note, lines))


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
    out, done = noting(a, out)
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
    done()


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


def resolve(r, low_r, hz, low_hz):
    """Count whole cycles and tell the polarity, by the low tone.

    The time between the channels is known within a cycle of each tone. A
    channel that is turned over is half a cycle away at both, which no one
    time between them explains, and that is how it is told."""
    cycle, low_cycle = 1.0 / hz, 1.0 / low_hz
    n = min(len(r['between']), len(low_r['between']), 100)
    fine = quantile(sorted(r['between'][:n]), 0.5)
    low = quantile(sorted(low_r['between'][:n]), 0.5)

    def fit(turned):
        f = fine - (cycle / 2 if turned else 0.0)
        c = low - (low_cycle / 2 if turned else 0.0)
        c = (c + low_cycle / 2) % low_cycle - low_cycle / 2
        cycles = round((c - f) / cycle)
        return abs(c - f - cycles * cycle), f + cycles * cycle - fine

    (left, shift), (left_turned, shift_turned) = fit(False), fit(True)
    r['turned'] = left_turned < left
    r['unsure'] = min(left, left_turned) > 0.15 * cycle
    r['within'] = low_cycle / 2
    move = shift_turned if r['turned'] else shift
    for k in ('mean', 'least', 'most'):
        r[k] += move
    r['between'] = [v + move for v in r['between']]


def two_of(path, a, first, second):
    """The figures of one recording of two channels."""
    rate, found = phases(path, a.hz, [first, second], a.skip)
    levels = [heard(f, 'channel %d' % (c + 1))[0] for f, c in zip(found, (first, second))]
    r = two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], a.hz)
    r['levels'] = levels
    r['turned'] = r['unsure'] = r['within'] = None
    if a.low and a.low < a.hz:
        rate, low = phases(path, a.low, [first, second], a.skip)
        if has_tone(low[0]) and has_tone(low[1]):
            resolve(r, two_stats([t for t, _ in low[0]], [t for t, _ in low[1]], a.low), a.hz, a.low)
    return r


def polarity(r):
    if r['turned'] is None:
        return 'not known'
    return ('turned over' if r['turned'] else 'the same') + (' (unsure)' if r['unsure'] else '')


def cmd_two(a, out=print):
    try:
        first, second = (int(v) - 1 for v in a.channels.split(','))
    except ValueError:
        sys.exit('--channels takes two numbers, such as 1,2')
    files = [a.file] if isinstance(a.file, str) else a.file
    if len(files) > 1:
        if a.csv or a.note:
            sys.exit('--csv and --note are for one recording')
        return two_table(a, files, first, second, out)
    a.file = files[0]
    out, done = noting(a, out)
    r = two_of(a.file, a, first, second)
    levels = r['levels']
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
    if r['turned'] is None:
        out('  polarity and whole cycles   not known: the recording has no %s' % ('tone of %d Hz' % a.low if a.low else 'low tone'))
    else:
        out('  polarity                    %s; whole cycles are counted, up to %s' % (polarity(r), spoken_s(r['within'])))
    out('=> ' + two_verdict(r, a.hz))
    if a.csv:
        write_csv(a.csv, 1.0 / BLOCKS_A_SECOND, [r['between']], ['later_us'])
        out('   every tenth of a second is in ' + a.csv)
    done()


def two_table(a, files, first, second, out):
    """Several recordings side by side: is the time between the DACs the same in each?"""
    width = max(len(f) for f in files)
    out('channel %d against channel %d, later by:' % (second + 1, first + 1))
    out('  %-*s  %11s  %11s  %11s  %9s  %12s  %s' % (width, '', 'on average', 'least', 'most', 'rms', 'a minute', 'polarity'))
    means = []
    for f in files:
        r = two_of(f, a, first, second)
        means.append(r['mean'])
        out('  %-*s  %11s  %11s  %11s  %9s  %12s  %s' % (
            width, f, signed(r['mean']), signed(r['least']), signed(r['most']),
            spoken_s(r['rms']), signed(r['drift'] * 60), polarity(r)))
    out('=> the averages of the %d recordings lie within %s of each other' % (len(files), spoken_s(max(means) - min(means))))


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
    if r.get('turned'):
        said.append('one of the two turns the signal over, which is a matter of the DACs or the cables and not of time')
    if r.get('unsure'):
        said.append('the two tones do not agree on one time, so the cycles and the polarity are a guess')
    if span > 0.4 / hz:
        said.append('the difference came near half a cycle of the tone, so whole cycles may be miscounted: measure again with a lower --hz')
    return '; '.join(said)


# ---------------------------------------------------------------- quiet and spurs

QUIET_SILENT_S = 20
QUIET_TONE_S = 40
SPUR_BESIDE = 40                       # the noise is taken this many hertz to each side
SPUR_STANDS_DB = 6.0                   # above the noise beside it, something is there
SPUR_SIDES = 5                         # how many multiples to each side of the tone are looked at


def cmd_quiet(a, out=print):
    if not 0 < a.hz < a.rate / 2:
        sys.exit('the tone must be below half the rate')
    peak = (2 ** 23 - 1) * 10 ** (a.level / 20.0)
    with wave.open(a.file, 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(3)
        w.setframerate(a.rate)
        w.writeframes(bytes(6 * a.rate * QUIET_SILENT_S))
        for s in range(QUIET_TONE_S):
            frames = bytearray()
            for i in range(s * a.rate, (s + 1) * a.rate):
                frames += struct.pack('<i', int(round(peak * math.sin(2 * math.pi * a.hz * i / a.rate))))[:3] * 2
            w.writeframes(bytes(frames))
    out('%s: %d s of silence, then %d s of %g Hz at %d dBFS, 2 channels, 24 bits, %d Hz' % (
        a.file, QUIET_SILENT_S, QUIET_TONE_S, a.hz, a.level, a.rate))


def spur_plan(rate, tone, packets, also):
    """The frequencies to look at: by themselves, and to each side of the tone."""
    top = min(0.45 * rate, 20000.0)
    alone, k = [], 1
    while k * packets <= top:
        alone.append(k * packets)
        k += 1
    alone += [f for f in also if f not in alone and 20 < f <= top]
    beside = []
    for step in [k * packets for k in range(1, SPUR_SIDES + 1)] + list(also):
        for f in (tone - step, tone + step):
            if 100 < f <= top and f not in beside:
                beside.append(f)
    near_tone = [f for f in alone if abs(f - tone) < 150]
    if near_tone:
        sys.exit('the tone of %g Hz is too near %g Hz, which is looked at: write and measure another, with --hz' % (tone, near_tone[0]))
    return sorted(alone), sorted(f for f in beside if all(abs(f - g) > 100 for g in alone))


def spur_listen(path, channel, tone, freqs):
    """For every tenth of a second: how large the tone is, and the power at each frequency.

    Each tenth is weighted towards its middle (a Hann window), so that the
    tone does not spill over the others. Sizes are of a sine against full scale."""
    try:
        w = wave.open(path, 'rb')
    except (wave.Error, EOFError) as e:
        sys.exit('%s: %s (a WAV file of integers is needed, not of floating point)' % (path, e))
    with w:
        rate, width, n_ch = w.getframerate(), w.getsampwidth(), w.getnchannels()
        if not 0 <= channel < n_ch:
            sys.exit('%s has %d channel%s, and channel %d was asked for' % (path, n_ch, '' if n_ch == 1 else 's', channel + 1))
        if width not in (2, 3, 4):
            sys.exit('the recording has %d bits a sample; 16, 24 and 32 can be read' % (8 * width))
        block = rate // BLOCKS_A_SECOND
        full = float(2 ** (15 if width == 2 else 31))
        hann = [0.5 - 0.5 * math.cos(2 * math.pi * i / block) for i in range(block)]
        every = [tone] + list(freqs)
        tables = [([h * math.cos(2 * math.pi * f * i / rate) for i, h in enumerate(hann)],
                   [h * math.sin(2 * math.pi * f * i / rate) for i, h in enumerate(hann)]) for f in every]
        unit = (4.0 / block / full) ** 2
        tones, powers = [], []
        while True:
            raw = w.readframes(block)
            if len(raw) < block * n_ch * width:
                break
            x = samples_of(raw, width, all_bits=True)[channel::n_ch]
            row = [(sum(map(float.__mul__, c, x)) ** 2 + sum(map(float.__mul__, s, x)) ** 2) * unit for c, s in tables]
            tones.append(row[0])
            powers.append(row[1:])
    return rate, tones, powers


def spur_stats(tones, powers, freqs):
    """The level at each frequency while the tone sounds and while it does not.

    Returns ({'silent': levels, 'tone': levels}, seconds of each, the tone's level),
    levels being a list of dB in the order of freqs, or None where there was no such time."""
    loud, soft = 10 ** (-40 / 10.0), 10 ** (-80 / 10.0)
    kinds = ['tone' if t > loud else 'silent' if t < soft else None for t in tones]
    # A tenth of a second counts only if those around it are of its kind: not where the tone begins or ends.
    steady = [k if k and all(kinds[j] == k for j in range(max(0, i - 2), min(len(kinds), i + 3))) else None
              for i, k in enumerate(kinds)]
    levels, seconds = {}, {}
    for kind in ('silent', 'tone'):
        rows = [p for p, k in zip(powers, steady) if k == kind]
        seconds[kind] = len(rows) / float(BLOCKS_A_SECOND)
        levels[kind] = [10 * math.log10(max(sum(r[i] for r in rows) / len(rows), 1e-30)) for i in range(len(freqs))] if rows else None
    in_tone = [t for t, k in zip(tones, steady) if k == 'tone']
    return levels, seconds, (10 * math.log10(sum(in_tone) / len(in_tone)) if in_tone else None)


def spurs_of(path, a):
    """One recording: for each kind of time and frequency, (level, noise beside it)."""
    channel = a.channel - 1
    with wave.open(path, 'rb') as w:
        rate = w.getframerate()
    alone, beside = spur_plan(rate, a.hz, a.packets, a.also or [])
    wanted = alone + beside
    freqs = []
    for f in wanted:
        freqs += [f, f - SPUR_BESIDE, f + SPUR_BESIDE]
    rate, tones, powers = spur_listen(path, channel, a.hz, freqs)
    levels, seconds, tone_db = spur_stats(tones, powers, freqs)
    found = {}
    for kind in ('silent', 'tone'):
        if levels[kind] is None:
            found[kind] = None
            continue
        v = levels[kind]
        # Of the two sides the quieter is the noise, as mains hum may lie on one of them.
        found[kind] = {f: (v[3 * i], min(v[3 * i + 1], v[3 * i + 2])) for i, f in enumerate(wanted)}
    return {'alone': alone, 'beside': beside, 'found': found, 'seconds': seconds, 'tone_db': tone_db}


def stands(pair):
    return pair[0] - pair[1] >= SPUR_STANDS_DB


def spur_cell(pair):
    return '%7.1f %s' % (pair[0], '*' if stands(pair) else ' ') if pair else '        -'


def cmd_spurs(a, out=print):
    files = [a.file] if isinstance(a.file, str) else a.file
    if len(files) > 1 and a.note:
        sys.exit('--note is for one recording')
    a.file = files[0]
    out, done = noting(a, out)
    results = [spurs_of(f, a) for f in files]
    for f, r in zip(files, results):
        said = ['%.0f s of silence' % r['seconds']['silent'] if r['found']['silent'] else 'no silence']
        said.append('%.0f s of the tone of %g Hz at %.1f dBFS' % (r['seconds']['tone'], a.hz, r['tone_db']) if r['found']['tone'] else 'no tone of %g Hz' % a.hz)
        out('%s, channel %d: %s' % (f, a.channel, ', '.join(said)))
        if not r['found']['silent'] and not r['found']['tone']:
            sys.exit('%s has neither silence nor the tone: is it the right --hz and input?' % f)
    r = results[0]
    out('levels in dBFS, as of a sine, in a band of 15 Hz; * stands out of the noise %d Hz to each side by %d dB or more' % (SPUR_BESIDE, SPUR_STANDS_DB))
    if len(files) == 1:
        silent, tone = r['found']['silent'], r['found']['tone']
        out('at the rate of the packets, %g a second, and its multiples%s:' % (a.packets, ', and at ' + ', '.join('%g Hz' % f for f in a.also) if a.also else ''))
        out('  %9s   %-21s %-21s' % ('', 'in silence   noise', 'under the tone  noise'))
        for f in r['alone']:
            out('  %6g Hz   %s %7s      %s %7s' % (
                f, spur_cell(silent and silent[f]), '%.1f' % silent[f][1] if silent else '-',
                spur_cell(tone and tone[f]), '%.1f' % tone[f][1] if tone else '-'))
        if tone:
            out('beside the tone, at that many hertz from it, against the tone (dBc):')
            for f in r['beside']:
                out('  %6g Hz   %s %7.1f noise' % (f, spur_cell((tone[f][0] - r['tone_db'], tone[f][1] - r['tone_db'])), tone[f][1] - r['tone_db']))
    else:
        for kind, title in (('silent', 'in silence'), ('tone', 'under the tone')):
            if not any(x['found'][kind] for x in results):
                continue
            out('%s, at the rate of the packets and its multiples; one column for each recording:' % title)
            for f in r['alone']:
                out('  %6g Hz   %s' % (f, '  '.join(spur_cell(x['found'][kind] and x['found'][kind][f]) for x in results)))
        if any(x['found']['tone'] for x in results):
            out('beside the tone, against the tone (dBc):')
            for f in r['beside']:
                out('  %6g Hz   %s' % (f, '  '.join(
                    spur_cell((x['found']['tone'][f][0] - x['tone_db'], x['found']['tone'][f][1] - x['tone_db']) if x['found']['tone'] else None)
                    for x in results)))
    for f, x in zip(files, results):
        out('=> ' + (f + ': ' if len(files) > 1 else '') + spur_verdict(x))
    done()


def spur_verdict(r):
    out_of = []
    for kind, name in (('silent', 'in silence'), ('tone', 'under the tone')):
        found = r['found'][kind]
        if not found:
            continue
        for f in r['alone'] + (r['beside'] if kind == 'tone' else []):
            if stands(found[f]):
                out_of.append((found[f][0] - found[f][1], f, found[f][0], name if f in r['alone'] else 'beside the tone'))
    floors = [pair[1] for kind in ('silent', 'tone') if r['found'][kind] for pair in r['found'][kind].values()]
    if not out_of:
        return 'nothing stands out of the noise, which is at %.0f dBFS at its highest: what there may be is below that' % max(floors)
    out_of.sort(reverse=True)
    above, f, level, where = out_of[0]
    return '%d stand%s out of the noise; the strongest is at %g Hz %s, %.1f dBFS, %.0f dB above the noise beside it' % (
        len(out_of), 's' if len(out_of) == 1 else '', f, where, level, above)


# ---------------------------------------------------------------- pan and image

# Every tone is a multiple of ten hertz, so a tenth of a second holds whole cycles of all.
PAN_TONES = (40, 50, 60, 80, 100, 130, 160, 200, 250, 320, 400, 500, 630, 800, 1000, 1250, 1600,
             2000, 2500, 3150, 4000, 5000, 6300, 8000, 10000, 12500, 16000, 20000)
PAN_LEVELS_DB = (-12.0, -6.0, -3.0, -1.0, 1.0, 3.0, 6.0, 12.0)      # the second channel against the first
PAN_TIMES_S = (-500e-6, -200e-6, -100e-6, -50e-6, -20e-6, 20e-6, 50e-6, 100e-6, 200e-6, 500e-6)
PAN_LEAD_S = 3                         # silence before the first sound
PAN_EACH_S = 8                         # each sound lasts this long
PAN_EDGE_S = 1.5                       # and this much of its beginning and end is not measured
PAN_PEAK_DB = -12.0                    # of the sound in the middle; the loudest reaches 6 dB more
SPEAKERS_AT_DEG = 30.0


def pan_plan():
    """The sounds in their order: (kind, level in dB, time in s), of the second channel against the first."""
    plan = [('middle', 0.0, 0.0), ('first only', None, 0.0), ('second only', None, 0.0)]
    plan += [('level', db, 0.0) for db in PAN_LEVELS_DB]
    plan += [('time', 0.0, t) for t in PAN_TIMES_S]
    return plan + [('middle', 0.0, 0.0)]


def pan_start(k):
    """Each tone begins somewhere else in its cycle, so that their peaks do not all meet."""
    return 2 * math.pi * ((k * k * 0.6180339887) % 1.0)


def pan_tones(rate):
    return [f for f in PAN_TONES if f < 0.45 * rate]


def pan_block(kind, level_db, time_s, channel, rate, later_s=0.0, gain=1.0, turned=False):
    """A tenth of a second of one sound in one channel, as fractions of the middle sound's peak.

    later_s, gain and turned are what a system does to the channel, for the tests."""
    if kind in ('first only', 'second only'):
        g = 1.0 if (kind == 'second only') == (channel == 1) else 0.0
    else:
        g = 10 ** ((level_db if channel == 1 else -level_db) / 40.0)
    g *= -gain if turned else gain
    t = later_s + (time_s / 2 if channel == 1 else -time_s / 2)
    n = rate // BLOCKS_A_SECOND
    block = [0.0] * n
    if g:
        for k, f in enumerate(pan_tones(rate)):
            w, start = 2 * math.pi * f / rate, pan_start(k) - 2 * math.pi * f * t
            for i in range(n):
                block[i] += g * math.cos(w * i + start)
    return block


def pan_scale(rate):
    """What to multiply a block by, for the middle sound to peak at PAN_PEAK_DB of 24 bits."""
    middle = pan_block('middle', 0.0, 0.0, 0, rate)
    return (2 ** 23 - 1) * 10 ** (PAN_PEAK_DB / 20.0) / max(abs(v) for v in middle)


def pan_write(path, rate, system=((0.0, 1.0, False), (0.0, 1.0, False)), lead_s=PAN_LEAD_S):
    """Write the sounds; `system` gives for each channel what a system does to it."""
    scale = pan_scale(rate)
    with wave.open(path, 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(3)
        w.setframerate(rate)
        w.writeframes(bytes(6 * int(lead_s * rate)))
        for kind, level_db, time_s in pan_plan():
            both = [pan_block(kind, level_db, time_s, c, rate, *system[c]) for c in (0, 1)]
            frames = bytearray()
            for a, b in zip(*both):
                frames += struct.pack('<i', int(round(a * scale)))[:3] + struct.pack('<i', int(round(b * scale)))[:3]
            for _ in range(int(PAN_EACH_S * BLOCKS_A_SECOND)):
                w.writeframes(bytes(frames))


def cmd_pan(a, out=print):
    if a.rate % BLOCKS_A_SECOND:
        sys.exit('the rate must be a multiple of %d Hz' % BLOCKS_A_SECOND)
    pan_write(a.file, a.rate)
    tones = pan_tones(a.rate)
    out('%s: %d sounds of %d s, each of %d tones from %d Hz to %d Hz, 2 channels, 24 bits, %d Hz, %d s' % (
        a.file, len(pan_plan()), PAN_EACH_S, len(tones), tones[0], tones[-1], a.rate,
        PAN_LEAD_S + PAN_EACH_S * len(pan_plan())))
    out('  the middle sound peaks at %d dBFS and the loudest at %d dBFS' % (PAN_PEAK_DB, PAN_PEAK_DB + 6))


def pan_listen(path, first, second):
    """What the tones are in each sound of a recording: for each sound and tone,
    (the second channel as a complex part of the first, size of first, size of second)."""
    try:
        w = wave.open(path, 'rb')
    except (wave.Error, EOFError) as e:
        sys.exit('%s: %s (a WAV file of integers is needed, not of floating point)' % (path, e))
    with w:
        rate, width, n_ch = w.getframerate(), w.getsampwidth(), w.getnchannels()
        if rate % BLOCKS_A_SECOND:
            sys.exit('the recording\'s rate must be a multiple of %d Hz' % BLOCKS_A_SECOND)
        for c in (first, second):
            if not 0 <= c < n_ch:
                sys.exit('%s has %d channel%s, and channel %d was asked for' % (path, n_ch, '' if n_ch == 1 else 's', c + 1))
        block = rate // BLOCKS_A_SECOND
        full = float(2 ** (15 if width in (2, 3) else 31))
        # Where the first sound begins: the first tenth of a second that is loud.
        peaks = []
        while True:
            raw = w.readframes(block)
            if len(raw) < block * n_ch * width:
                break
            s = samples_of(raw, width)
            peaks.append(max(max(s[first::n_ch]), -min(s[first::n_ch]), max(s[second::n_ch]), -min(s[second::n_ch])))
        loud = max(peaks) if peaks else 0
        if loud < 1e-3 * full:
            sys.exit('%s is silent' % path)
        begins = next(i for i, v in enumerate(peaks) if v > 0.1 * loud)
        plan = pan_plan()
        each, edge = int(PAN_EACH_S * BLOCKS_A_SECOND), int(PAN_EDGE_S * BLOCKS_A_SECOND)
        if begins + each * len(plan) - edge > len(peaks):
            sys.exit('%s ends before the sounds do: they begin %.1f s into it and last %d s' % (
                path, begins / BLOCKS_A_SECOND, PAN_EACH_S * len(plan)))
        tones = pan_tones(rate)
        tables = [([math.cos(2 * math.pi * f * i / rate) for i in range(block)],
                   [math.sin(2 * math.pi * f * i / rate) for i in range(block)]) for f in tones]
        heard_all = []
        for n in range(len(plan)):
            w.setpos((begins + n * each + edge) * block)
            cross = [0j] * len(tones)
            size = [[0.0] * len(tones), [0.0] * len(tones)]
            for _ in range(each - 2 * edge):
                s = samples_of(w.readframes(block), width)
                x, y = s[first::n_ch], s[second::n_ch]
                for k, (cos_t, sin_t) in enumerate(tables):
                    a = complex(sum(map(float.__mul__, cos_t, x)), sum(map(float.__mul__, sin_t, x)))
                    b = complex(sum(map(float.__mul__, cos_t, y)), sum(map(float.__mul__, sin_t, y)))
                    cross[k] += b * a.conjugate()
                    size[0][k] += abs(a) ** 2
                    size[1][k] += abs(b) ** 2
            unit = 2.0 / block / full / math.sqrt(each - 2 * edge)
            heard_all.append([(cross[k] / size[0][k] if size[0][k] else 0j,
                               math.sqrt(size[0][k]) * unit, math.sqrt(size[1][k]) * unit) for k in range(len(tones))])
    return rate, tones, begins / BLOCKS_A_SECOND, heard_all


def times_of(tones, parts, turned=False):
    """The time by which the second channel is later at each tone, from its
    part of the first. A time is known within a cycle; the lowest tone's is
    taken as it is, and each next one is the nearest to the one before."""
    times, before = [], None
    for f, part in zip(tones, parts):
        angle = math.atan2(part.imag, part.real) + (math.pi if turned else 0.0)
        t = angle / (2 * math.pi * f)
        if before is None:
            t = (t + 0.5 / f) % (1.0 / f) - 0.5 / f
        else:
            t += round((before - t) * f) / f
        times.append(t)
        before = t
    return times


def middle_of(values):
    return quantile(sorted(values), 0.5)


def db(ratio):
    return 20 * math.log10(max(ratio, 1e-9))


def place(level_db):
    """Where a sound is between two speakers by its levels: -1 the first, +1 the second."""
    return math.tanh(level_db * math.log(10) / 40.0)


def degrees(position):
    """The same as an angle, by the law of tangents, for speakers SPEAKERS_AT_DEG to each side."""
    return math.degrees(math.atan(position * math.tan(math.radians(SPEAKERS_AT_DEG))))


def image_stats(tones, heard_all):
    """What the system does by itself, and each sound against what it was made as."""
    plan = pan_plan()
    mid = [i for i, p in enumerate(plan) if p[0] == 'middle']
    own = [part for part, _, _ in heard_all[mid[0]]]
    straight, over = times_of(tones, own), times_of(tones, own, turned=True)
    turned = max(over) - min(over) < max(straight) - min(straight)
    own_times = over if turned else straight
    own_levels = [db(abs(part)) for part in own]
    last = [part for part, _, _ in heard_all[mid[-1]]]
    last_times = times_of(tones, [b / a for a, b in zip(own, last)])
    r = {
        'turned': turned, 'own_levels': own_levels, 'own_times': own_times,
        'moved_db': middle_of([db(abs(b)) - db(abs(a)) for a, b in zip(own, last)]),
        'moved_s': middle_of(last_times),
        'sounds': [], 'leak': {},
    }
    for i, (kind, level_db, time_s) in enumerate(plan):
        if kind == 'first only':
            r['leak']['second'] = [db(b / a) if a else 0.0 for _, a, b in heard_all[i]]
        elif kind == 'second only':
            r['leak']['first'] = [db(a / b) if b else 0.0 for _, a, b in heard_all[i]]
        elif kind in ('level', 'time'):
            parts = [part / base for (part, _, _), base in zip(heard_all[i], own)]
            r['sounds'].append({'kind': kind, 'made_db': level_db, 'made_s': time_s,
                                'levels': [db(abs(p)) for p in parts], 'times': times_of(tones, parts)})
    return r


def mid_band(tones, values):
    """Of the tones from 200 Hz to 10 kHz, where DACs' own filters and couplings count least."""
    return [v for f, v in zip(tones, values) if 200 <= f <= 10000]


def cmd_image(a, out=print):
    try:
        first, second = (int(v) - 1 for v in a.channels.split(','))
    except ValueError:
        sys.exit('--channels takes two numbers, such as 1,2')
    out, done = noting(a, out)
    rate, tones, begins, heard_all = pan_listen(a.file, first, second)
    r = image_stats(tones, heard_all)
    plan = pan_plan()
    only_first = heard_all[[p[0] for p in plan].index('first only')]
    if middle_of(r['leak']['second']) > -20 or middle_of(r['leak']['first']) > -20:
        out('%s: the sounds were not found where they should be, %.1f s into the recording.' % (a.file, begins))
        out('  Where only one channel should sound, both do. Record from before the file begins to after it ends,')
        out('  and see that nothing else plays and that the two inputs are the two outputs.')
        sys.exit(1)
    out('%s: channel %d against channel %d, %d tones from %d Hz to %d Hz, beginning %.1f s into the recording' % (
        a.file, second + 1, first + 1, len(tones), tones[0], tones[-1], begins))
    out('the two outputs by themselves, with the sound in the middle:')
    out('  %8s  %10s  %10s' % ('tone', 'level', 'later by'))
    for f, level, t in zip(tones, r['own_levels'], r['own_times']):
        out('  %5d Hz  %+7.2f dB  %10s' % (f, level, signed(t)))
    levels, times = mid_band(tones, r['own_levels']), mid_band(tones, r['own_times'])
    out('  from 200 Hz to 10 kHz: level %+.2f dB, within %.2f dB; later by %s, within %s; polarity %s' % (
        middle_of(levels), max(levels) - min(levels), signed(middle_of(times)), spoken_s(max(times) - min(times)),
        'turned over' if r['turned'] else 'the same'))
    out('  from the first sound to the last they moved by %+.2f dB and %s' % (r['moved_db'], signed(r['moved_s'])))
    out('  with the sound in one only, the other has at most %.0f dB of it (channel %d) and %.0f dB (channel %d)' % (
        max(r['leak']['second']), second + 1, max(r['leak']['first']), first + 1))
    out('a sound placed by level, against the middle:')
    out('  %9s  %10s  %19s  %9s  %9s' % ('made', 'measured', 'across the tones', 'place', 'measured'))
    worst_db = worst_deg = worst_s = 0.0
    for sound in r['sounds']:
        if sound['kind'] != 'level':
            continue
        got = middle_of(sound['levels'])
        worst_db = max(worst_db, max(abs(v - sound['made_db']) for v in sound['levels']))
        worst_deg = max(worst_deg, max(abs(degrees(place(v)) - degrees(place(sound['made_db']))) for v in sound['levels']))
        out('  %+6.1f dB  %+7.2f dB  %+7.2f to %+6.2f dB  %+6.1f deg  %+6.1f deg' % (
            sound['made_db'], got, min(sound['levels']), max(sound['levels']),
            degrees(place(sound['made_db'])), degrees(place(got))))
    out('a sound placed by time, against the middle:')
    out('  %10s  %10s  %24s' % ('made', 'measured', 'across the tones'))
    for sound in r['sounds']:
        if sound['kind'] != 'time':
            continue
        worst_s = max(worst_s, max(abs(v - sound['made_s']) for v in sound['times']))
        out('  %10s  %10s  %10s to %10s' % (signed(sound['made_s']), signed(middle_of(sound['times'])),
                                           signed(min(sound['times'])), signed(max(sound['times']))))
    out('=> at every tone a sound is where it was made within %.2f dB, which is %.2f degrees between speakers %d degrees to each side, and within %s' % (
        worst_db, worst_deg, SPEAKERS_AT_DEG, spoken_s(worst_s)))
    out('   what the two outputs differ by with the sound in the middle is the DACs\' and the inputs\' own, and what a level control or the position of a speaker sets right')
    if a.csv:
        with open(a.csv, 'w') as f:
            f.write('sound,made_db,made_us,hz,level_db,later_us\n')
            for hz, level, t in zip(tones, r['own_levels'], r['own_times']):
                f.write('middle,0,0,%d,%.3f,%.3f\n' % (hz, level, t * 1e6))
            for sound in r['sounds']:
                for hz, level, t in zip(tones, sound['levels'], sound['times']):
                    f.write('%s,%.1f,%.1f,%d,%.3f,%.3f\n' % (sound['kind'], sound['made_db'], sound['made_s'] * 1e6, hz, level, t * 1e6))
        out('   every tone of every sound is in ' + a.csv)
    done()


# ---------------------------------------------------------------- main

def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, usage=argparse.SUPPRESS)
    sub = p.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('tone')
    s.add_argument('file')
    s.add_argument('--hz', type=int, default=1000)
    s.add_argument('--low', type=int, default=100, help='a second, low tone under it (100); 0 for none')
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
    s.add_argument('--note', help='keep the report in RECORDING.wav.txt, with these words about it')
    s.set_defaults(run=cmd_one)
    s = sub.add_parser('two')
    s.add_argument('file', nargs='+')
    s.add_argument('--hz', type=int, default=1000)
    s.add_argument('--low', type=int, default=100, help='the low tone by which cycles and polarity are told (100); 0 for none')
    s.add_argument('--channels', default='1,2')
    s.add_argument('--skip', type=float, default=0.0)
    s.add_argument('--csv')
    s.add_argument('--note')
    s.set_defaults(run=cmd_two)
    s = sub.add_parser('quiet')
    s.add_argument('file')
    s.add_argument('--hz', type=float, default=5200.0)
    s.add_argument('--rate', type=int, default=48000)
    s.add_argument('--level', type=float, default=-12.0)
    s.set_defaults(run=cmd_quiet)
    s = sub.add_parser('spurs')
    s.add_argument('file', nargs='+')
    s.add_argument('--hz', type=float, default=5200.0, help='the tone of the file (5200)')
    s.add_argument('--packets', type=float, default=1000.0, help='how many packets a second the stream has (1000)')
    s.add_argument('--also', type=float, action='append', help='another frequency to look at, such as 8000 for USB; may be given again')
    s.add_argument('--channel', type=int, default=1)
    s.add_argument('--note')
    s.set_defaults(run=cmd_spurs)
    s = sub.add_parser('pan')
    s.add_argument('file')
    s.add_argument('--rate', type=int, default=48000)
    s.set_defaults(run=cmd_pan)
    s = sub.add_parser('image')
    s.add_argument('file')
    s.add_argument('--channels', default='1,2')
    s.add_argument('--csv', help='write the level and the time of every tone of every sound here')
    s.add_argument('--note')
    s.set_defaults(run=cmd_image)
    a = p.parse_args(argv)
    a.run(a)


if __name__ == '__main__':
    main()
