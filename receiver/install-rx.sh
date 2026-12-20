#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-rx.sh — run ravenna-rx and its PTP clock on this machine, now and at
# every boot. Safe to run again: it installs the newest build, and keeps
# /etc/aoimmersive/ravenna-rx.conf unless new options are given.

set -eu

CONF=/etc/aoimmersive/ravenna-rx.conf
OFF=/etc/aoimmersive/ravenna-rx.disabled
LIB=/usr/local/lib/aoimmersive
BIN=/usr/local/bin/ravenna-rx
SYSCTL=/etc/sysctl.d/60-aoimmersive-rx.conf
UNITS="aoimmersive-ptp aoimmersive-clock ravenna-rx"
CLOCKS="systemd-timesyncd chrony ntp ntpsec"

here=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<USAGE
usage: sudo $0 [--instead-of SERVICE]... IFACE RAVENNA-RX-OPTIONS...
       sudo $0 [--instead-of SERVICE]... --from SENDER RAVENNA-RX-OPTIONS...
       sudo $0 [--instead-of SERVICE]... --room NAME RAVENNA-RX-OPTIONS...
       sudo $0 [--instead-of SERVICE]... --shipped [RAVENNA-RX-OPTIONS...]
       sudo $0            install a new build, with the settings as they are
       sudo $0 --remove   undo all of it

Examples:
  sudo $0 eth0 --dac plughw:CARD=Audio,DEV=0 \\
      --group 239.69.1.10,239.69.1.11 --link-offset-ms 25
  sudo $0 --from sender.local --card office \\
      --dac plughw:CARD=Audio,DEV=0 --one-dac
  sudo $0 --room office --dac plughw:CARD=Audio,DEV=0 --one-dac
  sudo $0 eth0 --room office --speakers L,R \\
      --dac plughw:CARD=Audio,DEV=0 --link-offset-ms 25

The second is for Wi-Fi: the receiver gets its own copy of the streams, and the
time, from ravenna-tx --unicast on SENDER, and no PTP clock is installed. --card
is the name of a sound card there; leave it out if there is only one.
The third is the same without saying where the sender is: the receiver asks the
network for the room, and finds it again when the sender's address changes.
The fourth is the first with the room's name for its streams' addresses.

--shipped is for a box that is sent to somebody: it is told nothing but to
take the DAC it finds (--dac auto), and waits to be given its room, speakers
and name from the page of a sender (docs/player.md). Nobody has to log in to
it again. It asks the sender for its streams, on a wire as on Wi-Fi.

--instead-of switches off a service that uses the same DAC, such as
networkaudiod. Services that set the clock ($CLOCKS) are
switched off by themselves. --remove brings all of them back.
PTP4L_OPTIONS in the environment replaces the extra options of ptp4l.
USAGE
}

die() {
    echo "install-rx.sh: $*" >&2
    exit 1
}

case "${1:-}" in
    -h|--help) usage; exit 0 ;;
esac
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ "${1:-}" = --remove ]; then
    for u in $UNITS; do
        systemctl disable --now "$u.service" 2>/dev/null || true
        rm -f "/etc/systemd/system/$u.service"
    done
    systemctl daemon-reload
    if [ -e "$OFF" ]; then
        while read -r u; do systemctl enable --now "$u.service" || true; done < "$OFF"
    fi
    rm -f "$CONF" "$OFF" "$BIN" "$SYSCTL" "$LIB/set-tai-offset.py"
    rm -rf /var/lib/aoimmersive-rx /var/lib/private/aoimmersive-rx    # what a page has set
    rmdir "$LIB" /etc/aoimmersive 2>/dev/null || true
    echo "removed"
    exit 0
fi

others=
while [ "${1:-}" = --instead-of ]; do
    [ $# -ge 2 ] || { usage >&2; exit 2; }
    others="$others ${2%.service}"
    shift 2
done

if [ "${1:-}" = --shipped ]; then
    shift
    set -- --dac auto "$@"
fi

# Without an interface in the settings the receiver asks the sender for all.
if [ $# -gt 0 ]; then
    case "$1" in --from|--card|--room|--dac) wired=0 ;; *) wired=1 ;; esac
else
    [ -e "$CONF" ] || { usage >&2; exit 2; }
    grep -q '^IFACE=.' "$CONF" && wired=1 || wired=0
fi
if [ "$wired" -eq 1 ]; then
    for tool in ptp4l phc2sys python3; do
        command -v "$tool" >/dev/null || die "$tool is missing: sudo apt install linuxptp python3"
    done
fi
[ -x "$here/build/ravenna-rx" ] || die "build it first: make -C receiver"

conf=
if [ $# -gt 0 ]; then
    iface=
    if [ "$wired" -eq 1 ]; then
        iface=$1
        shift
        [ -e "/sys/class/net/$iface" ] || die "no interface $iface"
    fi
    [ $# -gt 0 ] || { usage >&2; exit 2; }
    # They end up in a settings file and are split at spaces.
    case "$*" in *[!A-Za-z0-9\ _.,:=/@%+-]*) die "an option has a character this script cannot store" ;; esac
    ptp="${PTP4L_OPTIONS---tx_timestamp_timeout 50}"
    case "$ptp" in *[!A-Za-z0-9\ _.,:=/-]*) die "PTP4L_OPTIONS has a character this script cannot store" ;; esac
    conf=$(sed -e "s|@IFACE@|$iface|" -e "s|@RX_OPTIONS@|$*|" -e "s|@PTP4L_OPTIONS@|$ptp|" "$here/service/ravenna-rx.conf")
fi

# By hand, or by an older set-up; two of them would fight over the clock.
for u in $UNITS; do systemctl stop "$u.service" 2>/dev/null || true; done
for p in ptp4l phc2sys ravenna-rx; do
    ! pgrep -x "$p" >/dev/null || die "$p is already running; stop it first: $(pgrep -ax "$p" | head -1)"
done

install -d /etc/aoimmersive "$LIB" /usr/local/bin
touch "$OFF"
# The network, Wi-Fi above all, delivers in bursts; the default holds too little.
printf '# Set by ravenna-rx'"'"'s install-rx.sh.\nnet.core.rmem_max = 8388608\n' > "$SYSCTL"
sysctl -q -p "$SYSCTL" || echo "install-rx.sh: could not raise net.core.rmem_max" >&2
clocks=$CLOCKS
units=$UNITS
if [ "$wired" -eq 0 ]; then
    clocks=
    units=ravenna-rx
    # From an earlier set-up with PTP; this machine keeps its usual clock.
    for u in aoimmersive-ptp aoimmersive-clock; do
        systemctl disable "$u.service" 2>/dev/null || true
        rm -f "/etc/systemd/system/$u.service"
    done
    for u in $CLOCKS; do
        ! grep -qx "$u" "$OFF" || systemctl enable --now "$u.service" || true
    done
    for u in $CLOCKS; do sed -i "/^$u\$/d" "$OFF"; done
fi
for u in $clocks $others; do
    if systemctl is-enabled --quiet "$u.service" 2>/dev/null; then
        systemctl disable --now "$u.service"
        grep -qx "$u" "$OFF" || echo "$u" >> "$OFF"
    else
        systemctl stop "$u.service" 2>/dev/null || true
    fi
done
[ -z "$conf" ] || printf '%s\n' "$conf" > "$CONF"
chmod 0644 "$CONF"
install -m 0755 "$here/build/ravenna-rx" "$BIN"
install -m 0755 "$here/set-tai-offset.py" "$LIB/set-tai-offset.py"
for u in $units; do install -m 0644 "$here/service/$u.service" /etc/systemd/system/; done
[ "$wired" -eq 1 ] || sed -i 's/ --iface ${IFACE}//' /etc/systemd/system/ravenna-rx.service
systemctl daemon-reload
for u in $units; do
    systemctl enable "$u.service"
    systemctl restart "$u.service"
done

sleep 3
rc=0
for u in $units; do
    # A DAC can stay busy for a moment after the receiver before let go of it;
    # the service then starts a second time by itself.
    systemctl is-active --quiet "$u.service" || sleep 5
    if systemctl is-active --quiet "$u.service"; then echo "$u: running"
    else echo "$u: NOT running"; systemctl --no-pager --lines=8 status "$u.service" || true; rc=1; fi
done
echo "log: journalctl -fu ravenna-rx"
exit "$rc"
