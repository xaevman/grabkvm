// grabkvm-client: receives evdev events from grabkvm-server and replays them on
// macOS with CGEventPost, and keeps the clipboard in sync.
// Needs the Accessibility permission (System Settings > Privacy & Security).
#include "clipboard_macos.h"
#include "evdev_codes.h"
#include "proto.h"
#include "service.h"

#include <ApplicationServices/ApplicationServices.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <monocypher.h>

#define VK_CAPSLOCK 0x39

// Modifier keys: device-independent flag plus the left/right device bit
// (NX_DEVICE*KEYMASK) that real hardware events carry.
typedef struct {
    uint8_t Vk;
    CGEventFlags Flag;
    CGEventFlags Dev;
} Modifier;

// Relative motion and wheel movement of one SYN frame, summed so they become
// one CGEvent each.
typedef struct {
    int Dx, Dy;
    int Wheel, WheelHi, HasWheelHi;
    int HWheel, HWheelHi, HasHWheelHi;
} RelFrame;

// Linux evdev code -> macOS virtual key code, stored +1 so 0 means unmapped.
#define K(ev, vk) [ev] = (vk) + 1
static const uint8_t KEYMAP[256] = {
    K(KEY_A, 0x00),          K(KEY_S, 0x01),          K(KEY_D, 0x02),
    K(KEY_F, 0x03),          K(KEY_H, 0x04),          K(KEY_G, 0x05),
    K(KEY_Z, 0x06),          K(KEY_X, 0x07),          K(KEY_C, 0x08),
    K(KEY_V, 0x09),          K(KEY_102ND, 0x0A),      K(KEY_B, 0x0B),
    K(KEY_Q, 0x0C),          K(KEY_W, 0x0D),          K(KEY_E, 0x0E),
    K(KEY_R, 0x0F),          K(KEY_Y, 0x10),          K(KEY_T, 0x11),
    K(KEY_1, 0x12),          K(KEY_2, 0x13),          K(KEY_3, 0x14),
    K(KEY_4, 0x15),          K(KEY_6, 0x16),          K(KEY_5, 0x17),
    K(KEY_EQUAL, 0x18),      K(KEY_9, 0x19),          K(KEY_7, 0x1A),
    K(KEY_MINUS, 0x1B),      K(KEY_8, 0x1C),          K(KEY_0, 0x1D),
    K(KEY_RIGHTBRACE, 0x1E), K(KEY_O, 0x1F),          K(KEY_U, 0x20),
    K(KEY_LEFTBRACE, 0x21),  K(KEY_I, 0x22),          K(KEY_P, 0x23),
    K(KEY_ENTER, 0x24),      K(KEY_L, 0x25),          K(KEY_J, 0x26),
    K(KEY_APOSTROPHE, 0x27), K(KEY_K, 0x28),          K(KEY_SEMICOLON, 0x29),
    K(KEY_BACKSLASH, 0x2A),  K(KEY_COMMA, 0x2B),      K(KEY_SLASH, 0x2C),
    K(KEY_N, 0x2D),          K(KEY_M, 0x2E),          K(KEY_DOT, 0x2F),
    K(KEY_TAB, 0x30),        K(KEY_SPACE, 0x31),      K(KEY_GRAVE, 0x32),
    K(KEY_BACKSPACE, 0x33),  K(KEY_ESC, 0x35),        K(KEY_RIGHTMETA, 0x36),
    K(KEY_LEFTMETA, 0x37),   K(KEY_LEFTSHIFT, 0x38),  K(KEY_CAPSLOCK, 0x39),
    K(KEY_LEFTALT, 0x3A),    K(KEY_LEFTCTRL, 0x3B),   K(KEY_RIGHTSHIFT, 0x3C),
    K(KEY_RIGHTALT, 0x3D),   K(KEY_RIGHTCTRL, 0x3E),  K(KEY_F17, 0x40),
    K(KEY_KPDOT, 0x41),      K(KEY_KPASTERISK, 0x43), K(KEY_KPPLUS, 0x45),
    K(KEY_NUMLOCK, 0x47),    K(KEY_KPSLASH, 0x4B),    K(KEY_KPENTER, 0x4C),
    K(KEY_KPMINUS, 0x4E),    K(KEY_F18, 0x4F),        K(KEY_F19, 0x50),
    K(KEY_KPEQUAL, 0x51),    K(KEY_KP0, 0x52),        K(KEY_KP1, 0x53),
    K(KEY_KP2, 0x54),        K(KEY_KP3, 0x55),        K(KEY_KP4, 0x56),
    K(KEY_KP5, 0x57),        K(KEY_KP6, 0x58),        K(KEY_KP7, 0x59),
    K(KEY_F20, 0x5A),        K(KEY_KP8, 0x5B),        K(KEY_KP9, 0x5C),
    K(KEY_YEN, 0x5D),        K(KEY_RO, 0x5E),         K(KEY_KPCOMMA, 0x5F),
    K(KEY_F5, 0x60),         K(KEY_F6, 0x61),         K(KEY_F7, 0x62),
    K(KEY_F3, 0x63),         K(KEY_F8, 0x64),         K(KEY_F9, 0x65),
    K(KEY_F11, 0x67),        K(KEY_F13, 0x69),        K(KEY_SYSRQ, 0x69),
    K(KEY_F16, 0x6A),        K(KEY_F14, 0x6B),        K(KEY_SCROLLLOCK, 0x6B),
    K(KEY_F10, 0x6D),        K(KEY_COMPOSE, 0x6E),    K(KEY_F12, 0x6F),
    K(KEY_F15, 0x71),        K(KEY_PAUSE, 0x71),      K(KEY_INSERT, 0x72),
    K(KEY_HELP, 0x72),       K(KEY_HOME, 0x73),       K(KEY_PAGEUP, 0x74),
    K(KEY_DELETE, 0x75),     K(KEY_F4, 0x76),         K(KEY_END, 0x77),
    K(KEY_F2, 0x78),         K(KEY_PAGEDOWN, 0x79),   K(KEY_F1, 0x7A),
    K(KEY_LEFT, 0x7B),       K(KEY_RIGHT, 0x7C),      K(KEY_DOWN, 0x7D),
    K(KEY_UP, 0x7E),
};
#undef K

static const Modifier MODS[] = {
    {0x37, kCGEventFlagMaskCommand, 0x0008},
    {0x36, kCGEventFlagMaskCommand, 0x0010},
    {0x38, kCGEventFlagMaskShift, 0x0002},
    {0x3C, kCGEventFlagMaskShift, 0x0004},
    {0x3A, kCGEventFlagMaskAlternate, 0x0020},
    {0x3D, kCGEventFlagMaskAlternate, 0x0040},
    {0x3B, kCGEventFlagMaskControl, 0x0001},
    {0x3E, kCGEventFlagMaskControl, 0x2000},
};

static double s_acc_h;
static double s_acc_v;
static double s_acc_x;
static double s_acc_y;
static int s_active;  // between ENTER and LEAVE
static int s_buttons; // bit per button index 0..4
static int s_caps_on;
static int s_click_button = -1;
static CGPoint s_click_pos;
static double s_click_time;
static int s_clicks[5];
static long s_clip_cc;
static uint8_t s_clip_last[32];
static Conn s_conn = {.Fd = -1};
static CGPoint s_cur;
static uint8_t s_keys_down[128];
static double s_last_motion;
static double s_opt_scroll_px = 40.0; // pixels per wheel notch
static int s_opt_skip_secret;         // don't send clipboard entries marked as passwords
static double s_opt_speed = 1.0;
static int s_opt_swap;        // swap Ctrl and Cmd
static double s_screen_width; // width of the display the cursor is on, in points
static double s_server_frac;  // server cursor travel per count, in screen widths (0 = unknown)
static CGEventSourceRef s_src;
static int s_verbose;

static void addRelative (RelFrame *f, int code, int value);
static void clipPoll (void);
static void clipReceived (const uint8_t *text, size_t len);
static CGEventFlags currentFlags (void);
static int displayBounds (CGPoint p, CGRect *out);
static void flushRelative (RelFrame *f);
static void handleButton (int code, int down);
static void handleEnter (const uint8_t *body, size_t len);
static void handleInput (const uint8_t *body, size_t len);
static void handleKey (int code, int value);
static void handleLeave (void);
static void handleMessage (uint8_t type, const uint8_t *body, size_t len);
static void handleMotion (int dx, int dy);
static void handleScroll (int v120, int h120);
static CGEventFlags keyExtraFlags (int vk);
static int modIndex (int vk);
static double motionScale (void);
static void post (CGEventRef e);
static void postKey (int vk, int down, int repeat);
static int readServer (void);
static void releaseAll (void);
static void session (void);
static int swapCode (int code);
static CGPoint systemCursor (void);
static void usage (void);

// ---------------------------------------------------------------- clipboard

static void clipPoll (void) {
    long cc = ClipChangeCount();
    if (cc == s_clip_cc) {
        return;
    }
    s_clip_cc = cc;

    static char text[CLIP_MAX];
    long n = ClipGetText(text, sizeof text, s_opt_skip_secret);
    if (n == -2) {
        LogMsg("clipboard too large to sync");
    }
    if (n == -3 && s_verbose) {
        LogMsg("clipboard: not sending an entry marked as a password (-S)");
    }
    if (n <= 0) {
        return;
    }

    size_t len = (size_t)n;
    uint8_t h[32];
    crypto_blake2b(h, 32, (const uint8_t *)text, len);
    if (memcmp(h, s_clip_last, 32) != 0) {
        memcpy(s_clip_last, h, 32);
        if (s_verbose) {
            LogMsg("clipboard -> server (%zu bytes)", len);
        }
        ConnSend(&s_conn, MSG_CLIPBOARD, text, len);
    }

    crypto_wipe(text, len);
}

static void clipReceived (const uint8_t *text, size_t len) {
    if (s_verbose) {
        LogMsg("clipboard <- server (%zu bytes)", len);
    }

    crypto_blake2b(s_clip_last, 32, text, len);
    ClipSetText((const char *)text, len);
    s_clip_cc = ClipChangeCount();
}

// ---------------------------------------------------------------- connection

static void handleEnter (const uint8_t *body, size_t len) {
    s_active = 1;
    s_cur = systemCursor();

    CGRect b;
    if (!displayBounds(s_cur, &b)) {
        b = CGDisplayBounds(CGMainDisplayID());
    }
    s_screen_width = CGRectGetWidth(b);

    s_server_frac = 0;
    if (len >= 4) {
        uint32_t frac = body[0] | body[1] << 8 | body[2] << 16 | (uint32_t)body[3] << 24;
        s_server_frac = frac / 1e9;
    }
    s_last_motion = NowSec();

    if (s_server_frac > 0) {
        LogMsg("input -> mac (%.2f points per mouse count)", motionScale());
    } else {
        LogMsg("input -> mac");
    }
}

static void handleLeave (void) {
    if (s_active) {
        LogMsg("input -> server (hotkey)");
    }
    releaseAll();
    s_active = 0;
}

static void handleMessage (uint8_t type, const uint8_t *body, size_t len) {
    switch (type) {
        case MSG_ENTER:
            handleEnter(body, len);
            break;
        case MSG_LEAVE:
            handleLeave();
            break;
        case MSG_INPUT:
            if (s_active) {
                handleInput(body, len);
            }
            break;
        case MSG_CLIPBOARD:
            clipReceived(body, len);
            break;
    }
}

// Handle everything the server has sent so far. Returns -1 once the connection
// is unusable.
static int readServer (void) {
    if (ConnFill(&s_conn) < 0) {
        LogMsg("server closed the connection");
        return -1;
    }

    uint8_t type;
    const uint8_t *body;
    size_t len;
    int r;
    while ((r = ConnNext(&s_conn, &type, &body, &len)) == 1) {
        handleMessage(type, body, len);
    }

    if (r < 0) {
        LogMsg("bad frame from server");
        return -1;
    }
    return 0;
}

// Returns when the connection drops.
static void session (void) {
    s_clip_cc = ClipChangeCount(); // only sync changes made from now on

    for (;;) {
        struct pollfd p = {.fd = s_conn.Fd, .events = POLLIN};
        poll(&p, 1, 250);
        if ((p.revents & (POLLIN | POLLHUP | POLLERR)) && readServer() < 0) {
            return;
        }

        clipPoll();
        if (ConnKeepalive(&s_conn) < 0) {
            return;
        }
    }
}

// ---------------------------------------------------------------- input

static void addRelative (RelFrame *f, int code, int value) {
    switch (code) {
        case REL_X:
            f->Dx += value;
            break;
        case REL_Y:
            f->Dy += value;
            break;
        case REL_WHEEL:
            f->Wheel += value;
            break;
        case REL_HWHEEL:
            f->HWheel += value;
            break;
        case REL_WHEEL_HI_RES:
            f->WheelHi += value;
            f->HasWheelHi = 1;
            break;
        case REL_HWHEEL_HI_RES:
            f->HWheelHi += value;
            f->HasHWheelHi = 1;
            break;
    }
}

// End of a SYN frame: post its motion and scrolling, then start a new frame.
// High-resolution wheel values (120 per notch) win when the device sends them.
static void flushRelative (RelFrame *f) {
    if (f->Dx || f->Dy) {
        handleMotion(f->Dx, f->Dy);
    }

    int scrolled = f->Wheel || f->HWheel || f->HasWheelHi || f->HasHWheelHi;
    if (s_active && scrolled) {
        int v = f->HasWheelHi ? f->WheelHi : f->Wheel * 120;
        int h = f->HasHWheelHi ? f->HWheelHi : f->HWheel * 120;
        handleScroll(v, h);
    }

    *f = (RelFrame){0};
}

// Events for one SYN frame are accumulated so that motion, and the legacy
// and high-resolution wheel events that arrive together, become one CGEvent.
static void handleInput (const uint8_t *body, size_t len) {
    RelFrame frame = {0};

    for (size_t i = 0; i + WIRE_EVENT_SIZE <= len && s_active; i += WIRE_EVENT_SIZE) {
        WireEvent ev;
        WireEventGet(&ev, body + i);

        if (ev.Type == EV_KEY && ev.Code >= BTN_LEFT && ev.Code <= BTN_EXTRA) {
            handleButton(ev.Code, ev.Value);
        } else if (ev.Type == EV_KEY) {
            handleKey(ev.Code, ev.Value);
        } else if (ev.Type == EV_REL) {
            addRelative(&frame, ev.Code, ev.Value);
        } else if (ev.Type == EV_SYN) {
            flushRelative(&frame);
        }
    }
}

static void post (CGEventRef e) {
    if (!e) {
        return;
    }

    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static void releaseAll (void) {
    for (int b = 0; b < 5; b++) {
        if (s_buttons & (1 << b)) {
            handleButton(b == 0 ? BTN_LEFT : b == 1 ? BTN_RIGHT : BTN_MIDDLE + b - 2, 0);
        }
    }

    for (int vk = 0; vk < 128; vk++) {
        if (!s_keys_down[vk]) {
            continue;
        }
        s_keys_down[vk] = 0;
        postKey(vk, 0, 0);
    }

    s_acc_x = s_acc_y = s_acc_v = s_acc_h = 0;
}

// ---------------------------------------------------------------- keyboard

static CGEventFlags currentFlags (void) {
    CGEventFlags f = kCGEventFlagMaskNonCoalesced;

    for (size_t i = 0; i < sizeof MODS / sizeof MODS[0]; i++) {
        if (s_keys_down[MODS[i].Vk]) {
            f |= MODS[i].Flag | MODS[i].Dev;
        }
    }

    if (s_caps_on) {
        f |= kCGEventFlagMaskAlphaShift;
    }

    return f;
}

static void handleKey (int code, int value) {
    if (s_opt_swap) {
        code = swapCode(code);
    }

    if (code < 0 || code >= 256 || !KEYMAP[code]) {
        if (s_verbose && value == 1) {
            LogMsg("unmapped key code %d", code);
        }
        return;
    }

    int vk = KEYMAP[code] - 1;
    if (vk == VK_CAPSLOCK) {
        if (value != 1) {
            return;
        }
        s_caps_on = !s_caps_on;
        postKey(vk, s_caps_on, 0);
        return;
    }

    if (value == 2 && modIndex(vk) >= 0) {
        return; // modifiers don't repeat
    }
    if (value == 0 && !s_keys_down[vk]) {
        return;
    }

    s_keys_down[vk] = value != 0;
    postKey(vk, value != 0, value == 2);
}

// Real keyboards tag these keys with extra flags, and some apps look for them.
static CGEventFlags keyExtraFlags (int vk) {
    if (vk >= 0x7B && vk <= 0x7E) {
        return kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn;
    }

    switch (vk) {
        case 0x7A:
        case 0x78:
        case 0x63:
        case 0x76:
        case 0x60:
        case 0x61:
        case 0x62:
        case 0x64:
        case 0x65:
        case 0x6D:
        case 0x67:
        case 0x6F:
        case 0x69:
        case 0x6B:
        case 0x71:
        case 0x6A:
        case 0x40:
        case 0x4F:
        case 0x50:
        case 0x5A: // F1-F20
        case 0x72:
        case 0x73:
        case 0x74:
        case 0x75:
        case 0x77:
        case 0x79: // help/home/pgup/del/end/pgdn
            return kCGEventFlagMaskSecondaryFn;
    }

    if ((vk >= 0x41 && vk <= 0x5C && vk != 0x48 && vk != 0x49 && vk != 0x4A) || vk == 0x5F) {
        return kCGEventFlagMaskNumericPad;
    }
    return 0;
}

static int modIndex (int vk) {
    for (size_t i = 0; i < sizeof MODS / sizeof MODS[0]; i++) {
        if (MODS[i].Vk == vk) {
            return (int)i;
        }
    }

    return -1;
}

static void postKey (int vk, int down, int repeat) {
    CGEventRef e = CGEventCreateKeyboardEvent(s_src, (CGKeyCode)vk, down ? true : false);
    if (!e) {
        return;
    }

    if (modIndex(vk) >= 0 || vk == VK_CAPSLOCK) {
        CGEventSetType(e, kCGEventFlagsChanged);
        CGEventSetFlags(e, currentFlags());
    } else {
        if (repeat) {
            CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
        }
        CGEventSetFlags(e, currentFlags() | keyExtraFlags(vk));
    }

    post(e);
}

static int swapCode (int code) {
    switch (code) {
        case KEY_LEFTCTRL:
            return KEY_LEFTMETA;
        case KEY_LEFTMETA:
            return KEY_LEFTCTRL;
        case KEY_RIGHTCTRL:
            return KEY_RIGHTMETA;
        case KEY_RIGHTMETA:
            return KEY_RIGHTCTRL;
    }
    return code;
}

// ---------------------------------------------------------------- mouse

static int displayBounds (CGPoint p, CGRect *out) {
    CGDirectDisplayID ids[8];
    uint32_t n = 0;

    if (CGGetDisplaysWithPoint(p, 8, ids, &n) != kCGErrorSuccess || n == 0) {
        return 0;
    }

    if (out) {
        *out = CGDisplayBounds(ids[0]);
    }
    return 1;
}

static void handleButton (int code, int down) {
    int b;
    switch (code) {
        case BTN_LEFT:
            b = 0;
            break;
        case BTN_RIGHT:
            b = 1;
            break;
        case BTN_MIDDLE:
            b = 2;
            break;
        case BTN_SIDE:
            b = 3;
            break; // back
        case BTN_EXTRA:
            b = 4;
            break; // forward
        default:
            return;
    }

    if (down == 2) {
        return;
    }
    if (!down && !(s_buttons & (1 << b))) {
        return;
    }

    if (NowSec() - s_last_motion > 0.5) {
        s_cur = systemCursor();
    }

    // Injected events don't get click counts from the system; double-click
    // only works if we compute them.
    if (down) {
        double t = NowSec();
        if (b == s_click_button && t - s_click_time <= DoubleClickInterval() &&
            fabs(s_cur.x - s_click_pos.x) <= 4 && fabs(s_cur.y - s_click_pos.y) <= 4) {
            s_clicks[b]++;
        } else {
            s_clicks[b] = 1;
        }
        s_click_button = b;
        s_click_time = t;
        s_click_pos = s_cur;
        s_buttons |= 1 << b;
    } else {
        s_buttons &= ~(1 << b);
    }

    CGEventType type;
    if (b == 0) {
        type = down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
    } else if (b == 1) {
        type = down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
    } else {
        type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
    }

    CGEventRef e = CGEventCreateMouseEvent(s_src, type, s_cur, (CGMouseButton)b);
    if (!e) {
        return;
    }

    CGEventSetIntegerValueField(e, kCGMouseEventClickState, s_clicks[b]);
    CGEventSetIntegerValueField(e, kCGMouseEventButtonNumber, b);
    CGEventSetFlags(e, currentFlags());
    post(e);
}

static void handleMotion (int dx, int dy) {
    double k = motionScale();
    s_acc_x += dx * k;
    s_acc_y += dy * k;
    double mx = trunc(s_acc_x), my = trunc(s_acc_y);
    s_acc_x -= mx;
    s_acc_y -= my;

    if (mx == 0 && my == 0) {
        return;
    }

    // Pick up moves made with the Mac's own trackpad while we were idle.
    double t = NowSec();
    if (t - s_last_motion > 0.5) {
        s_cur = systemCursor();
    }
    s_last_motion = t;

    CGRect b;
    if (!displayBounds(s_cur, &b)) {
        s_cur = systemCursor();
        if (!displayBounds(s_cur, &b)) {
            b = CGDisplayBounds(CGMainDisplayID());
        }
    }
    s_screen_width = CGRectGetWidth(b);

    CGPoint np = CGPointMake(s_cur.x + mx, s_cur.y + my);
    if (!displayBounds(np, NULL)) {
        np.x = fmin(fmax(np.x, CGRectGetMinX(b)), CGRectGetMaxX(b) - 1);
        np.y = fmin(fmax(np.y, CGRectGetMinY(b)), CGRectGetMaxY(b) - 1);
    }
    s_cur = np;

    CGEventType type = kCGEventMouseMoved;
    CGMouseButton btn = kCGMouseButtonLeft;
    if (s_buttons & 1) {
        type = kCGEventLeftMouseDragged;
    } else if (s_buttons & 2) {
        type = kCGEventRightMouseDragged;
        btn = kCGMouseButtonRight;
    } else if (s_buttons) {
        type = kCGEventOtherMouseDragged;
        btn = kCGMouseButtonCenter;
    }

    CGEventRef e = CGEventCreateMouseEvent(s_src, type, s_cur, btn);
    if (!e) {
        return;
    }

    CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)mx);
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)my);
    CGEventSetFlags(e, currentFlags());
    post(e);
}

static void handleScroll (int v120, int h120) {
    s_acc_v += v120 * s_opt_scroll_px / 120.0;
    s_acc_h += h120 * s_opt_scroll_px / 120.0;
    double v = trunc(s_acc_v), h = trunc(s_acc_h);
    s_acc_v -= v;
    s_acc_h -= h;
    if (v == 0 && h == 0) {
        return;
    }

    // evdev: wheel > 0 is up, hwheel > 0 is right. macOS: wheel2 > 0 is left.
    CGEventRef e = CGEventCreateScrollWheelEvent2(
        s_src, kCGScrollEventUnitPixel, 2, (int32_t)v, (int32_t)-h, 0);
    if (!e) {
        return;
    }
    CGEventSetFlags(e, currentFlags());
    post(e);
}

// Points per mouse count: the same fraction of the screen as on the server, so
// crossing either screen takes the same hand movement. -m scales on top.
static double motionScale (void) {
    return s_server_frac > 0 && s_screen_width > 0 ? s_server_frac * s_screen_width * s_opt_speed
                                                   : s_opt_speed;
}

static CGPoint systemCursor (void) {
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = e ? CGEventGetLocation(e) : CGPointZero;
    if (e) {
        CFRelease(e);
    }
    return p;
}

// ---------------------------------------------------------------- main

static void usage (void) {
    fprintf(
        stderr,
        "usage: grabkvm-client [options] SERVER\n"
        "       grabkvm-client install [options] SERVER   start at login (LaunchAgent)\n"
        "       grabkvm-client uninstall\n"
        "       grabkvm-client restart\n"
        "       grabkvm-client version\n"
        "       grabkvm-client status [-f]                service state and log tail (-f: follow)\n"
        "  -p PORT    server port (default %s)\n"
        "  -K FILE    pre-shared key file (default %s)\n"
        "  -m SPEED   mouse speed multiplier, on top of the server's speed (default 1.0)\n"
        "  -w PIXELS  scroll distance per wheel notch (default 40)\n"
        "  -s         swap Ctrl and Cmd\n"
        "  -S         don't send clipboard entries a password manager marked as secret\n"
        "  -v         verbose\n",
        GRABKVM_DEFAULT_PORT,
        PskDefaultPath());
}

int main (int argc, char **argv) {
    const char *port = GRABKVM_DEFAULT_PORT, *keyfile = NULL;
    int install = 0;

    if (argc > 1 && strcmp(argv[1], "version") == 0) {
        printf("grabkvm-client %s\n", VersionString());
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "uninstall") == 0) {
        return ServiceUninstall("grabkvm-client");
    }
    if (argc > 1 && strcmp(argv[1], "restart") == 0) {
        return ServiceRestart("grabkvm-client");
    }
    if (argc > 1 && strcmp(argv[1], "status") == 0) {
        return ServiceStatus("grabkvm-client", argc > 2 && strcmp(argv[2], "-f") == 0);
    }
    if (argc > 1 && strcmp(argv[1], "install") == 0) {
        install = 1;
        argc--;
        argv++;
    }

    int opt;
    while ((opt = getopt(argc, argv, "p:K:m:w:sSvh")) != -1) {
        switch (opt) {
            case 'p':
                port = optarg;
                break;
            case 'K':
                keyfile = optarg;
                break;
            case 'm':
                s_opt_speed = atof(optarg);
                break;
            case 'w':
                s_opt_scroll_px = atof(optarg);
                break;
            case 's':
                s_opt_swap = 1;
                break;
            case 'S':
                s_opt_skip_secret = 1;
                break;
            case 'v':
                s_verbose = 1;
                break;
            default:
                usage();
                return 2;
        }
    }

    if (optind >= argc) {
        usage();
        return 2;
    }
    const char *host = argv[optind];

    uint8_t psk[32];
    if (PskLoad(keyfile, psk) < 0) {
        return 1;
    }

    if (install) {
        crypto_wipe(psk, sizeof psk);
        return ServiceInstall("grabkvm-client", argc - 1, argv + 1);
    }

    LogMsg("grabkvm-client %s", VersionString());

    const void *keys[] = {kAXTrustedCheckOptionPrompt};
    const void *vals[] = {kCFBooleanTrue};
    CFDictionaryRef ax = CFDictionaryCreate(
        NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!AXIsProcessTrustedWithOptions(ax)) {
        LogMsg(
            "Accessibility permission missing: input will be ignored by macOS until you allow "
            "this program (or your terminal) in System Settings > Privacy & Security > "
            "Accessibility, then restart it");
    }
    CFRelease(ax);

    s_src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    // Don't let macOS mute the real trackpad for 250ms after each injected event.
    CGEventSourceSetLocalEventsSuppressionInterval(s_src, 0.0);

    double backoff = 1.0;
    for (;;) {
        int fd = TcpConnect(host, port, 5.0);
        if (fd >= 0) {
            if (ConnHandshake(&s_conn, fd, psk, 0) == 0) {
                LogMsg("connected to %s", host);
                backoff = 1.0;
                session();
                releaseAll();
                s_active = 0;
                ConnClose(&s_conn);
            }
        } else if (s_verbose) {
            LogMsg("connect %s:%s: %s", host, port, strerror(errno));
        }

        sleep((unsigned)backoff);
        if (backoff < 10) {
            backoff *= 2;
        }
    }
}
