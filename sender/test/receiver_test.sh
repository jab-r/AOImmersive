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
#
# REDUNDANT=1 has the sender send every packet twice (--redundant), which the
# receiver must notice without being told. REDUNDANT=only gives the receiver
# groups where nothing arrives and the copies as --group2, so that all it
# plays comes from the copies.
#
# usage: [RESTARTS_OK=1] [FROM=1] [REDUNDANT=1|only] test/receiver_test.sh [IFACE [CHANNELS RATE SECONDS LINK_OFFSET_MS]]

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
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$pid" ] || kill "$pid" 2>/dev/null || true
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
"$rx/ravenna-rx" ${FROM:+--from "$addr:5198"} --iface "$iface" --dac rec --group "$groups" --rate "$rate" --sync none \
    --link-offset-ms "$offset" --latency-us $((offset * 2000)) ${copies:+--group2 "$copies"} 2> "$tmp/rx.log" &
pid=$!
sleep 0.5
"$tx/ravenna-tx" --iface "$iface" --ptp-clock system --payload-type 98 ${FROM:+--unicast-port 5198} \
    --group 239.69.252.1 --ttl 0 --loopback ${REDUNDANT:+--redundant} "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 || true
sleep 1
kill "$pid"
wait "$pid" || true
pid=
rc=0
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
