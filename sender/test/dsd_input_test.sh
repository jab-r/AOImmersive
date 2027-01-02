#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# dsd_input_test.sh — a program plays PCM and DSD, as DoP and in a DSD format,
# into the loopback card, ravenna-tx --input sends it, and ravenna-rx
# --one-dac plays it on a pretend DAC that records. Every bit is compared, and
# that PCM comes out as PCM and DSD as DSD.
#
# The clock is this machine's own and the packets have TTL 0. Nothing is heard.
# Linux only, and nothing else may use the card.
#
# usage: test/dsd_input_test.sh [IFACE]

set -eu

iface="${1:-eth0}"
card="${CARD:-ravenna}"
here=$(cd "$(dirname "$0")/.." && pwd)
tx="${TX_BUILD:-$here/build}"
rx="$here/../receiver/build"
tmp=$(mktemp -d)
pids=
# shellcheck disable=SC2317,SC2086  # called by trap; a list
cleanup() {
    [ -z "$pids" ] || kill $pids 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD=3072000 LD_PRELOAD="$rx/fake-dac.so" \
    "$rx/ravenna-rx" --iface "$iface" --dac x --one-dac --group 239.69.249.1,239.69.249.2 2> "$tmp/rx.log" &
pids=$!
"$tx/ravenna-tx" --iface "$iface" --ptp-clock system --group 239.69.249.1 --ttl 0 --no-announce --loopback \
    --layout stereo --input "$card" > "$tmp/tx.log" 2>&1 &
pids="$! $pids"
sleep 1

rc=0
# try NAME KIND FORMAT RATE_OF_THE_CARD RATE_OF_THE_STREAM PARTS
try() {
    case "$3" in DSD*) file="$tmp/a.dsd" ;; *) file="$tmp/a.wav" ;; esac
    "$rx/dop-tool" gen "$file" "$5" "$6"
    rm -f "$tmp"/raw.*
    "$tx/card-play" "hw:$card,0" "$3" "$4" "$file" 2> "$tmp/play.log" || { cat "$tmp/play.log"; rc=1; }
    sleep 7                 # the pause at a change, the buffers, and silence
    echo "$1"
    # What came out since is in the last recording; it is still being written.
    last=$(ls -t "$tmp"/raw.* 2>/dev/null | head -1)
    [ -n "$last" ] && "$rx/dop-tool" check "$last" "$2" "$6" "$5" 0 || rc=1
}
try "PCM at 176400 Hz" pcm S24_3LE 176400 176400 zpz
try "DSD64 as DoP, at the same rate" native S24_3LE 176400 176400 iidid
try "PCM again" pcm S24_3LE 176400 176400 zpz
try "DSD64, native" native DSD_U32_BE 88200 176400 iidid
try "DSD128 of the 48 kHz family, native" native DSD_U32_BE 192000 384000 iidid
try "DSD256, native" native DSD_U32_BE 352800 705600 iidid
try "DSD512, native" native DSD_U32_BE 705600 1411200 iidid
try "DSD1024, native" native DSD_U32_BE 1411200 2822400 iidid
try "PCM at 44100 Hz" pcm S24_3LE 44100 44100 zpz

# shellcheck disable=SC2086
kill $pids
wait || true
pids=
grep '^ravenna-tx: done' "$tmp/tx.log" || rc=1
if [ "$rc" -eq 0 ]; then echo "dsd-input-test: ALL PASS"; else
    cat "$tmp/tx.log" "$tmp/rx.log"
    echo "dsd-input-test: FAIL"
fi
exit "$rc"
