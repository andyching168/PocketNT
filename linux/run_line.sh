#!/usr/bin/env bash
# Launch LINE Desktop natively on Linux x86-64 via PocketNT + seamless multi-window Wayland.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
export POCKETNT_SEAMLESS="${POCKETNT_SEAMLESS:-1}"
export POCKETNT_APP_ID="${POCKETNT_APP_ID:-pocketnt-line}"
exec "$DIR/run_pocketnt.sh" 'C:\Users\user\AppData\Local\LINE\bin\LineLauncher.exe' "$@"
