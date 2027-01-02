#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# A receiver with --iface and a room, and a sender of the room whose multicast
# does not get to it, as that of a sender on Wi-Fi: the receiver has to ask it
# for the streams instead, and go back to listening when another sender of the
# room plays whose multicast does. On one machine the first is a sender
# without --loopback and the second one with it.
#
# usage: wired_fallback_test.sh IFACE
set -u
iface=${1:?usage: wired_fallback_test.sh IFACE}
here=$(cd "$(dirname "$0")" && pwd)
tx=$here/../build
rx=$here/../../receiver/build
tmp=$(mktemp -d)
pids=
trap 'kill $pids 2>/dev/null; wait 2>/dev/null; rm -rf "$tmp"' EXIT

python3 - "$tmp/noise.wav" <<'P'
import random, sys, wave
w = wave.open(sys.argv[1], 'wb')
w.setnchannels(2); w.setsampwidth(3); w.setframerate(48000)
r = random.Random(1)
w.writeframes(b''.join(r.randrange(-2000, 2000).to_bytes(3, 'little', signed=True) for _ in range(48000 * 2 * 10)))
w.close()
P

send() {    # PORT GROUP [--loopback]
    "$tx/ravenna-tx" --iface "$iface" --ptp-clock system --payload-type 98 --ttl 0 --no-announce --group "$2" --unicast-port "$1" \
        --card fallback-test ${3:-} --loop "$tmp/noise.wav" > "$tmp/tx$1.log" 2>&1 &
    pids="$pids $!"
    last=$!
}
said() { grep -q "$1" "$tmp/rx.log"; }
wait_for() {    # WHAT SECONDS
    n=0
    until said "$1"; do
        n=$((n + 1))
        [ "$n" -le $(($2 * 5)) ] || return 1
        sleep 0.2
    done
}
rc=0
check() { if "$@"; then echo "  $what: ok"; else echo "  $what: FAIL"; rc=1; fi; }

send 5117 239.69.251.10
far=$last
sleep 2
"$rx/ravenna-rx" --iface "$iface" --room fallback-test --dac null --sync none --rate 48000 \
    --link-offset-ms 40 --latency-us 80000 2> "$tmp/rx.log" &
pids="$pids $!"

what="it finds the room at the sender whose multicast does not get here"
check wait_for "the room fallback-test is at .*:5117" 6
what="and after three seconds asks it for the streams instead"
check wait_for "do not get here by multicast; asking it for them instead" 8
what="which then arrive"
check wait_for "from=.*:5117 group=(by name)" 6
sleep 4

send 5118 239.69.250.10 --loopback
sleep 1
kill "$far"
what="when that sender has gone it goes to the other one of the room"
check wait_for "does not answer, and another sender has the room fallback-test; going there" 12
what="and listens to its streams again, with the interface"
check wait_for "iface=$iface group=(by name)" 8
sleep 5
what="without asking, since they get here"
check test "$(grep -c 'asking it for them instead' "$tmp/rx.log")" -eq 1
kill $pids 2>/dev/null
wait 2>/dev/null
pids=
what="packets came by both ways"
check test "$(grep -c 'stopping; packets=[1-9]' "$tmp/rx.log")" -ge 2
[ "$rc" -eq 0 ] || sed 's/^/    /' "$tmp/rx.log"
if [ "$rc" -eq 0 ]; then echo "wired-fallback-test: ALL PASS"; else echo "wired-fallback-test: FAIL"; fi
exit "$rc"
