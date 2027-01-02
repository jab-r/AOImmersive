#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""control_test.py: runs ravenna-control with stand-ins for ravenna-tx,
ravenna-play and sound-devices, and asks it what its two pages ask. Nothing is
sent and no device is made or changed. The cases that run senders need this
Mac to be on a network, and are left out without one.

With --upnp on it is also the app and the media server, with what
player/test/upnp_test.py has for that, on ports of its own. Its searches go to
this Mac itself, or to the group with a TTL of 0, which stays on the Mac."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'player', 'test'))
import upnp_test as U      # noqa: E402  an app's side of UPnP, and a media server

fails = 0

TX = r'''#!/bin/sh
if [ "$1" = --help ]; then
    if [ -e "$(dirname "$0")/no-renderer" ]; then echo "Built in: room correction yes, headphones no"
    else echo "Built in: room correction no, headphones yes"; fi
    exit 0
fi
echo "$@" > "$(dirname "$0")/tx.args"
echo "AOImmersive 01 L     239.69.100.10:5004"
echo "AOImmersive desk 02 R 239.69.100.11:5004 and 239.69.101.11:5004  file channel 2"
echo "ravenna-tx: waiting for PTP"
case "$*" in *"--card broken"*) echo "ravenna-tx: no PTP today" >&2; exit 1 ;; esac
echo "ravenna-tx: input: a program plays, whatever plays into Loop 16ch: 48000 Hz, 2 of its 16 channels (L R)"
echo "ravenna-tx: still waiting: PTP found, not steady yet"
sleep 0.3
echo "ravenna-tx: PTP locked, this machine's clock -20.00 ppm against it; sending"
case "$*" in *"--card broken"*|*"--card porch"*) ;; *) echo "ravenna-tx: something plays to the room" ;; esac
echo "ravenna-tx: packets=7951 late=2 worst=0.11 ms restarts=0 underruns=1 send_errors=0 ptp err=+16.1 us rate=-19.91 ppm"
case "$*" in *"--card porch"*) echo "ravenna-tx: no program has played for 30 s: sending nothing until one does" ;; esac
trap 'echo "ravenna-tx: done: packets=8000 late=2 restarts=0 underruns=1 send_errors=0"; exit 0' TERM
while :; do sleep 0.1; done
'''

PLAY = r'''#!/bin/sh
if [ "$1" = --info ]; then
    shift
    for f in "$@"; do echo "2 48000 24 96000 3"; done
    exit 0
fi
echo "$@" > "$(dirname "$0")/play.args"
echo next
read -r name
echo "$name" > "$(dirname "$0")/play.file"
echo "file 0 2 48000 24 96000"
echo "at 0 0.50"
trap 'exit 0' TERM
while :; do sleep 0.1; done
'''

DEVICES = r'''#!/bin/sh
here=$(dirname "$0")
if [ "${1:-}" = rooms ]; then
    [ ! -e "$here/no-driver" ] || { echo "sound-devices: the virtual audio device is not installed" >&2; exit 1; }
    [ $# -lt 2 ] || printf '%s\n' "$2" > "$here/rooms"
    cat "$here/rooms" 2>/dev/null || echo
    exit 0
fi
if [ $# -gt 0 ]; then
    case "$2" in nv) echo "sound-devices: \"$2\" has no volume to set" >&2; exit 1 ;; esac
    echo "$@" >> "$here/devices.args"
    exit 0
fi
echo '['
for r in $(tr ';' ' ' < "$here/rooms" 2>/dev/null); do
    echo " {\"name\":\"${r%%=*}\",\"uid\":\"AOImmersive:${r%%=*}\",\"inputs\":2,\"outputs\":2,\"rate\":48000,\"output\":false,\"clock\":true,\"room\":true,\"volume\":null},"
done
cat <<'END'
 {"name":"A \"DAC\"","uid":"dac","inputs":0,"outputs":2,"rate":48000,"output":true,"clock":false,"room":false,"volume":0.500},
 {"name":"No Volume","uid":"nv","inputs":0,"outputs":2,"rate":48000,"output":false,"clock":false,"room":false,"volume":null},
 {"name":"Microphone","uid":"mic","inputs":1,"outputs":0,"rate":48000,"output":false,"clock":false,"room":false,"volume":null}
]
END
'''


def check(what, ok, more=''):
    global fails
    print('  %s: %s%s' % (what, 'ok' if ok else 'FAIL', ' (%s)' % more if more and not ok else ''))
    fails += not ok


def search(port, address, tries=3, patience=3.0):
    """Search for the renderers as an app does, at the group, from this address of the Mac and with a TTL of 0,
    which keeps the search on the Mac: the lines of the first answer by name, in capitals, or {} if there is none."""
    ask = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ask.settimeout(patience)
    try:
        ask.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 0)
        ask.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(address))
        for _ in range(tries):
            ask.sendto(('M-SEARCH * HTTP/1.1\r\nHOST: %s:%d\r\nMAN: "ssdp:discover"\r\nMX: 1\r\nST: %s\r\n\r\n'
                        % (U.GROUP, port, U.RENDERER)).encode(), (U.GROUP, port))
            try:
                answer = ask.recv(2048).decode()
            except socket.timeout:
                continue
            return {k.strip().upper(): v.strip() for k, _, v in (ln.partition(':') for ln in answer.split('\r\n')[1:])}
        return {}
    except OSError:
        return {}
    finally:
        ask.close()


def main():
    tmp = os.path.realpath(tempfile.mkdtemp())
    for name, text in (('tx', TX), ('devices', DEVICES), ('play', PLAY)):
        with open(os.path.join(tmp, name), 'w') as f:
            f.write(text)
        os.chmod(os.path.join(tmp, name), 0o755)
    os.makedirs(os.path.join(tmp, 'music', 'An Album'))
    with open(os.path.join(tmp, 'music', 'An Album', '01 A Song.wav'), 'wb') as f:
        f.write(b'RIFF')
    open(os.path.join(tmp, 'driver'), 'w').close()
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    env = dict(os.environ, RAVENNA_DISCOVER_PORT='5199', RAVENNA_ROOM_HELPER=os.path.join(tmp, 'driver'))

    def start(more=(), errors=None):
        p = subprocess.Popen([sys.executable, os.path.join(HERE, '../ravenna_control.py'), '--port', str(port),
                              '--tx', os.path.join(tmp, 'tx'), '--devices', os.path.join(tmp, 'devices'),
                              '--play', os.path.join(tmp, 'play'),
                              '--settings', os.path.join(tmp, 'kept'), '--tx-option=--ttl', '--tx-option=1'] + list(more),
                             stdout=subprocess.PIPE, stderr=errors, text=True, env=env)
        p.stdout.readline()
        return p

    proc = start()
    base = 'http://127.0.0.1:%d' % port

    def ask(path, body=None, headers=None, raw=None):
        h = {'Content-Type': 'application/json'} if body is not None else {}
        h.update(headers or {})
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        try:
            with urllib.request.urlopen(urllib.request.Request(base + path, data=data, headers=h), timeout=10) as r:
                return r.status, json.loads(r.read()) if path.startswith('/api') else r.read()
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def until(what, seconds=5.0, path='/api/mac/state'):
        end = time.time() + seconds
        while time.time() < end:
            s = ask(path)[1]
            if what(s):
                return s
            time.sleep(0.05)
        return ask(path)[1]

    def room(s, name):
        return next((r for r in s['rooms'] if r['name'] == name), None)

    def announce(card, speakers, receiving=False, groups='', sender=''):
        said = {'name': 'pi', 'dac': 'DAC', 'card': card, 'speakers': speakers, 'groups': groups, 'sender': sender, 'clock': 'sender',
                'receiving': receiving, 'rate': 48000, 'missing_ms': 0, 'up_s': 5}
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as u:
            u.sendto(b'aoimmersive-endpoint-1 ' + json.dumps(said).encode(), ('127.0.0.1', 5199))

    kept = os.path.join(tmp, 'kept')
    try:
        code, page = ask('/')
        check('the player\'s page, with the way to this Mac\'s and the choice of what a room sends',
              code == 200 and b'href="/mac"' in page and b'/api/mac/source' in page and b'</body>' in page)
        code, page = ask('/mac')
        check('this Mac\'s page', code == 200 and b'This Mac' in page)
        code, s = ask('/api/mac/state')
        check('at first: the driver is there, no rooms, no network chosen',
              code == 200 and s['installed'] and s['rooms'] == [] and s['settings'] == {'iface': '', 'domain': 0})
        check('the devices, with a name that has quotes', [d['name'] for d in s['devices']] == ['A "DAC"', 'No Volume', 'Microphone'])
        check('the player has no room to play to yet', ask('/api/state')[1]['cards'] == [])

        album = os.path.join(tmp, 'music')
        check('no folder of music is taken for granted', s['music'] == [] and ask('/api/browse?path=')[1]['folders'] == [])
        check('a folder is added', ask('/api/mac/music/add', {'folder': album})[1].get('music') == [{'folder': album, 'there': True}]
              and [f['name'] for f in ask('/api/browse?path=')[1]['folders']] == ['music'])
        check('not twice, and not what is no folder', ask('/api/mac/music/add', {'folder': album})[0] == 409
              and ask('/api/mac/music/add', {'folder': os.path.join(tmp, 'tx')})[0] == 409)
        check('and taken away', ask('/api/mac/music/remove', {'folder': album})[1].get('music') == []
              and ask('/api/browse?path=')[1]['folders'] == [] and ask('/api/mac/music/remove', {'folder': album})[0] == 409)
        ask('/api/mac/music/add', {'folder': album})
        check('it is kept', json.load(open(os.path.join(tmp, 'kept', 'control.json')))['music'] == [album])
        # A share that goes away and comes back.
        os.rename(album, album + ' away')
        b = until(lambda b: not b['folders'], 10, '/api/browse?path=')
        check('a folder that is no longer there is not shown, and stays chosen',
              b['folders'] == [] and ask('/api/mac/state')[1]['music'] == [{'folder': album, 'there': False}])
        os.rename(album + ' away', album)
        b = until(lambda b: b['folders'], 10, '/api/browse?path=')
        check('and is shown again by itself when it is back', b['folders'] == [{'name': 'music', 'path': '0'}])

        check('a page of another site is refused', ask('/api/mac/state', headers={'Host': 'example.com'})[0] == 403)
        check('a form is refused', ask('/api/mac/network', raw=b'a=1', headers={'Content-Type': 'application/x-www-form-urlencoded'})[0] == 415)
        check('no such request', ask('/api/mac/nothing', {})[0] == 404)

        check('no room that no receiver asks for', ask('/api/room', {'name': 'den', 'layout': 'stereo'})[0] == 404
              and not os.path.exists(os.path.join(tmp, 'rooms')))
        announce('den', 'L,R,C')
        s = until(lambda s: room(s, 'den'), path='/api/rooms')
        r = room(s, 'den') or {}
        check('a room that a receiver asks for is offered, with a layout that fits its speakers',
              s.get('can_make') and r.get('wanted') and r.get('can_be_made') and r.get('suggested') == '5.1'
              and r['endpoints'][0]['speakers'] == ['L', 'R', 'C'])
        w = ask('/api/mac/state')[1]
        check('and on this Mac\'s page', w['wanted'] == [{'name': 'den', 'suggested': '5.1', 'can_be_made': True, 'receivers': ['pi']}]
              and w['layouts'][0] == 'stereo', str(w['wanted']))
        code, _ = ask('/api/room', {'name': 'den', 'layout': '5.1'})
        s = until(lambda s: room(s, 'den') and not room(s, 'den').get('wanted'), path='/api/rooms')
        r = room(s, 'den') or {}
        check('made: it is this Mac\'s, with the receiver in it and the speakers nobody plays',
              code == 200 and open(os.path.join(tmp, 'rooms')).read() == 'den=5.1\n' and r.get('layout') == '5.1'
              and len(r['endpoints']) == 1 and r['missing'] == ['LFE', 'Lss', 'Rss'], str(r))
        check('made twice', ask('/api/room', {'name': 'den', 'layout': 'stereo'})[0] in (404, 409))
        s = until(lambda s: room(s, 'den'))
        check('without a network no sender runs', room(s, 'den')['said']['state'] == 'stopped' and not os.path.exists(os.path.join(tmp, 'tx.args')))
        s = until(lambda s: s['cards'], path='/api/state')
        check('the player can play to it', [c['name'] for c in s['cards']] == ['den'] and ask('/api/card', {'name': 'den'})[0] == 200)

        check('headroom, by the player: 0 dB', ask('/api/level', {'db': 0})[0] == 200 and open(os.path.join(kept, 'level-den')).read() == '0\n')

        code, _ = ask('/api/mac/volume', {'name': 'A "DAC"', 'value': 0.25})
        check('volume of a device', code == 200 and 'volume dac 0.250' in open(os.path.join(tmp, 'devices.args')).read())
        check('volume: out of range, no such device, none to set',
              ask('/api/mac/volume', {'name': 'A "DAC"', 'value': 1.5})[0] == 409 and ask('/api/mac/volume', {'name': 'Nothing', 'value': 0.5})[0] == 409
              and ask('/api/mac/volume', {'name': 'No Volume', 'value': 0.5})[1].get('error', '').endswith('has no volume to set'))
        code, _ = ask('/api/mac/output', {'name': 'den'})
        check('the Mac plays to a room', code == 200 and 'output AOImmersive:den' in open(os.path.join(tmp, 'devices.args')).read())

        s = ask('/api/mac/state')[1]
        check('network: no such interface, a domain too high', ask('/api/mac/network', {'iface': 'zz9', 'domain': 0})[0] == 409
              and (not s['interfaces'] or ask('/api/mac/network', {'iface': s['interfaces'][0]['name'], 'domain': 128})[0] == 409))
        if not s['interfaces']:
            print('  the senders: left out, this Mac is on no network')
        else:
            iface, address = s['interfaces'][0]['name'], s['interfaces'][0]['address']
            code, _ = ask('/api/mac/network', {'iface': iface, 'domain': 5})
            s = until(lambda s: room(s, 'den')['said']['state'] == 'sending' and 'stats' in room(s, 'den')['said'], 10)
            said = room(s, 'den')['said']
            args = open(os.path.join(tmp, 'tx.args')).read().split()
            sock = os.path.join(kept, 'play-den.sock')
            check('with a network the room\'s sender runs, and says that something plays', code == 200 and said['state'] == 'sending'
                  and said.get('idle') is False)
            check('with addresses of its own, and a place to be handed files', ' '.join(args) == '--iface %s --layout 5.1 --group 239.69.101.10 '
                  '--domain 5 --level-file %s --input AOImmersive:den --play-socket %s --unicast-port 5104 --card den --ttl 1'
                  % (iface, os.path.join(kept, 'level-den'), sock), ' '.join(args))
            check('what it said: streams, input, figures', [x['speaker'] for x in said['streams']] == ['L', 'R']
                  and said['input'].startswith('whatever plays into Loop 16ch') and said['stats']['late'] == 2
                  and said['stats']['underruns'] == 1 and 'waiting' not in said)

            b = ask('/api/browse?path=0/An%20Album')[1]
            check('the library', [t['title'] for t in b.get('tracks', [])] == ['A Song'] or len(b.get('tracks', [])) == 1, str(b)[:200])
            code, s = ask('/api/add', {'paths': [b['tracks'][0]['path']], 'how': 'now'})
            s = until(lambda s: s['position'] >= 0.5, path='/api/state')
            check('a file is played to the room through its sender', code == 200 and s['state'] == 'playing'
                  and open(os.path.join(tmp, 'play.args')).read().split()[:2] == ['--device', sock]
                  and open(os.path.join(tmp, 'play.file')).read().strip().endswith('01 A Song.wav'))
            s = until(lambda s: os.path.exists(sock + '.files'), path='/api/mac/source')
            check('a room\'s source is the library unless another is chosen, and its sender is told',
                  s == {'card': 'den', 'source': 'library'} and os.path.exists(sock + '.files')
                  and room(ask('/api/mac/state')[1], 'den')['source'] == 'library')
            code, s = ask('/api/mac/source', {'source': 'mac'})
            check('this Mac\'s sound instead: the music is paused, and the Mac plays to the room',
                  code == 200 and s['source'] == 'mac' and not os.path.exists(sock + '.files')
                  and ask('/api/state')[1]['state'] == 'paused'
                  and open(os.path.join(tmp, 'devices.args')).read().strip().endswith('output AOImmersive:den'))
            time.sleep(1.5)
            check('and it stays so while nothing is played from the page', ask('/api/mac/source')[1]['source'] == 'mac')
            ask('/api/play', {})
            s = until(lambda s: s['source'] == 'library', path='/api/mac/source')
            check('music played from the page makes the library the room\'s source again', s['source'] == 'library' and os.path.exists(sock + '.files'))
            code, s = ask('/api/mac/source', {'name': 'den', 'source': 'mac'})
            check('the source of a room by its name, from this Mac\'s page', code == 200 and room(s, 'den')['source'] == 'mac'
                  and ask('/api/mac/source', {'name': 'nowhere', 'source': 'mac'})[0] == 409)
            check('the music of the page again, and what is neither', ask('/api/mac/source', {'source': 'library'})[1].get('source') == 'library'
                  and ask('/api/mac/source', {'source': 'both'})[0] == 409)
            ask('/api/play', {})
            check('a room that the player plays to is not removed', ask('/api/mac/room/remove', {'name': 'den'})[0] == 409)
            ask('/api/stop', {})

            announce('den', 'L,R', True, '239.69.1.10,239.69.1.11')
            s = until(lambda s: room(s, 'den')['endpoints'] and room(s, 'den')['endpoints'][0]['receiving'], path='/api/rooms')
            e = room(s, 'den')['endpoints']
            check('a receiver that is with another sender of the room is in the room all the same',
                  len(e) == 1 and e[0]['elsewhere'] and s['others'] == [], str(e))
            announce('den', 'L,R', False, '', '192.0.2.7:5105')
            s = until(lambda s: not room(s, 'den')['endpoints'][0]['receiving'], path='/api/rooms')
            check('and one that asks it there', room(s, 'den')['endpoints'][0]['elsewhere'])
            announce('den', 'L,R', False, '', '%s:5104' % address)
            s = until(lambda s: not room(s, 'den')['endpoints'][0]['elsewhere'], path='/api/rooms')
            check('one that asks this Mac for it is with this Mac', not room(s, 'den')['endpoints'][0]['elsewhere'])
            announce('porch', 'L,R', True, '239.69.7.10,239.69.7.11')
            s = until(lambda s: room(s, 'porch'), path='/api/rooms')
            check('a room that another sender has can be made here too', (room(s, 'porch') or {}).get('wanted')
                  and ask('/api/room', {'name': 'porch', 'layout': 'stereo'})[0] == 200)
            s = until(lambda s: (room(s, 'porch') or {}).get('said', {}).get('state') == 'quiet', 10)
            check('a sender that sends nothing until something plays is said to be idle',
                  room(s, 'porch')['said']['state'] == 'quiet' and room(s, 'porch')['said'].get('idle') is True)

            # A stereo room for headphones (docs/headphones.md): its sender gets a room file that says so.
            s = ask('/api/mac/state')[1]
            check('a stereo room folds albums of more speakers down unless it is told otherwise, and the page can offer headphones',
                  s.get('renders') is True and s.get('filters') == ['direct', 'ambient', 'reverberant']
                  and room(s, 'porch')['headphones'] == '' and '--room' not in open(os.path.join(tmp, 'tx.args')).read().split())
            code, s = ask('/api/mac/headphones', {'name': 'porch', 'filters': 'ambient'})
            conf = os.path.join(kept, 'headphones-ambient.conf')

            def porch_args():
                a = open(os.path.join(tmp, 'tx.args')).read().split()
                return a if '--card porch' in ' '.join(a) else []
            until(lambda s: '--room' in porch_args(), 10)
            a = porch_args()
            check('for headphones: the room says so, and its sender is started anew with a room file',
                  code == 200 and room(s, 'porch')['headphones'] == 'ambient' and a[a.index('--room') + 1:][:1] == [conf]
                  and a[a.index('--layout') + 1] == 'stereo' and a[-2:] == ['--ttl', '1'], ' '.join(a))
            check('which asks for those filters in a stereo room', os.path.exists(conf)
                  and [ln for ln in open(conf).read().split('\n') if ln and not ln.startswith('#')] == ['layout: stereo', 'binaural: ambient'])
            check('it is kept', json.load(open(os.path.join(kept, 'control.json'))).get('headphones') == {'porch': 'ambient'})
            code, s = ask('/api/mac/headphones', {'name': 'porch', 'filters': 'direct'})
            until(lambda s: os.path.join(kept, 'headphones-direct.conf') in porch_args(), 10)
            check('other filters are another room file', code == 200 and room(s, 'porch')['headphones'] == 'direct'
                  and os.path.join(kept, 'headphones-direct.conf') in porch_args(), ' '.join(porch_args()))
            check('headphones are a stereo room, with filters that there are, in a room that there is',
                  ask('/api/mac/headphones', {'name': 'den', 'filters': 'ambient'})[0] == 409
                  and ask('/api/mac/headphones', {'name': 'porch', 'filters': 'loud'})[0] == 409
                  and ask('/api/mac/headphones', {'name': 'nowhere', 'filters': 'ambient'})[0] == 409
                  and ask('/api/mac/headphones', {'name': ['porch'], 'filters': 'ambient'})[0] == 409
                  and room(ask('/api/mac/state')[1], 'den')['headphones'] == '')
            ask('/api/card', {'name': 'porch'})
            ask('/api/play', {})
            until(lambda s: s['state'] == 'playing', path='/api/state')
            code, s = ask('/api/mac/headphones', {'name': 'porch', 'filters': ''})
            until(lambda s: porch_args() and '--room' not in porch_args(), 10)
            check('folded down again: no room file, and what the page played there is paused while the sender starts anew',
                  code == 200 and room(s, 'porch')['headphones'] == '' and '--room' not in porch_args()
                  and ask('/api/state')[1]['state'] == 'paused'
                  and 'headphones' in json.load(open(os.path.join(kept, 'control.json')))
                  and json.load(open(os.path.join(kept, 'control.json')))['headphones'] == {}, ' '.join(porch_args()))
            ask('/api/stop', {})
            ask('/api/card', {'name': 'den'})
            ask('/api/mac/headphones', {'name': 'porch', 'filters': 'reverberant'})
            ask('/api/mac/room/remove', {'name': 'porch'})
            check('a room that is removed leaves no choice behind', json.load(open(os.path.join(kept, 'control.json')))['headphones'] == {})

            # Receivers that a page sets up (docs/player.md, "Setting receivers up from the page"): this Mac's page
            # is the player's, and its rooms have to say of them what that page asks.
            box = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            box.settimeout(3.0)

            def says(name, rid, card, speakers='', channels=2, given=False):
                said = {'name': name, 'dac': 'DAC', 'card': card, 'speakers': speakers, 'groups': '', 'sender': '',
                        'clock': 'sender', 'receiving': False, 'rate': 0, 'missing_ms': 0, 'up_s': 5, 'id': rid,
                        'channels': channels, 'given': given, 'sync': 'resample', 'link_offset_ms': 100, 'settable': True}
                box.sendto(b'aoimmersive-endpoint-1 ' + json.dumps(said).encode(), ('127.0.0.1', 5199))

            def told():
                try:
                    msg = box.recvfrom(2000)[0]
                except OSError:
                    return None
                return json.loads(msg[len(b'aoimmersive-set-1 '):]) if msg.startswith(b'aoimmersive-set-1 ') else None

            says('new', '00000000000000aa', '')
            says('four', '00000000000000bb', 'den', channels=4)
            s = until(lambda s: s.get('new') and len(room(s, 'den')['endpoints']) == 1, path='/api/rooms')
            n, r = s.get('new') or [{}], room(s, 'den')
            four = next((e for e in r['endpoints'] if e.get('id') == '00000000000000bb'), {})
            check('a receiver in no room is listed as new, with its id and its outputs',
                  len(n) == 1 and n[0].get('id') == '00000000000000aa' and n[0].get('channels') == 2 and n[0].get('settable'), str(n))
            check('one in a room says its buffer, its outputs and that it was given no speakers',
                  four.get('link_offset_ms') == 100 and four.get('channels') == 4 and four.get('given') is False
                  and four.get('outputs') == [], str(four))
            check('and is proposed the first speakers of the room, for each of its outputs',
                  r.get('proposed', {}).get('00000000000000bb') == ['L', 'R', 'C', 'LFE'] and r.get('warnings') == [], str(r))
            code, _ = ask('/api/receiver', {'id': '00000000000000aa', 'room': 'den', 'label': 'front'})
            m = told()
            check('put in a room from the page: the receiver is told, with the buffer of those there',
                  code == 200 and m and m.get('to') == '00000000000000aa' and m.get('room') == 'den' and m.get('label') == 'front'
                  and m.get('link_offset_ms') == 100 and m.get('one_dac') is False, str(m))
            told()                                 # the second copy
            code, _ = ask('/api/receiver', {'id': '00000000000000bb', 'speakers': ['C', 'LFE', '-', 'Lss']})
            m = told()
            check('given its speakers, one output silent', code == 200 and m and m.get('speakers') == 'C,LFE,-,Lss', str(m))
            told()
            code, _ = ask('/api/receiver', {'id': '00000000000000bb', 'dop': True})
            m = told()
            check('said from the page that its DAC takes DSD as DoP: the receiver is told',
                  code == 200 and m and m.get('to') == '00000000000000bb' and m.get('dop') is True, str(m))
            told()
            check('which is yes or no and nothing else', ask('/api/receiver', {'id': '00000000000000bb', 'dop': 'yes'})[0] == 400)
            code, _ = ask('/api/identify', {'id': '00000000000000aa'})
            m = told()
            check('asked to sound', code == 200 and m and m.get('identify') is True and m.get('to') == '00000000000000aa', str(m))
            code, _ = ask('/api/buffer', {'room': 'den', 'ms': 200})
            got = [told(), told(), told(), told()]
            check('the buffer of a room is set from the rooms page: its receiver with an id is told by it',
                  code == 200 and any(m and m.get('to') == '00000000000000bb' and m.get('link_offset_ms') == 200 for m in got), str(got))
            check('a room that has no receiver to tell is refused, and so is a buffer that is not offered',
                  ask('/api/buffer', {'room': 'nowhere', 'ms': 200})[0] == 409 and ask('/api/buffer', {'room': 'den', 'ms': 201})[0] == 400)
            check('a receiver that is not heard is refused, and so is a speaker named twice',
                  ask('/api/receiver', {'id': '00000000000000cc', 'room': 'den'})[0] == 404
                  and ask('/api/receiver', {'id': '00000000000000bb', 'speakers': ['C', 'C']})[0] == 400)
            says('four', '00000000000000bb', 'den', 'L,R,-,C', channels=4, given=True)
            says('two', '00000000000000dd', 'den', 'L,Lss', given=True)
            s = until(lambda s: room(s, 'den').get('warnings'), path='/api/rooms')
            check('a speaker that two receivers play is said', any(w.startswith('L is played by') for w in room(s, 'den').get('warnings', [])),
                  str(room(s, 'den').get('warnings')))
            # How a receiver is doing is the player's to judge (player/ravenna_player.py); here, that it reaches both pages.
            def ails(up_s, underruns):
                said = {'name': 'two', 'dac': 'DAC', 'card': 'den', 'speakers': 'L,Lss', 'groups': '', 'sender': '',
                        'clock': 'sender', 'receiving': False, 'rate': 0, 'missing_ms': 0, 'up_s': up_s, 'id': '00000000000000dd',
                        'channels': 2, 'given': True, 'sync': 'resample', 'link_offset_ms': 100, 'settable': True,
                        'underruns': underruns, 'restarts': 0, 'mended_ms': 0, 'late_ms': 12.5}
                box.sendto(b'aoimmersive-endpoint-1 ' + json.dumps(said).encode(), ('127.0.0.1', 5199))

            def two(s, key='endpoints'):
                return next((e for e in room(s, 'den')[key] if e.get('id') == '00000000000000dd' or e.get('name') == 'two'), {})

            ails(6, 0)
            until(lambda s: two(s).get('health', {}).get('late_ms') == 12.5, path='/api/rooms')
            ails(7, 4)
            s = until(lambda s: two(s).get('health', {}).get('underruns') == 4, path='/api/rooms')
            h = two(s).get('health', {})
            check('what a receiver says of itself is on the rooms page, with how it is doing',
                  h.get('underruns') == 4 and h.get('late_ms') == 12.5 and h.get('state') in ('good', 'warn', 'bad')
                  and isinstance(h.get('says'), list) and 'of_late' in h, str(h))
            m = ask('/api/mac/state')[1]
            mine = two(m, 'receivers')
            check("and on this Mac's page in short", mine.get('state') == h.get('state') and mine.get('says') == h.get('says')
                  and room(m, 'den').get('gone') == [], str(room(m, 'den').get('receivers')))
            check('a receiver that is not missed cannot be forgotten', ask('/api/forget', {'id': '00000000000000dd'})[0] == 404)
            box.close()

            announce('broken', 'L,R')
            until(lambda s: room(s, 'broken'), path='/api/rooms')
            ask('/api/room', {'name': 'broken', 'layout': 'stereo'})
            s = until(lambda s: room(s, 'broken') and room(s, 'broken')['said'].get('error'), 10)
            check('a second room has the next addresses, and a sender that fails says why',
                  (room(s, 'broken') or {}).get('said', {}).get('error') == 'no PTP today'
                  and '--group 239.69.102.10' in open(os.path.join(tmp, 'tx.args')).read())
            check('the first goes on', room(s, 'den')['said']['state'] == 'sending')
            ask('/api/mac/room/remove', {'name': 'broken'})

            code, _ = ask('/api/mac/room/remove', {'name': 'den'})
            s = until(lambda s: not s['rooms'])
            check('removed: the device and its sender are gone', code == 200 and open(os.path.join(tmp, 'rooms')).read() == '\n' and not s['rooms'])
            check('removed twice', ask('/api/mac/room/remove', {'name': 'den'})[0] == 409)
            check('the network is kept', json.load(open(os.path.join(kept, 'control.json')))['iface'] == iface)

        open(os.path.join(tmp, 'no-driver'), 'w').close()
        os.remove(os.path.join(tmp, 'driver'))
        s = until(lambda s: not s['installed'])
        check('without the driver this Mac\'s page says so, and the player offers no room to make',
              not s['installed'] and not ask('/api/rooms')[1]['can_make'])
    finally:
        proc.terminate()
        proc.wait()

    # A folder that was chosen and is not there when the page starts, as on a share that is mounted later.
    late = os.path.join(tmp, 'late')
    with open(os.path.join(kept, 'control.json')) as f:
        was = json.load(f)
    was['music'] = [late, album]
    with open(os.path.join(kept, 'control.json'), 'w') as f:
        json.dump(was, f)
    open(os.path.join(tmp, 'no-renderer'), 'w').close()
    proc = start()
    os.remove(os.path.join(tmp, 'no-renderer'))
    try:
        check('a ravenna-tx that was built without the renderer: the page offers no headphones',
              ask('/api/mac/state')[1].get('renders') is False)
        check('a folder that is not there when the page starts is not shown, and stays chosen',
              ask('/api/browse?path=')[1]['folders'] == [{'name': 'music', 'path': '1'}]
              and ask('/api/mac/state')[1]['music'] == [{'folder': late, 'there': False}, {'folder': album, 'there': True}])
        os.makedirs(os.path.join(late, 'Another Album'))
        b = until(lambda b: len(b['folders']) == 2, 10, '/api/browse?path=')
        check('it is shown by itself once it is there, and the other keeps its place',
              b['folders'] == [{'name': 'late', 'path': '0'}, {'name': 'music', 'path': '1'}])
        check('and can be looked into', [f['name'] for f in ask('/api/browse?path=0')[1]['folders']] == ['Another Album'])
        check('still chosen after all that', json.load(open(os.path.join(kept, 'control.json')))['music'] == [late, album])
    finally:
        proc.terminate()
        proc.wait()

    # With --upnp on each room is a renderer that apps on the network play to (player/upnp_renderer.py). The
    # test is the app and the media server here.
    check('without --upnp nothing of it is there', not os.path.exists(os.path.join(kept, 'upnp'))
          and not os.path.exists(os.path.join(kept, 'upnp-rooms')))
    os.remove(os.path.join(tmp, 'no-driver'))
    open(os.path.join(tmp, 'driver'), 'w').close()
    with open(os.path.join(tmp, 'rooms'), 'w') as f:
        f.write('den=5.1\n')
    for name in ('play.args', 'play.file'):
        if os.path.exists(os.path.join(tmp, name)):
            os.remove(os.path.join(tmp, name))
    media = os.path.join(tmp, 'media')
    os.makedirs(media)
    U.wav(os.path.join(media, 'a.wav'), 2, 48000, 0.25, 1)
    with open(os.path.join(media, 'cover.png'), 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + bytes(64))
    served = U.serve(U.Media, folder=media, asked=[])
    there = 'http://127.0.0.1:%d' % served.server_address[1]
    ssdp = U.free_port(socket.SOCK_DGRAM)
    env.update(RAVENNA_SSDP_PORT=str(ssdp), RAVENNA_SSDP_TTL='0')
    upnp = ['--upnp', 'on', '--upnp-port', '0']
    sock = os.path.join(kept, 'play-den.sock')
    address = ''

    def found_by(search, seconds=12.0):
        """What a search gives, asked again until one answers: a room is a renderer within a few seconds."""
        end = time.time() + seconds
        while time.time() < end:
            got = search()
            if got:
                return got
        return {}

    def read(name, how='r'):
        try:
            with open(name, how) as f:
                return f.read()
        except OSError:
            return b'' if 'b' in how else ''

    proc = start(upnp)
    try:
        found = found_by(lambda: U.find(ssdp, tries=1, patience=1.0))
        said, of = U.services(found['LOCATION']) if found.get('LOCATION') else ({}, {})
        check('with --upnp on a room is a renderer, which an app finds by asking this Mac',
              found.get('LOCATION', '').startswith('http://127.0.0.1:') and found.get('ST') == U.RENDERER
              and 'den' in said.get('friendlyName', '') and sorted(of) == ['AVTransport', 'ConnectionManager', 'RenderingControl'],
              '%s %s' % (found, said.get('friendlyName')))
        check('which is not told of a page that is for this Mac alone', bool(said) and 'presentationURL' not in said)
        s = ask('/api/mac/state')[1] if of else {'interfaces': []}
        if not of:
            pass
        elif not s['interfaces']:
            print('  a search sent to the group: left out, this Mac is on no network')
        else:
            address = s['interfaces'][0]['address']
            heard = search(ssdp, address)
            check('and by asking the group, as apps do: it is answered at the address of the network',
                  heard.get('LOCATION', '').startswith('http://%s:' % address) and heard.get('USN') == found.get('USN'), str(heard))
        if of:
            avt = of['AVTransport']['control']
            was = room(ask('/api/mac/source', {'name': 'den', 'source': 'mac'})[1], 'den')['source']
            url = there + '/plain/a.wav'
            bad = [U.call(avt, 'AVTransport', 'SetAVTransportURI', InstanceID=0, CurrentURI=url,
                          CurrentURIMetaData=U.metadata('A Track', url, there + '/plain/cover.png'))[1],
                   U.call(avt, 'AVTransport', 'Play', InstanceID=0, Speed=1)[1]]
            s = until(lambda s: s['state'] == 'playing' and s['position'] >= 0.5, path='/api/state')
            handed = read(os.path.join(tmp, 'play.file')).strip()
            check('a track that an app names is fetched, and played to the room through its sender as a file of its kind',
                  bad == [None, None] and s['state'] == 'playing'
                  and read(os.path.join(tmp, 'play.args')).split()[:2] == ['--device', sock]
                  and os.path.dirname(handed) == os.path.join(kept, 'upnp') and handed.endswith('.wav')
                  and read(handed, 'rb') == read(os.path.join(media, 'a.wav'), 'rb') != b'', '%s %s %s' % (bad, s['state'], handed))
            q = s.get('queue') or []
            check('the queue has it as an app\'s, by the title the app gave, and not where it is kept or its cover is',
                  len(q) == 1 and q[0].get('upnp') == 'den' and q[0].get('title') == 'A Track' and q[0].get('art') is True
                  and 'file' not in q[0] and 'art_from' not in q[0], str(q)[:300])
            try:
                with urllib.request.urlopen('%s/api/art?id=%d' % (base, q[0]['id'] if q else 0), timeout=10) as r:
                    cover = (r.status, r.headers.get_content_type(), r.read()[:4])
            except urllib.error.HTTPError as e:
                cover = (e.code, '', b'')
            check('its cover comes from the media server through the page', cover == (200, 'image/png', b'\x89PNG'), str(cover))
            s = until(lambda s: s['source'] == 'library', path='/api/mac/source')
            check('the room sends it in place of this Mac\'s sound, which it sent until then',
                  was == 'mac' and s == {'card': 'den', 'source': 'library'} and os.path.exists(sock + '.files'), '%s %s' % (was, s))
            told = U.call(avt, 'AVTransport', 'GetTransportInfo', InstanceID=0)[0] or {}
            bad = U.call(avt, 'AVTransport', 'Stop', InstanceID=0)[1]
            s = until(lambda s: s['state'] == 'stopped', path='/api/state')
            check('the app is told that it plays, and stops it', told.get('CurrentTransportState') == 'PLAYING' and bad is None
                  and s['state'] == 'stopped', '%s %s %s' % (told, bad, s['state']))
    finally:
        proc.terminate()
        code = proc.wait()
    try:
        ids = json.loads(read(os.path.join(kept, 'upnp-rooms')) or '{}')
    except ValueError:
        ids = {}
    check('the page ends when asked to, keeps no fetched file, and keeps what apps know the room by',
          code == 0 and not os.path.exists(os.path.join(kept, 'upnp')) and 'den' in ids, '%s %s' % (code, ids))

    # Another program may have the port where apps search, which is UDP 1900 outside a test.
    held = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    held.bind(('', ssdp))
    with open(os.path.join(tmp, 'errors'), 'w') as f:
        proc = start(upnp, f)
    try:
        end, why = time.time() + 5.0, ''
        while time.time() < end and 'UPnP' not in why:
            time.sleep(0.05)
            why = read(os.path.join(tmp, 'errors'))
        check('with the port where apps search held by another program the page runs without the renderers, and says why',
              ask('/api/mac/state')[0] == 200 and 'where apps look for renderers' in why, why[-200:])
    finally:
        proc.terminate()
        proc.wait()
        held.close()
    if not address:
        print('  a port that is shared: left out, this Mac is on no network or no renderer was found')
    else:
        other = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        other.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        other.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        other.bind(('', ssdp))
        other.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(U.GROUP) + socket.inet_aton(address))
        other.settimeout(0.2)
        proc = start(upnp)
        try:
            heard, too = found_by(lambda: search(ssdp, address, tries=1, patience=1.0)), 0
            try:
                while True:
                    too += other.recv(2048).startswith(b'M-SEARCH')
            except socket.timeout:
                pass
            # Not so a search sent to this Mac alone: macOS gives that to one of the two.
            check('with the port shared by a program that lets it be, a search sent to the group is heard by both',
                  heard.get('ST') == U.RENDERER and too > 0, '%s %d' % (heard, too))
        finally:
            proc.terminate()
            proc.wait()
            other.close()
    served.shutdown()
    print('control-test: %s' % ('FAIL' if fails else 'ALL PASS'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
