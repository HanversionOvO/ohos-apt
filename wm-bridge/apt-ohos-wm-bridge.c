/*
 * apt-ohos-wm-bridge: Rootless X11 -> Native HarmonyOS Seamless Window Bridge.
 *
 * Features:
 *  - Tracks Openbox-managed X11 windows (_NET_CLIENT_LIST) on DISPLAY=:1
 *  - Per-window XComposite + XDamage capture + override_redirect popup compositing
 *  - Automatically launches independent frameless HarmonyOS windows via /system/bin/aa
 *  - Streams native 1:1 32bpp BGRA frames over 127.0.0.1:5902 (AOWM v1)
 *  - Extracts _NET_WM_ICON (with crisp 128x128 synthesized fallback icons) for HarmonyOS Dock
 *  - Streams live XFixes mouse cursor shapes (name + RGBA image + hotspot)
 *  - Bidirectional window events: minimize, maximize/recover, focus/blur, resize, close, clipboard
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>

#define BRIDGE_PORT         5902
#define MAX_WINDOWS         64
#define MAX_POPUPS          32
#define MAX_PENDING_CONNS   32
#define FRAME_INTERVAL_MS   10  /* up to 100Hz smooth pacing on 120Hz OLED */

/* Server -> Client */
#define MSG_META            0x01
#define MSG_FRAME           0x02
#define MSG_CLOSE           0x03
#define MSG_CLIPBOARD       0x04
#define MSG_WM_ACTION       0x05 /* u8 action: 1=minimize, 2=maximize, 3=recover, 4=start_move */
#define MSG_CURSOR          0x06 /* u32 serial, u16 w, h, xhot, yhot, name_len, name[], rgba[] */
#define MSG_ICON            0x07 /* u32 w, h, rgba[w*h*4] */
#define MSG_POPUP_OPEN      0x08 /* u32 popup_xid, i32 rel_x, i32 rel_y, u32 w, u32 h */
#define MSG_POPUP_FRAME     0x09 /* u32 popup_xid, u32 w, u32 h, u8 has_alpha, bgra[w*h*4] */
#define MSG_POPUP_CLOSE     0x0A /* u32 popup_xid */

/* Client -> Server */
#define MSG_POINTER         0x10
#define MSG_KEY             0x11
#define MSG_RESIZE          0x12
#define MSG_FOCUS           0x13
#define MSG_CLOSE_REQ       0x14
#define MSG_SET_CLIPBOARD   0x15
#define MSG_WINDOW_STATE    0x16 /* u8 state: 1=active, 2=inactive, 3=hidden, 4=shown, 5=maximized, 6=restored */
#define MSG_DBLCLICK_TITLE  0x17
#define MSG_POPUP_POINTER   0x18 /* u32 popup_xid, i16 lx, i16 ly, u8 mask, u8 flags */

#define WM_ACTION_MINIMIZE   1
#define WM_ACTION_MAXIMIZE   2
#define WM_ACTION_RECOVER    3
#define WM_ACTION_START_MOVE 4

typedef struct {
    Window client_xid;
    Window frame_xid;
    Damage damage;
    Damage client_damage;
    Pixmap pixmap;
    XImage *shm_img;
    XShmSegmentInfo shm_info;
    bool shm_attached;
    int shm_w, shm_h;
    int x, y;
    int width, height;
    int pm_w, pm_h;
    uint16_t ext_left, ext_right, ext_top, ext_bottom;
    char title[256];
    char wm_class[128];
    int sock_fd;
    bool dirty;
    bool full_dirty;
    int dirty_x0, dirty_y0, dirty_x1, dirty_y1;
    bool meta_dirty;
    bool icon_dirty;
    bool launched;
    bool minimized;
    bool restore_pending;
    bool maximized;
    bool prev_x11_max;
    uint64_t last_max_ms;
    uint64_t last_min_ms;
    bool in_csd_move;
    uint64_t csd_move_ms;
    uint8_t last_buttons;
    unsigned long last_cursor_serial;
    uint64_t last_send_ms;
    uint8_t rx_buf[65536];
    size_t rx_len;
} TrackedWindow;

typedef struct {
    Window xid;
    Window owner_frame;
    Damage damage;
    Pixmap pixmap;
    int x, y;
    int width, height;
    int pm_w, pm_h;
    int depth;
    bool is_subwindow;
    bool open_sent;
    bool dirty;
    uint8_t last_buttons;
    uint64_t last_send_ms;
} TrackedPopup;

typedef struct {
    int fd;
    uint8_t buf[12];
    size_t len;
    uint64_t created_ms;
} PendingConn;

static Display *g_dpy = NULL;
static Window g_root = None;
static int g_damage_ev = 0;
static int g_fixes_ev = 0;
static bool g_has_shm = false;
static uint8_t *g_send_buf = NULL;
static size_t g_send_cap = 0;
static volatile int g_x11_err = 0;
static volatile sig_atomic_t g_running = 1;

static Atom g_atom_net_client_list;
static Atom g_atom_net_frame_extents;
static Atom g_atom_net_wm_name;
static Atom g_atom_net_wm_icon;
static Atom g_atom_net_wm_state;
static Atom g_atom_net_wm_state_hidden;
static Atom g_atom_net_wm_state_max_h;
static Atom g_atom_net_wm_state_max_v;
static Atom g_atom_net_active_window;
static Atom g_atom_net_wm_moveresize;
static Atom g_atom_utf8_string;
static Atom g_atom_wm_protocols;
static Atom g_atom_wm_delete_window;
static Atom g_atom_net_wm_window_type;
static Atom g_atom_net_wm_window_type_desktop;
static Atom g_atom_net_wm_window_type_dock;
static Atom g_atom_net_wm_window_type_splash;
static Atom g_atom_clipboard;

static TrackedWindow g_wins[MAX_WINDOWS];
static int g_win_count = 0;

static TrackedPopup g_popups[MAX_POPUPS];
static int g_popup_count = 0;

static PendingConn g_pending[MAX_PENDING_CONNS];
static int g_pending_count = 0;

static Window g_raised_frame = None;
static Window g_focused_client = None;
static Window g_hovered_frame = None;
static bool g_has_or_popups = false;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int x11_error_handler(Display *dpy, XErrorEvent *ev) {
    (void)dpy;
    g_x11_err = ev->error_code;
    return 0;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int sndbuf = 8 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
}

static bool write_all_fd(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t sent = 0;
    int retries = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            retries = 0;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++retries > 200) return false;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            poll(&pfd, 1, 10);
        } else {
            return false;
        }
    }
    return true;
}

static bool send_msg(int fd, uint8_t type, const void *payload, uint32_t len) {
    if (fd < 0) return false;
    uint8_t hdr[5];
    hdr[0] = type;
    memcpy(hdr + 1, &len, 4);
    if (!write_all_fd(fd, hdr, 5)) return false;
    if (len > 0 && !write_all_fd(fd, payload, len)) return false;
    return true;
}

static Window get_top_frame(Window w) {
    Window cur = w, r, p, *ch;
    unsigned int n;
    while (cur && cur != g_root) {
        g_x11_err = 0;
        if (!XQueryTree(g_dpy, cur, &r, &p, &ch, &n) || g_x11_err) break;
        if (ch) XFree(ch);
        if (p == g_root) return cur;
        cur = p;
    }
    return cur;
}

static bool is_ignored_window_type(Window client) {
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    bool ignored = false;
    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, client, g_atom_net_wm_window_type, 0, 16, False,
                           XA_ATOM, &type, &fmt, &nitems, &after, &data) == Success && data) {
        Atom *atoms = (Atom *)data;
        for (unsigned long i = 0; i < nitems; i++) {
            if (atoms[i] == g_atom_net_wm_window_type_desktop ||
                atoms[i] == g_atom_net_wm_window_type_dock ||
                atoms[i] == g_atom_net_wm_window_type_splash) {
                ignored = true;
                break;
            }
        }
        XFree(data);
    }
    return ignored;
}

static void fetch_window_class(Window client, char *out, size_t cap) {
    out[0] = '\0';
    XClassHint ch = { NULL, NULL };
    g_x11_err = 0;
    if (XGetClassHint(g_dpy, client, &ch)) {
        if (ch.res_class && ch.res_class[0]) snprintf(out, cap, "%s", ch.res_class);
        else if (ch.res_name && ch.res_name[0]) snprintf(out, cap, "%s", ch.res_name);
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
}

static void fetch_window_title(Window client, char *out, size_t cap) {
    out[0] = '\0';
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, client, g_atom_net_wm_name, 0, 256, False,
                           g_atom_utf8_string, &type, &fmt, &nitems, &after, &data) == Success &&
        data && nitems > 0) {
        size_t n = nitems < cap - 1 ? nitems : cap - 1;
        memcpy(out, data, n);
        out[n] = '\0';
        XFree(data);
        return;
    }
    if (data) XFree(data);

    char *wm_name = NULL;
    g_x11_err = 0;
    if (XFetchName(g_dpy, client, &wm_name) && wm_name) {
        snprintf(out, cap, "%s", wm_name);
        XFree(wm_name);
        if (out[0]) return;
    }

    fetch_window_class(client, out, cap);
    if (!out[0]) snprintf(out, cap, "Linux App");
}

static void fetch_frame_extents(TrackedWindow *w) {
    w->ext_left = w->ext_right = w->ext_top = w->ext_bottom = 0;
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, w->client_xid, g_atom_net_frame_extents, 0, 4, False,
                           XA_CARDINAL, &type, &fmt, &nitems, &after, &data) == Success &&
        data && nitems >= 4) {
        unsigned long *fe = (unsigned long *)data;
        w->ext_left   = (uint16_t)(fe[0] < 512 ? fe[0] : 0);
        w->ext_right  = (uint16_t)(fe[1] < 512 ? fe[1] : 0);
        w->ext_top    = (uint16_t)(fe[2] < 512 ? fe[2] : 0);
        w->ext_bottom = (uint16_t)(fe[3] < 512 ? fe[3] : 0);
    }
    if (data) XFree(data);
}

/* ---------------- Per-App Dock Icon Extraction & Crisp 128x128 Synthesis ---------------- */
static void put_px_blend(uint8_t *rgba, int sz, int x, int y,
                         uint8_t r, uint8_t g, uint8_t b, float a) {
    if (x < 0 || y < 0 || x >= sz || y >= sz || a <= 0.0f) return;
    if (a > 1.0f) a = 1.0f;
    uint8_t *p = rgba + ((size_t)y * sz + x) * 4;
    float da = p[3] / 255.0f;
    float oa = a + da * (1.0f - a);
    if (oa <= 0.0001f) return;
    p[0] = (uint8_t)((r * a + p[0] * da * (1.0f - a)) / oa);
    p[1] = (uint8_t)((g * a + p[1] * da * (1.0f - a)) / oa);
    p[2] = (uint8_t)((b * a + p[2] * da * (1.0f - a)) / oa);
    p[3] = (uint8_t)(oa * 255.0f);
}

static void draw_thick_line(uint8_t *rgba, int sz, float x0, float y0, float x1, float y1,
                            float radius, uint8_t r, uint8_t g, uint8_t b) {
    float dx = x1 - x0, dy = y1 - y0;
    float len2 = dx * dx + dy * dy;
    int minx = (int)floorf(fminf(x0, x1) - radius - 2);
    int maxx = (int)ceilf(fmaxf(x0, x1) + radius + 2);
    int miny = (int)floorf(fminf(y0, y1) - radius - 2);
    int maxy = (int)ceilf(fmaxf(y0, y1) + radius + 2);
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float t = len2 > 0.0001f ? ((x - x0) * dx + (y - y0) * dy) / len2 : 0.0f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float px = x0 + t * dx, py = y0 + t * dy;
            float d = hypotf(x - px, y - py);
            float cov = radius + 0.7f - d;
            if (cov > 0.0f) put_px_blend(rgba, sz, x, y, r, g, b, cov);
        }
    }
}

static void draw_gear(uint8_t *rgba, int sz, float cx, float cy, float r_outer, float r_inner,
                      int teeth, uint8_t r, uint8_t g, uint8_t b) {
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float dist = hypotf(dx, dy);
            float ang = atan2f(dy, dx);
            float tooth = 0.5f + 0.5f * cosf(ang * teeth);
            float edge = r_outer - (1.0f - tooth) * (r_outer * 0.22f);
            float a_out = edge + 0.8f - dist;
            float a_in = dist - (r_inner - 0.8f);
            float cov = fminf(a_out, a_in);
            if (cov > 0.0f) put_px_blend(rgba, sz, x, y, r, g, b, cov);
        }
    }
}

/* Minimal 5x7 uppercase bitmap glyphs for generic monogram fallback */
static uint8_t glyph_row(char ch, int row) {
    static const struct { char c; uint8_t r[7]; } font[] = {
        {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'D',{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
        {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
        {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
    };
    char u = (char)toupper((unsigned char)ch);
    for (size_t i = 0; i < sizeof(font) / sizeof(font[0]); i++) {
        if (font[i].c == u) return font[i].r[row];
    }
    return font[11].r[row]; /* 'L' */
}

static void synthesize_app_icon(const char *app_class, const char *title, uint8_t *rgba, int sz) {
    memset(rgba, 0, (size_t)sz * sz * 4);
    const char *key = (app_class && app_class[0]) ? app_class : (title ? title : "Linux");

    bool is_gears = strcasestr(key, "gear") != NULL || (title && strcasestr(title, "gear") != NULL);
    bool is_term  = strcasestr(key, "term") != NULL || strcasestr(key, "rxvt") != NULL ||
                    strcasestr(key, "konsole") != NULL || (title && strcasestr(title, "terminal") != NULL);
    bool is_clock = strcasestr(key, "clock") != NULL || (title && strcasestr(title, "clock") != NULL);

    /* Choose crisp HarmonyOS-style squircle gradient background */
    uint8_t r0 = 37, g0 = 99, b0 = 235, r1 = 29, g1 = 78, b1 = 216;
    if (is_gears) {
        r0 = 16; g0 = 185; b0 = 129; r1 = 5; g1 = 150; b1 = 105;
    } else if (is_term) {
        r0 = 30; g0 = 41; b0 = 59; r1 = 15; g1 = 23; b1 = 42;
    } else if (is_clock) {
        r0 = 59; g0 = 130; b0 = 246; r1 = 37; g1 = 99; b1 = 235;
    } else {
        /* Deterministic vivid palette from app name hash */
        unsigned h = 2166136261u;
        for (const char *s = key; *s; s++) h = (h ^ (unsigned char)tolower((unsigned char)*s)) * 16777619u;
        static const uint8_t pal[][6] = {
            {99,102,241, 67,56,202},   {236,72,153, 190,24,93},
            {245,158,11, 217,119,6},   {14,165,233, 2,132,199},
            {139,92,246, 109,40,217},  {20,184,166, 15,118,110},
        };
        const uint8_t *c = pal[h % 6];
        r0 = c[0]; g0 = c[1]; b0 = c[2]; r1 = c[3]; g1 = c[4]; b1 = c[5];
    }

    float rad = sz * 0.23f;
    float pad = sz * 0.06f;
    float half = sz * 0.5f;
    float bx = half - pad - rad;
    for (int y = 0; y < sz; y++) {
        float t = (float)y / (float)(sz - 1);
        uint8_t br = (uint8_t)(r0 + (r1 - r0) * t);
        uint8_t bg = (uint8_t)(g0 + (g1 - g0) * t);
        uint8_t bb = (uint8_t)(b0 + (b1 - b0) * t);
        for (int x = 0; x < sz; x++) {
            float dx = fabsf(x + 0.5f - half) - bx;
            float dy = fabsf(y + 0.5f - half) - bx;
            float dist = hypotf(fmaxf(dx, 0.0f), fmaxf(dy, 0.0f)) + fminf(fmaxf(dx, dy), 0.0f) - rad;
            float cov = 0.7f - dist;
            if (cov > 0.0f) put_px_blend(rgba, sz, x, y, br, bg, bb, cov);
        }
    }

    if (is_gears) {
        /* 3 colorful OpenGL gears */
        draw_gear(rgba, sz, sz * 0.40f, sz * 0.58f, sz * 0.25f, sz * 0.09f, 10, 239, 68, 68);
        draw_gear(rgba, sz, sz * 0.69f, sz * 0.42f, sz * 0.19f, sz * 0.07f, 8, 59, 130, 246);
        draw_gear(rgba, sz, sz * 0.65f, sz * 0.73f, sz * 0.15f, sz * 0.05f, 8, 250, 204, 21);
    } else if (is_term) {
        /* Sleek >_ prompt */
        draw_thick_line(rgba, sz, sz * 0.25f, sz * 0.34f, sz * 0.48f, sz * 0.50f, sz * 0.045f, 52, 211, 153);
        draw_thick_line(rgba, sz, sz * 0.48f, sz * 0.50f, sz * 0.25f, sz * 0.66f, sz * 0.045f, 52, 211, 153);
        draw_thick_line(rgba, sz, sz * 0.54f, sz * 0.66f, sz * 0.77f, sz * 0.66f, sz * 0.045f, 226, 232, 240);
    } else if (is_clock) {
        /* Crisp white clock dial + hands */
        float cr = sz * 0.32f;
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                float d = hypotf(x - half, y - half);
                float ring = 2.6f - fabsf(d - cr);
                if (ring > 0.0f) put_px_blend(rgba, sz, x, y, 248, 250, 252, ring);
            }
        }
        draw_thick_line(rgba, sz, half, half, half, half - cr * 0.65f, sz * 0.032f, 248, 250, 252);
        draw_thick_line(rgba, sz, half, half, half + cr * 0.52f, half + cr * 0.22f, sz * 0.028f, 250, 204, 21);
    } else {
        /* Bold centered monogram letter */
        char ch = 'L';
        for (const char *s = key; *s; s++) {
            if (isalpha((unsigned char)*s)) { ch = *s; break; }
        }
        int cell = sz / 12;
        int ox = (sz - cell * 5) / 2;
        int oy = (sz - cell * 7) / 2;
        for (int row = 0; row < 7; row++) {
            uint8_t bits = glyph_row(ch, row);
            for (int col = 0; col < 5; col++) {
                if (bits & (1u << (4 - col))) {
                    for (int dy = 0; dy < cell; dy++)
                        for (int dx = 0; dx < cell; dx++)
                            put_px_blend(rgba, sz, ox + col * cell + dx, oy + row * cell + dy, 255, 255, 255, 1.0f);
                }
            }
        }
    }
}

static void send_window_icon(TrackedWindow *w) {
    if (w->sock_fd < 0) return;
    w->icon_dirty = false;

    /* 1. Try real X11 _NET_WM_ICON property */
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    uint32_t best_w = 0, best_h = 0;
    unsigned long *best_pixels = NULL;

    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, w->client_xid, g_atom_net_wm_icon, 0, 262144, False,
                           XA_CARDINAL, &type, &fmt, &nitems, &after, &data) == Success &&
        data && fmt == 32 && nitems >= 3) {
        unsigned long *arr = (unsigned long *)data;
        unsigned long pos = 0;
        int best_score = -1;
        while (pos + 2 <= nitems) {
            unsigned long iw = arr[pos];
            unsigned long ih = arr[pos + 1];
            if (iw == 0 || ih == 0 || iw > 512 || ih > 512 || pos + 2 + iw * ih > nitems) break;
            if (iw == ih) {
                int score = (iw <= 128) ? (int)iw : (256 - (int)iw / 4);
                if (score > best_score) {
                    best_score = score;
                    best_w = (uint32_t)iw;
                    best_h = (uint32_t)ih;
                    best_pixels = &arr[pos + 2];
                }
            }
            pos += 2 + iw * ih;
        }
    }

    uint32_t iw = 128, ih = 128;
    uint8_t *payload = NULL;
    if (best_pixels && best_w > 0 && best_h > 0) {
        iw = best_w;
        ih = best_h;
        payload = malloc(8 + (size_t)iw * ih * 4);
        if (payload) {
            memcpy(payload, &iw, 4);
            memcpy(payload + 4, &ih, 4);
            uint8_t *dst = payload + 8;
            for (uint32_t i = 0; i < iw * ih; i++) {
                uint32_t argb = (uint32_t)best_pixels[i];
                dst[i * 4 + 0] = (uint8_t)((argb >> 16) & 0xff); /* R */
                dst[i * 4 + 1] = (uint8_t)((argb >> 8)  & 0xff); /* G */
                dst[i * 4 + 2] = (uint8_t)(argb & 0xff);         /* B */
                dst[i * 4 + 3] = (uint8_t)((argb >> 24) & 0xff); /* A */
            }
        }
    } else {
        payload = malloc(8 + (size_t)iw * ih * 4);
        if (payload) {
            memcpy(payload, &iw, 4);
            memcpy(payload + 4, &ih, 4);
            synthesize_app_icon(w->wm_class, w->title, payload + 8, (int)iw);
        }
    }
    if (data) XFree(data);

    if (payload) {
        if (!send_msg(w->sock_fd, MSG_ICON, payload, 8 + iw * ih * 4)) {
            close(w->sock_fd);
            w->sock_fd = -1;
        }
        free(payload);
    }
}

/* ---------------- Live XFixes Mouse Cursor Sync ---------------- */
static void send_current_cursor(TrackedWindow *w, bool force) {
    if (!w || w->sock_fd < 0) return;
    g_x11_err = 0;
    XFixesCursorImage *ci = XFixesGetCursorImage(g_dpy);
    if (!ci || g_x11_err) {
        if (ci) XFree(ci);
        return;
    }
    if (!force && ci->cursor_serial == w->last_cursor_serial) {
        XFree(ci);
        return;
    }
    w->last_cursor_serial = ci->cursor_serial;

    const char *cname = (ci->name && ci->name[0]) ? ci->name : "";
    /* Recognize classic unnamed X11 bitmap cursors (e.g. xterm 9x16 hot 4,8) */
    if (!cname[0]) {
        if (ci->width == 9 && ci->height == 16 && ci->xhot == 4 && ci->yhot == 8) {
            cname = "xterm";
        } else if (ci->width <= 24 && ci->height <= 24 && ci->xhot <= 4 && ci->yhot <= 4) {
            cname = "left_ptr";
        }
    }

    uint32_t serial = (uint32_t)ci->cursor_serial;
    uint16_t cw = ci->width <= 128 ? ci->width : 0;
    uint16_t ch = ci->height <= 128 ? ci->height : 0;
    uint16_t xhot = ci->xhot < cw ? ci->xhot : 0;
    uint16_t yhot = ci->yhot < ch ? ci->yhot : 0;
    uint16_t nlen = (uint16_t)strlen(cname);
    if (nlen > 64) nlen = 64;

    /* Only attach raw RGBA pixels when cursor name is empty/custom */
    bool include_pixels = (nlen == 0 && cw > 0 && ch > 0);
    uint32_t pbytes = include_pixels ? (uint32_t)cw * (uint32_t)ch * 4 : 0;
    uint32_t total = 14 + nlen + pbytes;
    uint8_t *buf = malloc(total);
    if (buf) {
        uint32_t off = 0;
        uint16_t send_w = include_pixels ? cw : 0;
        uint16_t send_h = include_pixels ? ch : 0;
        memcpy(buf + off, &serial, 4); off += 4;
        memcpy(buf + off, &send_w, 2); off += 2;
        memcpy(buf + off, &send_h, 2); off += 2;
        memcpy(buf + off, &xhot, 2);   off += 2;
        memcpy(buf + off, &yhot, 2);   off += 2;
        memcpy(buf + off, &nlen, 2);   off += 2;
        if (nlen > 0) { memcpy(buf + off, cname, nlen); off += nlen; }
        if (include_pixels && ci->pixels) {
            uint8_t *dst = buf + off;
            for (uint32_t i = 0; i < (uint32_t)cw * ch; i++) {
                uint32_t argb = (uint32_t)ci->pixels[i];
                uint8_t a = (uint8_t)((argb >> 24) & 0xff);
                uint8_t r = (uint8_t)((argb >> 16) & 0xff);
                uint8_t g = (uint8_t)((argb >> 8)  & 0xff);
                uint8_t b = (uint8_t)(argb & 0xff);
                /* Un-premultiply if alpha in (0,255) */
                if (a > 0 && a < 255) {
                    r = (uint8_t)((r * 255u) / a > 255u ? 255u : (r * 255u) / a);
                    g = (uint8_t)((g * 255u) / a > 255u ? 255u : (g * 255u) / a);
                    b = (uint8_t)((b * 255u) / a > 255u ? 255u : (b * 255u) / a);
                }
                dst[i * 4 + 0] = r;
                dst[i * 4 + 1] = g;
                dst[i * 4 + 2] = b;
                dst[i * 4 + 3] = a;
            }
        }
        send_msg(w->sock_fd, MSG_CURSOR, buf, total);
        free(buf);
    }
    XFree(ci);
}

static void send_wm_action(TrackedWindow *w, uint8_t action) {
    if (!w || w->sock_fd < 0) return;
    send_msg(w->sock_fd, MSG_WM_ACTION, &action, 1);
}

static void send_meta(TrackedWindow *w) {
    if (w->sock_fd < 0) return;
    uint16_t tlen = (uint16_t)strlen(w->title);
    uint8_t buf[512];
    uint32_t off = 0;
    uint32_t fx = (uint32_t)w->frame_xid;
    uint32_t cx = (uint32_t)w->client_xid;
    uint32_t fw = (uint32_t)w->width;
    uint32_t fh = (uint32_t)w->height;
    memcpy(buf + off, &fx, 4); off += 4;
    memcpy(buf + off, &cx, 4); off += 4;
    memcpy(buf + off, &fw, 4); off += 4;
    memcpy(buf + off, &fh, 4); off += 4;
    memcpy(buf + off, &w->ext_left, 2); off += 2;
    memcpy(buf + off, &w->ext_right, 2); off += 2;
    memcpy(buf + off, &w->ext_top, 2); off += 2;
    memcpy(buf + off, &w->ext_bottom, 2); off += 2;
    memcpy(buf + off, &tlen, 2); off += 2;
    memcpy(buf + off, w->title, tlen); off += tlen;
    if (!send_msg(w->sock_fd, MSG_META, buf, off)) {
        close(w->sock_fd);
        w->sock_fd = -1;
    }
    w->meta_dirty = false;
}

static void launch_hap_window(TrackedWindow *w) {
    if (w->launched) return;
    w->launched = true;

    char xid_s[32], w_s[32], h_s[32], tb_s[32];
    snprintf(xid_s, sizeof(xid_s), "%lu", (unsigned long)w->frame_xid);
    snprintf(w_s, sizeof(w_s), "%d", w->width);
    snprintf(h_s, sizeof(h_s), "%d", w->height);
    snprintf(tb_s, sizeof(tb_s), "%u", (unsigned)w->ext_top);

    fprintf(stderr, "[wm-bridge] Launching HarmonyOS window for frame=0x%lx client=0x%lx %dx%d tb=%u class=\"%s\" title=\"%s\"\n",
            (unsigned long)w->frame_xid, (unsigned long)w->client_xid,
            w->width, w->height, (unsigned)w->ext_top, w->wm_class, w->title);

    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        unsetenv("LD_LIBRARY_PATH");
        unsetenv("LD_PRELOAD");
        char *argv[] = {
            (char *)"/system/bin/aa",
            (char *)"start",
            (char *)"-b", (char *)"com.aptohos.display",
            (char *)"-a", (char *)"EntryAbility",
            (char *)"--pi", (char *)"xid", xid_s,
            (char *)"--pi", (char *)"width", w_s,
            (char *)"--pi", (char *)"height", h_s,
            (char *)"--pi", (char *)"titlebar", tb_s,
            (char *)"--ps", (char *)"title", w->title[0] ? w->title : (char *)"Linux App",
            NULL
        };
        /* Raw AArch64 svc #0 execve bypasses glibc FHS hiding of /system */
        register long x8 __asm__("x8") = 221;
        register long x0 __asm__("x0") = (long)(uintptr_t)"/system/bin/aa";
        register long x1 __asm__("x1") = (long)(uintptr_t)argv;
        register long x2 __asm__("x2") = (long)(uintptr_t)environ;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
        _exit(127);
    }
}

static TrackedWindow *find_by_client(Window c) {
    for (int i = 0; i < g_win_count; i++)
        if (g_wins[i].client_xid == c) return &g_wins[i];
    return NULL;
}

static TrackedWindow *find_by_frame(Window f) {
    for (int i = 0; i < g_win_count; i++)
        if (g_wins[i].frame_xid == f) return &g_wins[i];
    return NULL;
}

static void destroy_window_shm(TrackedWindow *w) {
    if (w->shm_attached) {
        g_x11_err = 0;
        XShmDetach(g_dpy, &w->shm_info);
        XSync(g_dpy, False);
        w->shm_attached = false;
    }
    if (w->shm_img) {
        XDestroyImage(w->shm_img);
        w->shm_img = NULL;
    }
    if (w->shm_info.shmaddr && w->shm_info.shmaddr != (char *)-1) {
        shmdt(w->shm_info.shmaddr);
        w->shm_info.shmaddr = NULL;
    }
    if (w->shm_info.shmid >= 0) {
        shmctl(w->shm_info.shmid, IPC_RMID, NULL);
        w->shm_info.shmid = -1;
    }
    w->shm_w = w->shm_h = 0;
}

static bool ensure_window_shm(TrackedWindow *w, int width, int height) {
    if (!g_has_shm || width < 2 || height < 2) return false;
    if (w->shm_attached && w->shm_img && w->shm_w == width && w->shm_h == height)
        return true;

    destroy_window_shm(w);
    memset(&w->shm_info, 0, sizeof(w->shm_info));
    w->shm_info.shmid = -1;

    XImage *xim = XShmCreateImage(g_dpy, DefaultVisual(g_dpy, DefaultScreen(g_dpy)),
                                  (unsigned)DefaultDepth(g_dpy, DefaultScreen(g_dpy)),
                                  ZPixmap, NULL, &w->shm_info, (unsigned)width, (unsigned)height);
    if (!xim) return false;

    size_t sz = (size_t)xim->bytes_per_line * (size_t)xim->height;
    w->shm_info.shmid = shmget(IPC_PRIVATE, sz, IPC_CREAT | 0600);
    if (w->shm_info.shmid < 0) {
        XDestroyImage(xim);
        return false;
    }
    w->shm_info.shmaddr = xim->data = (char *)shmat(w->shm_info.shmid, NULL, 0);
    if (w->shm_info.shmaddr == (char *)-1) {
        w->shm_info.shmaddr = NULL;
        shmctl(w->shm_info.shmid, IPC_RMID, NULL);
        w->shm_info.shmid = -1;
        XDestroyImage(xim);
        return false;
    }
    w->shm_info.readOnly = False;
    g_x11_err = 0;
    if (!XShmAttach(g_dpy, &w->shm_info)) {
        shmdt(w->shm_info.shmaddr);
        w->shm_info.shmaddr = NULL;
        shmctl(w->shm_info.shmid, IPC_RMID, NULL);
        w->shm_info.shmid = -1;
        XDestroyImage(xim);
        return false;
    }
    XSync(g_dpy, False);
    /* Mark segment RMID now so kernel auto-reclaims even on unexpected exit */
    shmctl(w->shm_info.shmid, IPC_RMID, NULL);
    w->shm_info.shmid = -1;
    if (g_x11_err) {
        /* XShmAttach failed on the server: do NOT call XShmDetach (that would
         * queue an async BadShmSeg error that aborts the XGetImage fallback!). */
        shmdt(w->shm_info.shmaddr);
        w->shm_info.shmaddr = NULL;
        XDestroyImage(xim);
        fprintf(stderr, "[wm-bridge] MIT-SHM XShmAttach error=%d; falling back to XGetImage\n", g_x11_err);
        g_has_shm = false;
        return false;
    }
    w->shm_img = xim;
    w->shm_attached = true;
    w->shm_w = width;
    w->shm_h = height;
    return true;
}

static void mark_full_dirty(TrackedWindow *w) {
    w->dirty = true;
    w->full_dirty = true;
    w->dirty_x0 = 0;
    w->dirty_y0 = 0;
    w->dirty_x1 = w->width;
    w->dirty_y1 = w->height;
}

static void add_dirty_rect(TrackedWindow *w, int x, int y, int rw, int rh) {
    if (rw <= 0 || rh <= 0) return;
    int x0 = x - 2;
    int y0 = y - 2;
    int x1 = x + rw + 2;
    int y1 = y + rh + 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w->width) x1 = w->width;
    if (y1 > w->height) y1 = w->height;
    if (x1 <= x0 || y1 <= y0) return;
    if (!w->dirty) {
        w->dirty_x0 = x0;
        w->dirty_y0 = y0;
        w->dirty_x1 = x1;
        w->dirty_y1 = y1;
    } else {
        if (x0 < w->dirty_x0) w->dirty_x0 = x0;
        if (y0 < w->dirty_y0) w->dirty_y0 = y0;
        if (x1 > w->dirty_x1) w->dirty_x1 = x1;
        if (y1 > w->dirty_y1) w->dirty_y1 = y1;
    }
    w->dirty = true;
}

static TrackedPopup *find_popup(Window p) {
    for (int i = 0; i < g_popup_count; i++)
        if (g_popups[i].xid == p) return &g_popups[i];
    return NULL;
}

static void send_popup_open_msg(TrackedWindow *owner, TrackedPopup *pop) {
    if (!owner || owner->sock_fd < 0) return;
    uint8_t buf[20];
    uint32_t pxid = (uint32_t)pop->xid;
    int32_t rx = (int32_t)(pop->x - owner->x);
    int32_t ry = (int32_t)(pop->y - owner->y);
    uint32_t pw = (uint32_t)pop->width;
    uint32_t ph = (uint32_t)pop->height;
    memcpy(buf + 0,  &pxid, 4);
    memcpy(buf + 4,  &rx,   4);
    memcpy(buf + 8,  &ry,   4);
    memcpy(buf + 12, &pw,   4);
    memcpy(buf + 16, &ph,   4);
    send_msg(owner->sock_fd, MSG_POPUP_OPEN, buf, sizeof(buf));
    pop->open_sent = true;
}

static void send_popup_close_msg(TrackedWindow *owner, Window pxid) {
    if (!owner || owner->sock_fd < 0) return;
    uint32_t id = (uint32_t)pxid;
    send_msg(owner->sock_fd, MSG_POPUP_CLOSE, &id, 4);
}

static void remove_popup_at(int idx, bool notify_owner) {
    TrackedPopup *pop = &g_popups[idx];
    TrackedWindow *owner = find_by_frame(pop->owner_frame);
    if (notify_owner && owner) {
        if (pop->is_subwindow && pop->open_sent) {
            send_popup_close_msg(owner, pop->xid);
        } else {
            mark_full_dirty(owner);
        }
    }
    if (pop->pixmap != None) { g_x11_err = 0; XFreePixmap(g_dpy, pop->pixmap); }
    if (pop->damage != None) { g_x11_err = 0; XDamageDestroy(g_dpy, pop->damage); }
    for (int j = idx; j < g_popup_count - 1; j++) g_popups[j] = g_popups[j + 1];
    g_popup_count--;
    bool any_inwin = false;
    for (int i = 0; i < g_popup_count; i++) {
        if (!g_popups[i].is_subwindow) { any_inwin = true; break; }
    }
    g_has_or_popups = any_inwin;
}

static void close_popups_for_owner(TrackedWindow *owner, bool notify_owner) {
    for (int i = g_popup_count - 1; i >= 0; i--) {
        if (g_popups[i].owner_frame == owner->frame_xid) {
            remove_popup_at(i, notify_owner);
        }
    }
}

static TrackedWindow *pick_popup_owner(int px, int py, int pw, int ph) {
    TrackedWindow *best = NULL;
    if (g_focused_client != None) {
        TrackedWindow *fw = find_by_client(g_focused_client);
        if (fw && fw->sock_fd >= 0 && !fw->minimized) best = fw;
    }
    if (!best && g_hovered_frame != None) {
        TrackedWindow *hw = find_by_frame(g_hovered_frame);
        if (hw && hw->sock_fd >= 0 && !hw->minimized) best = hw;
    }
    if (!best) {
        long best_area = -1;
        for (int i = 0; i < g_win_count; i++) {
            TrackedWindow *w = &g_wins[i];
            if (w->sock_fd < 0 || w->minimized) continue;
            int ox0 = px > w->x ? px : w->x;
            int oy0 = py > w->y ? py : w->y;
            int ox1 = (px + pw) < (w->x + w->width) ? (px + pw) : (w->x + w->width);
            int oy1 = (py + ph) < (w->y + w->height) ? (py + ph) : (w->y + w->height);
            long area = (ox1 > ox0 && oy1 > oy0) ? (long)(ox1 - ox0) * (long)(oy1 - oy0) : 0;
            if (area > best_area) { best_area = area; best = w; }
        }
    }
    return best;
}

static void track_or_update_popup(Window pwin) {
    if (pwin == None || pwin == g_root) return;
    if (find_by_frame(pwin) || find_by_client(pwin)) return;

    XWindowAttributes ca;
    g_x11_err = 0;
    if (!XGetWindowAttributes(g_dpy, pwin, &ca) || g_x11_err) return;
    if (!ca.override_redirect || ca.map_state != IsViewable ||
        ca.class == InputOnly || ca.width < 8 || ca.height < 8) {
        TrackedPopup *ex = find_popup(pwin);
        if (ex) remove_popup_at((int)(ex - g_popups), true);
        return;
    }

    TrackedPopup *pop = find_popup(pwin);
    TrackedWindow *owner = pop ? find_by_frame(pop->owner_frame) : NULL;
    if (!owner || owner->sock_fd < 0 || owner->minimized) {
        owner = pick_popup_owner(ca.x, ca.y, ca.width, ca.height);
    }
    if (!owner) return;

    bool is_new = (pop == NULL);
    if (is_new) {
        if (g_popup_count >= MAX_POPUPS) return;
        pop = &g_popups[g_popup_count++];
        memset(pop, 0, sizeof(*pop));
        pop->xid = pwin;
        pop->owner_frame = owner->frame_xid;
        g_x11_err = 0;
        XCompositeRedirectWindow(g_dpy, pwin, CompositeRedirectAutomatic);
        pop->damage = XDamageCreate(g_dpy, pwin, XDamageReportNonEmpty);
        XSelectInput(g_dpy, pwin, StructureNotifyMask);
    }

    bool geom_changed = is_new || (pop->x != ca.x || pop->y != ca.y ||
                                   pop->width != ca.width || pop->height != ca.height);
    pop->x = ca.x;
    pop->y = ca.y;
    pop->width = ca.width;
    pop->height = ca.height;
    pop->depth = ca.depth;

    int rel_x = pop->x - owner->x;
    int rel_y = pop->y - owner->y;
    bool overflows = (rel_x < 0 || rel_y < 0 ||
                      rel_x + pop->width > owner->width ||
                      rel_y + pop->height > owner->height);
    bool was_sub = pop->is_subwindow;
    pop->is_subwindow = overflows;

    if (overflows) {
        if (!was_sub && !is_new) {
            /* Promoted from in-window to native sub-window: erase old composited copy from owner */
            mark_full_dirty(owner);
        }
        if (geom_changed || !pop->open_sent) {
            fprintf(stderr, "[wm-bridge] Floating popup 0x%lx (%dx%d rel=%d,%d depth=%d) -> HarmonyOS sub-window of frame=0x%lx\n",
                    (unsigned long)pop->xid, pop->width, pop->height, rel_x, rel_y,
                    pop->depth, (unsigned long)owner->frame_xid);
            send_popup_open_msg(owner, pop);
        }
        pop->dirty = true;
    } else {
        if (was_sub && pop->open_sent) {
            send_popup_close_msg(owner, pop->xid);
            pop->open_sent = false;
        }
        g_has_or_popups = true;
        mark_full_dirty(owner);
    }

    bool any_inwin = false;
    for (int i = 0; i < g_popup_count; i++) {
        if (!g_popups[i].is_subwindow) { any_inwin = true; break; }
    }
    g_has_or_popups = any_inwin;
}

static void capture_and_send_popup(TrackedPopup *pop) {
    if (!pop->is_subwindow) { pop->dirty = false; return; }
    TrackedWindow *owner = find_by_frame(pop->owner_frame);
    if (!owner || owner->sock_fd < 0 || owner->minimized) {
        pop->dirty = false;
        return;
    }

    XWindowAttributes ca;
    g_x11_err = 0;
    if (!XGetWindowAttributes(g_dpy, pop->xid, &ca) || g_x11_err ||
        ca.map_state != IsViewable || ca.width < 2 || ca.height < 2) {
        remove_popup_at((int)(pop - g_popups), true);
        return;
    }
    if (ca.x != pop->x || ca.y != pop->y || ca.width != pop->width || ca.height != pop->height) {
        pop->x = ca.x; pop->y = ca.y;
        pop->width = ca.width; pop->height = ca.height;
        pop->depth = ca.depth;
        send_popup_open_msg(owner, pop);
    } else if (!pop->open_sent) {
        send_popup_open_msg(owner, pop);
    }

    if (pop->pixmap == None || pop->pm_w != pop->width || pop->pm_h != pop->height) {
        if (pop->pixmap != None) { g_x11_err = 0; XFreePixmap(g_dpy, pop->pixmap); pop->pixmap = None; }
        g_x11_err = 0;
        pop->pixmap = XCompositeNameWindowPixmap(g_dpy, pop->xid);
        if (g_x11_err || pop->pixmap == None) { pop->pixmap = None; return; }
        pop->pm_w = pop->width;
        pop->pm_h = pop->height;
    }

    if (pop->damage != None) {
        g_x11_err = 0;
        XDamageSubtract(g_dpy, pop->damage, None, None);
    }

    g_x11_err = 0;
    XImage *img = XGetImage(g_dpy, pop->pixmap, 0, 0, (unsigned)pop->width, (unsigned)pop->height,
                            AllPlanes, ZPixmap);
    if (!img || g_x11_err) {
        if (img) XDestroyImage(img);
        if (pop->pixmap != None) { XFreePixmap(g_dpy, pop->pixmap); pop->pixmap = None; }
        return;
    }

    uint32_t pxid = (uint32_t)pop->xid;
    uint32_t pw = (uint32_t)pop->width;
    uint32_t ph = (uint32_t)pop->height;
    uint8_t has_alpha = (pop->depth == 32) ? 1u : 0u;
    uint32_t pix_bytes = pw * ph * 4u;
    uint32_t total_len = 13u + pix_bytes;
    size_t pkt_len = 18u + (size_t)pix_bytes;

    if (pkt_len > g_send_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_send_buf, pkt_len);
        if (!nb) { XDestroyImage(img); return; }
        g_send_buf = nb;
        g_send_cap = pkt_len;
    }

    g_send_buf[0] = MSG_POPUP_FRAME;
    memcpy(g_send_buf + 1,  &total_len, 4);
    memcpy(g_send_buf + 5,  &pxid, 4);
    memcpy(g_send_buf + 9,  &pw, 4);
    memcpy(g_send_buf + 13, &ph, 4);
    g_send_buf[17] = has_alpha;

    uint8_t *dst_px = g_send_buf + 18;
    size_t row_bytes = (size_t)pw * 4u;
    if ((size_t)img->bytes_per_line == row_bytes) {
        memcpy(dst_px, img->data, pix_bytes);
    } else {
        for (uint32_t y = 0; y < ph; y++) {
            memcpy(dst_px + (size_t)y * row_bytes,
                   (uint8_t *)img->data + (size_t)y * (size_t)img->bytes_per_line,
                   row_bytes);
        }
    }
    XDestroyImage(img);

    pop->dirty = false;
    pop->last_send_ms = now_ms();
    if (!write_all_fd(owner->sock_fd, g_send_buf, pkt_len)) {
        close(owner->sock_fd);
        owner->sock_fd = -1;
    }
}

static void remove_window_at(int idx, bool notify_close) {
    TrackedWindow *w = &g_wins[idx];
    fprintf(stderr, "[wm-bridge] Removing window frame=0x%lx client=0x%lx title=\"%s\"\n",
            (unsigned long)w->frame_xid, (unsigned long)w->client_xid, w->title);
    close_popups_for_owner(w, notify_close);
    if (w->sock_fd >= 0) {
        if (notify_close) send_msg(w->sock_fd, MSG_CLOSE, NULL, 0);
        close(w->sock_fd);
        w->sock_fd = -1;
    }
    destroy_window_shm(w);
    if (w->pixmap != None) { g_x11_err = 0; XFreePixmap(g_dpy, w->pixmap); }
    if (w->damage != None) { g_x11_err = 0; XDamageDestroy(g_dpy, w->damage); }
    if (w->client_damage != None) { g_x11_err = 0; XDamageDestroy(g_dpy, w->client_damage); }
    if (g_raised_frame == w->frame_xid) g_raised_frame = None;
    if (g_focused_client == w->client_xid) g_focused_client = None;
    if (g_hovered_frame == w->frame_xid) g_hovered_frame = None;

    for (int j = idx; j < g_win_count - 1; j++) g_wins[j] = g_wins[j + 1];
    g_win_count--;
}

static void check_wm_state_changes(TrackedWindow *w) {
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    bool is_hidden = false, is_max = false;
    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, w->client_xid, g_atom_net_wm_state, 0, 32, False,
                           XA_ATOM, &type, &fmt, &nitems, &after, &data) == Success && data) {
        Atom *atoms = (Atom *)data;
        for (unsigned long i = 0; i < nitems; i++) {
            if (atoms[i] == g_atom_net_wm_state_hidden) is_hidden = true;
            if (atoms[i] == g_atom_net_wm_state_max_h || atoms[i] == g_atom_net_wm_state_max_v)
                is_max = true;
        }
        XFree(data);
    }

    uint64_t now = now_ms();
    if (is_hidden && !w->minimized && (now - w->last_min_ms >= 350)) {
        w->minimized = true;
        w->restore_pending = false;
        w->last_min_ms = now;
        close_popups_for_owner(w, true);
        if (w->pixmap != None) {
            g_x11_err = 0;
            XFreePixmap(g_dpy, w->pixmap);
            w->pixmap = None;
        }
        fprintf(stderr, "[wm-bridge] Window minimized frame=0x%lx\n", (unsigned long)w->frame_xid);
        send_wm_action(w, WM_ACTION_MINIMIZE);
    } else if (!is_hidden && w->minimized) {
        w->minimized = false;
        w->restore_pending = false;
        if (w->pixmap != None) {
            g_x11_err = 0;
            XFreePixmap(g_dpy, w->pixmap);
            w->pixmap = None;
        }
        mark_full_dirty(w);
    }

    if (is_max) {
        /* Always clear Openbox's virtual-root maximize so HarmonyOS manages real screen maximize */
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = w->client_xid;
        ev.xclient.message_type = g_atom_net_wm_state;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 0; /* _NET_WM_STATE_REMOVE */
        ev.xclient.data.l[1] = (long)g_atom_net_wm_state_max_h;
        ev.xclient.data.l[2] = (long)g_atom_net_wm_state_max_v;
        ev.xclient.data.l[3] = 2;
        XSendEvent(g_dpy, g_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        XFlush(g_dpy);

        /* Edge-triggered + cooldown: Openbox emits multiple PropertyNotify events while
         * adding/removing MAX_H and MAX_V; only toggle HarmonyOS ONCE per user click! */
        if (!w->prev_x11_max && (now - w->last_max_ms >= 450)) {
            w->last_max_ms = now;
            w->maximized = !w->maximized;
            fprintf(stderr, "[wm-bridge] Forwarding %s for frame=0x%lx\n",
                    w->maximized ? "MAXIMIZE" : "RECOVER", (unsigned long)w->frame_xid);
            send_wm_action(w, w->maximized ? WM_ACTION_MAXIMIZE : WM_ACTION_RECOVER);
        }
    }
    w->prev_x11_max = is_max;
}

static void activate_in_openbox(TrackedWindow *w) {
    if (w->minimized || w->restore_pending) {
        w->minimized = false;
        w->restore_pending = true;
        if (w->pixmap != None) {
            g_x11_err = 0;
            XFreePixmap(g_dpy, w->pixmap);
            w->pixmap = None;
        }
        /* Remove _NET_WM_STATE_HIDDEN + request _NET_ACTIVE_WINDOW + map client & frame */
        XEvent hv;
        memset(&hv, 0, sizeof(hv));
        hv.xclient.type = ClientMessage;
        hv.xclient.window = w->client_xid;
        hv.xclient.message_type = g_atom_net_wm_state;
        hv.xclient.format = 32;
        hv.xclient.data.l[0] = 0; /* _NET_WM_STATE_REMOVE */
        hv.xclient.data.l[1] = (long)g_atom_net_wm_state_hidden;
        hv.xclient.data.l[3] = 2;
        XSendEvent(g_dpy, g_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &hv);

        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = w->client_xid;
        ev.xclient.message_type = g_atom_net_active_window;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 2; /* pager */
        ev.xclient.data.l[1] = CurrentTime;
        XSendEvent(g_dpy, g_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        XMapWindow(g_dpy, w->client_xid);
        XMapRaised(g_dpy, w->frame_xid);
        XFlush(g_dpy);
        mark_full_dirty(w);
    }
}

static void track_client_window(Window client) {
    if (find_by_client(client) || g_win_count >= MAX_WINDOWS) return;
    if (is_ignored_window_type(client)) return;

    Window frame = get_top_frame(client);
    if (frame == None || frame == g_root) return;
    if (find_by_frame(frame)) return;

    XWindowAttributes attr;
    g_x11_err = 0;
    if (!XGetWindowAttributes(g_dpy, frame, &attr) || g_x11_err) return;
    if (attr.map_state != IsViewable || attr.width < 16 || attr.height < 16) return;

    TrackedWindow *w = &g_wins[g_win_count++];
    memset(w, 0, sizeof(*w));
    w->client_xid = client;
    w->frame_xid = frame;
    w->x = attr.x;
    w->y = attr.y;
    w->width = attr.width;
    w->height = attr.height;
    w->sock_fd = -1;
    w->shm_info.shmid = -1;
    mark_full_dirty(w);
    w->meta_dirty = true;
    w->icon_dirty = true;

    fetch_window_class(client, w->wm_class, sizeof(w->wm_class));
    fetch_window_title(client, w->title, sizeof(w->title));
    fetch_frame_extents(w);

    /* Park CSD windows with margin from (0,0) so dragging in any direction (including UP/LEFT)
     * immediately produces a ConfigureNotify delta in Openbox for instant HarmonyOS handoff. */
    if (w->ext_top == 0 && w->width + 64 <= 3120 && w->height + 64 <= 2080 &&
        (w->x < 40 || w->y < 40)) {
        XMoveWindow(g_dpy, frame, 64, 64);
        w->x = 64;
        w->y = 64;
    }

    g_x11_err = 0;
    XCompositeRedirectWindow(g_dpy, frame, CompositeRedirectAutomatic);
    w->damage = XDamageCreate(g_dpy, frame, XDamageReportNonEmpty);
    w->client_damage = XDamageCreate(g_dpy, client, XDamageReportNonEmpty);
    XSelectInput(g_dpy, frame, StructureNotifyMask);
    XSelectInput(g_dpy, client, PropertyChangeMask);
    XSync(g_dpy, False);

    launch_hap_window(w);
}

static void sync_client_list(void) {
    Atom type;
    int fmt;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    g_x11_err = 0;
    if (XGetWindowProperty(g_dpy, g_root, g_atom_net_client_list, 0, 256, False,
                           XA_WINDOW, &type, &fmt, &nitems, &after, &data) != Success) {
        return;
    }
    Window *clients = (Window *)data;

    for (int i = g_win_count - 1; i >= 0; i--) {
        bool found = false;
        for (unsigned long k = 0; k < nitems; k++) {
            if (clients && clients[k] == g_wins[i].client_xid) {
                found = true;
                break;
            }
        }
        if (!found) remove_window_at(i, true);
    }

    for (unsigned long k = 0; k < nitems; k++) {
        if (clients) track_client_window(clients[k]);
    }

    if (data) XFree(data);
}

static void composite_popups_onto_image(TrackedWindow *w, XImage *dst, int cap_x, int cap_y, int cap_w, int cap_h) {
    if (!g_has_or_popups) return;
    int wx0 = w->x + cap_x, wy0 = w->y + cap_y;
    int wx1 = wx0 + cap_w, wy1 = wy0 + cap_h;

    for (int i = 0; i < g_popup_count; i++) {
        TrackedPopup *pop = &g_popups[i];
        /* Sub-window popups float natively on HarmonyOS above the parent; never double-composite! */
        if (pop->is_subwindow) continue;
        if (pop->owner_frame != w->frame_xid) continue;

        XWindowAttributes ca;
        g_x11_err = 0;
        if (!XGetWindowAttributes(g_dpy, pop->xid, &ca) || g_x11_err ||
            ca.map_state != IsViewable || ca.width <= 0 || ca.height <= 0) continue;

        int ox0 = ca.x > wx0 ? ca.x : wx0;
        int oy0 = ca.y > wy0 ? ca.y : wy0;
        int ox1 = (ca.x + ca.width) < wx1 ? (ca.x + ca.width) : wx1;
        int oy1 = (ca.y + ca.height) < wy1 ? (ca.y + ca.height) : wy1;
        if (ox1 <= ox0 || oy1 <= oy0) continue;

        g_x11_err = 0;
        Pixmap pm = XCompositeNameWindowPixmap(g_dpy, pop->xid);
        if (g_x11_err || pm == None) continue;
        XImage *pimg = XGetImage(g_dpy, pm, ox0 - ca.x, oy0 - ca.y,
                                 (unsigned)(ox1 - ox0), (unsigned)(oy1 - oy0),
                                 AllPlanes, ZPixmap);
        if (pimg && !g_x11_err && pimg->bits_per_pixel == 32 && dst->bits_per_pixel == 32) {
            int dy0 = oy0 - wy0;
            int dx0 = ox0 - wx0;
            int cw_px = ox1 - ox0;
            int ch_px = oy1 - oy0;
            if (ca.depth == 32) {
                /* Premultiplied ARGB alpha-over compositing for rounded corners & drop shadows */
                for (int row = 0; row < ch_px; row++) {
                    uint8_t *drow = (uint8_t *)dst->data + (size_t)(dy0 + row) * (size_t)dst->bytes_per_line + (size_t)dx0 * 4u;
                    const uint8_t *srow = (const uint8_t *)pimg->data + (size_t)row * (size_t)pimg->bytes_per_line;
                    for (int col = 0; col < cw_px; col++) {
                        uint8_t sa = srow[col * 4 + 3];
                        if (sa == 255) {
                            memcpy(drow + col * 4, srow + col * 4, 4);
                        } else if (sa > 0) {
                            uint32_t inv = 255u - sa;
                            for (int c = 0; c < 3; c++) {
                                uint32_t v = (uint32_t)srow[col * 4 + c] + ((uint32_t)drow[col * 4 + c] * inv + 127u) / 255u;
                                drow[col * 4 + c] = v > 255u ? 255u : (uint8_t)v;
                            }
                            drow[col * 4 + 3] = 255u;
                        }
                    }
                }
            } else {
                for (int row = 0; row < ch_px; row++) {
                    memcpy((uint8_t *)dst->data + (size_t)(dy0 + row) * (size_t)dst->bytes_per_line + (size_t)dx0 * 4u,
                           (uint8_t *)pimg->data + (size_t)row * (size_t)pimg->bytes_per_line,
                           (size_t)cw_px * 4u);
                }
            }
        }
        if (pimg) XDestroyImage(pimg);
        XFreePixmap(g_dpy, pm);
    }
}

static void capture_and_send_frame(TrackedWindow *w) {
    if (w->sock_fd < 0 || w->minimized) return;

    if (w->meta_dirty || w->pixmap == None || w->width < 2 || w->height < 2) {
        XWindowAttributes attr;
        g_x11_err = 0;
        if (!XGetWindowAttributes(g_dpy, w->frame_xid, &attr) || g_x11_err ||
            attr.map_state != IsViewable || attr.width < 2 || attr.height < 2) {
            /* If restoring from minimize, keep dirty so we repaint as soon as MapNotify completes! */
            if (!w->restore_pending) w->dirty = false;
            return;
        }
        w->restore_pending = false;
        w->x = attr.x;
        w->y = attr.y;
        if (attr.width != w->width || attr.height != w->height) {
            w->width = attr.width;
            w->height = attr.height;
            fetch_frame_extents(w);
            w->meta_dirty = true;
            mark_full_dirty(w);
        }
    }
    if (w->meta_dirty) {
        send_meta(w);
        if (w->sock_fd < 0) return;
    }
    if (w->icon_dirty) {
        send_window_icon(w);
        if (w->sock_fd < 0) return;
    }

    if (w->pixmap == None || w->pm_w != w->width || w->pm_h != w->height) {
        if (w->pixmap != None) { g_x11_err = 0; XFreePixmap(g_dpy, w->pixmap); w->pixmap = None; }
        g_x11_err = 0;
        w->pixmap = XCompositeNameWindowPixmap(g_dpy, w->frame_xid);
        if (g_x11_err || w->pixmap == None) { w->pixmap = None; return; }
        w->pm_w = w->width;
        w->pm_h = w->height;
        mark_full_dirty(w);
    }

    /* Atomically fetch & clear server-side accumulated damage regions via XFixes
     * (100% race-free: everything drawn before XDamageSubtract is inside the returned bounds,
     * and everything drawn after queues a fresh XDamageNotify for the next frame!). */
    if (!w->full_dirty && !g_has_or_popups) {
        XserverRegion reg = XFixesCreateRegion(g_dpy, NULL, 0);
        if (w->damage != None) {
            g_x11_err = 0;
            XDamageSubtract(g_dpy, w->damage, None, reg);
            int nr = 0;
            XRectangle bounds = {0, 0, 0, 0};
            XRectangle *rects = XFixesFetchRegionAndBounds(g_dpy, reg, &nr, &bounds);
            if (rects) XFree(rects);
            if (!g_x11_err && bounds.width > 0 && bounds.height > 0) {
                add_dirty_rect(w, bounds.x, bounds.y, bounds.width, bounds.height);
            }
        }
        if (w->client_damage != None) {
            g_x11_err = 0;
            XDamageSubtract(g_dpy, w->client_damage, None, reg);
            int nr = 0;
            XRectangle bounds = {0, 0, 0, 0};
            XRectangle *rects = XFixesFetchRegionAndBounds(g_dpy, reg, &nr, &bounds);
            if (rects) XFree(rects);
            if (!g_x11_err && bounds.width > 0 && bounds.height > 0) {
                add_dirty_rect(w, bounds.x + (int)w->ext_left, bounds.y + (int)w->ext_top,
                               bounds.width, bounds.height);
            }
        }
        XFixesDestroyRegion(g_dpy, reg);
    } else {
        if (w->damage != None) { g_x11_err = 0; XDamageSubtract(g_dpy, w->damage, None, None); }
        if (w->client_damage != None) { g_x11_err = 0; XDamageSubtract(g_dpy, w->client_damage, None, None); }
    }

    /* Determine exact capture rect before clearing dirty flags */
    int rx = 0, ry = 0, rw = w->width, rh = w->height;
    if (!w->full_dirty && !g_has_or_popups && w->dirty_x1 > w->dirty_x0 && w->dirty_y1 > w->dirty_y0) {
        rx = w->dirty_x0;
        ry = w->dirty_y0;
        rw = w->dirty_x1 - w->dirty_x0;
        rh = w->dirty_y1 - w->dirty_y0;
        if (rx < 0) { rw += rx; rx = 0; }
        if (ry < 0) { rh += ry; ry = 0; }
        if (rx + rw > w->width) rw = w->width - rx;
        if (ry + rh > w->height) rh = w->height - ry;
    }
    w->dirty = false;
    w->full_dirty = false;
    w->dirty_x0 = INT_MAX; w->dirty_y0 = INT_MAX;
    w->dirty_x1 = 0; w->dirty_y1 = 0;

    if (rw <= 0 || rh <= 0) return;

    /* Fast path selection:
     *  - Large rect (>30% of window) with MIT-SHM: zero-socket XShmGetImage (3ms vs 27ms!),
     *    then ship ONLY the exact dirty rect (rx, ry, rw, rh) out of the SHM buffer.
     *  - Small dirty rect (<=30% of window, e.g. typing/hover/caret): direct sub-rect XGetImage (0.1-1ms!). */
    uint64_t rect_area = (uint64_t)rw * (uint64_t)rh;
    uint64_t full_area = (uint64_t)w->width * (uint64_t)w->height;
    XImage *img = NULL;
    bool using_shm = false;
    int img_off_x = 0, img_off_y = 0;

    if (g_has_shm && rect_area * 3 >= full_area && ensure_window_shm(w, w->width, w->height)) {
        g_x11_err = 0;
        if (XShmGetImage(g_dpy, w->pixmap, w->shm_img, 0, 0, AllPlanes) && !g_x11_err) {
            img = w->shm_img;
            using_shm = true;
            img_off_x = rx;
            img_off_y = ry;
        }
    }

    if (!img) {
        g_x11_err = 0;
        img = XGetImage(g_dpy, w->pixmap, rx, ry, (unsigned)rw, (unsigned)rh, AllPlanes, ZPixmap);
        if (!img || g_x11_err) {
            if (img) XDestroyImage(img);
            if (w->pixmap != None) { XFreePixmap(g_dpy, w->pixmap); w->pixmap = None; }
            mark_full_dirty(w);
            return;
        }
        img_off_x = 0;
        img_off_y = 0;
    }

    if (g_has_or_popups) {
        composite_popups_onto_image(w, img, using_shm ? 0 : rx, using_shm ? 0 : ry,
                                    using_shm ? w->width : rw, using_shm ? w->height : rh);
    }

    uint32_t fb_w = (uint32_t)w->width;
    uint32_t fb_h = (uint32_t)w->height;
    uint16_t u_rx = (uint16_t)rx, u_ry = (uint16_t)ry;
    uint16_t u_rw = (uint16_t)rw, u_rh = (uint16_t)rh;
    uint32_t pix_bytes = (uint32_t)rw * (uint32_t)rh * 4u;
    uint32_t total_len = 16u + pix_bytes;
    size_t pkt_len = 21u + (size_t)pix_bytes;

    /* Pack header + contiguous dirty pixels into single send buffer (1 syscall instead of 1200!) */
    if (pkt_len > g_send_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_send_buf, pkt_len);
        if (!nb) {
            if (!using_shm) XDestroyImage(img);
            return;
        }
        g_send_buf = nb;
        g_send_cap = pkt_len;
    }

    g_send_buf[0] = MSG_FRAME;
    memcpy(g_send_buf + 1,  &total_len, 4);
    memcpy(g_send_buf + 5,  &fb_w, 4);
    memcpy(g_send_buf + 9,  &fb_h, 4);
    memcpy(g_send_buf + 13, &u_rx, 2);
    memcpy(g_send_buf + 15, &u_ry, 2);
    memcpy(g_send_buf + 17, &u_rw, 2);
    memcpy(g_send_buf + 19, &u_rh, 2);

    uint8_t *dst_px = g_send_buf + 21;
    size_t row_bytes = (size_t)rw * 4u;
    if (img_off_x == 0 && (size_t)img->bytes_per_line == row_bytes) {
        memcpy(dst_px, (uint8_t *)img->data + (size_t)img_off_y * (size_t)img->bytes_per_line, pix_bytes);
    } else {
        const uint8_t *src_base = (const uint8_t *)img->data +
                                  (size_t)img_off_y * (size_t)img->bytes_per_line +
                                  (size_t)img_off_x * 4u;
        for (int y = 0; y < rh; y++) {
            memcpy(dst_px + (size_t)y * row_bytes,
                   src_base + (size_t)y * (size_t)img->bytes_per_line,
                   row_bytes);
        }
    }

    if (!using_shm) XDestroyImage(img);

    bool ok = write_all_fd(w->sock_fd, g_send_buf, pkt_len);
    w->last_send_ms = now_ms();

    if (!ok) { close(w->sock_fd); w->sock_fd = -1; }
}

static void raise_and_focus(TrackedWindow *w, bool focus, bool allow_unminimize) {
    if (allow_unminimize) {
        activate_in_openbox(w);
    } else if (w->minimized) {
        /* Never let trailing pointer/onClick events un-minimize a window during HarmonyOS minimize! */
        return;
    }
    if (g_raised_frame != w->frame_xid) {
        g_x11_err = 0;
        XRaiseWindow(g_dpy, w->frame_xid);
        g_raised_frame = w->frame_xid;
    }
    if (focus && g_focused_client != w->client_xid) {
        g_x11_err = 0;
        XSetInputFocus(g_dpy, w->client_xid, RevertToParent, CurrentTime);
        g_focused_client = w->client_xid;
    }
}

static void send_wm_delete(TrackedWindow *w) {
    bool supports_delete = false;
    Atom *protos = NULL;
    int count = 0;
    g_x11_err = 0;
    if (XGetWMProtocols(g_dpy, w->client_xid, &protos, &count) && protos) {
        for (int i = 0; i < count; i++) {
            if (protos[i] == g_atom_wm_delete_window) { supports_delete = true; break; }
        }
        XFree(protos);
    }
    if (supports_delete) {
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = w->client_xid;
        ev.xclient.message_type = g_atom_wm_protocols;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = (long)g_atom_wm_delete_window;
        ev.xclient.data.l[1] = CurrentTime;
        XSendEvent(g_dpy, w->client_xid, False, NoEventMask, &ev);
    } else {
        XKillClient(g_dpy, w->client_xid);
    }
    XFlush(g_dpy);
}

static void set_x11_clipboard(const char *text, size_t len) {
    if (!text || len == 0) return;
    int pipefd[2];
    if (pipe(pipefd) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[1]);
        dup2(pipefd[0], 0);
        close(pipefd[0]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
        execlp("xclip", "xclip", "-selection", "clipboard", "-i", NULL);
        _exit(127);
    }
    close(pipefd[0]);
    if (pid > 0) { ssize_t r = write(pipefd[1], text, len); (void)r; }
    close(pipefd[1]);
}

static void broadcast_x11_clipboard(void) {
    FILE *fp = popen("xclip -selection clipboard -o 2>/dev/null", "r");
    if (!fp) return;
    char buf[32768];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    pclose(fp);
    if (n == 0) return;
    for (int i = 0; i < g_win_count; i++) {
        if (g_wins[i].sock_fd >= 0 &&
            (g_focused_client == None || g_wins[i].client_xid == g_focused_client)) {
            send_msg(g_wins[i].sock_fd, MSG_CLIPBOARD, buf, (uint32_t)n);
            break;
        }
    }
}

static void cancel_x11_moveresize(TrackedWindow *w) {
    /* 1. Ask Openbox to cancel its active _NET_WM_MOVERESIZE grab cleanly (direction=11 CANCEL) */
    XEvent cev;
    memset(&cev, 0, sizeof(cev));
    cev.xclient.type = ClientMessage;
    cev.xclient.window = w->client_xid;
    cev.xclient.message_type = g_atom_net_wm_moveresize;
    cev.xclient.format = 32;
    cev.xclient.data.l[0] = 0;
    cev.xclient.data.l[1] = 0;
    cev.xclient.data.l[2] = 11; /* _NET_WM_MOVERESIZE_CANCEL */
    cev.xclient.data.l[3] = 1;  /* Button1 */
    cev.xclient.data.l[4] = 2;  /* pager/WM source */
    XSendEvent(g_dpy, g_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &cev);

    /* 2. Release virtual button 1 so Openbox & client drop any pointer grab */
    XTestFakeButtonEvent(g_dpy, 1, False, CurrentTime);
    w->last_buttons &= ~1u;

    /* 3. Park frame at safe interior origin (64,64 if it fits, else 0,0) */
    int rx = (w->width + 64 <= 3120) ? 64 : 0;
    int ry = (w->height + 64 <= 2080) ? 64 : 0;
    XMoveWindow(g_dpy, w->frame_xid, rx, ry);
    XFlush(g_dpy);
    w->x = rx;
    w->y = ry;
}

static void handle_client_msg(TrackedWindow *w, uint8_t type, const uint8_t *p, uint32_t len) {
    if (type == MSG_POINTER && len >= 6) {
        int16_t lx, ly;
        memcpy(&lx, p, 2);
        memcpy(&ly, p + 2, 2);
        uint8_t mask = p[4];
        uint8_t flags = p[5];
        g_hovered_frame = w->frame_xid;

        if (w->in_csd_move) {
            if ((flags & 1) || (mask & 1) == 0) {
                /* Fresh button event (press/release) or hover resumed after HarmonyOS drag -> end suppression */
                w->in_csd_move = false;
                w->last_buttons &= ~1u;
            } else if (now_ms() - w->csd_move_ms < 2500) {
                /* Drop in-flight drag packets so Openbox cannot re-enter move loop */
                return;
            } else {
                w->in_csd_move = false;
            }
        }

        if (flags & 1) {
            XWindowAttributes attr;
            g_x11_err = 0;
            if (XGetWindowAttributes(g_dpy, w->frame_xid, &attr) && !g_x11_err) {
                w->x = attr.x;
                w->y = attr.y;
            }
            raise_and_focus(w, true, false);
        } else {
            raise_and_focus(w, false, false);
        }

        XTestFakeMotionEvent(g_dpy, -1, w->x + lx, w->y + ly, CurrentTime);
        for (int b = 0; b < 3; b++) {
            bool was = (w->last_buttons & (1u << b)) != 0;
            bool now = (mask & (1u << b)) != 0;
            if (was != now)
                XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), now ? True : False, CurrentTime);
        }
        for (int b = 3; b < 7; b++) {
            if (mask & (1u << b)) {
                XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), True, CurrentTime);
                XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), False, CurrentTime);
            }
        }
        w->last_buttons = mask & 0x07;
        XFlush(g_dpy);
        /* Do NOT call XFixesGetCursorImage or force w->dirty=true on every mouse motion!
         * XFixesCursorNotify already pushes cursor changes, and XDamage pushes visual changes. */
    } else if (type == MSG_KEY && len >= 5) {
        uint32_t keysym;
        memcpy(&keysym, p, 4);
        uint8_t down = p[4];
        raise_and_focus(w, true, false);
        KeyCode kc = XKeysymToKeycode(g_dpy, (KeySym)keysym);
        if (kc != 0) {
            XTestFakeKeyEvent(g_dpy, kc, down ? True : False, CurrentTime);
            XFlush(g_dpy);
        }
    } else if (type == MSG_RESIZE && len >= 8) {
        uint32_t rw, rh;
        memcpy(&rw, p, 4);
        memcpy(&rh, p + 4, 4);
        int cw = (int)rw - (int)w->ext_left - (int)w->ext_right;
        int ch = (int)rh - (int)w->ext_top - (int)w->ext_bottom;
        if (cw < 64) cw = 64;
        if (ch < 64) ch = 64;
        if (cw > 3840) cw = 3840;
        if (ch > 2400) ch = 2400;
        if (abs((int)rw - w->width) > 1 || abs((int)rh - w->height) > 1) {
            /* Keep window within virtual root bounds when resizing large */
            if (w->x + (int)rw > 3120 || w->y + (int)rh > 2080) {
                XMoveWindow(g_dpy, w->frame_xid, 0, 0);
                w->x = 0; w->y = 0;
            }
            g_x11_err = 0;
            XResizeWindow(g_dpy, w->client_xid, (unsigned)cw, (unsigned)ch);
            XFlush(g_dpy);
            mark_full_dirty(w);
        }
    } else if (type == MSG_FOCUS) {
        /* Only un-minimize on explicit HarmonyOS restore, NOT trailing onClick right after Minimize! */
        bool allow_unmin = (now_ms() - w->last_min_ms >= 600);
        raise_and_focus(w, true, allow_unmin);
        XFlush(g_dpy);
        send_current_cursor(w, true);
    } else if (type == MSG_WINDOW_STATE && len >= 1) {
        uint8_t st = p[0];
        if (st == 1 || st == 4) { /* ACTIVE or SHOWN (HarmonyOS Dock restore / foreground) */
            bool allow_unmin = (now_ms() - w->last_min_ms >= 500);
            raise_and_focus(w, true, allow_unmin);
            XFlush(g_dpy);
            send_current_cursor(w, true);
            if (!w->minimized) mark_full_dirty(w);
        } else if (st == 2) { /* INACTIVE */
            if (g_focused_client == w->client_xid) {
                g_x11_err = 0;
                XSetInputFocus(g_dpy, g_root, RevertToPointerRoot, CurrentTime);
                g_focused_client = None;
                XFlush(g_dpy);
                mark_full_dirty(w);
            }
        } else if (st == 5) { /* MAXIMIZED on HarmonyOS */
            w->maximized = true;
        } else if (st == 6) { /* RESTORED on HarmonyOS */
            w->maximized = false;
        }
    } else if (type == MSG_POPUP_POINTER && len >= 10) {
        uint32_t pxid = 0;
        int16_t lx = 0, ly = 0;
        memcpy(&pxid, p, 4);
        memcpy(&lx, p + 4, 2);
        memcpy(&ly, p + 6, 2);
        uint8_t mask = p[8];
        TrackedPopup *pop = find_popup((Window)pxid);
        if (pop) {
            XTestFakeMotionEvent(g_dpy, -1, pop->x + lx, pop->y + ly, CurrentTime);
            for (int b = 0; b < 3; b++) {
                bool was = (pop->last_buttons & (1u << b)) != 0;
                bool now = (mask & (1u << b)) != 0;
                if (was != now)
                    XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), now ? True : False, CurrentTime);
            }
            for (int b = 3; b < 7; b++) {
                if (mask & (1u << b)) {
                    XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), True, CurrentTime);
                    XTestFakeButtonEvent(g_dpy, (unsigned)(b + 1), False, CurrentTime);
                }
            }
            pop->last_buttons = mask & 0x07;
            w->last_buttons = mask & 0x07;
            XFlush(g_dpy);
        }
    } else if (type == MSG_DBLCLICK_TITLE) {
        w->maximized = !w->maximized;
        send_wm_action(w, w->maximized ? WM_ACTION_MAXIMIZE : WM_ACTION_RECOVER);
    } else if (type == MSG_CLOSE_REQ) {
        fprintf(stderr, "[wm-bridge] Close requested by HarmonyOS for frame=0x%lx\n",
                (unsigned long)w->frame_xid);
        send_wm_delete(w);
    } else if (type == MSG_SET_CLIPBOARD && len > 0) {
        set_x11_clipboard((const char *)p, len);
    }
}

static void drain_client_socket(TrackedWindow *w) {
    while (w->sock_fd >= 0) {
        if (w->rx_len >= sizeof(w->rx_buf)) { close(w->sock_fd); w->sock_fd = -1; return; }
        ssize_t n = recv(w->sock_fd, w->rx_buf + w->rx_len, sizeof(w->rx_buf) - w->rx_len, 0);
        if (n > 0) w->rx_len += (size_t)n;
        else if (n == 0) { close(w->sock_fd); w->sock_fd = -1; return; }
        else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(w->sock_fd); w->sock_fd = -1; return;
        }
    }

    size_t consumed = 0;
    while (w->rx_len - consumed >= 5) {
        uint8_t mtype = w->rx_buf[consumed];
        uint32_t mlen = 0;
        memcpy(&mlen, w->rx_buf + consumed + 1, 4);
        if (mlen > sizeof(w->rx_buf) - 5) { close(w->sock_fd); w->sock_fd = -1; return; }
        if (w->rx_len - consumed < 5 + mlen) break;
        /* Coalesce queued pure-motion MSG_POINTER events so input never lags behind frames */
        if (mtype == MSG_POINTER && mlen == 6) {
            uint8_t mask = w->rx_buf[consumed + 5 + 4];
            uint8_t flags = w->rx_buf[consumed + 5 + 5];
            size_t next_off = consumed + 11;
            if (flags == 0 && (mask & 0x78) == 0 && w->rx_len - next_off >= 11 &&
                w->rx_buf[next_off] == MSG_POINTER) {
                uint32_t nlen = 0;
                memcpy(&nlen, w->rx_buf + next_off + 1, 4);
                if (nlen == 6 && w->rx_buf[next_off + 5 + 5] == 0 &&
                    w->rx_buf[next_off + 5 + 4] == mask) {
                    consumed += 11;
                    continue;
                }
            }
        }
        handle_client_msg(w, mtype, w->rx_buf + consumed + 5, mlen);
        consumed += 5 + mlen;
    }
    if (consumed > 0) {
        memmove(w->rx_buf, w->rx_buf + consumed, w->rx_len - consumed);
        w->rx_len -= consumed;
    }
}

static void process_pending_conn(int idx) {
    PendingConn *pc = &g_pending[idx];
    ssize_t n = recv(pc->fd, pc->buf + pc->len, 12 - pc->len, 0);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        close(pc->fd);
        g_pending[idx] = g_pending[--g_pending_count];
        return;
    }
    pc->len += (size_t)n;
    if (pc->len < 12) return;

    int fd = pc->fd;
    uint8_t hdr[12];
    memcpy(hdr, pc->buf, 12);
    g_pending[idx] = g_pending[--g_pending_count];

    if (memcmp(hdr, "AOWM", 4) != 0) { close(fd); return; }
    uint32_t ver = 0, xid = 0;
    memcpy(&ver, hdr + 4, 4);
    memcpy(&xid, hdr + 8, 4);
    if (ver != 1) { close(fd); return; }

    TrackedWindow *w = find_by_frame((Window)xid);
    if (!w) w = find_by_client((Window)xid);
    if (!w) {
        send_msg(fd, MSG_CLOSE, NULL, 0);
        close(fd);
        return;
    }
    if (w->sock_fd >= 0) close(w->sock_fd);
    w->sock_fd = fd;
    w->rx_len = 0;
    w->meta_dirty = true;
    w->icon_dirty = true;
    mark_full_dirty(w);
    w->last_cursor_serial = 0;
    fprintf(stderr, "[wm-bridge] HAP attached to frame=0x%lx (\"%s\")\n",
            (unsigned long)w->frame_xid, w->title);
    send_meta(w);
    send_window_icon(w);
    send_current_cursor(w, true);
    capture_and_send_frame(w);
}

static void process_x11_events(void) {
    while (XPending(g_dpy) > 0) {
        XEvent ev;
        XNextEvent(g_dpy, &ev);

        if (ev.type == PropertyNotify) {
            if (ev.xproperty.window == g_root && ev.xproperty.atom == g_atom_net_client_list) {
                sync_client_list();
            } else {
                TrackedWindow *w = find_by_client(ev.xproperty.window);
                if (w) {
                    if (ev.xproperty.atom == g_atom_net_wm_name || ev.xproperty.atom == XA_WM_NAME) {
                        char nt[256];
                        fetch_window_title(w->client_xid, nt, sizeof(nt));
                        if (strcmp(nt, w->title) != 0) {
                            snprintf(w->title, sizeof(w->title), "%s", nt);
                            w->meta_dirty = true;
                            if (w->sock_fd >= 0) send_meta(w);
                        }
                    } else if (ev.xproperty.atom == g_atom_net_frame_extents) {
                        fetch_frame_extents(w);
                        w->meta_dirty = true;
                    } else if (ev.xproperty.atom == g_atom_net_wm_icon) {
                        w->icon_dirty = true;
                        if (w->sock_fd >= 0) send_window_icon(w);
                    } else if (ev.xproperty.atom == g_atom_net_wm_state) {
                        check_wm_state_changes(w);
                    }
                }
            }
        } else if (ev.type == ConfigureNotify) {
            TrackedPopup *pop = find_popup(ev.xconfigure.window);
            if (pop) {
                track_or_update_popup(ev.xconfigure.window);
                continue;
            }
            TrackedWindow *w = find_by_frame(ev.xconfigure.window);
            if (w) {
                bool moved = (ev.xconfigure.x != w->x || ev.xconfigure.y != w->y);
                if (w->in_csd_move) {
                    /* Keep frame quietly parked while HarmonyOS owns the drag; never re-trigger START_MOVE */
                    if (moved) {
                        int rx = (w->width + 64 <= 3120) ? 64 : 0;
                        int ry = (w->height + 64 <= 2080) ? 64 : 0;
                        if (ev.xconfigure.x != rx || ev.xconfigure.y != ry) {
                            XMoveWindow(g_dpy, w->frame_xid, rx, ry);
                            XFlush(g_dpy);
                        }
                        w->x = rx;
                        w->y = ry;
                    }
                } else if (moved && w->ext_top == 0 && (w->last_buttons & 1) &&
                           (now_ms() - w->last_max_ms >= 300)) {
                    /* CSD window (Chrome/Electron/Firefox/GTK) initiated _NET_WM_MOVERESIZE:
                     * cancel Openbox's virtual move cleanly and hand off ONCE to HarmonyOS startMoving()! */
                    cancel_x11_moveresize(w);
                    w->in_csd_move = true;
                    w->csd_move_ms = now_ms();
                    fprintf(stderr, "[wm-bridge] Forwarding CSD START_MOVE for frame=0x%lx\n",
                            (unsigned long)w->frame_xid);
                    send_wm_action(w, WM_ACTION_START_MOVE);
                    continue;
                } else {
                    w->x = ev.xconfigure.x;
                    w->y = ev.xconfigure.y;
                    if (w->x < 0 || w->y < 0) {
                        int rx = (w->width + 64 <= 3120) ? 64 : 0;
                        int ry = (w->height + 64 <= 2080) ? 64 : 0;
                        XMoveWindow(g_dpy, w->frame_xid, rx, ry);
                        XFlush(g_dpy);
                        w->x = rx;
                        w->y = ry;
                    }
                }
                if (ev.xconfigure.width != w->width || ev.xconfigure.height != w->height) {
                    w->width = ev.xconfigure.width;
                    w->height = ev.xconfigure.height;
                    fetch_frame_extents(w);
                    /* Suppress brief Openbox virtual-maximize 3120x2080 flash while HarmonyOS animates */
                    if (now_ms() - w->last_max_ms >= 180) {
                        w->meta_dirty = true;
                        mark_full_dirty(w);
                    }
                }
            }
        } else if (ev.type == UnmapNotify) {
            TrackedPopup *pop = find_popup(ev.xunmap.window);
            if (pop) {
                remove_popup_at((int)(pop - g_popups), true);
                continue;
            }
            /* Distinguish minimize (_NET_WM_STATE_HIDDEN) from real window close! */
            for (int i = g_win_count - 1; i >= 0; i--) {
                if (g_wins[i].frame_xid == ev.xunmap.window ||
                    g_wins[i].client_xid == ev.xunmap.window) {
                    if (g_wins[i].pixmap != None) {
                        g_x11_err = 0;
                        XFreePixmap(g_dpy, g_wins[i].pixmap);
                        g_wins[i].pixmap = None;
                    }
                    check_wm_state_changes(&g_wins[i]);
                    if (!g_wins[i].minimized) {
                        sync_client_list();
                    }
                    break;
                }
            }
        } else if (ev.type == DestroyNotify) {
            TrackedPopup *pop = find_popup(ev.xdestroywindow.window);
            if (pop) {
                remove_popup_at((int)(pop - g_popups), true);
                continue;
            }
            for (int i = g_win_count - 1; i >= 0; i--) {
                if (g_wins[i].frame_xid == ev.xdestroywindow.window ||
                    g_wins[i].client_xid == ev.xdestroywindow.window) {
                    remove_window_at(i, true);
                    break;
                }
            }
        } else if (ev.type == MapNotify) {
            if (ev.xmap.override_redirect) {
                track_or_update_popup(ev.xmap.window);
            } else {
                TrackedWindow *w = find_by_frame(ev.xmap.window);
                if (!w) w = find_by_client(ev.xmap.window);
                if (w) {
                    w->minimized = false;
                    w->restore_pending = false;
                    if (w->pixmap != None) {
                        g_x11_err = 0;
                        XFreePixmap(g_dpy, w->pixmap);
                        w->pixmap = None;
                    }
                    mark_full_dirty(w);
                }
            }
        } else if (ev.type == g_damage_ev + XDamageNotify) {
            XDamageNotifyEvent *dev = (XDamageNotifyEvent *)&ev;
            TrackedPopup *pop = find_popup(dev->drawable);
            if (pop) {
                if (pop->is_subwindow) {
                    pop->dirty = true;
                } else {
                    TrackedWindow *ow = find_by_frame(pop->owner_frame);
                    if (ow) {
                        add_dirty_rect(ow, (pop->x - ow->x) + dev->area.x,
                                       (pop->y - ow->y) + dev->area.y,
                                       dev->area.width, dev->area.height);
                    }
                }
                continue;
            }
            TrackedWindow *w = find_by_frame(dev->drawable);
            bool is_client = false;
            if (!w) {
                w = find_by_client(dev->drawable);
                is_client = (w != NULL);
            }
            if (w) {
                int dx = dev->area.x + (is_client ? (int)w->ext_left : 0);
                int dy = dev->area.y + (is_client ? (int)w->ext_top : 0);
                add_dirty_rect(w, dx, dy, dev->area.width, dev->area.height);
            }
        } else if (ev.type == g_fixes_ev + XFixesSelectionNotify) {
            XFixesSelectionNotifyEvent *sev = (XFixesSelectionNotifyEvent *)&ev;
            if (sev->selection == g_atom_clipboard) broadcast_x11_clipboard();
        } else if (ev.type == g_fixes_ev + XFixesCursorNotify) {
            TrackedWindow *target = find_by_frame(g_hovered_frame);
            if (!target && g_focused_client != None) target = find_by_client(g_focused_client);
            if (target) send_current_cursor(target, false);
        }
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) disp = ":1";

    for (int tries = 0; tries < 50; tries++) {
        g_dpy = XOpenDisplay(disp);
        if (g_dpy) break;
        usleep(100000);
    }
    if (!g_dpy) {
        fprintf(stderr, "[wm-bridge] ERROR: cannot open X11 display %s\n", disp);
        return 1;
    }

    XSetErrorHandler(x11_error_handler);
    g_root = DefaultRootWindow(g_dpy);

    int comp_ev, comp_err, dmg_err, fix_err;
    if (!XCompositeQueryExtension(g_dpy, &comp_ev, &comp_err) ||
        !XDamageQueryExtension(g_dpy, &g_damage_ev, &dmg_err)) {
        fprintf(stderr, "[wm-bridge] ERROR: XComposite or XDamage missing\n");
        return 1;
    }
    XFixesQueryExtension(g_dpy, &g_fixes_ev, &fix_err);
    g_has_shm = (XShmQueryExtension(g_dpy) == True);
    fprintf(stderr, "[wm-bridge] MIT-SHM fast capture: %s\n", g_has_shm ? "ENABLED" : "disabled");

    g_atom_net_client_list = XInternAtom(g_dpy, "_NET_CLIENT_LIST", False);
    g_atom_net_frame_extents = XInternAtom(g_dpy, "_NET_FRAME_EXTENTS", False);
    g_atom_net_wm_name = XInternAtom(g_dpy, "_NET_WM_NAME", False);
    g_atom_net_wm_icon = XInternAtom(g_dpy, "_NET_WM_ICON", False);
    g_atom_net_wm_state = XInternAtom(g_dpy, "_NET_WM_STATE", False);
    g_atom_net_wm_state_hidden = XInternAtom(g_dpy, "_NET_WM_STATE_HIDDEN", False);
    g_atom_net_wm_state_max_h = XInternAtom(g_dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    g_atom_net_wm_state_max_v = XInternAtom(g_dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    g_atom_net_active_window = XInternAtom(g_dpy, "_NET_ACTIVE_WINDOW", False);
    g_atom_net_wm_moveresize = XInternAtom(g_dpy, "_NET_WM_MOVERESIZE", False);
    g_atom_utf8_string = XInternAtom(g_dpy, "UTF8_STRING", False);
    g_atom_wm_protocols = XInternAtom(g_dpy, "WM_PROTOCOLS", False);
    g_atom_wm_delete_window = XInternAtom(g_dpy, "WM_DELETE_WINDOW", False);
    g_atom_net_wm_window_type = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE", False);
    g_atom_net_wm_window_type_desktop = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    g_atom_net_wm_window_type_dock = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    g_atom_net_wm_window_type_splash = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False);
    g_atom_clipboard = XInternAtom(g_dpy, "CLIPBOARD", False);

    XSelectInput(g_dpy, g_root, PropertyChangeMask | SubstructureNotifyMask);
    XFixesSelectSelectionInput(g_dpy, g_root, g_atom_clipboard, XFixesSetSelectionOwnerNotifyMask);
    XFixesSelectCursorInput(g_dpy, g_root, XFixesDisplayCursorNotifyMask);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("[wm-bridge] socket"); return 1; }
    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    set_nonblock(listen_fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(BRIDGE_PORT);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 32) != 0) {
        perror("[wm-bridge] bind/listen");
        close(listen_fd);
        return 1;
    }

    fprintf(stderr, "[wm-bridge] Seamless X11 window bridge listening on 127.0.0.1:%d (DISPLAY=%s)\n",
            BRIDGE_PORT, disp);
    sync_client_list();

    int x11_fd = ConnectionNumber(g_dpy);

    while (g_running) {
        process_x11_events();

        uint64_t t = now_ms();
        for (int i = 0; i < g_win_count; i++) {
            TrackedWindow *w = &g_wins[i];
            if (w->sock_fd >= 0 && w->dirty && !w->minimized) {
                if (t - w->last_send_ms >= FRAME_INTERVAL_MS) {
                    capture_and_send_frame(w);
                }
            }
        }
        for (int i = g_popup_count - 1; i >= 0; i--) {
            TrackedPopup *pop = &g_popups[i];
            if (pop->is_subwindow && pop->dirty && (t - pop->last_send_ms >= FRAME_INTERVAL_MS)) {
                capture_and_send_popup(pop);
            }
        }
        XFlush(g_dpy);

        /*
         * CRITICAL: Synchronous XGetImage() calls inside capture_and_send_frame()
         * drain incoming XDamageNotify events from x11_fd into Xlib's in-memory
         * queue (QLength > 0). Process them BEFORE poll() so we never sleep 250ms
         * when continuous 3D/video animation (e.g. glxgears) is running!
         */
        process_x11_events();

        t = now_ms();
        int timeout_ms = 250;
        for (int i = 0; i < g_win_count; i++) {
            TrackedWindow *w = &g_wins[i];
            if (w->sock_fd >= 0 && w->dirty && !w->minimized) {
                if (t - w->last_send_ms >= FRAME_INTERVAL_MS) {
                    timeout_ms = 0;
                    break;
                } else {
                    int rem = (int)(FRAME_INTERVAL_MS - (t - w->last_send_ms));
                    if (rem < timeout_ms) timeout_ms = rem;
                }
            }
        }
        for (int i = 0; i < g_popup_count && timeout_ms > 0; i++) {
            TrackedPopup *pop = &g_popups[i];
            if (pop->is_subwindow && pop->dirty) {
                if (t - pop->last_send_ms >= FRAME_INTERVAL_MS) {
                    timeout_ms = 0;
                    break;
                } else {
                    int rem = (int)(FRAME_INTERVAL_MS - (t - pop->last_send_ms));
                    if (rem < timeout_ms) timeout_ms = rem;
                }
            }
        }
        if (QLength(g_dpy) > 0) timeout_ms = 0;

        struct pollfd pfds[2 + MAX_WINDOWS + MAX_PENDING_CONNS];
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = x11_fd, .events = POLLIN };
        pfds[nfds++] = (struct pollfd){ .fd = listen_fd, .events = POLLIN };

        int win_pfd_idx[MAX_WINDOWS];
        for (int i = 0; i < g_win_count; i++) {
            if (g_wins[i].sock_fd >= 0) {
                win_pfd_idx[i] = nfds;
                pfds[nfds++] = (struct pollfd){ .fd = g_wins[i].sock_fd, .events = POLLIN };
            } else {
                win_pfd_idx[i] = -1;
            }
        }
        int pend_pfd_base = nfds;
        for (int i = 0; i < g_pending_count; i++) {
            pfds[nfds++] = (struct pollfd){ .fd = g_pending[i].fd, .events = POLLIN };
        }

        int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (pr < 0) { if (errno == EINTR) continue; break; }

        if (pfds[1].revents & POLLIN) {
            while (g_pending_count < MAX_PENDING_CONNS) {
                int cfd = accept(listen_fd, NULL, NULL);
                if (cfd < 0) break;
                set_nonblock(cfd);
                PendingConn *pc = &g_pending[g_pending_count++];
                memset(pc, 0, sizeof(*pc));
                pc->fd = cfd;
                pc->created_ms = now_ms();
            }
        }

        for (int i = g_pending_count - 1; i >= 0; i--) {
            if (pfds[pend_pfd_base + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                process_pending_conn(i);
            } else if (now_ms() - g_pending[i].created_ms > 5000) {
                close(g_pending[i].fd);
                g_pending[i] = g_pending[--g_pending_count];
            }
        }

        for (int i = 0; i < g_win_count; i++) {
            int pi = win_pfd_idx[i];
            if (pi >= 0 && (pfds[pi].revents & (POLLIN | POLLHUP | POLLERR))) {
                drain_client_socket(&g_wins[i]);
            }
        }
    }

    for (int i = g_win_count - 1; i >= 0; i--) remove_window_at(i, true);
    close(listen_fd);
    XCloseDisplay(g_dpy);
    return 0;
}
