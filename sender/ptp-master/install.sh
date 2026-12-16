#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install.sh — run the network's PTPv2 grandmaster on this machine, now and at
# every boot. Safe to run again; settings you changed in
# /etc/aoimmersive/aes67-master.conf are kept.

set -eu

CONF=/etc/aoimmersive/aes67-master.conf
HELPER=/usr/local/lib/aoimmersive/set-ptp-clock
UNIT=/etc/systemd/system/aoimmersive-ptp-master@.service

here=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<USAGE
usage: $0 IFACE            install, and start on this network interface
       $0 --remove IFACE   stop, and delete what this script installed
USAGE
}

die() {
    echo "install.sh: $*" >&2
    exit 1
}

remove=0
if [ "${1:-}" = --remove ]; then
    remove=1
    shift
fi
[ $# -eq 1 ] || { usage >&2; exit 2; }
case "$1" in
    -h|--help) usage; exit 0 ;;
    *[!A-Za-z0-9_.]*|'') die "not an interface name this script can handle: $1" ;;
esac
iface="$1"
service="aoimmersive-ptp-master@$iface.service"
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ "$remove" -eq 1 ]; then
    systemctl disable --now "$service" || true
    rm -f "$UNIT" "$HELPER" "$CONF"
    rmdir /usr/local/lib/aoimmersive /etc/aoimmersive 2>/dev/null || true
    systemctl daemon-reload
    echo "removed"
    exit 0
fi

[ -e "/sys/class/net/$iface" ] || die "no interface $iface"
for tool in ptp4l phc_ctl ethtool; do
    command -v "$tool" >/dev/null || die "$tool is missing: sudo apt install linuxptp ethtool"
done
ethtool -T "$iface" | grep -q hardware-transmit \
    || die "$iface has no hardware timestamps, which a grandmaster needs"
if ! systemctl is-active --quiet "$service" && pgrep -x ptp4l >/dev/null; then
    die "ptp4l is already running; stop it first"
fi

install -d /etc/aoimmersive /usr/local/lib/aoimmersive
if [ -e "$CONF" ]; then
    echo "keeping $CONF"
else
    install -m 0644 "$here/aes67-master.conf" "$CONF"
fi
install -m 0755 "$here/set-ptp-clock" "$HELPER"
install -m 0644 "$here/aoimmersive-ptp-master@.service" "$UNIT"
systemctl daemon-reload
systemctl enable "$service"
systemctl restart "$service"

echo "started; the election takes about ten seconds"
sleep 12
systemctl --no-pager --lines=12 status "$service"
