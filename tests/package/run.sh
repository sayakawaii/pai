#!/usr/bin/env bash
# Installs PAI from an existing build tree into a staging prefix, then builds
# the example driver (C99, via CMake and via pkg-config), the example
# application and the C API examples against that prefix only, and runs them.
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

# The northbound C API, from C via pai.pc and from Python via ctypes.
cc -std=c99 -pedantic -Wall -Werror $(pkg-config --cflags pai) "$SRC/examples/c/pai_info.c" \
  $(pkg-config --libs pai) -Wl,-rpath,"$(pkg-config --variable=libdir pai)" -o "$WORK/pai-info"
"$WORK/pai-info" "$WORK/drv/libpai_drv_skeleton.so" chip=c-api | grep -qx 'model: c-api'
if [[ -f "$PREFIX/lib/pai/libpai_drv_vpai.so" ]] && command -v python3 >/dev/null; then
  PAI_DRIVER_PATH="$PREFIX/lib/pai" PAI_C_LIBRARY="$PREFIX/lib/libpai_c.so" \
    python3 "$SRC/examples/python/pai_bringup.py" | grep -q 'state O5'
fi

# The installed OpenOLT agent starts on the installed vpai and libpai_c.
if [[ -x "$PREFIX/bin/pai-openolt-agent" ]]; then
  "$PREFIX/bin/pai-openolt-agent" --help 2>&1 | grep -q -- '--driver'
fi

# The installed conformance runner finds the installed vpai and its fixture.
if [[ -x "$PREFIX/bin/pai-conformance" ]]; then
  PAI_DRIVER_PATH="$PREFIX/lib/pai" PAI_CONFORMANCE_REPORT="$WORK/report.json" "$PREFIX/bin/pai-conformance" \
    --gtest_filter='Core.ReportsIdentityAndCapabilities:Alarms.LosRaisedAndClearedOnRecovery' >/dev/null
  grep -q '"fixture": ".*libpai_fixture_vpai.so"' "$WORK/report.json"
  grep -q '"verdict": "PASS"' "$WORK/report.json"
fi
echo "package check passed"
