#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-rx.sh — run ravenna-rx on this Mac, now and whenever its user logs in,
# and start it again whatever made it stop: a DAC that was not ready after the
# Mac woke, for one. Safe to run again: it installs the newest build, and keeps
# the options unless new ones are given. What a sender's page sets is kept too.
#
# It is the user's own, without sudo: the receiver plays to the sound devices
# of whoever is logged in. On Linux this is receiver/install-rx.sh.

set -eu

LABEL=com.aoimmersive.ravenna-rx
DIR="$HOME/Library/Application Support/AOImmersive"
BIN="$DIR/ravenna-rx"
OPTIONS="$DIR/rx-options"
SETTINGS="$DIR/rx-settings"
AGENT="$HOME/Library/LaunchAgents/$LABEL.plist"
LOG="$HOME/Library/Logs/AOImmersive/ravenna-rx.log"

here=$(cd "$(dirname "$0")" && pwd)
built="$here/../receiver/build/ravenna-rx"

usage() {
    cat <<USAGE
usage: $0 RAVENNA-RX-OPTIONS...   install it with these options
       $0                         install a new build, with the options as they are
       $0 --print [OPTIONS...]    show the launch agent that would be installed
       $0 --remove                undo all of it

Examples:
  $0 --room desk --dac "GO link 2 Max" --speakers L,R
  $0 --dac auto

The second waits to be given its room, speakers and name from the page of a
sender (docs/player.md). --settings is added by this script: what a page sets
is kept in "$SETTINGS".
log: $LOG
USAGE
}

die() {
    echo "install-rx.sh: $*" >&2
    exit 1
}

# One option to a line, as the launch agent wants them.
escaped() {
    sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g' -e 's|.*|        <string>&</string>|'
}

agent() {
    cat <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
$(printf '%s\n' "$BIN" | escaped)
$(escaped < "$1")
$(printf '%s\n' --settings "$SETTINGS" | escaped)
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>ThrottleInterval</key>
    <integer>5</integer>
    <key>ProcessType</key>
    <string>Interactive</string>
    <key>StandardOutPath</key>
$(printf '%s\n' "$LOG" | escaped | sed 's/^    //')
    <key>StandardErrorPath</key>
$(printf '%s\n' "$LOG" | escaped | sed 's/^    //')
</dict>
</plist>
PLIST
}

# The options of the command line, one to a line, into the file named first.
keep() {
    to=$1
    shift
    for o in "$@"; do
        case "$o" in
            *'
'*) die "an option has a line break in it" ;;
            --settings|--settings=*) die "--settings is added by this script" ;;
        esac
    done
    printf '%s\n' "$@" > "$to"
}

action=install
case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    --remove) action=remove; [ $# -eq 1 ] || { usage >&2; exit 2; } ;;
    --print) action=print; shift ;;
esac
[ "$(uname)" = Darwin ] || die "this is for macOS; on Linux it is receiver/install-rx.sh"
[ "$(id -u)" -ne 0 ] || die "run it as the user who listens, without sudo"
me="gui/$(id -u)"

if [ "$action" = print ]; then
    tmp=$(mktemp)
    trap 'rm -f "$tmp"' EXIT
    if [ $# -gt 0 ]; then keep "$tmp" "$@"
    elif [ -e "$OPTIONS" ]; then cat "$OPTIONS" > "$tmp"
    else usage >&2; exit 2; fi
    agent "$tmp"
    exit 0
fi

if [ "$action" = remove ]; then
    launchctl bootout "$me/$LABEL" 2>/dev/null || true
    rm -f "$AGENT" "$BIN" "$OPTIONS" "$SETTINGS" "$SETTINGS.new" "$LOG"
    rmdir "$HOME/Library/Logs/AOImmersive" 2>/dev/null || true
    echo "removed"
    exit 0
fi

[ -x "$built" ] || die "build it first: make -C receiver"
[ $# -gt 0 ] || [ -e "$OPTIONS" ] || { usage >&2; exit 2; }

launchctl bootout "$me/$LABEL" 2>/dev/null || true
# One that was started by hand would hold the same DAC.
n=0
while pgrep -x ravenna-rx >/dev/null && [ "$n" -lt 10 ]; do sleep 0.5; n=$((n + 1)); done
! pgrep -x ravenna-rx >/dev/null || die "ravenna-rx is already running; stop it first: $(pgrep -lx ravenna-rx | head -1)"

mkdir -p "$DIR" "$(dirname "$AGENT")" "$(dirname "$LOG")"
[ $# -eq 0 ] || keep "$OPTIONS" "$@"
install -m 0755 "$built" "$BIN"
agent "$OPTIONS" > "$AGENT"
plutil -lint "$AGENT" >/dev/null || die "the launch agent came out wrong: $AGENT"
: > "$LOG"        # a log of one installation; it is not cut short while that runs
# launchd can refuse the new agent right after the one before was sent away
# ("Bootstrap failed: 5: Input/output error") and take it when asked again.
n=0
while ! err=$(launchctl bootstrap "$me" "$AGENT" 2>&1); do
    n=$((n + 1))
    [ "$n" -lt 10 ] || die "the launch agent could not be started: $AGENT: $err"
    sleep 1
done

sleep 3
if pgrep -x ravenna-rx >/dev/null; then
    echo "ravenna-rx: running"
    rc=0
else
    echo "ravenna-rx: NOT running"
    tail -8 "$LOG" || true
    rc=1
fi
echo "log: $LOG"
exit "$rc"
