#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""dac_check.py against recordings that are made here, whose figures are known."""

import math
import os
import struct
import sys
import tempfile
import wave

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import dac_check as dc

failures = 0


def check(ok, what, value=''):
    global failures
    print('%-74s %s  %s' % (what, value, 'ok' if ok else 'FAIL'))
    failures += not ok


def near(a, b, by):
    return abs(a - b) <= by


def recording(path, later, seconds=30, rate=48000, hz=1000, width=3, level=0.25):
    """A file of one channel for each function of `later`, which gives the
    seconds by which that channel's tone is late at a time."""
    full = 2 ** (8 * width - 1) - 1
    with wave.open(path, 'wb') as w:
        w.setnchannels(len(later))
        w.setsampwidth(width)
        w.setframerate(rate)
        for s in range(seconds * 10):
            frames = bytearray()
            for i in range(s * rate // 10, (s + 1) * rate // 10):
                t = i / rate
                for f in later:
                    v = int(round(full * level * math.cos(2 * math.pi * hz * (t - f(t)))))
                    frames += struct.pack('<i', v)[:width]
            w.writeframes(bytes(frames))


def said(run, argv):
    lines = []
    a = argv
    run(a, lines.append)
    return '\n'.join(lines)


class Args:
    def __init__(self, **kw):
        self.hz, self.skip, self.csv, self.channel, self.channels = 1000, 0.0, None, 1, '1,2'
        self.__dict__.update(kw)


with tempfile.TemporaryDirectory() as tmp:
    f = os.path.join(tmp, 'r.wav')

    # Two DACs a steady 37 us apart.
    recording(f, [lambda t: 0.0, lambda t: 37e-6])
    rate, found = dc.phases(f, 1000, [0, 1])
    r = dc.two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], 1000)
    check(near(r['mean'], 37e-6, 0.2e-6), 'two channels 37 us apart are found so', dc.spoken_s(r['mean']))
    check(r['most'] - r['least'] < 0.5e-6, 'and steady', dc.spoken_s(r['most'] - r['least']))
    check(near(dc.notch_hz(r['mean']), 13514, 100), 'their sum first cancels near 13.5 kHz', '%.0f' % dc.notch_hz(r['mean']))
    check('held together within' in dc.two_verdict(r, 1000), 'and they are said to be held together')
    check(near(20 * math.log10(found[0][5][1]), -12.04, 0.1), 'a tone at a quarter of full scale is -12 dBFS', '%.2f' % (20 * math.log10(found[0][5][1])))

    # The other way round, and 16 and 32 bits.
    for width in (2, 4):
        recording(f, [lambda t: 0.0, lambda t: -120e-6], seconds=5, width=width)
        rate, found = dc.phases(f, 1000, [0, 1])
        r = dc.two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], 1000)
        check(near(r['mean'], -120e-6, 0.5e-6), '%d bits: a channel that is 120 us early' % (8 * width), dc.spoken_s(r['mean']))

    # Two DACs that nothing holds together: 20 ppm apart, through several cycles of the tone.
    recording(f, [lambda t: 0.0, lambda t: 20e-6 * t], seconds=120)
    rate, found = dc.phases(f, 1000, [0, 1])
    r = dc.two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], 1000)
    check(near(r['drift'] * 1e6, 20.0, 0.05), 'a DAC 20 ppm slower drifts 1.2 ms a minute', dc.spoken_s(r['drift'] * 60))
    check(near(r['most'] - r['least'], 2.4e-3, 5e-6), 'over two minutes 2.4 ms, counted through whole cycles', dc.spoken_s(r['most'] - r['least']))
    check('not held together' in dc.two_verdict(r, 1000), 'and they are said not to be held together')

    # Held together but wandering: 50 us to and fro every 20 s.
    recording(f, [lambda t: 0.0, lambda t: 100e-6 + 50e-6 * math.sin(2 * math.pi * t / 20)], seconds=60)
    rate, found = dc.phases(f, 1000, [0, 1])
    r = dc.two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], 1000)
    check(near(r['mean'], 100e-6, 1e-6), 'a wandering channel: 100 us on average', dc.spoken_s(r['mean']))
    check(near(r['most'] - r['least'], 100e-6, 1e-6), 'over 100 us', dc.spoken_s(r['most'] - r['least']))
    check(near(r['rms'], 50e-6 / math.sqrt(2), 1e-6), 'rms 35 us', dc.spoken_s(r['rms']))
    v = dc.two_verdict(r, 1000)
    check('held together, moving over' in v and 'not held' not in v, 'and it is said to be held together, moving')

    # A recorder whose clock differs from both DACs' changes nothing between them.
    recording(f, [lambda t: 35e-6 * t, lambda t: 35e-6 * t + 10e-6], seconds=30)
    rate, found = dc.phases(f, 1000, [0, 1])
    r = dc.two_stats([t for t, _ in found[0]], [t for t, _ in found[1]], 1000)
    check(near(r['mean'], 10e-6, 0.2e-6) and abs(r['drift']) < 1e-9, 'the recorder\'s own speed does not count', dc.spoken_s(r['mean']))

    # One DAC: 35 ppm slow against the recorder, and a wander of 5 us every 8 s.
    recording(f, [lambda t: 35e-6 * t + 5e-6 * math.sin(2 * math.pi * t / 8)], seconds=64)
    rate, found = dc.phases(f, 1000, [0])
    r = dc.one_stats([t for t, _ in found[0]], 1000)
    check(near(r['ppm'], -35.0, 0.1), 'one DAC 35 ppm slow', '%.2f ppm' % r['ppm'])
    check(near(r['most'], 5e-6, 0.6e-6), 'wandering by about 5 us, the line through it taking a little', dc.spoken_s(r['most']))
    check(near(r['rms'], 5e-6 / math.sqrt(2), 0.2e-6), 'rms 3.5 us', dc.spoken_s(r['rms']))
    check(near(r['in_1s'], 2 * 5e-6 * math.sin(math.pi / 8), 0.3e-6), 'by 3.8 us within a second', dc.spoken_s(r['in_1s']))

    # A steady one is called steady.
    recording(f, [lambda t: -12e-6 * t], seconds=20)
    rate, found = dc.phases(f, 1000, [0])
    r = dc.one_stats([t for t, _ in found[0]], 1000)
    check(r['most'] < 0.1e-6 and dc.one_verdict(r).startswith('steady'), 'a steady tone is called steady', dc.spoken_s(r['most']))

    # The reports, the table, and a tone of another frequency and rate.
    recording(f, [lambda t: 0.0, lambda t: 250e-6], seconds=5, rate=44100, hz=100)
    csv = os.path.join(tmp, 'r.csv')
    text = said(dc.cmd_two, Args(file=f, hz=100, csv=csv))
    check('+250.0 us on average' in text and '2.0 kHz on average' in text, '100 Hz at 44.1 kHz: 250 us, cancelling at 2 kHz')
    rows = open(csv).read().split('\n')
    check(rows[0] == 'seconds,later_us' and near(float(rows[3].split(',')[1]), 250.0, 0.5), 'the table has it for every tenth of a second', rows[3])
    text = said(dc.cmd_one, Args(file=f, hz=100, channel=2))
    check('channel 2' in text and '=> steady' in text, 'one channel of it is reported')

    # The tone that the tool writes is a steady one at its level.
    t = os.path.join(tmp, 't.wav')
    dc.cmd_tone(Args(file=t, hz=1000, rate=48000, seconds=3, channels=2, level=-12.0), lambda s: None)
    rate, found = dc.phases(t, 1000, [0, 1])
    r = dc.two_stats([v for v, _ in found[0]], [v for v, _ in found[1]], 1000)
    check(len(found[0]) == 30 and abs(r['mean']) < 1e-9, 'the written tone is the same in both channels')
    check(near(20 * math.log10(found[1][0][1]), -12.0, 0.05), 'at -12 dBFS', '%.2f' % (20 * math.log10(found[1][0][1])))

    # What cannot be measured is refused.
    recording(f, [lambda t: 0.0], seconds=2, level=0.0)
    for what, run, args in (('silence', dc.cmd_one, Args(file=f)), ('a channel that is not there', dc.cmd_two, Args(file=f))):
        try:
            run(args, lambda s: None)
            check(False, what + ' is refused')
        except SystemExit as e:
            check(isinstance(e.code, str), what + ' is refused', e.code[:40])

print('ALL PASS' if not failures else '%d FAILED' % failures)
sys.exit(1 if failures else 0)
