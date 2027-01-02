#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# phase_test.sh — are several receivers heard at the same instant? One sender,
# and receivers with pretend DACs on different crystals:
#   ptp    the reference, on the system's CLOCK_TAI like the sender
#   wifi   with --from, behind a link that delivers in bursts, as Wi-Fi does
#   lost   on CLOCK_TAI until that goes wrong after 40 s
#
# Linux, as root: makes a network namespace and two virtual interfaces, and
# removes them again. Nothing leaves the machine.
#
# usage: test/phase_test.sh [SECONDS [LONGEST_WAIT]]
#   LONGEST_WAIT   how long that link may hold packets back, default 10ms

set -eu

seconds="${1:-150}"
longest="${2:-10ms}"
here=$(cd "$(dirname "$0")/.." && pwd)
tx="$here/build/ravenna-tx"
rx="$here/../receiver/build"
ns="aoi$$"
tmp=$(mktemp -d)
pids=
# shellcheck disable=SC2317  # called by trap
cleanup() {
    for p in $pids; do kill "$p" 2>/dev/null || true; done
    ip link del aoi0 2>/dev/null || true
    ip netns del "$ns" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

ip netns add "$ns"
ip link add aoi0 type veth peer name aoi1 netns "$ns"
ip addr add 10.77.0.1/24 dev aoi0
ip link set aoi0 up
ip netns exec "$ns" ip addr add 10.77.0.2/24 dev aoi1
ip netns exec "$ns" ip link set aoi1 up
# 1 ms each way, and the way to the receiver opens only now and then.
tc qdisc add dev aoi0 root netem delay 1ms slot 50us "$longest" limit 100000
ip netns exec "$ns" tc qdisc add dev aoi1 root netem delay 1ms limit 100000

"$rx/phase-tool" gen "$tmp/pulses.wav" 2 48000 "$seconds"
groups=239.69.253.1,239.69.253.2

FAKE_DAC_OUT="$tmp/ptp" FAKE_DAC_PPM=-25 LD_PRELOAD="$rx/fake-dac.so" \
    "$rx/ravenna-rx" --iface aoi0 --dac x --group "$groups" --clock ptp \
    --link-offset-ms 100 2> "$tmp/ptp.log" &
pids="$pids $!"
FAKE_DAC_OUT="$tmp/lost" FAKE_DAC_PPM=10 FAKE_TAI_AFTER_S=40 FAKE_TAI_PPM=50 FAKE_TAI_STEP_MS="${STEP_MS:-0}" \
    LD_PRELOAD="$rx/fake-dac.so" \
    "$rx/ravenna-rx" --iface aoi0 --dac x --group "$groups" \
    --link-offset-ms 100 2> "$tmp/lost.log" &
pids="$pids $!"
FAKE_DAC_OUT="$tmp/wifi" FAKE_DAC_PPM=40 LD_PRELOAD="$rx/fake-dac.so" \
    ip netns exec "$ns" "$rx/ravenna-rx" --from 10.77.0.1 --dac x --group "$groups" \
    2> "$tmp/wifi.log" &
pids="$pids $!"
sleep 0.5
"$tx" --iface aoi0 --ptp-clock system --group 239.69.253.1 --ttl 0 --no-announce --loopback --unicast \
    "$tmp/pulses.wav" > "$tmp/tx.log" 2>&1 || true
sleep 1
for p in $pids; do kill "$p" || true; wait "$p" || true; done
pids=

rc=0
echo "wifi against ptp"
"$rx/phase-tool" compare "$tmp/ptp" "$tmp/wifi" 40 1000 || rc=1
echo "lost against ptp"
"$rx/phase-tool" compare "$tmp/ptp" "$tmp/lost" 25 1500 || rc=1
if [ "$rc" -ne 0 ] || [ -n "${VERBOSE:-}" ]; then
    for l in tx ptp wifi lost; do echo "--- $l"; cat "$tmp/$l.log"; done
fi
exit "$rc"
