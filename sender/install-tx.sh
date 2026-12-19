#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-tx.sh — add virtual sound cards, and send what programs play into
# them, now and at every boot. One card, "ravenna", is enough for one room;
# more of them, each with a sender of its own, serve more rooms. Safe to run
# again: it installs the newest build, keeps the settings in /etc/aoimmersive
# unless new options are given, and leaves the cards alone if neither they nor
# their driver have changed.

set -eu

DIR=/etc/aoimmersive
BIN=/usr/local/bin/ravenna-tx
UNIT=/etc/systemd/system/ravenna-tx@.service
PTP_RULE=/etc/udev/rules.d/60-aoimmersive-ptp.rules
# Whom the senders run as: nobody else, with no rights but those of the unit.
# It is a user of its own and not one that systemd makes up while a sender
# runs (DynamicUser), because the system's D-Bus turns those away on some
# machines, and Bonjour is asked for over D-Bus.
RUN_AS=aoimmersive-tx
# Of the version that knew only one card.
OLD_CONF=$DIR/ravenna-tx.conf
OLD_UNIT=/etc/systemd/system/ravenna-tx.service

MODULE=aoimmersive-aloop
VERSION=6.12.4
SRC=/usr/src/$MODULE-$VERSION
CARD_OPTIONS=/etc/modprobe.d/aoimmersive-loopback.conf
CARD_LOAD=/etc/modules-load.d/aoimmersive-loopback.conf
CARD_RULE=/etc/udev/rules.d/60-aoimmersive-loopback.rules
MAX_CARDS=16
# A copy of this script and what it installs, that only root can change: the
# web player's helper makes rooms with it (player/room-helper.sh).
LIB=/usr/local/lib/aoimmersive

here=$(cd "$(dirname "$0")" && pwd)
aloop="$here/../third_party/snd-aloop/aloop.c"

usage() {
    cat <<USAGE
usage: sudo $0 [--card NAME] IFACE [RAVENNA-TX-OPTIONS...]
       sudo $0                           install a new build, with all settings as they are
       sudo $0 [--card NAME] --card-only  just the sound card, to run ravenna-tx by hand
       sudo $0 --card NAME --remove      remove one card and its sender
       sudo $0 --remove                  undo all of it

Examples:
  sudo $0 eth0 --ttl 1
  sudo $0 --card office eth0 --ttl 1 --unicast
  sudo $0 --card atmos eth0 --ttl 1 --layout 7.1.4

Without --card the name is "ravenna". Programs play to a room by playing to its
card. Each card gets multicast groups of its own, and with --unicast a port,
unless --group and --unicast-port say otherwise; they are printed at the end.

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

# The functions share their variables with the rest of the script.

# The cards there are, in order, and those that have a sender.
cards() { sed -n 's/^options snd-aloop .*id=\([^ ]*\).*/\1/p' "$CARD_OPTIONS" 2>/dev/null | tr ',' ' '; }
senders() {
    for f in "$DIR"/ravenna-tx-*.conf; do
        [ ! -e "$f" ] || basename "$f" .conf | sed 's/^ravenna-tx-//'
    done
}

# has NAME LIST...
has() {
    has_name=$1
    shift
    for has_x in "$@"; do [ "$has_x" != "$has_name" ] || return 0; done
    return 1
}

# repeat VALUE for each card, with commas
repeat() {
    value=$1
    shift
    for x in "$@"; do printf '%s,' "$value"; done | sed 's/,$//'
}

# One program at a time: there is no mixer, which would change the samples.
# index=-2 keeps them from becoming card 0, which is the default of programs.
# one_way is ours; the driver of a newer kernel ignores it.
settings() {
    echo "options snd-aloop enable=$(repeat 1 "$@") index=$(repeat -2 "$@") id=$(echo "$*" | tr ' ' ',')" \
         "pcm_substreams=$(repeat 1 "$@") one_way=$(repeat 1 "$@")"
}

driver_is_current() {
    old_kernel || return 0
    dkms status -m "$MODULE" -v "$VERSION" -k "$(uname -r)" 2>/dev/null | grep -q installed \
        && cmp -s "$aloop" "$SRC/aloop.c" && cmp -s "$here/loopback/Kbuild" "$SRC/Kbuild"
}

# The same cards in the same order. How the file says it may differ.
cards_are_current() {
    [ "$(cards)" = "$*" ] || return 1
    for c in "$@"; do [ -d "/proc/asound/$c" ] || return 1; done
    driver_is_current
}

# The programs that have one of the cards open.
card_users() {
    for c in $(cards); do
        for f in "/proc/asound/$c"/pcm*/sub*/status; do
            [ -e "$f" ] || continue
            pid=$(sed -n 's/^owner_pid *: *//p' "$f")
            # It may be a thread; the program is its group.
            [ -z "$pid" ] || ps -o comm= -p "$(sed -n 's/^Tgid:[[:space:]]*//p' "/proc/$pid/status")" || true
        done
        # A program that only lists the cards, or sets their volume, holds the
        # driver as well, and plays nothing.
        n=$(readlink "/proc/asound/$c" | tr -dc 0-9)
        for p in /proc/[0-9]*; do
            # shellcheck disable=SC2010  # the links' targets are what is looked for
            ls -l "$p/fd" 2>/dev/null | grep -q -e "/dev/snd/controlC$n\$" -e "/dev/snd/pcmC${n}D" \
                && ps -o comm= -p "${p#/proc/}" || true
        done
    done | sort -u | tr '\n' ' '
}

unload_cards() {
    [ -d /sys/module/snd_aloop ] || return 0
    users=$(card_users)
    [ -z "$users" ] || die "the sound cards have to be loaded anew, but are in use by: ${users% }. Stop that and try again"
    modprobe -r snd-aloop || die "the sound cards have to be loaded anew, but are in use"
}

# Every version of it that an earlier run installed.
remove_module() {
    for d in "/var/lib/dkms/$MODULE"/[0-9]*; do
        [ ! -d "$d" ] || dkms remove "$MODULE/${d##*/}" --all
    done
    rm -rf "/usr/src/$MODULE"-[0-9]*
}

# Exactly these cards.
install_cards() {
    # Somebody else's loopback card would lose its settings.
    if [ -d /sys/module/snd_aloop ] && [ ! -e "$CARD_OPTIONS" ]; then
        die "snd-aloop is already in use here; unload it first (modprobe -r snd-aloop)"
    fi
    if ! driver_is_current; then
        command -v dkms >/dev/null || die "dkms is missing: sudo apt install dkms"
        [ -e "/lib/modules/$(uname -r)/build/Makefile" ] \
            || die "the kernel's headers are missing: sudo apt install linux-headers-$(uname -r)"
    fi
    unload_cards
    if ! driver_is_current; then
        remove_module
        install -d "$SRC"
        install -m 0644 "$here/loopback/dkms.conf" "$here/loopback/Kbuild" "$aloop" "$SRC"
        dkms install "$MODULE/$VERSION"
    fi
    settings "$@" > "$CARD_OPTIONS"
    echo snd-aloop > "$CARD_LOAD"
    # Desktop sound servers would open the cards and set their rate.
    for c in "$@"; do
        echo 'SUBSYSTEM=="sound", KERNEL=="card*", ATTR{id}=="'"$c"'", ENV{PULSE_IGNORE}="1", ENV{ACP_IGNORE}="1"'
    done > "$CARD_RULE"
    udevadm control --reload
    modprobe snd-aloop
    for c in "$@"; do [ -d "/proc/asound/$c" ] || die "the sound card $c did not appear; see dmesg"; done
    echo "sound cards: $*"
}

remove_cards() {
    unload_cards
    rm -f "$CARD_OPTIONS" "$CARD_LOAD" "$CARD_RULE"
    remove_module
    udevadm control --reload
}

# 1 for the first card and its usual groups, 239.69.1.x; the next free number
# for others. A sender that is set up again keeps its own.
number_of() {
    own=$(sed -n 's/^TX_OPTIONS=.*--group 239\.69\.\([0-9]*\)\.10[ "].*/\1/p' "$DIR/ravenna-tx-$1.conf" 2>/dev/null || true)
    if [ -n "$own" ]; then echo "$own"; return; fi
    if [ "$1" = ravenna ]; then echo 1; return; fi
    n=2
    while grep -qs -- "--group 239\.69\.$n\." "$DIR"/ravenna-tx-*.conf; do n=$((n + 1)); done
    echo "$n"
}

stopped=
start_stopped() { for c in $stopped; do systemctl start "ravenna-tx@$c.service" || true; done; }
stop_senders() {
    for c in "$@"; do
        if systemctl is-active --quiet "ravenna-tx@$c.service"; then
            stopped="$stopped $c"
            systemctl stop "ravenna-tx@$c.service"
        fi
    done
}

card=ravenna
named=0
action=install
while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --card) [ $# -ge 2 ] || { usage >&2; exit 2; }; card=$2; named=1; shift 2 ;;
        --remove) action=remove; shift ;;
        --card-only) action=card; shift ;;
        -*) usage >&2; exit 2 ;;
        *) break ;;
    esac
done
[ "$action" = install ] || [ $# -eq 0 ] || { usage >&2; exit 2; }
case "$card" in
    [!A-Za-z]*|*[!A-Za-z0-9]*|'') die "a card's name has letters and digits only, and begins with a letter" ;;
esac
[ "${#card}" -le 15 ] || die "a card's name has at most 15 characters"
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ "$action" = install ] && ! getent passwd "$RUN_AS" >/dev/null; then
    useradd --system --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin "$RUN_AS" \
        || die "could not make the user $RUN_AS, whom the senders run as"
fi

# From the version that knew only one card.
if [ -e "$OLD_UNIT" ]; then
    systemctl disable --now ravenna-tx.service 2>/dev/null || true
    rm -f "$OLD_UNIT"
    if [ -e "$OLD_CONF" ]; then
        sed -e '/^CARD=/d' -e '/^# The sound card that programs play to/,/^$/d' \
            -e 's/restart ravenna-tx$/restart ravenna-tx@ravenna/' "$OLD_CONF" > "$DIR/ravenna-tx-ravenna.conf"
        rm -f "$OLD_CONF"
    fi
    install -m 0644 "$here/service/ravenna-tx@.service" "$UNIT"
    systemctl daemon-reload
    systemctl enable ravenna-tx@ravenna.service
    stopped=ravenna
fi
trap start_stopped EXIT

# shellcheck disable=SC2046,SC2086  # lists of names
if [ "$action" = remove ]; then
    if [ "$named" -eq 1 ]; then
        has "$card" $(cards) $(senders) || die "there is no card $card here; there are: $(cards)"
        rest=
        for c in $(cards); do [ "$c" = "$card" ] || rest="${rest:+$rest }$c"; done
    else
        rest=
    fi
    stop_senders $(senders)
    if [ -n "$rest" ]; then
        install_cards $rest
        gone=$card
    else
        [ ! -e "$CARD_OPTIONS" ] || remove_cards
        gone=$(senders)
    fi
    for c in $gone; do
        systemctl disable "ravenna-tx@$c.service" 2>/dev/null || true
        rm -f "$DIR/ravenna-tx-$c.conf"
        stopped=$(for x in $stopped; do [ "$x" = "$c" ] || printf '%s ' "$x"; done)
    done
    if [ -z "$rest" ]; then
        rm -f "$UNIT" "$BIN" "$PTP_RULE"
        rm -rf "$LIB/sender" "$LIB/third_party"
        rmdir "$LIB" "$DIR" 2>/dev/null || true
        ! getent passwd "$RUN_AS" >/dev/null || userdel "$RUN_AS" || true
        systemctl daemon-reload
        udevadm control --reload
    fi
    echo "removed:" ${gone:-the sound cards}
    exit 0
fi

# Everything that can be wrong with the options, before anything is stopped.
conf=
update=0
if [ "$action" = install ]; then
    [ -x "$here/build/ravenna-tx" ] || die "build it first: make -C sender"
    if [ $# -gt 0 ]; then
        iface=$1
        shift
        [ -e "/sys/class/net/$iface" ] || die "no interface $iface"
        # They end up in a settings file and are split at spaces.
        case "$*" in *[!A-Za-z0-9\ _.,:=/@%+-]*) die "an option has a character this script cannot store" ;; esac
        options=$*
        n=$(number_of "$card")
        case " $options " in *" --group"[\ =]*) ;; *) options="$options --group 239.69.$n.10" ;; esac
        case " $options " in
            *" --unicast-port"[\ =]*) ;;
            *" --unicast "*) options="$options --unicast-port $((5103 + n))" ;;
        esac
        conf=$(sed -e "s|@CARD@|$card|" -e "s|@IFACE@|$iface|" -e "s|@TX_OPTIONS@|${options# }|" "$here/service/ravenna-tx@.conf")
    elif [ "$named" -eq 1 ] || [ -z "$(senders)" ]; then
        usage >&2
        exit 2
    else
        update=1
    fi
fi

# shellcheck disable=SC2046,SC2086  # lists of names
{
    want=$(cards)
    if [ "$update" -eq 0 ] && ! has "$card" $want; then
        [ ! -e "/proc/asound/$card" ] || die "another sound card is named $card already"
        want="${want:+$want }$card"
    fi
    [ "$(echo $want | wc -w)" -le "$MAX_CARDS" ] || die "at most $MAX_CARDS cards"
    if cards_are_current $want; then
        # Music in other rooms goes on, unless they are to get the new build.
        if [ "$update" -eq 1 ]; then stop_senders $(senders); else stop_senders "$card"; fi
        echo "the sound cards are up to date: $want"
    else
        stop_senders $(senders)
        ! pgrep -x ravenna-tx >/dev/null || die "ravenna-tx is also run by hand; stop it first: $(pgrep -ax ravenna-tx | head -1)"
        install_cards $want
    fi
}
[ "$action" = install ] || exit 0

install -d "$DIR" /usr/local/bin
if [ -n "$conf" ]; then
    printf '%s\n' "$conf" > "$DIR/ravenna-tx-$card.conf"
    chmod 0644 "$DIR/ravenna-tx-$card.conf"
fi
install -m 0755 "$here/build/ravenna-tx" "$BIN"
install -m 0644 "$here/service/ravenna-tx@.service" "$UNIT"
if [ "$here" != "$LIB/sender" ]; then
    install -d "$LIB/sender/build" "$LIB/sender/service" "$LIB/sender/loopback" "$LIB/third_party/snd-aloop"
    install -m 0755 "$here/install-tx.sh" "$LIB/sender/install-tx.sh"
    install -m 0755 "$here/build/ravenna-tx" "$LIB/sender/build/ravenna-tx"
    install -m 0644 "$here/service/ravenna-tx@.service" "$here/service/ravenna-tx@.conf" "$LIB/sender/service/"
    install -m 0644 "$here/loopback/dkms.conf" "$here/loopback/Kbuild" "$LIB/sender/loopback/"
    install -m 0644 "$aloop" "$LIB/third_party/snd-aloop/aloop.c"
fi
# Only root can read PTP clocks otherwise.
echo 'SUBSYSTEM=="ptp", GROUP="audio", MODE="0640"' > "$PTP_RULE"
udevadm control --reload
udevadm trigger --settle --subsystem-match=ptp
systemctl daemon-reload
# shellcheck disable=SC2086  # lists of names
if [ "$update" -eq 1 ]; then
    for c in $(senders); do has "$c" $stopped || stopped="$stopped $c"; done
else
    has "$card" $stopped || stopped="$stopped $card"
fi
trap - EXIT
for c in $stopped; do
    systemctl enable "ravenna-tx@$c.service"
    systemctl restart "ravenna-tx@$c.service"
done

sleep 3
rc=0
for c in $(senders); do
    # One that fails is started again and again, and looks active in between.
    if systemctl is-active --quiet "ravenna-tx@$c.service" \
        && [ "$(systemctl show -p NRestarts --value "ravenna-tx@$c.service")" = 0 ]; then
        echo "$c: running; programs play to hw:$c. Its streams:"
        id=$(systemctl show -p InvocationID --value "ravenna-tx@$c.service")
        journalctl "_SYSTEMD_INVOCATION_ID=$id" -o cat --no-pager 2>/dev/null | grep -E ' [0-9.]+:[0-9]+$' | sed 's/^/    /' || true
        ! grep -q '^TX_OPTIONS=.*--unicast' "$DIR/ravenna-tx-$c.conf" \
            || echo "    on Wi-Fi: ravenna-rx --from $(hostname) --card $c"
    else
        echo "$c: NOT running"
        systemctl --no-pager --lines=8 status "ravenna-tx@$c.service" || true
        rc=1
    fi
done
echo "log: journalctl -fu 'ravenna-tx@*'"
exit "$rc"
