#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# input_test.sh — aplay plays files of different rates into the loopback card
# that ../install-tx.sh sets up, ravenna-tx --input sends them, and
# ../receiver's ravenna-rx records them. Every sample is compared. Each file
# begins with 0.3 seconds of silence, because ravenna-tx misses the first few
# milliseconds that a program plays.
#
# The clock is this machine's own and the packets have TTL 0. Linux only, and
# nothing else may use the card.
#
# usage: test/input_test.sh [IFACE [RATE...]]

set -eu

iface="${1:-eth0}"
[ $# -eq 0 ] || shift
[ $# -gt 0 ] || set -- 44100 48000 384000 96000 768000 176400 705600 88200 352800 192000
card="${CARD:-ravenna}"
seconds=4
channels=2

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

cat > "$tmp/record" <<EOC
#!/bin/sh
t=\$(mktemp "$tmp/part.XXXXXX")
cat > "\$t"
[ -s "\$t" ] && mv "\$t" "$tmp/rec.\$(ls "$tmp" | grep -c '^rec[.]')"
EOC
chmod +x "$tmp/record"
cat > "$tmp/asound.conf" <<EOC
pcm.rec {
    type file
    slave.pcm null
    file "|$tmp/record"
    format raw
}
EOC

# 24 bits in three bytes and in four, as programs like it.
i=0
for r in "$@"; do
    "$tx/rtp-check" gen "$tmp/a.wav" "$channels" "$r" "$seconds" 24
    sox -D "$tmp/a.wav" -b $((24 + i % 2 * 8)) "$tmp/in.$i.wav" pad 0.3 0
    i=$((i + 1))
done
ALSA_CONFIG_PATH="/usr/share/alsa/alsa.conf:$tmp/asound.conf" \
    "$rx/ravenna-rx" --iface "$iface" --dac rec --group 239.69.251.1,239.69.251.2 \
    --sync none --link-offset-ms 200 --latency-us 400000 2> "$tmp/rx.log" &
pids=$!
"$tx/ravenna-tx" --iface "$iface" --ptp-clock system --group 239.69.251.1 --ttl 0 --no-announce --loopback \
    --layout stereo --input "$card" > "$tmp/tx.log" 2>&1 &
pids="$! $pids"
sleep 1
i=0
for r in "$@"; do
    aplay -q -D "hw:$card,0" "$tmp/in.$i.wav"
    i=$((i + 1))
    # Every other time the next one follows at once, and is heard later by
    # the length of the pause, which needs time to be worked off.
    [ $((i % 2)) -eq 1 ] || sleep 6
done
sleep 6
# shellcheck disable=SC2086
kill $pids
wait || true
pids=

rc=0
n=0
for r in "$@"; do
    echo "$r Hz:"
    "$tx/rtp-check" rec "$tmp/rec.$n" "$channels" $((r * seconds)) || rc=1
    n=$((n + 1))
done
grep '^ravenna-tx: done' "$tmp/tx.log" || rc=1
if [ "$rc" -eq 0 ]; then echo "input-test: ALL PASS"; else
    cat "$tmp/tx.log" "$tmp/rx.log"
    ls -l "$tmp"
    echo "input-test: FAIL"
fi
exit "$rc"
