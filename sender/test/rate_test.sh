#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# rate_test.sh — ravenna-tx plays files of different sample rates into
# ../receiver's ravenna-rx, which has to follow. Each time it opens its DAC
# it records to a new file, and every sample is compared.
#
# The clock is this machine's own and the packets have TTL 0. Linux only.
# FROM=1 has the receiver ask for its own copy (--from, --unicast).
#
# usage: [FROM=1] test/rate_test.sh [IFACE [RATE...]]

set -eu

iface="${1:-eth0}"
[ $# -eq 0 ] || shift
[ $# -gt 0 ] || set -- 44100 48000 48000 384000 88200 768000 192000 44100 705600 352800 96000 176400
seconds=3
channels=2

here=$(cd "$(dirname "$0")/.." && pwd)
tx="$here/build"
rx="$here/../receiver/build"
tmp=$(mktemp -d)
pid=
# shellcheck disable=SC2317  # called by trap
cleanup() {
    [ -z "$pid" ] || kill "$pid" 2>/dev/null || true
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
export ALSA_CONFIG_PATH="/usr/share/alsa/alsa.conf:$tmp/asound.conf"

i=0
for r in "$@"; do
    "$tx/rtp-check" gen "$tmp/$(printf %02d $i)-$r.wav" "$channels" "$r" "$seconds" 24
    i=$((i + 1))
done
addr=$(ip -4 -o addr show dev "$iface" | awk '{ sub(/\/.*/, "", $4); print $4; exit }')
"$rx/ravenna-rx" ${FROM:+--from "$addr"} --iface "$iface" --dac rec --group 239.69.253.1,239.69.253.2 \
    --sync none --link-offset-ms 200 --latency-us 400000 2> "$tmp/rx.log" &
pid=$!
sleep 0.5
"$tx/ravenna-tx" --iface "$iface" --ptp-clock system ${FROM:+--unicast} \
    --group 239.69.253.1 --ttl 0 --no-announce --loopback "$tmp" > "$tmp/tx.log" 2>&1 || true
sleep 1
kill "$pid"
wait "$pid" || true
pid=

rc=0
n=0
last=
run=0
check() {       # the recording of `run` files at rate `last`
    echo "$last Hz, $run file(s):"
    # Each file holds the same noise, so only a single one can be compared.
    if [ "$run" -gt 1 ]; then
        have=$(($(wc -c < "$tmp/rec.$n") / channels / 3))
        [ "$have" -ge $((last * seconds * run)) ] || { echo "  only $have frames: FAIL"; rc=1; }
    else
        "$tx/rtp-check" rec "$tmp/rec.$n" "$channels" $((last * seconds)) || rc=1
    fi
    n=$((n + 1))
}
for r in "$@"; do
    if [ "$r" != "$last" ]; then
        [ -z "$last" ] || check
        last=$r
        run=0
    fi
    run=$((run + 1))
done
check
grep '^ravenna-tx: done' "$tmp/tx.log" || rc=1
[ "$rc" -eq 0 ] || { cat "$tmp/tx.log"; cat "$tmp/rx.log"; ls -l "$tmp"; }
if [ "$rc" -eq 0 ]; then echo "rate-test: ALL PASS"; else echo "rate-test: FAIL"; fi
exit "$rc"
