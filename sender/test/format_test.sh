#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# format_test.sh — a sender says what its streams carry, and a receiver goes
# by that and not by the samples: a file of PCM at 48000 Hz, a DSD file and
# the PCM again, to a receiver that asks the sender and to one that listens
# to the streams. The DAC must get PCM, every bit of the DSD, and PCM, and
# at 48000 Hz never the idle pattern of DSD, which is noise there. A DAC that
# takes DoP must be given the silence of DSD through the sender's pause and
# then quiet PCM, which takes it out of DSD.
# Against a sender that says nothing the samples must still tell.
#
# The clock is this machine's own and the packets have TTL 0. No sound card is
# needed and nothing is heard. Linux only.
#
# usage: test/format_test.sh [IFACE]

set -eu

iface="${1:-eth0}"
here=$(cd "$(dirname "$0")/.." && pwd)
tx="$here/build/ravenna-tx"
rx="$here/../receiver/build"
tmp=$(mktemp -d)
pid=
rc=0
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$pid" ] || kill "$pid" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

from=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')

# Three seconds of a tone at 48000 Hz, and three of DSD64 that is noise, so
# that every place in it is found again.
python3 - "$tmp" <<'PY'
import math, os, random, struct, sys, wave
tmp = sys.argv[1]
w = wave.open(os.path.join(tmp, 'p.wav'), 'wb')
w.setnchannels(2); w.setsampwidth(3); w.setframerate(48000)
w.writeframes(b''.join(int(2e6 * math.sin(i * 0.05)).to_bytes(3, 'little', signed=True) * 2 for i in range(48000 * 3)))
w.close()
random.seed(7)
blocks, block = 3 * 2822400 // 8 // 4096, 4096
data = bytes(random.getrandbits(8) for _ in range(blocks * 2 * block))
with open(os.path.join(tmp, 'd.dsf'), 'wb') as f:
    f.write(struct.pack('<4sQQQ', b'DSD ', 28, 92 + len(data), 0))
    f.write(struct.pack('<4sQIIIIIIQII', b'fmt ', 52, 1, 0, 2, 2, 2822400, 1, blocks * block * 8, block, 0))
    f.write(struct.pack('<4sQ', b'data', 12 + len(data)) + data)
# The left channel as a DAC gets it: the oldest bit first in each byte.
left = b''.join(data[i:i + block] for i in range(0, len(data), 2 * block))
with open(os.path.join(tmp, 'left'), 'wb') as f:
    f.write(bytes(int('{:08b}'.format(b)[::-1], 2) for b in left))
PY

# play DSD_RATE_OF_DAC RECEIVER_OPTIONS [SENDER_OPTIONS]
play() {
    rm -f "$tmp"/raw.* "$tmp"/*.log "$tmp/notes"
    # shellcheck disable=SC2086  # options, split on purpose
    FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD="$1" LD_PRELOAD="$rx/fake-dac.so" \
        "$rx/ravenna-rx" --dac x $2 2> "$tmp/rx.log" &
    pid=$!
    sleep 0.5
    # shellcheck disable=SC2086
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --loopback --unicast-port 5119 \
        --card formattest --layout stereo --lead-in 3 ${3:-} "$tmp/p.wav" "$tmp/d.dsf" "$tmp/p.wav" > "$tmp/tx.log" 2>&1 || true
    sleep 1.5
    kill "$pid" 2>/dev/null || true
    wait "$pid" || true
    pid=
}
bad() {
    rc=1
    cat "$tmp"/*.log
    ls -l "$tmp"
}
# said WORDS WHAT
said() {
    if grep -q "$1" "$tmp/rx.log"; then echo "  $2: ok"; else echo "  $2: FAIL"; bad; fi
}
# What the DAC got: DoP (dop) or the DAC's own DSD format (native).
check() {
    if python3 - "$tmp" "$1" <<'PY'
import glob, os, sys
tmp, how = sys.argv[1], sys.argv[2]
left = open(os.path.join(tmp, 'left'), 'rb').read()
found, idle_at_48k, pcm, leave, kept = False, 0, 0, None, 0
def idle(d, frames):
    # Silence of DSD as DoP: 0x69 twice under a marker, in both channels, for
    # eight frames in a row: the tone passes through one such value by chance.
    one = [d[i:i + 2] == b'\x69\x69' and d[i + 3:i + 5] == b'\x69\x69' and d[i + 2] in (0x05, 0xFA)
           and d[i + 5] in (0x05, 0xFA) for i in range(0, frames * 6, 6)]
    return sum(1 for i in range(len(one) - 7) if all(one[i:i + 8]))
for name in glob.glob(os.path.join(tmp, 'raw.*')):
    d = open(name, 'rb').read()
    if not d:
        continue
    # A recording of DoP: S24_3LE with the markers on top. Its left channel, older byte first.
    if how == 'dop':
        frames = len(d) // 6
        dop = sum(1 for i in range(0, frames * 6, 6) if d[i + 2] in (0x05, 0xFA))
        if dop > frames // 2:
            stream = bytes(b for i in range(0, frames * 6, 6) for b in (d[i + 1], d[i]))
            found = found or left[100000:164000] in stream
            # Behind the last DoP, what takes a DAC out of DSD: 2.5 s of -1, 0 and +1, not all of them 0.
            end = frames
            while end and d[end * 6 - 4] not in (0x05, 0xFA):
                end -= 1
            tail = [int.from_bytes(d[i:i + 3], 'little', signed=True) for i in range(end * 6, frames * 6, 3)]
            leave = (frames - end == 441000 and all(-1 <= v <= 1 for v in tail)
                     and sum(1 for v in tail if v) > len(tail) // 8)
            # Before it, through the sender's pause, the silence of DSD: the DAC is not left to run dry.
            run = end
            while run and d[run * 6 - 6:run * 6 - 4] == b'\x69\x69' and d[run * 6 - 3:run * 6 - 1] == b'\x69\x69':
                run -= 1
            kept = end - run
            leave = leave and kept > 176400 // 10
            continue
        idle_at_48k += idle(d, frames)
        pcm += frames
    else:
        # In the DAC's format: 32 bits of the left channel, then 32 of the right, the oldest first.
        if left[100000:164000] in b''.join(d[i:i + 4] for i in range(0, len(d), 8)):
            found = True
            continue
        frames = len(d) // 6
        idle_at_48k += idle(d, frames)
        pcm += frames
ok = found and idle_at_48k == 0 and pcm > 48000 * 4 and leave is not False
print('  the DSD bit for bit %s%s, %d frames of PCM, of them %d with the idle pattern of DSD: %s'
      % ('found' if found else 'NOT found',
         '' if leave is None else ', then its silence for %.2f s and quiet PCM for 2.5 s' % (kept / 176400) if leave
         else ', NOT followed by its silence and 2.5 s of quiet PCM (%.2f s of silence)' % (kept / 176400),
         pcm, idle_at_48k, 'ok' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PY
    then :; else bad; fi
}
once() {
    n=$(grep -c "$1" "$tmp/rx.log" || true)
    if [ "$n" -eq "$2" ]; then echo "  $3: ok"; else echo "  $3: FAIL ($n)"; bad; fi
}

echo "A receiver that asks the sender, with a DAC that takes DoP"
play 0 "--dsd dop --from $from:5119 --group 239.69.250.1,239.69.250.2"
said 'the sender says that the stream is PCM' "it is told PCM"
said 'the sender says that the stream is DSD' "and DSD"
once 'the stream is DSD: played bit for bit' 1 "it opens its DAC for DSD once"
once 'quiet PCM behind it,' 1 "its DAC did not run dry before it was taken out of DSD"
check dop

echo "The same with a DAC that has a DSD format"
play 88200 "--from $from:5119 --group 239.69.250.1,239.69.250.2"
said 'the sender says that the stream is DSD' "it is told DSD"
check native

echo "A receiver that listens to the streams of its room"
play 0 "--dsd dop --iface $iface --room formattest"
said 'the sender says that the stream is PCM' "it is told PCM"
said 'the sender says that the stream is DSD' "and DSD"
check dop

echo "One that listens to groups and knows no room"
play 0 "--dsd dop --one-dac --iface $iface --group 239.69.250.1,239.69.250.2"
said 'the sender says that the stream is DSD' "it is told DSD, by the group"
check dop

echo "A sender that says nothing: the samples tell"
play 0 "--dsd dop --from $from:5119 --group 239.69.250.1,239.69.250.2" --no-format
said 'the sender does not say what the stream is' "it says so"
check dop

[ "$rc" -eq 0 ] && echo "format-test: ALL PASS"
exit "$rc"
