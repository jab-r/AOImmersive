#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""player_test.py: runs ravenna-player on a folder of files made here, and asks
it what the page asks. The sound goes into a file, not to a sound card, and
must be there bit for bit. Needs ravenna-play (make -C sender); the FLAC cases
need the flac program and are left out without it."""

import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.realpath(__file__))
fails = 0


def check(what, ok, more=''):
    global fails
    print('  %s: %s%s' % (what, 'ok' if ok else 'FAIL', ' (%s)' % more if more and not ok else ''))
    fails += not ok


def wav(path, channels, rate, seconds, seed, mask=0):
    r = random.Random(seed)
    data = r.randbytes(int(rate * seconds) * channels * 3)
    if mask:
        fmt = struct.pack('<HHIIHHHHIH', 0xFFFE, channels, rate, rate * channels * 3, channels * 3, 24, 22, 24, mask, 1) \
            + bytes.fromhex('000000001000800000AA00389B71')
    else:
        fmt = struct.pack('<HHIIHH', 1, channels, rate, rate * channels * 3, channels * 3, 24)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 20 + len(fmt) + len(data)) + b'WAVEfmt ' + struct.pack('<I', len(fmt)) + fmt
                + b'data' + struct.pack('<I', len(data)) + data)
    return data


def main():
    play = os.path.join(HERE, '../../sender/build/ravenna-play')
    if not os.access(play, os.X_OK):
        sys.exit('player-test: build ravenna-play first: make -C sender')
    tmp = tempfile.mkdtemp(prefix='player-test-')
    music = os.path.join(tmp, 'music')
    a, b = os.path.join(music, 'Artist', 'Album A'), os.path.join(music, 'Artist', 'Album B')
    os.makedirs(a)
    os.makedirs(b)
    one = wav(os.path.join(a, '01 One.wav'), 12, 48000, 1.5, 1, 0x2D63F)
    two = wav(os.path.join(a, '02. Two.wav'), 12, 48000, 1.0, 2, 0x2D63F)
    wav(os.path.join(a, '10 Ten.wav'), 12, 48000, 3.0, 3, 0x2D63F)
    wav(os.path.join(b, 'stereo.wav'), 2, 44100, 1.0, 4)
    with open(os.path.join(a, 'notes.txt'), 'w') as f:
        f.write('not music')
    with open(os.path.join(a, 'broken.flac'), 'w') as f:
        f.write('fLaC and then nothing of use')
    with open(os.path.join(a, 'Cover.jpg'), 'wb') as f:
        f.write(b'\xff\xd8 a picture')
    with open(os.path.join(tmp, 'secret.wav'), 'w') as f:
        f.write('outside')
    have_flac = shutil.which('flac') is not None
    if have_flac:
        wav(os.path.join(tmp, 't.wav'), 2, 48000, 0.5, 5)
        with open(os.path.join(tmp, 'p.png'), 'wb') as f:
            f.write(bytes.fromhex('89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000c4944415408d763f8'
                                  'cfc000000301010018dd8db00000000049454e44ae426082'))
        subprocess.run(['flac', '--silent', '-o', os.path.join(b, 'x.flac'), '-T', 'TITLE=Tagged Song',
                        '-T', 'ARTIST=Some Artist', '-T', 'ALBUM=The Album', '-T', 'TRACKNUMBER=7/9',
                        '--picture', os.path.join(tmp, 'p.png'), os.path.join(tmp, 't.wav')], check=True,
                       stderr=subprocess.DEVNULL)

    out = os.path.join(tmp, 'out.raw')
    env = dict(os.environ, RAVENNA_PLAY_PACE='1')
    server = subprocess.Popen([sys.executable, os.path.join(HERE, '../ravenna_player.py'), '--music', music,
                               '--device', 'file:FILE=%s,FORMAT=raw' % out, '--port', '0', '--bind', '127.0.0.1',
                               '--cache', os.path.join(tmp, 'cache', 'player.json'), '--play', play],
                              stdout=subprocess.PIPE, env=env)
    base = server.stdout.readline().decode().split()[1]

    def get(url, headers=None, raw=False):
        try:
            with urllib.request.urlopen(urllib.request.Request(base + url, headers=headers or {}), timeout=20) as r:
                body = r.read()
                return r.status, body if raw else json.loads(body)
        except urllib.error.HTTPError as e:
            return e.code, None

    def post(what, body=None, kind='application/json'):
        req = urllib.request.Request(base + '/api/' + what, data=json.dumps(body or {}).encode(),
                                     headers={'Content-Type': kind})
        try:
            with urllib.request.urlopen(req, timeout=20) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            return e.code, None

    def state():
        return get('/api/state')[1]

    def title(s):
        return next((t['title'] for t in s['queue'] if t['id'] == s['current']), None)

    def wait(what, limit=8.0):
        end = time.monotonic() + limit
        while time.monotonic() < end:
            s = state()
            if what(s):
                return s
            time.sleep(0.05)
        return state()

    try:
        print('the folders')
        code, page = get('/', raw=True)
        check('the page is served', code == 200 and b'<title>AOImmersive</title>' in page)
        code, top = get('/api/browse?path=')
        check('the music folder is listed', code == 200 and [f['name'] for f in top['folders']] == ['music'])
        code, d = get('/api/browse?path=0/Artist/Album%20A')
        names = [(t.get('n'), t['title']) for t in d['tracks']]
        check('tracks in order of their numbers', names[:3] == [(1, 'One'), (2, 'Two'), (10, 'Ten')], str(names))
        t = d['tracks'][0]
        check('what a file holds', (t['channels'], t['rate'], t['bits'], t['layout'], t['seconds'], t['album'])
              == (12, 48000, 24, '7.1.4', 1.5, 'Album A'), str(t))
        check('a file that cannot be played says why', 'error' in d['tracks'][3] and len(d['tracks']) == 4, str(d['tracks'][3:]))
        check('where it is', [u['name'] for u in d['up']] == ['music', 'Artist'] and d['name'] == 'Album A')
        code, pic = get('/api/cover?path=0/Artist/Album%20A', raw=True)
        check('the picture of a folder', code == 200 and pic == b'\xff\xd8 a picture')
        if have_flac:
            code, d = get('/api/browse?path=0/Artist/Album%20B')
            t = next(t for t in d['tracks'] if t['path'].endswith('x.flac'))
            check('the tags of a FLAC file', (t['title'], t['artist'], t['album'], t['n'], t['layout'])
                  == ('Tagged Song', 'Some Artist', 'The Album', 7, 'stereo'), str(t))
            code, pic = get('/api/cover?path=0/Artist/Album%20B', raw=True)
            check('the picture in a FLAC file', code == 200 and pic[:4] == b'\x89PNG')
        for bad in ('0/../secret.wav', '0/Artist/../../secret.wav', '1', '0/nothing', '/etc', '-1'):
            check('refused: ' + bad, get('/api/browse?path=' + bad)[0] == 404)
        check('no picture outside the music', get('/api/cover?path=0/..', raw=True)[0] == 404)
        wait(lambda s: not get('/api/find?q=x')[1]['looking'])
        code, found = get('/api/find?q=album%20two')
        check('finding a track', [t['title'] for t in found['tracks']] == ['Two'], str(found))
        code, found = get('/api/find?q=album')
        check('finding folders', [f['name'] for f in found['folders']] == ['Album A', 'Album B'] and not found['tracks'])

        print('who may ask')
        check('a request that is not JSON is refused', post('clear', kind='text/plain')[0] == 415)
        check('a name from elsewhere is refused', get('/api/state', {'Host': 'music.example.com'})[0] == 403)
        check('a local name is taken', get('/api/state', {'Host': 'player.local:8090'})[0] == 200)
        check('nothing outside the music is queued',
              post('add', {'paths': ['0/../secret.wav'], 'how': 'now'})[0] == 404 and state()['queue'] == [])
        check('nonsense is refused', post('seek', {'seconds': 'soon'})[0] == 400 and post('remove')[0] == 400)

        print('playing')
        code, s = post('add', {'paths': ['0/Artist/Album A'], 'how': 'now'})
        check('an album is queued and plays', s['state'] == 'playing' and [t['title'] for t in s['queue']] == ['One', 'Two', 'Ten']
              and title(s) == 'One', str(s))
        check('the files\' own names stay here', all('file' not in t for t in s['queue']))
        s = wait(lambda s: title(s) == 'Two')
        check('the next track follows', title(s) == 'Two' and s['state'] == 'playing')
        s = wait(lambda s: title(s) == 'Ten' and s['position'] > 0.5)
        check('the place moves on', title(s) == 'Ten' and 0.5 < s['position'] < 2.0, str(s['position']))
        post('pause')
        s = state()
        at = s['position']
        time.sleep(0.4)
        check('pause holds the place', s['state'] == 'paused' and state()['position'] == at and at > 0.5)
        post('play')
        s = wait(lambda s: s['position'] > at + 0.2)
        check('and it goes on from there', s['state'] == 'playing' and at + 0.2 < s['position'] < at + 1.5, str(s['position']))
        post('seek', {'seconds': 0.2})
        s = state()
        check('seek', s['state'] == 'playing' and s['position'] < 0.8 and title(s) == 'Ten', str(s['position']))
        post('previous')
        check('previous, early in a track', title(state()) == 'Two')
        post('next')
        check('next', title(state()) == 'Ten')
        post('seek', {'seconds': 2.6})
        s = wait(lambda s: s['state'] == 'stopped')
        check('it stops at the end of the queue', s['state'] == 'stopped' and s['current'] is None and s['error'] == '')

        print('bit for bit')
        post('clear')
        post('add', {'paths': ['0/Artist/Album A/01 One.wav'], 'how': 'now'})
        post('add', {'paths': ['0/Artist/Album A/10 Ten.wav'], 'how': 'end'})
        code, s = post('add', {'paths': ['0/Artist/Album A/02. Two.wav'], 'how': 'next'})
        check('"play next" goes after the playing track', [t['title'] for t in s['queue']] == ['One', 'Two', 'Ten'])
        post('remove', {'id': s['queue'][2]['id']})
        s = wait(lambda s: s['state'] == 'stopped')
        with open(out, 'rb') as f:
            got = f.read()
        # The file is little-endian, like the device; so are the WAV files.
        check('two tracks arrive whole and without a gap', got == one + two, '%d of %d bytes' % (len(got), len(one + two)))

        print('the queue')
        code, s = post('add', {'paths': ['0/Artist/Album A'], 'how': 'now', 'start': '0/Artist/Album A/02. Two.wav'})
        check('playing from a track within an album', title(s) == 'Two' and len(s['queue']) == 3)
        ids = [t['id'] for t in s['queue']]
        code, s = post('move', {'id': ids[2], 'to': 0})
        check('moving a track keeps what plays', [t['title'] for t in s['queue']] == ['Ten', 'One', 'Two'] and title(s) == 'Two')
        code, s = post('remove', {'id': ids[1]})
        check('removing the playing track, the last, stops', s['state'] == 'stopped' and len(s['queue']) == 2, str(s))
        code, s = post('play', {'id': ids[2]})
        check('playing a track of the queue', title(s) == 'Ten' and s['state'] == 'playing')
        code, s = post('remove', {'id': ids[2]})
        check('removing the playing track plays the next', title(s) == 'One' and s['state'] == 'playing', str(s))
        post('add', {'paths': ['0/Artist/Album B/stereo.wav'], 'how': 'next'})
        post('seek', {'seconds': 1.2})
        s = wait(lambda s: title(s) == 'stereo')
        check('a track of another kind follows', title(s) == 'stereo' and s['state'] == 'playing', str(s))
        code, s = post('stop')
        check('stop', s['state'] == 'stopped' and s['current'] is None and len(s['queue']) == 2)
        os.remove(os.path.join(a, '01 One.wav'))
        post('play')
        s = wait(lambda s: s['error'] != '')
        check('a file that has gone is reported', 'No such file' in s['error'] and s['state'] != 'playing', str(s))
        code, s = post('clear')
        check('clear', s['queue'] == [] and s['state'] == 'stopped' and s['error'] == '')
    finally:
        server.terminate()
        server.wait(5)
    with open(os.path.join(tmp, 'cache', 'player.json')) as f:
        check('what the files hold is kept for the next start', len(json.load(f)['files']) >= 5)
    shutil.rmtree(tmp)
    print('player-test: %s' % ('FAIL' if fails else 'ALL PASS'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
