#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# loopback_test.sh — run ravenna-tx against a test PTP grandmaster and check
# every sample it sends, all on this Mac. Packets have TTL 0 and nothing is
# announced, so the network does not see the test.
#
# HEADPHONES=direct (or ambient, reverberant) plays the file to a room file
# for headphones with those filters: its two streams must carry what
# audio-dump says the renderer gives, sample for sample.
#
# usage: [HEADPHONES=FILTERS] test/loopback_test.sh [IFACE [CHANNELS RATE SECONDS BITS PPM]]

set -eu

iface="${1:-en0}"
channels="${2:-16}"
rate="${3:-48000}"
seconds="${4:-30}"
bits="${5:-24}"
ppm="${6:-20}"
domain=113
group=239.69.250.1

build=$(cd "$(dirname "$0")/../build" && pwd)
tmp=$(mktemp -d)
master=
tx=
cleanup() {
    [ -z "$tx" ] || kill "$tx" 2>/dev/null || true
    [ -z "$master" ] || kill "$master" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

"$build/rtp-check" gen "$tmp/noise.wav" "$channels" "$rate" "$seconds" "$bits"
streams="$channels"
want="$bits"
room=
if [ -n "${HEADPHONES:-}" ]; then
    room="$tmp/room.conf"
    printf 'layout: stereo\nbinaural: %s\n' "$HEADPHONES" > "$room"
    "$build/audio-dump" mix "$room" stereo 0 "$tmp/noise.wav" > "$tmp/ears.raw" 2> "$tmp/dump.log" || {
        cat "$tmp/dump.log"
        exit 1
    }
    cat "$tmp/dump.log"
    streams=2
    want="$tmp/ears.raw"
    seconds=$(awk -v s="$seconds" 'BEGIN { print s + 1 }')    # and the end of the filters
fi
"$build/ptp-test-master" "$iface" "$domain" "$ppm" > "$tmp/master.log" 2>&1 &
master=$!
DYLD_INSERT_LIBRARIES="$build/libloopback-shim.dylib" \
    "$build/ravenna-tx" --iface "$iface" --domain "$domain" \
    --group "$group" --ttl 0 --loopback --no-announce ${room:+--room "$room"} "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 &
tx=$!
rc=0
"$build/rtp-check" run "$iface" "$group" "$streams" "$rate" "$seconds" "$ppm" "$want" || rc=$?
grep '^ravenna-tx' "$tmp/tx.log" || true
[ "$rc" -eq 0 ] || cat "$tmp/master.log"
exit "$rc"
