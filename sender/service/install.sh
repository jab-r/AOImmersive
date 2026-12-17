#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install.sh — send what programs play into the sound card "ravenna", now and
# at every boot. Safe to run again: it installs the newest build, and keeps
# /etc/aoimmersive/ravenna-tx.conf unless new options are given.

set -eu

CONF=/etc/aoimmersive/ravenna-tx.conf
BIN=/usr/local/bin/ravenna-tx
UNIT=/etc/systemd/system/ravenna-tx.service
RULE=/etc/udev/rules.d/60-aoimmersive-ptp.rules

here=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<USAGE
usage: sudo $0 IFACE [RAVENNA-TX-OPTIONS...]
       sudo $0            install a new build, with the settings as they are
       sudo $0 --remove   undo all of it

Example:
  sudo $0 eth0 --layout stereo --ttl 1

The sound card comes from loopback/install.sh, and the clock from a ptp4l
that runs already, for example by ptp-master/install.sh.
USAGE
}

die() {
    echo "install.sh: $*" >&2
    exit 1
}

case "${1:-}" in
    -h|--help) usage; exit 0 ;;
esac
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ "${1:-}" = --remove ]; then
    systemctl disable --now ravenna-tx.service 2>/dev/null || true
    rm -f "$UNIT" "$CONF" "$BIN" "$RULE"
    rmdir /etc/aoimmersive 2>/dev/null || true
    systemctl daemon-reload
    udevadm control --reload
    echo "removed"
    exit 0
fi

[ -x "$here/../build/ravenna-tx" ] || die "build it first: make -C sender"
[ -d /proc/asound/ravenna ] || die "the sound card is missing; first run sender/loopback/install.sh"

conf=
if [ $# -gt 0 ]; then
    iface=$1
    shift
    [ -e "/sys/class/net/$iface" ] || die "no interface $iface"
    # They end up in a settings file and are split at spaces.
    case "$*" in *[!A-Za-z0-9\ _.,:=/@%+-]*) die "an option has a character this script cannot store" ;; esac
    conf=$(sed -e "s|@IFACE@|$iface|" -e "s|@TX_OPTIONS@|$*|" "$here/ravenna-tx.conf")
elif [ ! -e "$CONF" ]; then
    usage >&2
    exit 2
fi

systemctl stop ravenna-tx.service 2>/dev/null || true
! pgrep -x ravenna-tx >/dev/null || die "ravenna-tx is already running; stop it first: $(pgrep -ax ravenna-tx | head -1)"

install -d /etc/aoimmersive /usr/local/bin
[ -z "$conf" ] || printf '%s\n' "$conf" > "$CONF"
chmod 0644 "$CONF"
install -m 0755 "$here/../build/ravenna-tx" "$BIN"
install -m 0644 "$here/ravenna-tx.service" "$UNIT"
# Only root can read PTP clocks otherwise.
echo 'SUBSYSTEM=="ptp", GROUP="audio", MODE="0640"' > "$RULE"
udevadm control --reload
udevadm trigger --settle --subsystem-match=ptp
systemctl daemon-reload
systemctl enable ravenna-tx.service
systemctl restart ravenna-tx.service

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
