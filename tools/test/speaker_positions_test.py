#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""speaker_positions.py against measurements that are made here, of speakers
whose places are known."""

import math
import os
import random
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import speaker_positions as sp
import speaker_remap as rm

failures = 0


def check(ok, what, value=''):
    global failures
    print('%-78s %s  %s' % (what, value, 'ok' if ok else 'FAIL'))
    failures += not ok


# A lopsided 7.1.4 room: degrees to the right, up, and metres.
ROOM = {'L': (-22, 0, 3.1), 'R': (31, 2, 2.95), 'C': (1, 0, 3.0), 'LFE': (10, -8, 3.3),
        'Lss': (-75, 0, 2.0), 'Rss': (95, 3, 2.1), 'Lrs': (-152, 0, 2.5), 'Rrs': (141, 5, 2.4),
        'Ltf': (-40, 38, 2.6), 'Rtf': (45, 33, 2.6), 'Ltr': (-120, 50, 2.4), 'Rtr': (133, 36, 2.5)}
MICS = [('seat', (0, 0, 0)), ('right', (0.4, 0, 0)), ('forward', (0, 0.4, 0)), ('up', (0, 0, 0.4))]


def place(s, room=ROOM):
    return tuple(room[s][2] * w for w in rm.unit(room[s][0], room[s][1]))


def measured(timing, mics=MICS, room=ROOM, unit='ms', celsius=20.0, noise_m=0.0, extra='', skip=(), seed=1):
    """The file that a measurement of the room would give."""
    rng = random.Random(seed)
    c = sp.sound_m_s(celsius)
    s = ''.join('microphone %s: %g %g %g\n' % ((n,) + m) for n, m in mics)
    s += 'unit: %s\ntiming: %s\n' % (unit, timing) + ('temperature: %g\n' % celsius if celsius != 20.0 else '') + extra
    first = sorted(room)[0]
    for name in room:
        row = []
        for k, (_, m) in enumerate(mics):
            d = math.dist(place(name, room), m) + rng.gauss(0.0, noise_m)
            if timing == 'speaker':
                d -= math.dist(place(first, room), m)       # the reference speaker's sound
            elif timing == 'loopback':
                d += 17.0                                   # 50 ms of buffers
            row.append('-' if (name, k) in skip else '%.9g' % (d if unit == 'm' else 1e3 * d / c))
        s += '%s: %s\n' % (name, ' '.join(row))
    return s


def find(tmp, text, layout='7.1.4'):
    """Runs the tool; gives its code, what it said, and the positions found."""
    room = os.path.join(tmp, 'room.conf')
    with open(room, 'w') as f:
        f.write('layout: %s\n' % layout)
    m, out = os.path.join(tmp, 'measured.txt'), os.path.join(tmp, 'positions.txt')
    with open(m, 'w') as f:
        f.write(text)
    if os.path.exists(out):
        os.remove(out)
    said = []
    code = sp.main([m, '--room', room, '--out', out], said.append)
    found = rm.read_positions(out, rm.LAYOUTS[layout])[0] if code == 0 else {}
    return code, '\n'.join(said), found


def refused(tmp, text, says, layout='7.1.4'):
    r, w = os.pipe()
    keep = os.dup(2)
    os.dup2(w, 2)
    try:
        code, _, _ = find(tmp, text, layout)
    finally:
        sys.stderr.flush()
        os.dup2(keep, 2)
        os.close(w)
    err = os.read(r, 65536).decode()
    os.close(r)
    if code != 1 or says not in err:
        print('  got %d and %r, not %r' % (code, err, says))
    return code == 1 and says in err


def worst(found, room=ROOM):
    """The most that a direction is off, in degrees, and a distance against
    that of L, in metres."""
    a = max(rm.between(found[s][0], place(s, room)) for s in room)
    d = max(abs((found[s][1] - found['L'][1]) - (room[s][2] - room['L'][2])) for s in room)
    return a, d


with tempfile.TemporaryDirectory() as tmp:
    for timing in sp.TIMINGS:
        code, said, found = find(tmp, measured(timing))
        a, d = worst(found) if code == 0 else (99, 99)
        check(code == 0 and a < 0.02 and d < 0.002, 'timing: %s finds every speaker of a lopsided room' % timing, '%.4f deg, %.1f mm' % (a, 1e3 * d))
    check(abs(found['Rss'][1] - 2.1) < 0.002, 'true distances give true distances', '%.3f m' % found['Rss'][1])

    code, said, found = find(tmp, measured('speaker', unit='m'))
    check(code == 0 and worst(found)[0] < 0.02, 'metres are read as well as milliseconds')
    code, said, found = find(tmp, measured('speaker', celsius=30.0))
    check(code == 0 and worst(found)[0] < 0.02, 'in a warm room sound is faster')
    code, said, wrong = find(tmp, measured('speaker', celsius=30.0).replace('temperature: 30\n', ''))
    check(worst(wrong)[0] > 0.1, 'and the temperature matters', '%.2f deg' % worst(wrong)[0])

    # The delay in common is weakly known; one distance by tape settles it.
    code, said, found = find(tmp, measured('speaker', noise_m=0.003))
    loose = abs(found['Rss'][1] - 2.1)
    check(worst(found)[1] < 0.02, 'and they are, with 3 mm of error', '%.1f mm' % (1e3 * worst(found)[1]))
    check('delay in common' in said, 'without a known distance, that the distances are only right against each other is said')
    code, said, found = find(tmp, measured('speaker', noise_m=0.003, extra='known L: 3.1\n'))
    check(code == 0 and abs(found['L'][1] - 3.1) < 0.005 and abs(found['Rss'][1] - 2.1) < 0.02 and 'delay in common' not in said,
          'a distance by tape settles them all', '%.3f m, without it %.3f m off' % (found['Rss'][1], loose))

    # Measurements that are not exact: 3 mm each, at six microphone places.
    six = MICS + [('left', (-0.4, 0, 0)), ('back', (0, -0.4, 0))]
    within, total = 0, 0
    for seed in range(5):
        code, said, found = find(tmp, measured('speaker', mics=six, noise_m=0.003, seed=seed))
        claimed = {l.split()[0]: float(l.split('degrees,')[0].split()[-1])
                   for l in said.split('\n') if l.split() and l.split()[0] in ROOM and 'degrees,' in l}
        for s in ROOM:
            if s != 'LFE':
                total += 1
                within += rm.between(found[s][0], place(s)) <= 2.5 * claimed[s]
    a = worst(found)[0]
    check(a < 1.5, 'with 3 mm of error at six places the directions are still near', '%.2f deg' % a)
    check(within >= 0.95 * total, 'and nearly all within two and a half times what is claimed', '%d of %d' % (within, total))
    check('good to 0.5 cm' in said, 'no distance is taken to be better than 5 mm')

    # A wrong number shows.
    bad = measured('speaker', mics=six).split('\n')
    row = [l for l in bad if l.startswith('Rtf: ')][0]
    first = 'Rtf: ' + row.split()[1]
    bad = '\n'.join(bad)
    code, said, found = find(tmp, bad.replace(first, 'Rtf: %.6f' % (float(row.split()[1]) + 1.0)))
    check(code == 0 and 'poor fit' in said and 'WARNING: Rtf at microphone seat is' in said, 'a number that is 1 ms out gives a warning, and is named')
    code, said, found = find(tmp, bad.replace(first, 'Rtf: %.6f' % (float(row.split()[1]) + 0.1)))
    check(code == 0 and 'poor fit' not in said and 'WARNING: Rtf at microphone seat is' in said, 'one that is 0.1 ms out is named too')
    check(all('WARNING' not in find(tmp, measured('speaker', mics=six, noise_m=0.003, seed=n))[1] for n in range(10)),
          'and 3 mm of error everywhere gives none')

    # What cannot be told.
    flat = [('seat', (0, 0, 0)), ('right', (0.4, 0, 0)), ('forward', (0, 0.4, 0)), ('left', (-0.4, 0, 0))]
    check(refused(tmp, measured('exact', mics=flat), 'all in one plane'), 'microphones in one plane are refused')
    two = {s: ROOM[s] for s in ('L', 'R')}
    check(refused(tmp, measured('speaker', room=two), 'too few', 'stereo'), 'two speakers and four places are too few against a reference speaker')
    code, said, found = find(tmp, measured('loopback', room=two), 'stereo')
    check(code == 0 and worst(found, two)[0] < 0.02 and 'no number to spare' not in said, 'but enough with a wire')
    code, said, found = find(tmp, measured('exact', room={'L': ROOM['L']}, mics=MICS[:3] + [('up', (0, 0, 0.4))]), 'stereo')
    check(code == 0 and 'R    not measured' in said, 'a speaker that is not measured is said to be missing')
    code, said, found = find(tmp, measured('speaker', mics=six, skip={('Ltr', 4), ('C', 0)}))
    check(code == 0 and worst(found)[0] < 0.02, 'a number may be left out with -')

    # Speakers given as measured go on into the other tool.
    code, said, found = find(tmp, measured('speaker'))
    said = []
    code = rm.main([os.path.join(tmp, 'positions.txt'), '--room', os.path.join(tmp, 'room.conf'), '--out', os.path.join(tmp, 'remap')], said.append)
    check(code == 0 and any(l.startswith('Ltr ') and 'Lrs' in l for l in said), 'speaker_remap.py reads what was written')

    # Refusals.
    head = ''.join('microphone %s: %g %g %g\n' % ((n,) + m) for n, m in MICS)
    check(refused(tmp, head + 'L: 1 2 3\n', 'L has 3 numbers for 4 microphone lines'), 'a row with too few numbers is refused')
    check(refused(tmp, head + 'Lx: 1 2 3 4\n', "unknown setting or speaker 'Lx'"), 'a speaker that the room has not')
    check(refused(tmp, head + 'timing: sometimes\n', 'timing is one of'), 'a timing that is none')
    check(refused(tmp, head + 'L: 1 2 x 4\n', 'not a number'), 'a number that is none')
    check(refused(tmp, head + 'microphone up: 0 0 1\n', 'second microphone called up'), 'two microphones of one name')
    check(refused(tmp, head + 'L: 1 2 3 4\nknown R: 3\n', 'R is not measured'), 'a known distance of a speaker that is not measured')

sys.exit(1 if failures else 0)
