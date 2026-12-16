#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# linux_stream_test.sh — run ravenna-tx on a pretend PTP clock and check every
# sample it sends, all on this machine. Packets have TTL 0 and do not leave it.
# Run as root so that the checker gets a large receive buffer.
#
# A virtual machine may stall for more than 20 ms, after which the sender
# restarts on the clock. RESTARTS_OK=1 accepts that, as long as every sample
# still arrives and the sender counted the same number of restarts.
#
# ROOM=FILE plays through a room file, whose correction must not change any
# sample: unit impulses, with correction-order as the streams.
#
# usage: [RESTARTS_OK=1] [ROOM=FILE] test/linux_stream_test.sh [IFACE [CHANNELS RATE SECONDS BITS PPM]]

set -eu

iface="${1:-eth0}"
channels="${2:-16}"
rate="${3:-48000}"
seconds="${4:-30}"
bits="${5:-24}"
ppm="${6:-20}"
group=239.69.250.1

build=$(cd "$(dirname "$0")/../build" && pwd)
tmp=$(mktemp -d)
tx=
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$tx" ] || kill "$tx" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

"$build/rtp-check" gen "$tmp/noise.wav" "$channels" "$rate" "$seconds" "$bits"
# /dev/null stands in for a PTP device: the shim answers for it.
TEST_PPM="$ppm" LD_PRELOAD="$build/clock-shim.so" \
    "$build/ravenna-tx" --iface "$iface" --ptp-clock /dev/null \
    --group "$group" --ttl 0 --loopback ${ROOM:+--room "$ROOM"} "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 &
tx=$!
rc=0
"$build/rtp-check" run "$iface" "$group" "$channels" "$rate" "$seconds" "$ppm" "$bits" \
    ${RESTARTS_OK:+restarts-ok} > "$tmp/check.log" || rc=$?
cat "$tmp/check.log"
wait "$tx" || rc=1
tx=
saw=$(sed -n 's/.* restarts \([0-9]*\) .*/\1/p' "$tmp/check.log")
said=$(sed -n 's/.*done: .* restarts=\([0-9]*\) .*/\1/p' "$tmp/tx.log")
if [ "$saw" != "$said" ]; then
    echo "FAIL: the checker saw $saw restarts, the sender counted $said"
    rc=1
fi
grep '^ravenna-tx' "$tmp/tx.log" || true
exit "$rc"
