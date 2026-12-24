#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Make a room correction that puts each channel where it should be heard,
for speakers that are not where the layout wants them.

usage: speaker_remap.py --room ROOM.conf --out FOLDER POSITIONS
                        [--filters CFG|FOLDER] [--rates HZ,HZ...]
                        [--front DEG] [--elsewhere DEG] [--no-delays]

POSITIONS says where each speaker really is, seen from the seat:

    L:   -24 0 3.10            degrees to the right (left is negative),
    R:    31 2 2.95            degrees up, and metres if known
    Lss: at -1.80 0.30 0.10    or metres to the right, forward and up
    intended Ltf: -45 35       where a channel should be heard, if not
                               at the usual place

A channel whose speaker is near enough to its place (--front, 3 degrees, for
the speakers in front; --elsewhere, 10 degrees, for the others) stays on that
speaker alone. Any other is shared among the two or three speakers around its
place, so that it is heard from there at the seat.

FOLDER gets a Convolver .cfg for each sample rate, to be named in the room
file as its `correction`. With --filters, the correction filters there (one
for each speaker) are kept, and each speaker's filter is given the new mix of
channels. Without, the speakers get unit impulses, and delays that make their
sound arrive together if every distance is given.

Nothing is played or measured. See docs/room-correction.md."""

import argparse
import math
import os
import shutil
import struct
import sys

# As in sender/src/speakers.cpp and correct.cpp.
ORDER = ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Lw', 'Rw',
         'Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr']
LAYOUTS = {
    '9.1.6': ORDER,
    '7.1.6': ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr'],
    '7.1.4': ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Ltf', 'Rtf', 'Ltr', 'Rtr'],
    '7.1': ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs'],
    '5.1': ['L', 'R', 'C', 'LFE', 'Lss', 'Rss'],
    'quad': ['L', 'R', 'Lss', 'Rss'],
    'stereo': ['L', 'R'],
}
WAV_ORDER = ['L', 'R', 'C', 'LFE', 'Lrs', 'Rrs', 'Lw', 'Rw', 'Lss', 'Rss', 'Ltf', 'Rtf', 'Ltr', 'Rtr']

# Where each channel is meant to be heard: degrees to the right, degrees up.
# With rear speakers the one surround pair of 5.1 moves from behind the seat
# to beside it.
INTENDED = {
    'L': (-30, 0), 'R': (30, 0), 'C': (0, 0), 'Lw': (-60, 0), 'Rw': (60, 0),
    'Lss': (-90, 0), 'Rss': (90, 0), 'Lrs': (-140, 0), 'Rrs': (140, 0),
    'Ltf': (-45, 35), 'Rtf': (45, 35), 'Ltm': (-90, 45), 'Rtm': (90, 45),
    'Ltr': (-135, 35), 'Rtr': (135, 35),
}
ONE_SURROUND_PAIR = {'Lss': (-110, 0), 'Rss': (110, 0)}

RATES = (44100, 48000, 88200, 96000, 176400, 192000)
SOUND_M_S = 343.0
LEAST = 0.001            # a share below -60 dB is left out
ABOVE, BELOW = '(above)', '(below)'


class Refused(Exception):
    pass


# ---------------------------------------------------------------- directions

def unit(right_deg, up_deg):
    a, e = math.radians(right_deg), math.radians(up_deg)
    return (math.sin(a) * math.cos(e), math.cos(a) * math.cos(e), math.sin(e))


def angles(v):
    """Degrees to the right and up of a direction of any length."""
    n = math.sqrt(dot(v, v))
    return math.degrees(math.atan2(v[0], v[1])), math.degrees(math.asin(max(-1.0, min(1.0, v[2] / n))))


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def minus(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def between(a, b):
    """The angle between two directions, in degrees."""
    c = dot(a, b) / math.sqrt(dot(a, a) * dot(b, b))
    return math.degrees(math.acos(max(-1.0, min(1.0, c))))


def spoken(v):
    a, e = angles(v)
    side = 'ahead' if abs(a) < 0.05 else '%.1f %s' % (abs(a), 'right' if a > 0 else 'left')
    return side if abs(e) < 0.05 else '%s, %.1f %s' % (side, abs(e), 'up' if e > 0 else 'down')


# ---------------------------------------------------------------- placing

def faces(points):
    """The triangles of the hull around the seat: every three speakers that
    all the others are on one side of."""
    names = sorted(points)
    found = []
    for i in range(len(names)):
        for j in range(i + 1, len(names)):
            for k in range(j + 1, len(names)):
                a, b, c = points[names[i]], points[names[j]], points[names[k]]
                n = cross(minus(b, a), minus(c, a))
                if dot(n, n) < 1e-12:
                    continue
                sides = [dot(n, minus(points[m], a)) for m in names if m not in (names[i], names[j], names[k])]
                if all(s <= 1e-9 for s in sides) or all(s >= -1e-9 for s in sides):
                    found.append((names[i], names[j], names[k]))
    return found


def shares(points, face, t):
    """How much of each speaker of a triangle makes the direction t, or None
    if the three are in one plane with the seat."""
    a, b, c = (points[n] for n in face)
    det = dot(a, cross(b, c))
    if abs(det) < 1e-9:
        return None
    return (dot(t, cross(b, c)) / det, dot(a, cross(t, c)) / det, dot(a, cross(b, t)) / det)


def image(points, gains):
    """Where a sound with these shares is heard from: their sum."""
    v = (0.0, 0.0, 0.0)
    for n, g in gains.items():
        v = tuple(v[i] + g * points[n][i] for i in range(3))
    return v


def place(real, target):
    """The shares of the real speakers that put a sound at `target`, with a
    power of one, and the direction it is then heard from. The speakers get
    two pretend ones, above and below, so that a room without heights is
    still closed around the seat; what would go to them is left out."""
    points = dict(real)
    points[BELOW] = (0.0, 0.0, -1.0)
    if all(angles(v)[1] <= 30.0 for v in real.values()):
        points[ABOVE] = (0.0, 0.0, 1.0)

    best = None
    tries = [(f, shares(points, f, target)) for f in faces(points)]
    tries += [((n,), (1.0,)) for n in real]
    for inside in (True, False):
        for face, g in tries:
            if g is None or (inside and min(g) < -1e-9):
                continue
            gains = {n: max(0.0, x) for n, x in zip(face, g) if n in real}
            power = math.sqrt(sum(x * x for x in gains.values()))
            if power < 1e-6:
                continue
            gains = {n: x / power for n, x in gains.items() if x / power >= LEAST}
            power = math.sqrt(sum(x * x for x in gains.values()))
            gains = {n: x / power for n, x in gains.items()}
            at = image(points, gains)
            if dot(at, at) < 1e-12:
                continue
            # The nearest image; of equal ones, the one from the fewest
            # speakers and then the nearest speakers.
            score = (round(between(at, target), 6), len(gains), max(between(points[n], target) for n in gains))
            if best is None or score < best[0]:
                best = (score, gains, at)
        if best is not None and best[0][0] < 0.01:
            break
    return best[1], best[2]


# ---------------------------------------------------------------- files

def lines_of(path):
    try:
        with open(path, encoding='utf-8-sig') as f:
            return [(n, s.split('#')[0].strip()) for n, s in enumerate(f, 1)]
    except (OSError, UnicodeError) as e:
        raise Refused('%s: cannot read (%s)' % (path, e))


def read_room(path):
    """The speakers of the room, and the order the room file gives for the
    channels of a correction, if it gives one."""
    layout, order = None, None
    for n, s in lines_of(path):
        key, _, value = s.partition(':')
        if key.strip() == 'layout':
            layout = value.strip()
        elif key.strip() == 'correction-order':
            order = value.split()
    if layout not in LAYOUTS:
        raise Refused('%s: needs a layout that has speaker names (%s)' % (path, ', '.join(LAYOUTS)))
    room = LAYOUTS[layout]
    if order is not None and sorted(order) != sorted(room):
        raise Refused('%s: correction-order must name every speaker of the room once' % path)
    return layout, room, order


def read_positions(path, room):
    """Where each speaker is (direction, metres or None) and where channels
    should be heard, as far as the file says."""
    real, wanted = {}, {}
    for n, s in lines_of(path):
        if not s:
            continue
        at = '%s:%d: ' % (path, n)
        key, colon, value = s.partition(':')
        words = key.split()
        if not colon or len(words) not in (1, 2) or (len(words) == 2 and words[0] != 'intended'):
            raise Refused(at + "expected 'SPEAKER: right up [metres]', 'SPEAKER: at X Y Z' or 'intended SPEAKER: right up'")
        name, into = words[-1], wanted if len(words) == 2 else real
        if name not in room:
            raise Refused(at + "the room has no speaker '%s' (it has: %s)" % (name, ' '.join(room)))
        if name in into:
            raise Refused(at + 'second line for ' + name)
        v = value.split()
        metres = v[:1] == ['at']
        try:
            x = [float(w) for w in v[metres:]]
        except ValueError:
            raise Refused(at + 'not a number')
        if any(not math.isfinite(w) for w in x):
            raise Refused(at + 'not a number')
        if metres:
            if into is wanted or len(x) != 3:
                raise Refused(at + "'at' takes metres to the right, forward and up, for a speaker")
            far = math.sqrt(dot(x, x))
            if far < 0.1:
                raise Refused(at + 'that is at the seat itself')
            real[name] = (tuple(w / far for w in x), far)
        else:
            if len(x) not in ((2,) if into is wanted else (2, 3)) or abs(x[0]) > 180 or abs(x[1]) > 90:
                raise Refused(at + 'expected degrees to the right (-180 to 180) and up (-90 to 90)'
                              + ('' if into is wanted else ', and perhaps metres'))
            if len(x) == 3 and x[2] < 0.1:
                raise Refused(at + 'the distance is in metres, and more than 0.1')
            into[name] = unit(x[0], x[1]) if into is wanted else (unit(x[0], x[1]), x[2] if len(x) == 3 else None)
    return real, wanted


def cfg_word(channel, weight):
    """A channel and its weight as a .cfg has them: 2.5 is channel 2 at half
    level, 2.0 at full; None if the weight rounds to nothing."""
    millionths = int(round(abs(weight) * 1e6))
    if millionths == 0:
        return None
    if millionths >= 1000000:
        # -0.0 would be channel 0 inverted, which Convolver refuses to guess.
        return '-0.999999' if weight < 0 and channel == 0 else '%s%d.0' % ('-' if weight < 0 else '', channel)
    return '%s%d.%s' % ('-' if weight < 0 else '', channel, ('%06d' % millionths).rstrip('0'))


def cfg_weight(word):
    """As filter_cfg.cpp reads it: the channel, and the weight with its sign."""
    v = float(word)
    channel = int(abs(v))
    part = float('0' + word[word.index('.'):]) if '.' in word and 'e' not in word.lower() else abs(v) - channel
    return channel, math.copysign(part or 1.0, -1.0 if word.startswith('-') else 1.0)


def read_cfgs(path):
    """Every filter configuration of a .cfg file or a folder of them, as
    (file, rate, delays in, delays out, [(wav, its channel, inputs, outputs)])."""
    if os.path.isdir(path):
        files = sorted(os.path.join(path, f) for f in os.listdir(path)
                       if f.lower().endswith('.cfg') and not f.startswith('.'))
    else:
        files = [path]
    found = []
    for f in files:
        rows = [s for _, s in lines_of(f) if s]
        if not rows:
            raise Refused(f + ': empty')
        head = rows[0].split()
        if not head[0].isdigit():
            if os.path.isdir(path):
                continue                      # a list of the others
            raise Refused(f + ': is a list of filters; name the folder or one .cfg of it')
        try:
            rate, ins, outs = int(head[0]), int(head[1]), int(head[2])
            delays, i = [], 1
            while len(delays) < ins + outs:
                delays += [float(w) for w in rows[i].split()]
                i += 1
            paths = []
            while i < len(rows):
                paths.append((rows[i], int(rows[i + 1]), rows[i + 2].split(), rows[i + 3].split()))
                i += 4
        except (ValueError, IndexError):
            raise Refused(f + ': not a filter configuration as docs/filters.md of Convolver has them')
        if len(delays) != ins + outs or not paths:
            raise Refused(f + ': not a filter configuration as docs/filters.md of Convolver has them')
        found.append((f, rate, ins, outs, delays[:ins], delays[ins:], paths))
    if not found:
        raise Refused(path + ': no .cfg file there describes a filter')
    return found


def find_wav(written, folder):
    """As Convolver looks for it: as written, or of that name beside the .cfg."""
    s = written.replace('\\', '/')
    if os.path.isfile(os.path.join(folder, s)):
        return os.path.join(folder, s)
    want = s.replace(':', '/').split('/')[-1].lower()
    for f in sorted(os.listdir(folder or '.')):
        if f.lower() == want:
            return os.path.join(folder, f)
    raise Refused('%s: no such file' % os.path.join(folder, written))


def unit_wav(path, rate):
    """One sample of 1.0, as 32-bit float."""
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 40) + b'WAVEfmt '
                + struct.pack('<IHHIIHH', 16, 3, 1, rate, rate * 4, 4, 32)
                + b'data' + struct.pack('<If', 4, 1.0))


# ---------------------------------------------------------------- the tool

def plan(room, real, wanted, front, elsewhere, say):
    """For each channel, its share of each speaker: {channel: {speaker: gain}}."""
    intended = {s: unit(*d) for s, d in INTENDED.items()}
    if 'Lrs' not in room:
        intended.update({s: unit(*d) for s, d in ONE_SURROUND_PAIR.items()})
    intended.update(wanted)
    placed = [s for s in room if s != 'LFE']
    for s in placed:
        if s not in real:
            raise Refused('the positions have no line for ' + s)
        if s not in intended:
            raise Refused('there is no usual place for %s; give one with an intended line' % s)
    points = {s: real[s][0] for s in placed}
    for a in placed:
        for b in placed:
            if a < b and between(points[a], points[b]) < 0.5:
                raise Refused('%s and %s are in the same direction' % (a, b))
    for s in placed:
        right = angles(points[s])[0]
        if abs(right) > 5 and abs(right) < 175 and (right > 0) != (angles(intended[s])[0] > 0) \
                and abs(angles(intended[s])[0]) > 5:
            say('WARNING: %s is on the %s; a speaker to the left has a negative first number'
                % (s, 'right' if right > 0 else 'left'))

    mix = {}
    say('%-4s %-22s %-22s %6s  %s' % ('', 'should be heard', 'its speaker is', 'off by', 'so'))
    for s in room:
        if s not in placed:
            mix[s] = {s: 1.0}
            say('%-4s %-22s %-22s %6s  %s' % (s, 'has no direction', '', '', 'stays on its speaker'))
            continue
        t, own = intended[s], between(points[s], intended[s])
        ahead = abs(angles(t)[0]) <= 45 and abs(angles(t)[1]) < 20
        gains, at = place(points, t)
        if own <= (front if ahead else elsewhere):
            mix[s], so = {s: 1.0}, 'stays on its speaker'
        elif between(at, t) >= own - 0.05:
            mix[s], so = {s: 1.0}, 'stays on its speaker: no speakers around that place'
        else:
            mix[s] = gains
            so = ', '.join('%s %.1f dB' % (n, 20 * math.log10(g))
                           for n, g in sorted(gains.items(), key=lambda x: -x[1]))
            if between(at, t) > 0.05:
                so += '; heard %.1f off (%s): no speakers around that place' % (between(at, t), spoken(at))
        say('%-4s %-22s %-22s %5.1f   %s' % (s, spoken(t), spoken(points[s]), own, so))
    for s in room:
        if not any(s in g for g in mix.values()):
            say('NOTE: %s plays nothing: its own channel is better made by others' % s)
    return mix


def run(args, say=print):
    layout, room, order = read_room(args.room)
    real, wanted = read_positions(args.positions, room)
    if order is None:
        order = [s for s in WAV_ORDER if s in room]
        tell_order = len(order) != len(room)
        if tell_order:
            order = list(room)
    else:
        tell_order = False
    say('room: %s, %d speakers; channels of the correction: %s' % (layout, len(room), ' '.join(order)))
    mix = plan(room, real, wanted, args.front, args.elsewhere, say)
    n = len(order)

    # What each speaker is given: (channel number, gain).
    feeds = [[(order.index(c), mix[c][s]) for c in order if s in mix[c]] for s in order]
    out = os.path.abspath(args.out)
    writes = {}                                   # name: text, or a file to copy
    if args.filters:
        src = os.path.abspath(args.filters)
        if out == (src if os.path.isdir(src) else os.path.dirname(src)):
            raise Refused('--out must be another folder than the filters are in')
        for f, rate, ins, outs, din, dout, paths in read_cfgs(src):
            if ins != n or outs != n:
                raise Refused('%s: has %d inputs and %d outputs for a room of %d speakers' % (f, ins, outs, n))
            text = ['%d %d %d 0' % (rate, n, n), ' '.join(['0'] * n),
                    ' '.join('%g' % (a + b) for a, b in zip(din, dout))]
            for wav, channel, pin, pout in paths:
                try:
                    i, o = [cfg_weight(w) for w in pin], [cfg_weight(w) for w in pout]
                except ValueError:
                    raise Refused(f + ': not a channel and weight: ' + ' '.join(pin + pout))
                if len(i) != 1 or len(o) != 1 or i[0][0] != o[0][0] or not 0 <= o[0][0] < n:
                    raise Refused('%s: %s goes from %s to %s; only one filter for each speaker, from its own '
                                  'channel, can be kept' % (f, wav, ' '.join(pin), ' '.join(pout)))
                found = find_wav(wav, os.path.dirname(f))
                name = os.path.basename(found)
                if writes.setdefault(name, ('copy', found)) != ('copy', found):
                    raise Refused('two filter files are called ' + name)
                words = [cfg_word(c, g * i[0][1]) for c, g in feeds[o[0][0]]]
                if not any(words):
                    continue
                text += [name, str(channel), ' '.join(w for w in words if w), pout[0]]
            name = os.path.basename(f)
            if name in writes:
                raise Refused('two files are called ' + name)
            writes[name] = ('text', '\n'.join(text) + '\n')
        say('the filters of %s are kept, each speaker with its own' % args.filters)
    else:
        far = [real[s][1] if s in real else None for s in order]
        known = [d for s, d in zip(order, far) if s != 'LFE']
        delays = [0.0] * n
        if args.no_delays or len(room) == 1:
            pass
        elif all(d is not None for d in known):
            most = max(d for d in far if d is not None)
            delays = [0.0 if d is None else 1e3 * (most - d) / SOUND_M_S for d in far]
            say('delays, so that all arrive with the farthest: '
                + ', '.join('%s %.2f ms' % (s, d) for s, d in zip(order, delays)))
            if 'LFE' in order and far[order.index('LFE')] is None:
                say('NOTE: LFE has no distance and is not delayed')
        else:
            say('NOTE: not every speaker has a distance, so none is delayed; a sound shared by speakers '
                'at different distances is heard from the nearer one')
        most, fullest = max((sum(g for _, g in feed), s) for s, feed in zip(order, feeds))
        if most > 1.0:
            say('%s is given the most, %.2f of full scale: headroom: auto turns every speaker down by %.1f dB'
                % (fullest, most, 20 * math.log10(most)))
        for rate in args.rates:
            text = ['%d %d %d 0' % (rate, n, n), ' '.join(['0'] * n), ' '.join('%.4f' % d for d in delays)]
            for o, feed in enumerate(feeds):
                words = [w for w in (cfg_word(c, g) for c, g in feed) if w]
                if words:
                    text += ['unit-%d.wav' % rate, '0', ' '.join(words), '%d.0' % o]
            writes['remap-%d.cfg' % rate] = ('text', '\n'.join(text) + '\n')
            writes['unit-%d.wav' % rate] = ('unit', rate)

    os.makedirs(out, exist_ok=True)
    others = [f for f in os.listdir(out) if f.lower().endswith('.cfg') and f not in writes]
    if others:
        raise Refused('%s: has other .cfg files (%s); use an empty folder' % (args.out, ', '.join(sorted(others))))
    for name, (kind, what) in sorted(writes.items()):
        path = os.path.join(out, name)
        if kind == 'copy':
            shutil.copyfile(what, path)
        elif kind == 'unit':
            unit_wav(path, what)
        else:
            with open(path, 'w') as f:
                f.write(what)
    cfgs = sorted(f for f in writes if f.lower().endswith('.cfg'))
    say('wrote %s: %s' % (args.out, ', '.join(cfgs)))
    say('in the room file:  correction: %s' % os.path.relpath(out, os.path.dirname(os.path.abspath(args.room))))
    if tell_order:
        say('and:               correction-order: ' + ' '.join(order))
    return 0


def main(argv=None, say=print):
    p = argparse.ArgumentParser(description=__doc__.split('\n\n')[0],
                                epilog='See docs/room-correction.md.')
    p.add_argument('positions', help='where each speaker really is')
    p.add_argument('--room', required=True, help='the room file, for its layout and correction-order')
    p.add_argument('--out', required=True, help='the folder to write, for correction: in the room file')
    p.add_argument('--filters', help='a correction with one filter for each speaker, to keep')
    p.add_argument('--rates', default=','.join(str(r) for r in RATES),
                   help='sample rates to write for, without --filters (default: %(default)s)')
    p.add_argument('--front', type=float, default=3.0, metavar='DEG',
                   help='how far off a speaker in front may be and keep its channel (default: 3)')
    p.add_argument('--elsewhere', type=float, default=10.0, metavar='DEG',
                   help='the same for the speakers beside, behind and above (default: 10)')
    p.add_argument('--no-delays', action='store_true', help='do not delay the nearer speakers')
    args = p.parse_args(argv)
    try:
        args.rates = [int(r) for r in args.rates.split(',')]
        if any(r < 1 for r in args.rates) or args.front < 0 or args.elsewhere < 0:
            raise ValueError
    except ValueError:
        p.error('--rates takes sample rates in Hz, --front and --elsewhere degrees')
    try:
        return run(args, say)
    except Refused as e:
        print('speaker_remap: %s' % e, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
