#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-tx.sh — add a virtual sound card named "ravenna", and send what
# programs play into it, now and at every boot. Safe to run again: it installs
# the newest build, keeps /etc/aoimmersive/ravenna-tx.conf unless new options
# are given, and leaves the card alone if its driver has not changed.

set -eu

CARD=ravenna
CONF=/etc/aoimmersive/ravenna-tx.conf
BIN=/usr/local/bin/ravenna-tx
UNIT=/etc/systemd/system/ravenna-tx.service
PTP_RULE=/etc/udev/rules.d/60-aoimmersive-ptp.rules

MODULE=aoimmersive-aloop
VERSION=6.12.4
SRC=/usr/src/$MODULE-$VERSION
CARD_OPTIONS=/etc/modprobe.d/aoimmersive-loopback.conf
CARD_LOAD=/etc/modules-load.d/aoimmersive-loopback.conf
CARD_RULE=/etc/udev/rules.d/60-aoimmersive-loopback.rules
# One program at a time: there is no mixer, which would change the samples.
# index=-2 keeps it from becoming card 0, which is the default of programs.
# one_way is ours; the driver of a newer kernel ignores it.
SETTINGS="options snd-aloop index=-2 id=$CARD pcm_substreams=1 one_way=1"

here=$(cd "$(dirname "$0")" && pwd)
aloop="$here/../third_party/snd-aloop/aloop.c"

usage() {
    cat <<USAGE
usage: sudo $0 IFACE [RAVENNA-TX-OPTIONS...]
       sudo $0               install a new build, with the settings as they are
       sudo $0 --card-only   just the sound card, to run ravenna-tx by hand
       sudo $0 --remove      undo all of it

Example:
  sudo $0 eth0 --layout stereo --ttl 1

The clock comes from a ptp4l that runs already, for example by
ptp-master/install.sh.
USAGE
}

die() {
    echo "install-tx.sh: $*" >&2
    exit 1
}

# Kernels before 6.10 have this card too, but only up to 192 kHz.
old_kernel() {
    major=$(uname -r | cut -d. -f1)
    minor=$(uname -r | cut -d. -f2 | sed 's/[^0-9].*//')
    [ "$major" -lt 6 ] || { [ "$major" -eq 6 ] && [ "$minor" -lt 10 ]; }
}

card_is_current() {
    [ -d "/proc/asound/$CARD" ] && [ "$(cat "$CARD_OPTIONS" 2>/dev/null)" = "$SETTINGS" ] || return 1
    old_kernel || return 0
    dkms status -m "$MODULE" -v "$VERSION" -k "$(uname -r)" 2>/dev/null | grep -q installed \
        && cmp -s "$aloop" "$SRC/aloop.c" && cmp -s "$here/loopback/Kbuild" "$SRC/Kbuild"
}

# The programs that have the card open.
card_users() {
    for f in "/proc/asound/$CARD"/pcm*/sub*/status; do
        [ -e "$f" ] || continue
        pid=$(sed -n 's/^owner_pid *: *//p' "$f")
        # It may be a thread; the program is its group.
        [ -z "$pid" ] || ps -o comm= -p "$(sed -n 's/^Tgid:[[:space:]]*//p' "/proc/$pid/status")" || true
    done | sort -u | tr '\n' ' '
}

unload_card() {
    [ -d /sys/module/snd_aloop ] || return 0
    users=$(card_users)
    [ -z "$users" ] || die "the sound card has to be replaced, but is in use by: ${users% }. Stop that and try again"
    modprobe -r snd-aloop || die "the sound card has to be replaced, but is in use"
}

# Every version of it that an earlier run installed.
remove_module() {
    for d in "/var/lib/dkms/$MODULE"/[0-9]*; do
        [ ! -d "$d" ] || dkms remove "$MODULE/${d##*/}" --all
    done
    rm -rf "/usr/src/$MODULE"-[0-9]*
}

install_card() {
    if card_is_current; then
        echo "the sound card is up to date"
        return
    fi
    # Somebody else's loopback card would lose its settings.
    if [ -d /sys/module/snd_aloop ] && [ ! -e "$CARD_OPTIONS" ]; then
        die "snd-aloop is already in use here; unload it first (modprobe -r snd-aloop)"
    fi
    if old_kernel; then
        command -v dkms >/dev/null || die "dkms is missing: sudo apt install dkms"
        [ -e "/lib/modules/$(uname -r)/build/Makefile" ] \
            || die "the kernel's headers are missing: sudo apt install linux-headers-$(uname -r)"
    fi
    unload_card
    if old_kernel; then
        remove_module
        install -d "$SRC"
        install -m 0644 "$here/loopback/dkms.conf" "$here/loopback/Kbuild" "$aloop" "$SRC"
        dkms install "$MODULE/$VERSION"
    fi
    echo "$SETTINGS" > "$CARD_OPTIONS"
    echo snd-aloop > "$CARD_LOAD"
    # Desktop sound servers would open the card and set its rate.
    echo 'SUBSYSTEM=="sound", KERNEL=="card*", ATTR{id}=="'"$CARD"'", ENV{PULSE_IGNORE}="1", ENV{ACP_IGNORE}="1"' \
        > "$CARD_RULE"
    udevadm control --reload
    modprobe snd-aloop
    [ -d "/proc/asound/$CARD" ] || die "the sound card did not appear; see dmesg"
    echo "the sound card is there: programs play to hw:$CARD"
}

remove_all() {
    systemctl disable --now ravenna-tx.service 2>/dev/null || true
    rm -f "$UNIT" "$CONF" "$BIN" "$PTP_RULE"
    rmdir /etc/aoimmersive 2>/dev/null || true
    systemctl daemon-reload
    if [ -e "$CARD_OPTIONS" ]; then
        unload_card
        rm -f "$CARD_OPTIONS" "$CARD_LOAD" "$CARD_RULE"
        remove_module
    fi
    udevadm control --reload
    echo "removed"
}

action=install
case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    --remove) action=remove ;;
    --card-only) action=card ;;
    -*) usage >&2; exit 2 ;;
esac
[ "$(id -u)" -eq 0 ] || die "run with sudo"
if [ "$action" = remove ]; then
    remove_all
    exit 0
fi

conf=
if [ "$action" = install ]; then
    [ -x "$here/build/ravenna-tx" ] || die "build it first: make -C sender"
    if [ $# -gt 0 ]; then
        iface=$1
        shift
        [ -e "/sys/class/net/$iface" ] || die "no interface $iface"
        # They end up in a settings file and are split at spaces.
        case "$*" in *[!A-Za-z0-9\ _.,:=/@%+-]*) die "an option has a character this script cannot store" ;; esac
        conf=$(sed -e "s|@IFACE@|$iface|" -e "s|@TX_OPTIONS@|$*|" "$here/service/ravenna-tx.conf")
    elif [ ! -e "$CONF" ]; then
        usage >&2
        exit 2
    fi
fi

# The service keeps the card open. If this script fails, it goes on as before.
if systemctl is-active --quiet ravenna-tx.service; then
    trap 'systemctl start ravenna-tx.service' EXIT
    systemctl stop ravenna-tx.service
fi
! pgrep -x ravenna-tx >/dev/null || die "ravenna-tx is already running; stop it first: $(pgrep -ax ravenna-tx | head -1)"
install_card
[ "$action" = install ] || exit 0

install -d /etc/aoimmersive /usr/local/bin
[ -z "$conf" ] || printf '%s\n' "$conf" > "$CONF"
chmod 0644 "$CONF"
install -m 0755 "$here/build/ravenna-tx" "$BIN"
install -m 0644 "$here/service/ravenna-tx.service" "$UNIT"
# Only root can read PTP clocks otherwise.
echo 'SUBSYSTEM=="ptp", GROUP="audio", MODE="0640"' > "$PTP_RULE"
udevadm control --reload
udevadm trigger --settle --subsystem-match=ptp
systemctl daemon-reload
systemctl enable ravenna-tx.service
systemctl restart ravenna-tx.service
trap - EXIT

sleep 3
rc=0
# One that fails is started again and again, and looks active in between.
if systemctl is-active --quiet ravenna-tx.service \
    && [ "$(systemctl show -p NRestarts --value ravenna-tx.service)" = 0 ]; then
    echo "ravenna-tx: running"
else
    echo "ravenna-tx: NOT running"
    systemctl --no-pager --lines=8 status ravenna-tx.service || true
    rc=1
fi
echo "log: journalctl -fu ravenna-tx"
exit "$rc"
