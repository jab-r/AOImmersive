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

# The project's changes to RAVENNAKIT are patches, applied to the submodule's
# files here; the submodule itself stays at upstream's commit.
for p in "$here"/patches/*.patch; do
    [ -f "$p" ] || continue
    if git -C "$rk" apply --reverse --check "$p" 2>/dev/null; then
        continue    # already applied
    fi
    git -C "$rk" apply "$p" || {
        echo "build.sh: $p does not apply to third_party/ravennakit" >&2
        exit 1
    }
done

VCPKG_DISABLE_METRICS=1
export VCPKG_DISABLE_METRICS

# The processing of the sound, room correction and the rendering for
# headphones, comes from the Convolver project, if it is checked out beside
# this one, or where CONVOLVER says; CONVOLVER= builds without.
convolver=${CONVOLVER-$root/../Convolver}
if [ -n "$convolver" ] && [ -f "$convolver/src/convolver.cpp" ]; then
    convolver=$(cd "$convolver" && pwd)
else
    convolver=
fi

# Convolver renders for headphones with the Open Audio Renderer, which is its
# submodule third_party/oar, or another checkout of the renderer where OAR
# says; OAR= builds without. The renderer has its own build, which Convolver's
# Makefile runs: it needs cmake 3.28 and, the first time, the network for what
# it depends on.
oar=${OAR-$convolver/third_party/oar}
if [ -n "$convolver" ] && [ -z "${OAR+set}" ] && [ ! -f "$oar/include/oar.h" ]; then
    echo "build.sh: no renderer in $oar, so no headphones: git -C $convolver submodule update --init third_party/oar" >&2
fi
if [ -n "$convolver" ] && [ -n "$oar" ] && [ -f "$oar/include/oar.h" ]; then
    oar=$(cd "$oar" && pwd)
    CMAKE_GENERATOR=Ninja make -C "$convolver" OAR="$oar" OAR_DIR="$here/build/oar" renderer
else
    oar=
fi

cmake -S "$here" -B "$here/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$vcpkg/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_MANIFEST_DIR="$here" \
    -DVCPKG_INSTALLED_DIR="$here/build/vcpkg_installed" \
    -DVCPKG_OVERLAY_TRIPLETS="$rk/triplets" \
    -DVCPKG_TARGET_TRIPLET="$triplet" \
    -DCONVOLVER="$convolver" \
    -DOAR="$oar"
cmake --build "$here/build"
