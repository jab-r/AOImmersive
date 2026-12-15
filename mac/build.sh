#!/bin/sh
# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# build.sh — build ravenna-tx and its tests on a Mac. Needs Xcode's command
# line tools, cmake, ninja and pkg-config.
#
# vcpkg.json is RAVENNAKIT's list of dependencies plus libFLAC. The first run
# builds them with the vcpkg version RAVENNAKIT pins; later runs reuse them. Everything stays under mac/build
# and the submodule.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
rk="$root/third_party/ravennakit"
vcpkg="$rk/submodules/vcpkg"

case "$(uname -m)" in
    arm64) triplet=macos-arm64 ;;
    *)     triplet=macos-x86-64 ;;
esac

if [ ! -f "$rk/CMakeLists.txt" ]; then
    git -C "$root" submodule update --init third_party/ravennakit
fi
if [ ! -f "$vcpkg/bootstrap-vcpkg.sh" ]; then
    git -C "$rk" submodule update --init --depth 1 submodules/vcpkg
fi
if [ ! -f "$rk/submodules/build_tools/cmake/git_version.cmake" ]; then
    git -C "$rk" submodule update --init submodules/build_tools
fi
if [ ! -x "$vcpkg/vcpkg" ]; then
    "$vcpkg/bootstrap-vcpkg.sh" -disableMetrics
fi

VCPKG_DISABLE_METRICS=1
export VCPKG_DISABLE_METRICS

cmake -S "$here" -B "$here/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$vcpkg/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_MANIFEST_DIR="$here" \
    -DVCPKG_INSTALLED_DIR="$here/build/vcpkg_installed" \
    -DVCPKG_OVERLAY_TRIPLETS="$rk/triplets" \
    -DVCPKG_TARGET_TRIPLET="$triplet"
cmake --build "$here/build"
