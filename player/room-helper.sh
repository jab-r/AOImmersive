#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# room-helper — makes a room when the web player asks for one: a sound card
# and its sender, as "install-tx.sh --card NAME IFACE --layout LAYOUT
# --unicast" does. It runs as root, started by systemd for each connection to
# a socket that only the player's account can open, and does this one thing:
# it reads one line, "create NAME LAYOUT", and answers "ok" or "error: why".
# install-player.sh --create-rooms installs it. See docs/player.md.

set -eu

LIB=/usr/local/lib/aoimmersive
DIR=/etc/aoimmersive

no() {
    echo "error: $*"
    exit 0
}

IFS= read -r line || line=
set -f
# shellcheck disable=SC2086  # split into words; nothing in it is expanded
set -- $line
set +f
[ $# -eq 3 ] && [ "$1" = create ] || no "not understood"
name=$2
layout=$3
case "$name" in
    [a-z]*) ;;
    *) no "a room's name begins with a small letter" ;;
esac
case "$name" in *[!a-z0-9]*) no "a room's name has only small letters and digits" ;; esac
[ "${#name}" -le 15 ] || no "a room's name has 15 letters at most"
case "$layout" in
    stereo|quad|5.1|7.1|7.1.4|7.1.6|9.1.6) ;;
    *) no "no such layout" ;;
esac
[ ! -e "$DIR/ravenna-tx-$name.conf" ] || no "there is a room $name already"
[ -x "$LIB/sender/install-tx.sh" ] || no "run sender/install-tx.sh once more, which leaves a copy of itself for this"
# On the network of the rooms there are.
iface=$(cat "$DIR"/ravenna-tx-*.conf 2>/dev/null | sed -n 's/^IFACE=//p' | head -n 1)
[ -n "$iface" ] || no "make the first room with sender/install-tx.sh, which says on which network to send"

exec 9> /run/aoimmersive-rooms.lock
flock -n 9 || no "another room is being made"
if said=$("$LIB/sender/install-tx.sh" --card "$name" "$iface" --layout "$layout" --unicast 2>&1 9>&-); then
    echo "ok"
else
    printf '%s\n' "$said" >&2
    # Its last complaint says why.
    no "$(printf '%s\n' "$said" | grep '^install-tx.sh: ' | tail -n 1 | sed 's/^install-tx.sh: //' | grep . \
          || echo "install-tx.sh failed; see journalctl -u 'aoimmersive-rooms@*'")"
fi
