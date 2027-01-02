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
    # shellcheck disable=SC2086  # options, split on purpose
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --no-announce --loopback --unicast-port 5199 \
        ${TX_OPTS:-} "$tmp/a.wav" > "$tmp/tx.log" 2>&1 || true
    sleep 1.5
    kill "$pid"
    wait "$pid" || true
    pid=
}
# is KIND MAX_LOST RECORDING; 0 is the receiver's trial at its start
is() {
    "$rx/dop-tool" check "$tmp/raw.$3" "$1" "$parts" "$rate" "$2" || bad
}
sent_native() {
    if grep -q 'as it is (native)' "$tmp/tx.log"; then echo "  sent as it is: ok"; else echo "  sent as it is: FAIL"; bad; fi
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

from=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')
for ppm in 1000 -1000; do
    echo "PCM at 96000 Hz, the DAC's clock off by $ppm ppm"
    run 96000 zpzpzpz "$ppm" 0
    is pcm 0 1
    corrected 2
    echo "DSD64, the same, native"
    run 176400 iiididi "$ppm" 88200
    is native 0 1
    corrected 2
done
echo "DSD256 as DoP"
run 705600 iiidi 0 0 --dsd dop
is dop 0 1
echo "DSD512, native, on a DAC that takes no PCM at that rate"
FAKE_DAC_PCM=768000
export FAKE_DAC_PCM
run 1411200 iiidi 0 705600
is native 0 1
unset FAKE_DAC_PCM
echo "The same with a buffer of 1 MB, as USB DACs have, 1000 ppm off"
FAKE_DAC_BYTES=1048576
export FAKE_DAC_BYTES
run 1411200 iiididi 1000 705600
is native 0 1
corrected 2
unset FAKE_DAC_BYTES
echo "PCM, then DSD at the same rate, and back"
run 176400 zpziiidiizzzp 0 88200
is native 0 2
parts=p
is pcm 0 1
parts=pp                # the numbers go on where the first part ended
is pcm $((2 * rate)) 3

# DSD as it is in the packets (dsd_wire.h), which the receiver makes DoP
# again: the same must come out, at every number of bytes in a frame.
TX_OPTS="--dsd-wire native"
export TX_OPTS
for ppm in 1000 -1000; do
    echo "DSD64 sent as it is, the DAC's clock off by $ppm ppm"
    run 176400 iiididi "$ppm" 88200
    is native 0 1
    corrected 2
    sent_native
done
echo "DSD128 sent as it is, to a DAC that takes DoP"
run 352800 iiidi 0 0 --dsd dop
is dop 0 1
sent_native
echo "DSD256 sent as it is"
run 705600 iiidi 0 352800
is native 0 1
sent_native
FAKE_DAC_PCM=768000
export FAKE_DAC_PCM
echo "DSD512 sent as it is, with a buffer of 1 MB, 1000 ppm off"
FAKE_DAC_BYTES=1048576
export FAKE_DAC_BYTES
run 1411200 iiididi 1000 705600
is native 0 1
corrected 2
sent_native
unset FAKE_DAC_BYTES FAKE_DAC_PCM
echo "DSD64 of the 48 kHz family sent as it is"
run 192000 iiidi 0 96000
is native 0 1
sent_native
TX_OPTS="--dsd-wire dop"
echo "Told to send DoP, the sender sends none as it is, also to one that asks"
run 176400 iiidi 0 88200 --from "$from:5199"
is native 0 1
if grep -q 'in the streams as DoP' "$tmp/tx.log"; then echo "  sent as DoP: ok"; else echo "  sent as DoP: FAIL"; bad; fi
unset TX_OPTS

echo "DSD into a DAC that has none"
run 176400 iiidi 0 0
if [ "$(cat "$tmp"/raw.* | tr -d '\000' | wc -c)" -eq 0 ]; then echo "  silent: ok"; else echo "  silent: FAIL"; bad; fi


# The same for a receiver that asks for its own copy, as on Wi-Fi. It says
# that it takes DSD as it is, and gets it so.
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
echo "With --from: DSD64, the DAC's clock off by -1000 ppm"
run 176400 iiididi -1000 88200 --from "$from:5199"
is native 0 1
corrected 2

# A room. Its receivers listen to the streams and say what they take, and the
# sender sends DSD as it is only while all of them take that.
# room PARTS [options of a second receiver]
room() {
    rate=176400 parts=$1
    shift
    rm -f "$tmp"/raw.* "$tmp"/raw2.*
    "$rx/dop-tool" gen "$tmp/a.wav" "$rate" "$parts"
    FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD=88200 LD_PRELOAD="$rx/fake-dac.so" \
        "$rx/ravenna-rx" --iface "$iface" --room onedactest --dac x --one-dac 2> "$tmp/rx.log" &
    pid=$!
    pid2=
    if [ $# -gt 0 ]; then
        FAKE_DAC_OUT="$tmp/notes2" FAKE_DAC_RAW="$tmp/raw2" FAKE_DAC_DSD=88200 LD_PRELOAD="$rx/fake-dac.so" \
            "$rx/ravenna-rx" --iface "$iface" --room onedactest --dac y --one-dac "$@" 2> "$tmp/rx2.log" &
        pid2=$!
    fi
    sleep 0.5
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --no-announce --loopback --unicast-port 5119 \
        --card onedactest --lead-in 6 "$tmp/a.wav" > "$tmp/tx.log" 2>&1 || true
    sleep 1.5
    kill "$pid" $pid2
    wait "$pid" $pid2 || true
    pid=
}
echo "A room whose receiver takes DSD as it is"
room iiididi
is native 0 1
sent_native
echo "A room with one that does not: DoP for both"
room iiididi --dsd-wire dop
is native 0 1
"$rx/dop-tool" check "$tmp/raw2.1" native "$parts" "$rate" 0 || bad
if ! grep -q 'as it is (native)' "$tmp/tx.log" || grep -q 'as DoP from here' "$tmp/tx.log"; then
    echo "  sent as DoP: ok"
else
    echo "  sent as DoP: FAIL"
    bad
fi

if [ "$rc" -eq 0 ]; then echo "one-dac-test: ALL PASS"; else echo "one-dac-test: FAIL"; fi
exit "$rc"
