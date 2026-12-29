#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-player.sh — the web player, now and at every boot: a page on which
# music is chosen, played into a sound card of sender/install-tx.sh. Safe to
# run again: it installs the newest build and keeps the settings in
# /etc/aoimmersive unless folders are given. See docs/player.md.

set -eu

DIR=/etc/aoimmersive
CONF=$DIR/ravenna-player.conf
UNIT=/etc/systemd/system/ravenna-player.service
BIN=/usr/local/bin
SHARE=/usr/local/share/aoimmersive/player
LIB=/usr/local/lib/aoimmersive
ROOMS=/etc/systemd/system/aoimmersive-rooms

here=$(cd "$(dirname "$0")" && pwd)
play="$here/../sender/build/ravenna-play"

usage() {
    cat <<EOF
usage: sudo $0 [--card NAME] [--port N] [--user NAME] [--create-rooms] [--upnp] FOLDER...
       sudo $0              again, to install a newer build
       sudo $0 --upnp       the same, and turn that on; --no-upnp turns it off
       sudo $0 --remove     undo all of it

FOLDER      where the music is; several may be given
--card      the sound card to play into (default: ravenna)
--port      of the web page (default: 8090)
--user      the account the player runs as, which must be able to read the
            music (default: the one that calls sudo)
--create-rooms
            let the page make a room that receivers ask for and this machine
            does not have: a helper that runs as root, and that only the
            player can ask, for that one thing
--upnp      each room is a UPnP renderer, so that apps on the network can
            play to it; whoever is on the network can then (default: off)
EOF
}

die() {
    echo "install-player.sh: $*" >&2
    exit 1
}

card=ravenna
port=8090
user=${SUDO_USER:-}
remove=0
rooms=0
upnp=
while [ $# -gt 0 ]; do
    case "$1" in
        --card) [ $# -ge 2 ] || { usage >&2; exit 2; }; card=$2; shift 2 ;;
        --port) [ $# -ge 2 ] || { usage >&2; exit 2; }; port=$2; shift 2 ;;
        --user) [ $# -ge 2 ] || { usage >&2; exit 2; }; user=$2; shift 2 ;;
        --remove) remove=1; shift ;;
        --create-rooms) rooms=1; shift ;;
        --upnp) upnp=on; shift ;;
        --no-upnp) upnp=off; shift ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        -*) usage >&2; exit 2 ;;
        *) break ;;
    esac
done
[ "$(id -u)" -eq 0 ] || die "run it with sudo"

if [ "$remove" -eq 1 ]; then
    systemctl disable --now ravenna-player.service aoimmersive-rooms.socket 2>/dev/null || true
    rm -f "$UNIT" "$CONF" "$BIN/ravenna-player" "$BIN/ravenna-play" "$SHARE/index.html" "$SHARE/upnp_renderer.py"
    rm -rf "$SHARE/__pycache__"
    rm -f "$ROOMS.socket" "$ROOMS@.service" "$LIB/room-helper" /run/aoimmersive-rooms.sock
    rmdir "$SHARE" "${SHARE%/*}" "$LIB" "$DIR" 2>/dev/null || true
    rm -rf /var/cache/aoimmersive-player
    systemctl daemon-reload
    echo "removed: the web player"
    exit 0
fi

# Everything that can be wrong, before anything is changed.
[ -x "$play" ] || die "build it first: make -C sender"
command -v python3 >/dev/null || die "python3 is missing: sudo apt install python3"
python3 -c 'import sys; sys.exit(sys.version_info < (3, 8))' || die "python3 is older than 3.8"
if [ $# -gt 0 ]; then
    case "$port" in ''|*[!0-9]*) die "--port takes a number" ;; esac
    case "$card" in ''|*[!A-Za-z0-9_]*) die "--card takes the name of a sound card" ;; esac
    [ -n "$user" ] && [ "$user" != root ] || die "say which account can read the music: --user NAME"
    id "$user" >/dev/null 2>&1 || die "no account $user"
    for f in "$@"; do
        case "$f" in /*) ;; *) die "$f: give the whole path, from /" ;; esac
        case "$f" in *"
"*) die "a folder's name has a line break in it" ;; esac
        [ -d "$f" ] || die "$f is not a folder"
        runuser -u "$user" -- test -r "$f" -a -x "$f" || die "$user cannot read $f"
    done
    [ -e "/proc/asound/$card" ] \
        || echo "install-player.sh: there is no sound card $card yet; sender/install-tx.sh makes it" >&2
elif [ ! -e "$CONF" ] || [ ! -e "$UNIT" ]; then
    usage >&2
    exit 2
fi

install -d "$DIR" "$SHARE"
install -m 0755 "$play" "$BIN/ravenna-play"
install -m 0755 "$here/ravenna_player.py" "$BIN/ravenna-player"
install -m 0644 "$here/index.html" "$SHARE/index.html"
install -m 0644 "$here/upnp_renderer.py" "$SHARE/upnp_renderer.py"
if [ $# -gt 0 ]; then
    {
        echo "# Settings of the web player: an option of ravenna-player and its value on"
        echo "# each line; see docs/player.md. After a change:"
        echo "#   sudo systemctl restart ravenna-player"
        echo "--card $card"
        echo "--port $port"
        for f in "$@"; do echo "--music $f"; done
    } > "$CONF"
    [ -n "$upnp" ] || upnp=off
    sed "s|@USER@|$user|" "$here/ravenna-player.service" > "$UNIT"
    if [ "$rooms" -eq 1 ]; then
        sed "s|@USER@|$user|" "$here/aoimmersive-rooms.socket" > "$ROOMS.socket"
    else
        systemctl disable --now aoimmersive-rooms.socket 2>/dev/null || true
        rm -f "$ROOMS.socket" "$ROOMS@.service" "$LIB/room-helper"
    fi
fi
if [ $# -eq 0 ]; then
    # The service file of this version, for the account it had.
    user=$(sed -n 's/^User=//p' "$UNIT")
    [ -n "$user" ] || die "$UNIT names no account; give the folders again"
    sed "s|@USER@|$user|" "$here/ravenna-player.service" > "$UNIT"
fi
# The rooms as UPnP renderers: as it was, unless it is said now.
if [ -n "$upnp" ]; then
    sed '/^--upnp /d' "$CONF" > "$CONF.new"
    [ "$upnp" = off ] || echo "--upnp on" >> "$CONF.new"
    mv "$CONF.new" "$CONF"
fi
# The helper, if it was asked for now or before.
if [ -e "$ROOMS.socket" ]; then
    install -d "$LIB"
    install -m 0755 "$here/room-helper.sh" "$LIB/room-helper"
    install -m 0644 "$here/aoimmersive-rooms@.service" "$ROOMS@.service"
    [ -x "$LIB/sender/install-tx.sh" ] \
        || echo "install-player.sh: to make rooms, run sender/install-tx.sh once more: it leaves a copy of itself for that" >&2
fi
systemctl daemon-reload
if [ -e "$ROOMS.socket" ]; then
    systemctl enable aoimmersive-rooms.socket
    systemctl restart aoimmersive-rooms.socket
fi
systemctl enable ravenna-player.service
systemctl restart ravenna-player.service

port=$(sed -n 's/^--port //p' "$CONF")
echo "the web player is at http://$(hostname):${port:-8090}"
if grep -q '^--upnp on$' "$CONF"; then
    echo "apps on the network can play to the rooms by UPnP (ports 1900/udp and 8092/tcp)"
fi
echo "it shows what it does with: journalctl -u ravenna-player"
