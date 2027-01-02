#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# receiver_test.sh — send a file with ravenna-tx into ravenna-rx on this
# machine and compare what the receiver hands to ALSA with the file. ALSA's
# "file" device records instead of playing, so no sound card is needed. Both
# programs take their time from the system's CLOCK_TAI. Linux only.
#
# The packets have TTL 0 and do not leave the machine.
#
# RESTARTS_OK=1 accepts restarts after a stall of the machine, as in
# linux_stream_test.sh.
#
# FROM=1 has the receiver ask for its own copy (--from, --unicast).
# FROM=find has it find the sender by the name of a room alone (--room), with
# nothing said of where it is; the interface must then be on a network.
# ROOM=1 has it ask for the room's streams by that name, and listen for them.
#
# REDUNDANT=1 has the sender send every packet twice (--redundant), which the
# receiver must notice without being told. REDUNDANT=only gives the receiver
# groups where nothing arrives and the copies as --group2, so that all it
# plays comes from the copies.
#
# SILENT=1, with FROM=find or ROOM=1 and two channels, has the receiver play
# them crossed on a DAC of four channels (--speakers ch02,-,ch01 --channels 4):
# the second and fourth must be silent and the others every sample. Needs
# python3.
#
# usage: [RESTARTS_OK=1] [FROM=1|find] [ROOM=1] [SILENT=1] [REDUNDANT=1|only] test/receiver_test.sh [IFACE [CHANNELS RATE SECONDS LINK_OFFSET_MS]]

set -eu

iface="${1:-eth0}"
channels="${2:-8}"
rate="${3:-48000}"
seconds="${4:-20}"
offset="${5:-200}"

here=$(cd "$(dirname "$0")/.." && pwd)
tx="$here/build"
rx="$here/../receiver/build"
tmp=$(mktemp -d)
pid=
ears=
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$pid" ] || kill "$pid" 2>/dev/null || true
    [ -z "$ears" ] || kill "$ears" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

cat > "$tmp/asound.conf" <<EOC
pcm.rec {
    type file
    slave.pcm null
    file "$tmp/rec.raw"
    format raw
}
EOC
export ALSA_CONFIG_PATH="/usr/share/alsa/alsa.conf:$tmp/asound.conf"

groups=
copies=
i=1
while [ "$i" -le "$channels" ]; do
    if [ "${REDUNDANT:-}" = only ]; then
        groups="${groups:+$groups,}239.69.253.$i"
        copies="${copies:+$copies,}239.70.252.$i"
    else
        groups="${groups:+$groups,}239.69.252.$i"
    fi
    i=$((i + 1))
done

"$tx/rtp-check" gen "$tmp/noise.wav" "$channels" "$rate" "$seconds" 24
addr=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')
"$rx/ravenna-endpoints" > "$tmp/here.log" &
ears=$!
if [ "${FROM:-}" = find ]; then
    # It asks before the sender is there, and must find it when it comes.
    "$rx/ravenna-rx" --room find-test --dac rec --sync none ${SILENT:+--speakers ch02,-,ch01 --channels 4} \
        --link-offset-ms "$offset" --latency-us $((offset * 2000)) 2> "$tmp/rx.log" &
elif [ -n "${ROOM:-}" ]; then
    "$rx/ravenna-rx" --iface "$iface" --room find-test --dac rec --rate "$rate" --sync none \
        ${SILENT:+--speakers ch02,-,ch01 --channels 4} \
        --link-offset-ms "$offset" --latency-us $((offset * 2000)) 2> "$tmp/rx.log" &
else
    "$rx/ravenna-rx" ${FROM:+--from "$addr:5198"} --iface "$iface" --dac rec --group "$groups" --rate "$rate" --sync none \
        --link-offset-ms "$offset" --latency-us $((offset * 2000)) ${copies:+--group2 "$copies"} 2> "$tmp/rx.log" &
fi
pid=$!
sleep 0.5
[ "${FROM:-}" = find ] || [ -n "${ROOM:-}" ] && port=5119 || port=5198
named=${FROM:-${ROOM:-}}
"$tx/ravenna-tx" --iface "$iface" --ptp-clock system --payload-type 98 ${named:+--unicast-port $port --card find-test} \
    --group 239.69.252.1 --ttl 0 --no-announce --loopback ${REDUNDANT:+--redundant} "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 || true
sleep 1
kill "$pid" "$ears"
wait "$pid" "$ears" 2>/dev/null || true
pid=
rc=0
if [ "${FROM:-}" = find ] || [ -n "${ROOM:-}" ]; then
    grep "the room find-test is at $addr:5119" "$tmp/rx.log" || rc=1
    grep -q '"card":"find-test"' "$tmp/here.log" || { echo "the receiver did not say which room it plays"; rc=1; }
fi
# What the receiver said of itself while it played.
if ! grep -q '"receiving":true,"rate":'"$rate"'.*"dac":"rec"' "$tmp/here.log"; then
    echo "the receiver did not say that it is here and receiving:"
    tail -2 "$tmp/here.log"
    rc=1
fi
if [ -n "${SILENT:-}" ]; then
    grep "on the DAC's 4 channels: ch02,-,ch01, and the rest silent" "$tmp/rx.log" || rc=1
    grep -q '"speakers":"ch02,-,ch01"' "$tmp/here.log" || { echo "the receiver did not say what is on its channels"; rc=1; }
    # Four channels of three bytes: the third and the first are the file's two.
    python3 - "$tmp/rec.raw" <<'EOP' || rc=1
import sys
raw = open(sys.argv[1], 'rb').read()
rows = [raw[i:i + 12] for i in range(0, len(raw) - len(raw) % 12, 12)]
if any(r[3:6] != b'\0\0\0' or r[9:12] != b'\0\0\0' for r in rows):
    sys.exit('a channel that should be silent is not')
open(sys.argv[1], 'wb').write(b''.join(r[6:9] + r[0:3] for r in rows))
print('the second and fourth channel of the DAC are silent in all %d frames' % len(rows))
EOP
fi
"$tx/rtp-check" rec "$tmp/rec.raw" "$channels" $((rate * seconds)) \
    ${RESTARTS_OK:+restarts-ok} || rc=$?
if [ -n "${REDUNDANT:-}" ]; then
    grep 'two ways' "$tmp/rx.log" || rc=1
    if [ "$REDUNDANT" = only ]; then grep -q 'only the copies are arriving' "$tmp/rx.log" || rc=1
    else grep -q 'copies of the streams are arriving too' "$tmp/rx.log" || rc=1
    fi
fi
grep '^ravenna-tx: done' "$tmp/tx.log" || cat "$tmp/tx.log"
[ "$rc" -eq 0 ] || { cat "$tmp/tx.log"; tail -20 "$tmp/rx.log"; }
exit "$rc"
