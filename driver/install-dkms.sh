#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# install-dkms.sh — register the ALSA RAVENNA/AES67 kernel module with DKMS,
# so it is rebuilt automatically when the kernel is updated.
#
# The module source is copied, unmodified, from the aes67-linux-daemon
# submodule. Run this after the daemon's build.sh: that script selects the
# module version the daemon is built against. Safe to run again; it replaces
# whatever version was registered before.

set -eu

NAME=ravenna-alsa
MODULE=MergingRavennaALSA
SRC_ROOT=/usr/src
LOAD_CONF="/etc/modules-load.d/$MODULE.conf"

here=$(cd "$(dirname "$0")" && pwd)
lkm="$here/../third_party/aes67-linux-daemon/3rdparty/ravenna-alsa-lkm"

usage() {
    cat <<USAGE
usage: $0 [--kernel VERSION] [--remove]

  --kernel VERSION  build for this kernel instead of the running one
  --remove          unregister the module and delete what this script installed
USAGE
}

die() {
    echo "install-dkms.sh: $*" >&2
    exit 1
}

kernel=$(uname -r)
remove=0
while [ $# -gt 0 ]; do
    case "$1" in
        --kernel)
            [ $# -ge 2 ] || die "--kernel needs a version"
            kernel="$2"
            shift
            ;;
        --remove) remove=1 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
    shift
done

[ "$(id -u)" -eq 0 ] || die "must run as root (sudo)"
command -v dkms >/dev/null 2>&1 || die "dkms is not installed (apt install dkms)"

unregister() {
    if [ -n "$(dkms status -m "$NAME" -v "$1")" ]; then
        dkms remove -m "$NAME" -v "$1" --all
    fi
    rm -rf "$SRC_ROOT/$NAME-$1"
}

# Unregister every version except $1 (pass '' for all of them).
unregister_others() {
    for dir in "$SRC_ROOT/$NAME"-*; do
        [ -d "$dir" ] || continue
        old=${dir#"$SRC_ROOT/$NAME"-}
        [ "$old" = "$1" ] || unregister "$old"
    done
}

if [ "$remove" -eq 1 ]; then
    unregister_others ''
    rm -f "$LOAD_CONF"
    echo "Removed. A loaded module stays loaded until you reboot."
    exit 0
fi

# Check everything that can be checked before touching the installed version.
[ -f "$lkm/driver/module_interface.c" ] ||
    die "module source missing; run: git submodule update --init --recursive"
[ -e "/lib/modules/$kernel/build/Makefile" ] ||
    die "no kernel headers for $kernel (see docs/driver.md, Requirements)"
version=$(sed -n 's/^MODULE_VERSION("\(.*\)");.*/\1/p' "$lkm/driver/module_interface.c")
version=${version##*-}
case "$version" in
    ''|*[!0-9A-Za-z._]*) die "cannot read MODULE_VERSION from the module source" ;;
esac

unregister "$version"

dest="$SRC_ROOT/$NAME-$version"
mkdir -p "$dest/driver" "$dest/common"
# Sources only: build.sh leaves objects and a generated .mod.c in the tree.
for f in "$lkm"/driver/*.[ch] "$lkm/driver/Makefile"; do
    case "$f" in
        *.mod.c) ;;
        *) install -m 644 "$f" "$dest/driver/" ;;
    esac
done
install -m 644 "$lkm"/common/*.[ch] "$dest/common/"
sed "s/@VERSION@/$version/" "$here/dkms.conf" > "$dest/dkms.conf"
chmod 644 "$dest/dkms.conf"

dkms add -m "$NAME" -v "$version"
dkms build -m "$NAME" -v "$version" -k "$kernel"

# Only now that the new version has built, drop any other one.
unregister_others "$version"

# What is left was installed by hand. It could be loaded instead of the DKMS
# build, so do not go on until it is gone.
stray=$(find /lib/modules -name "$MODULE.ko*" -type f 2>/dev/null)
if [ -n "$stray" ]; then
    echo "$stray" >&2
    die "the module was also installed by hand; delete the files above and run this again"
fi

dkms install -m "$NAME" -v "$version" -k "$kernel"

mkdir -p "$(dirname "$LOAD_CONF")"
echo "$MODULE" > "$LOAD_CONF"

echo "Installed $NAME $version for kernel $kernel."
echo "It loads at boot. If an older build is loaded now, reboot to switch."
