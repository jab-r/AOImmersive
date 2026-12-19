#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""Measure what the network does to the clock and to the packets.

usage: network_check.py ptp [--seconds N | --minutes N | --since WHEN] [--unit UNIT]... [--file LOG]
       network_check.py stream GROUP [--port P] [--iface IF] [--seconds N] [--rate HZ] [--gap MS]
       network_check.py hear [--seconds N]
       network_check.py ping HOST... [--seconds N]

ptp     how far this machine's clock is from the PTP master's, from what
        ptp4l and phc2sys say in the journal (Linux)
stream  the packets of one stream as they arrive: lost ones, gaps, jitter,
        and the sender's clock against this machine's
hear    how many of the receivers' announcements get here, which is what a
        network leaves of what is said to everyone
ping    the time to other machines and back, every ten seconds

Nothing here needs root, sends sound or changes anything. See
docs/network-check.md for what the figures mean."""

import argparse
import json
import re
import shutil
import socket
import struct
import subprocess
import sys
import time

RATES = (44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000)
DISCOVER_PORT = 5100
DISCOVER_GROUP = '239.69.0.1'
ENDPOINT_WORD = b'aoimmersive-endpoint-1 '
ANNOUNCE_S = 2.0                       # a receiver says what it is this often
SOUND_M_S = 343.0


def quantile(sorted_values, q):
    """The value below which the fraction q of them lies; they are sorted."""
    if not sorted_values:
        return 0.0
    return sorted_values[min(len(sorted_values) - 1, int(q * len(sorted_values)))]


def spoken_ns(ns):
    ns = abs(ns)
    if ns < 1000:
        return '%d ns' % ns
    if ns < 1e6:
        return '%.1f us' % (ns / 1e3)
    return '%.2f ms' % (ns / 1e6)


# ---------------------------------------------------------------- ptp

RMS = re.compile(r'rms\s+(\d+)\s+max\s+(\d+)\s+freq\s+([+-]?\d+)\s+\+/-\s+(\d+)(?:\s+delay\s+(-?\d+)\s+\+/-\s+(\d+))?')
OFFSET = re.compile(r'(?:master|phc|sys) offset\s+(-?\d+)\s+s(\d)\s+freq\s+([+-]?\d+)(?:\s+(?:path )?delay\s+(-?\d+))?')
STAMP = re.compile(r'\[\s*(\d+\.\d+)\]')
EVENTS = ('selected best master clock', 'selected local clock', 'assuming the grand master role',
          ' to SLAVE', ' to MASTER', ' to FAULTY', 'FAULT_DETECTED', 'timed out')


def ptp_read(lines):
    """What a log of ptp4l or phc2sys says: one reading for each second it
    reports on, and what else happened. A line that the journal holds twice
    counts once."""
    seen, readings, events = set(), [], []
    for line in lines:
        stamp = STAMP.search(line)
        text = line[stamp.end():].lstrip(': ') if stamp else line.strip()
        key = (stamp.group(1) if stamp else None, text)
        if stamp and key in seen:
            continue
        seen.add(key)
        m = RMS.search(text)
        if m:
            readings.append({'rms': int(m.group(1)), 'max': int(m.group(2)), 'freq': int(m.group(3)),
                             'delay': int(m.group(5)) if m.group(5) else None})
            continue
        m = OFFSET.search(text)
        if m:
            off = abs(int(m.group(1)))
            readings.append({'rms': off, 'max': off, 'freq': int(m.group(3)),
                             'delay': int(m.group(4)) if m.group(4) else None})
            continue
        if any(e in text for e in EVENTS):
            events.append(text.strip())
    return readings, events


def ptp_report(name, readings, events, out, path=True):
    if not readings:
        if any('grand master' in e or 'selected local clock' in e for e in events):
            out('%s: this machine is the PTP master, so there is nothing to be off from here.' % name)
            out('  Measure on the machines that follow it.')
        else:
            out('%s: no readings.' % name)
        for e in events[-4:]:
            out('  ' + e)
        return None
    rms = sorted(r['rms'] for r in readings)
    worst = max(r['max'] for r in readings)
    med, p95 = quantile(rms, 0.5), quantile(rms, 0.95)
    out('%s: %d readings' % (name, len(readings)))
    out('  off by (rms)             median %s, 95 in 100 under %s, worst %s' % (spoken_ns(med), spoken_ns(p95), spoken_ns(rms[-1])))
    far = worst * 1e-9 * SOUND_M_S
    out('  largest single error     %s, the time sound takes for %s' % (
        spoken_ns(worst), '%.2f m' % far if far >= 1.0 else '%.1f cm' % (far * 100) if far >= 0.01 else '%.2f mm' % (far * 1e3)))
    delays = sorted(r['delay'] for r in readings if r['delay'] is not None)
    if delays and path:
        out('  path delay               median %s, from %s to %s' % (spoken_ns(quantile(delays, 0.5)), spoken_ns(delays[0]), spoken_ns(delays[-1])))
    freqs = [r['freq'] for r in readings]
    out('  clock corrected by       %+.2f to %+.2f ppm' % (min(freqs) / 1e3, max(freqs) / 1e3))
    bad = sum(1 for r in rms if r > 1000000)
    if bad:
        out('  readings over 1 ms       %d of %d' % (bad, len(rms)))
    if events:
        out('  %d change%s of state or master, the last: %s' % (len(events), '' if len(events) == 1 else 's', events[-1]))
    spread = delays[-1] - delays[0] if delays and path else 0
    if bad or spread > 1000000:
        out('  => At times the clock is far off: packets on the way from the master are held somewhere.')
        out('     Find where with "stream" and with "ping" between pairs of machines.')
    elif med < 1000:
        out('  => As good as timestamps taken by the network card give.')
    elif med < 100000:
        out('  => Fine for listening: less than 3.4 cm of distance between two speakers.')
    else:
        out('  => Poor: speakers on this clock are apart by the centimetres above.')
    return {'median': med, 'p95': p95, 'worst_rms': rms[-1], 'max': worst, 'over_1ms': bad, 'events': len(events)}


MASTER = 'aoimmersive-ptp-master@*'
UNITS = {'aoimmersive-ptp': 'the network card\'s clock against the PTP master\'s',
         'aoimmersive-clock': 'the system\'s clock against the network card\'s',
         MASTER: 'this machine as the PTP master'}


def journal(unit, since=None, seconds=None):
    cmd = ['journalctl', '-u', unit, '--no-pager', '-o', 'cat']
    if seconds is not None:
        cmd += ['--since', 'now', '-f']
        try:
            return subprocess.run(cmd, capture_output=True, text=True, timeout=seconds).stdout.splitlines()
        except subprocess.TimeoutExpired as e:
            got = e.stdout or b''
            return (got.decode(errors='replace') if isinstance(got, bytes) else got).splitlines()
    return subprocess.run(cmd + ['--since', since], capture_output=True, text=True).stdout.splitlines()


def cmd_ptp(a, out=print):
    if a.file:
        with (sys.stdin if a.file == '-' else open(a.file, errors='replace')) as f:
            readings, events = ptp_read(f)
        return 0 if ptp_report(a.file, readings, events, out) else 1
    if not shutil.which('journalctl'):
        out('ptp: this reads the journal of ptp4l and phc2sys, which is on Linux.')
        out('A log saved there can be read here with --file.')
        return 2
    units = a.unit or list(UNITS)
    if a.minutes:
        a.since = '-%dmin' % a.minutes
    if a.since is None:
        out('Reading for %d s ...' % a.seconds)
        import concurrent.futures
        with concurrent.futures.ThreadPoolExecutor(len(units)) as pool:
            logs = list(pool.map(lambda u: journal(u, seconds=a.seconds), units))
    else:
        logs = [journal(u, since=a.since) for u in units]
    got = 0
    for unit, lines in zip(units, logs):
        if not lines and not a.unit:
            continue                   # a service this machine does not have
        readings, events = ptp_read(lines)
        name = '%s, %s' % (unit, UNITS[unit]) if unit in UNITS else unit
        got += ptp_report(name, readings, events, out, path=unit != 'aoimmersive-clock') is not None or bool(events)
    if not got and not a.unit:
        # A master says that it is one when it starts, and nothing after.
        before = subprocess.run(['journalctl', '-u', MASTER, '--no-pager', '-o', 'cat', '-n', '200'], capture_output=True, text=True).stdout
        if 'grand master' in before:
            got = 1
            ptp_report(MASTER, [], ['assuming the grand master role'], out)
    if not got:
        out('ptp: none of %s said anything. Is PTP installed here (install-rx.sh, or the sender\'s ptp-master)?' % ', '.join(units))
    return 0 if got else 1


# ------------------------------------------------------------- stream

def stream_stats(packets, rate_hz=None, gap_ms=5.0):
    """Figures for one stream from (arrival in seconds, sequence number, RTP
    timestamp) of each packet, in the order they came."""
    n = len(packets)
    if n < 3:
        return None
    t0, s0, ts0 = packets[0]
    seqs, stamps = [], []
    last_s, last_ts = s0, ts0
    ext_s, ext_ts = 0, 0
    for _, s, ts in packets:           # past the ends of 16 and 32 bits
        ext_s += ((s - last_s + 0x8000) & 0xffff) - 0x8000
        ext_ts += ((ts - last_ts + 0x80000000) & 0xffffffff) - 0x80000000
        last_s, last_ts = s, ts
        seqs.append(ext_s)
        stamps.append(ext_ts)
    unique = set(seqs)
    span = max(seqs) - min(seqs) + 1
    high, late = seqs[0], 0
    for s in seqs[1:]:
        if s < high:
            late += 1
        high = max(high, s)
    times = [p[0] - t0 for p in packets]
    dts = sorted(b - a for a, b in zip(times, times[1:]))
    seconds = times[-1] or 1e-9
    by_seq = sorted(zip(seqs, stamps))
    steps = sorted(b[1] - a[1] for a, b in zip(by_seq, by_seq[1:]) if b[0] - a[0] == 1)
    step = quantile(steps, 0.5) if steps else 0
    if rate_hz is None and step > 0:
        guess = step * (len(unique) - 1) / seconds
        near = min(RATES, key=lambda r: abs(r - guess))
        rate_hz = near if abs(near - guess) < 0.02 * near else None
    r = {'packets': n, 'seconds': seconds, 'per_s': (n - 1) / seconds,
         'lost': span - len(unique), 'again': n - len(unique), 'late': late,
         'gap_median_ms': quantile(dts, 0.5) * 1e3, 'gap_999_ms': quantile(dts, 0.999) * 1e3,
         'gap_max_ms': dts[-1] * 1e3, 'gaps_over': sum(1 for d in dts if d * 1e3 > gap_ms),
         'frames': step, 'rate_hz': rate_hz}
    if rate_hz:
        # How long after its own timestamp each packet came, less the straight
        # line through that: the line is the two clocks, the rest the network.
        xs = [st / rate_hz for st in stamps]
        ds = [t - x for t, x in zip(times, xs)]
        mx, md = sum(xs) / n, sum(ds) / n
        sxx = sum((x - mx) ** 2 for x in xs)
        slope = sum((x - mx) * (d - md) for x, d in zip(xs, ds)) / sxx if sxx else 0.0
        rest = [d - md - slope * (x - mx) for x, d in zip(xs, ds)]
        jitter = 0.0
        for a, b in zip(ds, ds[1:]):   # as RFC 3550 has it
            jitter += (abs(b - a) - jitter) / 16.0
        r.update(clock_ppm=slope * 1e6, early_ms=-min(rest) * 1e3, late_ms=max(rest) * 1e3, jitter_ms=jitter * 1e3)
    return r


def stream_report(name, r, gap_ms, out):
    if r is None:
        out('%s: too few packets to say anything.' % name)
        return
    out('%s: %d packets in %.1f s, %.0f a second%s' % (
        name, r['packets'], r['seconds'], r['per_s'],
        ', %d frames each at %d Hz' % (r['frames'], r['rate_hz']) if r['rate_hz'] else ''))
    out('  lost %d, came twice %d, out of order %d' % (r['lost'], r['again'], r['late']))
    out('  time between packets     median %.3f ms, 999 in 1000 under %.2f ms, longest %.2f ms' % (r['gap_median_ms'], r['gap_999_ms'], r['gap_max_ms']))
    out('  gaps over %g ms          %d' % (gap_ms, r['gaps_over']))
    if 'clock_ppm' in r:
        out('  against an even pace     up to %.2f ms early and %.2f ms late; jitter %.3f ms' % (r['early_ms'], r['late_ms'], r['jitter_ms']))
        out('  sender\'s clock           %+.1f ppm against this machine\'s%s' % (
            -r['clock_ppm'], '' if r['seconds'] >= 20 else ' (rough: measure 20 s or more)'))
    else:
        out('  the rate is not one I know; give --rate HZ for the jitter and the clocks')
    if r['lost']:
        out('  => Sound is lost, unless the stream is sent twice and the other copy came.')
    elif r['gaps_over']:
        out('  => Nothing lost, but packets are held somewhere and let go in clumps: a receiver')
        out('     plays on if its --latency is longer than the longest gap; PTP on this path suffers.')
    else:
        out('  => Nothing lost and an even pace.')


def address_of(iface):
    """The IPv4 address of an interface given by name or by address."""
    try:
        socket.inet_aton(iface)
        if iface.count('.') == 3:
            return iface
    except OSError:
        pass
    for cmd in (['ip', '-4', '-o', 'addr', 'show', 'dev', iface], ['ifconfig', iface]):
        if not shutil.which(cmd[0]):
            continue
        m = re.search(r'inet (?:addr:)?(\d+\.\d+\.\d+\.\d+)', subprocess.run(cmd, capture_output=True, text=True).stdout)
        if m:
            return m.group(1)
    raise SystemExit('stream: no IPv4 address on the interface %s' % iface)


def kernel_time(sock):
    """Have the kernel say when each packet came, where it can (Linux)."""
    try:
        sock.setsockopt(socket.SOL_SOCKET, getattr(socket, 'SO_TIMESTAMPNS', 35), 1)
        return sys.platform.startswith('linux')
    except OSError:
        return False


def receive(sock, kernel, size=2048):
    if not kernel:
        data, src = sock.recvfrom(size)
        return data, src, time.monotonic()
    data, anc, _, src = sock.recvmsg(size, 64)
    for level, kind, value in anc:
        if level == socket.SOL_SOCKET and len(value) >= 16:
            sec, nsec = struct.unpack('ll', value[:16])
            return data, src, sec + nsec * 1e-9
    return data, src, time.time()


def cmd_stream(a, out=print):
    mine = address_of(a.iface) if a.iface else '0.0.0.0'
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, 'SO_REUSEPORT') and sys.platform == 'darwin':
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    multicast = 224 <= int(a.group.split('.')[0]) <= 239
    try:
        sock.bind((a.group if multicast and sys.platform.startswith('linux') else '', a.port))
        if multicast:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(a.group) + socket.inet_aton(mine))
    except OSError as e:
        raise SystemExit('stream: cannot listen to %s port %d: %s' % (a.group, a.port, e))
    kernel = kernel_time(sock)
    sock.settimeout(0.5)
    out('Listening to %s port %d for %d s ...' % (a.group, a.port, a.seconds))
    streams, other = {}, 0
    end = time.monotonic() + a.seconds
    while time.monotonic() < end:
        try:
            data, src, when = receive(sock, kernel)
        except socket.timeout:
            continue
        if len(data) < 12 or data[0] >> 6 != 2:
            other += 1
            continue
        seq, ts, ssrc = struct.unpack('!HII', data[2:12])
        streams.setdefault((src[0], ssrc), []).append((when, seq, ts))
    if not streams:
        out('Nothing came. A sender stops sending 30 s after the last program (--idle-stop): is something playing?')
        if multicast:
            out('And multicast gets here only if the sender\'s --ttl lets it leave the sender, and the network passes it.')
        return 1
    for (src, ssrc), packets in sorted(streams.items()):
        stream_report('from %s (stream %08x)' % (src, ssrc), stream_stats(packets, a.rate, a.gap), a.gap, out)
    if other:
        out('%d packets were not RTP.' % other)
    if not kernel:
        out('Times are taken in this program, good to about 0.1 ms; on Linux the kernel takes them.')
    return 0


# --------------------------------------------------------------- hear

def cmd_hear(a, out=print):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, 'SO_REUSEPORT') and sys.platform == 'darwin':
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    try:
        sock.bind(('', DISCOVER_PORT))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(DISCOVER_GROUP) + socket.inet_aton('0.0.0.0'))
    except OSError as e:
        raise SystemExit('hear: cannot listen on port %d: %s' % (DISCOVER_PORT, e))
    sock.settimeout(0.5)
    out('Listening for receivers for %d s ...' % a.seconds)
    heard = {}
    start = time.monotonic()
    while time.monotonic() - start < a.seconds:
        try:
            data, src = sock.recvfrom(4096)
        except socket.timeout:
            continue
        if not data.startswith(ENDPOINT_WORD):
            continue
        try:
            said = json.loads(data[len(ENDPOINT_WORD):].decode(errors='replace'))
        except ValueError:
            continue
        h = heard.setdefault(src[0], {'times': [], 'first': said})
        h['times'].append(time.monotonic() - start)
        h['last'] = said
    hear_report(heard, a.seconds, out)
    return 0 if heard else 1


def hear_report(heard, seconds, out):
    if not heard:
        out('No receiver was heard. One says what it is every %g s to everyone on its network.' % ANNOUNCE_S)
        return
    # Each is said twice, to the broadcast address and to the group.
    sent = int(seconds / ANNOUNCE_S) * 2
    for addr, h in sorted(heard.items()):
        said, first, t = h['last'], h['first'], h['times']
        quiet = max([b - c for c, b in zip([0.0] + t, t + [float(seconds)])])
        out('%s at %s, room %s, clock %s, %s' % (
            said.get('name', '?'), addr, said.get('card') or '(none)', said.get('clock', '?'),
            'receiving at %s Hz' % said.get('rate') if said.get('receiving') else 'not receiving'))
        out('  announcements heard      %d of about %d sent (%d%%); longest silence %.1f s' % (
            len(t), sent, min(100, round(100.0 * len(t) / sent)) if sent else 0, quiet))
        if 'missing_ms' in said and 'missing_ms' in first:
            out('  sound it says it missed  %d ms in this time' % (said['missing_ms'] - first['missing_ms']))
        if len(t) * 2 <= sent:
            out('  => The network drops what is said to everyone: this machine and that receiver may')
            out('     not find each other. On Wi-Fi the usual reason is multicast that fills the air.')
        else:
            out('  => Heard well.')


# --------------------------------------------------------------- ping

PING = re.compile(r'= ([\d.]+)/([\d.]+)/([\d.]+)')
PING_LOSS = re.compile(r'([\d.]+)% packet loss')


def ping_once(host, count=40, interval=0.2):
    r = subprocess.run(['ping', '-n', '-q', '-c', str(count), '-i', str(interval), host], capture_output=True, text=True)
    m, loss = PING.search(r.stdout), PING_LOSS.search(r.stdout)
    if not m:
        return None
    return float(m.group(2)), float(m.group(3)), float(loss.group(1)) if loss else 0.0


def cmd_ping(a, out=print):
    if not shutil.which('ping'):
        raise SystemExit('ping: there is no ping program here')
    import concurrent.futures
    out('time     ' + '  '.join('%-28s' % ('%s avg/max ms, lost' % h)[:28] for h in a.host))
    worst = {h: 0.0 for h in a.host}
    end = time.monotonic() + a.seconds
    with concurrent.futures.ThreadPoolExecutor(len(a.host)) as pool:
        while time.monotonic() < end:
            got = list(pool.map(ping_once, a.host))
            cells = []
            for h, g in zip(a.host, got):
                if g is None:
                    cells.append('%-28s' % 'no answer')
                else:
                    worst[h] = max(worst[h], g[1])
                    cells.append('%-28s' % ('%.2f / %.2f, %g%%' % g))
            out(time.strftime('%H:%M:%S ') + '  '.join(cells))
    out('worst: ' + ', '.join('%s %.2f ms' % (h, w) for h, w in worst.items()))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, usage=argparse.SUPPRESS)
    sub = p.add_subparsers(dest='what')
    s = sub.add_parser('ptp')
    s.add_argument('--seconds', type=int, default=60)
    s.add_argument('--minutes', type=int, help='what the journal holds of the last so many minutes, in place of measuring now')
    s.add_argument('--since', help='the same from a time on, as journalctl takes it: "21:00", "yesterday"')
    s.add_argument('--unit', action='append', help='a service to read in place of the usual ones')
    s.add_argument('--file', help='a saved log of ptp4l or phc2sys; - for standard input')
    s = sub.add_parser('stream')
    s.add_argument('group', help='the stream\'s multicast address, or any address to take what comes to the port')
    s.add_argument('--port', type=int, default=5004)
    s.add_argument('--iface', help='the interface to listen on, by name or address')
    s.add_argument('--seconds', type=int, default=20)
    s.add_argument('--rate', type=int, help='the stream\'s sampling rate, if it is not found')
    s.add_argument('--gap', type=float, default=5.0, help='count gaps longer than this many ms (5)')
    s = sub.add_parser('hear')
    s.add_argument('--seconds', type=int, default=30)
    s = sub.add_parser('ping')
    s.add_argument('host', nargs='+')
    s.add_argument('--seconds', type=int, default=60)
    a = p.parse_args(argv)
    if not a.what:
        print(__doc__)
        return 2
    return {'ptp': cmd_ptp, 'stream': cmd_stream, 'hear': cmd_hear, 'ping': cmd_ping}[a.what](a)


if __name__ == '__main__':
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
