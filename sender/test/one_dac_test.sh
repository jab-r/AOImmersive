#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# one_dac_test.sh — ravenna-tx sends PCM and DSD (as DoP) to ravenna-rx
# --one-dac with a pretend DAC, whose clock is so far off that the drift has
# to be put right in every silence. The music must come out bit for bit and
# without a gap: PCM as PCM, DSD in the DAC's own DSD format or as DoP. A DAC
# without DSD must stay silent.
#
# The clock is this machine's own and the packets have TTL 0. No sound card is
# needed and nothing is heard. Linux only.
#
# usage: test/one_dac_test.sh [IFACE]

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

# run RATE PARTS PPM DSD_RATE [receiver options]
run() {
    rate=$1 parts=$2 ppm=$3 dsd=$4
    shift 4
    rm -f "$tmp"/raw.*
    "$rx/dop-tool" gen "$tmp/a.wav" "$rate" "$parts"
    FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_PPM="$ppm" FAKE_DAC_DSD="$dsd" \
        LD_PRELOAD="$rx/fake-dac.so" "$rx/ravenna-rx" --iface "$iface" --dac x --one-dac "$@" \
        --group 239.69.250.1,239.69.250.2 2> "$tmp/rx.log" &
    pid=$!
    sleep 0.5
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --loopback --unicast-port 5199 \
        "$tmp/a.wav" > "$tmp/tx.log" 2>&1 || true
    sleep 1.5
    kill "$pid"
    wait "$pid" || true
    pid=
}
# is KIND MAX_LOST RECORDING; 0 is the receiver's trial at its start
is() {
    "$rx/dop-tool" check "$tmp/raw.$3" "$1" "$parts" "$rate" "$2" || bad
}
corrected() {
    n=$(grep -c 'putting it right' "$tmp/rx.log" || true)
    if [ "$n" -ge "$1" ]; then echo "  put right in $n silences: ok"; else echo "  put right in $n silences: FAIL"; bad; fi
}
bad() {
    rc=1
    cat "$tmp/tx.log" "$tmp/rx.log"
    ls -l "$tmp"
}

for ppm in 1000 -1000; do
    echo "PCM at 96000 Hz, the DAC's clock off by $ppm ppm"
    run 96000 zpzpzpz "$ppm" 0
    is pcm 0 1
    corrected 2
    echo "DSD64, the same, native"
    run 176400 iiididi "$ppm" 88200
    is native 0 2
    corrected 2
done
echo "DSD256 as DoP"
run 705600 iiidi 0 0 --dsd dop
is dop 0 2
echo "DSD512, native, on a DAC that takes no PCM at that rate"
FAKE_DAC_PCM=768000
export FAKE_DAC_PCM
run 1411200 iiidi 0 705600
is native 0 2
unset FAKE_DAC_PCM
echo "The same with a buffer of 1 MB, as USB DACs have, 1000 ppm off"
FAKE_DAC_BYTES=1048576
export FAKE_DAC_BYTES
run 1411200 iiididi 1000 705600
is native 0 2
corrected 2
unset FAKE_DAC_BYTES
echo "PCM, then DSD at the same rate, and back"
run 176400 zpziiidiizzzp 0 88200
is native 0 2
parts=p
is pcm 0 1
parts=pp                # the numbers go on where the first part ended
is pcm $((2 * rate)) 3
echo "DSD into a DAC that has none"
run 176400 iiidi 0 0
if [ "$(cat "$tmp"/raw.* | tr -d '\000' | wc -c)" -eq 0 ]; then echo "  silent: ok"; else echo "  silent: FAIL"; bad; fi


# The same for a receiver that asks for its own copy, as on Wi-Fi.
from=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')
echo "With --from: PCM at 96000 Hz, the DAC's clock off by 1000 ppm"
run 96000 zpzpzpz 1000 0 --from "$from:5199"
is pcm 0 0
corrected 2
FAKE_DAC_PCM=768000
export FAKE_DAC_PCM
echo "With --from: DSD512, native, on a DAC that takes no PCM at that rate"
run 1411200 iiidi 0 705600 --from "$from:5199"
is native 0 1
unset FAKE_DAC_PCM

if [ "$rc" -eq 0 ]; then echo "one-dac-test: ALL PASS"; else echo "one-dac-test: FAIL"; fi
exit "$rc"
