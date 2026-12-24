#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""speaker_remap.py against rooms that are made here, whose answers are known.

With CONVOLVE set to the convolve tool of the Convolver project, what it wrote
is also played through that, and the samples are compared."""

import math
import os
import struct
import subprocess
import sys
import tempfile
import wave

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import speaker_remap as rm

failures = 0


def check(ok, what, value=''):
    global failures
    print('%-78s %s  %s' % (what, value, 'ok' if ok else 'FAIL'))
    failures += not ok


def text(path, s):
    with open(path, 'w') as f:
        f.write(s)
    return path


def remap(tmp, layout, positions, *more, order=None):
    """Runs the tool; gives its code, what it said, and the folder."""
    room = text(os.path.join(tmp, 'room.conf'),
                'layout: %s\n' % layout + ('correction-order: %s\n' % order if order else ''))
    pos = text(os.path.join(tmp, 'positions.txt'), positions)
    out = tempfile.mkdtemp(dir=tmp)
    said = []
    code = rm.main([pos, '--room', room, '--out', out] + list(more), said.append)
    return code, '\n'.join(said), out


def refused(tmp, layout, positions, says, *more):
    """True if the tool refuses, with these words."""
    r, w = os.pipe()
    keep = os.dup(2)
    os.dup2(w, 2)
    try:
        code, _, _ = remap(tmp, layout, positions, *more)
    finally:
        sys.stderr.flush()
        os.dup2(keep, 2)
        os.close(w)
    err = os.read(r, 65536).decode()
    os.close(r)
    if code != 1 or says not in err:
        print('  got %d and %r, not %r' % (code, err, says))
    return code == 1 and says in err


def matrix(cfg):
    """What a written .cfg does: {(input, output): gain}, and its output delays."""
    (_, rate, ins, outs, din, dout, paths), = rm.read_cfgs(cfg)
    m = {}
    for _, _, pin, pout in paths:
        for i, a in (rm.cfg_weight(w) for w in pin):
            for o, b in (rm.cfg_weight(w) for w in pout):
                m[i, o] = m.get((i, o), 0.0) + a * b
    return m, dout


def heard(m, order, where, channel):
    """The direction and the power of one channel, from the matrix."""
    c = order.index(channel)
    gains = {order[o]: g for (i, o), g in m.items() if i == c}
    at = rm.image(where, gains) if all(s in where for s in gains) else None
    return at, sum(g * g for g in gains.values()), gains


def lines(where, far=None):
    return ''.join('%s: %g %g%s\n' % (s, a, e, ' %g' % far[s] if far else '') for s, (a, e) in where.items())


WAV714 = ['L', 'R', 'C', 'LFE', 'Lrs', 'Rrs', 'Lss', 'Rss', 'Ltf', 'Rtf', 'Ltr', 'Rtr']
USUAL = {s: rm.INTENDED[s] for s in WAV714 if s != 'LFE'}

with tempfile.TemporaryDirectory() as tmp:
    # A room that is as the layout wants it.
    code, said, out = remap(tmp, '7.1.4', lines(USUAL))
    m, delays = matrix(os.path.join(out, 'remap-48000.cfg'))
    check(code == 0 and m == {(i, i): 1.0 for i in range(12)}, 'speakers at their places keep their channels, and nothing else')
    check(delays == [0.0] * 12 and 'none is delayed' in said and 'headroom' not in said, 'without distances nothing is delayed, and that is said; no headroom is needed')
    check(sorted(os.listdir(out)) == sorted(['remap-%d.cfg' % r for r in rm.RATES] + ['unit-%d.wav' % r for r in rm.RATES]),
          'there is a .cfg and a unit impulse for each sample rate')
    with open(os.path.join(out, 'unit-96000.wav'), 'rb') as f:
        b = f.read()
    check(struct.unpack('<I', b[24:28])[0] == 96000 and b[-4:] == struct.pack('<f', 1.0), 'the impulse is one sample of 1.0 at its rate')
    check('correction-order' not in said, 'a 7.1.4 room needs no correction-order')

    # A lopsided one.
    where = dict(USUAL, L=(-22, 0), Lss=(-75, 0), Lrs=(-152, 0), Ltr=(-120, 50), R=(31, 2), C=(1, 0))
    far = dict({s: 2.5 for s in where}, L=3.1, Lss=2.0)
    code, said, out = remap(tmp, '7.1.4', lines(where, far) + 'LFE: 0 0 3.1\n')
    m, delays = matrix(os.path.join(out, 'remap-44100.cfg'))
    points = {s: rm.unit(*d) for s, d in where.items()}
    worst, power, kept = 0.0, 0.0, True
    for s in ('L', 'Lss', 'Lrs', 'Ltr'):
        at, p, gains = heard(m, WAV714, points, s)
        worst = max(worst, rm.between(at, rm.unit(*USUAL[s])))
        power = max(power, abs(p - 1.0))
        kept = kept and len(gains) > 1
    check(code == 0 and kept and worst < 0.01, 'channels whose speakers are far off are heard at their places', '%.4f deg' % worst)
    check(power < 1e-5, 'at the power they had', '%.1e' % power)
    check(len(heard(m, WAV714, points, 'Ltr')[2]) == 3, 'a height that is off in both angles is made by three speakers')
    check(all(heard(m, WAV714, points, s)[2] == {s: 1.0} for s in ('R', 'C', 'Rss', 'Rtf', 'LFE')),
          'the others stay on their own speakers alone')
    check(abs(delays[WAV714.index('Lss')] - 1e3 * 1.1 / 343) < 1e-3 and delays[WAV714.index('L')] == 0.0
          and abs(delays[WAV714.index('R')] - 1e3 * 0.6 / 343) < 1e-3,
          'nearer speakers are delayed by their distance at 343 m/s', '%.3f ms' % delays[WAV714.index('Lss')])
    most = max(sum(g for (i, o), g in m.items() if o == s) for s in range(12))
    check('turns every speaker down by %.1f dB' % (20 * math.log10(most)) in said and most > 1.2,
          'the headroom that the fullest speaker needs is said', '%.1f dB' % (20 * math.log10(most)))
    lopsided = out

    code, said, out = remap(tmp, '7.1.4', lines(where, far), '--no-delays', '--front', '0', '--elsewhere', '0')
    m, delays = matrix(os.path.join(out, 'remap-48000.cfg'))
    at, _, gains = heard(m, WAV714, points, 'C')
    check(delays == [0.0] * 12, '--no-delays leaves them out')
    check(len(gains) > 1 and rm.between(at, (0, 1, 0)) < 0.01, 'with no tolerance a centre 1 degree off is shared too')

    # Metres give the same as angles.
    code, said, out = remap(tmp, 'stereo', 'L: at -1 2 0\nR: 30 0 2.236068\n', '--front', '0')
    m, delays = matrix(os.path.join(out, 'remap-48000.cfg'))
    check(code == 0 and '26.6 left' in said and delays == [0.0, 0.0], 'a speaker given in metres is at the angle and distance of those')

    # Where there are no speakers around the place.
    code, said, out = remap(tmp, '5.1', 'L: -30 0\nR: 30 0\nC: 0 0\nLss: -110 0\nRss: 60 0\n')
    m, _ = matrix(os.path.join(out, 'remap-48000.cfg'))
    check(code == 0 and m == {(i, i): 1.0 for i in range(6)} and 'no speakers around that place' in said,
          'a surround with nothing behind it stays where it is, and that is said')
    code, said, out = remap(tmp, 'stereo', 'L: -30 0\nR: 30 0\n')
    check(code == 0 and matrix(os.path.join(out, 'remap-48000.cfg'))[0] == {(0, 0): 1.0, (1, 1): 1.0}, 'stereo as it should be is left alone')
    check('110.0 left' in remap(tmp, '5.1', lines({s: rm.INTENDED[s] for s in ('L', 'R', 'C', 'Lss', 'Rss')}))[1]
          and '90.0 left' in remap(tmp, '7.1', lines({s: rm.INTENDED[s] for s in WAV714[:8] if s != 'LFE'}))[1],
          'the one surround pair of 5.1 belongs at 110 degrees, that of 7.1 at 90')

    # A side speaker in front of its place, in a room without rears: Lss is
    # then meant at 110, between it and nothing, and an intended line helps.
    five = 'L: -30 0\nR: 30 0\nC: 0 0\nLss: -70 0\nRss: 110 0\n'
    code, said, out = remap(tmp, '5.1', five + 'intended Lss: -50 0\n')
    at, _, gains = heard(matrix(os.path.join(out, 'remap-48000.cfg'))[0], ['L', 'R', 'C', 'LFE', 'Lss', 'Rss'],
                         {'L': rm.unit(-30, 0), 'Lss': rm.unit(-70, 0)}, 'Lss')
    check(sorted(gains) == ['L', 'Lss'] and rm.between(at, rm.unit(-50, 0)) < 0.01, 'an intended line moves a channel to where it says')

    # Sides exchanged.
    check('WARNING: L is on the right' in remap(tmp, 'stereo', 'L: 30 0\nR: -30 0\n')[1], 'a left speaker on the right is warned of')

    # Layouts without a WAV order.
    six = dict(USUAL, Ltm=(-90, 45), Rtm=(90, 45))
    code, said, out = remap(tmp, '7.1.6', lines(six))
    check(code == 0 and 'correction-order: ' + ' '.join(rm.LAYOUTS['7.1.6']) in said, 'a 7.1.6 room is told its correction-order line')
    order = 'Rtr Ltr Rtf Ltf Rss Lss Rrs Lrs LFE C R L'
    code, said, out = remap(tmp, '7.1.4', lines(where), order=order)
    m, _ = matrix(os.path.join(out, 'remap-48000.cfg'))
    at, _, gains = heard(m, order.split(), points, 'Ltr')
    check(rm.between(at, rm.unit(*USUAL['Ltr'])) < 0.01 and 'correction-order' not in said.split('room file')[1],
          'the correction-order of the room file is followed')

    # Correction filters that are there already.
    old = os.path.join(tmp, 'old')
    os.mkdir(old)
    names = []
    for i in range(12):
        with open(os.path.join(old, 'Spk%d.WAV' % i), 'wb') as f:
            f.write(b'filter %d' % i)
        names += ['C:\\REW\\spk%d.wav' % i, '0', '%d.0' % i, '%d.%s' % (i, '5' if i == 2 else '0')]
    text(os.path.join(old, 'room-48000.cfg'),
         '48000 12 12 0\n' + ' '.join('%d' % i for i in range(12)) + '\n' + ' '.join(['0.5'] * 12) + '\n' + '\n'.join(names) + '\n')
    text(os.path.join(old, 'all.cfg'), 'room-48000.cfg\n')
    code, said, out = remap(tmp, '7.1.4', lines(where), '--filters', old)
    m, delays = matrix(os.path.join(out, 'room-48000.cfg'))
    at, _, gains = heard(m, WAV714, points, 'Ltr')
    check(code == 0 and rm.between(at, rm.unit(*USUAL['Ltr'])) < 0.01, 'with filters to keep, channels are shared in the same way')
    check(delays == [i + 0.5 for i in range(12)], 'the delays of a speaker\'s input and output are both on its output now')
    check(abs(m[2, 2] - 0.5) < 1e-9, 'a weight that was there is kept')
    with open(os.path.join(out, 'Spk7.WAV'), 'rb') as f:
        check(f.read() == b'filter 7' and sorted(os.listdir(out))[0] == 'Spk0.WAV', 'the filter files are copied, found as Convolver finds them')
    with open(os.path.join(out, 'room-48000.cfg')) as f:
        check('Spk4.WAV\n0\n' in f.read(), 'and named as they are called')
    check(not os.path.exists(os.path.join(out, 'all.cfg')), 'a list of the others is not copied')

    cross = os.path.join(tmp, 'cross')
    os.mkdir(cross)
    text(os.path.join(cross, 'a.wav'), '')
    text(os.path.join(cross, 'x.cfg'), '48000 2 2 0\n0 0\n0 0\na.wav\n0\n0.0\n0.0\na.wav\n0\n0.0 1.0\n1.0\n')
    check(refused(tmp, 'stereo', 'L: -30 0\nR: 30 0\n', 'only one filter for each speaker', '--filters', cross), 'filters that cross between channels are refused')
    check(refused(tmp, '7.1.4', lines(where), 'has 2 inputs and 2 outputs for a room of 12', '--filters', cross), 'and filters for another number of speakers')

    # Other refusals.
    check(refused(tmp, 'stereo', 'L: -30 0\n', 'no line for R'), 'a speaker without a position is refused')
    check(refused(tmp, 'stereo', 'L: -30 0\nR: 30 0\nC: 0 0\n', "no speaker 'C'"), 'a speaker that the room has not')
    check(refused(tmp, 'stereo', 'L: -30 0\nR: -30 0.2\n', 'same direction'), 'two speakers in one direction')
    check(refused(tmp, 'stereo', 'L: -30 0\nR: 30 100\n', 'expected degrees'), 'an angle that is none')
    check(refused(tmp, 'stereo', 'L: -30 0\nL: -31 0\nR: 30 0\n', 'second line for L'), 'a speaker given twice')
    check(refused(tmp, '12', 'L: -30 0\n', 'needs a layout that has speaker names'), 'a room of numbered channels')
    text(os.path.join(lopsided, 'mine.cfg'), '')
    room = os.path.join(tmp, 'room.conf')
    text(room, 'layout: stereo\n')
    pos = text(os.path.join(tmp, 'p.txt'), 'L: -30 0\nR: 30 0\n')
    check(rm.main([pos, '--room', room, '--out', lopsided], lambda s: None) == 1 and os.path.exists(os.path.join(lopsided, 'remap-44100.cfg')),
          'a folder with someone else\'s .cfg is left as it is')
    os.remove(os.path.join(lopsided, 'mine.cfg'))

    # How a .cfg writes channels and weights.
    words = [rm.cfg_word(c, w) for c, w in ((0, 1.0), (3, 0.5), (11, 0.0336651), (0, -1.0), (2, -0.25), (15, 0.1), (4, 1e-7))]
    check(words == ['0.0', '3.5', '11.033665', '-0.999999', '-2.25', '15.1', None], 'channels and weights are written as a .cfg has them', ' '.join(str(w) for w in words))
    check([rm.cfg_weight(w) for w in ('0.0', '3.5', '-2.25', '15.1', '7')] == [(0, 1.0), (3, 0.5), (2, -0.25), (15, 0.1), (7, 1.0)], 'and read back')

    # Through Convolver itself: an impulse in each channel, one a second.
    tool = os.environ.get('CONVOLVE')
    if tool:
        rate, n = 44100, 12
        m, delays = matrix(os.path.join(lopsided, 'remap-44100.cfg'))
        frames = bytearray(3 * n * rate * (n + 1))
        for c in range(n):
            at = 3 * ((c + 1) * rate * n + c)
            frames[at:at + 3] = struct.pack('<i', 2 ** 22)[:3]
        song, done = os.path.join(tmp, 'in.wav'), os.path.join(tmp, 'out.wav')
        with wave.open(song, 'wb') as w:
            w.setnchannels(n)
            w.setsampwidth(3)
            w.setframerate(rate)
            w.writeframes(bytes(frames))
        ran = subprocess.run([tool, '--filter', lopsided, '--headroom', '0', song, done], capture_output=True, text=True)
        check(ran.returncode == 0, 'Convolver takes the folder', ran.stderr.strip()[:60])
        if ran.returncode == 0:
            with wave.open(done, 'rb') as w:
                got = w.readframes(w.getnframes())
            wrong = seen = 0
            for f in range(len(got) // (3 * n)):
                for o in range(n):
                    v = int.from_bytes(got[3 * (f * n + o):3 * (f * n + o) + 3], 'little', signed=True)
                    c, k = divmod(f - int(round(delays[o] * 1e-3 * rate)), rate)
                    want = 2 ** 22 * m.get((c - 1, o), 0.0) if k == 0 and 1 <= c <= n else 0.0
                    seen += want != 0.0
                    wrong += abs(v - want) > 2          # dither
            check(wrong == 0 and seen == len(m), 'and every speaker gets each channel at the level and time written', '%d shares' % seen)
    else:
        print('not played through Convolver: CONVOLVE is not set')

sys.exit(1 if failures else 0)
