#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install.sh — add a virtual sound card named "ravenna", now and at every
# boot. What programs play into it, `ravenna-tx --input ravenna` sends.

set -eu

NAME=aoimmersive-aloop
VERSION=6.12.2
SRC=/usr/src/$NAME-$VERSION
OPTIONS=/etc/modprobe.d/aoimmersive-loopback.conf
LOAD=/etc/modules-load.d/aoimmersive-loopback.conf
RULE=/etc/udev/rules.d/60-aoimmersive-loopback.rules

here=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<USAGE
usage: sudo $0            install the card
       sudo $0 --remove   undo that
USAGE
}

die() {
    echo "install.sh: $*" >&2
    exit 1
}

# Kernels before 6.10 have this card too, but only up to 192 kHz.
old_kernel() {
    major=$(uname -r | cut -d. -f1)
    minor=$(uname -r | cut -d. -f2 | sed 's/[^0-9].*//')
    [ "$major" -lt 6 ] || { [ "$major" -eq 6 ] && [ "$minor" -lt 10 ]; }
}

unload() {
    [ ! -d /sys/module/snd_aloop ] || modprobe -r snd-aloop \
        || die "a program is using the loopback card; stop it and try again"
}

# Every version of it that an earlier run installed.
remove_module() {
    for d in "/var/lib/dkms/$NAME"/[0-9]*; do
        [ ! -d "$d" ] || dkms remove "$NAME/${d##*/}" --all
    done
    rm -rf "/usr/src/$NAME"-[0-9]*
}

remove=0
case "${1:-}" in
    '') ;;
    --remove) remove=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac
[ "$(id -u)" -eq 0 ] || die "run with sudo"

# The sender's service keeps the card open.
if systemctl is-active --quiet ravenna-tx.service; then
    systemctl stop ravenna-tx.service
    trap 'systemctl start ravenna-tx.service' EXIT
fi

if [ "$remove" -eq 1 ]; then
    unload
    rm -f "$OPTIONS" "$LOAD" "$RULE"
    remove_module
    udevadm control --reload
    echo "removed"
    exit 0
fi

# Somebody else's loopback card would lose its settings.
if [ -d /sys/module/snd_aloop ] && [ ! -e "$OPTIONS" ]; then
    die "snd-aloop is already in use here; unload it first (modprobe -r snd-aloop)"
fi
unload

if old_kernel; then
    command -v dkms >/dev/null || die "dkms is missing: sudo apt install dkms"
    [ -e "/lib/modules/$(uname -r)/build/Makefile" ] \
        || die "the kernel's headers are missing: sudo apt install linux-headers-$(uname -r)"
    remove_module
    install -d "$SRC"
    install -m 0644 "$here/dkms.conf" "$here/Kbuild" "$here/../../third_party/snd-aloop/aloop.c" "$SRC"
    dkms install "$NAME/$VERSION"
fi

# One program at a time: there is no mixer, which would change the samples.
# index=-2 keeps it from becoming card 0, which is the default of programs.
# one_way is ours; the driver of a newer kernel ignores it.
echo "options snd-aloop index=-2 id=ravenna pcm_substreams=1 one_way=1" > "$OPTIONS"
echo snd-aloop > "$LOAD"
# Desktop sound servers would open the card and set its rate.
cat > "$RULE" <<'RULES'
SUBSYSTEM=="sound", KERNEL=="card*", ATTR{id}=="ravenna", ENV{PULSE_IGNORE}="1", ENV{ACP_IGNORE}="1"
RULES
udevadm control --reload
modprobe snd-aloop
[ -d /proc/asound/ravenna ] || die "the card did not appear; see dmesg"
echo "the card is there: programs play to hw:ravenna, ravenna-tx sends it with --input ravenna"
