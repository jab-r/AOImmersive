#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# ttl0_test.sh — does --ttl 0 keep the packets on this machine? ravenna-tx
# sends to groups that no program here has joined. That is when Linux would
# send a packet with TTL 0 out of the interface all the same (rtp_out.c), so
# the interface's own count of packets sent must not rise by what the sender
# sent: with --loopback, as the tests here send, and without. Linux only.
#
# Whatever else the machine sends from the interface is counted too, at the
# rate it had just before, so the interface should be quiet meanwhile.
#
# If this fails the packets did go out: two streams for a few seconds.
#
# usage: test/ttl0_test.sh [IFACE]
set -eu

iface="${1:-eth0}"
group=239.69.254.1
seconds=3

build=$(cd "$(dirname "$0")/../build" && pwd)
count="/sys/class/net/$iface/statistics/tx_packets"
[ -r "$count" ] || {
    echo "ttl0-test: $iface has no count of packets sent ($count)"
    exit 1
}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

"$build/rtp-check" gen "$tmp/noise.wav" 2 48000 "$seconds" 24

before=$(cat "$count")
sleep 3
own=$(( ($(cat "$count") - before) / 3 ))

rc=0
for loopback in --loopback ""; do
    before=$(cat "$count")
    began=$(date +%s)
    # shellcheck disable=SC2086  # $loopback is one word or none
    "$build/ravenna-tx" --iface "$iface" --ptp-clock system --group "$group" --ttl 0 --no-announce $loopback \
        "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 || {
        cat "$tmp/tx.log"
        exit 1
    }
    left=$(( $(cat "$count") - before ))
    took=$(( $(date +%s) - began + 1 ))
    sent=$(sed -n 's/.*done: packets=\([0-9]*\) .*/\1/p' "$tmp/tx.log")
    sent=$(( ${sent:-0} * 2 ))
    others=$(( own * took ))
    if [ "$sent" -lt 1000 ]; then
        echo "  FAIL: the sender sent $sent packets, too few to tell"
        rc=1
    elif [ $(( left - others )) -lt $(( sent / 10 )) ]; then
        echo "  ${loopback:-without --loopback}: $sent packets sent, and $iface sent $left in that time," \
            "of which about $others are the machine's own: ok"
    else
        echo "  FAIL ${loopback:-without --loopback}: $sent packets sent, and $iface sent $left in that time," \
            "of which about $others are the machine's own: they left the machine"
        rc=1
    fi
done
[ "$rc" = 0 ] && echo "ttl0-test: ALL PASS"
exit "$rc"
