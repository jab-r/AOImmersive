#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Find where the speakers are from how long their sound takes to reach a
microphone at several places, and write the positions that speaker_remap.py
reads.

usage: speaker_positions.py --room ROOM.conf MEASURED [--out POSITIONS]

MEASURED says where the microphone was, in metres from the seat, and what a
measurement program such as REW showed for each speaker there:

    microphone seat:    0    0    0      to the right, forward, up
    microphone right:   0.40 0    0
    microphone forward: 0    0.40 0
    microphone up:      0    0    0.40
    unit: ms                             ms (the default) or m
    timing: speaker                      see below
    temperature: 21                      degrees C, if not 20
    L:   0.00  -0.42  -1.01  0.03        one number for each microphone
    R:  -0.47   0.21  -1.44 -0.40        line, in their order; - if not
    known L: 3.10                        measured. Optional: a distance
                                         from the seat, by tape

timing says what the numbers are measured from:

    speaker    the sound of a reference speaker, at each microphone place
               anew: REW's acoustic timing reference. The default
    loopback   a wire, so that all have one unknown delay in common
    exact      nothing: they are the true times or distances

The microphone places must not all be in one plane, or up and down cannot be
told apart. The answer is printed with how well the measurements fit and how
sure each direction is; nothing is played or recorded. See
docs/room-correction.md."""

import argparse
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import speaker_remap as rm
from speaker_remap import Refused

LEAST_M = 0.005          # no distance is taken to be better known than this
TAPE = 10.0              # a `known` distance counts as this many measurements
TIMINGS = ('speaker', 'loopback', 'exact')


def sound_m_s(celsius):
    return 331.3 * math.sqrt(1.0 + celsius / 273.15)


def read_measured(path, room):
    """Microphone places [(name, xyz)], {speaker: [metres or None]}, the
    timing, and {speaker: metres from the seat}."""
    mics, rows, known = [], {}, {}
    unit, timing, celsius = 'ms', 'speaker', 20.0
    for n, s in rm.lines_of(path):
        if not s:
            continue
        at = '%s:%d: ' % (path, n)
        key, colon, value = s.partition(':')
        words, v = key.split(), value.split()
        if not colon or not words or not v:
            raise Refused(at + "expected 'name: values'")
        try:
            if words[0] == 'microphone' and len(words) == 2:
                if words[1] in [m[0] for m in mics]:
                    raise Refused(at + 'second microphone called ' + words[1])
                if len(v) != 3:
                    raise Refused(at + 'a microphone has metres to the right, forward and up')
                mics.append((words[1], tuple(float(w) for w in v)))
            elif words == ['unit']:
                if v not in (['ms'], ['m']):
                    raise Refused(at + 'unit is ms or m')
                unit = v[0]
            elif words == ['timing']:
                if len(v) != 1 or v[0] not in TIMINGS:
                    raise Refused(at + 'timing is one of: ' + ', '.join(TIMINGS))
                timing = v[0]
            elif words == ['temperature']:
                celsius = float(value)
                if not -30 <= celsius <= 50:
                    raise Refused(at + 'temperature is in degrees C')
            elif len(words) <= 2 and words[-1] in room and words[:-1] in ([], ['known']):
                into = known if len(words) == 2 else rows
                if words[-1] in into:
                    raise Refused(at + 'second line for ' + words[-1])
                into[words[-1]] = [None if w == '-' else float(w) for w in v]
            else:
                raise Refused(at + "unknown setting or speaker '%s' (the room has: %s)" % (key.strip(), ' '.join(room)))
        except ValueError:
            raise Refused(at + 'not a number')
    for name, v in list(rows.items()) + list(known.items()) + mics:
        if any(w is not None and not math.isfinite(w) for w in v):
            raise Refused('%s: %s: not a number' % (path, name))
    for s, v in known.items():
        if len(v) != 1 or v[0] is None or v[0] < 0.1:
            raise Refused('%s: known %s takes one distance in metres' % (path, s))
        known[s] = v[0]
        if s not in rows:
            raise Refused('%s: known %s, but %s is not measured' % (path, s, s))
    for s, v in rows.items():
        if len(v) != len(mics):
            raise Refused('%s: %s has %d numbers for %d microphone lines (write - for one not measured)'
                          % (path, s, len(v), len(mics)))
    scale = 1.0 if unit == 'm' else 1e-3 * sound_m_s(celsius)
    rows = {s: [None if w is None else w * scale for w in v] for s, v in rows.items()}
    return mics, rows, timing, known


# ---------------------------------------------------------------- solving

def solve(a, b):
    """x of a x = b by elimination, for a small square a; None if it has no
    one answer."""
    n = len(b)
    m = [row[:] + [b[i]] for i, row in enumerate(a)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(m[r][c]))
        if abs(m[p][c]) < 1e-13:
            return None
        m[c], m[p] = m[p], m[c]
        for r in range(c + 1, n):
            f = m[r][c] / m[c][c]
            if f:
                for k in range(c, n + 1):
                    m[r][k] -= f * m[c][k]
    x = [0.0] * n
    for r in range(n - 1, -1, -1):
        x[r] = (m[r][n] - sum(m[r][k] * x[k] for k in range(r + 1, n))) / m[r][r]
    return x


class fit:
    """Speakers at places p, and delays o, that make the measured numbers:
    number = distance from microphone to speaker + the delay of its group."""

    def __init__(self, mics, rows, timing, known, start_m):
        self.mics, self.names = mics, sorted(rows)
        self.groups = {'speaker': len(mics), 'loopback': 1, 'exact': 0}[timing]
        self.data = []                              # (speaker, microphone or None, metres, weight)
        for i, s in enumerate(self.names):
            self.data += [(i, k, v, 1.0) for k, v in enumerate(rows[s]) if v is not None]
            if s in known:
                self.data.append((i, None, known[s], TAPE))
        self.x = []
        for s in self.names:
            d = rm.unit(*rm.INTENDED.get(s, (0, 0)))
            self.x += [start_m * w for w in d]
        for g in range(self.groups):
            v = [v for i, k, v, _ in self.data if k is not None and (self.groups == 1 or k == g)]
            self.x.append(sum(v) / len(v) - start_m if v else 0.0)

    def unknowns(self):
        return len(self.x)

    def lines(self, x):
        """For each measurement: how far off it is, and what each unknown
        does to it [(index, slope)], both times its weight."""
        out = []
        n = 3 * len(self.names)
        for i, k, v, w in self.data:
            p = x[3 * i:3 * i + 3]
            d = rm.minus(p, self.mics[k][1] if k is not None else (0.0, 0.0, 0.0))
            far = math.sqrt(rm.dot(d, d)) or 1e-9
            slopes = [(3 * i + j, w * d[j] / far) for j in range(3)]
            off = far - v
            if k is not None and self.groups:
                g = n + (k if self.groups > 1 else 0)
                off += x[g]
                slopes.append((g, w))
            out.append((w * off, slopes))
        return out

    def normal(self, x):
        n = len(x)
        a, b, cost = [[0.0] * n for _ in range(n)], [0.0] * n, 0.0
        for off, slopes in self.lines(x):
            cost += off * off
            for i, si in slopes:
                b[i] -= si * off
                for j, sj in slopes:
                    a[i][j] += si * sj
        return a, b, cost

    def run(self):
        """Levenberg and Marquardt's way. Gives what is left over, squared."""
        damp = 1e-3
        a, b, cost = self.normal(self.x)
        for _ in range(200):
            m = [row[:] for row in a]
            for i in range(len(m)):
                m[i][i] += damp * (m[i][i] + 1e-9)
            step = solve(m, b)
            if step is None:
                damp *= 10
                continue
            x = [u + s for u, s in zip(self.x, step)]
            a2, b2, cost2 = self.normal(x)
            if cost2 <= cost:
                done = cost - cost2 < 1e-16 and max(abs(s) for s in step) < 1e-9
                self.x, a, b, cost, damp = x, a2, b2, cost2, max(damp / 10, 1e-12)
                if done:
                    break
            else:
                damp *= 10
                if damp > 1e12:
                    break
        self.cost = cost
        return cost

    def place(self, s):
        i = self.names.index(s)
        return tuple(self.x[3 * i:3 * i + 3])

    def unsure(self):
        """For each speaker, how unsure its direction is in degrees and its
        distance in metres, for measurements good to one metre; None if the
        measurements do not settle everything."""
        a, _, _ = self.normal(self.x)
        n = len(self.x)
        out = {}
        for i, s in enumerate(self.names):
            cols = []
            for j in range(3):
                col = solve(a, [1.0 if r == 3 * i + j else 0.0 for r in range(n)])
                if col is None or any(not math.isfinite(w) or abs(w) > 1e9 for w in col):
                    return None
                cols.append(col[3 * i:3 * i + 3])
            p = self.place(s)
            far2 = rm.dot(p, p)
            along = sum(p[r] * cols[c][r] * p[c] for r in range(3) for c in range(3)) / far2
            across = cols[0][0] + cols[1][1] + cols[2][2] - along
            out[s] = (math.degrees(math.sqrt(max(across, 0.0) / far2)), math.sqrt(max(along, 0.0)))
        return out


def run(args, say=print):
    layout, room, _ = rm.read_room(args.room)
    mics, rows, timing, known = read_measured(args.measured, room)
    if not mics or not rows:
        raise Refused('%s: needs microphone lines and speaker lines' % args.measured)

    # Up and down are told apart only by microphones out of one plane.
    spread = 0.0
    for a in mics:
        for b in mics:
            for c in mics:
                for d in mics:
                    spread = max(spread, abs(rm.dot(rm.minus(b[1], a[1]),
                                                    rm.cross(rm.minus(c[1], a[1]), rm.minus(d[1], a[1])))))
    if spread < 1e-4:
        raise Refused('the microphone places are all in one plane (or too few, or too close): '
                      'up and down cannot be told apart; add one above or below')

    best = None
    for start_m in (3.0, 1.5, 6.0):
        f = fit(mics, rows, timing, known, start_m)
        numbers = len(f.data)
        if numbers < f.unknowns():
            raise Refused('%d numbers are too few for %d speakers with timing: %s (%d are needed); measure at '
                          'more microphone places, or more speakers' % (numbers, len(rows), timing, f.unknowns()))
        f.run()
        if best is None or f.cost < best.cost:
            best = f
        if best.cost / numbers < 1e-10:
            break
    f = best
    unsure = f.unsure()
    if unsure is None:
        raise Refused('the measurements do not settle where the speakers are; measure at more microphone places')

    spare = numbers - f.unknowns()
    left = math.sqrt(f.cost / numbers)
    good = max(LEAST_M, math.sqrt(f.cost / spare) if spare else 0.0)
    say('%d numbers for %d unknowns; they fit within %.1f mm; each is taken to be good to %.1f cm'
        % (numbers, f.unknowns(), 1e3 * left, 1e2 * good))
    if left > 0.03:
        say('WARNING: that is a poor fit: check the numbers, their signs and the microphone places')
    # One number that the others contradict.
    offs = sorted((abs(off / w), i, k) for (off, _), (i, k, _, w) in zip(f.lines(f.x), f.data))
    most, i, k = offs[-1]
    rest = math.sqrt(sum(o * o for o, _, _ in offs[:-1]) / max(1, len(offs) - 1))
    if most > 0.015 and most > 4.0 * rest:
        say('WARNING: %s %s is %.1f cm from what the other numbers say; measure it again'
            % (f.names[i], 'at microphone ' + mics[k][0] if k is not None else 'by tape', 1e2 * most))
    if not spare:
        say('NOTE: there is no number to spare, so a wrong one cannot show')

    out = ['# From %s, by speaker_positions.py.' % os.path.basename(args.measured),
           '# degrees to the right (left is negative), degrees up, metres']
    say('%-4s %-26s %8s  %s' % ('', 'is', 'metres', 'sure within'))
    for s in room:
        if s not in rows:
            if s != 'LFE':
                say('%-4s not measured' % s)
            continue
        p = f.place(s)
        far = math.sqrt(rm.dot(p, p))
        degrees, metres = unsure[s][0] * good, unsure[s][1] * good
        right, up = rm.angles(p)
        say('%-4s %-26s %8.2f  %.1f degrees, %.2f m%s' % (s, rm.spoken(p), far, degrees, metres,
                                                        '   <-- too unsure to place sounds by' if degrees > 3.0 and s != 'LFE' else ''))
        out.append('%-4s %8.2f %7.2f %6.3f    # within %.1f degrees' % (s + ':', right, up, far, degrees))
    if timing != 'exact' and not known:
        say('NOTE: the distances have a delay in common that only the bend of the sound tells; they are right '
            'against each other, which is what delays need. A line such as "known L: 3.10" settles it')
    text = '\n'.join(out) + '\n'
    if args.out:
        with open(args.out, 'w') as o:
            o.write(text)
        say('wrote ' + args.out)
    else:
        say('')
        say(text.rstrip('\n'))
    return 0


def main(argv=None, say=print):
    p = argparse.ArgumentParser(description=__doc__.split('\n\n')[0], epilog='See docs/room-correction.md.')
    p.add_argument('measured', help='where the microphone was and what was measured there')
    p.add_argument('--room', required=True, help='the room file, for its layout')
    p.add_argument('--out', help='the positions file to write, for speaker_remap.py (default: print it)')
    args = p.parse_args(argv)
    try:
        return run(args, say)
    except Refused as e:
        print('speaker_positions: %s' % e, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
