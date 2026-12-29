# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""upnp_renderer: each room as a UPnP renderer, so that an app on the network
can play to it. Part of ravenna-player (ravenna_player.py), which starts it
with --upnp on; see docs/player.md, "Playing from a UPnP app".

An app (a UPnP control point) finds the rooms by SSDP, and tells one of them
the address of a track on a media server. The track is fetched into a file
of the player's own, and that file goes into the player's queue like any
other, so it is played by ravenna-play bit for bit, and the page shows it.
A second address, for the track that follows, is fetched meanwhile and put
behind the first, which is how an album plays without gaps.

There is one queue, the player's. Playing to a room makes it the room that
the player plays to, and what the page starts takes the place of what an app
started, as the other way round.

What it has: the services AVTransport, ConnectionManager and
RenderingControl of a MediaRenderer:1. No volume: the path is bit for bit.
A track is played when all of it has arrived. Only what audio_file.h reads
is played: WAV, W64, AIFF, FLAC, Apple Lossless, DSF and DSDIFF.

Needs only Python 3.8.
"""

import fcntl
import http.client
import ipaddress
import json
import os
import queue
import random
import re
import shutil
import socket
import struct
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape, quoteattr

SSDP_GROUP = '239.255.255.250'
SSDP_PORT = int(os.environ.get('RAVENNA_SSDP_PORT', '1900'))
SSDP_TTL = int(os.environ.get('RAVENNA_SSDP_TTL', '2'))        # 0 keeps a test's packets on its machine
MAX_AGE_S = 1800               # how long an app may take a renderer to be there
ALIVE_EVERY_S = 600.0
LOOK_EVERY_S = 5.0             # for rooms and addresses that came or went
WATCH_EVERY_S = 0.25           # how often the player is asked what it does, at least
SERVER = 'AOImmersive/1 UPnP/1.0 ravenna-player/1'
AGENT = 'ravenna-player'
BODY_MAX = 256 << 10           # of a request
CHUNK = 256 << 10
ARRIVING = '.arriving'         # after a file's name: the file that says it is still being written (sender/src/arriving.h)
# Of a track's sound, here before it is played: a media server may send no faster than it plays.
LEAD_S = float(os.environ.get('RAVENNA_UPNP_LEAD', '3'))
FETCH_TIMEOUT_S = float(os.environ.get('RAVENNA_UPNP_TIMEOUT', '15'))      # without a byte from the media server
RESERVE = 1 << 30              # of the disk, left free
CAP_UNKNOWN = 4 << 30          # of a track whose length the server does not say
ART_MAX = 8 << 20
SUBSCRIBED_S = 1800
SUBSCRIBERS = 32               # to one renderer
NOTIFY_TIMEOUT_S = 3.0
SEARCHES = 64                  # answered at a time

DEVICE = 'urn:schemas-upnp-org:device:MediaRenderer:1'
SERVICES = ('AVTransport', 'ConnectionManager', 'RenderingControl')
EVENT_NS = {'AVTransport': 'urn:schemas-upnp-org:metadata-1-0/AVT/',
            'RenderingControl': 'urn:schemas-upnp-org:metadata-1-0/RCS/'}
# What a media server may call the files that audio_file.h reads.
MIME = ('audio/flac', 'audio/x-flac', 'audio/wav', 'audio/x-wav', 'audio/wave', 'audio/vnd.wave', 'audio/aiff',
        'audio/x-aiff', 'audio/mp4', 'audio/m4a', 'audio/x-m4a', 'audio/dsd', 'audio/x-dsd', 'audio/dsf',
        'audio/x-dsf', 'audio/dff', 'audio/x-dff', 'audio/x-dsdiff')
SINK = ','.join('http-get:*:%s:*' % m for m in MIME)
PICTURES = ('image/jpeg', 'image/png', 'image/webp', 'image/gif')
NOT_SOUND = 'not a WAV, W64, AIFF, FLAC, M4A, DSF or DSDIFF file'


def service_type(name):
    return 'urn:schemas-upnp-org:service:%s:1' % name


class Refused(Exception):
    """A request that is answered with a UPnP error."""

    def __init__(self, code, why):
        super().__init__(why)
        self.code, self.why = code, why


def parse(text):
    """An XML document from the network. One that declares a document type or entities is not read: the
    parser would make of a few lines as much text as there is memory."""
    if isinstance(text, str):
        text = text.encode('utf-8', 'replace')
    if len(text) > BODY_MAX or re.search(br'<!\s*(DOCTYPE|ENTITY)', text, re.I):
        raise ValueError('not taken')
    try:
        return ET.fromstring(text)
    except ET.ParseError:
        raise ValueError('not XML')


def local(tag):
    return tag.rpartition('}')[2] if isinstance(tag, str) else ''


def clock(seconds):
    """H:MM:SS, as UPnP writes a time."""
    s = int(seconds or 0)
    return '%d:%02d:%02d' % (s // 3600, s // 60 % 60, s % 60)


def seconds_of(text):
    """What clock() wrote, or an app: H:MM:SS, with or without a fraction. None if it is not a time."""
    m = re.match(r'\s*(?:(\d+):)?(\d{1,2}):(\d{1,2})(\.\d+)?\s*$', text or '')
    if not m:
        return None
    return int(m.group(1) or 0) * 3600 + int(m.group(2)) * 60 + int(m.group(3)) + float(m.group(4) or 0)


def kind_of(head):
    """The ending of a sound file that begins like this, as audio_open() (sender/src/audio_file.c) tells them
    apart; None if it is none of them."""
    if head[:4] == b'RIFF' and head[8:12] == b'WAVE':
        return '.wav'
    if head[:4] == b'riff' and head[24:28] == b'wave':
        return '.w64'
    if head[:4] == b'FORM' and head[8:12] in (b'AIFF', b'AIFC'):
        return '.aiff'
    if head[4:8] == b'ftyp':
        return '.m4a'
    if head[:4] == b'fLaC' or head[:3] == b'ID3':
        return '.flac'
    if head[:4] == b'DSD ':
        return '.dsf'
    if head[:4] == b'FRM8':
        return '.dff'
    return None


def opener():
    """Fetches http and https addresses and nothing else, also not after being sent on to another address,
    and without the proxy of the environment: media servers are on this network."""
    o = urllib.request.OpenerDirector()
    for h in (urllib.request.HTTPHandler, urllib.request.HTTPSHandler, urllib.request.HTTPRedirectHandler,
              urllib.request.HTTPDefaultErrorHandler, urllib.request.HTTPErrorProcessor,
              urllib.request.UnknownHandler):
        o.add_handler(h())
    o.addheaders = [('User-Agent', AGENT)]
    return o


def per_second(info, length):
    """About how many bytes of a file hold a second of its sound: by its `length` in bytes if that is known,
    else no more than this, which is the sound as it is played."""
    if length and info.get('seconds'):
        return length / info['seconds']
    return info.get('rate', 0) * info.get('channels', 0) * 3


def fetchable(url):
    try:
        u = urllib.parse.urlsplit(url)
        return u.scheme in ('http', 'https') and bool(u.hostname)
    except ValueError:
        return False


def picture(url):
    """A cover from a media server: (bytes, type), or None if it is no picture or too large."""
    if not fetchable(url):
        return None
    try:
        with opener().open(url, timeout=10) as r:
            kind = r.headers.get_content_type()
            body = r.read(ART_MAX + 1)
    except (OSError, ValueError, http.client.HTTPException):
        return None
    return (body, kind) if kind in PICTURES and len(body) <= ART_MAX else None


def didl(meta):
    """What an app says of a track, in DIDL-Lite: its title, artist, album, cover and length."""
    out = {}
    try:
        root = parse(meta) if meta and meta.strip() else None
    except ValueError:
        root = None
    for e in root.iter() if root is not None else ():
        name, text = local(e.tag), (e.text or '').strip()
        if name == 'title' and text:
            out.setdefault('title', text)
        elif name in ('artist', 'creator') and text:
            out.setdefault('artist', text)
        elif name == 'album' and text:
            out.setdefault('album', text)
        elif name == 'albumArtURI' and fetchable(text):
            out.setdefault('art_from', text)
        elif name == 'res' and seconds_of(e.get('duration')):
            out.setdefault('seconds', round(seconds_of(e.get('duration')), 2))
    return out


def addresses():
    """The IPv4 addresses this machine has on its networks."""
    found = []
    code = 0xc0206921 if sys.platform == 'darwin' else 0x8915       # SIOCGIFADDR
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for _, name in socket.if_nameindex():
            try:
                got = fcntl.ioctl(s, code, struct.pack('16s24x', name.encode()[:15]))
            except OSError:
                continue                    # it has no address
            a = socket.inet_ntoa(got[20:24])
            if not a.startswith('127.') and a != '0.0.0.0' and a not in found:
                found.append(a)
    except OSError:
        pass
    finally:
        s.close()
    return found or [a for a in [address_towards(SSDP_GROUP)] if a and not a.startswith('127.')]


def address_towards(there):
    """The address of this machine that packets to `there` leave from; None if there is no way."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((there, 9))
        return s.getsockname()[0]
    except OSError:
        return None
    finally:
        s.close()


# ---- What a renderer says of itself ---------------------------------------

# Of each action its arguments: name, the state variable it is of, and '>' for one that is answered.
ACTIONS = {
    'AVTransport': {
        'SetAVTransportURI': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('CurrentURI', 'AVTransportURI'),
                              ('CurrentURIMetaData', 'AVTransportURIMetaData')],
        'SetNextAVTransportURI': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('NextURI', 'NextAVTransportURI'),
                                  ('NextURIMetaData', 'NextAVTransportURIMetaData')],
        'GetMediaInfo': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('NrTracks', 'NumberOfTracks', '>'),
                         ('MediaDuration', 'CurrentMediaDuration', '>'), ('CurrentURI', 'AVTransportURI', '>'),
                         ('CurrentURIMetaData', 'AVTransportURIMetaData', '>'), ('NextURI', 'NextAVTransportURI', '>'),
                         ('NextURIMetaData', 'NextAVTransportURIMetaData', '>'),
                         ('PlayMedium', 'PlaybackStorageMedium', '>'), ('RecordMedium', 'RecordStorageMedium', '>'),
                         ('WriteStatus', 'RecordMediumWriteStatus', '>')],
        'GetTransportInfo': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('CurrentTransportState', 'TransportState', '>'),
                             ('CurrentTransportStatus', 'TransportStatus', '>'),
                             ('CurrentSpeed', 'TransportPlaySpeed', '>')],
        'GetPositionInfo': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('Track', 'CurrentTrack', '>'),
                            ('TrackDuration', 'CurrentTrackDuration', '>'),
                            ('TrackMetaData', 'CurrentTrackMetaData', '>'), ('TrackURI', 'CurrentTrackURI', '>'),
                            ('RelTime', 'RelativeTimePosition', '>'), ('AbsTime', 'AbsoluteTimePosition', '>'),
                            ('RelCount', 'RelativeCounterPosition', '>'), ('AbsCount', 'AbsoluteCounterPosition', '>')],
        'GetDeviceCapabilities': [('InstanceID', 'A_ARG_TYPE_InstanceID'),
                                  ('PlayMedia', 'PossiblePlaybackStorageMedia', '>'),
                                  ('RecMedia', 'PossibleRecordStorageMedia', '>'),
                                  ('RecQualityModes', 'PossibleRecordQualityModes', '>')],
        'GetTransportSettings': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('PlayMode', 'CurrentPlayMode', '>'),
                                 ('RecQualityMode', 'CurrentRecordQualityMode', '>')],
        'GetCurrentTransportActions': [('InstanceID', 'A_ARG_TYPE_InstanceID'),
                                       ('Actions', 'CurrentTransportActions', '>')],
        'Stop': [('InstanceID', 'A_ARG_TYPE_InstanceID')],
        'Play': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('Speed', 'TransportPlaySpeed')],
        'Pause': [('InstanceID', 'A_ARG_TYPE_InstanceID')],
        'Seek': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('Unit', 'A_ARG_TYPE_SeekMode'),
                 ('Target', 'A_ARG_TYPE_SeekTarget')],
        'Next': [('InstanceID', 'A_ARG_TYPE_InstanceID')],
        'Previous': [('InstanceID', 'A_ARG_TYPE_InstanceID')],
    },
    'ConnectionManager': {
        'GetProtocolInfo': [('Source', 'SourceProtocolInfo', '>'), ('Sink', 'SinkProtocolInfo', '>')],
        'GetCurrentConnectionIDs': [('ConnectionIDs', 'CurrentConnectionIDs', '>')],
        'GetCurrentConnectionInfo': [('ConnectionID', 'A_ARG_TYPE_ConnectionID'), ('RcsID', 'A_ARG_TYPE_RcsID', '>'),
                                     ('AVTransportID', 'A_ARG_TYPE_AVTransportID', '>'),
                                     ('ProtocolInfo', 'A_ARG_TYPE_ProtocolInfo', '>'),
                                     ('PeerConnectionManager', 'A_ARG_TYPE_ConnectionManager', '>'),
                                     ('PeerConnectionID', 'A_ARG_TYPE_ConnectionID', '>'),
                                     ('Direction', 'A_ARG_TYPE_Direction', '>'),
                                     ('Status', 'A_ARG_TYPE_ConnectionStatus', '>')],
    },
    'RenderingControl': {
        'ListPresets': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('CurrentPresetNameList', 'PresetNameList', '>')],
        'SelectPreset': [('InstanceID', 'A_ARG_TYPE_InstanceID'), ('PresetName', 'A_ARG_TYPE_PresetName')],
    },
}
# Of each state variable its type, and the values it can have, if they are few. '!' before the type: its
# changes are told to those who subscribe.
VARIABLES = {
    'AVTransport': {
        'TransportState': ('string', ('STOPPED', 'PLAYING', 'PAUSED_PLAYBACK', 'TRANSITIONING', 'NO_MEDIA_PRESENT')),
        'TransportStatus': ('string', ('OK', 'ERROR_OCCURRED')),
        'PlaybackStorageMedium': ('string', ('NONE', 'NETWORK')), 'RecordStorageMedium': ('string', ('NOT_IMPLEMENTED',)),
        'PossiblePlaybackStorageMedia': ('string', ()), 'PossibleRecordStorageMedia': ('string', ()),
        'CurrentPlayMode': ('string', ('NORMAL',)), 'TransportPlaySpeed': ('string', ('1',)),
        'RecordMediumWriteStatus': ('string', ('NOT_IMPLEMENTED',)),
        'CurrentRecordQualityMode': ('string', ('NOT_IMPLEMENTED',)), 'PossibleRecordQualityModes': ('string', ()),
        'NumberOfTracks': ('ui4', ()), 'CurrentTrack': ('ui4', ()), 'CurrentTrackDuration': ('string', ()),
        'CurrentMediaDuration': ('string', ()), 'CurrentTrackMetaData': ('string', ()),
        'CurrentTrackURI': ('string', ()), 'AVTransportURI': ('string', ()), 'AVTransportURIMetaData': ('string', ()),
        'NextAVTransportURI': ('string', ()), 'NextAVTransportURIMetaData': ('string', ()),
        'RelativeTimePosition': ('string', ()), 'AbsoluteTimePosition': ('string', ()),
        'RelativeCounterPosition': ('i4', ()), 'AbsoluteCounterPosition': ('i4', ()),
        'CurrentTransportActions': ('string', ()), 'LastChange': ('!string', ()),
        'A_ARG_TYPE_SeekMode': ('string', ('REL_TIME', 'ABS_TIME', 'TRACK_NR')),
        'A_ARG_TYPE_SeekTarget': ('string', ()), 'A_ARG_TYPE_InstanceID': ('ui4', ()),
    },
    'ConnectionManager': {
        'SourceProtocolInfo': ('!string', ()), 'SinkProtocolInfo': ('!string', ()),
        'CurrentConnectionIDs': ('!string', ()),
        'A_ARG_TYPE_ConnectionStatus': ('string', ('OK', 'ContentFormatMismatch', 'InsufficientBandwidth',
                                                   'UnreliableChannel', 'Unknown')),
        'A_ARG_TYPE_ConnectionManager': ('string', ()), 'A_ARG_TYPE_Direction': ('string', ('Input', 'Output')),
        'A_ARG_TYPE_ProtocolInfo': ('string', ()), 'A_ARG_TYPE_ConnectionID': ('i4', ()),
        'A_ARG_TYPE_AVTransportID': ('i4', ()), 'A_ARG_TYPE_RcsID': ('i4', ()),
    },
    'RenderingControl': {
        'PresetNameList': ('string', ()), 'LastChange': ('!string', ()),
        'A_ARG_TYPE_InstanceID': ('ui4', ()), 'A_ARG_TYPE_PresetName': ('string', ('FactoryDefaults',)),
    },
}


def scpd(service):
    """The description of a service, as UPnP wants it."""
    actions = []
    for name, args in ACTIONS[service].items():
        said = ''.join('<argument><name>%s</name><direction>%s</direction><relatedStateVariable>%s'
                       '</relatedStateVariable></argument>' % (a[0], 'out' if len(a) > 2 else 'in', a[1]) for a in args)
        actions.append('<action><name>%s</name><argumentList>%s</argumentList></action>' % (name, said))
    variables = []
    for name, (kind, values) in VARIABLES[service].items():
        allowed = '<allowedValueList>%s</allowedValueList>' % ''.join(
            '<allowedValue>%s</allowedValue>' % v for v in values) if values else ''
        variables.append('<stateVariable sendEvents="%s"><name>%s</name><dataType>%s</dataType>%s</stateVariable>'
                         % ('yes' if kind[0] == '!' else 'no', name, kind.lstrip('!'), allowed))
    return ('<?xml version="1.0" encoding="utf-8"?>\n<scpd xmlns="urn:schemas-upnp-org:service-1-0">'
            '<specVersion><major>1</major><minor>0</minor></specVersion><actionList>%s</actionList>'
            '<serviceStateTable>%s</serviceStateTable></scpd>' % (''.join(actions), ''.join(variables))).encode()


# ---- A track, on its way here and here ------------------------------------

class Track:
    """An address that an app gave, and the file of the player's own that it becomes."""

    def __init__(self, uri, meta):
        self.uri, self.meta = uri, meta
        self.tags = didl(meta)
        self.state = 'arriving'      # then 'there', when it can be played, or 'failed'
        self.why = ''
        self.path = None
        self.length = None           # bytes of all of it, if the media server says
        self.got = 0                 # bytes of it that are here
        self.began = 0.0             # when the first of them came
        self.whole = False           # all of them are
        self.more = threading.Event()
        self.told = None             # the state that arrived() last dealt with
        self.info = {}               # what ravenna-play says of the file
        self.entry = None            # its id in the player's queue, while it is there
        self.gone = False            # nobody wants it any more

    def seconds(self):
        return self.info.get('seconds') or self.tags.get('seconds') or 0

    def fail(self, why):
        if self.state != 'failed':
            self.state, self.why = 'failed', why

    def over(self):
        """No more of it will come, or none is wanted."""
        return self.whole or self.gone or self.state == 'failed'

    def enough(self, lead, each_second):
        """How many bytes of it have to be here before it is played, so that the rest is here before it is
        needed, if it goes on arriving as fast as it has so far: `lead`, for one that arrives at least as fast
        as it plays, which is `each_second` bytes. A slower one needs more, by its length, and all of it if the
        media server does not say that."""
        took = time.monotonic() - self.began
        if took <= 0 or self.got >= each_second * took:
            return lead
        if self.length is None:
            return float('inf')
        return max(lead, self.length * (1 - self.got / (each_second * took)))

    def as_entry(self, room):
        """As the player's queue has a track (Library.tracks() in ravenna_player.py)."""
        e = dict(self.info)
        e.update({k: v for k, v in self.tags.items() if k in ('title', 'artist', 'album', 'art_from')})
        if not e.get('title'):
            name = urllib.parse.unquote(urllib.parse.urlsplit(self.uri).path.rpartition('/')[2])
            e['title'] = os.path.splitext(name)[0] or 'A track from a UPnP app'
        e['file'], e['upnp'], e['art'] = self.path, room, 'art_from' in e
        return e


# ---- A room as a renderer -------------------------------------------------

class Renderer:
    """What an app has told one room, and those who want to hear of its changes."""

    def __init__(self, room, ident):
        self.room, self.uuid = room, ident
        self.now = None          # the Track that plays, or is to
        self.then = None         # the one after it
        self.want = False        # to play as soon as the track has arrived
        self.status = 'OK'
        self.playing = False     # ours was playing when the player was last asked
        self.subs = {}           # SID -> who is told of changes
        self.told = {}           # what they were told last, of AVTransport


class Subscription:
    def __init__(self, service, urls, seconds):
        self.sid = 'uuid:' + str(uuid.uuid4())
        self.service, self.urls = service, urls
        self.made = time.monotonic()
        self.until = self.made + seconds
        self.seq = 0
        self.fails = 0


class Upnp:
    """The rooms as renderers. `player` is the Player of ravenna_player.py; `rooms` says the names of the rooms
    there are now; `info` and `tags` say what a sound file is and what it says of itself; `folder` is where
    this keeps its files. `page` is the port of the player's page, if apps may be told of it. `bind` is the one
    address of the machine at which apps are answered, in numbers, or empty for all of them. It may be the
    address that the page answers at: 0.0.0.0 is all of them too, and a page for this machine alone says nothing
    of the apps, which are elsewhere by their nature, so they are answered everywhere and not told of the page."""

    def __init__(self, player, rooms, info, tags, folder, port, page=None, bind=''):
        self.player, self.rooms, self.info, self.tags = player, rooms, info, tags
        self.spool, self.ids_file = os.path.join(folder, 'upnp'), os.path.join(folder, 'upnp-rooms')
        if bind.startswith('127.'):
            page, bind = None, ''
        self.port, self.page, self.bind = port, page, '' if bind == '0.0.0.0' else bind
        self.lock = threading.RLock()        # taken before the player's, never after
        self.renderers = {}                  # uuid -> Renderer
        self.ids = {}                        # room -> uuid, for good
        self.files = 0
        self.wake = threading.Event()
        self.leave = False
        self.events = queue.Queue()
        self.ends = 0
        self.searches = 0
        self.joined = set()
        self.http = self.hear = self.say = None
        self.early = False                   # tracks are played while they arrive: start() finds out
        self.host = socket.gethostname().partition('.')[0]

    # ---- starting and stopping

    def start(self):
        """Empty if it runs now, else why not."""
        try:
            shutil.rmtree(self.spool, ignore_errors=True)
            os.makedirs(self.spool, exist_ok=True)
        except OSError as e:
            return '%s: %s' % (self.spool, e.strerror)
        try:
            with open(self.ids_file, encoding='utf-8') as f:
                self.ids = {str(k): str(v) for k, v in json.load(f).items()}
        except (OSError, ValueError, AttributeError):
            self.ids = {}
        try:
            self.http = Server((self.bind, self.port), Handler)
        except OSError as e:
            return 'port %d: %s' % (self.port, e.strerror)
        self.http.upnp = self
        self.port = self.http.server_address[1]
        try:
            self.hear = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.hear.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, 'SO_REUSEPORT'):
                self.hear.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            self.hear.bind(('', SSDP_PORT))
            self.say = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.say.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, SSDP_TTL)
        except OSError as e:
            self.http.server_close()
            return 'port %d, where apps look for renderers: %s' % (SSDP_PORT, e.strerror)
        self.early = self.reads_arriving()
        if not self.early:
            print('ravenna-player: UPnP: the ravenna-play of this machine does not read a track while it arrives, '
                  'so each is played when all of it is here; a newer build does', file=sys.stderr, flush=True)
        self.player.watchers.append(self.wake.set)
        for run in (self.http.serve_forever, self.listen, self.watch, self.notify):
            threading.Thread(target=run, daemon=True).start()
        return ''

    def reads_arriving(self):
        """Whether what plays files on this machine waits for a file that still arrives (sender/src/arriving.h),
        asked with a WAV file of which a second is said and a few samples are there. A build from before that
        says how much is there, and would play a track only as far as it had come."""
        path = os.path.join(self.spool, 'asked.wav')
        rate, row = 48000, 6
        head = (b'RIFF' + struct.pack('<I', 36 + rate * row) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, rate,
                rate * row, row, 24) + b'data' + struct.pack('<I', rate * row))
        try:
            with open(path + ARRIVING, 'w', encoding='ascii') as f:
                f.write('%d\n' % (len(head) + rate * row))
            with open(path, 'wb') as f:
                f.write(head + bytes(10 * row))
            return self.info(path).get('seconds') == 1.0
        except OSError:
            return False
        finally:
            for gone in (path + ARRIVING, path):
                try:
                    os.remove(gone)
                except OSError:
                    pass

    def stop(self):
        with self.lock:
            self.leave = True
            for r in list(self.renderers.values()):
                self.announce(r, 'byebye')
                for t in (r.now, r.then):
                    if t:
                        t.gone = True
            self.renderers = {}
        self.wake.set()
        if self.http:
            self.http.shutdown()
            self.http.server_close()
        for s in (self.hear, self.say):
            if s:
                s.close()
        shutil.rmtree(self.spool, ignore_errors=True)

    # ---- the rooms there are

    def addresses(self):
        return [self.bind] if self.bind else addresses()

    def look(self):
        """A renderer for each room there is now, and none for one that went."""
        try:
            names = [str(n) for n in self.rooms()]
        except (OSError, ValueError):
            return
        fresh = False
        for a in self.addresses():
            if a not in self.joined:
                try:
                    self.hear.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                                         socket.inet_aton(SSDP_GROUP) + socket.inet_aton(a))
                except OSError:
                    pass                # it is joined there already, or the interface takes no groups
                self.joined.add(a)
                fresh = True
        with self.lock:
            have = {r.room: r for r in self.renderers.values()}
            for room in names:
                if room in have:
                    if fresh:
                        self.announce(have[room], 'alive')
                    continue
                if room not in self.ids:
                    self.ids[room] = str(uuid.uuid4())
                    try:
                        with open(self.ids_file + '.new', 'w', encoding='utf-8') as f:
                            json.dump(self.ids, f)
                        os.replace(self.ids_file + '.new', self.ids_file)
                    except OSError:
                        pass
                r = Renderer(room, self.ids[room])
                self.renderers[r.uuid] = r
                self.announce(r, 'alive')
            for room, r in have.items():
                if room not in names:
                    self.announce(r, 'byebye')
                    self.drop(r, r.now)
                    self.drop(r, r.then)
                    del self.renderers[r.uuid]

    def name_of(self, r):
        return '%s (AOImmersive on %s)' % (r.room, self.host)

    def description(self, r, host):
        page = ''
        if self.page and host:
            page = '<presentationURL>http://%s:%d/</presentationURL>' % (escape(host), self.page)
        services = ''.join(
            '<service><serviceType>%s</serviceType><serviceId>urn:upnp-org:serviceId:%s</serviceId>'
            '<SCPDURL>/%s.xml</SCPDURL><controlURL>/%s/control/%s</controlURL><eventSubURL>/%s/event/%s</eventSubURL>'
            '</service>' % (service_type(s), s, s, r.uuid, s, r.uuid, s) for s in SERVICES)
        return ('<?xml version="1.0" encoding="utf-8"?>\n<root xmlns="urn:schemas-upnp-org:device-1-0">'
                '<specVersion><major>1</major><minor>0</minor></specVersion><device><deviceType>%s</deviceType>'
                '<friendlyName>%s</friendlyName><manufacturer>AOImmersive</manufacturer>'
                '<modelDescription>A room of AOImmersive, played to bit for bit</modelDescription>'
                '<modelName>ravenna-player</modelName><UDN>uuid:%s</UDN>'
                '<dlna:X_DLNADOC xmlns:dlna="urn:schemas-dlna-org:device-1-0">DMR-1.50</dlna:X_DLNADOC>'
                '<serviceList>%s</serviceList>%s</device></root>'
                % (DEVICE, escape(self.name_of(r)), r.uuid, services, page)).encode()

    # ---- SSDP: being found

    @staticmethod
    def names(r):
        """What a renderer is known by: (NT or ST, USN) of each."""
        u = 'uuid:' + r.uuid
        return [('upnp:rootdevice', u + '::upnp:rootdevice'), (u, u), (DEVICE, u + '::' + DEVICE)] \
            + [(service_type(s), u + '::' + service_type(s)) for s in SERVICES]

    def announce(self, r, what):
        """Say to everyone that a renderer is there, or goes."""
        if not self.say:
            return
        for a in self.addresses():
            try:
                self.say.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(a))
            except OSError:
                continue
            for nt, usn in self.names(r):
                lines = ['NOTIFY * HTTP/1.1', 'HOST: %s:%d' % (SSDP_GROUP, SSDP_PORT), 'NT: ' + nt,
                         'NTS: ssdp:' + what, 'USN: ' + usn]
                if what == 'alive':
                    lines += ['CACHE-CONTROL: max-age=%d' % MAX_AGE_S, 'SERVER: ' + SERVER,
                              'LOCATION: http://%s:%d/%s/description.xml' % (a, self.port, r.uuid)]
                try:
                    self.say.sendto('\r\n'.join(lines + ['', '']).encode(), (SSDP_GROUP, SSDP_PORT))
                except OSError:
                    break               # no way there from this address

    def listen(self):
        """Answers the apps that ask who is there."""
        while not self.leave:
            try:
                data, who = self.hear.recvfrom(2048)
            except OSError:
                return
            lines = data.decode('utf-8', 'replace').split('\r\n')
            if not lines[0].upper().startswith('M-SEARCH '):
                continue
            head = {k.strip().upper(): v.strip() for k, _, v in (ln.partition(':') for ln in lines[1:])}
            if head.get('MAN', '').strip('"') != 'ssdp:discover' or self.searches >= SEARCHES:
                continue
            try:
                wait = max(0.0, min(float(head.get('MX', '1')), 3.0))
            except ValueError:
                wait = 1.0
            self.searches += 1
            # Each at a moment of its own within the time the app gave, as UPnP asks of the many that answer.
            threading.Timer(random.uniform(0.0, wait * 0.5), self.answer, (head.get('ST', ''), who)).start()

    def answer(self, st, who):
        self.searches -= 1
        here = address_towards(who[0])
        if not here or self.leave or (self.bind and here != self.bind):
            return
        with self.lock:
            found = [(r, nt, usn) for r in self.renderers.values() for nt, usn in self.names(r)
                     if st in ('ssdp:all', nt)]
        for r, nt, usn in found:
            lines = ['HTTP/1.1 200 OK', 'CACHE-CONTROL: max-age=%d' % MAX_AGE_S, 'EXT:',
                     'LOCATION: http://%s:%d/%s/description.xml' % (here, self.port, r.uuid), 'SERVER: ' + SERVER,
                     'ST: ' + nt, 'USN: ' + usn]
            try:
                self.say.sendto('\r\n'.join(lines + ['', '']).encode(), who)
            except OSError:
                return

    # ---- tracks

    def fetch(self, track):
        """Bring a track here; runs in a thread of its own. The file is written with one beside it that says it
        is still arriving, so that ravenna-play and the sender can read it meanwhile and wait for what is not here
        yet (sender/src/arriving.h), if they are of a build that does. ask() says when it can be played, and
        arrived() is told."""
        path = side = out = None
        why, asked = '', False
        try:
            with self.lock:
                self.files += 1
                name = os.path.join(self.spool, '%d-%s' % (self.files, uuid.uuid4().hex[:8]))
            with opener().open(track.uri, timeout=FETCH_TIMEOUT_S) as r:
                length = r.headers.get('Content-Length', '')
                length = int(length) if length.isdigit() else None
                room = shutil.disk_usage(self.spool).free - RESERVE
                if length is not None and length > room:
                    raise ValueError('it is larger than what the disk of the player has free')
                limit = length if length is not None else min(room, CAP_UNKNOWN)
                head = b''
                while len(head) < 40 and not track.gone:
                    piece = r.read(40 - len(head))
                    if not piece:
                        break
                    head += piece
                ending = kind_of(head)
                if not ending:              # before any of it is kept: a radio station has no end
                    raise ValueError(NOT_SOUND)
                path, side = name + ending, name + ending + ARRIVING
                track.path, track.length = path, length     # named before it is there, or sweep() would take it away
                track.began = time.monotonic()
                if self.early:
                    with open(side + '.new', 'w', encoding='ascii') as f:
                        f.write('%d\n' % length if length is not None else '')
                    os.replace(side + '.new', side)
                out = open(path, 'wb', buffering=0)     # each piece is in the file as soon as it is written
                got = len(head)
                out.write(head)
                track.got = got
                if self.early:
                    asked = True
                    threading.Thread(target=self.ask, args=(track,), daemon=True).start()
                while not track.gone and track.state != 'failed':
                    piece = r.read1(CHUNK)              # what has come, not a whole CHUNK
                    if not piece:
                        break
                    got += len(piece)
                    if got > limit:
                        raise ValueError('it is longer than the media server said' if length is not None
                                         else 'the media server does not say how long it is, and it is too long')
                    at = 0
                    while at < len(piece):
                        at += out.write(piece[at:])
                    track.got = got
                    track.more.set()
            if track.gone:
                raise ValueError('not wanted any more')
            if length is not None and got < length and track.state != 'failed':
                raise ValueError('only %d of its %d bytes arrived' % (got, length))
        except urllib.error.HTTPError as e:
            why = 'the media server answered %d' % e.code
        except (OSError, ValueError, http.client.HTTPException) as e:
            why = getattr(e, 'strerror', None) or str(e) or 'it could not be fetched'
            if isinstance(getattr(e, 'reason', None), (OSError, str)):       # urllib's own
                why = getattr(e.reason, 'strerror', None) or str(e.reason)
        if out:
            out.close()
        if why:
            track.fail(why)
        elif track.state != 'failed':
            track.whole = True
        # Without the file beside it, what is there is all of it: who waits for more goes on, or ends.
        for gone in [side, side + '.new'] if side else []:
            try:
                os.remove(gone)
            except OSError:
                pass
        if track.state == 'failed' and path:
            track.path = None
            try:
                os.remove(path)
            except OSError:
                pass
        track.more.set()
        if track.state == 'failed':
            self.arrived(track)
        elif not asked:
            self.ask(track)             # only now that all of it is here: what plays it would not wait for more

    def ask(self, track):
        """What the file is, asked of ravenna-play while it still arrives: that waits for the bytes it needs,
        which are its start for most files. Then the track can be played, once enough of it is here for the
        rest to come before it is needed (Track.enough): a wait at the start, not a gap in the music. Runs in a
        thread of its own, and tells arrived()."""
        path = track.path
        while path:                     # it has none if nobody wants it any more
            all_there = track.whole
            info = self.info(path)
            if 'error' not in info or all_there or track.gone or track.state == 'failed':
                break
            # It may only have taken too long, as with a file that says what it is at its end: once more then.
            while not track.over():
                track.more.wait(0.25)
                track.more.clear()
        if path and track.state != 'failed' and not track.gone:
            if 'error' in info:
                track.fail(info['error'])
            else:
                track.info = info
                each_second = per_second(info, track.length)
                lead = track.got + LEAD_S * each_second
                while not track.over() and track.got < track.enough(lead, each_second):
                    track.more.wait(0.1)
                    track.more.clear()
                if track.whole:
                    for k, v in self.tags(path).items():
                        if k in ('title', 'artist', 'album'):
                            track.tags.setdefault(k, v)
                if track.state != 'failed' and not track.gone:
                    track.state = 'there'
        self.arrived(track)

    def take(self, uri, meta):
        """A Track for an address, on its way from now on."""
        if not fetchable(uri):
            raise Refused(716, 'only http and https addresses are fetched')
        if len(uri) > 4096 or len(meta) > BODY_MAX:
            raise Refused(402, 'too long')
        t = Track(uri, meta)
        threading.Thread(target=self.fetch, args=(t,), daemon=True).start()
        return t

    def arrived(self, track):
        """A track can be played from now on, which is before all of it is here, or it has failed, which may be
        after that."""
        with self.lock:
            r = next((r for r in self.renderers.values() if track in (r.now, r.then)), None)
            if not r or track.gone:
                self.forget(track)
            elif track.told == track.state:
                pass
            elif track.state == 'failed':
                track.told = track.state
                print('ravenna-player: UPnP: %s: %s' % (r.room, track.why), file=sys.stderr, flush=True)
                if track is r.now:
                    r.status, r.want = 'ERROR_OCCURRED', False      # if it plays, it plays as far as it came
                else:
                    if track.entry is not None:
                        self.player.remove(track.entry)
                    r.then = None
            elif track is r.now and r.want:
                track.told = track.state
                try:
                    self.begin(r)
                except Refused as e:
                    print('ravenna-player: UPnP: %s: %s' % (r.room, e.why), file=sys.stderr, flush=True)
                    r.status, r.want = 'ERROR_OCCURRED', False
            else:
                track.told = track.state
                if track is r.then:
                    self.follow(r)
        self.wake.set()

    @staticmethod
    def forget(track):
        track.gone = True
        track.more.set()
        if track.path:
            for gone in (track.path + ARRIVING, track.path):    # in this order: who reads it must not wait for more
                try:
                    os.remove(gone)
                except OSError:
                    pass
            track.path = None

    def drop(self, r, track):
        """A track that a renderer does not want any more: out of the queue, and its file away."""
        if not track:
            return
        if track.entry is not None:
            if self.ours(r, track):
                self.player.stop()
            self.player.remove(track.entry)
            track.entry = None
        self.forget(track)
        if r.now is track:
            r.now = None
        if r.then is track:
            r.then = None

    def ours(self, r, track=None):
        """Whether what the player has as its current track is this renderer's."""
        track = track or r.now
        return bool(track) and track.entry is not None and self.player.where()['current'] == track.entry

    def begin(self, r):
        """Play the renderer's track, which is here, in its room."""
        p, t = self.player, r.now
        with p.lock:
            if not p.device and p.card != r.room:
                p.stop()                 # or what plays would be heard in this room for a moment
                try:
                    p.choose(r.room)
                except ValueError:
                    raise Refused(501, 'the room %s is not there any more' % r.room)
            p.add([t.as_entry(r.room)], 'now')
            t.entry = p.ids
            if p.where()['current'] != t.entry:
                t.entry = None
                raise Refused(501, 'the player did not take it')
        r.want, r.status = False, 'OK'
        if r.then:
            r.then.entry = None
            self.follow(r)

    def follow(self, r):
        """Put the track after the playing one behind it in the queue, if both are ready for that."""
        t = r.then
        if not t or t.state != 'there' or t.entry is not None or not self.ours(r):
            return
        p = self.player
        with p.lock:
            if p.add([t.as_entry(r.room)], 'next'):
                t.entry = p.ids

    # ---- what an app asks of a room's AVTransport

    def set_uri(self, r, uri, meta):
        was = self.state(r) in ('PLAYING', 'TRANSITIONING')
        self.drop(r, r.then)
        self.drop(r, r.now)
        r.want, r.status = False, 'OK'
        if uri:
            r.now = self.take(uri, meta)
            r.want = was

    def set_next(self, r, uri, meta):
        self.drop(r, r.then)
        if uri:
            r.then = self.take(uri, meta)

    def play(self, r):
        t = r.now
        if not t:
            raise Refused(702, 'no track was named')
        if self.ours(r):
            self.player.start()          # goes on if it was paused
        elif t.state == 'there':
            self.begin(r)
        else:
            if t.state == 'failed':      # once more
                r.now = self.take(t.uri, t.meta)
                r.status = 'OK'
            r.want = True

    def pause(self, r):
        if self.ours(r):
            self.player.pause()
        elif r.want:
            r.want = False
        else:
            raise Refused(701, 'nothing of this app plays')

    def halt(self, r):
        r.want = False
        for t in (r.then, r.now):
            if t and t.entry is not None:
                if self.ours(r, t):
                    self.player.stop()
                self.player.remove(t.entry)
                t.entry = None

    def seek(self, r, unit, target):
        if unit == 'TRACK_NR':
            at = 0.0 if target.strip() == '1' else None
        elif unit in ('REL_TIME', 'ABS_TIME'):
            at = seconds_of(target)
        else:
            raise Refused(710, 'by time only')
        if at is None:
            raise Refused(711, 'no such place')
        if not self.ours(r):
            raise Refused(701, 'nothing of this app plays')
        self.player.seek(at)

    def skip(self, r, by):
        if not self.ours(r):
            raise Refused(701, 'nothing of this app plays')
        if by < 0:
            self.player.seek(0.0)
        elif r.then and r.then.entry is not None:
            self.player.skip(1)
        else:
            raise Refused(711, 'no track was named to follow')

    # ---- what a room's AVTransport says

    def state(self, r, at=None):
        at = at or self.player.where()
        if r.now and r.now.entry is not None and at['current'] == r.now.entry:
            return 'PLAYING' if at['state'] == 'playing' else 'PAUSED_PLAYBACK'
        if r.want:
            return 'TRANSITIONING'
        return 'STOPPED' if r.now else 'NO_MEDIA_PRESENT'

    def variables(self, r, at=None):
        at = at or self.player.where()
        state, t, n = self.state(r, at), r.now, r.then
        long = clock(t.seconds()) if t else '0:00:00'
        actions = {'PLAYING': 'Pause,Stop,Seek,Previous' + (',Next' if n and n.entry is not None else ''),
                   'PAUSED_PLAYBACK': 'Play,Stop,Seek', 'STOPPED': 'Play', 'TRANSITIONING': 'Stop',
                   'NO_MEDIA_PRESENT': ''}[state]
        failed = r.status != 'OK' or (state == 'PAUSED_PLAYBACK' and bool(at['error']))
        return {'TransportState': state, 'TransportStatus': 'ERROR_OCCURRED' if failed else 'OK',
                'CurrentTransportActions': actions, 'TransportPlaySpeed': '1', 'CurrentPlayMode': 'NORMAL',
                'NumberOfTracks': '1' if t else '0', 'CurrentTrack': '1' if t else '0',
                'CurrentTrackDuration': long, 'CurrentMediaDuration': long,
                'AVTransportURI': t.uri if t else '', 'AVTransportURIMetaData': t.meta if t else '',
                'CurrentTrackURI': t.uri if t else '', 'CurrentTrackMetaData': t.meta if t else '',
                'NextAVTransportURI': n.uri if n else '', 'NextAVTransportURIMetaData': n.meta if n else '',
                'PlaybackStorageMedium': 'NETWORK' if t else 'NONE', 'RecordStorageMedium': 'NOT_IMPLEMENTED',
                'RecordMediumWriteStatus': 'NOT_IMPLEMENTED', 'CurrentRecordQualityMode': 'NOT_IMPLEMENTED',
                'PossiblePlaybackStorageMedia': 'NETWORK', 'PossibleRecordStorageMedia': 'NOT_IMPLEMENTED',
                'PossibleRecordQualityModes': 'NOT_IMPLEMENTED'}

    def act(self, r, service, action, args):
        """One request of an app; what it is answered, as (name, value) in order."""
        if action not in ACTIONS[service]:
            raise Refused(401, 'no such action')
        with self.lock:
            if service == 'ConnectionManager':
                return self.connection(action, args)
            if args.get('InstanceID', '0').strip() != '0':
                raise Refused(718, 'there is one instance, 0')
            if service == 'RenderingControl':
                if action == 'SelectPreset' and args.get('PresetName') != 'FactoryDefaults':
                    raise Refused(701, 'no such preset')
                return [('CurrentPresetNameList', 'FactoryDefaults')] if action == 'ListPresets' else []
            try:
                if action == 'SetAVTransportURI':
                    self.set_uri(r, args.get('CurrentURI', '').strip(), args.get('CurrentURIMetaData', ''))
                elif action == 'SetNextAVTransportURI':
                    self.set_next(r, args.get('NextURI', '').strip(), args.get('NextURIMetaData', ''))
                elif action == 'Play':
                    self.play(r)
                elif action == 'Pause':
                    self.pause(r)
                elif action == 'Stop':
                    self.halt(r)
                elif action == 'Seek':
                    self.seek(r, args.get('Unit', ''), args.get('Target', ''))
                elif action in ('Next', 'Previous'):
                    self.skip(r, 1 if action == 'Next' else -1)
            finally:
                self.wake.set()
            at = self.player.where()
            v = self.variables(r, at)
            if action == 'GetPositionInfo':
                place = clock(at['position']) if self.ours(r) else '0:00:00'
                v.update({'RelativeTimePosition': place, 'AbsoluteTimePosition': place,
                          'RelativeCounterPosition': '2147483647', 'AbsoluteCounterPosition': '2147483647'})
            return [(a[0], v[a[1]]) for a in ACTIONS[service][action] if len(a) > 2]

    @staticmethod
    def connection(action, args):
        if action == 'GetProtocolInfo':
            return [('Source', ''), ('Sink', SINK)]
        if action == 'GetCurrentConnectionIDs':
            return [('ConnectionIDs', '0')]
        if args.get('ConnectionID', '').strip() != '0':
            raise Refused(706, 'there is one connection, 0')
        return [('RcsID', '0'), ('AVTransportID', '0'), ('ProtocolInfo', ''), ('PeerConnectionManager', ''),
                ('PeerConnectionID', '-1'), ('Direction', 'Input'), ('Status', 'OK')]

    # ---- following the player, and telling those who subscribed

    def watch(self):
        """Keeps what each renderer says in step with what the player does."""
        looked = swept = float('-inf')
        while not self.leave:
            self.wake.wait(WATCH_EVERY_S)
            self.wake.clear()
            now = time.monotonic()
            if now - looked >= LOOK_EVERY_S:
                looked = now
                self.look()
            with self.lock:
                if self.leave:
                    return
                at = self.player.where()
                ended, self.ends = at['ends'] != self.ends, at['ends']
                for r in self.renderers.values():
                    self.step(r, at, ended)
                    at = self.player.where()
                    said = self.variables(r, at)
                    new = {k: v for k, v in said.items() if r.told.get(k) != v}
                    r.told = said
                    if new:
                        self.tell(r, 'AVTransport', new)
                    r.playing = said['TransportState'] == 'PLAYING'
                if now - swept >= LOOK_EVERY_S:
                    swept = now
                    self.sweep()

    def step(self, r, at, ended):
        """What the player did since it was last asked, for one renderer."""
        for t in (r.now, r.then):
            if t and t.entry is not None and t.entry not in at['ids']:
                t.entry = None           # the page took it out of the queue, or put another queue in its place
        if r.then and r.then.entry is not None and at['current'] == r.then.entry:
            # The track that followed plays now, without a gap if it was of the same kind.
            old, r.now, r.then = r.now, r.then, None
            if old.entry is not None:
                self.player.remove(old.entry)
            self.forget(old)
        elif ended and r.playing and r.then and not self.ours(r):
            # Ours played to its end before the next one was here to follow it: that one now, late.
            old, r.now, r.then = r.now, r.then, None
            if old.entry is not None:
                self.player.remove(old.entry)
            self.forget(old)
            r.want = True
            if r.now.state == 'there':
                try:
                    self.begin(r)
                except Refused:
                    r.want = False
        self.follow(r)

    def sweep(self):
        """Away with the files that nothing names any more."""
        named = {t.path for r in self.renderers.values() for t in (r.now, r.then) if t and t.path}
        named |= set(self.player.where()['files'])
        try:
            for name in os.listdir(self.spool):
                path = os.path.join(self.spool, name)
                if path.partition(ARRIVING)[0] not in named:     # the file beside one that arrives goes with it
                    os.remove(path)
        except OSError:
            pass

    def tell(self, r, service, values):
        """Queue a message to everyone who subscribed to a service of a renderer."""
        now = time.monotonic()
        for sid in [s for s, sub in r.subs.items() if sub.until < now]:
            del r.subs[sid]
        for sub in r.subs.values():
            if sub.service == service:
                self.events.put((r, sub, self.message(service, values)))

    @staticmethod
    def message(service, values):
        if service in EVENT_NS:
            inner = ''.join('<%s val=%s/>' % (k, quoteattr(v)) for k, v in values.items())
            values = {'LastChange': '<Event xmlns="%s"><InstanceID val="0">%s</InstanceID></Event>'
                                    % (EVENT_NS[service], inner)}
        return ('<?xml version="1.0" encoding="utf-8"?>\n<e:propertyset xmlns:e="urn:schemas-upnp-org:event-1-0">%s'
                '</e:propertyset>' % ''.join('<e:property><%s>%s</%s></e:property>' % (k, escape(v), k)
                                             for k, v in values.items())).encode()

    def everything(self, r, service):
        """What one who subscribes is told first: all of it."""
        if service == 'AVTransport':
            return self.variables(r)
        if service == 'RenderingControl':
            return {'PresetNameList': 'FactoryDefaults'}
        return {'SourceProtocolInfo': '', 'SinkProtocolInfo': SINK, 'CurrentConnectionIDs': '0'}

    def subscribe(self, r, service, callback, sid, timeout):
        """A new subscription, or one that goes on. (SID, seconds), or None if there is no such one."""
        m = re.match(r'\s*Second-(\d+)\s*$', timeout or '', re.I)
        seconds = max(60, min(int(m.group(1)), SUBSCRIBED_S)) if m else SUBSCRIBED_S
        with self.lock:
            if sid:
                sub = r.subs.get(sid.strip())
                if not sub or sub.service != service:
                    return None
                sub.until = time.monotonic() + seconds
                return sub.sid, seconds
            # Where to: addresses in numbers only, so that nothing is looked up for a stranger.
            urls = []
            for u in re.findall(r'<\s*(http://[^>\s]+)\s*>', callback or ''):
                try:
                    ipaddress.ip_address(urllib.parse.urlsplit(u).hostname or '')
                    urls.append(u)
                except ValueError:
                    pass
            if not urls or len(r.subs) >= SUBSCRIBERS:
                return None
            sub = Subscription(service, urls, seconds)
            r.subs[sub.sid] = sub
            self.events.put((r, sub, self.message(service, self.everything(r, service))))
            return sub.sid, seconds

    def unsubscribe(self, r, sid):
        with self.lock:
            return r.subs.pop((sid or '').strip(), None) is not None

    def notify(self):
        """Sends the queued messages, one after the other, so that each subscriber gets its own in order."""
        alive = time.monotonic()
        while not self.leave:
            try:
                r, sub, body = self.events.get(timeout=5.0)
            except queue.Empty:
                r = None
            if r and sub.sid in r.subs:
                seq, sub.seq = sub.seq, sub.seq + 1 if sub.seq < 0xFFFFFFFF else 1
                if seq == 0:
                    # The first only once the app has had its answer, with the name of the subscription.
                    time.sleep(max(0.0, min(sub.made + 0.2 - time.monotonic(), 0.2)))
                if self.send(sub, seq, body):
                    sub.fails = 0
                else:
                    sub.fails += 1
                    if sub.fails >= 3:
                        with self.lock:
                            r.subs.pop(sub.sid, None)
            if time.monotonic() - alive >= ALIVE_EVERY_S:
                alive = time.monotonic()
                with self.lock:
                    for r in self.renderers.values():
                        self.announce(r, 'alive')

    @staticmethod
    def send(sub, seq, body):
        for url in sub.urls:
            u = urllib.parse.urlsplit(url)
            try:
                c = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=NOTIFY_TIMEOUT_S)
                try:
                    c.request('NOTIFY', (u.path or '/') + ('?' + u.query if u.query else ''), body,
                              {'Content-Type': 'text/xml; charset="utf-8"', 'NT': 'upnp:event',
                               'NTS': 'upnp:propchange', 'SID': sub.sid, 'SEQ': str(seq)})
                    c.getresponse().read()
                    return True
                finally:
                    c.close()
            except (OSError, ValueError, http.client.HTTPException):
                continue
        return False


# ---- The requests of apps -------------------------------------------------

class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = SERVER
    sys_version = ''
    timeout = 30                 # an app that says nothing more does not keep a thread for good

    def log_message(self, format, *args):
        pass

    def answer(self, code, body=b'', more=()):
        self.send_response(code)
        self.send_header('Content-Type', 'text/xml; charset="utf-8"')
        self.send_header('Content-Length', str(len(body)))
        for k, v in more:
            self.send_header(k, v)
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def where(self):
        """(renderer, what is asked of it, of which service), each None if the path names none."""
        parts = urllib.parse.urlsplit(self.path).path.strip('/').split('/')
        upnp = self.server.upnp
        with upnp.lock:
            r = upnp.renderers.get(parts[0]) if parts else None
        if not r or len(parts) not in (2, 3):
            return None, None, None
        return r, parts[1], parts[2] if len(parts) == 3 and parts[2] in SERVICES else None

    def do_GET(self):
        upnp = self.server.upnp
        name = urllib.parse.urlsplit(self.path).path.strip('/')
        if name.endswith('.xml') and name[:-4] in SERVICES:
            self.answer(200, scpd(name[:-4]))
            return
        r, what, _ = self.where()
        if r and what == 'description.xml':
            host = self.headers.get('Host', '').strip()
            host = host.rpartition(':')[0] if host.count(':') == 1 else host
            try:
                ipaddress.ip_address(host)
            except ValueError:
                host = ''
            self.answer(200, upnp.description(r, host))
        else:
            self.answer(404)

    do_HEAD = do_GET

    def do_POST(self):
        upnp = self.server.upnp
        r, what, service = self.where()
        try:
            length = int(self.headers.get('Content-Length', ''))
        except ValueError:
            self.answer(411)
            self.close_connection = True
            return
        if not 0 <= length <= BODY_MAX:
            self.answer(413)
            self.close_connection = True
            return
        body = self.rfile.read(length)
        if not r or what != 'control' or not service:
            self.answer(404)
            return
        # As apps send it. A web page from elsewhere, open in a browser of this network, cannot send this
        # type without asking first, and is not answered: so it cannot have music played.
        if self.headers.get_content_type() not in ('text/xml', 'application/xml'):
            self.answer(415)
            return
        action = self.headers.get('SOAPACTION', '').strip().strip('"').rpartition('#')[2]
        try:
            args = {}
            for e in parse(body).iter():
                if local(e.tag) == 'Body' and len(e):
                    action = action or local(e[0].tag)
                    args = {local(a.tag): a.text or '' for a in e[0]}
                    break
            said = upnp.act(r, service, action, args)
        except ValueError:
            self.fault(402, 'not understood')
            return
        except Refused as e:
            self.fault(e.code, e.why)
            return
        inner = ''.join('<%s>%s</%s>' % (k, escape(str(v)), k) for k, v in said)
        self.answer(200, ('<?xml version="1.0" encoding="utf-8"?>\n<s:Envelope xmlns:s="http://schemas.xmlsoap.org/'
                          'soap/envelope/" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
                          '<u:%sResponse xmlns:u="%s">%s</u:%sResponse></s:Body></s:Envelope>'
                          % (action, service_type(service), inner, action)).encode(), [('EXT', '')])

    def fault(self, code, why):
        self.answer(500, ('<?xml version="1.0" encoding="utf-8"?>\n<s:Envelope xmlns:s="http://schemas.xmlsoap.org/'
                          'soap/envelope/" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
                          '<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>'
                          '<UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>%d</errorCode>'
                          '<errorDescription>%s</errorDescription></UPnPError></detail></s:Fault></s:Body>'
                          '</s:Envelope>' % (code, escape(why))).encode(), [('EXT', '')])

    def do_SUBSCRIBE(self):
        r, what, service = self.where()
        if not r or what != 'event' or not service:
            self.answer(404)
            return
        h = self.headers
        if h.get('SID') and (h.get('NT') or h.get('CALLBACK')):
            self.answer(400)
            return
        if not h.get('SID') and h.get('NT', '').strip() != 'upnp:event':
            self.answer(412)
            return
        got = self.server.upnp.subscribe(r, service, h.get('CALLBACK'), h.get('SID'), h.get('TIMEOUT'))
        if not got:
            self.answer(412)
            return
        self.answer(200, b'', [('SID', got[0]), ('TIMEOUT', 'Second-%d' % got[1])])

    def do_UNSUBSCRIBE(self):
        r, what, service = self.where()
        if not r or what != 'event' or not service:
            self.answer(404)
        else:
            self.answer(200 if self.server.upnp.unsubscribe(r, self.headers.get('SID')) else 412)
