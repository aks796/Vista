#!/usr/bin/env bash
# build32-msys2.sh -- builds vista.nro on Windows, in MSYS2, without Docker:
# the 32-bit core with mesa-nx's 32-bit SDK, then the 64-bit launcher that
# carries it. ./build32.sh and switch32/launcher/build.sh do the same in Docker.
#
#   DEPS32=<deps32> ./build32-msys2.sh [ninja arguments]
#
# Needs devkitPro (DEVKITPRO, default /opt/devkitpro) with devkitARM, devkitA64,
# libnx and switch-tools, and MSYS2's cmake, ninja, bison, flex and a python with
# Mako. The newest 32-bit SDK in ../mesa-nx/dist (Mesa, deko3d, libnx32) is
# unpacked over devkitPro when it is not there yet. DEPS32 is the folder with the
# 32-bit FFmpeg and OpenSSL (deps32 in mesa-nx32's release zip), default ../deps32
# or build32/sdk/deps32.
# Output: build32/vita3k32.nsp and switch32/launcher/vista.nro.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
export DEVKITARM="$DEVKITPRO/devkitARM" DEVKITA64="$DEVKITPRO/devkitA64"
build="${BUILD32:-$root/build32}"
deps="${DEPS32:-$root/../deps32}"
[[ -d "$deps" ]] || deps="$root/build32/sdk/deps32"
deps="$(cd "$deps" && pwd)"

sdk="$(printf '%s\n' "$root"/../mesa-nx/dist/mesa-*-switch32-horizon-sdk.zip | sort -V | tail -n 1)"
if [[ -f "$sdk" ]]; then
    sha256="$(sha256sum < "$sdk")"
    if [[ "$(cat "$DEVKITPRO/libnx32/.sha256" 2>/dev/null)" != "$sha256" ]]; then
        bsdtar -xmf "$sdk" -C "$DEVKITPRO" --strip-components 2
        echo "$sha256" > "$DEVKITPRO/libnx32/.sha256"
    fi
elif [[ ! -f "$DEVKITPRO/cmake/Switch32.cmake" ]]; then
    echo "No 32-bit SDK in $DEVKITPRO, and no $sdk." >&2
    exit 2
fi

# MSYS2's own tools before any other cmake, ninja or git
export PATH="$DEVKITPRO/tools/bin:$DEVKITARM/bin:$DEVKITA64/bin:/usr/bin:$PATH"
mkdir -p "$build/tmp"
export TMPDIR="$build/tmp"
TEMP="$(cygpath -m "$TMPDIR")"
export TEMP TMP="$TEMP"

# A folder that was configured with another toolchain starts over.
if [[ ! -f "$build/build.ninja" ]] || ! grep -q "^CMAKE_C_COMPILER:.*=$DEVKITARM/bin/" "$build/CMakeCache.txt"; then
    cmake --fresh -S "$root" -B "$build" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$root/switch32/cmake/Switch32.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DSWITCH32_DEPS="$deps" \
        -DBUILD_TESTING=OFF
fi
ninja -C "$build" "$@" vita3k_nro

ls -l "$build/vista.nro"
