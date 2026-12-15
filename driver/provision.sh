#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# provision.sh — create one mono AES67/Ravenna RTP Source per channel on a
# running aes67-linux-daemon, through its HTTP REST API.
#
# Source i reads channel i of the RAVENNA ALSA playback device and is sent to
# <group-prefix>.<group-base + i>, so each mono receiver joins exactly one
# multicast group.
#
# The daemon stores Sources in its status file, so this only needs to run
# once per layout change. It is idempotent: PUT replaces a Source in place.

set -eu

API="${RAVENNA_API:-http://127.0.0.1:8080}"
GROUP_PREFIX="${RAVENNA_GROUP_PREFIX:-239.69.1}"
GROUP_BASE="${RAVENNA_GROUP_BASE:-10}"
CODEC="${RAVENNA_CODEC:-L24}"
SAMPLES="${RAVENNA_SAMPLES_PER_PACKET:-48}"
PAYLOAD_TYPE="${RAVENNA_PAYLOAD_TYPE:-98}"
DSCP="${RAVENNA_DSCP:-34}"
TTL="${RAVENNA_TTL:-15}"
NAME_PREFIX="${RAVENNA_NAME_PREFIX:-AOImmersive}"
WAIT_S="${RAVENNA_WAIT_S:-30}"

# Channel labels are names only. They do not reorder audio: channel i of the
# ALSA device always feeds Source i. Check them against the channel order your
# renderer or player actually outputs, and override with RAVENNA_LABELS if it
# differs.
LABELS_716="L R C LFE Lss Rss Lrs Rrs Ltf Rtf Ltm Rtm Ltr Rtr"
LABELS_916="L R C LFE Lss Rss Lrs Rrs Lw Rw Ltf Rtf Ltm Rtm Ltr Rtr"

usage() {
    cat <<EOF
usage: $0 [--dry-run] [--remove] [LAYOUT]

  LAYOUT     7.1.6 (14 channels), 9.1.6 (16 channels), or a channel
             count from 1 to 64. Defaults to \$RAVENNA_LAYOUT.
  --dry-run  print the requests instead of sending them
  --remove   delete the Sources for LAYOUT instead of creating them

environment (defaults in parentheses):
  RAVENNA_API                 daemon base URL (http://127.0.0.1:8080)
  RAVENNA_GROUP_PREFIX        first three octets of the groups (239.69.1)
  RAVENNA_GROUP_BASE          last octet of channel 0 (10)
  RAVENNA_CODEC               L16, L24 or AM824 (L24)
  RAVENNA_SAMPLES_PER_PACKET  12, 16, 48, 96 or 192 (48 = 1 ms at 48 kHz)
  RAVENNA_PAYLOAD_TYPE        RTP payload type (98)
  RAVENNA_DSCP                media DSCP: 46, 34, 26 or 0 (34)
  RAVENNA_TTL                 multicast TTL (15)
  RAVENNA_NAME_PREFIX         prefix of each Source name (AOImmersive)
  RAVENNA_LABELS              space-separated labels, one per channel
  RAVENNA_WAIT_S              seconds to wait for the daemon (30)
EOF
}

dry_run=0
remove=0
layout="${RAVENNA_LAYOUT:-}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1 ;;
        --remove)  remove=1 ;;
        -h|--help) usage; exit 0 ;;
        -*)        echo "$0: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)         layout="$1" ;;
    esac
    shift
done

if [ -z "$layout" ]; then
    echo "$0: no layout given" >&2
    usage >&2
    exit 2
fi

case "$layout" in
    7.1.6) labels="$LABELS_716" ;;
    9.1.6) labels="$LABELS_916" ;;
    *[!0-9]*)
        echo "$0: unknown layout: $layout" >&2
        exit 2
        ;;
    *)
        if [ "$layout" -lt 1 ] || [ "$layout" -gt 64 ]; then
            echo "$0: channel count must be 1..64, got $layout" >&2
            exit 2
        fi
        labels=""
        n=1
        while [ "$n" -le "$layout" ]; do
            labels="$labels $(printf 'ch%02d' "$n")"
            n=$((n + 1))
        done
        ;;
esac

if [ -n "${RAVENNA_LABELS:-}" ]; then
    labels="$RAVENNA_LABELS"
fi

# Word-split the label list on purpose; labels never contain whitespace.
# shellcheck disable=SC2086
set -- $labels
count="$#"

if [ "$count" -lt 1 ] || [ "$count" -gt 64 ]; then
    echo "$0: need 1..64 channel labels, got $count" >&2
    exit 2
fi
if [ $((GROUP_BASE + count - 1)) -gt 254 ] || [ "$GROUP_BASE" -lt 1 ]; then
    echo "$0: RAVENNA_GROUP_BASE=$GROUP_BASE leaves no room for $count groups" >&2
    exit 2
fi
for label in "$@"; do
    case "$label" in
        *[!A-Za-z0-9._-]*)
            echo "$0: label '$label' may only contain A-Z a-z 0-9 . _ -" >&2
            exit 2
            ;;
    esac
done

request() {
    # request METHOD PATH [JSON-BODY]
    if [ "$dry_run" -eq 1 ]; then
        if [ "$#" -ge 3 ]; then
            printf '%s %s%s\n%s\n' "$1" "$API" "$2" "$3"
        else
            printf '%s %s%s\n' "$1" "$API" "$2"
        fi
        return 0
    fi
    if [ "$#" -ge 3 ]; then
        curl -fsS -X "$1" -H 'Content-Type: application/json' \
             --data "$3" "$API$2" >/dev/null
    else
        curl -fsS -X "$1" "$API$2" >/dev/null
    fi
}

if [ "$dry_run" -eq 0 ]; then
    waited=0
    until curl -fsS "$API/api/version" >/dev/null 2>&1; do
        if [ "$waited" -ge "$WAIT_S" ]; then
            echo "$0: daemon not reachable at $API after ${WAIT_S}s" >&2
            exit 1
        fi
        sleep 1
        waited=$((waited + 1))
    done
fi

i=0
for label in "$@"; do
    group="$GROUP_PREFIX.$((GROUP_BASE + i))"
    name="$NAME_PREFIX $(printf '%02d' $((i + 1))) $label"
    if [ "$remove" -eq 1 ]; then
        request DELETE "/api/source/$i"
        echo "removed source $i ($name)"
    else
        body=$(printf '{"enabled": true, "name": "%s", "io": "Audio Device", "codec": "%s", "address": "%s", "max_samples_per_packet": %s, "ttl": %s, "payload_type": %s, "dscp": %s, "refclk_ptp_traceable": false, "map": [%s]}' \
            "$name" "$CODEC" "$group" "$SAMPLES" "$TTL" "$PAYLOAD_TYPE" "$DSCP" "$i")
        request PUT "/api/source/$i" "$body"
        echo "source $i: ALSA channel $i -> $group ($name)"
    fi
    i=$((i + 1))
done

if [ "$dry_run" -eq 0 ] && [ "$remove" -eq 0 ]; then
    printf 'PTP status: '
    curl -fsS "$API/api/ptp/status" || echo "(unavailable)"
    echo
fi
