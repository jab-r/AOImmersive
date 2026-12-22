#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""dac_check.py against recordings that are made here, whose figures are known."""

import math
import os
import random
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


def recording(path, later, seconds=30, rate=48000, hz=1000, width=3, level=0.25, low=0, turned=()):
    """A file of one channel for each function of `later`, which gives the
    seconds by which that channel's tone is late at a time. With `low` there
    is a second tone under it, and the channels in `turned` are turned over."""
    full = 2 ** (8 * width - 1) - 1
    with wave.open(path, 'wb') as w:
        w.setnchannels(len(later))
        w.setsampwidth(width)
        w.setframerate(rate)
        for s in range(seconds * 10):
            frames = bytearray()
            for i in range(s * rate // 10, (s + 1) * rate // 10):
                t = i / rate
                for c, f in enumerate(later):
                    v = math.cos(2 * math.pi * hz * (t - f(t)))
                    if low:
                        v = (v + math.cos(2 * math.pi * low * (t - f(t)))) / 2
                    v = int(round(full * level * (-v if c in turned else v)))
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
        self.low, self.note = 100, None
        self.packets, self.also = 1000.0, None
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
    dc.cmd_tone(Args(file=t, hz=1000, low=0, rate=48000, seconds=3, channels=2, level=-12.0), lambda s: None)
    rate, found = dc.phases(t, 1000, [0, 1])
    r = dc.two_stats([v for v, _ in found[0]], [v for v, _ in found[1]], 1000)
    check(len(found[0]) == 30 and abs(r['mean']) < 1e-9, 'the written tone is the same in both channels')
    check(near(20 * math.log10(found[1][0][1]), -12.0, 0.05), 'at -12 dBFS', '%.2f' % (20 * math.log10(found[1][0][1])))

    # With a low tone under it, whole cycles are counted and a channel that is turned over is told.
    two = Args()
    for what, later, turn, want, is_turned in (
            ('37 us', 37e-6, (), 37e-6, False),
            ('1.737 ms, more than a cycle', 1.737e-3, (), 1.737e-3, False),
            ('2.2 ms early', -2.2e-3, (), -2.2e-3, False),
            ('37 us and turned over', 37e-6, (1,), 37e-6, True),
            ('2.2 ms early and turned over', -2.2e-3, (1,), -2.2e-3, True),
            ('480 us, near half a cycle, the first one turned over', 480e-6, (0,), 480e-6, True)):
        recording(f, [lambda t: 0.0, lambda t, d=later: d], seconds=4, low=100, turned=turn)
        r = dc.two_of(f, two, 0, 1)
        check(near(r['mean'], want, 0.5e-6) and r['turned'] is is_turned and not r['unsure'], 'two tones: ' + what, '%s, %s' % (dc.signed(r['mean']), dc.polarity(r)))
    recording(f, [lambda t: 0.0, lambda t: 20e-6 * t + 3.2e-3], seconds=60, low=100)
    r = dc.two_of(f, two, 0, 1)
    check(near(r['least'], 3.2e-3, 2e-6) and near(r['most'], 4.4e-3, 2e-6) and not r['turned'], 'two tones: a drift that begins 3.2 ms apart', '%s to %s' % (dc.signed(r['least']), dc.signed(r['most'])))
    recording(f, [lambda t: 0.0, lambda t: 37e-6], seconds=3)
    r = dc.two_of(f, two, 0, 1)
    check(r['turned'] is None and dc.polarity(r) == 'not known', 'without the low tone the polarity is called not known')

    # The tone that the tool writes has both, and is measured as nothing apart.
    dc.cmd_tone(Args(file=t, hz=1000, low=100, rate=48000, seconds=3, channels=2, level=-12.0), lambda s: None)
    r = dc.two_of(t, two, 0, 1)
    check(abs(r['mean']) < 1e-9 and r['turned'] is False and near(r['levels'][0], -18.06, 0.05), 'the written two tones: each at -18 dBFS, nothing apart, not turned', '%.2f' % r['levels'][0])

    # Several recordings give a table, and a note is kept beside a recording.
    others = [os.path.join(tmp, n) for n in ('a.wav', 'b.wav', 'c.wav')]
    for path, d in zip(others, (40e-6, 43e-6, 38e-6)):
        recording(path, [lambda t: 0.0, lambda t, d=d: d], seconds=3, low=100)
    text = said(dc.cmd_two, Args(file=others))
    check(text.count('.wav') == 3 and 'lie within 5.0 us of each other' in text and '+43.0 us' in text, 'three recordings: a table, and how far their averages are apart')
    text = said(dc.cmd_two, Args(file=[others[0]], note='run B1, DAC one on the wired box'))
    kept = open(others[0] + '.txt').read()
    check('kept in' in text and kept.startswith('run B1') and '+40.0 us on average' in kept and 'polarity                    the same' in kept, 'a note is kept beside the recording, with the report')

    # Sounds placed between the channels, through a system that is known: the
    # second output 137 us late, 0.92 dB quieter and turned over, 4.3 s into the recording.
    dc.PAN_EACH_S, dc.PAN_EDGE_S = 2, 0.5                   # shorter, for the test's sake
    dc.pan_write(f, 48000, system=((0.0, 1.0, False), (137e-6, 0.9, True)), lead_s=4.3)
    rate, tones, begins, heard_all = dc.pan_listen(f, 0, 1)
    r = dc.image_stats(tones, heard_all)
    check(len(tones) == 28 and near(begins, 4.3, 0.11), 'placed sounds: 28 tones, found 4.3 s into the recording', '%.1f' % begins)
    check(r['turned'] and all(near(t, 137e-6, 0.2e-6) for t in r['own_times']), 'the system: 137 us late at every tone, and turned over', dc.signed(dc.middle_of(r['own_times'])))
    check(all(near(v, -0.915, 0.01) for v in r['own_levels']), 'and 0.92 dB quieter at every tone', '%.2f' % dc.middle_of(r['own_levels']))
    by_level = [x for x in r['sounds'] if x['kind'] == 'level']
    by_time = [x for x in r['sounds'] if x['kind'] == 'time']
    check(len(by_level) == 8 and all(near(v, x['made_db'], 0.01) for x in by_level for v in x['levels']), 'sounds placed by level are where they were made, at every tone')
    check(len(by_time) == 10 and all(near(v, x['made_s'], 0.2e-6) for x in by_time for v in x['times']), 'sounds placed by time too, from 20 us to 500 us either way')
    check(max(r['leak']['first']) < -90 and max(r['leak']['second']) < -90, 'with the sound in one channel the other is silent', '%.0f dB' % max(r['leak']['second']))
    check(abs(r['moved_s']) < 0.1e-6 and abs(r['moved_db']) < 0.01, 'and nothing moved between the first sound and the last')
    text = said(dc.cmd_image, Args(file=f))
    check('polarity turned over' in text and 'within 0.0' in text and '-19.1 deg' in text, 'the report says so, with the places as angles')

    # Levels as places between two speakers.
    check(near(dc.degrees(dc.place(6.0)), 10.9, 0.1) and near(dc.degrees(dc.place(200.0)), 30.0, 0.01), 'a sound 6 dB to one side is at 10.9 degrees, and one in one speaker at 30')

    # A recording that ends too soon, and one of something else, are refused.
    dc.pan_write(f, 48000, lead_s=0.5)
    with wave.open(f, 'rb') as w:
        params, raw = w.getparams(), w.readframes(48000 * 20)
    with wave.open(f, 'wb') as w:
        w.setparams(params)
        w.writeframes(raw)
    try:
        dc.cmd_image(Args(file=f), lambda s: None)
        check(False, 'a recording that ends before the sounds do is refused')
    except SystemExit as e:
        check('ends before' in str(e.code), 'a recording that ends before the sounds do is refused')
    recording(f, [lambda t: 0.0, lambda t: 0.0], seconds=50)
    try:
        dc.cmd_image(Args(file=f), lambda s: None)
        check(False, 'a recording of something else is refused')
    except SystemExit as e:
        check(e.code == 1, 'a recording of something else is refused')

    # What packets may leave in an output: a recording with noise, 3 s of silence and 6 s of a tone
    # of 5510 Hz, in which there is 2 kHz at -100 dBFS all the time and, while the tone sounds,
    # something 1 kHz above it at -110 dBFS. The recorder's clock is 30 ppm off.
    def spurred(path, with_spurs=True, tone=True, seconds=9):
        rnd = random.Random(7)
        full, off = 2 ** 23 - 1, 1 + 30e-6
        with wave.open(path, 'wb') as w:
            w.setnchannels(1)
            w.setsampwidth(3)
            w.setframerate(48000)
            for sec in range(seconds):
                frames = bytearray()
                for i in range(sec * 48000, (sec + 1) * 48000):
                    t = i / 48000.0 * off
                    v = rnd.gauss(0, 4.0)
                    if with_spurs:
                        v += full * 10 ** (-100 / 20.0) * math.sin(2 * math.pi * 2000 * t)
                    if tone and sec >= 3:
                        v += full * 10 ** (-12 / 20.0) * math.sin(2 * math.pi * 5510 * t)
                        if with_spurs:
                            v += full * 10 ** (-110 / 20.0) * math.sin(2 * math.pi * 6510 * t)
                    frames += struct.pack('<i', int(round(v)))[:3]
                w.writeframes(bytes(frames))

    spur = Args(hz=5510.0)
    spurred(f)
    r = dc.spurs_of(f, spur)
    silent, toned = r['found']['silent'], r['found']['tone']
    check(near(r['seconds']['silent'], 2.7, 0.2) and near(r['seconds']['tone'], 5.7, 0.2) and near(r['tone_db'], -12.0, 0.1), 'spurs: the silence and the tone are told apart', '%.1f s, %.1f s, %.1f dBFS' % (r['seconds']['silent'], r['seconds']['tone'], r['tone_db']))
    check(near(silent[2000][0], -100.0, 0.5) and dc.stands(silent[2000]), '2 kHz at -100 dBFS is found in the silence', '%.1f' % silent[2000][0])
    check(near(toned[2000][0], -100.0, 0.5) and dc.stands(toned[2000]), 'and under the tone', '%.1f' % toned[2000][0])
    check(near(toned[6510][0] - r['tone_db'], -98.0, 0.5) and dc.stands(toned[6510]), 'what is 1 kHz above the tone is found at -98 dBc', '%.1f' % (toned[6510][0] - r['tone_db']))
    others = [f0 for f0 in r['alone'] if f0 != 2000 and (dc.stands(silent[f0]) or dc.stands(toned[f0]))] + [f0 for f0 in r['beside'] if f0 != 6510 and dc.stands(toned[f0])]
    check(not others and len(r['alone']) == 20 and 4510 in r['beside'], 'nothing else stands out, of 20 multiples and the places beside the tone', str(others))
    check(silent[1000][1] < -140, 'the noise is told at its own level, the tone not spilling over', '%.0f dBFS' % toned[1000][1])
    v = dc.spur_verdict(r)
    check(v.startswith('3 stand out') and 'at 2000 Hz' in v, 'the last line names the strongest', v[:44])
    clean = os.path.join(tmp, 'clean.wav')
    spurred(clean, with_spurs=False)
    check(dc.spur_verdict(dc.spurs_of(clean, spur)).startswith('nothing stands out'), 'a recording with noise only: nothing stands out')
    text = said(dc.cmd_spurs, Args(hz=5510.0, file=[clean, f]))
    check(text.count('=> ') == 2 and 'one column for each recording' in text and '-100.' in text, 'two recordings are shown side by side')
    spurred(clean, tone=False, seconds=4)
    r = dc.spurs_of(clean, spur)
    check(r['found']['tone'] is None and dc.stands(r['found']['silent'][2000]), 'a recording of silence only is measured as that')

    # At 44.1 kHz a packet has 48 samples too, so there are 918.75 a second, which USB's thousand is not.
    alone, beside = dc.spur_plan(48000, 5200.0, 918.75, [1000.0, 8000.0])
    check(alone[0] == 918.75 and 1000.0 in alone and 8000.0 in alone and 5512.5 in alone and 4281.25 in beside, 'packets at 918.75 a second: its multiples, USB\'s rates, and beside the tone')
    try:
        dc.spur_plan(48000, 5510.0, 918.75, [])
        check(False, 'a tone that lies on a multiple is refused')
    except SystemExit as e:
        check('too near 5512.5' in str(e.code), 'a tone that lies on a multiple is refused')

    # The file that the tool writes for it: silence, then the tone.
    dc.QUIET_SILENT_S, dc.QUIET_TONE_S = 2, 3
    dc.cmd_quiet(Args(file=t, hz=5510.0, rate=48000, level=-12.0), lambda s: None)
    r = dc.spurs_of(t, spur)
    highest = max(pair[0] for pair in r['found']['tone'].values())
    check(near(r['seconds']['silent'], 1.7, 0.2) and near(r['tone_db'], -12.0, 0.05) and highest < -170, 'the written file: silence, the tone at -12 dBFS, and beside it only the rounding to 24 bits', '%.0f dBFS' % highest)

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
