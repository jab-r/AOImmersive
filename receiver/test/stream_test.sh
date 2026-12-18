#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# stream_test.sh — run ravenna-rx against real RTP streams on this machine and
# check every sample it hands to ALSA. ALSA's "file" device records instead of
# playing, so no sound card is needed. Linux only.
#
# The packets have TTL 0 and do not leave the machine.
#
# usage: test/stream_test.sh [IFACE [LINK_OFFSET_MS]]
#
# The link offset is large by default because an ordinary or virtual machine
# may pause the test sender for tens of milliseconds, which at a small offset
# rightly counts as missing audio. ALSA's null device holds no audio, so at a
# large offset the receiver's log shows restarts that a real DAC would not
# cause; they do not change what is recorded.

set -eu

iface="${1:-eth0}"
offset="${2:-200}"
seconds=6
build=$(cd "$(dirname "$0")/../build" && pwd)
addr=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')
tmp=$(mktemp -d)
pids=
# shellcheck disable=SC2317  # called by trap
cleanup() {
    for p in $pids; do kill "$p" 2>/dev/null || true; done
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM
fails=0

for i in 1 2; do
    cat >> "$tmp/asound.conf" <<EOF
pcm.rec$i {
    type file
    slave.pcm null
    file "$tmp/rec$i.raw"
    format raw
}
EOF
done
export ALSA_CONFIG_PATH="/usr/share/alsa/alsa.conf:$tmp/asound.conf"

# start N GROUPS [OPTIONS...]: a receiver recording to rec N
start() {
    rm -f "$tmp/rec$1.raw"
    n=$1
    groups=$2
    shift 2
    "$build/ravenna-rx" --iface "$iface" --dac "rec$n" --group "$groups" --rate 48000 --sync none \
        --link-offset-ms "$offset" --latency-us $((offset * 2000)) "$@" \
        2> "$tmp/rx$n.log" &
    pids="$pids $!"
}

# said N WORDS: receiver N's log has a line with them
said() {
    grep -q "$2" "$tmp/rx$1.log" && return 0
    echo "  receiver $1 did not say: $2"
    fails=$((fails + 1))
    cat "$tmp/rx$1.log"
}

# unsaid N WORDS: it has none
unsaid() {
    grep "$2" "$tmp/rx$1.log" || return 0
    echo "  receiver $1 should not have said that"
    fails=$((fails + 1))
}

# stop: let the receivers finish and write their files
stop() {
    sleep 1
    for p in $pids; do kill "$p"; wait "$p" || true; done
    pids=
}

# check N ARGS...: what receiver N recorded
check() {
    n=$1
    shift
    "$build/stream-tool" check "$tmp/rec$n.raw" "$tmp/ts" "$seconds" "$@" || {
        fails=$((fails + 1))
        cat "$tmp/rx$n.log"
    }
}

g=239.69.251
echo "two streams into one stereo DAC"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts"
stop
check 1 0 1

echo "channels swapped, and a second receiver with one stream on both sides"
start 1 "$g.2,$g.1"
start 2 "$g.3,$g.3"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 3 "$seconds" "$tmp/ts"
stop
check 1 1 0
check 2 2 2

echo "every 100th packet of the second stream lost"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 100
stop
lost=$((seconds * 10 * 48))
check 1 0 1 missing 1 "$lost" "$lost"

echo "the second stream stops for two seconds"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 0 1
stop
check 1 0 1 missing 1 $((2000 * 48)) $((2003 * 48))
grep 'arriving' "$tmp/rx1.log" | sed 's/^/  /'

echo "eight streams"
start 1 "$g.1,$g.2,$g.3,$g.4,$g.5,$g.6,$g.7,$g.8"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 8 "$seconds" "$tmp/ts"
stop
check 1 0 1 2 3 4 5 6 7

echo "one mono stream, as before"
start 1 "$g.1"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 1 "$seconds" "$tmp/ts"
stop
check 1 0

# Every packet twice (SMPTE ST 2022-7). The copies go where a receiver looks
# for them without being told: the second number of the group one higher.
c=239.70.251

echo "two copies: one loses 1 %, the other 3 %, never the same packet"
start 1 "$g.1,$g.2"
start 2 "$g.1,$g.2" --single
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 100 0 "$c.1" 100 0
stop
check 1 0 1
said 1 'copies of the streams are arriving too'
grep 'two ways' "$tmp/rx1.log" | sed 's/^/  /'
echo "  and a receiver that does not look for copies"
check 2 0 1 missing 1 "$lost" "$lost"
unsaid 2 'copies'

echo "the copies come 8 ms later"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 100 0 "$c.1" 100 8
stop
check 1 0 1

echo "the copies come 30 ms later: too late for one receiver, not for one with --skew-ms 40"
start 1 "$g.1,$g.2"
start 2 "$g.1,$g.2" --skew-ms 40
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 100 0 "$c.1" 100 30
stop
check 1 0 1 missing 1 "$lost" "$lost"
check 2 0 1

echo "the second stream stops for two seconds, its copy does not"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 0 1 "$c.1" 0 0
stop
check 1 0 1

echo "another stream where the copies would be"
start 1 "$g.1,$g.2"
sleep 0.5
"$build/stream-tool" send "$addr" "$g.1" 2 "$seconds" "$tmp/ts" 100 0 "$c.1" 0 0 other
stop
check 1 0 1 missing 1 "$lost" "$lost"
unsaid 1 'copies of the streams are arriving'
grep 'stopping' "$tmp/rx1.log" | sed 's/^/  /'

echo "only the copies arrive, where --group2 says"
start 1 "$g.1,$g.2" --group2 "239.71.251.1,239.71.251.2"
sleep 0.5
"$build/stream-tool" send "$addr" 239.69.250.1 2 "$seconds" "$tmp/ts" 0 0 239.71.251.1 0 0
stop
check 1 0 1
said 1 'only the copies are arriving'

if [ "$fails" -eq 0 ]; then echo "stream-test: ALL PASS"; else echo "stream-test: FAIL"; fi
exit "$fails"
