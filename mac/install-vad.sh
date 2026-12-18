#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-vad.sh — install the AOImmersive virtual audio device (a virtual
# sound card), the driver that gives each room a sound device of its own. Once
# is enough: rooms are added and taken away afterwards without it, by
# "sound-devices rooms" or the page of ravenna_control.py. Safe to run again,
# which installs the newest build and keeps the rooms.
#
# The Mac's sound server is started anew, so all sound stops for a few
# seconds, and programs that were playing may have to be started again.

set -eu

HAL=/Library/Audio/Plug-Ins/HAL
NAME=AOImmersive.driver

here=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<USAGE
usage: sudo $0            install the driver, or a new build of it
       sudo $0 --remove   take it away, and the rooms' devices with it
USAGE
}

die() {
    echo "install-vad.sh: $*" >&2
    exit 1
}

restart_sound() {
    # The sound server is started again by the system.
    killall coreaudiod 2>/dev/null || launchctl kickstart -k system/com.apple.audio.coreaudiod \
        || die "the sound server did not start anew; restart the Mac"
}

action=install
case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    --remove) action=remove ;;
    '') ;;
    *) usage >&2; exit 2 ;;
esac
[ $# -le 1 ] || { usage >&2; exit 2; }
[ "$(uname)" = Darwin ] || die "this is for macOS; on Linux the rooms are made by sender/install-tx.sh"
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ "$action" = remove ]; then
    [ -d "$HAL/$NAME" ] || die "it is not installed"
    rm -rf "${HAL:?}/$NAME"
    restart_sound
    echo "removed"
    exit 0
fi

[ -x "$here/build/$NAME/Contents/MacOS/AOImmersive" ] || die "build it first: mac/build.sh"
# The sound server loads only what is signed; this signature is good for
# this Mac, not for giving the driver to others.
install -d "$HAL"
rm -rf "${HAL:?}/$NAME"
cp -R "$here/build/$NAME" "$HAL/$NAME"
chown -R root:wheel "$HAL/$NAME"
codesign --force --sign - "$HAL/$NAME" || die "could not sign the driver"
restart_sound
echo "installed: $HAL/$NAME"
echo "make a room: $here/build/sound-devices rooms office=7.1.4"
