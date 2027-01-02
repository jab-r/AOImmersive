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
import socket
import collections
import struct
import subprocess
import sys
import tempfile
import threading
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
    # A second of stereo DSD64 silence as a DSF file, in a folder of its own.
    other = os.path.join(music, 'Other')
    os.makedirs(other)
    blocks = 2822400 // 8 // 4096 + 1
    with open(os.path.join(other, 'one.dsf'), 'wb') as f:
        # Its tag is at the end, where the header says: version 2.3, with a picture.
        def frame(name, body):
            return name + struct.pack('>IH', len(body), 0) + body
        frames = (frame(b'TIT2', b'\x01' + 'Stück'.encode('utf-16')) + frame(b'TPE1', b'\x00Someone')
                  + frame(b'TALB', b'\x03An album\x00') + frame(b'TRCK', b'\x003/12')
                  + frame(b'APIC', b'\x00image/png\x00\x03\x00\x89PNG in a tag'))
        size = len(frames)
        tag = b'ID3\x03\x00\x00' + bytes([size >> 21 & 127, size >> 14 & 127, size >> 7 & 127, size & 127]) + frames
        f.write(struct.pack('<4sQQQ', b'DSD ', 28, 92 + blocks * 2 * 4096 + len(tag), 92 + blocks * 2 * 4096))
        f.write(struct.pack('<4sQIIIIIIQII', b'fmt ', 52, 1, 0, 2, 2, 2822400, 8, 2822400, 4096, 0))
        f.write(struct.pack('<4sQ', b'data', 12 + blocks * 2 * 4096) + b'\x69' * (blocks * 2 * 4096) + tag)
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

    print('the receivers of each card')
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.path.join(HERE, '..'))
    import ravenna_player as rp

    def said(**k):
        e = {'address': '10.0.0.9', 'name': 'box', 'dac': 'hw:0', 'card': '', 'speakers': '', 'groups': '', 'sender': '',
             'clock': 'PTP', 'receiving': True, 'rate': 48000, 'missing_ms': 0, 'up_s': 5, 'link_offset_ms': 100.0,
             'settable': False, 'port': 9}
        e.update(k)
        return e
    # The buffer of a room: what its receivers say, and telling them another.
    check('a room without a receiver that takes its buffer from here has none to set',
          rp.buffer_of('den', [said(card='den'), said(card='attic', settable=True)]) == {'ms': None, 'can': False})
    check('one value when its receivers agree', rp.buffer_of('den', [said(card='den', settable=True, link_offset_ms=500.0),
          said(card='den', name='b', settable=True, link_offset_ms=500.0), said(card='den', name='c')]) == {'ms': 500.0, 'can': True})
    check('none when they differ', rp.buffer_of('den', [said(card='den', settable=True, link_offset_ms=500.0),
          said(card='den', name='b', settable=True)]) == {'ms': None, 'can': True})
    box = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    box.bind(('127.0.0.1', 0))
    box.settimeout(1)
    eps = rp.Endpoints.__new__(rp.Endpoints)
    eps.lock, eps.seen, eps.sock = threading.Lock(), collections.OrderedDict(), socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    eps.past, eps.lost = {}, collections.OrderedDict()
    for i, e in enumerate([said(card='den', settable=True, address='127.0.0.1', port=box.getsockname()[1]),
                           said(card='den', name='fixed', address='127.0.0.1', port=box.getsockname()[1]),
                           said(card='attic', name='other', settable=True, address='127.0.0.1', port=box.getsockname()[1])]):
        e['heard'] = time.monotonic()
        eps.seen[i] = e
    told = eps.set_offset('den', 300)
    got = []
    try:
        while True:
            got.append(box.recv(2000))
    except OSError:
        pass
    check('a new buffer is told to the receivers of the room that take one, and to no other',
          told == 1 and len(got) == 2 and set(got) == {b'aoimmersive-set-1 {"card":"den","link_offset_ms":300}'}, str((told, got)))
    check('and to nobody when there is none', eps.set_offset('bare', 300) == 0)
    box_sock, box_port = box, box.getsockname()[1]

    cards = [{'name': 'atmos', 'layout': '7.1.4', 'group': '239.69.2.10'}, {'name': 'den', 'layout': 'stereo', 'group': '239.69.1.10'},
             {'name': 'odd', 'layout': 'its room file', 'group': '239.69.3.10'}, {'name': 'bare', 'layout': None, 'group': None}]
    r = rp.rooms(cards, [said(name='front', groups='239.69.2.10,239.69.2.11'), said(name='top', groups='239.69.2.20,239.69.2.21'),
                         said(name='wifi', card='DEN', speakers='R,L', groups='239.69.1.11,239.69.1.10', sender='10.0.0.1:5104'),
                         said(name='far', groups='239.69.9.10'), said(name='room', groups='239.69.3.12')])
    atmos, den, odd, bare = r['rooms']
    check('a receiver of groups gets the names of its speakers from the layout',
          [(e['name'], e['speakers']) for e in atmos['endpoints']] == [('front', ['L', 'R']), ('top', ['Ltr', 'Rtr'])], str(atmos))
    check('the speakers that no receiver plays', atmos['missing'] == ['C', 'LFE', 'Lss', 'Rss', 'Lrs', 'Rrs', 'Ltf', 'Rtf'])
    check('a receiver that asked for a card by name', [(e['name'], e['speakers'], e['asks']) for e in den['endpoints']]
          == [('wifi', ['R', 'L'], True)] and den['missing'] == [])
    check('a card with a room file shows the groups', odd['endpoints'][0]['speakers'] == ['239.69.3.12'] and odd['missing'] == [])
    check('a card without receivers or sender', bare['endpoints'] == [] and bare['missing'] == [])
    check('a receiver of another sender', [e['name'] for e in r['others']] == ['far'])
    r = rp.rooms(cards, [said(name='k1', card='Kitchen', speakers='L,R', receiving=False),
                         said(name='k2', card='kitchen', speakers='Ltf,Rtf', receiving=False),
                         said(name='away', card='elsewhere', speakers='L', receiving=True),
                         said(name='odd', card='Bad_Name', receiving=False)])
    kitchen = next(x for x in r['rooms'] if x['name'] == 'kitchen')
    check('a room that receivers wait for, with the layout that fits them',
          kitchen.get('wanted') and kitchen['suggested'] == '7.1.4' and kitchen['can_be_made']
          and [e['name'] for e in kitchen['endpoints']] == ['k1', 'k2'], str(kitchen))
    away = next(x for x in r['rooms'] if x['name'] == 'elsewhere')
    check('a room that another sender has is one to make here too: it is its receivers\'',
          away.get('wanted') and away['endpoints'][0]['elsewhere'] and r['others'] == [])
    r2 = rp.rooms(cards, [said(name='gone', card='den', speakers='L,R', receiving=True, groups='239.69.200.10,239.69.200.11')])
    check('a receiver of a room here that is with another sender of it',
          [(e['name'], e['elsewhere']) for e in next(x for x in r2['rooms'] if x['name'] == 'den')['endpoints']] == [('gone', True)])
    check('a name that cannot be a sound card', not next(x for x in r['rooms'] if x['name'] == 'bad_name')['can_be_made'])
    check('the layout that fits', rp.fitting_layout([]) == 'stereo' and rp.fitting_layout(['C']) == '5.1'
          and rp.fitting_layout(['Lw']) == '9.1.6' and rp.fitting_layout(['Ltm', 'L']) == '7.1.6')
    # Receivers that are set up from here: a room of several, and one in no room.
    def box(i, ch, **k):
        return said(**dict({'name': 'box%d' % i, 'dac': 'hw:%d' % i, 'id': 'id%d' % i, 'channels': ch, 'settable': True,
                            'sender': '10.0.0.1:5104', 'clock': 'sender'}, **k))
    big = [{'name': 'cinema', 'layout': '7.1.6', 'group': '239.69.5.10'}]
    r = rp.rooms(big, [box(1, 8, card='cinema', speakers='L,R,C,LFE,Lss,Rss,Lrs,Rrs'),
                       box(2, 8, card='cinema', speakers='L,R,C,LFE,Lss,Rss,Lrs,Rrs', clock='PTP', sender=''), box(3, 2)])
    cinema = r['rooms'][0]
    check('a receiver in no room is listed apart, to be put in one', [e['id'] for e in r['new']] == ['id3'] and r['others'] == [])
    check('two boxes of eight in 7.1.6: the one on PTP gets the bed, the other the heights and two silent channels',
          cinema['proposed'] == {'id2': rp.LAYOUTS['7.1'], 'id1': ['Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr', '-', '-']}, str(cinema['proposed']))
    check('what they play meanwhile is not called a fault', cinema['warnings'] == [], str(cinema['warnings']))
    lay = rp.LAYOUTS['7.1.6']
    p = rp.propose(lay, rp.rooms(big, [box(i, 2, card='cinema') for i in range(7)])['rooms'][0]['endpoints'])
    check('seven stereo boxes: a pair each, and C with LFE',
          [p['id%d' % i] for i in range(7)] == [['L', 'R'], ['C', 'LFE'], ['Lss', 'Rss'], ['Lrs', 'Rrs'], ['Ltf', 'Rtf'], ['Ltm', 'Rtm'], ['Ltr', 'Rtr']], str(p))
    p = rp.propose(lay, rp.rooms(big, [box(i, 1, card='cinema') for i in range(1, 15)])['rooms'][0]['endpoints'])
    check('fourteen boxes of one channel: the layout in its order', [p['id%d' % i][0] for i in range(1, 15)] == lay, str(p))
    p = rp.propose(rp.LAYOUTS['7.1.4'], rp.rooms([dict(big[0], layout='7.1.4')], [box(1, 1, card='cinema'), box(2, 2, card='cinema'),
                                                                                   box(3, 8, card='cinema')])['rooms'][0]['endpoints'])
    check('a mix: the largest first, pairs kept, one channel last', p == {'id3': rp.LAYOUTS['7.1'], 'id2': ['Ltf', 'Rtf'], 'id1': ['Ltr']}, str(p))
    r = rp.rooms(big, [box(1, 8, card='cinema', speakers='L,R,C,LFE,Lss,Rss,Lrs,Rrs', given=True), box(2, 8, card='cinema')])
    check('what a receiver was given is left to it', r['rooms'][0]['proposed'] == {'id2': ['Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr', '-', '-']})
    r = rp.rooms([{'name': 'den', 'layout': 'stereo', 'group': '239.69.1.10'}], [box(1, 2, card='den', speakers='L,R')])
    check('a box that plays its whole room without having been told is proposed nothing', r['rooms'][0]['proposed'] == {})
    r = rp.rooms([{'name': 'den', 'layout': 'stereo', 'group': '239.69.1.10'}], [box(1, 4, card='den', speakers='L,R')])
    check('nor one with outputs to spare', r['rooms'][0]['proposed'] == {})
    r = rp.rooms(big, [box(1, 4, card='cinema', speakers='L,-,C,Lss', given=True, label='left', link_offset_ms=300.0),
                       box(2, 4, card='cinema', speakers='R,C,-,Rss', given=True, sync='none', clock='PTP')])['rooms'][0]
    check('a silent channel is no speaker', r['endpoints'][0]['outputs'] == ['L', '-', 'C', 'Lss'] and r['endpoints'][0]['speakers'] == ['L', 'C', 'Lss']
          and 'C' not in r['missing'] and 'LFE' in r['missing'])
    w = ' '.join(r['warnings'])
    check('a room of several is told what is amiss: a speaker twice, a box at its own speed, buffers, a pair apart',
          'C is played by left and box2.' in w and "box2 plays at its DAC's own speed" in w and 'different buffers' in w
          and 'L and R (left, box2)' in w and 'Lss and Rss (left, box2)' in w and len(r['warnings']) == 4, str(r['warnings']))
    r = rp.rooms(big, [box(1, 2, card='cinema', speakers='L,R', given=True, sync='none')])['rooms'][0]
    check('and a box alone in its room nothing', r['warnings'] == [])
    # How a receiver is doing: from what it says now and what it counted of late.
    def then(t, up=None, **k):
        return dict({'heard': float(t), 'up_s': t if up is None else up, 'missing_ms': 0, 'mended_ms': 0, 'underruns': 0, 'restarts': 0}, **k)
    fine = said(link_offset_ms=300.0, sync='resample', late_ms=40.0, err_us=-30.0, jitter_us=8.0, trim_ppm=-3.2, locked=True,
                underruns=2, restarts=0, mended_ms=0, missing_ms=10, up_s=900)
    h = rp.health(fine, [then(t, missing_ms=10, underruns=2) for t in range(300, 900, 5)])
    check('a receiver that lost nothing of late is well, whatever it lost before',
          h['state'] == 'good' and h['says'] == [] and h['of_late']['underruns'] == 0 and h['underruns'] == 2 and h['late_ms'] == 40.0
          and h['locked'] is True, str(h))
    h = rp.health(fine, [then(300), then(600, missing_ms=120, mended_ms=120, underruns=1)])
    check('what did not arrive and was bridged, and a DAC that ran out once, are said',
          h['state'] == 'warn' and h['says'] == ['120 ms of audio did not arrive in the last 5 minutes, all of it bridged.',
                                                 'Its DAC ran out of audio once in the last 5 minutes.'], str(h))
    h = rp.health(fine, [then(300), then(360, missing_ms=2500, mended_ms=40, underruns=4, restarts=1)])
    check('much of it is bad', h['state'] == 'bad' and h['says'][0] == '2.5 s of audio did not arrive in the last minute, 40 ms of it bridged.'
          and 'ran out of audio 4 times' in h['says'][1] and 'began again once' in h['says'][2], str(h))
    h = rp.health(fine, [then(300, missing_ms=900, underruns=7), then(305, up=2, missing_ms=0), then(400, up=97, missing_ms=30)])
    check('a receiver that started again counts from nothing, and once is not said',
          h['of_late'] == {'missing_ms': 30, 'mended_ms': 0, 'underruns': 0, 'restarts': 0, 'starts': 1, 'over_s': 100}
          and len(h['says']) == 1, str(h))
    h = rp.health(fine, [then(300), then(305, up=4), then(320, up=3), then(340, up=2), then(360, up=1), then(400, up=41)])
    check('nor a few times, as for a new build, new settings and another sender of its room', h['state'] == 'good' and h['of_late']['starts'] == 4, str(h))
    h = rp.health(fine, [then(300)] + [then(300 + 5 * i, up=9 - i) for i in range(1, 6)] + [then(400, up=79)])
    check('five times is said', h['state'] == 'warn' and h['says'] == ['It started again 5 times in the last 2 minutes.'], str(h))
    h = rp.health(fine, [then(300)] + [then(300 + 5 * i, up=30 - i) for i in range(1, 21)])
    check('one that keeps starting again is bad', h['state'] == 'bad' and h['says'] == ['It started again 20 times in the last 2 minutes.'], str(h))
    h = rp.health(dict(fine, late_ms=260.0, clock='PTP, held'), [])
    check('packets that come near the end of the buffer, and a clock that is heard no more',
          h['state'] == 'warn' and 'up to 260 ms late, of 300 ms of buffer' in h['says'][0] and 'PTP' in h['says'][1], str(h))
    h = rp.health(dict(fine, err_us=4200.0, locked=False), [])
    check('a DAC that is not in step', h['says'] == ['Its DAC is 4.2 ms from where it should be, and not yet in step.'], str(h))
    h = rp.health(dict(fine, dsd='silent'), [])
    check('a receiver that is silent because the music is DSD', h['state'] == 'bad' and 'no DSD format' in h['says'][0], str(h))
    h = rp.health(dict(fine, dsd='bit'), [])
    check('  and one that plays DSD says how, which is no trouble', h['state'] == 'good' and h['dsd'] == 'bit', str(h))
    h = rp.health(dict(fine, dsd='bit', err_us=4200.0, locked=False), [])
    check('  nor is its DAC drifting while it does: that is put right in silence', h['state'] == 'good' and not h['says'], str(h))
    check('  which is not said once the music has stopped', not rp.health(dict(fine, dsd='silent', receiving=False), [])['says'])
    check('but not one that has just started, is at its own speed, or plays nothing',
          not rp.health(dict(fine, err_us=4200.0, locked=False, up_s=20), [])['says']
          and not rp.health(dict(fine, err_us=42000.0, locked=False, sync='none'), [])['says']
          and not rp.health(dict(fine, err_us=4200.0, locked=False, late_ms=290.0, receiving=False), [])['says'])
    h = rp.health(said(), [])
    check('a receiver of before, which says none of this, is well and has no figures', h == {
        'state': 'good', 'says': [], 'of_late': {'missing_ms': 0, 'mended_ms': 0, 'underruns': 0, 'restarts': 0, 'starts': 0, 'over_s': 0}}, str(h))
    heard = [dict(box(1, 2, card='cinema', speakers='L,R', given=True), health={'state': 'warn'})]
    r = rp.add_health(rp.rooms(big, heard), heard, [{'id': 'id7', 'name': 'box7', 'label': 'rear', 'room': 'Cinema', 'for_s': 80},
                                                     {'id': 'id1', 'name': 'box1', 'label': '', 'room': 'cinema', 'for_s': 9},
                                                     {'id': 'id8', 'name': 'box8', 'label': '', 'room': 'attic', 'for_s': 9}])
    cinema = next(x for x in r['rooms'] if x['name'] == 'cinema')
    check('each receiver of a room has it with it, and the room those that are heard no more',
          cinema['endpoints'][0]['health'] == {'state': 'warn'} and [g['id'] for g in cinema['gone']] == ['id7'], str(cinema))
    lone = rp.Endpoints.__new__(rp.Endpoints)
    lone.lock, lone.seen, lone.past, lone.lost = threading.Lock(), collections.OrderedDict(), {}, collections.OrderedDict()
    for i, (rid, card, ago) in enumerate([('id1', 'cinema', 60.0), ('id2', '', 60.0), ('id3', 'cinema', 0.0), ('id1', 'cinema', 0.0)]):
        lone.seen[i] = dict(box(int(rid[2:]), 2, card=card), address='10.0.0.%d' % i, heard=time.monotonic() - ago)
    lone.seen[9] = dict(box(4, 2, card='cinema'), heard=time.monotonic() - 60.0)
    check('a receiver of a room that is heard no more is missed; not one in no room, nor one heard from another address',
          [(g['id'], g['room']) for g in lone.gone()] == [('id4', 'cinema')] and 59 <= lone.gone()[0]['for_s'] <= 62, str(lone.gone()))
    check('until it is forgotten', lone.forget('id4') and lone.gone() == [] and not lone.forget('id4'))
    r = rp.rooms(big, [box(1, 8, card='lounge', receiving=False), box(2, 8, card='lounge', receiving=False)])
    check('a room to be made for boxes that name no speakers: the largest layout their channels hold',
          next(x for x in r['rooms'] if x['name'] == 'lounge')['suggested'] == '9.1.6' and rp.holding_layout(14) == '7.1.6'
          and rp.holding_layout(2) == 'stereo' and rp.holding_layout(1) == 'stereo')
    eps.seen.clear()
    for i, e in enumerate([box(1, 8, card='cinema', address='127.0.0.1', port=box_port), box(1, 8, card='cinema', address='127.0.0.2', port=box_port),
                           box(2, 8, address='127.0.0.1', port=box_port, settable=False)]):
        e['heard'] = time.monotonic()
        eps.seen[i] = e
    check('a receiver heard from two of its addresses is one', [e['address'] for e in eps.now() if e['id'] == 'id1'] == ['127.0.0.1'])
    told = eps.set('id1', {'room': 'den', 'speakers': 'L,R,-'})
    got = []
    try:
        while True:
            got.append(box_sock.recv(2000))
    except OSError:
        pass
    check('a receiver is told what is its own by its id, twice in case one is lost',
          told and got == [b'aoimmersive-set-1 {"room":"den","speakers":"L,R,-","to":"id1"}'] * 2, str(got))
    check('and not one that takes nothing from a page, nor one that is not there', not eps.set('id2', {'room': 'den'}) and not eps.set('', {})
          and not eps.set('id9', {'room': 'den'}))
    # The buffer of any room, from the Rooms tab: to each receiver of it by its id, to one of before by its room.
    eps.seen.clear()
    for i, e in enumerate([box(1, 2, card='Cinema', address='127.0.0.1', port=box_port),
                           box(2, 2, card='cinema', address='127.0.0.1', port=box_port, settable=False),
                           box(3, 2, card='lounge', address='127.0.0.1', port=box_port),
                           said(card='cinema', name='old', settable=True, address='127.0.0.1', port=box_port),
                           box(4, 2, card='', groups='239.69.5.12', sender='', address='127.0.0.1', port=box_port)]):
        e['heard'] = time.monotonic()
        eps.seen[i] = e
    cards, rp.sound_cards = rp.sound_cards, lambda: big
    told, got = rp.set_buffer(eps, 'cinema', 200), set()
    try:
        while True:
            got.add(box_sock.recv(2000))
    except OSError:
        pass
    check('the buffer of a room is told to each of its receivers that takes one, also one of groups and one of before',
          told == 3 and got == {b'aoimmersive-set-1 {"link_offset_ms":200,"to":"id1"}', b'aoimmersive-set-1 {"link_offset_ms":200,"to":"id4"}',
                                b'aoimmersive-set-1 {"card":"cinema","link_offset_ms":200}'}, '%d %s' % (told, got))
    told, got = rp.set_buffer(eps, 'lounge', 500), set()
    try:
        while True:
            got.add(box_sock.recv(2000))
    except OSError:
        pass
    check('and that of a room that is not on this sender yet', told == 1 and got == {b'aoimmersive-set-1 {"link_offset_ms":500,"to":"id3"}'}, str(got))
    check('and to nobody in a room that there is not', rp.set_buffer(eps, 'attic', 500) == 0)
    rp.sound_cards = cards
    # The headroom of a mix, said to each card's sender in a file.
    rp.LEVEL_DIR = os.path.join(tmp, 'run')
    os.mkdir(rp.LEVEL_DIR)
    lv = rp.Levels(os.path.join(tmp, 'keep', 'levels'))
    lv.tell(['den', 'attic'])

    def told(card):
        with open(os.path.join(rp.LEVEL_DIR, 'level-' + card)) as f:
            return f.read()
    check('a sender is told 3 dB of headroom until another is chosen', told('den') == '3\n' and told('attic') == '3\n' and lv.can())
    lv.set('den', 0.0, ['den', 'attic'])
    lv.set('attic', None, ['den', 'attic'])
    check('and what was chosen for its card: a number, or nothing for the automatic one',
          told('den') == '0\n' and told('attic') == '' and lv.of('den') == 0.0 and lv.of('attic') is None)
    again = rp.Levels(os.path.join(tmp, 'keep', 'levels'))
    check('which is remembered', again.of('den') == 0.0 and again.of('attic') is None and again.of('new') == 3.0)
    # A stereo room for headphones: said to the card's sender in a file too, where the sender takes it from one.
    tx = os.path.join(tmp, 'ravenna-tx')

    def sender(*says):
        """In place of the sender that is installed: what its help says."""
        with open(tx + '.new', 'w') as f:
            f.write('#!/bin/sh\n' + ''.join('echo "%s"\n' % line for line in says))
        os.chmod(tx + '.new', 0o755)
        os.replace(tx + '.new', tx)

    def chosen(card):
        try:
            with open(os.path.join(rp.LEVEL_DIR, 'headphones-' + card)) as f:
                return f.read()
        except OSError:
            return None
    check('no sender, no headphones', not rp.renders(tx) and not rp.Ears(os.path.join(tmp, 'keep', 'none'), tx).can()
          and not rp.Ears(os.path.join(tmp, 'keep', 'none'), None).can())
    sender('  --level-file FILE  a file', 'Built in: room correction yes, headphones yes')
    ears = rp.Ears(os.path.join(tmp, 'keep', 'headphones'), tx)
    check('a sender that renders and does not take the choice from a file is not offered it', rp.renders(tx) and not ears.can())
    sender('  --headphones-file FILE  a file', 'Built in: room correction yes, headphones no')
    check('nor one that was built without the renderer', not rp.renders(tx) and not ears.can())
    sender('  --headphones-file FILE  a file with the filters', 'Built in: room correction no, headphones yes')
    check('one that does both is, once it is installed', rp.renders(tx) and ears.can() and ears.renders())
    house = [{'name': 'den', 'layout': 'stereo', 'group': '239.69.1.10'}, {'name': 'attic', 'layout': '7.1.4', 'group': '239.69.2.10'},
             {'name': 'study', 'layout': 'stereo', 'group': '239.69.3.10', 'room_file': True}]
    check('a stereo room whose sender has no room file of its own can be one for headphones',
          [rp.for_ears(c) for c in house] == [True, False, False])
    ears.tell(house)
    check('nothing is written for a room that is folded down', [chosen(c['name']) for c in house] == [None, None, None])

    class Plays:
        device, card, state, paused = None, 'den', 'playing', 0

        def pause(self):
            self.state, self.paused = 'paused', self.paused + 1
    plays = Plays()
    check('refused: a room that is not here, filters that there are not, a room of more speakers, one with a room file',
          rp.set_headphones(ears, plays, house, 'cellar', 'ambient') == 'which room?'
          and rp.set_headphones(ears, plays, house, None, 'ambient') == 'which room?'
          and rp.set_headphones(ears, plays, house, 'den', 'loud').startswith('folded down, or for headphones')
          and rp.set_headphones(ears, plays, house, 'den', None).startswith('folded down, or for headphones')
          and rp.set_headphones(ears, plays, house, 'attic', 'ambient') == 'headphones are a stereo room, and attic is 7.1.4'
          and 'room file of its own' in rp.set_headphones(ears, plays, house, 'study', 'ambient')
          and plays.paused == 0 and chosen('den') is None)
    why = rp.set_headphones(ears, plays, house, 'den', 'ambient')
    check('the choice is said to the room\'s sender, and the player is paused if it plays there',
          why == '' and chosen('den') == 'ambient\n' and ears.of('den') == 'ambient' and plays.paused == 1
          and os.stat(os.path.join(rp.LEVEL_DIR, 'headphones-den')).st_mode & 0o777 == 0o644, why)
    plays.state = 'playing'
    check('the same again changes nothing, and the player plays on',
          rp.set_headphones(ears, plays, house, 'den', 'ambient') == '' and plays.paused == 1 and chosen('den') == 'ambient\n')
    plays.card = 'attic'
    check('other filters, while the player plays to another room',
          rp.set_headphones(ears, plays, house, 'den', 'direct') == '' and plays.paused == 1 and chosen('den') == 'direct\n')
    again = rp.Ears(os.path.join(tmp, 'keep', 'headphones'), tx)
    os.remove(os.path.join(rp.LEVEL_DIR, 'headphones-den'))
    with open(os.path.join(rp.LEVEL_DIR, 'headphones-attic'), 'w') as f:
        f.write('ambient\n')
    again.tell(house)
    check('which is remembered and said again, as after a new start of the machine; a room of more speakers is told nothing',
          again.of('den') == 'direct' and chosen('den') == 'direct\n' and chosen('attic') == '' and chosen('study') is None)
    check('folded down again: the file is empty', rp.set_headphones(again, plays, house, 'den', '') == ''
          and chosen('den') == '' and again.of('den') == '' and rp.Ears(os.path.join(tmp, 'keep', 'headphones'), tx).of('den') == '')
    sender('Built in: room correction yes, headphones no')
    check('a sender without the renderer, installed since, is asked again',
          not again.renders() and 'built without the renderer' in rp.set_headphones(again, plays, house, 'den', 'ambient')
          and rp.set_headphones(again, plays, house, 'den', '') == '')
    sender('  --headphones-file FILE  a file with the filters', 'Built in: room correction no, headphones yes')
    run, rp.LEVEL_DIR = rp.LEVEL_DIR, os.path.join(tmp, 'no-such')
    check('and nothing is chosen where the player cannot write the sender\'s file',
          again.renders() and not again.can() and 'cannot write' in rp.set_headphones(again, plays, house, 'den', 'ambient'))
    rp.LEVEL_DIR = run
    check('the layouts are those of the sender', rp.LAYOUTS['7.1.6'][8:] == ['Ltf', 'Rtf', 'Ltm', 'Rtm', 'Ltr', 'Rtr']
          and rp.LAYOUTS['7.1.4'][8:] == ['Ltf', 'Rtf', 'Ltr', 'Rtr'] and len(rp.LAYOUTS['9.1.6']) == 16)

    out = os.path.join(tmp, 'out.raw')
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.bind(('127.0.0.1', 0))
    hear = probe.getsockname()[1]
    probe.close()
    # In place of the helper that makes rooms as root.
    asked = []
    helper = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    helper.bind(os.path.join(tmp, 'rooms.sock'))
    helper.listen(2)

    def help_them():
        while True:
            c, _ = helper.accept()
            line = c.recv(200).decode().strip()
            asked.append(line)
            c.sendall(b'error: the sound cards are in use by: someone\n' if 'busy' in line else b'made it\nok\n')
            c.close()
    threading.Thread(target=help_them, daemon=True).start()
    env = dict(os.environ, RAVENNA_PLAY_PACE='1', RAVENNA_DISCOVER_PORT=str(hear),
               RAVENNA_ROOM_HELPER=os.path.join(tmp, 'rooms.sock'), RAVENNA_LEVEL_DIR=rp.LEVEL_DIR)
    server = subprocess.Popen([sys.executable, os.path.join(HERE, '../ravenna_player.py'), '--music', music,
                               '--device', 'file:FILE=%s,FORMAT=raw' % out, '--port', '0', '--bind', '127.0.0.1',
                               '--cache', os.path.join(tmp, 'cache', 'player.json'), '--play', play, '--tx', tx],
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
        code, dsd = get('/api/browse?path=0/Other')
        t = dsd['tracks'][0] if code == 200 and dsd['tracks'] else {}
        check('a DSD file is listed as what it is', (t.get('dsd'), t.get('rate'), t.get('channels'), t.get('seconds'))
              == (64, 176400, 2, 1.0), str(t))
        check('  with what its tag says', (t.get('title'), t.get('artist'), t.get('album'), t.get('n'))
              == ('Stück', 'Someone', 'An album', 3), str(t))
        code, pic = get('/api/cover?path=0/Other', raw=True)
        check('  and the picture in it', code == 200 and pic == b'\x89PNG in a tag')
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

        tell = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        for msg in (b'aoimmersive-endpoint-1 {"receiving":true,"rate":96000,"missing_ms":3,"up_s":9,"name":"<b>box</b>",'
                    b'"dac":"hw:9","groups":"239.69.250.1"}', b'aoimmersive-endpoint-1 {not json', b'something else',
                    b'aoimmersive-endpoint-1 [1]', b'aoimmersive-endpoint-1 {"rate":"fast","name":"bad"}'):
            tell.sendto(msg, ('127.0.0.1', hear))
        time.sleep(0.3)
        code, r = get('/api/rooms')
        heard = [e for e in r['others'] + [e for room in r['rooms'] for e in room['endpoints']] if e['dac'] == 'hw:9']
        check('a receiver that says it is here is listed', code == 200 and len(heard) == 1 and heard[0]['name'] == '<b>box</b>'
              and heard[0]['rate'] == 96000 and heard[0]['receiving'] and heard[0]['speakers'] == ['239.69.250.1']
              and heard[0]['address'] == '127.0.0.1' and r['why'] == '', str(r))
        check('and nothing that is not such a message', all(e['name'] != 'bad' for e in r['others']))

        for room in (b'testkitchen', b'testbusy'):
            tell.sendto(b'aoimmersive-endpoint-1 {"receiving":false,"rate":0,"missing_ms":0,"up_s":3,"name":"waiter",'
                        b'"dac":"hw:' + room + b'","card":"' + room + b'","speakers":"L,R,C"}', ('127.0.0.1', hear))
        time.sleep(0.3)
        code, r = get('/api/rooms')
        want = [x for x in r['rooms'] if x.get('wanted')]
        check('a room that a receiver waits for is offered', r['can_make'] and sorted(x['name'] for x in want)
              == ['testbusy', 'testkitchen'] and want[0]['suggested'] == '5.1', str(want))
        check('it is made on request', post('room', {'name': 'testkitchen', 'layout': '5.1'})[0] == 200
              and asked == ['create testkitchen 5.1'], str(asked))
        check('a refusal is passed on', post('room', {'name': 'testbusy', 'layout': 'stereo'})[0] == 409)
        n = len(asked)
        check('no room that nobody waits for, and no other name or layout',
              post('room', {'name': 'nobody', 'layout': 'stereo'})[0] == 404
              and post('room', {'name': 'x; rm -rf /', 'layout': 'stereo'})[0] == 400
              and post('room', {'name': 'testkitchen', 'layout': '--help'})[0] == 400 and len(asked) == n)

        check('nor for a room without receivers', post('buffer', {'ms': 300, 'room': 'nowhere'})[0] == 409
              and post('buffer', {'ms': 301, 'room': 'nowhere'})[0] == 400)
        check('no buffer without a card to set it for', post('buffer', {'ms': 300})[0] == 400
              and post('buffer', {'ms': 301})[0] == 400 and post('buffer', {'ms': True})[0] == 400
              and get('/api/state')[1]['buffer'] == {'ms': None, 'can': False})
        check('nothing is set on a receiver that is not heard, and nothing without saying on which',
              post('receiver', {'id': 'none-such', 'room': 'den'})[0] == 404 and post('identify', {'id': 'none-such'})[0] == 404
              and post('receiver', {'room': 'den'})[0] == 400 and post('identify', {})[0] == 400)
        check('the rooms are listed with the receivers that are in none', get('/api/rooms')[1].get('new') is not None)
        code, r = get('/api/rooms')
        check('they say whether a stereo room can be one for headphones, and with which filters',
              code == 200 and r['renders'] is True and r['filters'] == ['direct', 'ambient', 'reverberant']
              and all(x['headphones'] is None for x in r['rooms'] if x.get('wanted')))
        check('which is refused for a room that is not a card here', post('headphones', {'name': 'den', 'filters': 'ambient'})[0] == 409
              and post('headphones', {})[0] == 409)
        check('no level without a card to set it for', post('level', {'db': 3})[0] == 400
              and post('level', {'db': 'loud'})[0] == 400 and get('/api/state')[1]['level']['can'] is False)

        code, s = post('rescan')
        check('rescan reads the folders again', code == 200 and 'scanning' in s)
        s = wait(lambda s: not s['scanning'])
        code, d = get('/api/browse?path=0/Artist/Album%20A')
        check('and shows them as before', not s['scanning'] and [t['title'] for t in d['tracks'][:3]] == ['One', 'Two', 'Ten'])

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

        # Folders of music chosen on the page, beside the one of --music.
        more = os.path.join(tmp, 'more')
        os.makedirs(os.path.join(more, 'Album C'))
        wav(os.path.join(more, 'Album C', '01 Extra.wav'), 2, 48000, 0.5, 9)
        kept = os.path.join(tmp, 'cache', 'music')
        top = get('/api/browse?path=')[1]
        check('the page is told the folders of music, and that this browser may choose them',
              top['music'] == {'can': True, 'folders': [{'folder': os.path.realpath(music), 'fixed': True, 'there': True}]},
              str(top.get('music')))
        check('a folder that is not there is refused', post('music', {'add': os.path.join(tmp, 'none')})[0] == 409)
        check('and one that it has already', post('music', {'add': music})[0] == 409)
        check('a folder is added', post('music', {'add': more})[0] == 200)
        top = get('/api/browse?path=')[1]
        check('and is shown beside the first', [f['name'] for f in top['folders']] == ['music', 'more']
              and top['music']['folders'][1] == {'folder': os.path.realpath(more), 'fixed': False, 'there': True}, str(top))
        check('with its music', [t['title'] for t in get('/api/browse?path=1/Album%20C')[1]['tracks']] == ['Extra']
              or len(get('/api/browse?path=1/Album%20C')[1]['tracks']) == 1)
        with open(kept) as f:
            check('and kept for the next start', f.read() == os.path.realpath(more) + '\n')
        check('the folder of --music is not removed from the page', post('music', {'remove': os.path.realpath(music)})[0] == 409)
        check('the added one is', post('music', {'remove': os.path.realpath(more)})[0] == 200
              and [f['name'] for f in get('/api/browse?path=')[1]['folders']] == ['music'])
        with open(kept) as f:
            check('and that is kept too', f.read() == '')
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
