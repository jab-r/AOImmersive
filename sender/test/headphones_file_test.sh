#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# headphones_file_test.sh — does a sender follow the web player's choice for
# a stereo room (--headphones-file)? An album of 12 channels is sent to a
# stereo room, and the two streams are compared with what the renderer, or the
# fold, gives off line. Then the file is changed under a sender that runs,
# which has to end for its service to start it anew, and only then.
#
# Needs a ravenna-tx that was built with the renderer (docs/headphones.md).
# As linux_stream_test.sh: real streams with a pretend PTP clock and TTL 0.
#
# usage: test/headphones_file_test.sh [IFACE]
set -eu

iface="${1:-eth0}"
group=239.69.250.33
rate=48000
seconds=6
ppm=20

build=$(cd "$(dirname "$0")/../build" && pwd)
tmp=$(mktemp -d)
tx=
cleanup() {
    [ -z "$tx" ] || kill "$tx" 2>/dev/null || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

rc=0
ok() { echo "  $1: ok"; }
bad() {
    echo "  FAIL $1"
    rc=1
}

# What the file is made to say, as the player writes it: all at once.
say() {
    printf '%s' "$1" > "$tmp/said.new"
    mv "$tmp/said.new" "$tmp/said"
}

# Always started with &: the shell that runs it becomes the sender, so that $!
# is the sender itself and it can be stopped.
sender() {
    TEST_PPM="$ppm"
    LD_PRELOAD="$build/clock-shim.so"
    export TEST_PPM LD_PRELOAD
    exec "$build/ravenna-tx" --iface "$iface" --ptp-clock /dev/null \
        --group "$group" --ttl 0 --no-announce --loopback --headphones-file "$tmp/said" "$@"
}

# The streams of a sender that plays the album once, against what they should be.
streams() {
    what=$1
    want=$2
    secs=$3
    sender --layout stereo "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 &
    tx=$!
    if "$build/rtp-check" run "$iface" "$group" 2 "$rate" "$secs" "$ppm" "$want" > "$tmp/check.log"; then
        ok "$what: $(sed -n 's/.* samples: \(wrong samples [0-9]*\),.*/\1/p' "$tmp/check.log")"
    else
        cat "$tmp/check.log"
        bad "$what"
    fi
    wait "$tx" || bad "$what: the sender ended with an error"
    tx=
}

# Whether the sender that runs has ended within $1 seconds.
ended() {
    i=0
    while [ "$i" -lt $(( $1 * 10 )) ]; do
        kill -0 "$tx" 2>/dev/null || return 0
        sleep 0.1
        i=$(( i + 1 ))
    done
    return 1
}

# 7.1.4, and the file says so: a fold goes by the names of the speakers.
"$build/rtp-check" gen "$tmp/noise.wav" 12 "$rate" "$seconds" 24 0x2D63F
printf 'layout: stereo\nbinaural: ambient\n' > "$tmp/ears.conf"
printf 'layout: stereo\n' > "$tmp/fold.conf"
"$build/audio-dump" mix "$tmp/ears.conf" stereo 0 "$tmp/noise.wav" > "$tmp/ears.raw" 2> "$tmp/dump.log" || {
    cat "$tmp/dump.log"
    exit 1
}
"$build/audio-dump" mix "$tmp/fold.conf" stereo 0 "$tmp/noise.wav" > "$tmp/fold.raw" 2> "$tmp/dump.log" || {
    cat "$tmp/dump.log"
    exit 1
}

say 'ambient
'
streams "the file says ambient: rendered for headphones" "$tmp/ears.raw" $(( seconds + 1 ))
grep -q "rendered for headphones, ambient ($tmp/said)" "$tmp/tx.log" || bad "and the sender says where it has that from"

say ''
streams "an empty file: folded down" "$tmp/fold.raw" "$seconds"
rm -f "$tmp/said"
streams "no file: folded down" "$tmp/fold.raw" "$seconds"
say 'loud
'
streams "another word in it: folded down" "$tmp/fold.raw" "$seconds"

# A sender that runs, and the file says another choice.
for to in 'direct
' ''; do
    say 'ambient
'
    sender --layout stereo --loop "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 &
    tx=$!
    sleep 3
    # The same words again, and a file that is away for a moment, are no change.
    say 'ambient
'
    rm -f "$tmp/said"
    say 'ambient
'
    if ended 1; then
        bad "the same choice written again ended the sender"
        wait "$tx" || true
        tx=
        continue
    fi
    say "$to"
    if ended 3 && wait "$tx"; then
        ok "the file now says '$(printf '%s' "$to" | tr -d '\n')': the sender ends, without an error"
    else
        bad "the file now says '$(printf '%s' "$to" | tr -d '\n')': the sender did not end, or ended with an error"
        kill "$tx" 2>/dev/null || true
        wait "$tx" 2>/dev/null || true
    fi
    tx=
    grep -q "are now to be .*; ending, to be started anew" "$tmp/tx.log" || bad "and says why"
done

# Where the choice cannot hold it is not followed, and the sender says so once.
printf 'layout: stereo\nbinaural: direct\n' > "$tmp/own.conf"
for how in "--layout 5.1|headphones are a stereo room" "--room $tmp/own.conf|the room file says binaural itself"; do
    say 'ambient
'
    # shellcheck disable=SC2086  # the options are words
    sender ${how%%|*} --loop "$tmp/noise.wav" > "$tmp/tx.log" 2>&1 &
    tx=$!
    sleep 2
    say ''
    if ended 1; then
        bad "${how%%|*}: the sender ended at a change of a file that it does not follow"
    elif [ "$(grep -c "says ambient, for headphones, but ${how##*|}; it is not followed" "$tmp/tx.log")" = 1 ]; then
        ok "${how%% *}: not followed, and said once"
    else
        cat "$tmp/tx.log"
        bad "${how%%|*}: the sender does not say that it does not follow the file"
    fi
    kill "$tx" 2>/dev/null || true
    wait "$tx" 2>/dev/null || true
    tx=
done

# A sender of an input that is given no layout is a stereo room too, as a sound
# card's is: it has to start with the choice, and stay. The input here is a
# play socket, which needs no sound card.
say 'ambient
'
sender --play-socket "$tmp/play.sock" > "$tmp/tx.log" 2>&1 &
tx=$!
if ended 2; then
    cat "$tmp/tx.log"
    bad "an input and no --layout: the sender ended"
elif grep -q "rendered for headphones, ambient ($tmp/said)" "$tmp/tx.log"; then
    ok "an input and no --layout: it starts, for headphones"
else
    cat "$tmp/tx.log"
    bad "an input and no --layout: the sender does not say that it renders"
fi
kill "$tx" 2>/dev/null || true
wait "$tx" 2>/dev/null || true
tx=

[ "$rc" = 0 ] && echo "headphones-file-test: ALL PASS"
exit "$rc"
