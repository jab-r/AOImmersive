#!/usr/bin/env python3
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
"""control_test.py: runs ravenna-control with stand-ins for ravenna-tx and
sound-devices, and asks it what the page asks. Nothing is sent and no
device is made or changed. The cases that run senders need this Mac to be on
a network, and are left out without one."""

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
fails = 0

TX = r'''#!/bin/sh
echo "$@" > "$(dirname "$0")/tx.args"
echo "AOImmersive 01 L     239.69.100.10:5004"
echo "AOImmersive 02 R     239.69.100.11:5004"
echo "ravenna-tx: waiting for PTP"
case "$*" in *"--card broken"*) echo "ravenna-tx: no PTP today" >&2; exit 1 ;; esac
echo "ravenna-tx: input: a program plays, whatever plays into Loop 16ch: 48000 Hz, 2 of its 16 channels (L R)"
echo "ravenna-tx: still waiting: PTP found, not steady yet"
sleep 0.3
echo "ravenna-tx: PTP locked, this machine's clock -20.00 ppm against it; sending"
echo "ravenna-tx: packets=7951 late=2 worst=0.11 ms restarts=0 underruns=1 send_errors=0 ptp err=+16.1 us rate=-19.91 ppm"
trap 'echo "ravenna-tx: done: packets=8000 late=2 restarts=0 underruns=1 send_errors=0"; exit 0' TERM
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


def main():
    tmp = tempfile.mkdtemp()
    for name, text in (('tx', TX), ('devices', DEVICES)):
        with open(os.path.join(tmp, name), 'w') as f:
            f.write(text)
        os.chmod(os.path.join(tmp, name), 0o755)
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    env = dict(os.environ, RAVENNA_DISCOVER_PORT='5199')
    proc = subprocess.Popen([sys.executable, os.path.join(HERE, '../ravenna_control.py'), '--port', str(port),
                             '--tx', os.path.join(tmp, 'tx'), '--devices', os.path.join(tmp, 'devices'),
                             '--settings', os.path.join(tmp, 'kept'), '--tx-option=--ttl', '--tx-option=1'],
                            stdout=subprocess.PIPE, text=True, env=env)
    proc.stdout.readline()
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

    def until(what, seconds=5.0):
        end = time.time() + seconds
        while time.time() < end:
            s = ask('/api/state')[1]
            if what(s):
                return s
            time.sleep(0.05)
        return ask('/api/state')[1]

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
        check('the page', code == 200 and b'AOImmersive' in page)
        code, s = ask('/api/state')
        check('at first: the driver is there, no rooms, no network chosen',
              code == 200 and s['installed'] and s['rooms'] == [] and s['settings'] == {'iface': '', 'domain': 0})
        check('the devices, with a name that has quotes', [d['name'] for d in s['devices']] == ['A "DAC"', 'No Volume', 'Microphone'])

        check('a page of another site is refused', ask('/api/state', headers={'Host': 'example.com'})[0] == 403)
        check('a form is refused', ask('/api/room', raw=b'a=1', headers={'Content-Type': 'application/x-www-form-urlencoded'})[0] == 415)
        check('no such request', ask('/api/nothing', {})[0] == 404)

        for what, q in (('a name with a capital', {'name': 'Den', 'layout': 'stereo'}), ('a name that is an option', {'name': '--ttl', 'layout': 'stereo'}),
                        ('no such layout', {'name': 'den', 'layout': '11.1'}), ('a list of rooms for a name', {'name': 'a=5.1;b', 'layout': 'stereo'})):
            check('no room: ' + what, ask('/api/room', q)[0] == 409)
        check('no room: a name that no receiver asks for', 'no receiver asks' in ask('/api/room', {'name': 'den', 'layout': 'stereo'})[1].get('error', ''))
        check('nothing was made', not os.path.exists(os.path.join(tmp, 'rooms')))

        announce('den', 'L,R,C')
        s = until(lambda s: room(s, 'den'))
        r = room(s, 'den') or {}
        check('a room that a receiver asks for is offered, with a layout that fits its speakers',
              r.get('wanted') and r.get('can_be_made') and r.get('suggested') == '5.1' and r['endpoints'][0]['speakers'] == ['L', 'R', 'C'])

        code, _ = ask('/api/room', {'name': 'den', 'layout': '5.1'})
        s = until(lambda s: room(s, 'den') and not room(s, 'den').get('wanted'))
        r = room(s, 'den') or {}
        check('made: it is this Mac\'s, with the receiver in it and the speakers nobody plays',
              code == 200 and open(os.path.join(tmp, 'rooms')).read() == 'den=5.1\n' and r.get('layout') == '5.1'
              and len(r['endpoints']) == 1 and r['missing'] == ['LFE', 'Lss', 'Rss'] and r['level'] == 3.0, str(r))
        check('made twice', ask('/api/room', {'name': 'den', 'layout': 'stereo'})[0] == 409)
        check('without a network no sender runs', r.get('said', {}).get('state') == 'stopped' and not os.path.exists(os.path.join(tmp, 'tx.args')))

        check('headroom: 0 dB', ask('/api/room/level', {'name': 'den', 'db': 0})[0] == 200 and open(os.path.join(kept, 'level-den')).read() == '0\n')
        check('headroom: the automatic one has no file', room(ask('/api/room/level', {'name': 'den', 'db': None})[1], 'den')['level'] is None
              and not os.path.exists(os.path.join(kept, 'level-den')))
        check('headroom: not one of those offered, not a room', ask('/api/room/level', {'name': 'den', 'db': 20})[0] == 409
              and ask('/api/room/level', {'name': 'den', 'db': 'x'})[0] == 409 and ask('/api/room/level', {'name': 'attic', 'db': 0})[0] == 409)
        ask('/api/room/level', {'name': 'den', 'db': 6})

        code, _ = ask('/api/volume', {'name': 'A "DAC"', 'value': 0.25})
        check('volume of a device', code == 200 and 'volume dac 0.250' in open(os.path.join(tmp, 'devices.args')).read())
        check('volume: out of range, no such device, none to set',
              ask('/api/volume', {'name': 'A "DAC"', 'value': 1.5})[0] == 409 and ask('/api/volume', {'name': 'Nothing', 'value': 0.5})[0] == 409
              and ask('/api/volume', {'name': 'No Volume', 'value': 0.5})[1].get('error', '').endswith('has no volume to set'))
        code, _ = ask('/api/output', {'name': 'den'})
        check('the Mac plays to a room', code == 200 and 'output AOImmersive:den' in open(os.path.join(tmp, 'devices.args')).read())

        check('network: no such interface, a domain too high', ask('/api/network', {'iface': 'zz9', 'domain': 0})[0] == 409
              and (not s['interfaces'] or ask('/api/network', {'iface': s['interfaces'][0]['name'], 'domain': 128})[0] == 409))
        if not s['interfaces']:
            print('  the senders: left out, this Mac is on no network')
        else:
            iface = s['interfaces'][0]['name']
            code, _ = ask('/api/network', {'iface': iface, 'domain': 5})
            s = until(lambda s: room(s, 'den')['said']['state'] == 'sending' and 'stats' in room(s, 'den')['said'], 10)
            said = room(s, 'den')['said']
            args = open(os.path.join(tmp, 'tx.args')).read().split()
            check('with a network the room\'s sender runs', code == 200 and said['state'] == 'sending')
            check('with addresses of its own', ' '.join(args) == '--iface %s --layout 5.1 --group 239.69.101.10 --domain 5 --level-file %s '
                  '--input AOImmersive:den --unicast-port 5104 --card den --ttl 1' % (iface, os.path.join(kept, 'level-den')), ' '.join(args))
            check('what it said: streams, input, figures', [x['speaker'] for x in said['streams']] == ['L', 'R']
                  and said['input'].startswith('whatever plays into Loop 16ch') and said['stats']['late'] == 2
                  and said['stats']['underruns'] == 1 and 'waiting' not in said)

            announce('den', 'L,R', True, '239.69.1.10,239.69.1.11')
            s = until(lambda s: s['others'])
            check('a receiver that plays a room of the same name from another sender is not in this one',
                  len(s['others']) == 1 and s['others'][0]['room'] == 'den')
            announce('den', 'L,R', False, '', '192.0.2.7:5105')
            time.sleep(0.3)
            s = ask('/api/state')[1]
            check('nor one that waits for it there', len(room(s, 'den')['endpoints']) == 0)
            announce('den', 'L,R', False, '', '%s:5104' % s['interfaces'][0]['address'])
            s = until(lambda s: room(s, 'den')['endpoints'])
            check('one that asks this Mac for it is', len(room(s, 'den')['endpoints']) == 1)

            announce('broken', 'L,R')
            until(lambda s: room(s, 'broken'))
            ask('/api/room', {'name': 'broken', 'layout': 'stereo'})
            s = until(lambda s: room(s, 'broken') and room(s, 'broken')['said'].get('error'), 10)
            check('a second room has the next addresses, and a sender that fails says why',
                  (room(s, 'broken') or {}).get('said', {}).get('error') == 'no PTP today'
                  and '--group 239.69.102.10' in open(os.path.join(tmp, 'tx.args')).read())
            check('the first goes on', room(s, 'den')['said']['state'] == 'sending')
            ask('/api/room/remove', {'name': 'broken'})

            code, _ = ask('/api/room/remove', {'name': 'den'})
            s = until(lambda s: not [r for r in s['rooms'] if not r.get('wanted')])
            check('removed: the device and its sender are gone', code == 200 and open(os.path.join(tmp, 'rooms')).read() == '\n'
                  and not [r for r in s['rooms'] if not r.get('wanted')])
            check('removed twice', ask('/api/room/remove', {'name': 'den'})[0] == 409)
            check('the network is kept', json.load(open(os.path.join(kept, 'control.json')))['iface'] == iface)

        open(os.path.join(tmp, 'no-driver'), 'w').close()
        s = until(lambda s: not s['installed'])
        check('without the driver the page says so, and makes no room', not s['installed'] and 'not installed' in ask('/api/room', {'name': 'den', 'layout': 'stereo'})[1].get('error', ''))
    finally:
        proc.terminate()
        proc.wait()
    print('control-test: %s' % ('FAIL' if fails else 'ALL PASS'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
