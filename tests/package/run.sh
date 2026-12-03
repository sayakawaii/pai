#!/usr/bin/env bash
# Installs PAI from an existing build tree into a staging prefix, then builds
# the example driver (C99, via CMake and via pkg-config) and the example
# application against that prefix only, and runs the application on the
# example driver.
#   tests/package/run.sh <build dir>
set -euo pipefail

BUILD="$(cd "${1:?build dir}" && pwd)"
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
PREFIX="$WORK/prefix"

cmake --install "$BUILD" --prefix "$PREFIX" >/dev/null

cmake -S "$SRC/examples/driver-skeleton" -B "$WORK/drv" -G Ninja -DCMAKE_PREFIX_PATH="$PREFIX" >/dev/null
cmake --build "$WORK/drv"

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"
cc -std=c99 -pedantic -Wall -Werror -shared -fPIC $(pkg-config --cflags pai-drv) \
  "$SRC/examples/driver-skeleton/skeleton.c" -o "$WORK/libpai_drv_skeleton_pc.so"

cmake -S "$SRC/examples/app" -B "$WORK/app" -G Ninja -DCMAKE_PREFIX_PATH="$PREFIX" >/dev/null
cmake --build "$WORK/app"

out="$("$WORK/app/pai-example-app" "$WORK/drv/libpai_drv_skeleton.so" chip=pci-0000:01:00.0)"
echo "$out"
grep -qx 'vendor: Example' <<<"$out"
grep -qx 'model: pci-0000:01:00.0' <<<"$out"
"$WORK/app/pai-example-app" "$WORK/libpai_drv_skeleton_pc.so" | grep -qx 'vendor: Example'
echo "package check passed"
