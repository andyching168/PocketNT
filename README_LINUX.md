# Linux x86-64 + Wayland Fork (based on PocketNT)

This branch (`linux-x64-port`) is an **unofficial community fork based on [PocketNT](https://github.com/everettjf/PocketNT)**, adding **Linux x86-64** support with a native **Wayland** frontend (`pntwayland`) and GNOME/Freedesktop desktop integration — enabling Windows x64 applications (such as **LINE Desktop**) to run directly on Linux without Wine or a VM.

> **Disclaimer & Additional Terms**: This is an independent fork based on PocketNT and is not affiliated with, checked, or endorsed by the PocketNT authors. If you publish or redistribute modified builds derived from this branch, please follow the naming and icon rules in [ADDITIONAL-TERMS.md](ADDITIONAL-TERMS.md).
>
> **Important**: This repository contains **only open-source code and Linux integration scripts** (GPLv3). It does **not** include any Windows DLLs, Windows ISOs, or proprietary applications. You must supply your own official Windows 11 x64 ISO to build `rootfs/`.

---

## Features Added on Linux x86-64

- **Native Wayland Multi-Window Seamless Mode (`--seamless`)**:
  - 1 Windows top-level window = 1 native Linux `xdg_toplevel` window (`pntwayland.cpp`).
  - Independent unclipped popup menus (`xdg_popup`), client-side edge/corner resize, maximize/restore sync, and `wp_cursor_shape_v1` cursor mapping.
  - Premultiplied `ARGB8888` real-time window transparency.
  - Wayland `app_id` and `xdg-toplevel-icon-v1` support for Dock/panel icon grouping.
- **Native Chinese / CJK Input Method (`zwp_text_input_v3`)**:
  - Direct integration with Linux IMEs (IBus / Fcitx5 on Wayland) without duplicate characters.
  - Caret-anchored preedit composition overlay rendered with `msjh.ttc`.
- **Native Wayland Bidirectional Clipboard (`wl_data_device`)**:
  - Syncs text and images (BMP/PNG) between Windows apps and Linux without external `wl-copy`/`wl-paste` hacks.
  - Handles Qt6/OLE delayed-rendered clipboard formats (`WM_RENDERFORMAT`).
- **Desktop Integration**:
  - **System Tray (`pnttray.py`)**: Bridges Win32 `Shell_NotifyIconW` (`Shell_TrayWnd`) to `org.kde.StatusNotifierItem` + `com.canonical.dbusmenu`.
  - **Notifications**: Bridges `NIF_INFO` to `org.freedesktop.Notifications` (clickable to focus app) and supports standalone topmost popup toasts.
  - **Hyperlinks & File Manager**: Routes `http`/`https` URLs to Linux `xdg-open` and `explorer.exe /select,<path>` to `org.freedesktop.FileManager1.ShowItems`.
  - **Linux Filesystem**: Maps `H:` to `$HOME`, `Z:` to `/`, and symlinks `Desktop`/`Downloads`/`Documents`/`Pictures`/`Music`/`Videos` to Linux XDG directories.
  - **Optional GNOME Always-on-Top Extension**: `linux/gnome-extension/pocketnt-ontop@pocketnt/` bridges `WS_EX_TOPMOST` on GNOME Shell Wayland.

---

## 1. Install Build & Runtime Dependencies

### Fedora
```bash
sudo dnf install -y \
  cmake ninja-build gcc-c++ pkg-config \
  wayland-devel wayland-protocols-devel libxkbcommon-devel \
  alsa-lib-devel wimlib-utils \
  python3-gobject gtk3
```

### Ubuntu / Debian
```bash
sudo apt install -y \
  cmake ninja-build g++ pkg-config \
  libwayland-dev wayland-protocols libxkbcommon-dev \
  libasound2-dev wimtools \
  python3-gi gir1.2-glib-2.0
```

### Arch Linux
```bash
sudo pacman -S --needed \
  cmake ninja gcc pkgconf \
  wayland wayland-protocols libxkbcommon \
  alsa-lib wimlib \
  python-gobject
```

---

## 2. Build

```bash
./linux/build_linux.sh
```

This builds:
- `build/linux-x64/pocketnt` (NT kernel & syscall layer)
- `build/linux-x64/pntsetup` (Windows ISO rootfs extractor)
- `build/linux-x64/pntwayland` (Native Wayland display/input/clipboard client)
- `build/linux-x64/pntsound` (Optional ALSA/PipeWire audio server)

---

## 3. Create Windows 11 x64 `rootfs/`

Download an official **Windows 11 x64 ISO** from Microsoft and extract a minimal `rootfs/` using `pntsetup`:

```bash
./build/linux-x64/pntsetup --iso /path/to/Win11_x64.iso --out ./rootfs
./linux/setup_rootfs_links.sh ./rootfs
```

Verify with Notepad:
```bash
./linux/run_pocketnt.sh notepad.exe
```

---

## 4. Example: Running LINE Desktop

1. Download the official Windows installer (`LineInst.exe`) from https://line.me.
2. Run the installer:
   ```bash
   ./linux/run_pocketnt.sh "Z:$(realpath LineInst.exe)"
   ```
3. Launch LINE in seamless multi-window Wayland mode:
   ```bash
   ./linux/run_line.sh
   ```

### Optional: GNOME Always-on-Top Extension (for Pin / Keep Above)
```bash
ln -sfn "$(pwd)/linux/gnome-extension/pocketnt-ontop@pocketnt" \
  ~/.local/share/gnome-shell/extensions/pocketnt-ontop@pocketnt
# Log out and log back in to GNOME Shell, then enable:
gnome-extensions enable pocketnt-ontop@pocketnt
```

---

## Environment Variables

| Variable | Default | Description |
|---|---|---|
| `POCKETNT_ROOTFS` | `./rootfs` or `../rootfs` | Path to Windows rootfs |
| `POCKETNT_SEAMLESS` | `0` (`1` in `run_line.sh`) | `1` = 1:1 native Wayland windows, `0` = single desktop window |
| `POCKETNT_APP_ID` | *(empty)* | Wayland `xdg_toplevel` app ID (for `.desktop` icon matching) |
| `POCKETNT_WIDTH` / `POCKETNT_HEIGHT` | `1280` / `800` | Initial virtual screen dimensions |
| `POCKETNT_VERBOSE` | `0` | Set to `1` for verbose kernel logging |
| `POCKETNT_LOG` | *(stderr)* | Write kernel logs to a file |

---

## License

Same as upstream PocketNT: **GNU General Public License v3.0** (see [LICENSE](LICENSE)).
