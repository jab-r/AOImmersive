#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""network_check.py against logs and packets whose figures are known.

Needs no network but this machine's own, and no root."""

import os
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import network_check as nc

failures = 0


def check(ok, what, value=''):
    global failures
    print('%-74s %s  %s' % (what, value, 'ok' if ok else 'FAIL'))
    failures += not ok


def near(a, b, by):
    return abs(a - b) <= by


# ptp4l as the journal has it: each line twice, in two forms.
LOG = """ptp4l[100.000]: selected best master clock 001122.fffe.334455
[100.000] selected best master clock 001122.fffe.334455
ptp4l[100.900]: port 1: UNCALIBRATED to SLAVE on MASTER_CLOCK_SELECTED
[100.900] port 1: UNCALIBRATED to SLAVE on MASTER_CLOCK_SELECTED
ptp4l[101.000]: rms 100 max 300 freq -5000 +/- 20 delay 4000 +/-   1
[101.000] rms 100 max 300 freq -5000 +/- 20 delay 4000 +/-   1
ptp4l[102.000]: rms 200 max 500 freq -5100 +/- 20 delay 4100 +/-   1
[102.000] rms 200 max 500 freq -5100 +/- 20 delay 4100 +/-   1
ptp4l[103.000]: rms 2000000 max 9000000 freq +90000 +/- 800 delay 3900 +/-   1
[103.000] rms 2000000 max 9000000 freq +90000 +/- 800 delay 3900 +/-   1
ptp4l[104.000]: master offset        -40 s2 freq   -5050 path delay      4050
phc2sys[104.500]: CLOCK_REALTIME phc offset       -12 s2 freq   +1000 delay    500
some other line
"""
readings, events = nc.ptp_read(LOG.splitlines())
check(len(readings) == 5, 'ptp: five readings from eleven lines, the doubled ones once', len(readings))
check(len(events) == 2, 'ptp: the master chosen and the port following it', len(events))
said = []
r = nc.ptp_report('test', readings, events, said.append)
check(r['median'] == 100 and r['worst_rms'] == 2000000 and r['max'] == 9000000, 'ptp: median 100 ns, worst 2 ms, largest error 9 ms', r['median'])
check(r['over_1ms'] == 1, 'ptp: one reading over 1 ms', r['over_1ms'])
check(any('3.09 m' in s for s in said), 'ptp: 9 ms said as 3.09 m of sound')
check(any('-5.10 to +90.00 ppm' in s for s in said), 'ptp: the correction in ppm')
said = []
nc.ptp_report('master', *nc.ptp_read(['[13.8] port 1 (eth0): assuming the grand master role']), said.append)
check('this machine is the PTP master' in said[0], 'ptp: a master is told that it is one')


# A stream of 1000 packets a second at 48 kHz, from a clock 50 ppm fast.
def stream(n=20000, ppm=50.0, lose=(), gap_at=None, gap_s=0.03, twice=(), swap=()):
    out, late = [], 0.0
    for i in range(n):
        if i in lose:
            continue
        if i == gap_at:
            late = gap_s
        elif late > 0.0:
            late = max(0.0, late - 0.0009)      # the queue empties
        t = 5.0 + i * 0.001 / (1.0 + ppm * 1e-6) + late
        p = (t, (65000 + i) & 0xffff, (0xfffff000 + i * 48) & 0xffffffff)
        out.append(p)
        if i in twice:
            out.append(p)
    for i in swap:
        out[i], out[i + 1] = (out[i][0], *out[i + 1][1:]), (out[i + 1][0], *out[i][1:])
    return out


s = nc.stream_stats(stream())
check(s['lost'] == 0 and s['again'] == 0 and s['late'] == 0, 'stream: clean, past the ends of both counters: nothing lost', s['lost'])
check(s['rate_hz'] == 48000 and s['frames'] == 48, 'stream: 48 frames a packet at 48000 Hz, found', s['rate_hz'])
check(near(-s['clock_ppm'], 50.0, 0.5), 'stream: the sender\'s clock +50 ppm', '%.2f' % -s['clock_ppm'])
check(s['late_ms'] < 0.01 and s['gaps_over'] == 0, 'stream: no jitter and no gap', '%.4f' % s['late_ms'])
s = nc.stream_stats(stream(lose={100, 101, 5000}, twice={7000}, swap={9000}))
check(s['lost'] == 3 and s['again'] == 1 and s['late'] == 1, 'stream: 3 lost, 1 twice, 1 out of order', (s['lost'], s['again'], s['late']))
s = nc.stream_stats(stream(gap_at=10000))
check(s['gaps_over'] == 1 and near(s['gap_max_ms'], 31.0, 0.1), 'stream: one gap of 31 ms', '%.2f' % s['gap_max_ms'])
check(near(s['late_ms'], 30.0, 0.5) and s['lost'] == 0, 'stream: packets up to 30 ms late, none lost', '%.2f' % s['late_ms'])
check(nc.stream_stats(stream(n=2)) is None, 'stream: two packets say nothing')
s = nc.stream_stats([(i * 0.001, i, i * 50) for i in range(3000)])
check(s['rate_hz'] is None and 'clock_ppm' not in s, 'stream: an unknown rate is not guessed', s['rate_hz'])

# The receivers' announcements.
said = []
nc.hear_report({'10.0.0.5': {'times': [1.0, 3.0, 5.0, 29.0],
                             'first': {'missing_ms': 10},
                             'last': {'name': 'den', 'card': 'den', 'clock': 'PTP', 'receiving': True, 'rate': 48000, 'missing_ms': 42}}},
               30, said.append)
check('4 of about 30 sent (13%)' in said[1] and 'longest silence 24.0 s' in said[1], 'hear: 4 of 30 and 24 s of silence')
check('32 ms' in said[2], 'hear: 32 ms missed in the time')

# The real thing on this machine: packets sent to a port of its own.
try:
    port = 5990
    done = []

    def send():
        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        time.sleep(0.4)
        t = time.monotonic()
        for i in range(1500):
            if i != 700:
                tx.sendto(struct.pack('!BBHII', 0x80, 98, i, i * 48, 0x1234) + bytes(144), ('127.0.0.1', port))
            t += 0.001
            time.sleep(max(0.0, t - time.monotonic()))
        done.append(1)

    threading.Thread(target=send, daemon=True).start()
    said = []
    rc = nc.cmd_stream(nc.argparse.Namespace(group='127.0.0.1', port=port, iface=None, seconds=3, rate=None, gap=5.0), said.append)
    text = '\n'.join(said)
    check(rc == 0 and 'lost 1, came twice 0' in text, 'stream, received: 1 of 1500 lost', rc)
    check('48 frames each at 48000 Hz' in text, 'stream, received: the rate found')
except OSError as e:
    print('stream, received: skipped (%s)' % e)

print('network-check-test: %s' % ('FAIL' if failures else 'ALL PASS'))
sys.exit(1 if failures else 0)
