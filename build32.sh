#!/bin/sh
# build32.sh -- builds the 32-bit (AArch32) Switch Vita3K in vita2hos's
# toolchain image, with the patched libnx32 mounted over the image's (as the
# ports, mesa-switch32 and deps32 do).
#
#   ./build32.sh            configure and build
#   ./build32.sh configure  configure only
#   ./build32.sh shell      a shell in the build environment
#
# Inputs (override with the environment):
#   DEPS32   ../deps32 (toolchain file, OpenSSL, FFmpeg, crt0)
#   MESA32   mesa-switch32's install prefix
#   LIBNX32  libnx32's install prefix, with deko3d (mesa-nx's deko3d branch, make SWITCH32=1 install)
# Output: build32/vita3k/vita3k (ELF) and build32/vita3k32.nso.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
DEPS32="$(cd "${DEPS32:-$HERE/../deps32}" && pwd)"
MESA32="$(cd "${MESA32:-$HERE/../../libraries/mesa32-26/build32/prefix}" && pwd)"
LIBNX32="$(cd "${LIBNX32:-$HERE/../../libraries/libnx32/prefix}" && pwd)"
NX=/opt/devkitpro/libnx32
JOBS="${JOBS:-8}"
step="${1:-build}"

configure='cmake -S /work -B /work/build32 -G "Unix Makefiles" \
  -DCMAKE_TOOLCHAIN_FILE=/work/switch32/cmake/Switch32.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DSWITCH_OPENSSL_DIR=/deps32/src/openssl-4.0.1 \
  -DSWITCH32_MESA=/mesa \
  -DBUILD_TESTING=OFF'
case "$step" in
  configure) cmd="$configure" ;;
  build) cmd="$configure && cmake --build /work/build32 --target vita3k_nro -j$JOBS -- -k" ;;
  shell) cmd="bash" ;;
  *) echo "unknown step $step (build, configure, shell)" >&2; exit 1 ;;
esac

tty=""
[ "$step" = shell ] && tty="-it"
exec docker run --rm $tty --platform linux/amd64 \
  -v "$HERE:/work" -v "$DEPS32:/deps32" -v "$MESA32:/mesa:ro" \
  -v "$LIBNX32/include/switch:$NX/include/switch:ro" \
  -v "$LIBNX32/include/switch.h:$NX/include/switch.h:ro" \
  -v "$LIBNX32/lib/libnx.a:$NX/lib/libnx.a:ro" \
  -v "$LIBNX32/lib/libnxd.a:$NX/lib/libnxd.a:ro" \
  -v "$LIBNX32/include/deko3d.h:$NX/include/deko3d.h:ro" \
  -v "$LIBNX32/include/deko3d.hpp:$NX/include/deko3d.hpp:ro" \
  -v "$LIBNX32/lib/libdeko3d.a:$NX/lib/libdeko3d.a:ro" \
  -v "$LIBNX32/switch32.ld:$NX/switch32.ld:ro" \
  -w /work ghcr.io/vita2hos/devcontainer/vita2hos:latest bash -lc "$cmd"
