#!/usr/bin/env bash
# Build PocketNT + native Wayland frontend (pntwayland) + ALSA sound bridge (pntsound) for Linux x86-64.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$REPO/build/linux-x64"
WL_DIR="$BUILD/wayland"
JOBS="$(nproc 2>/dev/null || echo 4)"

echo "==> Configuring CMake in $BUILD"
GENERATOR_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    GENERATOR_ARGS=(-G Ninja)
fi
cmake -S "$REPO/kernel" -B "$BUILD" "${GENERATOR_ARGS[@]}" -DCMAKE_BUILD_TYPE=Release

echo "==> Building pocketnt and pntsetup"
cmake --build "$BUILD" --target pocketnt pntsetup -j"$JOBS"

echo "==> Generating Wayland client protocol headers/sources"
WP_DIR="$(pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null || echo /usr/share/wayland-protocols)"
mkdir -p "$WL_DIR"

declare -A PROTOS=(
    ["xdg-shell"]="stable/xdg-shell/xdg-shell.xml"
    ["text-input-unstable-v3"]="unstable/text-input/text-input-unstable-v3.xml"
    ["tablet-unstable-v2"]="unstable/tablet/tablet-unstable-v2.xml"
    ["cursor-shape-v1"]="staging/cursor-shape/cursor-shape-v1.xml"
    ["xdg-toplevel-icon-v1"]="staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml"
)

WL_OBJS=()
for name in xdg-shell text-input-unstable-v3 tablet-unstable-v2 cursor-shape-v1 xdg-toplevel-icon-v1; do
    xml="$WP_DIR/${PROTOS[$name]}"
    if [[ ! -f "$xml" ]]; then
        echo "ERROR: missing Wayland protocol XML: $xml" >&2
        echo "Please install wayland-protocols (e.g. wayland-protocols-devel / wayland-protocols)." >&2
        exit 1
    fi
    wayland-scanner client-header "$xml" "$WL_DIR/${name}-client-protocol.h"
    wayland-scanner private-code  "$xml" "$WL_DIR/${name}-client-protocol.c"
    gcc -O2 -c "$WL_DIR/${name}-client-protocol.c" -o "$WL_DIR/${name}-client-protocol.o"
    WL_OBJS+=("$WL_DIR/${name}-client-protocol.o")
done

echo "==> Building pntwayland"
g++ -O2 -std=c++20 -Wall -Wextra -Wno-missing-field-initializers \
    -I"$WL_DIR" \
    "$REPO/linux/pntwayland.cpp" \
    "${WL_OBJS[@]}" \
    -o "$BUILD/pntwayland" \
    -lwayland-client -lxkbcommon -lpthread

if pkg-config --exists alsa 2>/dev/null; then
    echo "==> Building pntsound (ALSA/PipeWire)"
    g++ -O2 -std=c++20 -Wall -Wextra -Wno-unused-parameter \
        "$REPO/linux/pntsound_linux.cpp" \
        -o "$BUILD/pntsound" \
        -lasound -lpthread
else
    echo "==> Skipping pntsound (alsa-lib development headers not found)"
fi

echo "==> Done! Binaries in $BUILD:"
ls -lh "$BUILD/pocketnt" "$BUILD/pntsetup" "$BUILD/pntwayland" "$BUILD/pntsound" 2>/dev/null || true
