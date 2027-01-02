#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""ravenna-control: the web player and the rooms of a Mac.

The page is that of the Linux web player (player/, docs/player.md): folders
of sound files, a queue, and the rooms to play to. Beside it, at /mac, is
what a Mac has of its own.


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

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'player'))
import ravenna_player as P      # noqa: E402  the web player of Linux, whose page and library this Mac has too

DRIVER = '/Library/Audio/Plug-Ins/HAL/AOImmersive.driver'
LINK = (b'<p style="text-align:center;margin:28px 0"><a href="/mac" style="color:inherit">'
        b'This Mac: its rooms, network and sound devices</a></p>')
# What the room sends is chosen beside the room, on the player's page.
SOURCE = b"""<script>
(function () {
    const to = document.getElementById('to');
    if (!to) return;
    const label = document.createElement('label'), pick = document.createElement('select');
    label.htmlFor = pick.id = 'source';
    label.textContent = 'Source';
    label.style.marginLeft = '14px';
    for (const [v, t] of [['library', 'Library'], ['mac', "This Mac's sound"]]) pick.append(new Option(t, v));
    pick.title = "What this room plays. Library: the music chosen on this page. This Mac's sound: what its programs play, "
               + "Apple Music for one; the room becomes the Mac's sound output, and the library is paused.";
    label.hidden = pick.hidden = true;
    to.append(label, pick);
    async function look() {
        try {
            const s = await (await fetch('/api/mac/source')).json();
            label.hidden = pick.hidden = !s.card;
            if (document.activeElement !== pick && s.source) pick.value = s.source;
        } catch (e) { /* the next time */ }
    }
    pick.addEventListener('change', async () => {
        await fetch('/api/mac/source', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                                         body: JSON.stringify({ source: pick.value }) });
        pick.blur();
        look();
    });
    look();
    setInterval(look, 2000);
})();
</script>"""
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
UID = 'AOImmersive:'                     # of a room's sound device, before its name (vad/vad.cpp)
MAX_ROOMS = 16
# A room's streams begin at 239.69.(100+N).10, apart from those that
# install-tx.sh gives the rooms of a Linux sender, 239.69.N.10. It answers
# receivers at port 5103+N, as there: they ask only the 20 ports from 5104
# (UNICAST_PORTS in receiver/src/unicast.h), and the Mac is another address.
GROUPS_FROM = 100
PORTS_FROM = 5103
NUMBERS = 20
MAX_FOLDERS = 32
MUSIC_LOOK_S = 2.0                       # how often it is seen which folders of music are there
ENDPOINT_GONE_S = 60.0
AGAIN_S = 3.0                            # before a sender that ended is started again
ROOM_NAME = re.compile(r'[a-z][a-z0-9]{0,14}$')
IFACE_NAME = re.compile(r'[a-z]+[0-9]+$')
LOG_LINES = 200
GROUP = re.compile(r'\d+\.\d+\.\d+\.\d+:\d+$')
# The filters that a stereo room can render albums of more speakers with, for headphones (docs/headphones.md).
FILTERS = ('direct', 'ambient', 'reverberant')
STATS = re.compile(r'packets=(\d+) late=(\d+) .*restarts=(\d+) underruns=(\d+) send_errors=(\d+)')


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


def renders(tx):
    """Whether this ravenna-tx can render for headphones: the last line of its help says what it was built with."""
    try:
        out = subprocess.run([tx, '--help'], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.SubprocessError):
        return False
    return bool(re.search(r'^Built in:.*\bheadphones yes\b', out, re.M))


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
                    # the name may hold the card's name too, and more may follow the group
                    at = next((i for i, x in enumerate(part) if GROUP.match(x)), 0)
                    if at >= 2:
                        said['streams'].append({'speaker': part[at - 1], 'group': part[at]})
                elif m:
                    said['stats'] = dict(zip(('packets', 'late', 'restarts', 'underruns', 'send_errors'), map(int, m.groups())))
                    if not text.startswith('done'):
                        said['state'] = 'sending'
                elif text.startswith('waiting for PTP'):
                    said['state'], said['waiting'] = 'waiting', 'for PTP'
                elif text.startswith('still waiting: '):
                    said['state'], said['waiting'] = 'waiting', text[len('still waiting: '):]
                elif text.startswith('PTP locked') or text.startswith('now at '):
                    said['state'] = 'sending'
                    said.pop('waiting', None)
                elif text.startswith('waiting for a program to play') or text.startswith('no program has played'):
                    # Nothing is sent until something plays; the sender is there and answers.
                    said['state'], said['idle'] = 'quiet', True
                elif text in ('something plays to the room', 'nothing plays to the room'):
                    said['idle'] = text.startswith('nothing')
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
        self.renders = renders(tx)
        self.lock = threading.Lock()         # of the settings
        self.making = threading.Lock()       # one change of the rooms at a time
        self.senders = {}
        self.player = None                   # the player, once there is one
        self.running, self.ended = threading.Lock(), False
        self.file = os.path.join(folder, 'control.json')
        self.settings = {'iface': '', 'domain': 0, 'numbers': {}, 'music': [], 'sources': {}, 'headphones': {}}
        try:
            with open(self.file) as f:
                kept = json.load(f)
            if isinstance(kept.get('iface'), str) and (not kept['iface'] or IFACE_NAME.match(kept['iface'])):
                self.settings['iface'] = kept['iface']
            if type(kept.get('domain')) is int and 0 <= kept['domain'] <= 127:
                self.settings['domain'] = kept['domain']
            self.settings['sources'] = {str(k): 'mac' for k, v in list(kept.get('sources', {}).items())[:1] if v == 'mac'}
            self.settings['music'] = [m for m in kept.get('music', []) if isinstance(m, str)][:MAX_FOLDERS]
            self.settings['numbers'] = {str(k): v for k, v in kept.get('numbers', {}).items() if type(v) is int and 1 <= v <= NUMBERS}
            self.settings['headphones'] = {str(k): v for k, v in kept.get('headphones', {}).items() if v in FILTERS}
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

    def level_file(self, name):
        """Where the player says the headroom of a mix to the room's ravenna-tx (Levels there)."""
        return os.path.join(self.folder, 'level-' + name)

    def socket_of(self, name):
        """Where the room's ravenna-tx takes files from ravenna-play. Such a name has 100 bytes at most."""
        path = os.path.join(self.folder, 'play-%s.sock' % name)
        if len(path.encode()) > 100:
            path = '/tmp/aoimmersive-%d-play-%s.sock' % (os.getuid(), name)
        return path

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
            args = [self.tx, '--iface', s['iface'], '--layout', layout, '--group', '239.69.%d.10' % (GROUPS_FROM + n),
                    '--domain', str(s['domain']), '--level-file', self.level_file(name), '--input', UID + name,
                    '--play-socket', self.socket_of(name),
                    '--unicast-port', str(PORTS_FROM + n), '--card', name]
            filters = s['headphones'].get(name) if layout == 'stereo' and self.renders else None
        # Another room file is another sender: look() starts the room's anew when this changes.
        return args + (['--room', self.room_file(filters)] if filters else []) + self.more

    def headphones(self, name):
        """The filters with which a stereo room renders an album of more speakers for headphones; '' where it
        folds them down to its two."""
        with self.lock:
            return self.settings['headphones'].get(name, '')

    def set_headphones(self, name, filters):
        with self.lock:
            if filters:
                self.settings['headphones'][name] = filters
            else:
                self.settings['headphones'].pop(name, None)
            self.keep()

    def room_file(self, filters):
        """A room file for headphones with these filters, as sender/rooms/headphones.conf; written if it is not
        there as it should be. The level is the page's, which the sender follows (level_file)."""
        path = os.path.join(self.folder, 'headphones-%s.conf' % filters)
        text = '# Written by ravenna-control; see docs/headphones.md.\nlayout: stereo\nbinaural: %s\n' % filters
        try:
            with open(path) as f:
                if f.read() == text:
                    return path
        except OSError:
            pass
        try:
            with open(path + '.new', 'w') as f:
                f.write(text)
            os.replace(path + '.new', path)
        except OSError:
            pass
        return path

    def source(self, name):
        """What the room sends: 'library', only the files of the page; or 'mac', what the Mac's programs play to
        its sound device, and the page's files in place of that while they play (sender/src/play_queue.hpp)."""
        with self.lock:
            return 'mac' if self.settings['sources'].get(name) == 'mac' else 'library'

    def set_source(self, name, source):
        """A room has one source. This Mac's sound goes to one room, so another that had it has the library again."""
        with self.lock:
            if source == 'mac':
                self.settings['sources'] = {name: 'mac'}
            else:
                self.settings['sources'].pop(name, None)
            self.keep()
        return self.say_sources([name])

    def say_sources(self, names):
        """Tell each room's ravenna-tx, with the file it looks for."""
        for name in names:
            path = self.socket_of(name) + '.files'
            try:
                if self.source(name) == 'library':
                    if not os.path.exists(path):
                        open(path, 'w').close()
                elif os.path.exists(path):
                    os.remove(path)
            except OSError as e:
                return '%s: %s' % (path, e.strerror)
        return ''

    def keep_running(self):
        while True:
            with self.running:
                if self.ended:
                    return
                self.look()
            time.sleep(1.0)

    def look(self):
        """Start what should run, with the settings there are now, and stop what should not."""
        rooms = dict(self.devices.rooms() or [])
        # Music that is played from the page to a room is what the room sends from then on.
        player = self.player
        if player and player.state == 'playing' and player.card in rooms and self.source(player.card) == 'mac':
            self.set_source(player.card, 'library')
        self.say_sources(rooms)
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
                    self.settings['sources'].pop(name, None)
                    self.settings['headphones'].pop(name, None)
                    self.keep()
            return why

    def network(self, iface, domain):
        with self.lock:
            self.settings.update(iface=iface, domain=domain)
            self.keep()

    def stop(self):
        # Not while a sender is being started, which would be left behind with its port.
        with self.running:
            self.ended = True
        for sender in list(self.senders.values()):
            sender.stop()

    def cards(self):
        """The rooms, as the player knows the sound cards of install-tx.sh."""
        return [{'name': name, 'layout': layout, 'group': self.group_of(name), 'port': self.port_of(name), 'findable': True}
                for name, layout in self.devices.rooms() or []]

    def now(self):
        """Each room with what its sender says, and whether the Mac plays to it."""
        output = next((d['uid'] for d in self.devices.now() if d['output']), '')
        out = []
        for name, layout in self.devices.rooms() or []:
            sender = self.senders.get(name)
            said, log = sender.now() if sender else ({'state': 'stopped'}, [])
            out.append({'name': name, 'layout': layout, 'said': said, 'log': log, 'plays': output == UID + name,
                        'source': self.source(name),
                        'headphones': self.headphones(name) if layout == 'stereo' and self.renders else ''})
        return out


def fitting_layout(speakers):
    """The smallest layout that has all of them; stereo if none are named."""
    for name in LAYOUTS:
        if all(s in LAYOUTS[name] for s in speakers):
            return name
    return 'stereo'


def rooms(cards, endpoints, ours=()):
    """The rooms: each of this Mac's with the receivers that play it and the speakers of its layout that none of
    them plays, each room that receivers ask for and this Mac does not have, and the receivers that are in no
    room yet. As in player/ravenna_player.py, whose page shows them and sets receivers up, and with what that
    says of a room of several receivers; a Mac differs in how it knows that a receiver is with another sender.
    A room is its receivers', and another sender may have it too: a receiver is in its room whichever of them it
    is with at the moment, and is with the one that plays (receiver/src/unicast.h)."""
    out, others, wanted, new = [], [], collections.OrderedDict(), []
    for c in cards:
        out.append({'name': c['name'], 'layout': c['layout'], 'speakers': LAYOUTS.get(c['layout']), 'endpoints': [], 'missing': [],
                    'findable': True})
    for e in sorted(endpoints, key=lambda e: (e['name'], e['dac'], e['address'])):
        shown = {k: e[k] for k in ('name', 'address', 'dac', 'receiving', 'rate', 'missing_ms', 'up_s', 'clock')}
        # What a receiver says of itself for the page that sets it up; an older one says none of it.
        shown.update({k: e.get(k, d) for k, d in (('link_offset_ms', 0), ('settable', False), ('id', ''), ('label', ''),
                                                  ('sync', ''), ('channels', 0), ('given', False))})
        shown['asks'] = bool(e['sender'])
        # What is on each channel of its DAC, and of that the speakers.
        shown['outputs'] = [s for s in e['speakers'].split(',') if s]
        shown['speakers'] = [s for s in shown['outputs'] if s != '-']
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
            mine = not e['receiving'] or not groups or first <= groups[0] < first + count
            host, _, port = e['sender'].rpartition(':')
            if e['sender'] and (port != str(c['port']) or (host.replace('.', '').isdigit() and host not in ours)):
                mine = False
            if e['card'].lower() == c['name'].lower() or (not e['card'] and groups and first <= groups[0] < first + count):
                room = r
                shown['elsewhere'] = not mine       # with another sender of the room, while that one plays
                if mine and not shown['speakers'] and r['speakers']:
                    shown['speakers'] = [r['speakers'][g - first] for g in groups if 0 <= g - first < count]
                break
        if not shown['speakers']:
            shown['speakers'] = [str(ipaddress.IPv4Address(g)) for g in groups]
        if room:
            room['endpoints'].append(shown)
        elif e['card']:
            # A room that this Mac does not have: one to be made here, whether or not another sender has it.
            shown['elsewhere'] = bool(e['receiving'] or e['sender'])
            wanted.setdefault(e['card'].lower(), []).append(shown)
        elif not groups and e.get('settable') and e.get('id'):
            new.append(shown)           # in no room yet, and waiting to be put in one
        else:
            shown['room'] = e['card']
            others.append(shown)
    for r in out:
        played = {s for e in r['endpoints'] for s in e['speakers']}
        r['missing'] = [s for s in r['speakers'] or [] if s not in played] if r['endpoints'] else []
        r['proposed'] = P.propose(r['speakers'], r['endpoints']) if r['speakers'] else {}
        # Nothing to propose where each already plays just that: a box that has the whole room to itself.
        plays = {e['id']: e['outputs'] + ['-'] * (e['channels'] - len(e['outputs'])) for e in r['endpoints']}
        if all(plays.get(i) == want for i, want in r['proposed'].items()):
            r['proposed'] = {}
    for name, waiting in wanted.items():
        named = [s for e in waiting for s in e['speakers']]
        # Receivers that name no speakers are offered the largest layout that their outputs can play.
        out.append({'name': name, 'layout': None, 'speakers': None, 'endpoints': waiting, 'missing': [], 'wanted': True,
                    'findable': True, 'can_be_made': bool(ROOM_NAME.match(name)), 'proposed': {},
                    'suggested': fitting_layout(named) if named or not sum(e['channels'] for e in waiting)
                    else P.holding_layout(sum(e['channels'] for e in waiting))})
    for r in out:
        r['warnings'] = P.warnings(r)
    return {'rooms': out, 'others': others, 'new': new}


class Library(P.Library):
    """The player's library, for folders that come and go. A Mac's music is often on a share, which is mounted
    after the page has started as likely as before it, and is gone for a while now and then. So every folder
    that was chosen has its place among the roots whether it is there or not, which keeps the paths of what is
    queued; one that is not there is not shown, and is shown by itself once it is."""

    def __init__(self, folders, play, cache):
        super().__init__(folders, play, cache)
        self.there = [os.path.isdir(r) for r in self.roots]
        self.stale = False       # the list that is searched is of other folders than are there now

    def folders(self, folders):
        """The folders chosen are these from now on."""
        roots = [os.path.realpath(f) for f in folders]
        there = [os.path.isdir(r) for r in roots]
        with self.lock:
            self.roots, self.there = roots, there
            self.names = [os.path.basename(r.rstrip('/')) or r for r in roots]

    def browse(self, path):
        if path != '':
            return super().browse(path)
        with self.lock:
            shown = [{'name': n, 'path': str(i)} for i, n in enumerate(self.names) if self.there[i]]
        return {'path': '', 'name': '', 'up': [], 'folders': shown, 'tracks': []}

    def look(self):
        """See which of the folders are there now. Where that has changed, the list that is searched is made anew."""
        with self.lock:
            roots = list(self.roots)
        there = [os.path.isdir(r) for r in roots]       # outside the lock: a share that does not answer takes long
        with self.lock:
            if roots == self.roots and there != self.there:
                self.there = there
                self.stale = True
            again = self.stale and not self.indexing
            if again:
                self.stale = False
        if again:
            threading.Thread(target=self.scan, daemon=True).start()

    def watch(self):
        while True:
            time.sleep(MUSIC_LOOK_S)
            self.look()


class Handler(P.Handler):
    """The player's page and requests, and those of this Mac beside them, at /mac."""
    server_version = 'ravenna-control'

    def here(self):
        """Whether the browser is on this Mac. Only there are folders chosen: they are any the Mac can read."""
        try:
            return ipaddress.ip_address(self.client_address[0]).is_loopback
        except ValueError:
            return False

    def music(self, folders):
        """The folders of the library are these from now on."""
        made, library = self.server.rooms, self.server.library
        with made.lock:
            made.settings['music'] = folders
            made.keep()
        library.folders(folders)
        library.forget()
        threading.Thread(target=library.scan, daemon=True).start()

    def mac_state(self):
        made, devices = self.server.rooms, self.server.devices
        out = {'rooms': made.now()}
        heard = self.server.endpoints.now()
        shown = P.add_health(P.rooms(P.sound_cards(), heard), heard, self.server.endpoints.gone())['rooms']
        # With each room, in short, how its receivers are doing; the music page's Rooms says it in full.
        for r in out['rooms']:
            of = next((s for s in shown if s['name'] == r['name'] and not s.get('wanted')), None) or {}
            r['receivers'] = [{'name': e.get('label') or e['name'] or e['address'], 'receiving': bool(e['receiving']),
                               'state': (e.get('health') or {}).get('state', ''), 'says': (e.get('health') or {}).get('says', [])}
                              for e in of.get('endpoints', [])]
            r['gone'] = [{'name': g['label'] or g['name'] or 'a receiver', 'for_s': g['for_s']} for g in of.get('gone', [])]
        # The rooms that receivers ask for and this Mac does not have, to be made here as on the music page.
        out['wanted'] = [{'name': r['name'], 'suggested': r['suggested'], 'can_be_made': r['can_be_made'],
                          'receivers': [e['name'] or e['address'] for e in r['endpoints']]}
                         for r in shown if r.get('wanted')]
        out['layouts'] = list(LAYOUTS)
        # Whether a stereo room can be one for headphones, and with which filters.
        out['renders'], out['filters'] = made.renders, list(FILTERS)
        with made.lock:
            out['settings'] = {k: made.settings[k] for k in ('iface', 'domain')}
        out['installed'] = devices.rooms() is not None
        out['music'] = [{'folder': m, 'there': os.path.isdir(m)} for m in made.settings['music']]
        out['here'] = self.here()
        out['devices'] = [d for d in devices.now() if not d.get('room')]
        out['interfaces'] = interfaces()
        out['problems'] = [devices.why and 'the sound devices cannot be listed: ' + devices.why] if devices.why else []
        return out

    def do_GET(self):
        path = self.path.partition('?')[0]
        if path not in ('/', '/mac', '/api/mac/state', '/api/mac/source'):
            return super().do_GET()
        if not self.ours():
            return
        if path == '/api/mac/source':
            card = self.server.player.card
            there = card in dict(self.server.devices.rooms() or [])
            return self.answer(200, {'card': card if there else '', 'source': self.server.rooms.source(card) if there else ''})
        if path == '/api/mac/state':
            return self.answer(200, self.mac_state())
        try:
            with open(self.server.page if path == '/' else self.server.mac_page, 'rb') as f:
                page = f.read()
        except OSError as e:
            return self.refuse(500, 'the page is missing: %s' % e.strerror)
        if path == '/':       # the player's page, as it is on Linux, and the way to this Mac's
            page = page.replace(b'</body>', LINK + SOURCE + b'</body>', 1)
        self.answer(200, page, 'text/html; charset=utf-8')

    do_HEAD = do_GET

    def do_POST(self):
        path = self.path.partition('?')[0]
        if not path.startswith('/api/mac/'):
            return super().do_POST()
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
        why = ''
        name = q.get('name')
        if path == '/api/mac/room/remove':
            if not isinstance(name, str):
                why = 'which room?'
            elif self.server.player.card == name and self.server.player.state != 'stopped':
                why = 'the player plays to %s; stop it first' % name
            else:
                why = made.remove(name)
        elif path in ('/api/mac/music/add', '/api/mac/music/remove'):
            folder = q.get('folder')
            now = list(made.settings['music'])
            if not self.here():
                why = 'the folders of music are chosen on the Mac itself'
            elif not isinstance(folder, str) or not folder.strip():
                why = 'which folder?'
            elif path.endswith('remove'):
                if folder not in now:
                    why = 'no such folder'
                else:
                    self.music([m for m in now if m != folder])
            else:
                folder = os.path.realpath(os.path.expanduser(folder.strip()))
                if not os.path.isdir(folder):
                    why = '%s is not a folder that this Mac can read' % folder
                elif folder in now:
                    why = 'it is one of them already'
                elif len(now) >= MAX_FOLDERS:
                    why = 'at most %d folders' % MAX_FOLDERS
                else:
                    self.music(now + [folder])
        elif path == '/api/mac/source':
            # Of the room named, or the one that the player plays to.
            card, source = name if isinstance(name, str) else self.server.player.card, q.get('source')
            if card not in dict(devices.rooms() or []):
                why = 'choose a room first'
            elif source not in ('library', 'mac'):
                why = 'the library, or the sound of this Mac'
            elif source == 'mac':
                # The page's music would take the room back; and the Mac's sound has to go there.
                if self.server.player.card == card:
                    self.server.player.pause()
                why = made.set_source(card, 'mac') or devices.change('output', UID + card)
            else:
                why = made.set_source(card, 'library')
            if not why and isinstance(name, str):
                return self.answer(200, self.mac_state())
            if not why:
                return self.answer(200, {'card': card, 'source': made.source(card)})
        elif path == '/api/mac/headphones':
            filters, layouts = q.get('filters'), dict(devices.rooms() or [])
            if not isinstance(name, str) or name not in layouts:
                why = 'which room?'
            elif filters != '' and filters not in FILTERS:
                why = 'folded down, or for headphones with direct, ambient or reverberant filters'
            elif filters and layouts[name] != 'stereo':
                why = 'headphones are a stereo room, and %s is %s' % (name, layouts[name])
            elif filters and not made.renders:
                why = 'this ravenna-tx was built without the renderer for headphones; see docs/headphones.md'
            elif filters != made.headphones(name):
                # The room's sender starts anew with it, so what the page plays there stops; it is paused instead.
                if self.server.player.card == name and self.server.player.state == 'playing':
                    self.server.player.pause()
                made.set_headphones(name, filters)
        elif path == '/api/mac/network':
            iface, domain = q.get('iface'), q.get('domain', 0)
            if iface not in [i['name'] for i in interfaces()]:
                why = 'choose a network interface'
            elif type(domain) is not int or not 0 <= domain <= 127:
                why = 'the PTP domain is a number from 0 to 127'
            else:
                made.network(iface, domain)
        elif path in ('/api/mac/output', '/api/mac/volume'):
            there = {d['name']: d for d in devices.now()}
            if name not in there:
                why = 'no such device'
            elif path == '/api/mac/output':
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
        self.answer(200, self.mac_state())


def main():
    ap = P.Options(prog='ravenna-control', description=__doc__.split('\n')[0], fromfile_prefix_chars='@',
                   epilog='@FILE reads options from a file, one on each line, such as: --music /Volumes/My Music')
    ap.add_argument('--music', action='append', default=[], metavar='FOLDER',
                    help='a folder of sound files, added to those chosen on the page; may be given several times')
    ap.add_argument('--port', type=int, default=8091, help='of the web page (default: 8091)')
    ap.add_argument('--bind', default='127.0.0.1', metavar='ADDRESS',
                    help='answer at this address of the Mac (default: 127.0.0.1, this Mac only; 0.0.0.0 lets the '
                         'whole network play music, make rooms and set the volume)')
    ap.add_argument('--name', action='append', default=[], metavar='NAME',
                    help='another name that browsers reach this Mac by')
    ap.add_argument('--tx', metavar='PROGRAM', help='ravenna-tx, if it is not found by itself')
    ap.add_argument('--play', metavar='PROGRAM', help='ravenna-play, if it is not found by itself')
    ap.add_argument('--devices', metavar='PROGRAM', help='sound-devices, if it is not found by itself')
    ap.add_argument('--tx-option', action='append', default=[], metavar='OPTION',
                    help='another option for every ravenna-tx, such as --tx-option=--ttl --tx-option=1')
    ap.add_argument('--settings', metavar='FOLDER', help='where to keep what was chosen')
    ap.add_argument('--upnp', choices=('on', 'off'), default='off',
                    help='on: each room is a UPnP renderer, so that apps on the network can play to it. That is '
                         'the whole network, whatever --bind says of the page (default: off)')
    ap.add_argument('--upnp-port', type=int, default=8092, metavar='N',
                    help='where the renderers answer the apps (default: 8092)')
    a = ap.parse_args()

    def program(given, name):
        found = given or next((p for p in (os.path.join(HERE, 'build', name), os.path.join(HERE, name))
                               if os.access(p, os.X_OK)), None)
        if not found:
            sys.exit('ravenna-control: %s not found; build it with mac/build.sh, or say where it is' % name)
        return os.path.realpath(found)

    tx, play, tool = program(a.tx, 'ravenna-tx'), program(a.play, 'ravenna-play'), program(a.devices, 'sound-devices')
    page, mac_page = os.path.join(HERE, '..', 'player', 'index.html'), os.path.join(HERE, 'control.html')
    for f in (page, mac_page):
        if not os.path.exists(f):
            sys.exit('ravenna-control: %s not found' % f)
    for folder in a.music:
        if not os.path.isdir(folder):
            sys.exit('ravenna-control: %s is not a folder' % folder)
    folder = a.settings or os.path.expanduser('~/Library/Application Support/AOImmersive')
    try:
        os.makedirs(folder, exist_ok=True)
    except OSError as e:
        sys.exit('ravenna-control: %s: %s' % (folder, e.strerror))

    devices = Devices(tool)
    made = Rooms(tx, a.tx_option, folder, devices)
    # What the player asks of Linux, answered for a Mac.
    P.sound_cards = made.cards
    P.rooms = lambda cards, endpoints: rooms(cards, endpoints, [i['address'] for i in interfaces()])
    P.make_room = made.make
    P.device_of = made.socket_of
    P.taken = lambda card: None
    # A receiver says that it is there to everyone on the network, every 2 s. To a Mac on Wi-Fi most of that is
    # lost on the way: 2 of 15 arrived from wired receivers when it was counted. So one is kept for longer here
    # than on a wired Linux sender before it is taken to be gone.
    P.ENDPOINT_GONE_S = ENDPOINT_GONE_S
    P.LEVEL_DIR = folder
    P.HELPER = os.environ.get('RAVENNA_ROOM_HELPER', DRIVER)     # there: rooms can be made

    # No folder is taken for granted: those of --music and of the page, which are kept. One that is not there
    # now, as on a share that is not mounted yet, is among them all the same (Library).
    with made.lock:
        for m in a.music:
            if os.path.realpath(m) not in made.settings['music']:
                made.settings['music'].append(os.path.realpath(m))
        made.keep()
        music = list(made.settings['music'])
    library = Library(music, play, os.path.join(folder, 'player.json'))
    cards = made.cards()
    player = P.Player(play, None, cards[0]['name'] if cards else '', os.path.join(folder, 'card'))
    levels = P.Levels(os.path.join(folder, 'levels'))
    levels.tell([c['name'] for c in cards])
    try:
        server = P.Server((a.bind, a.port), Handler)
    except OSError as e:
        sys.exit('ravenna-control: port %d: %s' % (a.port, e.strerror))
    server.library, server.player, server.page, server.mac_page = library, player, page, mac_page
    made.player = player
    server.levels, server.devices, server.rooms = levels, devices, made
    server.endpoints = P.Endpoints()
    if server.endpoints.why:
        print('ravenna-control: the receivers of the network cannot be listed: ' + server.endpoints.why, file=sys.stderr)
    host = socket.gethostname().lower()
    server.names = {host, host.partition('.')[0], 'localhost'} | {n.lower() for n in a.name}

    def leave(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, leave)
    threading.Thread(target=library.scan, daemon=True).start()
    threading.Thread(target=library.watch, daemon=True).start()
    print('ravenna-control: http://%s:%d' % ('localhost' if a.bind == '127.0.0.1' else a.bind or host,
                                             server.server_address[1]), flush=True)
    upnp = None
    if a.upnp == 'on':
        # The rooms as renderers (player/upnp_renderer.py). Apps are told of the page only if they can reach it.
        upnp = P.start_upnp(server, a.upnp_port, folder,
                            None if server.server_address[0].startswith('127.') else server.server_address[1])
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    if upnp:
        upnp.stop()
    player.stop()
    library.save()
    made.stop()


if __name__ == '__main__':
    main()
