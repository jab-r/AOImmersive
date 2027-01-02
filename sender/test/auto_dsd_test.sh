#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# auto_dsd_test.sh — a ravenna-rx that resamples, which is how it runs unless
# told otherwise, changes its way when the stream turns to DSD and back when
# it turns to PCM. Alone with its sender's card the DSD must come out bit for
# bit; with a second receiver of the card both must make it anew; a DAC that
# takes no DSD must stay silent.
#
# The clock is this machine's own and the packets have TTL 0. No sound card is
# needed and nothing is heard. Linux only.
#
# usage: test/auto_dsd_test.sh [IFACE]

set -eu

iface="${1:-eth0}"
here=$(cd "$(dirname "$0")/.." && pwd)
tx="$here/build/ravenna-tx"
rx="$here/../receiver/build"
tmp=$(mktemp -d)
pid=
pid2=
rc=0
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$pid$pid2" ] || kill $pid $pid2 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

rate=176400
parts=zpziiidiiiiizzzp          # PCM, DSD64, PCM
from=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')

# play DSD_RATE_OF_DAC HOW... : one receiver, and a second for each further HOW.
# HOW is the options that say where the sound comes from, in one word.
play() {
    dsd=$1
    shift
    rm -f "$tmp"/raw.* "$tmp"/raw2.* "$tmp"/*.log
    "$rx/dop-tool" gen "$tmp/a.wav" "$rate" "$parts"
    # shellcheck disable=SC2086  # options, split on purpose
    FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD="$dsd" LD_PRELOAD="$rx/fake-dac.so" \
        "$rx/ravenna-rx" --dac x $1 2> "$tmp/rx.log" &
    pid=$!
    if [ $# -gt 1 ]; then
        # shellcheck disable=SC2086
        FAKE_DAC_OUT="$tmp/notes2" FAKE_DAC_RAW="$tmp/raw2" FAKE_DAC_DSD="$dsd" FAKE_DAC_PPM=200 \
            LD_PRELOAD="$rx/fake-dac.so" "$rx/ravenna-rx" --dac y $2 2> "$tmp/rx2.log" &
        pid2=$!
    fi
    sleep 0.5
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --no-announce --loopback --unicast-port 5119 \
        --card autodsdtest --lead-in 6 "$tmp/a.wav" > "$tmp/tx.log" 2>&1 || true
    sleep 1.5
    kill $pid $pid2 2>/dev/null || true
    wait $pid $pid2 || true
    pid=
    pid2=
}
bad() {
    rc=1
    cat "$tmp"/*.log
    ls -l "$tmp"
}
# said LOG WORDS WHAT
said() {
    if grep -q "$2" "$tmp/$1"; then echo "  $3: ok"; else echo "  $3: FAIL"; bad; fi
}
# the recording of the DSD: the largest that is neither the first nor the last
dsd_of() {
    ls -S "$tmp"/"$1".* | head -3 | sort | sed -n 2p
}
whole() {
    if grep -q 'underruns=0 restarts=0' "$tmp/$1"; then echo "  without the DAC running out: ok"
    else echo "  without the DAC running out: FAIL"; bad; fi
}

echo "Alone with a sender that it asks: DSD bit for bit, PCM before and after"
play 88200 "--from $from:5119 --group 239.69.250.1,239.69.250.2"
said rx.log 'played bit for bit' "it says so"
"$rx/dop-tool" check "$(dsd_of raw)" native "$parts" "$rate" 0 || bad
if [ "$(find "$tmp" -name 'raw.*' -size +1000k | wc -l)" -ge 3 ]; then echo "  PCM before and after: ok"
else echo "  PCM before and after: FAIL"; bad; fi
whole rx.log

echo "Alone in a room, listening to the streams"
play 88200 "--iface $iface --room autodsdtest"
said rx.log 'played bit for bit' "bit for bit"
"$rx/dop-tool" check "$(dsd_of raw)" native "$parts" "$rate" 0 || bad
whole rx.log

echo "The same to a DAC that takes DoP"
play 0 "--iface $iface --room autodsdtest --dsd dop"
said rx.log 'played bit for bit' "bit for bit"
"$rx/dop-tool" check "$(dsd_of raw)" dop "$parts" "$rate" 0 || bad

echo "Two in a room: both make it anew, in step"
play 88200 "--iface $iface --room autodsdtest" "--iface $iface --room autodsdtest"
said rx.log 'made anew' "the first"
said rx2.log 'made anew' "the second, whose DAC is 200 ppm fast"
whole rx.log
whole rx2.log
for f in "$(dsd_of raw)" "$(dsd_of raw2)"; do
    # DSD and not silence: about as many ones as zeros, and not the idle pattern alone.
    if [ "$(head -c 4000000 "$f" | tail -c 2000000 | tr -d '\151' | wc -c)" -gt 1000000 ]; then echo "  it plays DSD: ok"
    else echo "  it plays DSD: FAIL"; bad; fi
done

echo "One that asks and one that listens: neither is alone"
play 88200 "--room autodsdtest" "--iface $iface --room autodsdtest"
said rx.log 'made anew' "the one that asks"
said rx2.log 'made anew' "the one that listens"

echo "One that starts again in DSD, while the sender still knows of it, is not told of itself"
parts=iiidiii
"$rx/dop-tool" gen "$tmp/a.wav" "$rate" "$parts"
rm -f "$tmp"/raw.* "$tmp"/*.log
"$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --no-announce --loopback --unicast-port 5119 \
    --card autodsdtest --lead-in 3 "$tmp/a.wav" > "$tmp/tx.log" 2>&1 &
txp=$!
sleep 1
"$rx/ravenna-rx" --dac null --from "$from:5119" --group 239.69.250.1,239.69.250.2 2> "$tmp/rx0.log" &
pid=$!
sleep 2
kill -9 $pid
FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD=88200 LD_PRELOAD="$rx/fake-dac.so" \
    "$rx/ravenna-rx" --dac x --from "$from:5119" --group 239.69.250.1,239.69.250.2 2> "$tmp/rx.log" &
pid=$!
wait $txp || true
sleep 1.5
kill $pid 2>/dev/null || true
wait $pid || true
pid=
said rx.log 'played bit for bit' "bit for bit"
if grep -q 'made anew' "$tmp/rx.log"; then echo "  and never made anew: FAIL"; bad; else echo "  and never made anew: ok"; fi
"$rx/dop-tool" check "$(ls -S "$tmp"/raw.* | head -1)" native "$parts" "$rate" 0 || bad

# one_goes DSD_RATE_OF_DAC [OPTIONS]: two in a room, and the second is stopped after 12 s
one_goes() {
    "$rx/dop-tool" gen "$tmp/a.wav" "$rate" "$parts"
    rm -f "$tmp"/raw.* "$tmp"/*.log
    # shellcheck disable=SC2086  # options, split on purpose
    FAKE_DAC_OUT="$tmp/notes" FAKE_DAC_RAW="$tmp/raw" FAKE_DAC_DSD="$1" LD_PRELOAD="$rx/fake-dac.so" \
        "$rx/ravenna-rx" --dac x --iface "$iface" --room autodsdtest ${2:-} 2> "$tmp/rx.log" &
    pid=$!
    "$rx/ravenna-rx" --dac null --iface "$iface" --room autodsdtest 2> "$tmp/rx2.log" &
    pid2=$!
    sleep 0.5
    "$tx" --iface "$iface" --ptp-clock system --group 239.69.250.1 --ttl 0 --no-announce --loopback --unicast-port 5119 \
        --card autodsdtest --lead-in 6 "$tmp/a.wav" > "$tmp/tx.log" 2>&1 &
    txp=$!
    sleep 12
    kill $pid2
    wait $pid2 || true
    pid2=
    wait $txp || true
    sleep 1.5
    kill $pid 2>/dev/null || true
    wait $pid || true
    pid=
    said rx.log 'made anew' "made anew while there were two"
    said rx.log 'no other receiver plays this card any more' "it says that the other is gone"
    if [ "$(grep -c 'played bit for bit' "$tmp/rx.log")" -eq 1 ]; then echo "  and plays bit for bit: ok"
    else echo "  and plays bit for bit: FAIL"; bad; fi
}

echo "Two in a room, and one goes: the other plays bit for bit from the next silence"
parts=zpziiidiiiiiiiiiiiiiiiiiiidiizp
one_goes 88200
whole rx.log

echo "The same to a DAC that takes DoP: it stays in DSD while it changes over"
one_goes 0 "--dsd dop"
# Quiet PCM takes such a DAC out of DSD, and is 2.5 s without music: only where the DSD ends.
n=$(grep -c 'of quiet PCM' "$tmp/rx.log" || true)
if [ "$n" -eq 1 ]; then echo "  and is taken out of DSD once, where the DSD ends: ok"
else echo "  and is taken out of DSD once, where the DSD ends: FAIL ($n times)"; bad; fi
parts=zpziiidiiiiizzzp

echo "No room: it cannot know that it is alone, and makes it anew"
play 88200 "--iface $iface --group 239.69.250.1,239.69.250.2"
said rx.log 'made anew' "made anew"
whole rx.log

echo "A DAC that takes no DSD"
parts=iiidi
play 0 "--from $from:5119 --group 239.69.250.1,239.69.250.2"
said rx.log 'has no DSD format' "it says so"
# Silence from the resampler is its dither: no sample beyond one step of 24 bits.
if [ "$(cat "$tmp"/raw.* | tr -d '\000\001\377' | wc -c)" -eq 0 ]; then echo "  silent: ok"; else echo "  silent: FAIL"; bad; fi

[ "$rc" -eq 0 ] && echo "auto-dsd-test: ALL PASS"
exit "$rc"
