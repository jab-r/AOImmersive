#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""upnp_test.py: runs ravenna-player with --upnp on, and is the app and the
media server that play to it. The sound goes into a file, not to a sound
card, and must be there bit for bit. Nothing leaves the machine: the test
has ports of its own, and what is said to everyone is said with TTL 0.
Needs ravenna-play (make -C sender); the FLAC case needs the flac program
and is left out without it.

find(), services(), call() and metadata() are an app's side of it, and can
be imported by another test that plays to a renderer."""

import json
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape

HERE = os.path.dirname(os.path.realpath(__file__))
GROUP = '239.255.255.250'
AVT = 'AVTransport'
RENDERER = 'urn:schemas-upnp-org:device:MediaRenderer:1'
XML = 'text/xml; charset="utf-8"'
fails = 0


def check(what, ok, more=''):
    global fails
    print('  %s: %s%s' % (what, 'ok' if ok else 'FAIL', ' (%s)' % more if more and not ok else ''))
    fails += not ok


def wav(path, channels, rate, seconds, seed):
    data = random.Random(seed).randbytes(int(rate * seconds) * channels * 3)
    fmt = struct.pack('<HHIIHH', 1, channels, rate, rate * channels * 3, channels * 3, 24)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 20 + len(fmt) + len(data)) + b'WAVEfmt ' + struct.pack('<I', len(fmt)) + fmt
                + b'data' + struct.pack('<I', len(data)) + data)
    return data


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def local(tag):
    return tag.rpartition('}')[2]


# ---- An app's side ----------------------------------------------------------

def find(port, what=RENDERER, to='127.0.0.1', tries=3, patience=3.0):
    """Search for `what` as an app does, at the port where the renderers hear searches; the lines of the
    first answer by name, in capitals, or {} if nobody answers."""
    ask = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ask.settimeout(patience)
    try:
        for _ in range(tries):
            ask.sendto(('M-SEARCH * HTTP/1.1\r\nHOST: %s:%d\r\nMAN: "ssdp:discover"\r\nMX: 1\r\nST: %s\r\n\r\n'
                        % (GROUP, port, what)).encode(), (to, port))
            try:
                answer = ask.recv(2048).decode()
            except socket.timeout:
                continue
            return {k.strip().upper(): v.strip() for k, _, v in (ln.partition(':') for ln in answer.split('\r\n')[1:])}
        return {}
    finally:
        ask.close()


def services(location):
    """A renderer's description, read from the LOCATION that a search gave: what it says of itself by name,
    and for each service where it is asked ('control'), where it is subscribed to ('events') and where its
    actions are listed ('scpd')."""
    with urllib.request.urlopen(location, timeout=20) as r:
        root = ET.fromstring(r.read())
    origin = '/'.join(location.split('/')[:3])
    found = {}
    for s in root.iter():
        if local(s.tag) == 'service':
            of = {local(e.tag): e.text for e in s}
            found[of['serviceId'].rpartition(':')[2]] = {'control': origin + of['controlURL'],
                                                         'events': origin + of['eventSubURL'],
                                                         'scpd': origin + of['SCPDURL']}
    return {local(e.tag): e.text for e in root.iter() if e.text}, found


def call(url, service, action, raw=None, kind=XML, **args):
    """One action of a service, asked at its control address: (answers by name, None), or (None, the UPnP
    error's number). `raw` is a body to send in place of the usual one."""
    body = raw or ('<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                   '<u:%s xmlns:u="urn:schemas-upnp-org:service:%s:1">%s</u:%s></s:Body></s:Envelope>'
                   % (action, service, ''.join('<%s>%s</%s>' % (k, escape(str(v)), k) for k, v in args.items()),
                      action)).encode()
    req = urllib.request.Request(url, data=body, headers={
        'Content-Type': kind, 'SOAPACTION': '"urn:schemas-upnp-org:service:%s:1#%s"' % (service, action)})
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            answer = next(e for e in ET.fromstring(r.read()).iter() if local(e.tag) == action + 'Response')
            return {local(a.tag): a.text or '' for a in answer}, None
    except urllib.error.HTTPError as e:
        code = re.search(br'<errorCode>(\d+)</errorCode>', e.read())
        return None, int(code.group(1)) if code else e.code


def metadata(title, url, cover=''):
    """What an app says of a track at `url`, as DIDL-Lite; `cover` is the address of its picture."""
    return ('<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org/dc/elements/'
            '1.1/" xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/"><item id="1" parentID="0" restricted="1">'
            '<dc:title>%s</dc:title><upnp:artist>Someone</upnp:artist><upnp:album>An album</upnp:album>%s'
            '<res protocolInfo="http-get:*:audio/wav:*">%s</res></item></DIDL-Lite>'
            % (escape(title), '<upnp:albumArtURI>%s</upnp:albumArtURI>' % escape(cover) if cover else '', escape(url)))


class Media(BaseHTTPRequestHandler):
    """The media server: the files of a folder, some that go wrong on the way, and some that are sent no
    faster than they play: `pace` of the server is their bytes a second, and `sent` what was sent to its end."""
    protocol_version = 'HTTP/1.0'
    kinds = {'.wav': 'audio/wav', '.flac': 'audio/flac', '.m4a': 'audio/mp4', '.dsf': 'audio/x-dsf',
             '.mp3': 'audio/mpeg', '.png': 'image/png'}

    def log_message(self, format, *args):
        pass

    def do_GET(self):
        how, _, name = self.path.strip('/').partition('/')
        path = os.path.join(self.server.folder, os.path.basename(name))
        self.server.asked.append(self.path)
        try:
            with open(path, 'rb') as f:
                body = f.read()
        except OSError:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header('Content-Type', self.kinds.get(os.path.splitext(path)[1], 'application/octet-stream'))
        if how != 'nolength':
            self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            if how == 'short':
                self.wfile.write(body[:len(body) // 2])
            elif how == 'stall':
                self.wfile.write(body[:100])
                self.wfile.flush()
                time.sleep(4.0)
            elif how in ('slow', 'slowstall'):
                step = max(1, int(getattr(self.server, 'pace', 264600)) // 20)
                end = len(body) if how == 'slow' else len(body) // 2
                begun = time.monotonic()
                for at in range(0, end, step):
                    self.wfile.write(body[at:min(at + step, end)])
                    self.wfile.flush()
                    time.sleep(max(0.0, begun + (at // step + 1) * 0.05 - time.monotonic()))
                if how == 'slowstall':
                    time.sleep(4.0)
            else:
                if how == 'late':
                    time.sleep(1.2)
                self.wfile.write(body)
            if hasattr(self.server, 'sent'):
                self.server.sent.append(self.path)
        except OSError:
            pass


class Sink(BaseHTTPRequestHandler):
    """Where the renderer sends its events."""

    def log_message(self, format, *args):
        pass

    def do_NOTIFY(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        said = {}
        for prop in ET.fromstring(body).iter():
            if local(prop.tag) == 'LastChange':
                for v in ET.fromstring(prop.text).iter():
                    if v.get('val') is not None and local(v.tag) != 'InstanceID':
                        said[local(v.tag)] = v.get('val')
            elif local(prop.tag) in ('SinkProtocolInfo', 'CurrentConnectionIDs'):
                said[local(prop.tag)] = prop.text or ''
        self.server.heard.append((self.headers.get('SID'), int(self.headers.get('SEQ', '-1')), said))
        self.send_response(200)
        self.send_header('Content-Length', '0')
        self.end_headers()


def serve(handler, **more):
    s = ThreadingHTTPServer(('127.0.0.1', 0), handler)
    s.daemon_threads = True
    for k, v in more.items():
        setattr(s, k, v)
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return s


def main():
    play = os.path.join(HERE, '../../sender/build/ravenna-play')
    if not os.access(play, os.X_OK):
        sys.exit('upnp-test: build ravenna-play first: make -C sender')
    tmp = tempfile.mkdtemp(prefix='upnp-test-')
    files, music, out = os.path.join(tmp, 'server'), os.path.join(tmp, 'music'), os.path.join(tmp, 'out.raw')
    os.makedirs(files)
    os.makedirs(os.path.join(music, 'Album'))
    one = wav(os.path.join(files, 'one.wav'), 2, 44100, 1.5, 1)
    two = wav(os.path.join(files, 'two.wav'), 2, 44100, 1.0, 2)
    wav(os.path.join(files, 'long.wav'), 2, 48000, 6.0, 3)
    wav(os.path.join(music, 'Album', '01 Own.wav'), 2, 48000, 3.0, 4)
    shutil.copy(os.path.join(HERE, '../../sender/test/alac-2ch-24bit.m4a'), os.path.join(files, 'lossless.m4a'))
    blocks = 2822400 // 8 // 4096 + 1
    with open(os.path.join(files, 'one.dsf'), 'wb') as f:      # a second of stereo DSD64 silence
        f.write(struct.pack('<4sQQQ', b'DSD ', 28, 92 + blocks * 2 * 4096, 0))
        f.write(struct.pack('<4sQIIIIIIQII', b'fmt ', 52, 1, 0, 2, 2, 2822400, 1, 2822400, 4096, 0))
        f.write(struct.pack('<4sQ', b'data', 12 + blocks * 2 * 4096) + b'\x69' * (blocks * 2 * 4096))
    with open(os.path.join(files, 'radio.mp3'), 'wb') as f:
        f.write(b'\xff\xfb\x90\x64' * 4096)
    png = bytes.fromhex('89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000c4944415408d763f8'
                        'cfc000000301010018dd8db00000000049454e44ae426082')
    with open(os.path.join(files, 'cover.png'), 'wb') as f:
        f.write(png)
    kinds = ['one.wav', 'lossless.m4a', 'one.dsf']
    if shutil.which('flac'):
        subprocess.run(['flac', '--silent', '-o', os.path.join(files, 'one.flac'), os.path.join(files, 'two.wav')],
                       check=True, stderr=subprocess.DEVNULL)
        kinds.append('one.flac')

    media = serve(Media, folder=files, asked=[], sent=[], pace=264600)
    sink = serve(Sink, heard=[])
    there = 'http://127.0.0.1:%d' % media.server_address[1]
    ssdp = free_port(socket.SOCK_DGRAM)
    env = dict(os.environ, RAVENNA_PLAY_PACE='1', RAVENNA_DISCOVER_PORT=str(free_port(socket.SOCK_DGRAM)),
               RAVENNA_SSDP_PORT=str(ssdp), RAVENNA_SSDP_TTL='0', RAVENNA_UPNP_TIMEOUT='1.5', RAVENNA_UPNP_LEAD='0.5')
    device = 'file:FILE=%s,FORMAT=raw' % out

    def straight(name):
        """What ravenna-play makes of a file by itself: what must come of it by way of an app too."""
        to = os.path.join(tmp, 'straight.raw')
        subprocess.run([play, '--device', 'file:FILE=%s,FORMAT=raw' % to, os.path.join(files, name)], env=env,
                       check=True, stdout=subprocess.DEVNULL, timeout=60)
        with open(to, 'rb') as f:
            return f.read()

    # Those who say that they are there, to everyone: heard at the group's own address, so that what is
    # asked of the player alone does not come here instead.
    said = []
    try:
        ear = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ear.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, 'SO_REUSEPORT'):
            ear.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        ear.bind((GROUP, ssdp))
        ear.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP) + socket.inet_aton('0.0.0.0'))

        def hear():
            while True:
                try:
                    said.append(ear.recv(2048).decode('utf-8', 'replace'))
                except OSError:
                    return
        threading.Thread(target=hear, daemon=True).start()
    except OSError:
        ear = None

    server = subprocess.Popen([sys.executable, os.path.join(HERE, '../ravenna_player.py'), '--music', music,
                               '--device', device, '--port', '0', '--bind', '127.0.0.1',
                               '--cache', os.path.join(tmp, 'cache', 'player.json'), '--play', play,
                               '--upnp', 'on', '--upnp-port', '0'], stdout=subprocess.PIPE, env=env)
    page = server.stdout.readline().decode().split()[1]
    started = server.stdout.readline().decode()
    spool = os.path.join(tmp, 'cache', 'upnp')
    control = {}          # service -> where it is asked
    events = {}

    def soap(service, action, raw=None, kind=XML, **args):
        return call(control[service], service, action, raw, kind, **args)

    def avt(action, **args):
        return soap(AVT, action, InstanceID=0, **args)

    def transport():
        got = avt('GetTransportInfo')[0]
        return got['CurrentTransportState'], got['CurrentTransportStatus']

    def wait(what, limit=10.0):
        end = time.monotonic() + limit
        while time.monotonic() < end:
            if what():
                return True
            time.sleep(0.05)
        return bool(what())

    def state():
        with urllib.request.urlopen(page + '/api/state', timeout=20) as r:
            return json.loads(r.read())

    def post(what, body):
        req = urllib.request.Request(page + '/api/' + what, data=json.dumps(body).encode(),
                                     headers={'Content-Type': 'application/json'})
        with urllib.request.urlopen(req, timeout=20) as r:
            return json.loads(r.read())

    def heard(name, value, since=0):
        return any(s.get(name) == value for _, _, s in sink.heard[since:])

    def captured():
        with open(out, 'rb') as f:
            return f.read()

    def didl(title, url, cover=True):
        return metadata(title, url, there + '/f/cover.png' if cover else '')

    def request(method, url, headers):
        req = urllib.request.Request(url, method=method, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=20) as r:
                return r.status, r.headers
        except urllib.error.HTTPError as e:
            return e.code, e.headers

    try:
        print('being found')
        check('the player says that apps can play to it', 'UPnP' in started, started.strip())
        ask = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ask.settimeout(3.0)
        search = ('M-SEARCH * HTTP/1.1\r\nHOST: %s:%d\r\nMAN: "ssdp:discover"\r\nMX: 1\r\nST: %%s\r\n\r\n' % (GROUP, ssdp))
        wait(lambda: os.path.isdir(spool))
        found = find(ssdp)      # the rooms are looked for when it starts: a moment
        base = found.get('LOCATION', '').rpartition('/')[0]
        check('a search for renderers is answered', found.get('ST') == RENDERER
              and found.get('USN', '').startswith('uuid:') and base.startswith('http://127.0.0.1:'), str(found))
        ask.sendto((search % 'urn:schemas-upnp-org:device:MediaServer:1').encode(), ('127.0.0.1', ssdp))
        try:
            ask.recv(2048)
            check('a search for something else is not', False)
        except socket.timeout:
            check('a search for something else is not', True)
        ask.settimeout(3.0)
        ask.sendto((search % 'ssdp:all').encode(), ('127.0.0.1', ssdp))
        all_of_it = set()
        try:
            for _ in range(6):
                all_of_it.add(re.search(r'\r\nST: (\S+)', ask.recv(2048).decode()).group(1))
        except socket.timeout:
            pass
        check('a search for everything gets all six names', len(all_of_it) == 6, str(sorted(all_of_it)))
        if ear and wait(lambda: any('ssdp:alive' in s for s in said), 3.0):
            alive = [s for s in said if 'ssdp:alive' in s]
            check('it says to everyone that it is there', any('NT: upnp:rootdevice' in s and 'LOCATION: http://' in s
                                                             and 'max-age=' in s for s in alive), str(alive[:1]))
        else:
            print('  it says to everyone that it is there: left out, this machine has no network to say it on')
            ear = None
        named, of = services(found['LOCATION'])
        check('its description names the room', named.get('friendlyName', '').startswith('ravenna (AOImmersive on ')
              and named.get('deviceType') == RENDERER
              and 'uuid:' + base.rpartition('/')[2] == named.get('UDN'), str(named))
        for name, at in of.items():
            control[name], events[name] = at['control'], at['events']
            with urllib.request.urlopen(at['scpd'], timeout=20) as r:
                control[name + ' actions'] = [e.text for a in ET.fromstring(r.read()).iter() if local(a.tag) == 'action'
                                              for e in a if local(e.tag) == 'name']
        check('with its three services', sorted(events) == ['AVTransport', 'ConnectionManager', 'RenderingControl'])
        check('which say what can be asked', 'SetNextAVTransportURI' in control.get('AVTransport actions', [])
              and 'GetProtocolInfo' in control.get('ConnectionManager actions', []))
        check('and no volume, which the bit for bit path has none of',
              control.get('RenderingControl actions') == ['ListPresets', 'SelectPreset'])
        got, _ = soap('ConnectionManager', 'GetProtocolInfo')
        check('it takes FLAC, WAV and DSD files', all('http-get:*:%s:*' % m in got['Sink'].split(',')
                                                     for m in ('audio/flac', 'audio/wav', 'audio/x-dsf')) and not got['Source'])
        check('nothing is there to play at first', transport() == ('NO_MEDIA_PRESENT', 'OK'))

        print('events')
        back = 'http://127.0.0.1:%d/events' % sink.server_address[1]
        code, h = request('SUBSCRIBE', events[AVT], {'CALLBACK': '<%s>' % back, 'NT': 'upnp:event',
                                                    'TIMEOUT': 'Second-300'})
        sid = h.get('SID', '')
        check('an app subscribes', code == 200 and sid.startswith('uuid:') and h.get('TIMEOUT') == 'Second-300', str(code))
        wait(lambda: sink.heard)
        check('and is told how things are, first', sink.heard and sink.heard[0][:2] == (sid, 0)
              and sink.heard[0][2].get('TransportState') == 'NO_MEDIA_PRESENT', str(sink.heard[:1]))
        check('a subscription goes on when asked', request('SUBSCRIBE', events[AVT], {'SID': sid})[0] == 200)
        check('one that names a machine by a name is refused',
              request('SUBSCRIBE', events[AVT], {'CALLBACK': '<http://localhost:1/x>', 'NT': 'upnp:event'})[0] == 412)

        print('a track, bit for bit')
        mark = len(sink.heard)
        got, err = avt('SetAVTransportURI', CurrentURI=there + '/f/one.wav',
                       CurrentURIMetaData=didl('First & foremost', there + '/f/one.wav'))
        check('an address is taken', err is None)
        check('playing is taken', avt('Play', Speed=1)[1] is None)
        check('it plays', wait(lambda: transport()[0] == 'PLAYING'), str(transport()))
        s = state()
        mine = next((t for t in s.get('queue', []) if t['id'] == s['current']), {})
        check('the page shows it, as the app named it', mine.get('title') == 'First & foremost' and mine.get('artist') == 'Someone'
              and mine.get('upnp') == 'ravenna' and mine.get('rate') == 44100 and mine.get('art') is True, str(mine))
        check('without where it came from or where it is kept', 'file' not in mine and 'art_from' not in mine)
        with urllib.request.urlopen(page + '/api/art?id=%d' % mine.get('id', 0), timeout=20) as r:
            check('and its cover, handed on from the media server', r.read() == png and r.headers.get_content_type() == 'image/png')
        got, _ = avt('GetPositionInfo')
        check('the app is told the track and its length', got['TrackURI'] == there + '/f/one.wav'
              and got['TrackDuration'] == '0:00:01' and 'First &amp; foremost' in got['TrackMetaData'], str(got))
        check('it stops at the end', wait(lambda: transport()[0] == 'STOPPED'), str(transport()))
        check('the sound is that of the file, bit for bit', captured() == one, '%d of %d bytes' % (len(captured()), len(one)))
        check('events said that it played and that it stopped', heard('TransportState', 'PLAYING', mark)
              and sink.heard[-1][2].get('TransportState') == 'STOPPED', str(sink.heard[mark:]))
        seqs = [n for s_, n, _ in sink.heard if s_ == sid]
        check('each event with the number after the last', seqs == list(range(len(seqs))), str(seqs))
        check('playing it again does not fetch it again', avt('Play', Speed=1)[1] is None
              and wait(lambda: transport()[0] == 'PLAYING') and media.asked.count('/f/one.wav') == 1, str(media.asked))
        avt('Stop')

        print('two tracks without a gap')
        mark = len(sink.heard)
        avt('SetAVTransportURI', CurrentURI=there + '/f/one.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        got, err = avt('SetNextAVTransportURI', NextURI=there + '/f/two.wav', NextURIMetaData=didl('Second', there + '/f/two.wav'))
        check('the address of what follows is taken', err is None)
        check('and said when asked', avt('GetMediaInfo')[0]['NextURI'] == there + '/f/two.wav')
        check('the second track plays', wait(lambda: avt('GetPositionInfo')[0]['TrackURI'] == there + '/f/two.wav'))
        check('and nothing is named to follow it', avt('GetMediaInfo')[0]['NextURI'] == '')
        wait(lambda: transport()[0] == 'STOPPED')
        check('both arrive whole and without a gap', captured() == one + two, '%d of %d bytes' % (len(captured()), len(one + two)))
        check('an event said the change of track', heard('CurrentTrackURI', there + '/f/two.wav', mark)
              and heard('NextAVTransportURI', there + '/f/two.wav', mark), str(sink.heard[mark:]))
        check('the page has one track left, the second', [t['title'] for t in state()['queue']] == ['Second'], str(state().get('queue')))

        avt('SetAVTransportURI', CurrentURI=there + '/f/one.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        time.sleep(0.7)
        avt('SetNextAVTransportURI', NextURI=there + '/late/two.wav', NextURIMetaData='')
        check('a track that is not here in time to follow is played when it is', wait(lambda: state()['state'] == 'stopped')
              and wait(lambda: avt('GetPositionInfo')[0]['TrackURI'] == there + '/late/two.wav' and transport()[0] == 'PLAYING')
              and wait(lambda: transport()[0] == 'STOPPED') and captured() == two, '%d bytes' % len(captured()))
        avt('SetAVTransportURI', CurrentURI=there + '/f/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        avt('SetAVTransportURI', CurrentURI=there + '/f/two.wav', CurrentURIMetaData='')
        check('another address while one plays is played in its place', wait(lambda: transport()[0] == 'PLAYING'
              and avt('GetPositionInfo')[0]['TrackURI'] == there + '/f/two.wav') and wait(lambda: transport()[0] == 'STOPPED')
              and captured() == two, '%d bytes' % len(captured()))

        print('every kind of file')
        for name in kinds:
            want = straight(name)
            avt('SetAVTransportURI', CurrentURI='%s/f/%s' % (there, name), CurrentURIMetaData='')
            avt('Play', Speed=1)
            wait(lambda: transport()[0] == 'PLAYING')
            wait(lambda: transport()[0] == 'STOPPED')
            check('%s as from the disk' % name, len(want) > 0 and captured() == want, '%d of %d bytes' % (len(captured()), len(want)))
        avt('SetAVTransportURI', CurrentURI=there + '/nolength/one.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        wait(lambda: transport()[0] == 'STOPPED')
        check('a file whose length the server does not say', captured() == one)

        print('a track that still arrives')
        # The media server sends these no faster than they play, or twice as fast: a twentieth of a second at a time.
        def arriving():
            return [n for n in os.listdir(spool) if '.arriving' in n]

        want = straight('long.wav')
        media.pace = 2 * 48000 * 2 * 3
        avt('SetAVTransportURI', CurrentURI=there + '/slow/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        check('it plays before all of it is here', wait(lambda: transport()[0] == 'PLAYING', 5.0)
              and '/slow/long.wav' not in media.sent and len(arriving()) == 1, '%s %s %s' % (transport(), media.sent, arriving()))
        check('and its length is known by then', avt('GetPositionInfo')[0]['TrackDuration'] == '0:00:06')
        wait(lambda: transport()[0] == 'STOPPED', 12.0)
        check('and whole at the end, bit for bit', captured() == want, '%d of %d bytes' % (len(captured()), len(want)))
        check('nothing says any more that it arrives', arriving() == [], str(arriving()))
        for name, pace in (('one.wav', 44100 * 2 * 3), ('one.dsf', 2822400 // 8 * 2)) + (
                (('one.flac', os.path.getsize(os.path.join(files, 'one.flac'))),) if 'one.flac' in kinds else ()):
            want = straight(name)
            media.pace, mark = pace, len(media.sent)
            avt('SetAVTransportURI', CurrentURI='%s/slow/%s' % (there, name), CurrentURIMetaData='')
            avt('Play', Speed=1)
            early = wait(lambda: transport()[0] == 'PLAYING', 5.0) and len(media.sent) == mark
            wait(lambda: transport()[0] == 'STOPPED', 8.0)
            check('%s that comes no faster than it plays: played meanwhile, and whole' % name, early and captured() == want,
                  '%s, %d of %d bytes' % (early, len(captured()), len(want)))
        media.pace, here = 44100 * 2 * 3 // 2, 0
        avt('SetAVTransportURI', CurrentURI=there + '/slow/one.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        if wait(lambda: transport()[0] == 'PLAYING', 6.0):
            here = max([os.path.getsize(os.path.join(spool, n)) for n in os.listdir(spool) if n.endswith('.wav')] or [0])
        wait(lambda: transport()[0] == 'STOPPED', 8.0)
        size = os.path.getsize(os.path.join(files, 'one.wav'))
        check('one that comes half as fast as it plays is begun when half of it is here, so that it does not run dry',
              0.4 * size <= here < size and captured() == one, '%d of %d bytes were here, %d of %d played'
              % (here, size, len(captured()), len(one)))
        media.pace, mark = 44100 * 2 * 3, len(media.sent)
        avt('SetAVTransportURI', CurrentURI=there + '/f/one.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        avt('SetNextAVTransportURI', NextURI=there + '/slow/two.wav', NextURIMetaData='')
        wait(lambda: avt('GetPositionInfo')[0]['TrackURI'] == there + '/slow/two.wav', 8.0)
        wait(lambda: transport()[0] == 'STOPPED', 8.0)
        check('a track that follows, still on its way when the first ends', captured() == one + two,
              '%d of %d bytes' % (len(captured()), len(one + two)))
        want = straight('long.wav')
        media.pace = 48000 * 2 * 3
        avt('SetAVTransportURI', CurrentURI=there + '/slow/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING', 5.0)
        time.sleep(0.5)
        begun = time.monotonic()
        avt('Stop')
        check('stopping one that still arrives stops at once', wait(lambda: state()['state'] == 'stopped', 3.0)
              and time.monotonic() - begun < 1.5 and 0 < len(captured()) < len(want) and want.startswith(captured()),
              '%.1f s, %d bytes' % (time.monotonic() - begun, len(captured())))
        media.pace = 2 * 48000 * 2 * 3
        avt('SetAVTransportURI', CurrentURI=there + '/slowstall/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        began = wait(lambda: transport()[0] == 'PLAYING', 5.0)
        check('one whose media server stops sending is played as far as it came, and the app is told',
              began and wait(lambda: transport()[1] == 'ERROR_OCCURRED', 6.0)
              and wait(lambda: state()['state'] != 'playing', 6.0)
              and 0 < len(captured()) < len(want) and want.startswith(captured()), '%s %s, %d bytes' % (began, transport(), len(captured())))
        avt('SetAVTransportURI', CurrentURI=there + '/f/two.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        wait(lambda: transport()[0] == 'STOPPED')
        check('and the next track plays as ever', captured() == two and wait(lambda: arriving() == [], 3.0), str(arriving()))

        print('pause, seek and stop')
        avt('SetAVTransportURI', CurrentURI=there + '/f/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        check('pause', avt('Pause')[1] is None and transport()[0] == 'PAUSED_PLAYBACK')
        at = avt('GetPositionInfo')[0]['RelTime']
        time.sleep(0.6)
        check('the place stays while it is paused', avt('GetPositionInfo')[0]['RelTime'] == at)
        check('the app is told what it can do then', avt('GetCurrentTransportActions')[0]['Actions'] == 'Play,Stop,Seek')
        check('and goes on', avt('Play', Speed=1)[1] is None and transport()[0] == 'PLAYING')
        check('seek', avt('Seek', Unit='REL_TIME', Target='0:00:04')[1] is None
              and avt('GetPositionInfo')[0]['RelTime'] in ('0:00:04', '0:00:05'), avt('GetPositionInfo')[0]['RelTime'])
        check('a place that is none is refused', avt('Seek', Unit='REL_TIME', Target='soon')[1] == 711)
        check('stop', avt('Stop')[1] is None and transport()[0] == 'STOPPED' and state()['state'] == 'stopped')
        check('nothing to pause then', avt('Pause')[1] == 701)

        print('what is refused')
        mark = len(media.asked)
        check('an address that is not of the web', avt('SetAVTransportURI', CurrentURI='file:///etc/passwd', CurrentURIMetaData='')[1] == 716)
        check('an action that there is none of', avt('Record')[1] == 401)
        check('another instance', soap(AVT, 'Play', InstanceID=5, Speed=1)[1] == 718)
        check('a request that declares entities', soap(AVT, 'Play', raw=b'<?xml version="1.0"?><!DOCTYPE a [<!ENTITY x "y">]>'
              b'<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:Play xmlns:u="urn:schemas-upnp-org:'
              b'service:AVTransport:1"><InstanceID>&x;</InstanceID></u:Play></s:Body></s:Envelope>')[1] == 402)
        check('a request as a web page from elsewhere could send it', soap(AVT, 'Stop', kind='text/plain', InstanceID=0)[1] == 415)
        check('a request that is too long', soap(AVT, 'Play', raw=b' ' * (300 << 10))[1] == 413)
        for what, path, why in (('an MP3', '/f/radio.mp3', 'not a WAV'), ('a file that is not there', '/f/none.wav', '404'),
                                ('a file that arrives only in part', '/short/one.wav', 'bytes arrived'),
                                ('a server that stops sending', '/stall/one.wav', 'timed out')):
            open(out, 'wb').close()
            avt('SetAVTransportURI', CurrentURI=there + path, CurrentURIMetaData='')
            avt('Play', Speed=1)
            ok = wait(lambda: transport() == ('STOPPED', 'ERROR_OCCURRED'), 8.0)
            check('%s is not played' % what, ok and captured() == b'' and state()['state'] == 'stopped', str(transport()))
        check('none of it was asked for twice', len(media.asked) - mark == 4, str(media.asked[mark:]))

        print('the page and an app')
        avt('SetAVTransportURI', CurrentURI=there + '/f/long.wav', CurrentURIMetaData='')
        avt('Play', Speed=1)
        wait(lambda: transport()[0] == 'PLAYING')
        mark = len(sink.heard)
        s = post('add', {'paths': ['0/Album/01 Own.wav'], 'how': 'now'})
        check('the page plays something of its own', s['state'] == 'playing' and [t['title'] for t in s['queue']] == ['Own'])
        check('and the app is told that its track stopped', wait(lambda: heard('TransportState', 'STOPPED', mark))
              and transport()[0] == 'STOPPED', str(sink.heard[mark:]))
        check('stop from the app leaves the page\'s track playing', avt('Stop')[1] is None and state()['state'] == 'playing')
        check('play from the app takes its place', avt('Play', Speed=1)[1] is None and wait(lambda: transport()[0] == 'PLAYING')
              and [t.get('upnp') for t in state()['queue']] == ['ravenna'], str(state().get('queue')))
        avt('Stop')
        avt('SetAVTransportURI', CurrentURI='', CurrentURIMetaData='')
        check('no address: nothing there to play', transport()[0] == 'NO_MEDIA_PRESENT')
        time.sleep(0.1)
        wait(lambda: os.listdir(spool) == [], 8.0)
        check('no file of a track is left behind', os.listdir(spool) == [], str(os.listdir(spool)))

        print('the end of a subscription')
        check('it ends when asked', request('UNSUBSCRIBE', events[AVT], {'SID': sid})[0] == 200)
        check('and is then not known', request('UNSUBSCRIBE', events[AVT], {'SID': sid})[0] == 412
              and request('SUBSCRIBE', events[AVT], {'SID': sid})[0] == 412)
    finally:
        server.terminate()
        server.wait(5)
    if ear:
        check('it says to everyone that it goes', wait(lambda: any('ssdp:byebye' in s for s in said), 3.0))
        ear.close()
    check('its files are gone with it', not os.path.exists(spool))

    print('rooms that come and go')
    os.environ.update(RAVENNA_SSDP_PORT=str(free_port(socket.SOCK_DGRAM)), RAVENNA_SSDP_TTL='0')
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.path.join(HERE, '..'))
    import upnp_renderer

    class Nothing:
        """A player that plays nothing."""
        device, card, watchers, lock = None, 'desk', [], threading.RLock()

        def where(self):
            return {'state': 'stopped', 'position': 0.0, 'error': '', 'ends': 0, 'current': None, 'ids': [], 'files': []}

    def knows(path):
        """As a ravenna-play that reads files while they arrive answers what a renderer asks at its start."""
        return {'seconds': 1.0}

    rooms = ['desk', 'office']
    kept = os.path.join(tmp, 'kept')
    u = upnp_renderer.Upnp(Nothing(), lambda: list(rooms), knows, lambda p: {}, kept, 0)
    check('it starts', u.start() == '')
    wait(lambda: len(u.renderers) == 2)
    first = {r.room: r.uuid for r in u.renderers.values()}
    check('a renderer for each room', sorted(first) == ['desk', 'office'] and len(set(first.values())) == 2, str(first))
    rooms.remove('office')
    rooms.append('atmos')
    u.look()
    check('they follow the rooms', sorted(r.room for r in u.renderers.values()) == ['atmos', 'desk'])
    u.stop()
    u = upnp_renderer.Upnp(Nothing(), lambda: ['office', 'desk'], lambda p: {}, lambda p: {}, kept, 0)
    u.start()
    wait(lambda: len(u.renderers) == 2)
    check('a room is the same renderer after a start, and one that comes back too',
          {r.room: r.uuid for r in u.renderers.values()} == first)
    # This one's ravenna-play says nothing of the file it is asked about, as one from before files that arrive.
    media.pace = 44100 * 2 * 3
    t, seen, end = u.take(there + '/slow/one.wav', ''), set(), time.monotonic() + 6.0
    while t.state == 'arriving' and time.monotonic() < end:
        seen.update(os.listdir(os.path.join(kept, 'upnp')))
        time.sleep(0.02)
    check('with a ravenna-play that does not wait for a track, each is handed on when all of it is here',
          u.early is False and t.state == 'there' and t.whole and any(n.endswith('.wav') for n in seen)
          and not any('.arriving' in n for n in seen), '%s %s %s' % (u.early, t.state, sorted(seen)))
    u.stop()
    mine = upnp_renderer.addresses()
    if mine:
        u = upnp_renderer.Upnp(Nothing(), lambda: ['desk'], knows, lambda p: {}, kept, 0, None, mine[0])
        u.start()
        wait(lambda: len(u.renderers) == 1)
        ask = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ask.settimeout(1.5)
        search = ('M-SEARCH * HTTP/1.1\r\nMAN: "ssdp:discover"\r\nMX: 0\r\nST: upnp:rootdevice\r\n\r\n').encode()
        answers = []
        for to in (mine[0], '127.0.0.1'):
            ask.sendto(search, (to, upnp_renderer.SSDP_PORT))
            try:
                answers.append(ask.recv(2048).decode())
            except socket.timeout:
                answers.append('')
        check('kept to one address of the machine, it answers there and nowhere else',
              u.http.server_address[0] == mine[0] and ('LOCATION: http://%s:' % mine[0]) in answers[0] and answers[1] == '',
              str(answers))
        u.stop()
    else:
        print('  kept to one address of the machine: left out, this machine has no network')
    # What the page's own address makes of it. Neither of these is started: 0.0.0.0 would answer on the network.
    u = upnp_renderer.Upnp(Nothing(), lambda: ['desk'], lambda p: {}, lambda p: {}, kept, 0, 8090, '0.0.0.0')
    check('0.0.0.0 is every address of the machine, not one of them', u.bind == '' and u.page == 8090,
          str((u.bind, u.page)))
    u = upnp_renderer.Upnp(Nothing(), lambda: ['desk'], lambda p: {}, lambda p: {}, kept, 0, 8090, '127.0.0.1')
    check('a page for this machine alone: apps are answered everywhere, and not told of the page',
          u.bind == '' and u.page is None, str((u.bind, u.page)))

    shutil.rmtree(tmp)
    print('upnp-test: %s' % ('FAIL' if fails else 'ALL PASS'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
