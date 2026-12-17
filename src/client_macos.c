// grabkvm-client: receives evdev events from grabkvm-server and replays them on
// macOS with CGEventPost, and keeps the clipboard in sync.
// Needs the Accessibility permission (System Settings > Privacy & Security).
#include "proto.h"
#include "service.h"
#include "evdev_codes.h"

#include <ApplicationServices/ApplicationServices.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <monocypher.h>

// clipboard_macos.m
long   clip_change_count(void);
long   clip_get_text(char *buf, size_t cap, int skip_concealed);
void   clip_set_text(const char *text, size_t len);
double double_click_interval(void);

static double opt_speed = 1.0;
static double opt_scroll_px = 40.0; // pixels per wheel notch
static int    opt_swap;             // swap Ctrl and Cmd
static int    opt_skip_secret;      // don't send clipboard entries marked as passwords
static int    verbose;

static conn_t conn = { .fd = -1 };
static CGEventSourceRef src;
static int active; // between ENTER and LEAVE

// ---------------------------------------------------------------- key map

// Linux evdev code -> macOS virtual key code, stored +1 so 0 means unmapped.
#define K(ev, vk) [ev] = (vk) + 1
static const uint8_t keymap[256] = {
    K(KEY_A, 0x00), K(KEY_S, 0x01), K(KEY_D, 0x02), K(KEY_F, 0x03), K(KEY_H, 0x04),
    K(KEY_G, 0x05), K(KEY_Z, 0x06), K(KEY_X, 0x07), K(KEY_C, 0x08), K(KEY_V, 0x09),
    K(KEY_102ND, 0x0A), K(KEY_B, 0x0B), K(KEY_Q, 0x0C), K(KEY_W, 0x0D), K(KEY_E, 0x0E),
    K(KEY_R, 0x0F), K(KEY_Y, 0x10), K(KEY_T, 0x11), K(KEY_1, 0x12), K(KEY_2, 0x13),
    K(KEY_3, 0x14), K(KEY_4, 0x15), K(KEY_6, 0x16), K(KEY_5, 0x17), K(KEY_EQUAL, 0x18),
    K(KEY_9, 0x19), K(KEY_7, 0x1A), K(KEY_MINUS, 0x1B), K(KEY_8, 0x1C), K(KEY_0, 0x1D),
    K(KEY_RIGHTBRACE, 0x1E), K(KEY_O, 0x1F), K(KEY_U, 0x20), K(KEY_LEFTBRACE, 0x21),
    K(KEY_I, 0x22), K(KEY_P, 0x23), K(KEY_ENTER, 0x24), K(KEY_L, 0x25), K(KEY_J, 0x26),
    K(KEY_APOSTROPHE, 0x27), K(KEY_K, 0x28), K(KEY_SEMICOLON, 0x29), K(KEY_BACKSLASH, 0x2A),
    K(KEY_COMMA, 0x2B), K(KEY_SLASH, 0x2C), K(KEY_N, 0x2D), K(KEY_M, 0x2E), K(KEY_DOT, 0x2F),
    K(KEY_TAB, 0x30), K(KEY_SPACE, 0x31), K(KEY_GRAVE, 0x32), K(KEY_BACKSPACE, 0x33),
    K(KEY_ESC, 0x35),
    K(KEY_RIGHTMETA, 0x36), K(KEY_LEFTMETA, 0x37), K(KEY_LEFTSHIFT, 0x38), K(KEY_CAPSLOCK, 0x39),
    K(KEY_LEFTALT, 0x3A), K(KEY_LEFTCTRL, 0x3B), K(KEY_RIGHTSHIFT, 0x3C), K(KEY_RIGHTALT, 0x3D),
    K(KEY_RIGHTCTRL, 0x3E),
    K(KEY_F17, 0x40), K(KEY_KPDOT, 0x41), K(KEY_KPASTERISK, 0x43), K(KEY_KPPLUS, 0x45),
    K(KEY_NUMLOCK, 0x47), K(KEY_KPSLASH, 0x4B), K(KEY_KPENTER, 0x4C), K(KEY_KPMINUS, 0x4E),
    K(KEY_F18, 0x4F), K(KEY_F19, 0x50), K(KEY_KPEQUAL, 0x51), K(KEY_KP0, 0x52), K(KEY_KP1, 0x53),
    K(KEY_KP2, 0x54), K(KEY_KP3, 0x55), K(KEY_KP4, 0x56), K(KEY_KP5, 0x57), K(KEY_KP6, 0x58),
    K(KEY_KP7, 0x59), K(KEY_F20, 0x5A), K(KEY_KP8, 0x5B), K(KEY_KP9, 0x5C), K(KEY_YEN, 0x5D),
    K(KEY_RO, 0x5E), K(KEY_KPCOMMA, 0x5F),
    K(KEY_F5, 0x60), K(KEY_F6, 0x61), K(KEY_F7, 0x62), K(KEY_F3, 0x63), K(KEY_F8, 0x64),
    K(KEY_F9, 0x65), K(KEY_F11, 0x67), K(KEY_F13, 0x69), K(KEY_SYSRQ, 0x69), K(KEY_F16, 0x6A),
    K(KEY_F14, 0x6B), K(KEY_SCROLLLOCK, 0x6B), K(KEY_F10, 0x6D), K(KEY_COMPOSE, 0x6E),
    K(KEY_F12, 0x6F), K(KEY_F15, 0x71), K(KEY_PAUSE, 0x71), K(KEY_INSERT, 0x72), K(KEY_HELP, 0x72),
    K(KEY_HOME, 0x73), K(KEY_PAGEUP, 0x74), K(KEY_DELETE, 0x75), K(KEY_F4, 0x76), K(KEY_END, 0x77),
    K(KEY_F2, 0x78), K(KEY_PAGEDOWN, 0x79), K(KEY_F1, 0x7A),
    K(KEY_LEFT, 0x7B), K(KEY_RIGHT, 0x7C), K(KEY_DOWN, 0x7D), K(KEY_UP, 0x7E),
};
#undef K

#define VK_CAPSLOCK 0x39

// Modifier keys: device-independent flag plus the left/right device bit
// (NX_DEVICE*KEYMASK) that real hardware events carry.
static const struct { uint8_t vk; CGEventFlags flag; CGEventFlags dev; } mods[] = {
    { 0x37, kCGEventFlagMaskCommand,   0x0008 },
    { 0x36, kCGEventFlagMaskCommand,   0x0010 },
    { 0x38, kCGEventFlagMaskShift,     0x0002 },
    { 0x3C, kCGEventFlagMaskShift,     0x0004 },
    { 0x3A, kCGEventFlagMaskAlternate, 0x0020 },
    { 0x3D, kCGEventFlagMaskAlternate, 0x0040 },
    { 0x3B, kCGEventFlagMaskControl,   0x0001 },
    { 0x3E, kCGEventFlagMaskControl,   0x2000 },
};

static uint8_t keys_down[128];
static int caps_on;

static int mod_index(int vk)
{
    for (size_t i = 0; i < sizeof mods / sizeof mods[0]; i++)
        if (mods[i].vk == vk) return (int)i;
    return -1;
}

static CGEventFlags current_flags(void)
{
    CGEventFlags f = kCGEventFlagMaskNonCoalesced;
    for (size_t i = 0; i < sizeof mods / sizeof mods[0]; i++)
        if (keys_down[mods[i].vk]) f |= mods[i].flag | mods[i].dev;
    if (caps_on) f |= kCGEventFlagMaskAlphaShift;
    return f;
}

// Real keyboards tag these keys with extra flags, and some apps look for them.
static CGEventFlags key_extra_flags(int vk)
{
    if (vk >= 0x7B && vk <= 0x7E) return kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn;
    switch (vk) {
    case 0x7A: case 0x78: case 0x63: case 0x76: case 0x60: case 0x61: case 0x62: case 0x64:
    case 0x65: case 0x6D: case 0x67: case 0x6F: case 0x69: case 0x6B: case 0x71: case 0x6A:
    case 0x40: case 0x4F: case 0x50: case 0x5A:                 // F1-F20
    case 0x72: case 0x73: case 0x74: case 0x75: case 0x77: case 0x79: // help/home/pgup/del/end/pgdn
        return kCGEventFlagMaskSecondaryFn;
    }
    if ((vk >= 0x41 && vk <= 0x5C && vk != 0x48 && vk != 0x49 && vk != 0x4A) || vk == 0x5F)
        return kCGEventFlagMaskNumericPad;
    return 0;
}

static void post(CGEventRef e)
{
    if (!e) return;
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static void post_key(int vk, int down, int repeat)
{
    CGEventRef e = CGEventCreateKeyboardEvent(src, (CGKeyCode)vk, down ? true : false);
    if (!e) return;
    if (mod_index(vk) >= 0 || vk == VK_CAPSLOCK) {
        CGEventSetType(e, kCGEventFlagsChanged);
        CGEventSetFlags(e, current_flags());
    } else {
        if (repeat) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
        CGEventSetFlags(e, current_flags() | key_extra_flags(vk));
    }
    post(e);
}

static int swap_code(int code)
{
    switch (code) {
    case KEY_LEFTCTRL:  return KEY_LEFTMETA;
    case KEY_LEFTMETA:  return KEY_LEFTCTRL;
    case KEY_RIGHTCTRL: return KEY_RIGHTMETA;
    case KEY_RIGHTMETA: return KEY_RIGHTCTRL;
    }
    return code;
}

static void handle_key(int code, int value)
{
    if (opt_swap) code = swap_code(code);
    if (code < 0 || code >= 256 || !keymap[code]) {
        if (verbose && value == 1) logmsg("unmapped key code %d", code);
        return;
    }
    int vk = keymap[code] - 1;
    if (vk == VK_CAPSLOCK) {
        if (value != 1) return;
        caps_on = !caps_on;
        post_key(vk, caps_on, 0);
        return;
    }
    if (value == 2 && mod_index(vk) >= 0) return; // modifiers don't repeat
    if (value == 0 && !keys_down[vk]) return;
    keys_down[vk] = value != 0;
    post_key(vk, value != 0, value == 2);
}

// ---------------------------------------------------------------- mouse

static CGPoint cur;
static double  server_frac;  // server cursor travel per count, in screen widths (0 = unknown)
static double  screen_width; // width of the display the cursor is on, in points
static double  last_motion;
static double  acc_x, acc_y, acc_v, acc_h;
static int     buttons; // bit per button index 0..4
static int     clicks[5];
static double  click_time;
static int     click_button = -1;
static CGPoint click_pos;

static CGPoint system_cursor(void)
{
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = e ? CGEventGetLocation(e) : CGPointZero;
    if (e) CFRelease(e);
    return p;
}

static int display_bounds(CGPoint p, CGRect *out)
{
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    if (CGGetDisplaysWithPoint(p, 8, ids, &n) != kCGErrorSuccess || n == 0) return 0;
    if (out) *out = CGDisplayBounds(ids[0]);
    return 1;
}

// Points per mouse count: the same fraction of the screen as on the server, so
// crossing either screen takes the same hand movement. -m scales on top.
static double motion_scale(void)
{
    return server_frac > 0 && screen_width > 0 ? server_frac * screen_width * opt_speed : opt_speed;
}

static void handle_motion(int dx, int dy)
{
    double k = motion_scale();
    acc_x += dx * k;
    acc_y += dy * k;
    double mx = trunc(acc_x), my = trunc(acc_y);
    acc_x -= mx;
    acc_y -= my;
    if (mx == 0 && my == 0) return;

    // Pick up moves made with the Mac's own trackpad while we were idle.
    double t = now_sec();
    if (t - last_motion > 0.5) cur = system_cursor();
    last_motion = t;

    CGRect b;
    if (!display_bounds(cur, &b)) {
        cur = system_cursor();
        if (!display_bounds(cur, &b)) b = CGDisplayBounds(CGMainDisplayID());
    }
    screen_width = CGRectGetWidth(b);
    CGPoint np = CGPointMake(cur.x + mx, cur.y + my);
    if (!display_bounds(np, NULL)) {
        np.x = fmin(fmax(np.x, CGRectGetMinX(b)), CGRectGetMaxX(b) - 1);
        np.y = fmin(fmax(np.y, CGRectGetMinY(b)), CGRectGetMaxY(b) - 1);
    }
    cur = np;

    CGEventType type = kCGEventMouseMoved;
    CGMouseButton btn = kCGMouseButtonLeft;
    if (buttons & 1) type = kCGEventLeftMouseDragged;
    else if (buttons & 2) { type = kCGEventRightMouseDragged; btn = kCGMouseButtonRight; }
    else if (buttons) { type = kCGEventOtherMouseDragged; btn = kCGMouseButtonCenter; }

    CGEventRef e = CGEventCreateMouseEvent(src, type, cur, btn);
    if (!e) return;
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)mx);
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)my);
    CGEventSetFlags(e, current_flags());
    post(e);
}

static void handle_button(int code, int down)
{
    int b;
    switch (code) {
    case BTN_LEFT:   b = 0; break;
    case BTN_RIGHT:  b = 1; break;
    case BTN_MIDDLE: b = 2; break;
    case BTN_SIDE:   b = 3; break; // back
    case BTN_EXTRA:  b = 4; break; // forward
    default: return;
    }
    if (down == 2) return;
    if (!down && !(buttons & (1 << b))) return;

    if (now_sec() - last_motion > 0.5) cur = system_cursor();

    // Injected events don't get click counts from the system; double-click
    // only works if we compute them.
    if (down) {
        double t = now_sec();
        if (b == click_button && t - click_time <= double_click_interval() &&
            fabs(cur.x - click_pos.x) <= 4 && fabs(cur.y - click_pos.y) <= 4)
            clicks[b]++;
        else
            clicks[b] = 1;
        click_button = b;
        click_time = t;
        click_pos = cur;
        buttons |= 1 << b;
    } else {
        buttons &= ~(1 << b);
    }

    CGEventType type;
    if (b == 0) type = down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
    else if (b == 1) type = down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
    else type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;

    CGEventRef e = CGEventCreateMouseEvent(src, type, cur, (CGMouseButton)b);
    if (!e) return;
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, clicks[b]);
    CGEventSetIntegerValueField(e, kCGMouseEventButtonNumber, b);
    CGEventSetFlags(e, current_flags());
    post(e);
}

static void handle_scroll(int v120, int h120)
{
    acc_v += v120 * opt_scroll_px / 120.0;
    acc_h += h120 * opt_scroll_px / 120.0;
    double v = trunc(acc_v), h = trunc(acc_h);
    acc_v -= v;
    acc_h -= h;
    if (v == 0 && h == 0) return;
    // evdev: wheel > 0 is up, hwheel > 0 is right. macOS: wheel2 > 0 is left.
    CGEventRef e = CGEventCreateScrollWheelEvent2(src, kCGScrollEventUnitPixel, 2,
                                                  (int32_t)v, (int32_t)-h, 0);
    if (!e) return;
    CGEventSetFlags(e, current_flags());
    post(e);
}

static void release_all(void)
{
    for (int b = 0; b < 5; b++)
        if (buttons & (1 << b)) handle_button(b == 0 ? BTN_LEFT : b == 1 ? BTN_RIGHT : BTN_MIDDLE + b - 2, 0);
    for (int vk = 0; vk < 128; vk++) {
        if (!keys_down[vk]) continue;
        keys_down[vk] = 0;
        post_key(vk, 0, 0);
    }
    acc_x = acc_y = acc_v = acc_h = 0;
}

// ---------------------------------------------------------------- protocol

// Events for one SYN frame are accumulated so that motion, and the legacy
// and high-resolution wheel events that arrive together, become one CGEvent.
static void handle_input(const uint8_t *body, size_t len)
{
    int dx = 0, dy = 0, wheel = 0, wheel_hi = 0, hwheel = 0, hwheel_hi = 0;
    int has_hi = 0, has_hhi = 0;
    for (size_t i = 0; i + WIRE_EVENT_SIZE <= len && active; i += WIRE_EVENT_SIZE) {
        wire_event ev;
        wire_event_get(&ev, body + i);
        switch (ev.type) {
        case EV_KEY:
            if (ev.code >= BTN_LEFT && ev.code <= BTN_EXTRA) handle_button(ev.code, ev.value);
            else handle_key(ev.code, ev.value);
            break;
        case EV_REL:
            switch (ev.code) {
            case REL_X: dx += ev.value; break;
            case REL_Y: dy += ev.value; break;
            case REL_WHEEL: wheel += ev.value; break;
            case REL_HWHEEL: hwheel += ev.value; break;
            case REL_WHEEL_HI_RES: wheel_hi += ev.value; has_hi = 1; break;
            case REL_HWHEEL_HI_RES: hwheel_hi += ev.value; has_hhi = 1; break;
            }
            break;
        case EV_SYN:
            if (dx || dy) handle_motion(dx, dy);
            if (active && (wheel || hwheel || has_hi || has_hhi))
                handle_scroll(has_hi ? wheel_hi : wheel * 120, has_hhi ? hwheel_hi : hwheel * 120);
            dx = dy = wheel = wheel_hi = hwheel = hwheel_hi = has_hi = has_hhi = 0;
            break;
        }
    }
}

static long    clip_cc;
static uint8_t clip_last[32];

static void clip_poll(void)
{
    long cc = clip_change_count();
    if (cc == clip_cc) return;
    clip_cc = cc;
    static char text[CLIP_MAX];
    long n = clip_get_text(text, sizeof text, opt_skip_secret);
    if (n == -2) logmsg("clipboard too large to sync");
    if (n == -3 && verbose) logmsg("clipboard: not sending an entry marked as a password (-S)");
    if (n <= 0) return;
    size_t len = (size_t)n;
    uint8_t h[32];
    crypto_blake2b(h, 32, (const uint8_t *)text, len);
    if (memcmp(h, clip_last, 32) != 0) {
        memcpy(clip_last, h, 32);
        if (verbose) logmsg("clipboard -> server (%zu bytes)", len);
        conn_send(&conn, MSG_CLIPBOARD, text, len);
    }
    crypto_wipe(text, len);
}

static void clip_received(const uint8_t *text, size_t len)
{
    if (verbose) logmsg("clipboard <- server (%zu bytes)", len);
    crypto_blake2b(clip_last, 32, text, len);
    clip_set_text((const char *)text, len);
    clip_cc = clip_change_count();
}

// Returns when the connection drops.
static void session(void)
{
    clip_cc = clip_change_count(); // only sync changes made from now on
    for (;;) {
        struct pollfd p = { .fd = conn.fd, .events = POLLIN };
        poll(&p, 1, 250);
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
            if (conn_fill(&conn) < 0) { logmsg("server closed the connection"); return; }
            uint8_t type;
            const uint8_t *body;
            size_t len;
            int r;
            while ((r = conn_next(&conn, &type, &body, &len)) == 1) {
                switch (type) {
                case MSG_ENTER: {
                    active = 1;
                    cur = system_cursor();
                    CGRect b;
                    if (!display_bounds(cur, &b)) b = CGDisplayBounds(CGMainDisplayID());
                    screen_width = CGRectGetWidth(b);
                    server_frac = len >= 4 ? (body[0] | body[1] << 8 | body[2] << 16 | (uint32_t)body[3] << 24) / 1e9 : 0;
                    last_motion = now_sec();
                    if (server_frac > 0) logmsg("input -> mac (%.2f points per mouse count)", motion_scale());
                    else logmsg("input -> mac");
                    break;
                }
                case MSG_LEAVE:
                    if (active) logmsg("input -> server (hotkey)");
                    release_all();
                    active = 0;
                    break;
                case MSG_INPUT:
                    if (active) handle_input(body, len);
                    break;
                case MSG_CLIPBOARD:
                    clip_received(body, len);
                    break;
                }
            }
            if (r < 0) { logmsg("bad frame from server"); return; }
        }
        clip_poll();
        if (conn_keepalive(&conn) < 0) return;
    }
}

static void usage(void)
{
    fprintf(stderr,
            "usage: grabkvm-client [options] SERVER\n"
            "       grabkvm-client install [options] SERVER   start at login (LaunchAgent)\n"
            "       grabkvm-client uninstall\n"
            "       grabkvm-client restart\n"
            "       grabkvm-client status [-f]                service state and log tail (-f: follow)\n"
            "  -p PORT    server port (default %s)\n"
            "  -K FILE    pre-shared key file (default %s)\n"
            "  -m SPEED   mouse speed multiplier, on top of the server's speed (default 1.0)\n"
            "  -w PIXELS  scroll distance per wheel notch (default 40)\n"
            "  -s         swap Ctrl and Cmd\n"
            "  -S         don't send clipboard entries a password manager marked as secret\n"
            "  -v         verbose\n",
            GRABKVM_DEFAULT_PORT, psk_default_path());
}

int main(int argc, char **argv)
{
    const char *port = GRABKVM_DEFAULT_PORT, *keyfile = NULL;
    int install = 0;
    if (argc > 1 && strcmp(argv[1], "uninstall") == 0) return service_uninstall("grabkvm-client");
    if (argc > 1 && strcmp(argv[1], "restart") == 0) return service_restart("grabkvm-client");
    if (argc > 1 && strcmp(argv[1], "status") == 0)
        return service_status("grabkvm-client", argc > 2 && strcmp(argv[2], "-f") == 0);
    if (argc > 1 && strcmp(argv[1], "install") == 0) {
        install = 1;
        argc--;
        argv++;
    }
    int opt;
    while ((opt = getopt(argc, argv, "p:K:m:w:sSvh")) != -1) {
        switch (opt) {
        case 'p': port = optarg; break;
        case 'K': keyfile = optarg; break;
        case 'm': opt_speed = atof(optarg); break;
        case 'w': opt_scroll_px = atof(optarg); break;
        case 's': opt_swap = 1; break;
        case 'S': opt_skip_secret = 1; break;
        case 'v': verbose = 1; break;
        default: usage(); return 2;
        }
    }
    if (optind >= argc) { usage(); return 2; }
    const char *host = argv[optind];

    uint8_t psk[32];
    if (psk_load(keyfile, psk) < 0) return 1;
    if (install) {
        crypto_wipe(psk, sizeof psk);
        return service_install("grabkvm-client", argc - 1, argv + 1);
    }

    const void *keys[] = { kAXTrustedCheckOptionPrompt };
    const void *vals[] = { kCFBooleanTrue };
    CFDictionaryRef ax = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
                                            &kCFTypeDictionaryValueCallBacks);
    if (!AXIsProcessTrustedWithOptions(ax))
        logmsg("Accessibility permission missing: input will be ignored by macOS until you allow "
               "this program (or your terminal) in System Settings > Privacy & Security > "
               "Accessibility, then restart it");
    CFRelease(ax);

    src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    // Don't let macOS mute the real trackpad for 250ms after each injected event.
    CGEventSourceSetLocalEventsSuppressionInterval(src, 0.0);

    double backoff = 1.0;
    for (;;) {
        int fd = tcp_connect(host, port, 5.0);
        if (fd >= 0) {
            if (conn_handshake(&conn, fd, psk, 0) == 0) {
                logmsg("connected to %s", host);
                backoff = 1.0;
                session();
                release_all();
                active = 0;
                conn_close(&conn);
            }
        } else if (verbose) {
            logmsg("connect %s:%s: %s", host, port, strerror(errno));
        }
        sleep((unsigned)backoff);
        if (backoff < 10) backoff *= 2;
    }
}
