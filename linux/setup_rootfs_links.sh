#!/usr/bin/env bash
# Post-setup helper for a freshly created PocketNT Windows rootfs on Linux:
#   1. Symlinks Windows user folders (Desktop/Downloads/Documents/Pictures/Music/Videos) to Linux XDG dirs.
#   2. Creates C:\Windows\System32\pntshell.exe placeholder (intercepted by PocketNT kernel for xdg-open URLs).
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
ROOTFS="${1:-${POCKETNT_ROOTFS:-$REPO/rootfs}}"

if [[ ! -d "$ROOTFS/Windows/System32" ]]; then
    echo "ERROR: $ROOTFS does not look like a PocketNT Windows rootfs." >&2
    exit 1
fi

USER_DIR="$ROOTFS/Users/user"
mkdir -p "$USER_DIR"

link_xdg() {
    local win_name="$1"
    local xdg_key="$2"
    local fallback="$3"
    local target
    target="$(xdg-user-dir "$xdg_key" 2>/dev/null || echo "$HOME/$fallback")"
    [[ -d "$target" ]] || mkdir -p "$target"
    local dst="$USER_DIR/$win_name"
    if [[ -L "$dst" ]]; then
        ln -sfn "$target" "$dst"
    elif [[ -d "$dst" ]]; then
        if [[ -z "$(ls -A "$dst")" ]]; then
            rmdir "$dst"
            ln -s "$target" "$dst"
        else
            echo "Skipping $dst (non-empty directory; move its files and re-run if you want it symlinked)."
            return
        fi
    else
        ln -s "$target" "$dst"
    fi
    echo "Linked $win_name -> $target"
}

link_xdg Desktop   DESKTOP   Desktop
link_xdg Downloads DOWNLOAD  Downloads
link_xdg Documents DOCUMENTS Documents
link_xdg Pictures  PICTURES  Pictures
link_xdg Music     MUSIC     Music
link_xdg Videos    VIDEOS    Videos

if [[ ! -f "$ROOTFS/Windows/System32/pntshell.exe" && -f "$ROOTFS/Windows/System32/whoami.exe" ]]; then
    cp "$ROOTFS/Windows/System32/whoami.exe" "$ROOTFS/Windows/System32/pntshell.exe"
    echo "Created placeholder C:\\Windows\\System32\\pntshell.exe for native URL/file dispatch"
fi
