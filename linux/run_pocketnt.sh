#!/usr/bin/env bash
# Launch a Windows x64 program natively on Linux x86-64 via PocketNT + Wayland.
# Usage:
#   ./linux/run_pocketnt.sh notepad.exe
#   POCKETNT_SEAMLESS=1 ./linux/run_pocketnt.sh 'C:\Path\To\App.exe'
set -euo pipefail

# Desktop launchers (.desktop / systemd scopes) often default to RLIMIT_NOFILE=1024,
# which large Qt/Win32 apps like LINE easily exhaust.
ulimit -n 65536 2>/dev/null || ulimit -n 16384 2>/dev/null || true

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$REPO/build/linux-x64"

if [[ -n "${POCKETNT_ROOTFS:-}" ]]; then
    ROOTFS="$POCKETNT_ROOTFS"
elif [[ -d "$REPO/rootfs" ]]; then
    ROOTFS="$REPO/rootfs"
elif [[ -d "$REPO/../rootfs" ]]; then
    ROOTFS="$(cd "$REPO/../rootfs" && pwd)"
else
    echo "ERROR: rootfs not found. Set POCKETNT_ROOTFS=/path/to/rootfs or place rootfs/ in $REPO/rootfs." >&2
    exit 1
fi

SESSION="pocketnt-$$"
WIDTH="${POCKETNT_WIDTH:-1280}"
HEIGHT="${POCKETNT_HEIGHT:-800}"

if [[ $# -eq 0 ]]; then
    set -- notepad.exe
fi

cleanup() {
    if [[ -n "${PNT_PID:-}" ]]; then
        kill -TERM -- "-$PNT_PID" 2>/dev/null || true
        sleep 0.5
        kill -9 -- "-$PNT_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

# Ensure no stale PocketNT session is holding locks on the same rootfs (e.g. catroot2 / app DB).
if pgrep -f "pocketnt.*--root $ROOTFS" >/dev/null 2>&1; then
    pkill -TERM -f "pntwayland --session pocketnt-" 2>/dev/null || true
    pkill -TERM -f "pocketnt.*--root $ROOTFS" 2>/dev/null || true
    sleep 0.5
    pkill -9 -f "pntwayland --session pocketnt-" 2>/dev/null || true
    pkill -9 -f "pocketnt.*--root $ROOTFS" 2>/dev/null || true
fi

EXTRA_ARGS=()
if [[ "${POCKETNT_VERBOSE:-0}" == "1" ]]; then
    EXTRA_ARGS+=(-v)
fi
if [[ -n "${POCKETNT_LOG:-}" ]]; then
    EXTRA_ARGS+=(--log "$POCKETNT_LOG")
fi

setsid "$BIN/pocketnt" "${EXTRA_ARGS[@]}" --root "$ROOTFS" --drive "H=$HOME=LinuxHome" --session "$SESSION" &
PNT_PID=$!

MODE_FLAG="--desktop"
if [[ "${POCKETNT_SEAMLESS:-0}" == "1" ]]; then
    MODE_FLAG="--seamless"
fi

WL_ARGS=()
if [[ -n "${POCKETNT_APP_ID:-}" ]]; then
    WL_ARGS+=(--app-id "$POCKETNT_APP_ID")
fi

"$BIN/pntwayland" --session "$SESSION" "$MODE_FLAG" --width "$WIDTH" --height "$HEIGHT" "${WL_ARGS[@]}" --run "$@"
