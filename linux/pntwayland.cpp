// Native Linux Wayland display frontend for PocketNT.
// Supports both:
//   --seamless : 1 Windows top-level window = 1 native Linux Wayland xdg_toplevel window
//                (no blue desktop container; native GNOME move/resize/minimize/close + IME + clipboard)
//   --desktop  : single desktop Wayland window (default when --seamless is not passed)
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cursor-shape-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

namespace {

struct App;

struct ViewWin {
    App* app = nullptr;
    uint64_t hwnd = 0;  // 0 = desktop mode, >0 = individual Windows top-level window

    int sock = -1;
    std::mutex sock_mu;
    std::string rx_buf;

    wl_surface* surface = nullptr;
    xdg_surface* xdg_surf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    xdg_popup* popup = nullptr;
    ViewWin* parent = nullptr;
    bool is_popup = false;
    int rel_x = 0, rel_y = 0;

    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    int frame_fd = -1;

    int width = 1280, height = 800;
    int buf_w = 0, buf_h = 0, buf_stride = 0, buf_header = 0;
    int ptr_x = 0, ptr_y = 0;
    bool resizable = true;
    bool maximized = false;
    bool topmost = false;
    bool configured = false;
    bool closing = false;
    uint32_t win_cursor = 32512;  // IDC_ARROW
    std::string title;
    std::string app_id;
};

struct App {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm_base = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    wp_cursor_shape_manager_v1* cursor_shape_mgr = nullptr;
    wp_cursor_shape_device_v1* cursor_shape_dev = nullptr;
    zwp_text_input_manager_v3* text_input_mgr = nullptr;
    zwp_text_input_v3* text_input = nullptr;
    xdg_toplevel_icon_manager_v1* icon_mgr = nullptr;
    wl_data_device_manager* data_dev_mgr = nullptr;
    wl_data_device* data_dev = nullptr;
    wl_data_offer* sel_offer = nullptr;
    wl_data_source* data_src = nullptr;
    std::string src_data;
    bool src_is_bmp = false;
    std::string last_win_clip;
    std::mutex clip_mu;

    xkb_context* xkb_ctx = nullptr;
    xkb_keymap* xkb_map = nullptr;
    xkb_state* xkb_st = nullptr;

    std::string session;
    std::string app_id_override;
    bool seamless = false;
    int init_w = 1280, init_h = 800;

    // Desktop/control socket (in seamless mode: sends "z 0 0" and receives window list & clipboard)
    int ctrl_sock = -1;
    std::mutex ctrl_mu;
    std::string ctrl_rx;

    std::vector<std::unique_ptr<ViewWin>> wins;
    ViewWin* ptr_win = nullptr;
    ViewWin* kbd_win = nullptr;
    ViewWin* ti_win = nullptr;

    uint32_t last_enter_serial = 0;
    uint32_t last_btn_serial = 0;
    uint32_t last_input_serial = 0;
    uint32_t last_wl_shape = 0;
    uint32_t buttons = 0;
    bool held_vk[256] = {};

    bool ti_entered = false;
    bool ti_has_commit = false;
    bool ti_has_preedit = false;
    std::string ti_pending_commit;
    std::string ti_pending_preedit;
    std::string ti_last_preedit;

    bool had_win = false;
    int64_t empty_since_ms = 0;
    bool tray_active = false;
    pid_t tray_pid = -1;
    int tray_in_fd = -1;
    int tray_out_fd = -1;
    std::string tray_rx;
    bool running = true;
};

bool send_raw_fd(int fd, std::mutex& mu, const std::string& s) {
    if (fd < 0) return false;
    std::lock_guard<std::mutex> lk(mu);
    std::string out = s + "\n";
    const char* p = out.data();
    size_t left = out.size();
    while (left > 0) {
        ssize_t n = ::send(fd, p, left, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n;
        left -= static_cast<size_t>(n);
    }
    return true;
}

void send_win(ViewWin* w, const std::string& s) {
    if (!w || w->closing) return;
    if (!send_raw_fd(w->sock, w->sock_mu, s)) w->closing = true;
}

void send_ctrl(App* a, const std::string& s) {
    if (a->seamless) {
        if (!send_raw_fd(a->ctrl_sock, a->ctrl_mu, s)) a->running = false;
    } else if (!a->wins.empty()) {
        send_win(a->wins[0].get(), s);
    }
}

ViewWin* find_win_by_surface(App* a, wl_surface* surf) {
    if (!surf) return nullptr;
    for (auto& w : a->wins)
        if (!w->closing && w->surface == surf) return w.get();
    return nullptr;
}

ViewWin* find_win_by_hwnd(App* a, uint64_t hwnd) {
    for (auto& w : a->wins)
        if (!w->closing && w->hwnd == hwnd) return w.get();
    return nullptr;
}

// ---- Wayland clipboard bridge (text + DIB/BMP image via wl-copy / wl-paste) ---------------

std::string unescape_clip(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            if (s[i + 1] == 'n') { out.push_back('\n'); ++i; continue; }
            if (s[i + 1] == '\\') { out.push_back('\\'); ++i; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string escape_clip(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n') out += "\\n";
        else if (c == '\\') out += "\\\\";
        else out.push_back(c);
    }
    return out;
}

bool read_cmd_output(const char* const argv[], std::string& out, size_t max_bytes = 20 * 1024 * 1024) {
    int pfd[2];
    if (pipe(pfd) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        ::close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::close(pfd[1]);
        execvp(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
    ::close(pfd[1]);
    if (pid < 0) { ::close(pfd[0]); return false; }
    out.clear();
    char buf[8192];
    ssize_t n;
    while ((n = ::read(pfd[0], buf, sizeof(buf))) > 0) {
        if (out.size() + static_cast<size_t>(n) > max_bytes) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 && !out.empty();
}

void write_wl_copy(const char* mime, const void* data, size_t len) {
    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        ::close(pfd[1]);
        dup2(pfd[0], STDIN_FILENO);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::close(pfd[0]);
        execlp("wl-copy", "wl-copy", "--type", mime, static_cast<char*>(nullptr));
        _exit(127);
    }
    ::close(pfd[0]);
    if (pid > 0) {
        const char* p = static_cast<const char*>(data);
        size_t left = len;
        while (left > 0) {
            ssize_t n = ::write(pfd[1], p, left);
            if (n <= 0) break;
            p += n;
            left -= static_cast<size_t>(n);
        }
    }
    ::close(pfd[1]);
}

void sync_linux_clipboard_to_win(App* a) {
    std::string types;
    const char* list_argv[] = {"wl-paste", "--list-types", nullptr};
    if (!read_cmd_output(list_argv, types, 65536)) return;

    if (types.find("image/bmp") != std::string::npos || types.find("image/png") != std::string::npos) {
        std::string bmp;
        if (types.find("image/bmp") != std::string::npos) {
            const char* bmp_argv[] = {"wl-paste", "--type", "image/bmp", nullptr};
            read_cmd_output(bmp_argv, bmp);
        } else {
            const char* py_argv[] = {
                "python3", "-c",
                "import subprocess,io,sys; from PIL import Image; "
                "d=subprocess.check_output(['wl-paste','--type','image/png']); "
                "im=Image.open(io.BytesIO(d)).convert('RGB'); "
                "b=io.BytesIO(); im.save(b,'BMP'); sys.stdout.buffer.write(b.getvalue())",
                nullptr};
            read_cmd_output(py_argv, bmp);
        }
        if (bmp.size() > 54 && bmp[0] == 'B' && bmp[1] == 'M' && bmp.size() < 16 * 1024 * 1024) {
            static const char hex[] = "0123456789abcdef";
            std::string line = "I ";
            line.reserve(2 + (bmp.size() - 14) * 2);
            for (size_t i = 14; i < bmp.size(); ++i) {
                uint8_t b = static_cast<uint8_t>(bmp[i]);
                line.push_back(hex[b >> 4]);
                line.push_back(hex[b & 15]);
            }
            send_ctrl(a, line);
            return;
        }
    }
    if (types.find("text/plain") != std::string::npos) {
        std::string txt;
        const char* txt_argv[] = {"wl-paste", "--no-newline", "--type", "text/plain;charset=utf-8", nullptr};
        if (!read_cmd_output(txt_argv, txt, 100000)) {
            const char* txt2_argv[] = {"wl-paste", "--no-newline", nullptr};
            if (!read_cmd_output(txt2_argv, txt, 100000)) return;
        }
        send_ctrl(a, "p " + escape_clip(txt));
    }
}

uint8_t evdev_to_vk(uint32_t code) {
    switch (code) {
        case KEY_ESC: return 0x1B;
        case KEY_1: return '1'; case KEY_2: return '2'; case KEY_3: return '3';
        case KEY_4: return '4'; case KEY_5: return '5'; case KEY_6: return '6';
        case KEY_7: return '7'; case KEY_8: return '8'; case KEY_9: return '9';
        case KEY_0: return '0';
        case KEY_MINUS: return 0xBD; case KEY_EQUAL: return 0xBB;
        case KEY_BACKSPACE: return 0x08; case KEY_TAB: return 0x09;
        case KEY_Q: return 'Q'; case KEY_W: return 'W'; case KEY_E: return 'E';
        case KEY_R: return 'R'; case KEY_T: return 'T'; case KEY_Y: return 'Y';
        case KEY_U: return 'U'; case KEY_I: return 'I'; case KEY_O: return 'O';
        case KEY_P: return 'P';
        case KEY_LEFTBRACE: return 0xDB; case KEY_RIGHTBRACE: return 0xDD;
        case KEY_ENTER: case KEY_KPENTER: return 0x0D;
        case KEY_LEFTCTRL: return 0xA2; case KEY_RIGHTCTRL: return 0xA3;
        case KEY_A: return 'A'; case KEY_S: return 'S'; case KEY_D: return 'D';
        case KEY_F: return 'F'; case KEY_G: return 'G'; case KEY_H: return 'H';
        case KEY_J: return 'J'; case KEY_K: return 'K'; case KEY_L: return 'L';
        case KEY_SEMICOLON: return 0xBA; case KEY_APOSTROPHE: return 0xDE;
        case KEY_GRAVE: return 0xC0;
        case KEY_LEFTSHIFT: return 0xA0; case KEY_RIGHTSHIFT: return 0xA1;
        case KEY_BACKSLASH: return 0xDC;
        case KEY_Z: return 'Z'; case KEY_X: return 'X'; case KEY_C: return 'C';
        case KEY_V: return 'V'; case KEY_B: return 'B'; case KEY_N: return 'N';
        case KEY_M: return 'M';
        case KEY_COMMA: return 0xBC; case KEY_DOT: return 0xBE; case KEY_SLASH: return 0xBF;
        case KEY_LEFTALT: return 0xA4; case KEY_RIGHTALT: return 0xA5;
        case KEY_SPACE: return 0x20; case KEY_CAPSLOCK: return 0x14;
        case KEY_F1: return 0x70; case KEY_F2: return 0x71; case KEY_F3: return 0x72;
        case KEY_F4: return 0x73; case KEY_F5: return 0x74; case KEY_F6: return 0x75;
        case KEY_F7: return 0x76; case KEY_F8: return 0x77; case KEY_F9: return 0x78;
        case KEY_F10: return 0x79; case KEY_F11: return 0x7A; case KEY_F12: return 0x7B;
        case KEY_HOME: return 0x24; case KEY_UP: return 0x26; case KEY_PAGEUP: return 0x21;
        case KEY_LEFT: return 0x25; case KEY_RIGHT: return 0x27; case KEY_END: return 0x23;
        case KEY_DOWN: return 0x28; case KEY_PAGEDOWN: return 0x22;
        case KEY_INSERT: return 0x2D; case KEY_DELETE: return 0x2E;
        case KEY_LEFTMETA: return 0x5B; case KEY_RIGHTMETA: return 0x5C;
        default: return 0;
    }
}

// ---- Wayland pointer & cursor shape -------------------------------------------------------

void maybe_create_cursor_shape(App* a) {
    if (a->cursor_shape_dev || !a->cursor_shape_mgr || !a->pointer) return;
    a->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(a->cursor_shape_mgr, a->pointer);
}

uint32_t border_resize_edge(const ViewWin* w, int x, int y) {
    if (!w || !w->hwnd || !w->resizable || w->maximized) return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    constexpr int kEdge = 5;
    constexpr int kCorner = 14;
    const bool near_l = x < kEdge, near_r = x >= w->width - kEdge;
    const bool near_t = y < kEdge, near_b = y >= w->height - kEdge;
    if (!near_l && !near_r && !near_t && !near_b) return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    const bool cl = x < kCorner, cr = x >= w->width - kCorner;
    const bool ct = y < kCorner, cb = y >= w->height - kCorner;
    if (cl && ct) return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    if (cr && ct) return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    if (cl && cb) return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    if (cr && cb) return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    if (near_l) return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    if (near_r) return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    if (near_t) return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    if (near_b) return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
}

uint32_t idc_to_wl_shape(uint32_t idc) {
    switch (idc) {
        case 32513: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;         // IDC_IBEAM
        case 32514: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT;         // IDC_WAIT
        case 32515: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;    // IDC_CROSS
        case 32516: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;     // IDC_UPARROW
        case 32642: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;  // IDC_SIZENWSE
        case 32643: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;  // IDC_SIZENESW
        case 32644: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;    // IDC_SIZEWE
        case 32645: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;    // IDC_SIZENS
        case 32646: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL;   // IDC_SIZEALL
        case 32648: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;  // IDC_NO
        case 32649: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;      // IDC_HAND
        case 32650: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS;     // IDC_APPSTARTING
        case 32651: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP;         // IDC_HELP
        default:    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;      // IDC_ARROW
    }
}

void update_cursor(App* a, bool force = false) {
    if (!a->pointer || !a->ptr_win || !a->last_enter_serial) return;
    uint32_t edge = border_resize_edge(a->ptr_win, a->ptr_win->ptr_x, a->ptr_win->ptr_y);
    if (edge == XDG_TOPLEVEL_RESIZE_EDGE_NONE && a->ptr_win->win_cursor == 0) {
        if (force || a->last_wl_shape != 0xFFFFFFFFu) {
            a->last_wl_shape = 0xFFFFFFFFu;
            wl_pointer_set_cursor(a->pointer, a->last_enter_serial, nullptr, 0, 0);
        }
        return;
    }
    if (!a->cursor_shape_dev) return;
    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    switch (edge) {
        case XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT:     shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT:    shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT:  shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT: shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_LEFT:         shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_RIGHT:        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_TOP:          shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE; break;
        case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM:       shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE; break;
        default:                                    shape = idc_to_wl_shape(a->ptr_win->win_cursor); break;
    }
    if (force || shape != a->last_wl_shape) {
        a->last_wl_shape = shape;
        wp_cursor_shape_device_v1_set_shape(a->cursor_shape_dev, a->last_enter_serial, shape);
    }
}

void ptr_enter(void* data, wl_pointer*, uint32_t serial, wl_surface* surf, wl_fixed_t x, wl_fixed_t y) {
    auto* a = static_cast<App*>(data);
    a->last_enter_serial = serial;
    a->ptr_win = find_win_by_surface(a, surf);
    if (a->ptr_win) {
        a->ptr_win->ptr_x = wl_fixed_to_int(x);
        a->ptr_win->ptr_y = wl_fixed_to_int(y);
        update_cursor(a, true);
    }
}
void ptr_leave(void* data, wl_pointer*, uint32_t, wl_surface* surf) {
    auto* a = static_cast<App*>(data);
    if (a->ptr_win && a->ptr_win->surface == surf) a->ptr_win = nullptr;
}
void ptr_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto* a = static_cast<App*>(data);
    if (!a->ptr_win) return;
    a->ptr_win->ptr_x = wl_fixed_to_int(x);
    a->ptr_win->ptr_y = wl_fixed_to_int(y);
    update_cursor(a);
    ViewWin* target = a->ptr_win->is_popup && a->ptr_win->parent ? a->ptr_win->parent : a->ptr_win;
    int mx = a->ptr_win->is_popup ? (a->ptr_win->rel_x + a->ptr_win->ptr_x) : a->ptr_win->ptr_x;
    int my = a->ptr_win->is_popup ? (a->ptr_win->rel_y + a->ptr_win->ptr_y) : a->ptr_win->ptr_y;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "m %d %d %u", mx, my, a->buttons);
    send_win(target, buf);
}
void ptr_button(void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t button, uint32_t state) {
    auto* a = static_cast<App*>(data);
    a->last_btn_serial = serial;
    a->last_input_serial = serial;
    if (button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED && a->ptr_win && !a->ptr_win->is_popup) {
        uint32_t edge = border_resize_edge(a->ptr_win, a->ptr_win->ptr_x, a->ptr_win->ptr_y);
        if (edge != XDG_TOPLEVEL_RESIZE_EDGE_NONE && a->seat && a->ptr_win->toplevel) {
            a->buttons &= ~1u;
            xdg_toplevel_resize(a->ptr_win->toplevel, a->seat, serial, edge);
            return;
        }
    }
    uint32_t bit = 0;
    if (button == BTN_LEFT) bit = 1;
    else if (button == BTN_RIGHT) bit = 2;
    else if (button == BTN_MIDDLE) bit = 4;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) a->buttons |= bit;
    else a->buttons &= ~bit;
    if (!a->ptr_win) return;
    ViewWin* target = a->ptr_win->is_popup && a->ptr_win->parent ? a->ptr_win->parent : a->ptr_win;
    int mx = a->ptr_win->is_popup ? (a->ptr_win->rel_x + a->ptr_win->ptr_x) : a->ptr_win->ptr_x;
    int my = a->ptr_win->is_popup ? (a->ptr_win->rel_y + a->ptr_win->ptr_y) : a->ptr_win->ptr_y;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "m %d %d %u", mx, my, a->buttons);
    send_win(target, buf);
    if (bit == 1 && state == WL_POINTER_BUTTON_STATE_PRESSED && a->text_input && a->ti_entered && a->ti_win == target) {
        zwp_text_input_v3_set_cursor_rectangle(a->text_input, mx, my, 1, 20);
        zwp_text_input_v3_commit(a->text_input);
    }
}
void ptr_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
    auto* a = static_cast<App*>(data);
    if (!a->ptr_win) return;
    ViewWin* target = a->ptr_win->is_popup && a->ptr_win->parent ? a->ptr_win->parent : a->ptr_win;
    double v = wl_fixed_to_double(value);
    int delta = static_cast<int>(-v * 12.0);
    if (!delta) delta = v > 0 ? -120 : 120;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%c %d", axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL ? 'h' : 'w', delta);
    send_win(target, buf);
}
void ptr_frame(void*, wl_pointer*) {}
void ptr_axis_source(void*, wl_pointer*, uint32_t) {}
void ptr_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
void ptr_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}

const wl_pointer_listener kPtrListener = {
    ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
    ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete,
};

// ---- Wayland text-input-v3 (Chinese/CJK IME via IBus/Fcitx5) ------------------------------

void send_vk(App* a, uint8_t vk, bool down) {
    if (!vk) return;
    a->held_vk[vk] = down;
    ViewWin* target = a->kbd_win ? a->kbd_win : (a->wins.empty() ? nullptr : a->wins[0].get());
    if (!target) return;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "k %u %d", vk, down ? 1 : 0);
    send_win(target, buf);
}

void release_all_keys(App* a) {
    for (int vk = 1; vk < 256; ++vk) {
        if (a->held_vk[vk]) send_vk(a, static_cast<uint8_t>(vk), false);
    }
}

void ti_enter(void* data, zwp_text_input_v3* ti, wl_surface* surf) {
    auto* a = static_cast<App*>(data);
    a->ti_win = find_win_by_surface(a, surf);
    a->ti_entered = true;
    int cx = a->ti_win ? a->ti_win->ptr_x : 0;
    int cy = a->ti_win ? a->ti_win->ptr_y : 0;
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                                       ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
    zwp_text_input_v3_set_cursor_rectangle(ti, cx, cy, 1, 20);
    zwp_text_input_v3_commit(ti);
}

void ti_leave(void* data, zwp_text_input_v3* ti, wl_surface*) {
    auto* a = static_cast<App*>(data);
    ViewWin* prev = a->ti_win;
    a->ti_win = nullptr;
    a->ti_entered = false;
    a->ti_has_commit = false;
    a->ti_has_preedit = false;
    a->ti_pending_commit.clear();
    a->ti_pending_preedit.clear();
    if (!a->ti_last_preedit.empty()) {
        a->ti_last_preedit.clear();
        if (prev) send_win(prev, "u ");
        else send_ctrl(a, "u ");
    }
    zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
}

void ti_preedit_string(void* data, zwp_text_input_v3*, const char* text, int32_t, int32_t) {
    auto* a = static_cast<App*>(data);
    a->ti_pending_preedit = text ? text : "";
    a->ti_has_preedit = true;
}

void ti_commit_string(void* data, zwp_text_input_v3*, const char* text) {
    auto* a = static_cast<App*>(data);
    a->ti_pending_commit = text ? text : "";
    a->ti_has_commit = true;
}

void ti_delete_surrounding_text(void*, zwp_text_input_v3*, uint32_t, uint32_t) {}

void ti_done(void* data, zwp_text_input_v3*, uint32_t) {
    auto* a = static_cast<App*>(data);
    ViewWin* target = a->ti_win ? a->ti_win : a->kbd_win;
    std::string new_preedit = a->ti_has_preedit ? a->ti_pending_preedit : "";
    a->ti_has_preedit = false;
    a->ti_pending_preedit.clear();
    new_preedit.erase(std::remove(new_preedit.begin(), new_preedit.end(), '\n'), new_preedit.end());
    new_preedit.erase(std::remove(new_preedit.begin(), new_preedit.end(), '\r'), new_preedit.end());
    if (new_preedit != a->ti_last_preedit) {
        a->ti_last_preedit = new_preedit;
        if (target) send_win(target, "u " + new_preedit);
        else send_ctrl(a, "u " + new_preedit);
    }

    if (a->ti_has_commit && !a->ti_pending_commit.empty()) {
        std::string s = std::move(a->ti_pending_commit);
        a->ti_pending_commit.clear();
        a->ti_has_commit = false;
        size_t start = 0;
        while (start <= s.size()) {
            size_t nl = s.find('\n', start);
            std::string part = (nl == std::string::npos) ? s.substr(start) : s.substr(start, nl - start);
            if (!part.empty()) {
                part.erase(std::remove(part.begin(), part.end(), '\r'), part.end());
                if (!part.empty() && target) send_win(target, "t " + part);
            }
            if (nl == std::string::npos) break;
            send_vk(a, 0x0D, true);
            send_vk(a, 0x0D, false);
            start = nl + 1;
        }
    } else {
        a->ti_has_commit = false;
        a->ti_pending_commit.clear();
    }
}

const zwp_text_input_v3_listener kTextInputListener = {
    ti_enter, ti_leave, ti_preedit_string, ti_commit_string, ti_delete_surrounding_text, ti_done,
};

// ---- Native Wayland wl_data_device selection sync (Linux -> Windows) ----------------------

struct OfferData {
    std::vector<std::string> mimes;
};

void offer_mime(void* data, wl_data_offer*, const char* mime) {
    if (mime) static_cast<OfferData*>(data)->mimes.emplace_back(mime);
}
void offer_source_actions(void*, wl_data_offer*, uint32_t) {}
void offer_action(void*, wl_data_offer*, uint32_t) {}
const wl_data_offer_listener kOfferListener = {offer_mime, offer_source_actions, offer_action};

void data_dev_offer(void*, wl_data_device*, wl_data_offer* offer) {
    auto* od = new OfferData();
    wl_data_offer_add_listener(offer, &kOfferListener, od);
}
void data_dev_enter(void*, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
    if (offer) {
        delete static_cast<OfferData*>(wl_data_offer_get_user_data(offer));
        wl_data_offer_destroy(offer);
    }
}
void data_dev_leave(void*, wl_data_device*) {}
void data_dev_motion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void data_dev_drop(void*, wl_data_device*) {}

void data_dev_selection(void* data, wl_data_device*, wl_data_offer* offer) {
    auto* a = static_cast<App*>(data);
    if (a->sel_offer) {
        delete static_cast<OfferData*>(wl_data_offer_get_user_data(a->sel_offer));
        wl_data_offer_destroy(a->sel_offer);
        a->sel_offer = nullptr;
    }
    if (!offer) return;
    a->sel_offer = offer;
    auto* od = static_cast<OfferData*>(wl_data_offer_get_user_data(offer));
    if (!od) return;

    auto has_mime = [&](const char* m) {
        for (const auto& s : od->mimes)
            if (s == m) return true;
        return false;
    };

    std::string chosen;
    bool is_png = false, is_bmp = false;
    if (has_mime("image/bmp")) { chosen = "image/bmp"; is_bmp = true; }
    else if (has_mime("image/png")) { chosen = "image/png"; is_png = true; }
    else if (has_mime("text/plain;charset=utf-8")) { chosen = "text/plain;charset=utf-8"; }
    else if (has_mime("UTF8_STRING")) { chosen = "UTF8_STRING"; }
    else if (has_mime("text/plain")) { chosen = "text/plain"; }
    if (chosen.empty()) return;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return;
    wl_data_offer_receive(offer, chosen.c_str(), pfd[1]);
    ::close(pfd[1]);
    wl_display_flush(a->display);

    int rfd = pfd[0];
    std::thread([a, rfd, is_bmp, is_png] {
        std::string raw;
        char buf[8192];
        ssize_t n;
        const size_t limit = (is_bmp || is_png) ? (16 * 1024 * 1024) : 100000;
        while ((n = ::read(rfd, buf, sizeof(buf))) > 0) {
            if (raw.size() + static_cast<size_t>(n) > limit) break;
            raw.append(buf, static_cast<size_t>(n));
        }
        ::close(rfd);
        if (raw.empty() || !a->running) return;

        if (is_png) {
            int in_p[2], out_p[2];
            if (pipe2(in_p, O_CLOEXEC) != 0) return;
            if (pipe2(out_p, O_CLOEXEC) != 0) { ::close(in_p[0]); ::close(in_p[1]); return; }
            pid_t pid = fork();
            if (pid == 0) {
                dup2(in_p[0], STDIN_FILENO);
                dup2(out_p[1], STDOUT_FILENO);
                int dn = ::open("/dev/null", O_WRONLY);
                if (dn >= 0) { dup2(dn, STDERR_FILENO); ::close(dn); }
                execlp("python3", "python3", "-c",
                       "import io,sys; from PIL import Image; "
                       "im=Image.open(io.BytesIO(sys.stdin.buffer.read())).convert('RGB'); "
                       "b=io.BytesIO(); im.save(b,'BMP'); sys.stdout.buffer.write(b.getvalue())",
                       static_cast<char*>(nullptr));
                _exit(127);
            }
            ::close(in_p[0]); ::close(out_p[1]);
            if (pid > 0) {
                const char* p = raw.data(); size_t left = raw.size();
                while (left > 0) { ssize_t w = ::write(in_p[1], p, left); if (w <= 0) break; p += w; left -= w; }
                ::close(in_p[1]);
                std::string bmp;
                while ((n = ::read(out_p[0], buf, sizeof(buf))) > 0 && bmp.size() < 16 * 1024 * 1024)
                    bmp.append(buf, static_cast<size_t>(n));
                ::close(out_p[0]);
                int st = 0; waitpid(pid, &st, 0);
                raw = std::move(bmp);
            } else {
                ::close(in_p[1]); ::close(out_p[0]); return;
            }
        }
        if (is_bmp || is_png) {
            if (raw.size() > 54 && raw[0] == 'B' && raw[1] == 'M' && raw.size() < 16 * 1024 * 1024) {
                static const char hex[] = "0123456789abcdef";
                std::string line = "I ";
                line.reserve(2 + (raw.size() - 14) * 2);
                for (size_t i = 14; i < raw.size(); ++i) {
                    uint8_t b = static_cast<uint8_t>(raw[i]);
                    line.push_back(hex[b >> 4]);
                    line.push_back(hex[b & 15]);
                }
                send_ctrl(a, line);
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk(a->clip_mu);
            if (raw == a->last_win_clip) return;
        }
        send_ctrl(a, "p " + escape_clip(raw));
    }).detach();
}

const wl_data_device_listener kDataDevListener = {
    data_dev_offer, data_dev_enter, data_dev_leave, data_dev_motion, data_dev_drop, data_dev_selection
};

void data_src_target(void*, wl_data_source*, const char*) {}
void data_src_send(void* data, wl_data_source*, const char*, int32_t fd) {
    auto* a = static_cast<App*>(data);
    std::string payload;
    {
        std::lock_guard<std::mutex> lk(a->clip_mu);
        payload = a->src_data;
    }
    std::thread([payload = std::move(payload), fd] {
        const char* p = payload.data();
        size_t left = payload.size();
        while (left > 0) {
            ssize_t n = ::write(fd, p, left);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            p += n;
            left -= static_cast<size_t>(n);
        }
        ::close(fd);
    }).detach();
}
void data_src_cancelled(void* data, wl_data_source* src) {
    auto* a = static_cast<App*>(data);
    if (a->data_src == src) a->data_src = nullptr;
    wl_data_source_destroy(src);
}
void data_src_dnd_drop_performed(void*, wl_data_source*) {}
void data_src_dnd_finished(void*, wl_data_source*) {}
void data_src_action(void*, wl_data_source*, uint32_t) {}
const wl_data_source_listener kDataSourceListener = {
    data_src_target, data_src_send, data_src_cancelled,
    data_src_dnd_drop_performed, data_src_dnd_finished, data_src_action
};

void set_wayland_clipboard(App* a, std::string payload, bool is_bmp) {
    {
        std::lock_guard<std::mutex> lk(a->clip_mu);
        a->src_data = std::move(payload);
        a->src_is_bmp = is_bmp;
        if (!is_bmp) a->last_win_clip = a->src_data;
    }
    if (a->data_dev_mgr && a->data_dev && a->last_input_serial) {
        if (a->data_src) {
            wl_data_source_destroy(a->data_src);
            a->data_src = nullptr;
        }
        a->data_src = wl_data_device_manager_create_data_source(a->data_dev_mgr);
        wl_data_source_add_listener(a->data_src, &kDataSourceListener, a);
        if (is_bmp) {
            wl_data_source_offer(a->data_src, "image/bmp");
        } else {
            wl_data_source_offer(a->data_src, "text/plain;charset=utf-8");
            wl_data_source_offer(a->data_src, "UTF8_STRING");
            wl_data_source_offer(a->data_src, "text/plain");
            wl_data_source_offer(a->data_src, "STRING");
        }
        wl_data_device_set_selection(a->data_dev, a->data_src, a->last_input_serial);
        wl_display_flush(a->display);
    } else {
        std::lock_guard<std::mutex> lk(a->clip_mu);
        write_wl_copy(is_bmp ? "image/bmp" : "text/plain;charset=utf-8", a->src_data.data(), a->src_data.size());
    }
}

void maybe_create_data_dev(App* a) {
    if (!a->data_dev && a->data_dev_mgr && a->seat) {
        a->data_dev = wl_data_device_manager_get_data_device(a->data_dev_mgr, a->seat);
        wl_data_device_add_listener(a->data_dev, &kDataDevListener, a);
    }
}

void maybe_create_text_input(App* a) {
    if (a->text_input || !a->text_input_mgr || !a->seat) return;
    a->text_input = zwp_text_input_manager_v3_get_text_input(a->text_input_mgr, a->seat);
    zwp_text_input_v3_add_listener(a->text_input, &kTextInputListener, a);
}

// ---- Wayland keyboard ---------------------------------------------------------------------

void kbd_keymap(void* data, wl_keyboard*, uint32_t format, int fd, uint32_t size) {
    auto* a = static_cast<App*>(data);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { ::close(fd); return; }
    char* map = static_cast<char*>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
    ::close(fd);
    if (map == MAP_FAILED) return;
    if (a->xkb_st) xkb_state_unref(a->xkb_st);
    if (a->xkb_map) xkb_keymap_unref(a->xkb_map);
    a->xkb_map = xkb_keymap_new_from_string(a->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (a->xkb_map) a->xkb_st = xkb_state_new(a->xkb_map);
}
void kbd_enter(void* data, wl_keyboard*, uint32_t serial, wl_surface* surf, wl_array*) {
    auto* a = static_cast<App*>(data);
    a->last_input_serial = serial;
    release_all_keys(a);
    a->kbd_win = find_win_by_surface(a, surf);
    if (a->kbd_win) send_win(a->kbd_win, "f");
}
void kbd_leave(void* data, wl_keyboard*, uint32_t, wl_surface* surf) {
    auto* a = static_cast<App*>(data);
    release_all_keys(a);
    if (a->kbd_win && a->kbd_win->surface == surf) a->kbd_win = nullptr;
}
void kbd_key(void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    auto* a = static_cast<App*>(data);
    a->last_input_serial = serial;
    bool down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    uint8_t vk = evdev_to_vk(key);
    if (down && a->xkb_st) {
        bool ctrl = xkb_state_mod_name_is_active(a->xkb_st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        bool alt = xkb_state_mod_name_is_active(a->xkb_st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
        if (ctrl && !alt && key == KEY_V && !a->data_dev) {
            static std::atomic<bool> busy{false};
            if (!busy.exchange(true)) {
                std::thread([a] {
                    sync_linux_clipboard_to_win(a);
                    busy.store(false);
                }).detach();
            }
        }
    }
    if (vk) {
        send_vk(a, vk, down);
    } else if (down && a->xkb_st && a->kbd_win) {
        bool ctrl = xkb_state_mod_name_is_active(a->xkb_st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        bool alt = xkb_state_mod_name_is_active(a->xkb_st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
        if (!ctrl && !alt) {
            char utf8[32] = {};
            int n = xkb_state_key_get_utf8(a->xkb_st, key + 8, utf8, sizeof(utf8));
            if (n > 0 && static_cast<unsigned char>(utf8[0]) >= 0x20 && utf8[0] != 0x7F) {
                send_win(a->kbd_win, std::string("t ") + utf8);
            }
        }
    }
}
void kbd_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat, uint32_t loc, uint32_t grp) {
    auto* a = static_cast<App*>(data);
    if (!a->xkb_st) return;
    xkb_state_update_mask(a->xkb_st, dep, lat, loc, 0, 0, grp);
    auto sync_mod = [&](const char* name, uint8_t vk_l, uint8_t vk_r) {
        bool active = xkb_state_mod_name_is_active(a->xkb_st, name, XKB_STATE_MODS_DEPRESSED) > 0;
        if (!active) {
            if (a->held_vk[vk_l]) send_vk(a, vk_l, false);
            if (a->held_vk[vk_r]) send_vk(a, vk_r, false);
        }
    };
    sync_mod(XKB_MOD_NAME_CTRL, 0xA2, 0xA3);
    sync_mod(XKB_MOD_NAME_SHIFT, 0xA0, 0xA1);
    sync_mod(XKB_MOD_NAME_ALT, 0xA4, 0xA5);
    sync_mod(XKB_MOD_NAME_LOGO, 0x5B, 0x5C);
}
void kbd_repeat(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKbdListener = {kbd_keymap, kbd_enter, kbd_leave, kbd_key, kbd_modifiers, kbd_repeat};

void seat_caps(void* data, wl_seat* seat, uint32_t caps) {
    auto* a = static_cast<App*>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->pointer, &kPtrListener, a);
        maybe_create_cursor_shape(a);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(a->keyboard, &kKbdListener, a);
    }
}
void seat_name(void*, wl_seat*, const char*) {}
const wl_seat_listener kSeatListener = {seat_caps, seat_name};

// ---- xdg-shell (per ViewWin) --------------------------------------------------------------

void wm_ping(void*, xdg_wm_base* base, uint32_t serial) { xdg_wm_base_pong(base, serial); }
const xdg_wm_base_listener kWmListener = {wm_ping};

void xdg_surf_configure(void* data, xdg_surface* surf, uint32_t serial) {
    auto* w = static_cast<ViewWin*>(data);
    xdg_surface_ack_configure(surf, serial);
    w->configured = true;
    if (w->buffer && w->surface) {
        wl_surface_attach(w->surface, w->buffer, 0, 0);
        wl_surface_damage_buffer(w->surface, 0, 0, w->buf_w, w->buf_h);
        wl_surface_commit(w->surface);
    }
}
const xdg_surface_listener kXdgSurfListener = {xdg_surf_configure};

void toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array* states) {
    auto* win = static_cast<ViewWin*>(data);
    bool wl_max = false;
    if (states) {
        auto* p = static_cast<uint32_t*>(states->data);
        size_t n = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < n; ++i)
            if (p[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) wl_max = true;
    }
    if (win->hwnd && wl_max != win->maximized) {
        win->maximized = wl_max;
        char mbuf[64];
        std::snprintf(mbuf, sizeof(mbuf), "X %llu %d", (unsigned long long)win->hwnd, wl_max ? 1 : 0);
        send_win(win, mbuf);
    }
    if (w > 0 && h > 0 && (w != win->width || h != win->height)) {
        if (!win->resizable && win->hwnd != 0) return;
        win->width = w;
        win->height = h;
        char buf[64];
        if (win->hwnd) std::snprintf(buf, sizeof(buf), "v %llu %d %d", (unsigned long long)win->hwnd, w, h);
        else std::snprintf(buf, sizeof(buf), "z %d %d", w, h);
        send_win(win, buf);
    }
}
void toplevel_close(void* data, xdg_toplevel*) {
    auto* win = static_cast<ViewWin*>(data);
    if (win->hwnd) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "x %llu", (unsigned long long)win->hwnd);
        send_ctrl(win->app, buf);
    } else {
        win->app->running = false;
    }
}
const xdg_toplevel_listener kToplevelListener = {toplevel_configure, toplevel_close};

void reg_global(void* data, wl_registry* reg, uint32_t id, const char* iface, uint32_t ver) {
    auto* a = static_cast<App*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        a->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, id, &wl_compositor_interface, std::min(ver, 4u)));
    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
        a->shm = static_cast<wl_shm*>(wl_registry_bind(reg, id, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        a->wm_base = static_cast<xdg_wm_base*>(wl_registry_bind(reg, id, &xdg_wm_base_interface, 1));
        xdg_wm_base_add_listener(a->wm_base, &kWmListener, a);
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        a->seat = static_cast<wl_seat*>(wl_registry_bind(reg, id, &wl_seat_interface, std::min(ver, 5u)));
        wl_seat_add_listener(a->seat, &kSeatListener, a);
        maybe_create_text_input(a);
        maybe_create_data_dev(a);
    } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        a->data_dev_mgr = static_cast<wl_data_device_manager*>(
            wl_registry_bind(reg, id, &wl_data_device_manager_interface, std::min(ver, 3u)));
        maybe_create_data_dev(a);
    } else if (std::strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
        a->text_input_mgr = static_cast<zwp_text_input_manager_v3*>(
            wl_registry_bind(reg, id, &zwp_text_input_manager_v3_interface, 1));
        maybe_create_text_input(a);
    } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        a->cursor_shape_mgr = static_cast<wp_cursor_shape_manager_v1*>(
            wl_registry_bind(reg, id, &wp_cursor_shape_manager_v1_interface, 1));
        maybe_create_cursor_shape(a);
    } else if (std::strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name) == 0) {
        a->icon_mgr = static_cast<xdg_toplevel_icon_manager_v1*>(
            wl_registry_bind(reg, id, &xdg_toplevel_icon_manager_v1_interface, 1));
    }
}
void reg_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegListener = {reg_global, reg_remove};

// ---- Session socket helpers ---------------------------------------------------------------

int connect_session(const std::string& name, int tries = 100) {
    int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path + 1, name.c_str(), sizeof(a.sun_path) - 2);
    socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + std::min(name.size(), sizeof(a.sun_path) - 2));
    for (int i = 0; i < tries; ++i) {
        if (::connect(s, reinterpret_cast<sockaddr*>(&a), len) == 0) return s;
        usleep(100000);
    }
    ::close(s);
    return -1;
}

void attach_frame(ViewWin* w, int fd, int fw, int fh, int stride, int header) {
    if (w->buffer) { wl_buffer_destroy(w->buffer); w->buffer = nullptr; }
    if (w->pool) { wl_shm_pool_destroy(w->pool); w->pool = nullptr; }
    if (w->frame_fd >= 0) { ::close(w->frame_fd); w->frame_fd = -1; }
    w->frame_fd = fd;
    w->buf_w = fw;
    w->buf_h = fh;
    if (w->hwnd && !w->is_popup && !w->maximized) {
        w->width = fw;
        w->height = fh;
    }
    w->buf_stride = stride;
    w->buf_header = header;
    int pool_size = header + fh * stride;
    w->pool = wl_shm_create_pool(w->app->shm, fd, pool_size);
    w->buffer = wl_shm_pool_create_buffer(
        w->pool, header, fw, fh, stride,
        w->hwnd ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
    if (w->configured && w->surface) {
        wl_surface_attach(w->surface, w->buffer, 0, 0);
        wl_surface_damage_buffer(w->surface, 0, 0, fw, fh);
        wl_surface_commit(w->surface);
    }
}

void popup_configure(void* data, xdg_popup*, int32_t, int32_t, int32_t, int32_t) {
    (void)data;
}
void popup_done(void* data, xdg_popup*) {
    static_cast<ViewWin*>(data)->closing = true;
}
const xdg_popup_listener kPopupListener = {popup_configure, popup_done};

void destroy_win(ViewWin* w) {
    App* a = w->app;
    for (auto& other : a->wins)
        if (other.get() != w && other->parent == w) other->closing = true;
    if (a->ptr_win == w) a->ptr_win = nullptr;
    if (a->kbd_win == w) a->kbd_win = nullptr;
    if (a->ti_win == w) a->ti_win = nullptr;
    if (w->buffer) { wl_buffer_destroy(w->buffer); w->buffer = nullptr; }
    if (w->pool) { wl_shm_pool_destroy(w->pool); w->pool = nullptr; }
    if (w->frame_fd >= 0) { ::close(w->frame_fd); w->frame_fd = -1; }
    if (w->popup) { xdg_popup_destroy(w->popup); w->popup = nullptr; }
    if (w->toplevel) { xdg_toplevel_destroy(w->toplevel); w->toplevel = nullptr; }
    if (w->xdg_surf) { xdg_surface_destroy(w->xdg_surf); w->xdg_surf = nullptr; }
    if (w->surface) { wl_surface_destroy(w->surface); w->surface = nullptr; }
    if (w->sock >= 0) { ::close(w->sock); w->sock = -1; }
}

ViewWin* create_popup(App* a, ViewWin* parent, uint64_t hwnd, int rx, int ry, int pw, int ph) {
    if (!parent || !parent->xdg_surf || pw <= 0 || ph <= 0) return nullptr;
    if (ViewWin* old = find_win_by_hwnd(a, hwnd)) {
        if (old->is_popup && old->rel_x == rx && old->rel_y == ry && old->width == pw && old->height == ph) return old;
        old->closing = true;
    }
    int sock = connect_session(a->session, 10);
    if (sock < 0) return nullptr;
    auto win = std::make_unique<ViewWin>();
    win->app = a;
    win->hwnd = hwnd;
    win->is_popup = true;
    win->parent = parent;
    win->rel_x = rx;
    win->rel_y = ry;
    win->width = pw;
    win->height = ph;
    win->resizable = false;
    win->sock = sock;

    win->surface = wl_compositor_create_surface(a->compositor);
    win->xdg_surf = xdg_wm_base_get_xdg_surface(a->wm_base, win->surface);
    xdg_surface_add_listener(win->xdg_surf, &kXdgSurfListener, win.get());

    xdg_positioner* pos = xdg_wm_base_create_positioner(a->wm_base);
    xdg_positioner_set_size(pos, pw, ph);
    xdg_positioner_set_anchor_rect(pos, rx, ry, 1, 1);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(
        pos, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    win->popup = xdg_surface_get_popup(win->xdg_surf, parent->xdg_surf, pos);
    xdg_positioner_destroy(pos);
    xdg_popup_add_listener(win->popup, &kPopupListener, win.get());
    wl_surface_commit(win->surface);

    char init_msg[64];
    std::snprintf(init_msg, sizeof(init_msg), "P %llu %d %d", (unsigned long long)hwnd, pw, ph);
    send_win(win.get(), init_msg);

    ViewWin* raw = win.get();
    a->wins.push_back(std::move(win));
    if (hwnd) {
        a->had_win = true;
        a->empty_since_ms = 0;
    }
    return raw;
}

std::string app_id_from_prog(const std::string& prog) {
    size_t sl = prog.find_last_of("\\/");
    std::string base = sl == std::string::npos ? prog : prog.substr(sl + 1);
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) base.resize(dot);
    for (char& c : base) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return base.empty() ? "pocketnt" : base;
}

ViewWin* create_win(App* a, uint64_t hwnd, int w, int h, bool resizable, const std::string& title, const std::string& app_id) {
    int sock = connect_session(a->session, hwnd ? 10 : 100);
    if (sock < 0) return nullptr;
    auto win = std::make_unique<ViewWin>();
    win->app = a;
    win->hwnd = hwnd;
    win->sock = sock;
    win->width = std::max(w, hwnd ? 60 : 200);
    win->height = std::max(h, hwnd ? 40 : 200);
    win->resizable = resizable;
    win->title = title.empty() ? "PocketNT" : title;
    win->app_id = app_id;

    win->surface = wl_compositor_create_surface(a->compositor);
    win->xdg_surf = xdg_wm_base_get_xdg_surface(a->wm_base, win->surface);
    xdg_surface_add_listener(win->xdg_surf, &kXdgSurfListener, win.get());
    win->toplevel = xdg_surface_get_toplevel(win->xdg_surf);
    xdg_toplevel_add_listener(win->toplevel, &kToplevelListener, win.get());
    xdg_toplevel_set_app_id(win->toplevel, app_id.c_str());
    xdg_toplevel_set_title(win->toplevel, win->title.c_str());
    if (a->icon_mgr && !app_id.empty()) {
        xdg_toplevel_icon_v1* icon = xdg_toplevel_icon_manager_v1_create_icon(a->icon_mgr);
        xdg_toplevel_icon_v1_set_name(icon, app_id.c_str());
        xdg_toplevel_icon_manager_v1_set_icon(a->icon_mgr, win->toplevel, icon);
        xdg_toplevel_icon_v1_destroy(icon);
    }
    if (hwnd && !resizable) {
        xdg_toplevel_set_min_size(win->toplevel, win->width, win->height);
        xdg_toplevel_set_max_size(win->toplevel, win->width, win->height);
    }
    wl_surface_commit(win->surface);

    char init_msg[64];
    if (hwnd) std::snprintf(init_msg, sizeof(init_msg), "v %llu %d %d", (unsigned long long)hwnd, win->width, win->height);
    else std::snprintf(init_msg, sizeof(init_msg), "z %d %d", win->width, win->height);
    send_win(win.get(), init_msg);

    ViewWin* raw = win.get();
    a->wins.push_back(std::move(win));
    if (hwnd) {
        a->had_win = true;
        a->empty_since_ms = 0;
    }
    return raw;
}

void handle_clipboard_line(App* a, const std::string& line) {
    if (line[0] == 'p' && line.size() >= 2 && line[1] == ' ') {
        std::string text = unescape_clip(line.substr(2));
        set_wayland_clipboard(a, std::move(text), false);
    } else if (line[0] == 'I' && line.size() >= 82 && line[1] == ' ' && (line.size() % 2) == 0) {
        size_t dib_len = (line.size() - 2) / 2;
        std::vector<uint8_t> bmp(14 + dib_len);
        auto hexval = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        bool ok = true;
        for (size_t i = 0; i < dib_len; ++i) {
            int hi = hexval(line[2 + i * 2]), lo = hexval(line[3 + i * 2]);
            if (hi < 0 || lo < 0) { ok = false; break; }
            bmp[14 + i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        if (ok) {
            uint32_t hdr_size = 0;
            std::memcpy(&hdr_size, bmp.data() + 14, 4);
            uint32_t file_size = static_cast<uint32_t>(bmp.size());
            uint32_t off_bits = 14 + hdr_size;
            bmp[0] = 'B'; bmp[1] = 'M';
            std::memcpy(bmp.data() + 2, &file_size, 4);
            std::memcpy(bmp.data() + 10, &off_bits, 4);
            std::string bmp_str(reinterpret_cast<const char*>(bmp.data()), bmp.size());
            set_wayland_clipboard(a, std::move(bmp_str), true);
        }
    }
}

void set_gnome_above(const std::string& app_id, const std::string& title, bool above) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        execlp("gdbus", "gdbus", "call", "--session",
               "--dest", "org.gnome.Shell",
               "--object-path", "/org/pocketnt/WindowControl",
               "--method", "org.pocketnt.WindowControl.SetAbove",
               app_id.c_str(), title.c_str(), above ? "true" : "false",
               static_cast<char*>(nullptr));
        _exit(127);
    }
}

void open_on_linux(const std::string& verb, const std::string& target);

void handle_view_line(ViewWin* w, const std::string& line, int& pending_fd) {
    if (line.empty()) return;
    if (line[0] == 'f') {
        int fw = 0, fh = 0, stride = 0, header = 0;
        if (std::sscanf(line.c_str() + 1, "%d %d %d %d", &fw, &fh, &stride, &header) == 4 && pending_fd >= 0) {
            int fd = pending_fd;
            pending_fd = -1;
            attach_frame(w, fd, fw, fh, stride, header);
            send_win(w, "g");
        }
    } else if (line[0] == 'd') {
        int x = 0, y = 0, dw = 0, dh = 0;
        if (std::sscanf(line.c_str() + 1, "%d %d %d %d", &x, &y, &dw, &dh) == 4) {
            if (w->buffer && w->configured && w->surface) {
                wl_surface_attach(w->surface, w->buffer, 0, 0);
                wl_surface_damage_buffer(w->surface, x, y, dw, dh);
                wl_surface_commit(w->surface);
            }
            send_win(w, "g");
        }
    } else if (line[0] == 'e') {
        w->closing = true;
    } else if (line[0] == 'P') {
        unsigned long long phwnd = 0;
        int rx = 0, ry = 0, pw = 0, ph = 0;
        if (std::sscanf(line.c_str() + 1, "%llu %d %d %d %d", &phwnd, &rx, &ry, &pw, &ph) == 5 && phwnd) {
            create_popup(w->app, w, phwnd, rx, ry, pw, ph);
        }
    } else if (line[0] == 'Q') {
        unsigned long long phwnd = 0;
        if (std::sscanf(line.c_str() + 1, "%llu", &phwnd) == 1 && phwnd) {
            if (ViewWin* p = find_win_by_hwnd(w->app, phwnd)) p->closing = true;
        }
    } else if (line[0] == 'i') {
        int cx = 0, cy = 0, cw = 0, ch = 0;
        if (std::sscanf(line.c_str() + 1, "%d %d %d %d", &cx, &cy, &cw, &ch) == 4 && cw > 0 && ch > 0) {
            App* a = w->app;
            if (a->text_input && a->ti_entered && a->ti_win == w) {
                zwp_text_input_v3_set_cursor_rectangle(a->text_input, cx, cy, cw, ch);
                zwp_text_input_v3_commit(a->text_input);
            }
        }
    } else if (line[0] == 'q') {
        unsigned shape = 0;
        if (std::sscanf(line.c_str() + 1, "%u", &shape) == 1) {
            w->win_cursor = shape;
            if (w->app->ptr_win == w) update_cursor(w->app);
        }
    } else if (line[0] == 'm') {
        if (w->toplevel) xdg_toplevel_set_minimized(w->toplevel);
    } else if (line[0] == 'X') {
        int want_max = 0;
        if (std::sscanf(line.c_str() + 1, "%d", &want_max) == 1 && w->toplevel) {
            w->maximized = (want_max != 0);
            if (want_max) xdg_toplevel_set_maximized(w->toplevel);
            else xdg_toplevel_unset_maximized(w->toplevel);
        }
    } else if (line[0] == 'T') {
        int want_top = 0;
        if (std::sscanf(line.c_str() + 1, "%d", &want_top) == 1 && !w->is_popup) {
            w->topmost = (want_top != 0);
            set_gnome_above(w->app_id, w->title, w->topmost);
        }
    } else if (line[0] == 'M') {
        App* a = w->app;
        if (a->seat && w->toplevel && a->last_btn_serial) {
            a->buttons &= ~1u;
            xdg_toplevel_move(w->toplevel, a->seat, a->last_btn_serial);
        }
    } else if (line[0] == 'R') {
        App* a = w->app;
        int hit = 0;
        if (std::sscanf(line.c_str() + 1, "%d", &hit) == 1 && a->seat && w->toplevel && a->last_btn_serial) {
            uint32_t edge = XDG_TOPLEVEL_RESIZE_EDGE_NONE;
            switch (hit) {
                case 10: edge = XDG_TOPLEVEL_RESIZE_EDGE_LEFT; break;
                case 11: edge = XDG_TOPLEVEL_RESIZE_EDGE_RIGHT; break;
                case 12: edge = XDG_TOPLEVEL_RESIZE_EDGE_TOP; break;
                case 13: edge = XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT; break;
                case 14: edge = XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT; break;
                case 15: edge = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM; break;
                case 16: edge = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT; break;
                case 17: edge = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT; break;
            }
            if (edge != XDG_TOPLEVEL_RESIZE_EDGE_NONE) {
                a->buttons &= ~1u;
                xdg_toplevel_resize(w->toplevel, a->seat, a->last_btn_serial, edge);
            }
        }
    } else if (line[0] == 's' && line.size() > 2 && line[1] == ' ') {
        std::string rest = line.substr(2);
        size_t sp = rest.find(' ');
        if (sp != std::string::npos) {
            std::string verb = rest.substr(0, sp);
            std::string target = rest.substr(sp + 1);
            if (verb == "reveal" || verb == "open") open_on_linux(verb, target);
        }
    } else if (line[0] == 'p' || line[0] == 'I') {
        handle_clipboard_line(w->app, line);
    } else if (line[0] == 'x') {
        w->app->running = false;
    }
}

std::string url_encode_path(const std::string& path) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out = "file://";
    for (unsigned char c : path) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

void ensure_tray_bridge(App* a) {
    if (a->tray_in_fd >= 0) return;
    char exe[4096] = {};
    ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::string script = "PocketNT/linux/pnttray.py";
    if (n > 0) {
        std::string p(exe, static_cast<size_t>(n));
        // /.../PocketNT/build/linux-x64/pntwayland -> /.../PocketNT/linux/pnttray.py
        for (int i = 0; i < 3; ++i) {
            size_t sl = p.rfind('/');
            if (sl != std::string::npos) p.resize(sl);
        }
        script = p + "/linux/pnttray.py";
    }
    int in_p[2], out_p[2];
    if (pipe2(in_p, O_CLOEXEC) != 0) return;
    if (pipe2(out_p, O_CLOEXEC) != 0) { ::close(in_p[0]); ::close(in_p[1]); return; }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        int dn = ::open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); ::close(dn); }
        std::string aid = a->app_id_override.empty() ? "pocketnt-line" : a->app_id_override;
        execlp("python3", "python3", script.c_str(), aid.c_str(), "LINE", static_cast<char*>(nullptr));
        _exit(127);
    }
    ::close(in_p[0]);
    ::close(out_p[1]);
    if (pid > 0) {
        a->tray_pid = pid;
        a->tray_in_fd = in_p[1];
        a->tray_out_fd = out_p[0];
    } else {
        ::close(in_p[1]);
        ::close(out_p[0]);
    }
}

void send_tray_cmd(App* a, const std::string& cmd) {
    ensure_tray_bridge(a);
    if (a->tray_in_fd < 0) return;
    std::string out = cmd + "\n";
    ssize_t r = ::write(a->tray_in_fd, out.data(), out.size());
    (void)r;
}

void open_on_linux(const std::string& verb, const std::string& target) {
    if (target.empty()) return;
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        if (verb == "reveal") {
            std::string arg = "['" + url_encode_path(target) + "']";
            execlp("gdbus", "gdbus", "call", "--session",
                   "--dest", "org.freedesktop.FileManager1",
                   "--object-path", "/org/freedesktop/FileManager1",
                   "--method", "org.freedesktop.FileManager1.ShowItems",
                   arg.c_str(), "", static_cast<char*>(nullptr));
            // Fallback to xdg-open on parent directory
            size_t sl = target.rfind('/');
            std::string dir = (sl != std::string::npos && sl > 0) ? target.substr(0, sl) : target;
            execlp("xdg-open", "xdg-open", dir.c_str(), static_cast<char*>(nullptr));
        } else if (verb == "open") {
            execlp("xdg-open", "xdg-open", target.c_str(), static_cast<char*>(nullptr));
        }
        _exit(127);
    }
}

void handle_ctrl_line(App* a, const std::string& line) {
    if (line.empty()) return;
    if (line[0] == 'l') {
        // Format: l <hwnd> <min> <w> <h> <resizable>\t<program>\t<title>
        size_t t1 = line.find('\t');
        std::string head = t1 == std::string::npos ? line : line.substr(0, t1);
        std::string rest = t1 == std::string::npos ? "" : line.substr(t1 + 1);
        size_t t2 = rest.find('\t');
        std::string prog = t2 == std::string::npos ? rest : rest.substr(0, t2);
        std::string title = t2 == std::string::npos ? "" : rest.substr(t2 + 1);
        unsigned long long hwnd = 0;
        int minimized = 0, ww = 800, wh = 600, resizable = 1;
        int parsed = std::sscanf(head.c_str() + 1, "%llu %d %d %d %d", &hwnd, &minimized, &ww, &wh, &resizable);
        if (parsed >= 2 && hwnd) {
            if (ViewWin* existing = find_win_by_hwnd(a, hwnd)) {
                if (!title.empty() && title != existing->title) {
                    existing->title = title;
                    if (existing->toplevel) xdg_toplevel_set_title(existing->toplevel, title.c_str());
                }
            } else {
                std::string aid = a->app_id_override.empty() ? app_id_from_prog(prog) : a->app_id_override;
                create_win(a, hwnd, ww, wh, resizable != 0, title, aid);
            }
        }
    } else if (line[0] == '-') {
        unsigned long long hwnd = 0;
        if (std::sscanf(line.c_str() + 1, "%llu", &hwnd) == 1 && hwnd) {
            if (ViewWin* w = find_win_by_hwnd(a, hwnd)) w->closing = true;
        }
    } else if (line[0] == 's' && line.size() > 2 && line[1] == ' ') {
        std::string rest = line.substr(2);
        size_t sp = rest.find(' ');
        if (sp != std::string::npos) {
            std::string verb = rest.substr(0, sp);
            std::string target = rest.substr(sp + 1);
            if (verb == "reveal" || verb == "open") open_on_linux(verb, target);
        }
    } else if (line[0] == 'Y') {
        if (line.size() >= 3 && line[1] == ' ' && line[2] == '1') {
            a->tray_active = true;
            a->empty_since_ms = 0;
            std::string tip = (line.size() > 4 && line[3] == '\t') ? line.substr(4) : "LINE";
            std::string icon = a->app_id_override.empty() ? "pocketnt-line" : a->app_id_override;
            send_tray_cmd(a, "show\t" + icon + "\t" + tip);
        } else {
            a->tray_active = false;
            if (a->tray_in_fd >= 0) send_tray_cmd(a, "hide");
        }
    } else if (line[0] == 'N' && line.size() > 2 && line[1] == ' ') {
        send_tray_cmd(a, "notify\t" + line.substr(2));
    } else if (line[0] == 'p' || line[0] == 'I') {
        handle_clipboard_line(a, line);
    } else if (line[0] == 'x') {
        a->running = false;
    }
}

void read_socket_lines(int fd, std::string& rx_buf, bool& dead, ViewWin* view, App* ctrl_app) {
    char buf[4096];
    char cbuf[CMSG_SPACE(sizeof(int) * 4)] = {};
    iovec iov{buf, sizeof(buf)};
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = cbuf;
    m.msg_controllen = sizeof(cbuf);
    ssize_t n = ::recvmsg(fd, &m, 0);
    if (n <= 0) {
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
        dead = true;
        return;
    }
    int pending_fd = -1;
    for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            std::memcpy(&pending_fd, CMSG_DATA(c), sizeof(int));
        }
    }
    rx_buf.append(buf, static_cast<size_t>(n));
    size_t pos;
    while ((pos = rx_buf.find('\n')) != std::string::npos) {
        std::string line = rx_buf.substr(0, pos);
        rx_buf.erase(0, pos + 1);
        if (view) handle_view_line(view, line, pending_fd);
        else if (ctrl_app) handle_ctrl_line(ctrl_app, line);
    }
    if (pending_fd >= 0) ::close(pending_fd);
}

}  // namespace

int main(int argc, char** argv) {
    App a;
    a.session = "pocketnt-linux";
    std::vector<std::string> run_cmd;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--session") == 0 && i + 1 < argc) a.session = argv[++i];
        else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) a.init_w = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) a.init_h = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--seamless") == 0) a.seamless = true;
        else if (std::strcmp(argv[i], "--desktop") == 0) a.seamless = false;
        else if (std::strcmp(argv[i], "--app-id") == 0 && i + 1 < argc) a.app_id_override = argv[++i];
        else if (std::strcmp(argv[i], "--run") == 0) {
            while (i + 1 < argc) run_cmd.emplace_back(argv[++i]);
        }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    a.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    a.display = wl_display_connect(nullptr);
    if (!a.display) {
        std::fprintf(stderr, "pntwayland: cannot connect to Wayland display\n");
        return 1;
    }
    a.registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(a.registry, &kRegListener, &a);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.shm || !a.wm_base) {
        std::fprintf(stderr, "pntwayland: missing required Wayland globals\n");
        return 1;
    }

    if (a.seamless) {
        a.ctrl_sock = connect_session(a.session, 100);
        if (a.ctrl_sock < 0) {
            std::fprintf(stderr, "pntwayland: cannot connect to session socket @%s\n", a.session.c_str());
            return 1;
        }
        // Hidden desktop controller: 0 0 tells PocketNT not to composite the blue desktop.
        send_ctrl(&a, "z 0 0");
    } else {
        std::string aid = a.app_id_override.empty() ? "pocketnt" : a.app_id_override;
        if (!create_win(&a, 0, a.init_w, a.init_h, true, "PocketNT Linux", aid)) {
            std::fprintf(stderr, "pntwayland: cannot connect to session socket @%s\n", a.session.c_str());
            return 1;
        }
    }

    if (!run_cmd.empty()) {
        std::string r = "r";
        for (const auto& arg : run_cmd) {
            r.push_back('\t');
            r += arg;
        }
        send_ctrl(&a, r);
    }

    int wl_fd = wl_display_get_fd(a.display);
    while (a.running) {
        while (wl_display_prepare_read(a.display) != 0) wl_display_dispatch_pending(a.display);
        wl_display_flush(a.display);

        std::vector<pollfd> pfds;
        pfds.push_back({wl_fd, POLLIN, 0});
        size_t ctrl_idx = 0;
        if (a.seamless && a.ctrl_sock >= 0) {
            ctrl_idx = pfds.size();
            pfds.push_back({a.ctrl_sock, POLLIN, 0});
        }
        size_t tray_idx = 0;
        if (a.tray_out_fd >= 0) {
            tray_idx = pfds.size();
            pfds.push_back({a.tray_out_fd, POLLIN, 0});
        }
        size_t wins_start = pfds.size();
        for (auto& w : a.wins) pfds.push_back({w->sock, POLLIN, 0});

        int r = ::poll(pfds.data(), pfds.size(), 100);
        if (r > 0 && (pfds[0].revents & POLLIN)) {
            wl_display_read_events(a.display);
            wl_display_dispatch_pending(a.display);
        } else {
            wl_display_cancel_read(a.display);
        }
        if (r > 0 && ctrl_idx && (pfds[ctrl_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            bool dead = false;
            read_socket_lines(a.ctrl_sock, a.ctrl_rx, dead, nullptr, &a);
            if (dead) a.running = false;
        }
        if (r > 0 && tray_idx && (pfds[tray_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char tbuf[256];
            ssize_t tn = ::read(a.tray_out_fd, tbuf, sizeof(tbuf));
            if (tn > 0) {
                a.tray_rx.append(tbuf, static_cast<size_t>(tn));
                size_t p;
                while ((p = a.tray_rx.find('\n')) != std::string::npos) {
                    std::string cmd = a.tray_rx.substr(0, p);
                    a.tray_rx.erase(0, p + 1);
                    if (cmd == "activate") send_ctrl(&a, "y activate");
                    else if (cmd == "quit") a.running = false;
                }
            } else if (tn == 0 || (tn < 0 && errno != EINTR && errno != EAGAIN)) {
                ::close(a.tray_out_fd);
                a.tray_out_fd = -1;
            }
        }
        if (r > 0) {
            // Snapshot count because handle_ctrl_line may have appended new windows above
            size_t n_polled = pfds.size() - wins_start;
            for (size_t i = 0; i < n_polled && i < a.wins.size(); ++i) {
                if (pfds[wins_start + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    read_socket_lines(a.wins[i]->sock, a.wins[i]->rx_buf, a.wins[i]->closing, a.wins[i].get(), nullptr);
                }
            }
        }
        // Destroy any closed windows
        for (size_t i = 0; i < a.wins.size();) {
            if (a.wins[i]->closing) {
                destroy_win(a.wins[i].get());
                a.wins.erase(a.wins.begin() + static_cast<ptrdiff_t>(i));
                if (!a.seamless && a.wins.empty()) a.running = false;
            } else {
                ++i;
            }
        }
        // In seamless mode, exit cleanly after all windows have been closed for 3 seconds
        // (prevents background pocketnt instances from staying alive and locking rootfs/catroot2).
        if (a.seamless && a.had_win && !a.tray_active) {
            if (a.wins.empty()) {
                timespec ts{};
                clock_gettime(CLOCK_MONOTONIC, &ts);
                int64_t now_ms = static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
                if (a.empty_since_ms == 0) a.empty_since_ms = now_ms;
                else if (now_ms - a.empty_since_ms >= 3000) a.running = false;
            } else {
                a.empty_since_ms = 0;
            }
        }
    }

    for (auto& w : a.wins) destroy_win(w.get());
    a.wins.clear();
    if (a.tray_in_fd >= 0) { ::close(a.tray_in_fd); a.tray_in_fd = -1; }
    if (a.tray_out_fd >= 0) { ::close(a.tray_out_fd); a.tray_out_fd = -1; }
    if (a.tray_pid > 0) { ::kill(a.tray_pid, SIGTERM); a.tray_pid = -1; }
    if (a.ctrl_sock >= 0) ::close(a.ctrl_sock);
    if (a.data_src) wl_data_source_destroy(a.data_src);
    if (a.sel_offer) {
        delete static_cast<OfferData*>(wl_data_offer_get_user_data(a.sel_offer));
        wl_data_offer_destroy(a.sel_offer);
    }
    if (a.data_dev) wl_data_device_destroy(a.data_dev);
    if (a.data_dev_mgr) wl_data_device_manager_destroy(a.data_dev_mgr);
    if (a.icon_mgr) xdg_toplevel_icon_manager_v1_destroy(a.icon_mgr);
    if (a.cursor_shape_dev) wp_cursor_shape_device_v1_destroy(a.cursor_shape_dev);
    if (a.cursor_shape_mgr) wp_cursor_shape_manager_v1_destroy(a.cursor_shape_mgr);
    if (a.text_input) zwp_text_input_v3_destroy(a.text_input);
    if (a.text_input_mgr) zwp_text_input_manager_v3_destroy(a.text_input_mgr);
    if (a.xkb_st) xkb_state_unref(a.xkb_st);
    if (a.xkb_map) xkb_keymap_unref(a.xkb_map);
    if (a.xkb_ctx) xkb_context_unref(a.xkb_ctx);
    if (a.display) wl_display_disconnect(a.display);
    return 0;
}
