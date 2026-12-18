#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""ravenna-control: a web page for the rooms that a Mac sends to.

A room is a sound device of the virtual audio device (install-vad.sh) with a
ravenna-tx of its own, which this program keeps running. The page shows the
rooms with their receivers, and the rooms that receivers on the network ask
for, which are the ones that can be made here: a room's name is the
receivers' to give; it sets which room the Mac plays to, the
headroom of a mix and the volume of the Mac's own sound devices. See
docs/mac-sender.md, "The page".

Needs only the Python 3 that macOS has, ravenna-tx and sound-devices.
"""

import argparse
import collections
import ipaddress
import json
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DISCOVER_PORT = int(os.environ.get('RAVENNA_DISCOVER_PORT', '5100'))
DISCOVER_GROUP = '239.69.0.1'
ENDPOINT_WORD = b'aoimmersive-endpoint-1 '
ENDPOINT_GONE_S = 7.0
# The speakers of each layout, in the order of sender/src/speakers.cpp.
LAYOUTS = collections.OrderedDict((
    ('stereo', ['L', 'R']),
    ('quad', ['L', 'R', 'Lss', 'Rss']),
    ('5.1', ['L', 'R', 'C', 'LFE', 'Lss', 'Rss']),
    ('7.1', ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs']),
    ('7.1.4', ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Ltf', 'Rtf', 'Ltr', 'Rtr']),
    ('7.1.6', ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr']),
    ('9.1.6', ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Lw', 'Rw', 'Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr']),
))
LEVELS = (None, 9.0, 6.0, 3.0, 0.0)      # None: the automatic one, which cannot clip
LEVEL = 3.0
UID = 'AOImmersive:'                     # of a room's sound device, before its name (vad/vad.cpp)
MAX_ROOMS = 16
# A room's streams begin at 239.69.(100+N).10, apart from those that
# install-tx.sh gives the rooms of a Linux sender, 239.69.N.10. It answers
# receivers at port 5103+N, as there: they ask only the 20 ports from 5104
# (UNICAST_PORTS in receiver/src/unicast.h), and the Mac is another address.
GROUPS_FROM = 100
PORTS_FROM = 5103
NUMBERS = 20
AGAIN_S = 3.0                            # before a sender that ended is started again
ROOM_NAME = re.compile(r'[a-z][a-z0-9]{0,14}$')
IFACE_NAME = re.compile(r'[a-z]+[0-9]+$')
LOG_LINES = 200
STATS = re.compile(r'packets=(\d+) late=(\d+) .*restarts=(\d+) underruns=(\d+) send_errors=(\d+)')


class Endpoints:
    """Hears what receivers say of themselves (receiver/src/discover.h); as in player/ravenna_player.py."""

    def __init__(self):
        self.lock = threading.Lock()
        self.seen = collections.OrderedDict()      # (address, name, DAC) -> what it said last
        self.why = ''
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, 'SO_REUSEPORT'):
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            s.bind(('', DISCOVER_PORT))
        except OSError as e:
            self.why = 'port %d: %s' % (DISCOVER_PORT, e.strerror)
            return
        try:                                       # without the group the broadcasts still arrive
            s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                         socket.inet_aton(DISCOVER_GROUP) + socket.inet_aton('0.0.0.0'))
        except OSError:
            pass
        threading.Thread(target=self.hear, args=(s,), daemon=True).start()

    def hear(self, s):
        while True:
            try:
                msg, (address, _) = s.recvfrom(2000)
            except OSError:
                time.sleep(0.5)
                continue
            if not msg.startswith(ENDPOINT_WORD) or len(msg) > 1400:
                continue
            try:
                said = json.loads(msg[len(ENDPOINT_WORD):])
                e = {'address': address, 'heard': time.monotonic()}
                for key in ('name', 'dac', 'card', 'speakers', 'groups', 'sender', 'clock'):
                    e[key] = str(said.get(key, ''))[:400]
                e['receiving'] = said.get('receiving') is True
                for key in ('rate', 'missing_ms', 'up_s'):
                    e[key] = int(said.get(key, 0))
            except (ValueError, TypeError, AttributeError):
                continue
            with self.lock:
                self.seen[(address, e['name'], e['dac'])] = e
                while len(self.seen) > 200:
                    self.seen.popitem(last=False)

    def now(self):
        with self.lock:
            for key in [k for k, e in self.seen.items() if time.monotonic() - e['heard'] > ENDPOINT_GONE_S]:
                del self.seen[key]
            return [{k: v for k, v in e.items() if k != 'heard'} for e in self.seen.values()]


def interfaces():
    """The network interfaces that have an address on a network, with it."""
    try:
        out = subprocess.run(['/sbin/ifconfig'], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    found, name = [], None
    for line in out.splitlines():
        if line and not line[0].isspace():
            name = line.split(':')[0]
        m = re.match(r'\s+inet (\S+) .*broadcast', line)
        if m and name and IFACE_NAME.match(name):
            found.append({'name': name, 'address': m.group(1)})
    return found


class Devices:
    """This Mac's sound devices, asked of sound-devices every few seconds."""

    def __init__(self, tool):
        self.tool = tool
        self.lock = threading.Lock()
        self.list, self.why = [], ''
        self.made = None                     # the rooms, as (name, layout); None without the driver
        self.look()
        threading.Thread(target=self.keep, daemon=True).start()

    def look(self):
        try:
            r = subprocess.run([self.tool], capture_output=True, text=True, timeout=10)
            found = json.loads(r.stdout)
            why = ''
        except (OSError, subprocess.SubprocessError, ValueError) as e:
            found, why = None, str(e)
        made = None
        try:
            r = subprocess.run([self.tool, 'rooms'], capture_output=True, text=True, timeout=10)
            if r.returncode == 0:
                made = [tuple(x.split('=', 1)) for x in r.stdout.strip().split(';') if '=' in x]
                made = [m for m in made if ROOM_NAME.match(m[0]) and m[1] in LAYOUTS]
        except (OSError, subprocess.SubprocessError):
            pass
        with self.lock:
            if found is not None:
                self.list = found
            self.why = why
            self.made = made

    def keep(self):
        while True:
            time.sleep(3.0)
            self.look()

    def now(self):
        with self.lock:
            return [dict(d) for d in self.list]

    def rooms(self):
        with self.lock:
            return None if self.made is None else list(self.made)

    def change(self, *args):
        """Returns '' or why it could not."""
        try:
            r = subprocess.run([self.tool] + list(args), capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.SubprocessError) as e:
            return str(e)
        self.look()
        return '' if r.returncode == 0 else (r.stderr.strip() or 'it could not be changed')


class Sender:
    """The ravenna-tx of one room, while it runs, and what it has said."""

    def __init__(self):
        self.lock = threading.Lock()
        self.proc = None
        self.args = None
        self.ended = 0.0
        self.log = collections.deque(maxlen=LOG_LINES)
        self.said = {'state': 'stopped'}

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def start(self, args):
        with self.lock:
            self.args = args
            self.log.clear()
            self.said = {'state': 'starting', 'streams': []}
            try:
                self.proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                             stderr=subprocess.STDOUT, text=True, errors='replace', bufsize=1)
            except OSError as e:
                self.proc = None
                self.ended = time.monotonic()
                self.said = {'state': 'stopped', 'error': '%s: %s' % (args[0], e.strerror)}
                return
            threading.Thread(target=self.follow, args=(self.proc,), daemon=True).start()

    def follow(self, proc):
        last = ''
        for line in proc.stdout:
            line = line.rstrip('\n')
            if not line:
                continue
            with self.lock:
                if proc is not self.proc:
                    continue
                self.log.append(line)
                said = self.said
                text = line[len('ravenna-tx: '):] if line.startswith('ravenna-tx: ') else ''
                m = STATS.search(text)
                if line.startswith('AOImmersive '):
                    part = line.split()
                    if len(part) >= 4:
                        said['streams'].append({'speaker': part[2], 'group': part[3]})
                elif m:
                    said['stats'] = dict(zip(('packets', 'late', 'restarts', 'underruns', 'send_errors'), map(int, m.groups())))
                    if not text.startswith('done'):
                        said['state'] = 'sending'
                elif text.startswith('waiting for PTP'):
                    said['state'], said['waiting'] = 'waiting', 'for PTP'
                elif text.startswith('still waiting: '):
                    said['state'], said['waiting'] = 'waiting', text[len('still waiting: '):]
                elif text.startswith('PTP locked'):
                    said['state'] = 'sending'
                    said.pop('waiting', None)
                elif text.startswith('input: a program plays, '):
                    said['input'] = text[len('input: a program plays, '):]
                elif text.startswith('input: ') and 'rounded' not in text and 'stopped' not in text:
                    said['note'] = text[len('input: '):]
                if text and not m:
                    last = text
        code = proc.wait()
        with self.lock:
            if proc is self.proc:
                self.ended = time.monotonic()
                self.said['state'] = 'stopped'
                if code not in (0, -signal.SIGTERM, -signal.SIGINT):
                    self.said['error'] = last or 'ravenna-tx ended with %d' % code

    def stop(self):
        with self.lock:
            proc, self.proc, self.args = self.proc, None, None
            self.said = {'state': 'stopped'}
        if proc is None or proc.poll() is not None:
            return
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    def now(self):
        with self.lock:
            return dict(self.said), list(self.log)[-40:]


class Rooms:
    """The rooms of the virtual audio device, each with a sender that is kept
    running, as install-tx.sh does it on Linux with a service for each card."""

    def __init__(self, tx, more, folder, devices):
        self.tx, self.more, self.folder, self.devices = tx, more, folder, devices
        self.lock = threading.Lock()         # of the settings
        self.making = threading.Lock()       # one change of the rooms at a time
        self.senders = {}
        self.file = os.path.join(folder, 'control.json')
        self.settings = {'iface': '', 'domain': 0, 'levels': {}, 'numbers': {}}
        try:
            with open(self.file) as f:
                kept = json.load(f)
            if isinstance(kept.get('iface'), str) and (not kept['iface'] or IFACE_NAME.match(kept['iface'])):
                self.settings['iface'] = kept['iface']
            if type(kept.get('domain')) is int and 0 <= kept['domain'] <= 127:
                self.settings['domain'] = kept['domain']
            self.settings['levels'] = {str(k): v for k, v in kept.get('levels', {}).items() if v in LEVELS}
            self.settings['numbers'] = {str(k): v for k, v in kept.get('numbers', {}).items() if type(v) is int and 1 <= v <= NUMBERS}
        except (OSError, ValueError, AttributeError, TypeError):
            pass
        threading.Thread(target=self.keep_running, daemon=True).start()

    def keep(self):
        try:
            with open(self.file + '.new', 'w') as f:
                json.dump(self.settings, f)
            os.replace(self.file + '.new', self.file)
        except OSError:
            pass

    def level_of(self, name):
        return self.settings['levels'].get(name, LEVEL)

    def level_file(self, name):
        return os.path.join(self.folder, 'level-' + name)

    def tell_level(self, name):
        """The file that the room's ravenna-tx reads the headroom from; without it, the automatic one."""
        db, path = self.level_of(name), self.level_file(name)
        try:
            if db is None:
                if os.path.exists(path):
                    os.remove(path)
            else:
                with open(path + '.new', 'w') as f:
                    f.write('%g\n' % db)
                os.replace(path + '.new', path)
        except OSError:
            pass

    def number_of(self, name):
        """Which block of addresses the room's streams have: its own for good, and the lowest free one at first."""
        numbers = self.settings['numbers']
        if name not in numbers:
            numbers[name] = next(n for n in range(1, NUMBERS + 1) if n not in numbers.values())
            self.keep()
        return numbers[name]

    def group_of(self, name):
        with self.lock:
            return '239.69.%d.10' % (GROUPS_FROM + self.number_of(name))

    def port_of(self, name):
        with self.lock:
            return PORTS_FROM + self.number_of(name)

    def args_of(self, name, layout):
        with self.lock:
            n = self.number_of(name)
            s = self.settings
            return [self.tx, '--iface', s['iface'], '--layout', layout, '--group', '239.69.%d.10' % (GROUPS_FROM + n),
                    '--domain', str(s['domain']), '--level-file', self.level_file(name), '--input', UID + name,
                    '--unicast-port', str(PORTS_FROM + n), '--card', name] + self.more

    def keep_running(self):
        while True:
            self.look()
            time.sleep(1.0)

    def look(self):
        """Start what should run, with the settings there are now, and stop what should not."""
        rooms = dict(self.devices.rooms() or [])
        with self.lock:
            iface = self.settings['iface']
        ready = iface in [i['name'] for i in interfaces()]
        for name in [n for n in self.senders if n not in rooms or not ready]:
            self.senders.pop(name).stop()
        if not ready:
            return
        there = [d['uid'] for d in self.devices.now()]
        for name, layout in rooms.items():
            if UID + name not in there:      # the device comes a moment after the driver is told
                continue
            args = self.args_of(name, layout)
            sender = self.senders.get(name)
            if sender is None:
                sender = self.senders[name] = Sender()
            elif sender.args == args and (sender.running() or time.monotonic() - sender.ended < AGAIN_S):
                continue
            elif sender.running():
                sender.stop()
            self.tell_level(name)
            sender.start(args)

    def make(self, name, layout):
        """Returns '' or why not."""
        with self.making:
            rooms = self.devices.rooms()
            if rooms is None:
                return 'the virtual audio device is not installed: sudo mac/install-vad.sh'
            if name in dict(rooms):
                return 'there is a room %s already' % name
            if len(rooms) >= MAX_ROOMS:
                return 'at most %d rooms' % MAX_ROOMS
            if name in [d['name'] for d in self.devices.now()]:
                return 'another sound device is named %s already' % name
            return self.devices.change('rooms', ';'.join('%s=%s' % r for r in rooms + [(name, layout)]))

    def remove(self, name):
        with self.making:
            rooms = self.devices.rooms() or []
            if name not in dict(rooms):
                return 'there is no room %s' % name
            why = self.devices.change('rooms', ';'.join('%s=%s' % r for r in rooms if r[0] != name))
            if not why:
                with self.lock:
                    self.settings['numbers'].pop(name, None)
                    self.settings['levels'].pop(name, None)
                    self.keep()
            return why

    def level(self, name, db):
        with self.lock:
            self.settings['levels'][name] = db
            self.keep()
        self.tell_level(name)

    def network(self, iface, domain):
        with self.lock:
            self.settings.update(iface=iface, domain=domain)
            self.keep()

    def stop(self):
        for sender in list(self.senders.values()):
            sender.stop()

    def now(self, endpoints):
        cards = []
        for name, layout in self.devices.rooms() or []:
            cards.append({'name': name, 'layout': layout, 'group': self.group_of(name), 'port': self.port_of(name)})
        out = rooms(cards, endpoints, [i['address'] for i in interfaces()])
        output = next((d['uid'] for d in self.devices.now() if d['output']), '')
        for r in out['rooms']:
            if r.get('wanted'):
                continue
            sender = self.senders.get(r['name'])
            r['said'], r['log'] = sender.now() if sender else ({'state': 'stopped'}, [])
            r['level'] = self.level_of(r['name'])
            r['plays'] = output == UID + r['name']
        return out


def fitting_layout(speakers):
    """The smallest layout that has all of them; stereo if none are named."""
    for name in LAYOUTS:
        if all(s in LAYOUTS[name] for s in speakers):
            return name
    return 'stereo'


def rooms(cards, endpoints, ours=()):
    """The rooms: each of this Mac's with the receivers that play it and the speakers of its layout that none of
    them plays, and each room that receivers ask for and this Mac does not have. As in player/ravenna_player.py,
    but a receiver that asks another sender for a room of the same name is not in this Mac's."""
    out, others, wanted = [], [], collections.OrderedDict()
    for c in cards:
        out.append({'name': c['name'], 'layout': c['layout'], 'speakers': LAYOUTS.get(c['layout']), 'endpoints': [], 'missing': []})
    for e in sorted(endpoints, key=lambda e: (e['name'], e['dac'], e['address'])):
        shown = {k: e[k] for k in ('name', 'address', 'dac', 'receiving', 'rate', 'missing_ms', 'up_s', 'clock')}
        shown['speakers'] = [s for s in e['speakers'].split(',') if s]
        groups = []
        for g in e['groups'].split(','):
            try:
                groups.append(int(ipaddress.IPv4Address(g)))
            except ValueError:
                pass
        room = None
        for c, r in zip(cards, out):
            first = int(ipaddress.IPv4Address(c['group']))
            count = len(r['speakers']) if r['speakers'] else 64
            # A room of the same name on another sender is not this one.
            mine = not e['receiving'] or not groups or first <= groups[0] < first + count
            host, _, port = e['sender'].rpartition(':')
            if e['sender'] and (port != str(c['port']) or (host.replace('.', '').isdigit() and host not in ours)):
                mine = False
            if (e['card'].lower() == c['name'].lower() and mine) or (not e['card'] and groups and first <= groups[0] < first + count):
                room = r
                if not shown['speakers'] and r['speakers']:
                    shown['speakers'] = [r['speakers'][g - first] for g in groups if 0 <= g - first < count]
                break
        if not shown['speakers']:
            shown['speakers'] = [str(ipaddress.IPv4Address(g)) for g in groups]
        if room:
            room['endpoints'].append(shown)
        elif e['card'] and not e['receiving'] and not e['sender']:
            wanted.setdefault(e['card'].lower(), []).append(shown)      # one to be made here, perhaps
        else:
            shown['room'] = e['card']
            others.append(shown)
    for r in out:
        played = {s for e in r['endpoints'] for s in e['speakers']}
        r['missing'] = [s for s in r['speakers'] or [] if s not in played] if r['endpoints'] else []
    for name, waiting in wanted.items():
        out.append({'name': name, 'layout': None, 'speakers': None, 'endpoints': waiting, 'missing': [], 'wanted': True,
                    'can_be_made': bool(ROOM_NAME.match(name)),
                    'suggested': fitting_layout([s for e in waiting for s in e['speakers']])})
    return {'rooms': out, 'others': others}


def host_is_ours(host, names):
    """Whether the name a browser asked for is one that only this network can
    mean, so that a page from elsewhere cannot have itself taken for this one."""
    host = host.strip().lower()
    if host.startswith('['):
        name = host[1:].partition(']')[0]
    else:
        name = host.rpartition(':')[0] if host.count(':') == 1 else host
    try:
        ipaddress.ip_address(name)
        return True
    except ValueError:
        pass
    return name in names or '.' not in name or name.endswith(('.local', '.lan', '.home.arpa'))


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = 'ravenna-control'
    sys_version = ''

    def log_message(self, format, *args):
        pass

    def answer(self, code, body, kind='application/json'):
        if not isinstance(body, bytes):
            body = json.dumps(body).encode()
        self.send_response(code)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def refuse(self, code, why):
        self.answer(code, {'error': why})

    def ours(self):
        if host_is_ours(self.headers.get('Host', ''), self.server.names):
            return True
        self.refuse(403, 'open this page by the address or the local name of the machine')
        return False

    def state(self):
        out = self.server.rooms.now(self.server.endpoints.now())
        with self.server.rooms.lock:
            out['settings'] = {k: self.server.rooms.settings[k] for k in ('iface', 'domain')}
        out['installed'] = self.server.devices.rooms() is not None
        out['devices'] = [d for d in self.server.devices.now() if not d.get('room')]
        out['interfaces'] = interfaces()
        out['layouts'] = list(LAYOUTS)
        out['levels'] = list(LEVELS)
        out['problems'] = [p for p in (self.server.devices.why and 'the sound devices cannot be listed: ' + self.server.devices.why,
                                       self.server.endpoints.why and 'the receivers cannot be listed: ' + self.server.endpoints.why) if p]
        return out

    def do_GET(self):
        if not self.ours():
            return
        path = self.path.partition('?')[0]
        if path == '/':
            try:
                with open(self.server.page, 'rb') as f:
                    self.answer(200, f.read(), 'text/html; charset=utf-8')
            except OSError:
                self.refuse(500, 'the page is missing')
        elif path == '/api/state':
            self.answer(200, self.state())
        else:
            self.refuse(404, 'no such page')

    do_HEAD = do_GET

    def do_POST(self):
        if not self.ours():
            return
        # A page from elsewhere can send a form, but not JSON, without being asked first.
        if self.headers.get('Content-Type', '').partition(';')[0].strip() != 'application/json':
            return self.refuse(415, 'send JSON')
        try:
            length = int(self.headers.get('Content-Length', '0'))
            if length > 65536:
                return self.refuse(413, 'too long')
            q = json.loads(self.rfile.read(length) or b'{}')
            if not isinstance(q, dict):
                raise ValueError
        except ValueError:
            return self.refuse(400, 'not JSON')
        made, devices = self.server.rooms, self.server.devices
        path = self.path.partition('?')[0]
        why = ''
        name = q.get('name')
        if path == '/api/room':
            if not isinstance(name, str) or not ROOM_NAME.match(name):
                why = 'a room\'s name has small letters and digits only, begins with a letter, and has 15 at most'
            elif q.get('layout') not in LAYOUTS:
                why = 'choose a layout'
            elif devices.rooms() is not None and name not in [
                    r['name'] for r in made.now(self.server.endpoints.now())['rooms'] if r.get('wanted')]:
                # The receivers say which rooms there are; a sender does not think of names.
                why = 'no receiver asks for a room %s: start one with ravenna-rx --room %s, and make the room then' % (name, name)
            else:
                why = made.make(name, q['layout'])
        elif path == '/api/room/remove':
            why = made.remove(name) if isinstance(name, str) else 'which room?'
        elif path == '/api/room/level':
            db = q.get('db')
            if name not in dict(devices.rooms() or []):
                why = 'there is no room %s' % name
            elif db is not None and (isinstance(db, bool) or not isinstance(db, (int, float))):
                why = 'the headroom is a number of dB, or nothing for the automatic one'
            elif (None if db is None else float(db)) not in LEVELS:
                why = 'the headroom is one of those offered'
            else:
                made.level(name, None if db is None else float(db))
        elif path == '/api/network':
            iface, domain = q.get('iface'), q.get('domain', 0)
            if iface not in [i['name'] for i in interfaces()]:
                why = 'choose a network interface'
            elif type(domain) is not int or not 0 <= domain <= 127:
                why = 'the PTP domain is a number from 0 to 127'
            else:
                made.network(iface, domain)
        elif path in ('/api/output', '/api/volume'):
            there = {d['name']: d for d in devices.now()}
            if name not in there:
                why = 'no such device'
            elif path == '/api/output':
                why = devices.change('output', there[name]['uid'])
            else:
                v = q.get('value')
                if isinstance(v, bool) or not isinstance(v, (int, float)) or not 0.0 <= v <= 1.0:
                    why = 'the volume is a number from 0 to 1'
                else:
                    why = devices.change('volume', there[name]['uid'], '%.3f' % v)
        else:
            return self.refuse(404, 'no such request')
        if why:
            return self.refuse(409, why)
        self.answer(200, self.state())


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    ap = argparse.ArgumentParser(prog='ravenna-control', description=__doc__.split('\n')[0])
    ap.add_argument('--port', type=int, default=8091, help='of the web page (default: 8091)')
    ap.add_argument('--bind', default='127.0.0.1', metavar='ADDRESS',
                    help='answer at this address of the Mac (default: 127.0.0.1, this Mac only; '
                         '0.0.0.0 lets the whole network make rooms and set the volume)')
    ap.add_argument('--name', action='append', default=[], metavar='NAME',
                    help='another name that browsers reach this Mac by')
    ap.add_argument('--tx', metavar='PROGRAM', help='ravenna-tx, if it is not found by itself')
    ap.add_argument('--devices', metavar='PROGRAM', help='sound-devices, if it is not found by itself')
    ap.add_argument('--tx-option', action='append', default=[], metavar='OPTION',
                    help='another option for ravenna-tx, such as --tx-option=--ttl --tx-option=1')
    ap.add_argument('--settings', metavar='FOLDER', help='where to keep what was chosen')
    a = ap.parse_args()

    here = os.path.dirname(os.path.realpath(__file__))

    def program(given, name):
        found = given or next((p for p in (os.path.join(here, 'build', name), os.path.join(here, name))
                               if os.access(p, os.X_OK)), None)
        if not found:
            sys.exit('ravenna-control: %s not found; build it with mac/build.sh, or say where it is' % name)
        return os.path.realpath(found)

    tx, tool = program(a.tx, 'ravenna-tx'), program(a.devices, 'sound-devices')
    page = os.path.join(here, 'control.html')
    if not os.path.exists(page):
        sys.exit('ravenna-control: control.html not found beside this program')
    folder = a.settings or os.path.expanduser('~/Library/Application Support/AOImmersive')
    try:
        os.makedirs(folder, exist_ok=True)
    except OSError as e:
        sys.exit('ravenna-control: %s: %s' % (folder, e.strerror))
    try:
        server = Server((a.bind, a.port), Handler)
    except OSError as e:
        sys.exit('ravenna-control: port %d: %s' % (a.port, e.strerror))
    server.page = page
    server.devices = Devices(tool)
    server.rooms = Rooms(tx, a.tx_option, folder, server.devices)
    server.endpoints = Endpoints()
    host = socket.gethostname().lower()
    server.names = {host, host.partition('.')[0], 'localhost'} | {n.lower() for n in a.name}

    def leave(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, leave)
    print('ravenna-control: http://%s:%d' % ('localhost' if a.bind == '127.0.0.1' else a.bind or host,
                                             server.server_address[1]), flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    server.rooms.stop()


if __name__ == '__main__':
    main()
