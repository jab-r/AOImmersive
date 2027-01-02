#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""ravenna-player: choose music in a web browser and play it into a sound card.

It shows the folders of sound files, keeps a queue, and has ravenna-play put
the files into the card bit for bit, with as many channels as they have.
ravenna-tx sends what arrives at the card. See docs/player.md.

Needs only Python 3.8 and ravenna-play.
"""

import argparse
import collections
import importlib.util
import ipaddress
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SOUND = ('.wav', '.w64', '.aif', '.aiff', '.aifc', '.flac', '.m4a', '.dsf', '.dff')
PICTURES = {'.jpg': 'image/jpeg', '.jpeg': 'image/jpeg', '.png': 'image/png', '.webp': 'image/webp'}
COVER_NAMES = ('cover', 'folder', 'front', 'album')
SHARE = '/usr/local/share/aoimmersive/player'
# As in receiver/src/discover.h and sender/src/speakers.cpp.
DISCOVER_PORT = int(os.environ.get('RAVENNA_DISCOVER_PORT', '5100'))
DISCOVER_GROUP = '239.69.0.1'
ENDPOINT_WORD = b'aoimmersive-endpoint-1 '
ENDPOINT_GONE_S = 7.0
HEALTH_OVER_S = 600.0         # how a receiver is doing is said of this long
HEALTH_EVERY_S = 5.0          # and remembered this often
LOST_FOR_S = 3600.0           # a receiver that is heard no more is still named for this long
SET_WORD = b'aoimmersive-set-1 '
BUFFERS = (50, 100, 200, 300, 500, 750, 1000)        # ms of link offset that the page offers
ORDER = ['L', 'R', 'C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Lw', 'Rw', 'Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr']
MAX_FOLDERS = 32     # of music, chosen on the page
HELPER = os.environ.get('RAVENNA_ROOM_HELPER', '/run/aoimmersive-rooms.sock')
UPNP = None          # upnp_renderer.py, once start_upnp() has loaded it
# Where each card's sender reads how much headroom a mix gets; see docs/player.md.
LEVEL_DIR = os.environ.get('RAVENNA_LEVEL_DIR', '/run/aoimmersive')
LEVELS = (None, 9.0, 6.0, 3.0, 0.0)      # None: the automatic one, which cannot clip
LEVEL = 3.0                              # until the user says another
# The filters that a stereo room can render albums of more speakers with, for headphones (docs/headphones.md).
FILTERS = ('direct', 'ambient', 'reverberant')
BUILT_FOR_EARS = re.compile(r'^Built in:.*\bheadphones yes\b', re.M)
# The sender that install-tx.sh installs and that runs for each card: it is asked what it can do.
TX = '/usr/local/bin/ravenna-tx'
ROOM_NAME = re.compile(r'[a-z][a-z0-9]{0,14}$')
SPEAKER = re.compile(r'[A-Za-z0-9]{1,7}$')
# Speakers that make an image between them: best on one box, or on boxes that keep the same time.
PAIRS = [('L', 'R'), ('Lss', 'Rss'), ('Lrs', 'Rrs'), ('Lw', 'Rw'), ('Ltf', 'Rtf'), ('Ltm', 'Rtm'), ('Ltr', 'Rtr')]
LAYOUTS = {'9.1.6': ORDER, '7.1.6': ORDER[:8] + ORDER[10:], '7.1.4': ORDER[:8] + ORDER[10:12] + ORDER[14:],
           '7.1': ORDER[:8], '5.1': ORDER[:6], 'quad': ['L', 'R', 'Lss', 'Rss'], 'stereo': ['L', 'R']}
FOUND_AT_MOST = 200


def natural(name):
    """A key that sorts "2 x" before "10 x"."""
    return [int(p) if p.isdigit() else p.lower() for p in re.split(r'(\d+)', name)]


# ---- What the files say about themselves ----------------------------------

def flac_blocks(f):
    """The metadata blocks of an open FLAC file: (kind, length), with the file at the block."""
    head = f.read(4)
    if head[:3] == b'ID3':
        rest = f.read(6)
        size = 0
        for b in rest[2:6]:
            size = size << 7 | (b & 0x7F)
        f.seek(10 + size)
        head = f.read(4)
    if head != b'fLaC':
        return
    while True:
        h = f.read(4)
        if len(h) < 4:
            return
        at = f.tell()
        length = int.from_bytes(h[1:], 'big')
        yield h[0] & 0x7F, length
        if h[0] & 0x80:
            return
        f.seek(at + length)


def flac_tags(path):
    tags = {}
    with open(path, 'rb') as f:
        for kind, length in flac_blocks(f):
            if kind != 4 or length > 1 << 20:
                continue
            d = f.read(length)
            at = 4 + int.from_bytes(d[0:4], 'little')
            count = int.from_bytes(d[at:at + 4], 'little')
            at += 4
            for _ in range(count):
                n = int.from_bytes(d[at:at + 4], 'little')
                at += 4
                if at + n > len(d):
                    break
                key, eq, value = d[at:at + n].decode('utf-8', 'replace').partition('=')
                at += n
                if eq:
                    tags.setdefault(key.lower(), value)
            break
    out = {k: tags[k] for k in ('title', 'artist', 'album') if tags.get(k)}
    for key, name in (('tracknumber', 'n'), ('discnumber', 'disc')):
        m = re.match(r'\d+', tags.get(key, ''))
        if m:
            out[name] = int(m.group())
    return out


def flac_picture(path):
    with open(path, 'rb') as f:
        for kind, length in flac_blocks(f):
            if kind != 6 or length > 32 << 20:
                continue
            d = f.read(length)
            at = 4
            n = int.from_bytes(d[at:at + 4], 'big')
            mime = d[at + 4:at + 4 + n].decode('ascii', 'replace')
            at += 4 + n
            at += 4 + int.from_bytes(d[at:at + 4], 'big') + 16
            n = int.from_bytes(d[at:at + 4], 'big')
            data = d[at + 4:at + 4 + n]
            if len(data) == n and mime in PICTURES.values():
                return data, mime
    return None


def m4a_atoms(f, start, end):
    """The atoms between two places of an open file: (name, start of content, end)."""
    at = start
    while at + 8 <= end:
        f.seek(at)
        h = f.read(8)
        if len(h) < 8:
            return
        size, head = int.from_bytes(h[:4], 'big'), 8
        if size == 1:
            size, head = int.from_bytes(f.read(8), 'big'), 16
        elif size == 0:
            size = end - at
        if size < head:
            return
        yield h[4:8], at + head, min(at + size, end)
        at += size


def m4a_items(path):
    """The entries of an M4A file's tag list: name -> (type, bytes)."""
    items = {}
    with open(path, 'rb') as f:
        end = os.fstat(f.fileno()).st_size
        place = (0, end)
        for name, skip in ((b'moov', 0), (b'udta', 0), (b'meta', 4), (b'ilst', 0)):
            place = next(((a + skip, b) for n, a, b in m4a_atoms(f, *place) if n == name), None)
            if not place:
                return items
        for name, a, b in list(m4a_atoms(f, *place)):
            for inner, c, d in m4a_atoms(f, a, b):
                if inner == b'data' and 8 <= d - c <= 32 << 20:
                    f.seek(c)
                    kind = int.from_bytes(f.read(4), 'big')
                    f.read(4)
                    items[name] = (kind, f.read(d - c - 8))
                    break
    return items


def m4a_tags(path):
    items = m4a_items(path)
    out = {}
    for name, key in ((b'\xa9nam', 'title'), (b'\xa9ART', 'artist'), (b'aART', 'artist'), (b'\xa9alb', 'album')):
        if name in items and key not in out:
            text = items[name][1].decode('utf-8', 'replace').strip()
            if text:
                out[key] = text
    for name, key in ((b'trkn', 'n'), (b'disk', 'disc')):
        if name in items and len(items[name][1]) >= 4:
            number = int.from_bytes(items[name][1][2:4], 'big')
            if number:
                out[key] = number
    return out


def m4a_picture(path):
    kind, data = m4a_items(path).get(b'covr', (0, b''))
    mime = {13: 'image/jpeg', 14: 'image/png'}.get(kind)
    return (data, mime) if mime and data else None


def id3_size(b):
    """A number in four bytes of seven bits."""
    return b[0] << 21 | b[1] << 14 | b[2] << 7 | b[3]


def id3_frames(d):
    """The frames of an ID3v2 tag: (name, bytes), with the names of version 2.2 as those after it."""
    if len(d) < 10 or d[:3] != b'ID3' or d[3] not in (2, 3, 4):
        return
    major, flags = d[3], d[5]
    d = d[10:10 + id3_size(d[6:10])]
    if flags & 0x80 and major < 4:                  # every FF 00 stands for FF
        d = d.replace(b'\xff\x00', b'\xff')
    if flags & 0x40 and major >= 3 and len(d) >= 4:  # an extended header, not needed
        d = d[id3_size(d[:4]):] if major == 4 else d[4 + int.from_bytes(d[:4], 'big'):]
    old = {b'TT2': b'TIT2', b'TP1': b'TPE1', b'TP2': b'TPE2', b'TAL': b'TALB', b'TRK': b'TRCK', b'TPA': b'TPOS',
           b'PIC': b'APIC'}
    at, head = 0, 6 if major == 2 else 10
    while at + head <= len(d) and d[at]:
        if major == 2:
            name, n = old.get(d[at:at + 3], b''), int.from_bytes(d[at + 3:at + 6], 'big')
        else:
            name, n = d[at:at + 4], id3_size(d[at + 4:at + 8]) if major == 4 else int.from_bytes(d[at + 4:at + 8], 'big')
        at += head
        if n == 0 or at + n > len(d):
            return
        yield name, d[at:at + n], major
        at += n


def id3_text(b):
    """The text of a frame, of which the first byte says how it is written."""
    if not b:
        return ''
    code = {0: 'latin-1', 1: 'utf-16', 2: 'utf-16-be', 3: 'utf-8'}.get(b[0], 'latin-1')
    return b[1:].decode(code, 'replace').split('\0')[0].strip()


def id3_tags(d):
    found = {}
    for name, b, _ in id3_frames(d):
        if name[:1] == b'T':
            found.setdefault(name, id3_text(b))
    out = {}
    for name, key in ((b'TIT2', 'title'), (b'TPE1', 'artist'), (b'TPE2', 'artist'), (b'TALB', 'album')):
        if found.get(name) and key not in out:
            out[key] = found[name]
    for name, key in ((b'TRCK', 'n'), (b'TPOS', 'disc')):
        m = re.match(r'\d+', found.get(name, ''))
        if m and int(m.group()):
            out[key] = int(m.group())
    return out


def id3_picture(d):
    for name, b, major in id3_frames(d):
        if name != b'APIC' or len(b) < 6:
            continue
        wide = b[0] in (1, 2)
        if major == 2:
            mime, at = {b'JPG': 'image/jpeg', b'PNG': 'image/png'}.get(b[1:4].upper()), 4
        else:
            end = b.index(b'\0', 1)
            mime, at = b[1:end].decode('latin-1').lower(), end + 1
            mime = 'image/jpeg' if mime == 'image/jpg' else mime
        at += 1                                     # what the picture is of
        while at + (2 if wide else 1) <= len(b):    # its description, to the 0 that ends it
            if not any(b[at:at + (2 if wide else 1)]):
                break
            at += 2 if wide else 1
        data = b[at + (2 if wide else 1):]
        if mime in PICTURES.values() and data:
            return data, mime
    return None


def dsd_id3(path):
    """The ID3v2 tag of a DSD file, or b'': a DSF says where it is, a DSDIFF has it as a chunk."""
    with open(path, 'rb') as f:
        h = f.read(28)
        size = os.fstat(f.fileno()).st_size
        if h[:4] == b'DSD ' and len(h) == 28:
            at = int.from_bytes(h[20:28], 'little')
            if 28 <= at < size and size - at <= 32 << 20:
                f.seek(at)
                return f.read(size - at)
        elif h[:4] == b'FRM8' and h[12:16] == b'DSD ':
            at = 16
            while at + 12 <= size:
                f.seek(at)
                c = f.read(12)
                if len(c) < 12:
                    break
                n = int.from_bytes(c[4:12], 'big')
                if c[:4] == b'ID3 ' and n <= 32 << 20:
                    return f.read(n)
                at += 12 + n + (n & 1)
    return b''


def read_tags(path):
    try:
        if path.lower().endswith('.flac'):
            return flac_tags(path)
        if path.lower().endswith('.m4a'):
            return m4a_tags(path)
        if path.lower().endswith(('.dsf', '.dff')):
            return id3_tags(dsd_id3(path))
    except (OSError, ValueError, IndexError):
        pass
    return {}


def layout_name(channels, mask):
    """Such as "7.1.4", from the speakers a file names."""
    if channels == 1:
        return 'mono'
    if channels == 2:
        return 'stereo'
    if not mask or bin(mask).count('1') != channels:
        return '%d channels' % channels
    lfe = 1 if mask & 0x8 else 0
    high = bin(mask & 0x3F800).count('1')
    return '%d.%d' % (channels - lfe - high, lfe) + ('.%d' % high if high else '')


# ---- The folders of music -------------------------------------------------

class Library:
    """Folders and files are named by a path that begins with the number of
    the --music folder, such as "0/Artist/Album/01 Song.flac"; "" is the list
    of those folders."""

    def __init__(self, roots, play, cache):
        self.fixed = [os.path.realpath(r) for r in roots]    # of --music; the page does not take these away
        self.chosen = []                                     # on the page, and kept
        self.roots = list(self.fixed)
        self.names = [os.path.basename(r.rstrip('/')) or r for r in self.roots]
        self.play = play
        self.cache_file = cache
        self.lock = threading.Lock()
        self.known = {}          # file -> [size, mtime_ns, what is known of it]
        self.dirty = False
        self.index = []          # (words to find it by, path, is a folder)
        self.indexing = False
        try:
            with open(cache, encoding='utf-8') as f:
                loaded = json.load(f)
            if loaded.get('version') == 1:
                self.known = loaded['files']
        except (OSError, ValueError, KeyError, TypeError, AttributeError):
            pass

    def choose(self, folders, keep=None):
        """The folders chosen on the page are these from now on, after those of --music. Kept in the file
        `keep`, one on each line. Returns why not, or None."""
        folders = [f for f in dict.fromkeys(folders) if f not in self.fixed][:MAX_FOLDERS]
        if keep:
            try:
                os.makedirs(os.path.dirname(keep), exist_ok=True)
                with open(keep + '.new', 'w', encoding='utf-8') as f:
                    f.write(''.join(d + '\n' for d in folders))
                os.replace(keep + '.new', keep)
            except OSError as e:
                return 'the choice cannot be kept: %s' % e.strerror
        with self.lock:
            self.chosen = folders
            # One that is not there now, such as a disk that is not plugged in, is kept and not shown.
            self.roots = self.fixed + [f for f in folders if os.path.isdir(f)]
            self.names = [os.path.basename(r.rstrip('/')) or r for r in self.roots]
            self.index = []
        return None

    def save(self):
        with self.lock:
            if not self.dirty:
                return
            text = json.dumps({'version': 1, 'files': self.known})
            self.dirty = False
        try:
            os.makedirs(os.path.dirname(self.cache_file), exist_ok=True)
            with open(self.cache_file + '.new', 'w', encoding='utf-8') as f:
                f.write(text)
            os.replace(self.cache_file + '.new', self.cache_file)
        except OSError as e:
            print('ravenna-player: %s: %s' % (self.cache_file, e.strerror), file=sys.stderr)

    def real(self, path):
        """The file or folder that a path names, or None if it is not within the music."""
        head, _, rest = path.partition('/')
        if not head.isdigit() or int(head) >= len(self.roots):
            return None
        root = self.roots[int(head)]
        real = os.path.realpath(os.path.join(root, rest))
        return real if real == root or real.startswith(root.rstrip('/') + '/') else None

    def info(self, files):
        """What ravenna-play says of files, in their order."""
        out = []
        for at in range(0, len(files), 40):
            some = files[at:at + 40]
            try:
                said = subprocess.run([self.play, '--info'] + some, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                      timeout=120, check=False).stdout.decode('utf-8', 'replace').splitlines()
            except (OSError, subprocess.TimeoutExpired) as e:
                said = ['- ' + (getattr(e, 'strerror', None) or 'it took too long to read')] * len(some)
            said += ['- ravenna-play did not answer'] * (len(some) - len(said))
            for line in said[:len(some)]:
                p = line.split()
                if len(p) in (5, 6) and p[0] != '-':
                    channels, rate, bits, frames, mask = int(p[0]), int(p[1]), int(p[2]), int(p[3]), int(p[4], 16)
                    out.append({'channels': channels, 'rate': rate, 'bits': bits, 'layout': layout_name(channels, mask),
                                'seconds': round(frames / rate, 2) if frames and rate else None})
                    # A DSD file is played as DoP, at one sixteenth of its rate: DSD64 at 176.4 or 192 kHz.
                    if len(p) == 6 and p[5] == '1':
                        out[-1]['dsd'] = 64 * rate // (192000 if rate % 192000 == 0 else 176400)
                else:
                    out.append({'error': line[2:] or 'cannot be played'})
        return out

    def tracks(self, paths):
        """What is known of the files that the paths name; those that are not files are left out."""
        found, fresh = [], []
        for path in paths:
            real = self.real(path)
            try:
                st = os.stat(real) if real else None
            except OSError:
                st = None
            if not st or not os.path.isfile(real) or not real.lower().endswith(SOUND):
                continue
            with self.lock:
                have = self.known.get(real)
            if have and have[0] == st.st_size and have[1] == st.st_mtime_ns:
                found.append((path, real, have[2]))
            else:
                found.append((path, real, None))
                fresh.append((real, st))
        if fresh:
            for (real, st), info in zip(fresh, self.info([r for r, _ in fresh])):
                info.update(read_tags(real))
                with self.lock:
                    self.known[real] = [st.st_size, st.st_mtime_ns, info]
                    self.dirty = True
        out = []
        for path, real, what in found:
            if what is None:
                with self.lock:
                    what = self.known[real][2]
            t = dict(what)
            t['path'] = path
            stem = os.path.splitext(os.path.basename(real))[0]
            m = re.match(r'(\d{1,3})(?:[\s._-]+)(\S.*)$', stem)
            if 'title' not in t:
                t['title'] = m.group(2) if m else stem
            if 'n' not in t and m:
                t['n'] = int(m.group(1))
            t.setdefault('album', os.path.basename(os.path.dirname(real)))
            t['folder'] = path.rpartition('/')[0]
            out.append(t)
        return out

    def listing(self, real):
        """The folders and sound files of a folder, by name."""
        folders, files = [], []
        try:
            with os.scandir(real) as it:
                for e in it:
                    if e.name.startswith('.'):
                        continue
                    try:
                        if e.is_dir():
                            folders.append(e.name)
                        elif e.name.lower().endswith(SOUND) and e.is_file():
                            files.append(e.name)
                    except OSError:
                        pass
        except OSError:
            pass
        return sorted(folders, key=natural), sorted(files, key=natural)

    def browse(self, path):
        if path == '':
            return {'path': '', 'name': '', 'up': [],
                    'folders': [{'name': n, 'path': str(i)} for i, n in enumerate(self.names)], 'tracks': []}
        real = self.real(path)
        if not real or not os.path.isdir(real):
            return None
        folders, files = self.listing(real)
        tracks = self.tracks([path + '/' + f for f in files])
        if tracks and all('n' in t for t in tracks):
            tracks.sort(key=lambda t: (t.get('disc', 1), t['n']))
        parts = path.split('/')
        up = [{'name': self.names[int(parts[0])] if i == 0 else parts[i], 'path': '/'.join(parts[:i + 1])}
              for i in range(len(parts) - 1)]
        return {'path': path, 'name': self.names[int(parts[0])] if len(parts) == 1 else parts[-1], 'up': up,
                'folders': [{'name': f, 'path': path + '/' + f} for f in folders], 'tracks': tracks}

    def all_tracks(self, path, limit=5000):
        """The tracks of a file, or of a folder and the folders within it, in the order shown."""
        real = self.real(path)
        if real and os.path.isfile(real):
            return self.tracks([path])
        out = []
        shown = self.browse(path) if path else None
        if shown:
            out += [t for t in shown['tracks'] if 'error' not in t]
            for f in shown['folders']:
                if len(out) < limit:
                    out += self.all_tracks(f['path'], limit - len(out))
        return out[:limit]

    def cover(self, path):
        """The picture of a folder, or of the folder of a file: (bytes, type) or None."""
        real = self.real(path)
        if real and os.path.isfile(real):
            real = os.path.dirname(real)
        if not real or not os.path.isdir(real):
            return None
        try:
            names = sorted((n for n in os.listdir(real) if not n.startswith('.')), key=natural)
        except OSError:
            return None
        pictures = [n for n in names if os.path.splitext(n)[1].lower() in PICTURES]
        pictures.sort(key=lambda n: os.path.splitext(n)[0].lower() not in COVER_NAMES)
        try:
            if pictures:
                with open(os.path.join(real, pictures[0]), 'rb') as f:
                    return f.read(), PICTURES[os.path.splitext(pictures[0])[1].lower()]
            for n in names:
                if n.lower().endswith('.flac'):
                    return flac_picture(os.path.join(real, n))
                if n.lower().endswith('.m4a'):
                    return m4a_picture(os.path.join(real, n))
                if n.lower().endswith(('.dsf', '.dff')):
                    return id3_picture(dsd_id3(os.path.join(real, n)))
        except (OSError, ValueError, IndexError):
            pass
        return None

    def forget(self):
        """Read every file anew when it is next shown, whatever its date says."""
        with self.lock:
            self.known = {}
            self.dirty = True

    def scan(self):
        """Make the list that find() looks through; it takes a while on a large library."""
        with self.lock:
            if self.indexing:
                return
            self.indexing = True
        index = []
        for i, root in enumerate(self.roots):
            todo = [(str(i), root)]
            while todo:
                path, real = todo.pop()
                folders, files = self.listing(real)
                rel = path.partition('/')[2].lower()
                for f in folders:
                    index.append(((rel + '/' + f).lower(), path + '/' + f, True))
                    todo.append((path + '/' + f, os.path.join(real, f)))
                for f in files:
                    index.append(((rel + '/' + f).lower(), path + '/' + f, False))
        index.sort(key=lambda e: (not e[2], natural(e[1])))
        with self.lock:
            self.index = index
            self.indexing = False

    def find(self, text):
        words = text.lower().split()
        if not words:
            return {'folders': [], 'tracks': [], 'more': False}
        with self.lock:
            index = self.index
        hits = []
        for where, path, folder in index:
            name = where.rpartition('/')[2]
            # Every word must be there, and one of them in the name itself.
            if all(w in where for w in words) and any(w in name for w in words):
                hits.append((path, folder))
                if len(hits) > FOUND_AT_MOST:
                    break
        more = len(hits) > FOUND_AT_MOST
        hits = hits[:FOUND_AT_MOST]
        folders = []
        for p, _ in (h for h in hits if h[1]):
            parts = p.split('/')
            folders.append({'name': parts[-1], 'path': p, 'in': '/'.join(parts[1:-1])})
        return {'folders': folders, 'tracks': self.tracks([p for p, folder in hits if not folder]), 'more': more}


# ---- The sound cards ------------------------------------------------------

def sound_cards():
    """The cards of install-tx.sh, each with the layout of its sender, or None if it has no sender."""
    out = []
    try:
        with open('/proc/asound/cards', encoding='utf-8', errors='replace') as f:
            names = re.findall(r'^\s*\d+\s+\[(\S+)\s*\]:\s+Loopback\b', f.read(), re.M)
    except OSError:
        names = []
    for name in names:
        layout, group, room_file = None, None, False
        try:
            with open('/etc/aoimmersive/ravenna-tx-%s.conf' % name, encoding='utf-8', errors='replace') as f:
                options = ' '.join(re.findall(r'^TX_OPTIONS=(.*)$', f.read(), re.M))
            m = re.search(r'--layout[ =]([\w.]+)', options)
            room_file = '--room' in options
            layout = m.group(1) if m else 'its room file' if room_file else 'stereo'
            m = re.search(r'--group[ =]([\d.]+)', options)
            group = m.group(1) if m else '239.69.1.10'
            findable = '--unicast' in options
        except OSError:
            findable = False
        out.append({'name': name, 'layout': layout, 'group': group, 'findable': findable, 'room_file': room_file})
    return out


def help_of(tx):
    """What a ravenna-tx says of itself: its options, and in the last line what it was built with."""
    try:
        return subprocess.run([tx, '--help'], capture_output=True, text=True, timeout=10).stdout
    except (OSError, TypeError, subprocess.SubprocessError):
        return ''


def renders(tx):
    """Whether this ravenna-tx can render for headphones: the last line of its help says what it was built with."""
    return bool(BUILT_FOR_EARS.search(help_of(tx)))


# ---- The receivers on the network -----------------------------------------

class Endpoints:
    """Hears what receivers say of themselves (receiver/src/discover.h)."""

    def __init__(self):
        self.lock = threading.Lock()
        self.seen = collections.OrderedDict()      # (address, name, DAC) -> what it said last
        self.past = {}                             # the same -> what it counted, over HEALTH_OVER_S
        self.lost = collections.OrderedDict()      # id -> a receiver that was in a room and is heard no more
        self.why = ''
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if sys.platform == 'darwin':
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
        self.sock = s
        threading.Thread(target=self.hear, args=(s,), daemon=True).start()

    def hear(self, s):
        while True:
            try:
                msg, (address, port) = s.recvfrom(2000)
            except OSError:
                time.sleep(0.5)
                continue
            if not msg.startswith(ENDPOINT_WORD) or len(msg) > 1400:
                continue
            try:
                said = json.loads(msg[len(ENDPOINT_WORD):])
                e = {'address': address, 'port': port, 'heard': time.monotonic()}
                for key in ('name', 'dac', 'card', 'speakers', 'groups', 'sender', 'clock', 'id', 'label', 'sync', 'dsd'):
                    e[key] = str(said.get(key, ''))[:400]
                e['channels'] = min(max(int(said.get('channels', 0)), 0), 64)
                e['given'] = said.get('given') is True
                e['dop'] = said.get('dop') is True
                e['dop_by'] = str(said.get('dop_by', ''))[:8]
                e['receiving'] = said.get('receiving') is True
                for key in ('rate', 'missing_ms', 'up_s'):
                    e[key] = int(said.get(key, 0))
                e['link_offset_ms'] = float(said.get('link_offset_ms', 0))
                e['settable'] = said.get('settable') is True
                # How it is doing: only what it says, and a receiver of before says none of it.
                for key in ('underruns', 'restarts', 'mended_ms'):
                    if key in said:
                        e[key] = max(int(said[key]), 0)
                for key in ('late_ms', 'err_us', 'jitter_us', 'trim_ppm'):
                    if key in said:
                        e[key] = float(said[key])
                        if e[key] != e[key] or abs(e[key]) > 1e9:
                            raise ValueError
                if 'locked' in said:
                    e['locked'] = said['locked'] is True
            except (ValueError, TypeError, AttributeError):
                continue
            with self.lock:
                key = (address, e['name'], e['dac'])
                self.seen[key] = e
                while len(self.seen) > 200:
                    self.past.pop(self.seen.popitem(last=False)[0], None)
                self.lost.pop(e['id'], None)
                past = self.past.setdefault(key, collections.deque())
                if not past or e['heard'] - past[-1]['heard'] >= HEALTH_EVERY_S or e['up_s'] < past[-1]['up_s']:
                    past.append({k: e.get(k, 0) for k in ('heard', 'up_s', 'missing_ms', 'mended_ms', 'underruns', 'restarts')})
                while past[0]['heard'] < e['heard'] - HEALTH_OVER_S:
                    past.popleft()

    def set_offset(self, card, ms):
        """Tell the receivers of the room, each where its own line came from. A receiver keeps the
        value itself (receiver/src/discover.h); nothing is remembered here. Returns how many were told."""
        msg = SET_WORD + json.dumps({'card': card, 'link_offset_ms': ms}, separators=(',', ':')).encode()
        told = [e for e in self.now() if e['card'] == card and e['settable']]
        for e in told:
            for _ in range(2):                     # one may be lost; the second changes nothing
                try:
                    self.sock.sendto(msg, (e['address'], e['port']))
                except OSError:
                    pass
        return len(told)

    def set(self, rid, what):
        """Tell one receiver, by its id, what is its own from now on: any of room, speakers, label, one_dac,
        dop, link_offset_ms, identify (receiver/src/discover.h). Returns whether there is such a receiver."""
        told = [e for e in self.now() if rid and e.get('id') == rid and e['settable']]
        msg = SET_WORD + json.dumps(dict(what, to=rid), separators=(',', ':')).encode()
        for e in told:
            for _ in range(2):
                try:
                    self.sock.sendto(msg, (e['address'], e['port']))
                except OSError:
                    pass
        return bool(told)

    def now(self):
        with self.lock:
            for key in [k for k, e in self.seen.items() if time.monotonic() - e['heard'] > ENDPOINT_GONE_S]:
                e = self.seen.pop(key)
                self.past.pop(key, None)
                # One that was in a room is missed there; heard from another address it is not gone.
                if e.get('id') and e['card'] and not any(o.get('id') == e['id'] for o in self.seen.values()):
                    self.lost[e['id']] = e
                    while len(self.lost) > 100:
                        self.lost.popitem(last=False)
            for rid in [i for i, e in self.lost.items() if time.monotonic() - e['heard'] > LOST_FOR_S]:
                del self.lost[rid]
            # A machine on two networks is heard from both of its addresses: once is enough.
            out, ids = [], set()
            for e in self.seen.values():
                if e.get('id') and e['id'] in ids:
                    continue
                ids.add(e.get('id'))
                out.append(dict(e, health=health(e, self.past.get((e['address'], e['name'], e['dac']), ()))))
            return out

    def gone(self):
        """The receivers that were in a room and are heard no more: which, of which room, and for how long."""
        self.now()
        with self.lock:
            return [{'id': e['id'], 'name': e['name'], 'label': e.get('label', ''), 'room': e['card'],
                     'for_s': int(time.monotonic() - e['heard'])} for e in self.lost.values()]

    def forget(self, rid):
        with self.lock:
            return self.lost.pop(rid, None) is not None


def grew(past, key):
    """By how much a count that a receiver keeps since its start grew over `past`. One that started again
    counts from nothing."""
    total = 0
    for a, b in zip(past, list(past)[1:]):
        total += b[key] - a[key] if b['up_s'] >= a['up_s'] and b[key] >= a[key] else b[key]
    return total


def a_while(ms):
    return '%.1f s' % (ms / 1000.0) if ms >= 1000 else '%d ms' % ms


def health(e, past):
    """How a receiver is doing, from what it says (receiver/src/discover.h) and what it counted of late:
    'good', 'warn' or 'bad', why in words, and the figures."""
    past = list(past)
    over = past[-1]['heard'] - past[0]['heard'] if past else 0.0
    of_late = {k: grew(past, k) for k in ('missing_ms', 'mended_ms', 'underruns', 'restarts')}
    of_late['starts'] = sum(1 for a, b in zip(past, past[1:]) if b['up_s'] < a['up_s'])
    of_late['over_s'] = int(over)
    since = 'in the last %d minutes' % round(over / 60) if over >= 90 else 'in the last minute' if over >= 45 else 'just now'
    says, bad = [], False
    silent = of_late['missing_ms'] - min(of_late['mended_ms'], of_late['missing_ms'])
    if of_late['missing_ms']:
        says.append('%s of audio did not arrive %s%s.' % (
            a_while(of_late['missing_ms']), since,
            '' if not of_late['mended_ms'] else ', all of it bridged' if not silent else
            ', %s of it bridged' % a_while(of_late['mended_ms'])))
        bad = bad or silent >= 1000
    if of_late['underruns']:
        n = of_late['underruns']
        says.append('Its DAC ran out of audio %s %s.' % ('once' if n == 1 else '%d times' % n, since))
        bad = bad or n >= 3
    if of_late['restarts']:
        n = of_late['restarts']
        says.append('It lost its place and began again %s %s.' % ('once' if n == 1 else '%d times' % n, since))
        bad = bad or n >= 3
    # A receiver starts again for a new build, for each change of its settings, and to go to another sender of
    # its room: a few times is how it is set up. One that cannot stay up does it every few seconds.
    if of_late['starts'] >= 5:
        says.append('It started again %d times %s.' % (of_late['starts'], since))
        bad = bad or of_late['starts'] >= 10
    if e.get('receiving') and e.get('dsd') == 'silent':
        says.append('It is silent: the music is DSD, and its DAC has no DSD format. '
                    'If the DAC is known to take DSD as DoP, set "DSD as DoP" to yes for this receiver.')
        bad = True
    buffer = e.get('link_offset_ms') or 0
    if e.get('receiving') and buffer and e.get('late_ms', 0) > 0.75 * buffer:
        says.append('Packets come up to %.0f ms late, of %g ms of buffer: a larger buffer would help.' % (e['late_ms'], buffer))
    if e.get('clock') == 'PTP, held':
        says.append('It hears the PTP clock no more and keeps the time it had.')
    # Not while it plays DSD bit for bit: it then leaves the DAC at its own speed, and puts the drift right in silence.
    if e.get('receiving') and e.get('sync') in ('resample', 'clock') and 'err_us' in e and not e.get('locked') \
            and abs(e['err_us']) >= 1000 and e.get('up_s', 0) >= 60 and e.get('dsd') != 'bit':
        says.append('Its DAC is %.1f ms from where it should be, and not yet in step.' % (abs(e['err_us']) / 1000.0))
    out = {'state': 'bad' if bad else 'warn' if says else 'good', 'says': says, 'of_late': of_late}
    out.update({k: e[k] for k in ('underruns', 'restarts', 'mended_ms', 'late_ms', 'err_us', 'jitter_us', 'trim_ppm', 'locked')
                if k in e})
    if e.get('receiving') and e.get('dsd') in ('bit', 'made'):
        out['dsd'] = e['dsd']
    return out


def add_health(shown, endpoints, gone):
    """Into what rooms() made: with each receiver how it is doing, and with each room those of it that are
    heard no more."""
    by = {(e['address'], e['name'], e['dac']): e.get('health') for e in endpoints}
    lists = [r['endpoints'] for r in shown['rooms']] + [shown.get('others', []), shown.get('new', [])]
    for e in (e for es in lists for e in es):
        e['health'] = by.get((e['address'], e['name'], e['dac']))
    here = {e.get('id') for es in lists for e in es}
    for r in shown['rooms']:
        r['gone'] = [g for g in gone if g['room'].lower() == r['name'].lower() and g['id'] not in here]
    return shown


def buffer_of(card, endpoints):
    """The link offset of the receivers of a room that take one from here: what it is, None if they
    differ, and whether there is any such receiver."""
    have = sorted({e['link_offset_ms'] for e in endpoints if e['card'] == card and e['settable']})
    return {'ms': have[0] if len(have) == 1 else None, 'can': bool(have)}


def set_buffer(eps, room, ms):
    """Tell the receivers of a room its buffer: of a card here, or of a room that receivers wait for. Each
    by its id if it says one, since a receiver of groups names no room; one of before by its room.
    Returns how many were told."""
    told = 0
    for r in rooms(sound_cards(), eps.now())['rooms']:
        if r['name'].lower() != room.lower():
            continue
        for e in r['endpoints']:
            if e['settable'] and e.get('id'):
                told += eps.set(e['id'], {'link_offset_ms': ms})
        told += sum(eps.set_offset(card, ms) for card in
                    {e['card'] for e in eps.now() if e['card'].lower() == room.lower() and e['settable'] and not e.get('id')})
    return told


def holding_layout(channels):
    """The largest layout that so many channels can play; stereo at least."""
    for name in ('9.1.6', '7.1.6', '7.1.4', '7.1', '5.1', 'quad'):
        if len(LAYOUTS[name]) <= channels:
            return name
    return 'stereo'


def propose(speakers, endpoints):
    """Speakers for the receivers of a room that were not given any: {id: one for each channel, '-' for none}.
    `speakers` is the room's layout. What receivers were given is left to them. The rest goes out in the order of
    the layout, first to the boxes that keep PTP time, so that the front speakers are on those; a box with two
    channels or more gets whole pairs while there are any, and boxes of one channel take what is left."""
    taken = {s for e in endpoints if e.get('given') for s in e['outputs'] if s != '-'}
    free = [s for s in speakers if s not in taken]
    todo = [e for e in endpoints if e.get('settable') and e.get('id') and e.get('channels') and not e.get('given')]
    todo.sort(key=lambda e: (e['channels'] == 1, e.get('clock') != 'PTP', bool(e.get('asks')), -e['channels'],
                             natural(e.get('label') or e['name']), e['id']))
    partner = dict(PAIRS + [(b, a) for a, b in PAIRS])
    out = {}
    for e in todo:
        mine = []
        while len(mine) < e['channels'] and free:
            room = e['channels'] - len(mine)
            pick = None
            for s in free:
                both = partner.get(s) in free
                # A pair goes whole; one channel takes one speaker, a single one if there is.
                if both and room >= 2:
                    pick = [s, partner[s]] if speakers.index(s) < speakers.index(partner[s]) else [partner[s], s]
                    break
                if not both and e['channels'] > 1:
                    pick = [s]
                    break
                if e['channels'] == 1:
                    pick = [s]
                    break
            if not pick:
                break
            mine += pick
            free = [s for s in free if s not in pick]
        out[e['id']] = mine + ['-'] * (e['channels'] - len(mine))
    return out


def warnings(room):
    """What is amiss in a room that several receivers play, in words."""
    eps, out = room['endpoints'], []
    who = lambda e: e.get('label') or e['name'] or e['address']       # noqa: E731
    by = collections.OrderedDict()
    for e in eps:
        # One that was given none plays what there was, and is said so elsewhere.
        for s in e['speakers'] if e.get('given', True) else []:
            by.setdefault(s, []).append(e)
    for s, es in by.items():
        if len(es) > 1:
            out.append('%s is played by %s.' % (s, ' and '.join(who(e) for e in es)))
    if len(eps) < 2:
        return out
    for e in eps:
        if e.get('sync') == 'none':
            out.append('%s plays at its DAC\'s own speed and drifts from the others; that is for a box alone in its room.'
                       % who(e))
    if len({e['link_offset_ms'] for e in eps if e.get('link_offset_ms')}) > 1:
        out.append('The receivers have different buffers and do not play together; choose one under Buffer.')
    apart = []
    for a, b in PAIRS:
        for x in by.get(a, [])[:1]:
            for y in by.get(b, [])[:1]:
                if x is not y and (x.get('clock') != 'PTP' or y.get('clock') != 'PTP'):
                    apart.append('%s and %s (%s, %s)' % (a, b, who(x), who(y)))
    if apart:
        out.append('On different boxes that do not both keep PTP time, so up to about 1 ms apart: %s.' % '; '.join(apart))
    return out


def fitting_layout(speakers):
    """The smallest layout that has all of them; stereo if none are named."""
    for name in ('stereo', 'quad', '5.1', '7.1', '7.1.4', '7.1.6', '9.1.6'):
        if all(s in LAYOUTS[name] for s in speakers):
            return name
    return 'stereo'


def rooms(cards, endpoints):
    """The rooms: each sound card here with the receivers that play it and the speakers of its layout
    that none of them plays, and each room that receivers ask for and this machine does not have.
    A room is its receivers', and another sender may have it too: a receiver is in its room whichever
    of them it is with at the moment, and is with the one that plays (receiver/src/unicast.h)."""
    out, others, wanted, new = [], [], collections.OrderedDict(), []
    for c in cards:
        out.append({'name': c['name'], 'layout': c['layout'], 'speakers': LAYOUTS.get(c['layout']),
                    'endpoints': [], 'missing': [], 'findable': bool(c.get('findable', True))})
    for e in sorted(endpoints, key=lambda e: (e['name'], e['dac'], e['address'])):
        shown = {k: e[k] for k in ('name', 'address', 'dac', 'receiving', 'rate', 'missing_ms', 'up_s', 'clock',
                                   'link_offset_ms', 'settable')}
        shown.update({k: e.get(k, d) for k, d in (('id', ''), ('label', ''), ('sync', ''), ('channels', 0), ('given', False), ('dop', False), ('dop_by', ''))})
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
            if not c['group']:
                continue
            first = int(ipaddress.IPv4Address(c['group']))
            count = len(r['speakers']) if r['speakers'] else 64
            if e['card'].lower() == c['name'].lower() or (not e['card'] and groups and first <= groups[0] < first + count):
                room = r
                # With another sender of the room, while that one plays.
                shown['elsewhere'] = bool(e['receiving'] and groups and not first <= groups[0] < first + count)
                # One that was given groups knows no names; the layout has them.
                if not shown['elsewhere'] and not shown['speakers'] and r['speakers']:
                    shown['speakers'] = [r['speakers'][g - first] for g in groups if 0 <= g - first < count]
                break
        if not shown['speakers']:
            shown['speakers'] = [str(ipaddress.IPv4Address(g)) for g in groups]
        if room:
            room['endpoints'].append(shown)
        elif e['card']:
            # A room that this machine does not have: one to be made here, whether or not another sender has it.
            shown['elsewhere'] = bool(e['receiving'])
            wanted.setdefault(e['card'].lower(), []).append(shown)
        elif not groups and e.get('settable') and e.get('id'):
            new.append(shown)           # in no room yet, and waiting to be put in one
        else:
            others.append(shown)
    for r in out:
        played = {s for e in r['endpoints'] for s in e['speakers']}
        r['missing'] = [s for s in r['speakers'] or [] if s not in played] if r['endpoints'] else []
        r['proposed'] = propose(r['speakers'], r['endpoints']) if r['speakers'] else {}
        # Nothing to propose where each already plays just that: a box that has the whole room to itself.
        plays = {e['id']: e['outputs'] + ['-'] * (e['channels'] - len(e['outputs'])) for e in r['endpoints']}
        if all(plays.get(i) == want for i, want in r['proposed'].items()):
            r['proposed'] = {}
    for name, waiting in wanted.items():
        named = [s for e in waiting for s in e['speakers']]
        out.append({'name': name, 'layout': None, 'speakers': None, 'endpoints': waiting, 'missing': [], 'wanted': True,
                    'findable': True, 'can_be_made': bool(ROOM_NAME.match(name)), 'proposed': {},
                    'suggested': fitting_layout(named) if named or not sum(e['channels'] for e in waiting)
                    else holding_layout(sum(e['channels'] for e in waiting))})
    for r in out:
        r['warnings'] = warnings(r)
    return {'rooms': out, 'others': others, 'new': new}


def make_room(name, layout):
    """Ask the helper of install-player.sh --create-rooms for a room. Returns '' or why not."""
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(600)
            s.connect(HELPER)
            s.sendall(('create %s %s\n' % (name, layout)).encode())
            said = b''
            while len(said) < 4000:
                more = s.recv(1000)
                if not more:
                    break
                said += more
    except OSError as e:
        return 'the helper that makes rooms does not answer: %s' % (e.strerror or e)
    last = (said.decode('utf-8', 'replace').strip().splitlines() or [''])[-1]
    return '' if last == 'ok' else last.replace('error: ', '', 1) or 'the helper that makes rooms said nothing'


def device_of(card):
    """What ravenna-play is to play into for a card of install-tx.sh. On a Mac it is another: mac/ravenna_control.py."""
    return 'hw:CARD=%s,DEV=0' % card


def taken(card):
    """Whether a program, such as ravenna-tx, takes what is played into a card of install-tx.sh; None if not known."""
    try:
        with open('/proc/asound/%s/pcm1c/sub0/status' % card, encoding='ascii', errors='replace') as f:
            return f.readline().strip() != 'closed'
    except OSError:
        return None


# ---- What is playing ------------------------------------------------------

class Levels:
    """The headroom that a mix into each card gets: remembered here, and said to the card's sender in a file."""

    def __init__(self, remember):
        self.remember = remember
        self.lock = threading.Lock()
        self.said = {}
        try:
            with open(remember, encoding='utf-8') as f:
                kept = json.load(f)
            self.said = {str(k): v for k, v in kept.items() if v in LEVELS}
        except (OSError, ValueError, AttributeError):
            pass

    def of(self, card):
        return self.said.get(card, LEVEL)

    def can(self):
        return os.access(LEVEL_DIR, os.W_OK)

    def tell(self, cards):
        """Write what each sender is to read, where it is not there yet."""
        with self.lock:
            for name in cards:
                path = os.path.join(LEVEL_DIR, 'level-' + name)
                want = self.of(name)
                text = '' if want is None else '%g\n' % want
                try:
                    try:
                        with open(path, encoding='utf-8') as f:
                            if f.read() == text:
                                continue
                    except OSError:
                        pass
                    with open(path + '.new', 'w', encoding='utf-8') as f:
                        f.write(text)
                    os.chmod(path + '.new', 0o644)
                    os.replace(path + '.new', path)
                except OSError:
                    pass

    def set(self, card, db, cards):
        with self.lock:
            self.said[card] = db
            try:
                os.makedirs(os.path.dirname(self.remember), exist_ok=True)
                with open(self.remember, 'w', encoding='utf-8') as f:
                    json.dump(self.said, f)
            except OSError:
                pass
        self.tell(cards)


def for_ears(card):
    """Whether a card's room can be one for headphones: a stereo one whose sender has no room file of its own,
    which would say what becomes of an album."""
    return card.get('layout') == 'stereo' and not card.get('room_file')


class Ears:
    """What becomes of an album with more speakers than two in a stereo room: folded down, or rendered for
    headphones with one of the FILTERS. Remembered here, and said to the card's sender in a file, as the level
    is; the sender starts anew when the file says another (docs/headphones.md). A Mac does the same by starting
    the sender itself: mac/ravenna_control.py."""

    def __init__(self, remember, tx):
        self.remember, self.tx = remember, tx
        self.lock = threading.Lock()
        self.said = {}
        self.asked, self.able = None, False         # which sender was asked, by its file, and what it said
        try:
            with open(remember, encoding='utf-8') as f:
                kept = json.load(f)
            self.said = {str(k): v for k, v in kept.items() if v in FILTERS}
        except (OSError, ValueError, AttributeError):
            pass

    def of(self, card):
        return self.said.get(card, '')

    def renders(self):
        """Whether the sender renders for headphones and takes the choice from the file: its help says both.
        It is asked again when another has been installed."""
        try:
            at = os.stat(self.tx)
            now = (at.st_ino, at.st_mtime_ns, at.st_size)
        except (OSError, TypeError):
            now = None
        with self.lock:
            if now is None:
                self.asked, self.able = None, False
            elif now != self.asked:
                said = help_of(self.tx)
                self.asked, self.able = now, bool(BUILT_FOR_EARS.search(said)) and '--headphones-file' in said
            return self.able

    def can(self):
        return self.renders() and os.access(LEVEL_DIR, os.W_OK)

    def tell(self, cards):
        """Write what each sender is to read, where the file does not say so yet: the filters, or nothing for
        folded down, which is also what no file means. `cards` are those of sound_cards()."""
        with self.lock:
            for c in cards:
                path = os.path.join(LEVEL_DIR, 'headphones-' + c['name'])
                want = self.said.get(c['name'], '') if for_ears(c) else ''
                text = want + '\n' if want else ''
                try:
                    with open(path, encoding='utf-8', errors='replace') as f:
                        there = f.read()
                except OSError:
                    there = ''
                if there == text:
                    continue
                try:
                    with open(path + '.new', 'w', encoding='utf-8') as f:
                        f.write(text)
                    os.chmod(path + '.new', 0o644)
                    os.replace(path + '.new', path)
                except OSError:
                    pass

    def set(self, card, filters, cards):
        with self.lock:
            if filters:
                self.said[card] = filters
            else:
                self.said.pop(card, None)
            try:
                os.makedirs(os.path.dirname(self.remember), exist_ok=True)
                with open(self.remember, 'w', encoding='utf-8') as f:
                    json.dump(self.said, f)
            except OSError:
                pass
        self.tell(cards)


def set_headphones(ears, player, cards, name, filters):
    """What the page asks with a room's choice for headphones: '' for folded down, or the filters. Returns ''
    or why not. As /api/mac/headphones of mac/ravenna_control.py, and in its words."""
    card = next((c for c in cards if c['name'] == name), None) if isinstance(name, str) else None
    if not card:
        return 'which room?'
    if filters != '' and filters not in FILTERS:
        return 'folded down, or for headphones with direct, ambient or reverberant filters'
    if filters and card['layout'] != 'stereo':
        return 'headphones are a stereo room, and %s is %s' % (name, card['layout'] or 'without a sender')
    if filters and card.get('room_file'):
        return 'the sender of %s has a room file of its own, which says what becomes of an album' % name
    if filters and not ears.renders():
        return 'the ravenna-tx of this machine was built without the renderer for headphones, or is one from ' \
               'before it took this from the page; see docs/headphones.md'
    if not os.access(LEVEL_DIR, os.W_OK):
        return 'this is said to the sender in %s, which this player cannot write' % LEVEL_DIR
    if filters != ears.of(name):
        # The room's sender starts anew with it, so what the page plays there stops; it is paused instead.
        if not player.device and player.card == name and player.state == 'playing':
            player.pause()
        ears.set(name, filters, cards)
    return ''


class Player:
    """The queue, and the one ravenna-play that plays from it."""

    def __init__(self, play, device, card, remember):
        self.play = play
        self.device = device     # an ALSA device, if the card cannot be chosen
        self.card = card
        self.remember = remember
        self.since = 0.0         # when it last began to play
        if not device:
            try:
                with open(remember, encoding='utf-8') as f:
                    last = f.read().strip()
                if any(c['name'] == last for c in sound_cards()):
                    self.card = last
            except OSError:
                pass
        self.lock = threading.RLock()
        self.queue = []          # {'id': number, and what Library.tracks() says}
        self.version = 0         # of the queue, so that it is sent only when it has changed
        self.ids = 0
        self.current = None      # index into the queue
        self.state = 'stopped'   # or 'playing', 'paused'
        self.position = 0.0
        self.position_at = 0.0
        self.error = ''
        self.proc = None
        self.run = 0             # which ravenna-play is the one that counts
        self.handed = None       # id of the entry it was told to play next
        self.ends = 0            # times that a queue was played to its end
        self.watchers = []       # called when what plays has changed, with the lock held: they must not wait

    # Everything below is called with the lock held, except the two readers.

    def _tell(self):
        for watcher in self.watchers:
            watcher()

    def _stop_proc(self):
        proc, self.proc = self.proc, None
        self.run += 1
        self.handed = None
        if not proc:
            return
        try:
            proc.terminate()
            try:
                proc.wait(2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        except OSError:
            pass
        for pipe in (proc.stdin, proc.stdout, proc.stderr):
            try:
                pipe.close()
            except OSError:
                pass

    def _now(self):
        if self.state != 'playing':
            return self.position
        at = self.position + (time.monotonic() - self.position_at)
        length = self.queue[self.current].get('seconds') if self.current is not None else None
        return min(at, length) if length else at

    def _start(self, index, seconds=0.0):
        self._stop_proc()
        self.error = ''
        if not 0 <= index < len(self.queue):
            self.current, self.state, self.position = None, 'stopped', 0.0
            return
        self.current, self.state = index, 'playing'
        self.position, self.position_at = max(0.0, seconds), time.monotonic()
        self.since = self.position_at
        self._tell()
        device = self.device or device_of(self.card)
        try:
            self.proc = subprocess.Popen([self.play, '--device', device, '--start', '%.3f' % self.position,
                                          '--queue'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE)
        except OSError as e:
            self.state, self.error = 'stopped', '%s: %s' % (self.play, e.strerror)
            return
        said = []
        threading.Thread(target=self._errors, args=(self.proc, said), daemon=True).start()
        threading.Thread(target=self._follow, args=(self.proc, self.run, said), daemon=True).start()

    @staticmethod
    def _errors(proc, said):
        try:
            for line in proc.stderr:
                said.append(line.decode('utf-8', 'replace').strip())
                del said[:-5]
        except (OSError, ValueError):
            pass

    def _follow(self, proc, run, said):
        """Reads what one ravenna-play says, and gives it the files."""
        first = True
        try:
            for raw in proc.stdout:
                word = raw.split()
                with self.lock:
                    if run != self.run:
                        return
                    if word[:1] == [b'next']:
                        entry = None
                        if first:
                            entry = self.queue[self.current]
                        elif self.current + 1 < len(self.queue):
                            entry = self.queue[self.current + 1]
                            self.handed = entry['id']
                        first = False
                        try:
                            proc.stdin.write((entry['file'] if entry else '').encode() + b'\n')
                            proc.stdin.flush()
                        except OSError:
                            pass
                    elif word[:1] == [b'file'] and word[1] != b'0':
                        at = next((i for i, e in enumerate(self.queue) if e['id'] == self.handed), None)
                        self.handed = None
                        if at is None:           # it was taken out of the queue just now
                            self._start(self.current + 1 if self.current + 1 < len(self.queue) else -1)
                            return
                        self.current, self.position, self.position_at = at, 0.0, time.monotonic()
                        self._tell()
                    elif word[:1] == [b'at'] and self.handed is None:
                        self.position, self.position_at = float(word[2]), time.monotonic()
                    elif word[:1] == [b'end']:
                        self.current, self.state, self.position = None, 'stopped', 0.0
                        self.ends += 1
                        self._tell()
        except (OSError, ValueError, IndexError):
            pass
        code = proc.wait()
        time.sleep(0.1)                         # for the last of what it had to say
        with self.lock:
            if run != self.run:
                return
            self.proc = None
            if self.state == 'playing':
                self.position = self._now()
                self.state = 'paused' if code else 'stopped'
                if code:
                    self.error = (said[-1] if said else 'ravenna-play stopped').replace('ravenna-play: ', '', 1)
            self._tell()

    def _changed(self):
        self.version += 1
        # What follows the playing file may be another now.
        if self.handed is not None and self.state == 'playing':
            after = self.queue[self.current + 1]['id'] if self.current + 1 < len(self.queue) else None
            if after != self.handed:
                self._start(self.current, self._now())

    # ---- what the page asks for

    def add(self, tracks, how, start=0):
        """how: 'now' replaces the queue and plays, 'next' puts them after the playing one, 'end' at the end."""
        with self.lock:
            entries = []
            for t in tracks:
                if 'error' in t:
                    continue
                self.ids += 1
                e = dict(t)
                e['id'] = self.ids
                entries.append(e)
            if not entries:
                return 0
            if how == 'now':
                self.queue = entries
                self.version += 1
                self._start(start if 0 <= start < len(entries) else 0)
            else:
                at = self.current + 1 if how == 'next' and self.current is not None else len(self.queue)
                self.queue[at:at] = entries
                self._changed()
            return len(entries)

    def remove(self, ident):
        with self.lock:
            at = next((i for i, e in enumerate(self.queue) if e['id'] == ident), None)
            if at is None:
                return
            del self.queue[at]
            if self.current is None or at > self.current:
                self._changed()
            elif at < self.current:
                self.current -= 1
                self.version += 1
            else:
                self.version += 1
                if self.state == 'playing':
                    self._start(at if at < len(self.queue) else -1)
                else:
                    self._stop_proc()
                    self.current, self.state, self.position = None, 'stopped', 0.0

    def move(self, ident, to):
        with self.lock:
            at = next((i for i, e in enumerate(self.queue) if e['id'] == ident), None)
            if at is None:
                return
            playing = self.queue[self.current]['id'] if self.current is not None else None
            entry = self.queue.pop(at)
            self.queue.insert(max(0, min(int(to), len(self.queue))), entry)
            if playing is not None:
                self.current = next(i for i, e in enumerate(self.queue) if e['id'] == playing)
            self._changed()

    def clear(self):
        with self.lock:
            self._stop_proc()
            self.queue, self.current, self.state, self.position, self.error = [], None, 'stopped', 0.0, ''
            self.version += 1
            self._tell()

    def start(self, ident=None):
        """Play the entry with this id, or go on where it was paused, or begin the queue."""
        with self.lock:
            if ident is not None:
                at = next((i for i, e in enumerate(self.queue) if e['id'] == ident), None)
                if at is not None:
                    self._start(at)
            elif self.state == 'paused' and self.current is not None:
                self._start(self.current, self.position)
            elif self.state == 'stopped' and self.queue:
                self._start(0)

    def pause(self):
        with self.lock:
            if self.state == 'playing':
                self.position = self._now()
                self.state = 'paused'
                self._stop_proc()
                self._tell()

    def stop(self):
        with self.lock:
            self._stop_proc()
            self.current, self.state, self.position, self.error = None, 'stopped', 0.0, ''
            self._tell()

    def skip(self, by):
        with self.lock:
            if self.current is None:
                return
            if by < 0 and (self._now() > 3.0 or self.current == 0):
                to = self.current
            else:
                to = self.current + by
            if self.state == 'playing':
                self._start(to)
            elif 0 <= to < len(self.queue):
                self._stop_proc()
                self.current, self.state, self.position = to, 'paused', 0.0
            else:
                self.stop()

    def seek(self, seconds):
        with self.lock:
            if self.current is None:
                return
            length = self.queue[self.current].get('seconds')
            seconds = max(0.0, min(float(seconds), length - 0.5 if length and length > 0.5 else float(seconds)))
            if self.state == 'playing':
                self._start(self.current, seconds)
            else:
                self.position = seconds

    def choose(self, card):
        """Play into another card, from where it is."""
        with self.lock:
            if self.device or not any(c['name'] == card for c in sound_cards()):
                raise ValueError
            if card == self.card:
                return
            self.card = card
            try:
                os.makedirs(os.path.dirname(self.remember), exist_ok=True)
                with open(self.remember, 'w', encoding='utf-8') as f:
                    f.write(card + '\n')
            except OSError:
                pass
            if self.state == 'playing':
                self._start(self.current, self._now())
            else:
                self.error = ''

    def says(self, have):
        with self.lock:
            out = {'state': self.state, 'position': round(self._now(), 2), 'error': self.error,
                   'version': self.version, 'device': self.device or '', 'card': '' if self.device else self.card,
                   'cards': [] if self.device else sound_cards(), 'warning': '',
                   'current': self.queue[self.current]['id'] if self.current is not None else None}
            if not self.device and self.state == 'playing' and time.monotonic() - self.since > 3.0 \
                    and taken(self.card) is False:
                out['warning'] = 'Nothing is sent: no sender takes the sound of the card %s. ' \
                                 'See: journalctl -u ravenna-tx@%s' % (self.card, self.card)
            if have != self.version:
                out['queue'] = [{k: v for k, v in e.items() if k not in ('file', 'art_from')} for e in self.queue]
            return out

    def where(self):
        """In short, for the renderers of upnp_renderer.py: what plays, and what the queue holds."""
        with self.lock:
            return {'state': self.state, 'position': self._now(), 'error': self.error, 'ends': self.ends,
                    'current': self.queue[self.current]['id'] if self.current is not None else None,
                    'ids': [e['id'] for e in self.queue], 'files': [e['file'] for e in self.queue]}

    def art_from(self, ident):
        """Where the cover of a track is that an app named, on its media server; None if it named none."""
        with self.lock:
            return next((e.get('art_from') for e in self.queue if e['id'] == ident), None)


# ---- The web page and what it asks ----------------------------------------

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
    server_version = 'ravenna-player'
    sys_version = ''

    def log_message(self, format, *args):
        pass

    def answer(self, code, body, kind='application/json', keep=None):
        if not isinstance(body, bytes):
            body = json.dumps(body).encode()
        self.send_response(code)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', keep or 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def refuse(self, code, why):
        self.answer(code, {'error': why})

    def state(self, have):
        """What plays, and with each sound card the receivers that have been heard to play it."""
        out = self.server.player.says(have)
        out['scanning'] = self.server.library.indexing
        levels = self.server.levels
        levels.tell([c['name'] for c in out['cards']])
        if getattr(self.server, 'ears', None):
            self.server.ears.tell(out['cards'])
        out['level'] = {'db': levels.of(out['card']), 'can': bool(out['card']) and levels.can()}
        out['buffer'] = buffer_of(out['card'], self.server.endpoints.now()) if out['card'] else {'ms': None, 'can': False}
        if out['cards']:
            for card, room in zip(out['cards'], rooms(out['cards'], self.server.endpoints.now())['rooms']):
                card['receivers'] = [{'name': e.get('label') or e['name'] or e['address'], 'speakers': e['speakers'],
                                      'receiving': e['receiving'], 'elsewhere': bool(e.get('elsewhere'))}
                                     for e in room['endpoints']]
        return out

    def ours(self):
        if host_is_ours(self.headers.get('Host', ''), self.server.names):
            return True
        self.refuse(403, 'open this page by the address or the local name of the machine')
        return False

    def may_choose(self):
        """Whether this browser may say where the music is, which can be any folder that the player can read:
        every browser that reaches the page, as for all else on it, or with --choose-music here only one on
        the machine itself."""
        if getattr(self.server, 'choose_music', 'network') == 'network':
            return True
        try:
            return ipaddress.ip_address(self.client_address[0]).is_loopback
        except ValueError:
            return False

    def do_GET(self):
        if not self.ours():
            return
        library, player = self.server.library, self.server.player
        url = urllib.parse.urlsplit(self.path)
        q = urllib.parse.parse_qs(url.query)
        path = q.get('path', [''])[0]
        if url.path == '/':
            try:
                with open(self.server.page, 'rb') as f:
                    self.answer(200, f.read(), 'text/html; charset=utf-8')
            except OSError as e:
                self.refuse(500, 'the page is missing: %s' % e.strerror)
        elif url.path == '/api/state':
            have = q.get('have', [''])[0]
            self.answer(200, self.state(int(have) if have.isdigit() else -1))
        elif url.path == '/api/rooms':
            heard, cards = self.server.endpoints.now(), sound_cards()
            shown = add_health(rooms(cards, heard), heard, self.server.endpoints.gone())
            shown['why'] = self.server.endpoints.why
            shown['can_make'] = os.path.exists(HELPER)
            # Whether a stereo room can be one for headphones, with which filters, and what each is now;
            # None for a room that cannot. On a Mac its own page has this: mac/ravenna_control.py.
            ears = getattr(self.server, 'ears', None)
            shown['renders'], shown['filters'] = bool(ears and ears.can()), list(FILTERS)
            for r in shown['rooms']:
                r['headphones'] = None
            for c, r in zip(cards, shown['rooms']):
                if shown['renders'] and for_ears(c):
                    r['headphones'] = ears.of(c['name'])
            self.answer(200, shown)
        elif url.path == '/api/browse':
            shown = library.browse(path)
            if shown is None:
                self.refuse(404, 'no such folder')
            else:
                if path == '' and getattr(self.server, 'music_file', None):
                    shown['music'] = {'can': self.may_choose(),
                                      'folders': [{'folder': f, 'fixed': True, 'there': True} for f in library.fixed]
                                                 + [{'folder': f, 'fixed': False, 'there': os.path.isdir(f)}
                                                    for f in library.chosen]}
                self.answer(200, shown)
        elif url.path == '/api/find':
            found = library.find(q.get('q', [''])[0])
            found['looking'] = library.indexing
            self.answer(200, found)
        elif url.path == '/api/cover':
            cover = library.cover(path)
            if cover:
                self.answer(200, cover[0], cover[1], 'max-age=3600')
            else:
                self.answer(404, b'', 'text/plain', 'max-age=300')
        elif url.path == '/api/art':
            # Of a track that an app named: handed on from its media server, so that the page asks only here.
            ident = q.get('id', [''])[0]
            where = player.art_from(int(ident)) if ident.isdigit() and UPNP else None
            cover = UPNP.picture(where) if where else None
            if cover:
                self.answer(200, cover[0], cover[1], 'max-age=3600')
            else:
                self.answer(404, b'', 'text/plain', 'max-age=300')
        else:
            self.refuse(404, 'nothing here')

    do_HEAD = do_GET

    def do_POST(self):
        if not self.ours():
            return
        # A page from elsewhere cannot send this type without asking first, and is not answered.
        if self.headers.get('Content-Type', '').split(';')[0].strip() != 'application/json':
            self.refuse(415, 'send JSON')
            return
        try:
            length = int(self.headers.get('Content-Length', '0'))
            if not 0 <= length <= 1 << 20:
                raise ValueError
            ask = json.loads(self.rfile.read(length) or b'{}')
            if not isinstance(ask, dict):
                raise ValueError
        except ValueError:
            self.refuse(400, 'not understood')
            return
        library, player = self.server.library, self.server.player
        what = urllib.parse.urlsplit(self.path).path
        try:
            if what == '/api/add':
                how = ask.get('how', 'end')
                paths = ask.get('paths', [])
                if how not in ('now', 'next', 'end') or not isinstance(paths, list):
                    raise ValueError
                tracks = []
                for p in paths[:5000]:
                    tracks += library.all_tracks(str(p))
                for t in tracks:
                    t['file'] = library.real(t['path'])
                start = next((i for i, t in enumerate(tracks) if t['path'] == ask.get('start')), 0)
                added = player.add(tracks, how, start)
                if not added:
                    self.refuse(404, 'nothing there that can be played')
                    return
            elif what == '/api/remove':
                player.remove(int(ask['id']))
            elif what == '/api/move':
                player.move(int(ask['id']), int(ask['to']))
            elif what == '/api/clear':
                player.clear()
            elif what == '/api/play':
                player.start(int(ask['id']) if 'id' in ask else None)
            elif what == '/api/pause':
                player.pause()
            elif what == '/api/stop':
                player.stop()
            elif what == '/api/next':
                player.skip(1)
            elif what == '/api/previous':
                player.skip(-1)
            elif what == '/api/seek':
                player.seek(float(ask['seconds']))
            elif what == '/api/card':
                player.choose(str(ask['name']))
            elif what == '/api/level':
                db = ask['db']
                db = None if db is None else float(db)
                card = player.says(-1)['card']
                if db not in LEVELS or not card:
                    raise ValueError
                if not self.server.levels.can():
                    self.refuse(409, 'the level is said to the sender in %s, which this player cannot write' % LEVEL_DIR)
                    return
                self.server.levels.set(card, db, [c['name'] for c in sound_cards()])
            elif what == '/api/headphones' and getattr(self.server, 'ears', None):
                why = set_headphones(self.server.ears, player, sound_cards(), ask.get('name'), ask.get('filters'))
                if why:
                    self.refuse(409, why)
                    return
            elif what == '/api/buffer':
                ms = ask['ms']
                card = str(ask['room']) if 'room' in ask else player.says(-1)['card']
                if ms not in BUFFERS or isinstance(ms, bool) or not card:
                    raise ValueError
                if not set_buffer(self.server.endpoints, card, ms):
                    self.refuse(409, 'no receiver of the room %s takes its buffer from here' % card)
                    return
            elif what in ('/api/receiver', '/api/identify'):
                rid = str(ask['id'])
                eps = self.server.endpoints
                me = next((e for e in eps.now() if rid and e.get('id') == rid and e['settable']), None)
                if not me:
                    self.refuse(404, 'no such receiver is heard, or it takes nothing from a page')
                    return
                tell = {}
                if what == '/api/identify':
                    tell['identify'] = True
                if 'room' in ask:
                    room = str(ask['room'])
                    if room and not ROOM_NAME.match(room):
                        raise ValueError
                    tell['room'] = room
                if 'speakers' in ask:
                    names = ask['speakers']
                    said = [n for n in names if n != '-']
                    if (not isinstance(names, list) or len(names) > (me['channels'] or 64) or len(set(said)) != len(said)
                            or not all(isinstance(n, str) and (n == '-' or SPEAKER.match(n)) for n in names)):
                        raise ValueError
                    tell['speakers'] = ','.join(names)
                if 'label' in ask:
                    label = ''.join(c for c in str(ask['label']) if c >= ' ' and c not in '"\\\x7f').strip()
                    tell['label'] = label.encode()[:31].decode(errors='ignore')
                if 'one_dac' in ask:
                    if not isinstance(ask['one_dac'], bool):
                        raise ValueError
                    tell['one_dac'] = ask['one_dac']
                if 'dop' in ask:
                    # None: as is known of the DAC (receiver/src/dop_dacs.h).
                    if ask['dop'] is not None and not isinstance(ask['dop'], bool):
                        raise ValueError
                    tell['dop'] = ask['dop']
                if tell.get('room') and tell['room'].lower() != me['card'].lower():
                    # Into a room that others play: with their buffer, and in step with them, all of them.
                    there = [e for e in eps.now() if e['card'].lower() == tell['room'].lower() and e.get('id') != rid]
                    ms = buffer_of(tell['room'], there)['ms'] if there else None
                    if ms:
                        tell['link_offset_ms'] = ms
                    if there:
                        tell['one_dac'] = False
                    for e in there:
                        if e.get('sync') == 'none' and e['settable'] and e.get('id'):
                            eps.set(e['id'], {'one_dac': False})
                if not tell:
                    raise ValueError
                eps.set(rid, tell)
            elif what == '/api/forget':
                if not self.server.endpoints.forget(str(ask['id'])):
                    self.refuse(404, 'no such receiver is missed')
                    return
            elif what == '/api/room':
                name, layout = str(ask['name']), str(ask['layout'])
                if not ROOM_NAME.match(name) or layout not in LAYOUTS:
                    raise ValueError
                # Only a room that a receiver is waiting for, and not while this player holds a card.
                asked = [r for r in rooms(sound_cards(), self.server.endpoints.now())['rooms'] if r.get('wanted')]
                if name not in [r['name'] for r in asked]:
                    self.refuse(404, 'no receiver is waiting for a room %s' % name)
                    return
                was = player.says(-1)['state']
                player.pause()
                why = make_room(name, layout)
                if was == 'playing':
                    player.start()
                if why:
                    self.refuse(409, why)
                    return
            elif what == '/api/music' and getattr(self.server, 'music_file', None):
                add, remove = ask.get('add'), ask.get('remove')
                now = list(library.chosen)
                if not self.may_choose():
                    why = 'the folders of music are chosen in a browser on the machine itself'
                elif isinstance(remove, str):
                    why = None if remove in now else 'no such folder, or one of the --music folders of its settings'
                    now = [f for f in now if f != remove]
                elif isinstance(add, str) and add.strip():
                    folder = os.path.realpath(os.path.expanduser(add.strip()))
                    why = ('%s is not a folder that the player can read' % folder
                           if not os.path.isdir(folder) or not os.access(folder, os.R_OK | os.X_OK)
                           else 'it is one of them already' if folder in now + library.fixed
                           else 'at most %d folders' % MAX_FOLDERS if len(now) >= MAX_FOLDERS else None)
                    now.append(folder)
                else:
                    raise ValueError
                why = why or library.choose(now, self.server.music_file)
                if why:
                    self.refuse(409, why)
                    return
                # What is known of the files stays: they are the same files.
                threading.Thread(target=library.scan, daemon=True).start()
            elif what == '/api/rescan':
                library.forget()
                threading.Thread(target=library.scan, daemon=True).start()
            else:
                self.refuse(404, 'nothing here')
                return
        except (KeyError, ValueError, TypeError):
            self.refuse(400, 'not understood')
            return
        library.save()
        self.answer(200, self.state(-1))


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class Options(argparse.ArgumentParser):
    """A settings file, given as @FILE, has an option and its value on each line."""

    def convert_arg_line_to_args(self, arg_line):
        line = arg_line.strip()
        if not line or line.startswith('#'):
            return []
        option, _, value = line.partition(' ')
        return [option, value.strip()] if option.startswith('--') and value.strip() else [line]


def start_upnp(server, port, folder, page=None, bind=''):
    """The rooms as UPnP renderers, for apps on the network to play to (upnp_renderer.py). `folder` is where
    it keeps its files, `page` the port of this page if apps may be told of it, `bind` the one address of the
    machine that apps are answered at, if not all. What runs, or None with the reason said."""
    global UPNP
    here = os.path.dirname(os.path.realpath(__file__))
    found = next((p for p in (os.path.join(here, 'upnp_renderer.py'), os.path.join(SHARE, 'upnp_renderer.py'))
                  if os.path.exists(p)), None)
    if not found:
        print('ravenna-player: UPnP: upnp_renderer.py not found beside this program or in ' + SHARE, file=sys.stderr)
        return None
    if UPNP is None:
        spec = importlib.util.spec_from_file_location('upnp_renderer', found)
        UPNP = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(UPNP)
    player, library = server.player, server.library
    upnp = UPNP.Upnp(player, lambda: [player.card] if player.device else [c['name'] for c in sound_cards()],
                     lambda path: library.info([path])[0], read_tags, folder, port, page, bind)
    why = upnp.start()
    if why:
        print('ravenna-player: UPnP: ' + why, file=sys.stderr)
        return None
    print('ravenna-player: UPnP: apps on the network can play to the rooms, at port %d' % upnp.port, flush=True)
    return upnp


def main():
    ap = Options(prog='ravenna-player', description=__doc__.split('\n')[0], fromfile_prefix_chars='@',
                 epilog='@FILE reads options from a file, one on each line, such as: --music /srv/My Music')
    ap.add_argument('--music', action='append', default=[], metavar='FOLDER',
                    help='a folder of sound files; may be given several times. More are chosen on the page')
    ap.add_argument('--choose-music', choices=('network', 'here'), default='network',
                    help='who may choose folders of music on the page: every browser that reaches it (default), '
                         'which can so list the sound files of every folder the player can read, or only one on '
                         'this machine')
    ap.add_argument('--card', default='ravenna', metavar='NAME',
                    help='the sound card of install-tx.sh to play into, until another is chosen on the page '
                         '(default: ravenna)')
    ap.add_argument('--device', metavar='PCM',
                    help='an ALSA device to play into, instead of the cards; the page then offers no choice')
    ap.add_argument('--port', type=int, default=8090, help='of the web page (default: 8090)')
    ap.add_argument('--bind', default='', metavar='ADDRESS',
                    help='answer only at this address of the machine (default: all)')
    ap.add_argument('--name', action='append', default=[], metavar='NAME',
                    help='another name that browsers reach this machine by')
    ap.add_argument('--play', metavar='PROGRAM', help='ravenna-play, if it is not found by itself')
    ap.add_argument('--tx', metavar='PROGRAM',
                    help='the ravenna-tx that sends the cards, which is asked whether it renders for headphones '
                         '(default: %s, or the one beside ravenna-play)' % TX)
    ap.add_argument('--cache', metavar='FILE', help='where to keep what the files were found to be')
    ap.add_argument('--upnp', choices=('on', 'off'), default='off',
                    help='on: each room is a UPnP renderer, so that apps on the network can play to it; whoever '
                         'is on the network can then play to the rooms (default: off)')
    ap.add_argument('--upnp-port', type=int, default=8092, metavar='N',
                    help='where the renderers answer the apps (default: 8092)')
    a = ap.parse_args()

    here = os.path.dirname(os.path.realpath(__file__))
    play = a.play or next((p for p in (os.path.join(here, '../sender/build/ravenna-play'),
                                       os.path.join(here, 'ravenna-play')) if os.access(p, os.X_OK)), None) \
        or shutil.which('ravenna-play')
    if not play:
        sys.exit('ravenna-player: ravenna-play not found; build it with "make -C sender", or give --play')
    page = next((p for p in (os.path.join(here, 'index.html'), os.path.join(SHARE, 'index.html'))
                 if os.path.exists(p)), None)
    if not page:
        sys.exit('ravenna-player: index.html not found beside this program or in ' + SHARE)
    for folder in a.music:
        if not os.path.isdir(folder):
            sys.exit('ravenna-player: %s is not a folder' % folder)
    cache = a.cache or os.path.join(os.environ.get('CACHE_DIRECTORY') or os.environ.get('XDG_CACHE_HOME')
                                    or os.path.expanduser('~/.cache'), 'aoimmersive', 'player.json')

    library = Library(a.music, os.path.realpath(play), cache)
    player = Player(os.path.realpath(play), a.device, a.card, os.path.join(os.path.dirname(cache), 'card'))
    levels = Levels(os.path.join(os.path.dirname(cache), 'levels'))
    levels.tell([c['name'] for c in sound_cards()])
    tx = a.tx or next((p for p in (TX, os.path.join(os.path.dirname(os.path.realpath(play)), 'ravenna-tx'))
                       if os.access(p, os.X_OK)), None)
    ears = Ears(os.path.join(os.path.dirname(cache), 'headphones'), tx)
    ears.tell(sound_cards())
    try:
        server = Server((a.bind, a.port), Handler)
    except OSError as e:
        sys.exit('ravenna-player: port %d: %s' % (a.port, e.strerror))
    server.library, server.player, server.page = library, player, page
    server.music_file, server.choose_music = os.path.join(os.path.dirname(cache), 'music'), a.choose_music
    try:
        with open(server.music_file, encoding='utf-8') as f:
            library.choose([line.rstrip('\n') for line in f if line.strip()])
    except OSError:
        pass
    server.endpoints = Endpoints()
    server.levels, server.ears = levels, ears
    if server.endpoints.why:
        print('ravenna-player: the receivers of the network cannot be listed: ' + server.endpoints.why, file=sys.stderr)
    host = socket.gethostname().lower()
    server.names = {host, host.partition('.')[0], 'localhost'} | {n.lower() for n in a.name}

    def leave(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, leave)
    threading.Thread(target=library.scan, daemon=True).start()
    print('ravenna-player: http://%s:%d plays %s into %s' % (a.bind or host, server.server_address[1],
                                                           ', '.join(library.roots) or 'no folder yet',
                                                           player.device or 'the sound card ' + player.card), flush=True)
    upnp = None
    if a.upnp == 'on':
        # At the address the page answers at, in numbers whatever --bind called it; upnp_renderer.py has what
        # it makes of all addresses and of this machine alone.
        upnp = start_upnp(server, a.upnp_port, os.path.dirname(cache), server.server_address[1],
                          server.server_address[0])
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    if upnp:
        upnp.stop()
    player.stop()
    library.save()


if __name__ == '__main__':
    main()
