// grabkvm-server: captures keyboard and mouse straight from evdev on Linux and
// forwards them to one connected client. Works under any Wayland compositor
// because it never talks to the compositor for input: EVIOCGRAB hides the
// devices from it while the client has control.
//
// Ctrl+Alt+Right  give input to the client (takes effect once all keys are up)
// Ctrl+Alt+Left   take input back (always handled locally, even if the client is gone)
#define _GNU_SOURCE
#include "proto.h"
#include "service.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <monocypher.h>

#define MAX_DEVS     32
#define MAX_EXCLUDES 16
#define FRAME_EVENTS 128

// epoll tags; devices use TAG_DEV + slot
enum { TAG_LISTEN = 1, TAG_CLIENT, TAG_PENDING, TAG_INOTIFY, TAG_CLIP, TAG_DEV = 100 };

enum { KIND_NONE = 0, KIND_KEYBOARD = 1, KIND_MOUSE = 2 };

typedef struct {
    int        fd; // -1 when the slot is free
    int        kind;
    int        dropped; // saw SYN_DROPPED, discarding until SYN_REPORT
    char       node[32]; // "event12"
    char       name[128];
    uint8_t    down[KEY_CNT / 8 + 1];
    wire_event frame[FRAME_EVENTS];
    int        nframe;
} device;

static enum { LOCAL, PENDING, REMOTE } state = LOCAL;

static device devs[MAX_DEVS];
static int epfd;
static int listen_fd = -1;
static conn_t conns[2] = { { .fd = -1 }, { .fd = -1 } };
static conn_t *client = &conns[0]; // the authenticated client
static conn_t *pend = &conns[1];   // a new connection still in its handshake
static int client_ok;
static const uint8_t *g_psk;

static const char *excludes[MAX_EXCLUDES];
static int nexcludes;
static int verbose;
static int opt_skip_secret; // don't send clipboard entries marked as passwords

// Helper programs; the Nix package build bakes in absolute store paths.
#ifndef WL_PASTE
#define WL_PASTE "wl-paste"
#endif
#ifndef WL_COPY
#define WL_COPY "wl-copy"
#endif
#ifndef BASE64
#define BASE64 "base64"
#endif

#define CLIP_B64_MAX (4 * ((CLIP_MAX + 2) / 3))
#define CLIP_RETRY   5.0

static int clip_fd = -1;
static pid_t clip_pid;
static double clip_started, clip_retry_at;
static int clip_failing;
// Echo suppression. Each text we set from the client shows up once more from
// wl-paste; those hashes wait here until that echo arrives (or they expire).
// Several can be in flight when the clipboard changes quickly.
#define CLIP_PENDING   8
#define CLIP_ECHO_WAIT 5.0
static struct { uint8_t hash[32]; double at; } clip_pending[CLIP_PENDING];
static uint8_t clip_last[32]; // last text sent, so repeat notifications aren't resent

// ---------------------------------------------------------------- device discovery

// sysfs capability files are hex longs, most significant word first.
static int sysfs_bit(const char *node, const char *cap, int bit)
{
    char path[256], buf[1024];
    snprintf(path, sizeof path, "/sys/class/input/%s/device/capabilities/%s", node, cap);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
    fclose(f);

    unsigned long words[64];
    int n = 0;
    for (char *tok = strtok(buf, " \n"); tok && n < 64; tok = strtok(NULL, " \n"))
        words[n++] = strtoul(tok, NULL, 16);
    int bpl = (int)(8 * sizeof(unsigned long));
    int idx = bit / bpl;
    if (idx >= n) return 0;
    return (words[n - 1 - idx] >> (bit % bpl)) & 1;
}

static void sysfs_name(const char *node, char *out, size_t outsz)
{
    char path[256];
    snprintf(path, sizeof path, "/sys/class/input/%s/device/name", node);
    FILE *f = fopen(path, "re");
    out[0] = 0;
    if (f) {
        if (fgets(out, (int)outsz, f)) out[strcspn(out, "\n")] = 0;
        fclose(f);
    }
}

static int classify(const char *node)
{
    if (sysfs_bit(node, "key", KEY_A) && sysfs_bit(node, "key", KEY_Z) && sysfs_bit(node, "key", KEY_SPACE))
        return KIND_KEYBOARD;
    if (sysfs_bit(node, "rel", REL_X) && sysfs_bit(node, "rel", REL_Y) && sysfs_bit(node, "key", BTN_LEFT))
        return KIND_MOUSE;
    return KIND_NONE;
}

static int excluded(const char *name)
{
    for (int i = 0; i < nexcludes; i++)
        if (strcasestr(name, excludes[i])) return 1;
    return 0;
}

static const char *kind_str(int k)
{
    return k == KIND_KEYBOARD ? "keyboard" : k == KIND_MOUSE ? "mouse" : "-";
}

static int is_event_node(const char *s)
{
    return strncmp(s, "event", 5) == 0 && s[5] >= '0' && s[5] <= '9';
}

static void list_devices(void)
{
    DIR *d = opendir("/sys/class/input");
    if (!d) { perror("/sys/class/input"); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!is_event_node(e->d_name)) continue;
        char name[128];
        sysfs_name(e->d_name, name, sizeof name);
        int k = classify(e->d_name);
        printf("%-8s %-9s %s%s\n", e->d_name, kind_str(k), name,
               k && excluded(name) ? "  (excluded)" : "");
    }
    closedir(d);
}

static int grab(device *dv, int on)
{
    if (ioctl(dv->fd, EVIOCGRAB, (void *)(intptr_t)on) < 0) {
        logmsg("%s %s (%s): %s", on ? "grab" : "ungrab", dv->node, dv->name, strerror(errno));
        return -1;
    }
    return 0;
}

static void add_device(const char *node)
{
    for (int i = 0; i < MAX_DEVS; i++)
        if (devs[i].fd >= 0 && strcmp(devs[i].node, node) == 0) return;

    int kind = classify(node);
    if (!kind) return;
    char name[128];
    sysfs_name(node, name, sizeof name);
    if (excluded(name)) return;

    int slot = -1;
    for (int i = 0; i < MAX_DEVS; i++)
        if (devs[i].fd < 0) { slot = i; break; }
    if (slot < 0) { logmsg("too many input devices, ignoring %s", node); return; }

    char path[64];
    snprintf(path, sizeof path, "/dev/input/%s", node);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        // Freshly created nodes get their permissions from udev a moment later;
        // the IN_ATTRIB that follows retries.
        if (errno != EACCES || verbose) logmsg("open %s (%s): %s", path, name, strerror(errno));
        return;
    }

    device *dv = &devs[slot];
    memset(dv, 0, sizeof *dv);
    dv->fd = fd;
    dv->kind = kind;
    snprintf(dv->node, sizeof dv->node, "%s", node);
    snprintf(dv->name, sizeof dv->name, "%s", name);
    ioctl(fd, EVIOCGKEY(sizeof dv->down), dv->down);

    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = TAG_DEV + (uint32_t)slot };
    epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
    logmsg("using %s %s (%s)", kind_str(kind), node, name);
    if (state == REMOTE) grab(dv, 1);
}

static void release_missing(device *dv, const uint8_t *was);

static void remove_device(device *dv)
{
    logmsg("removed %s (%s)", dv->node, dv->name);
    // Keys it had down will never send their release; do it for them.
    uint8_t was[sizeof dv->down];
    memcpy(was, dv->down, sizeof was);
    memset(dv->down, 0, sizeof dv->down);
    release_missing(dv, was);
    epoll_ctl(epfd, EPOLL_CTL_DEL, dv->fd, NULL);
    close(dv->fd);
    dv->fd = -1;
}

static void scan_devices(void)
{
    DIR *d = opendir("/dev/input");
    if (!d) { perror("/dev/input"); return; }
    struct dirent *e;
    while ((e = readdir(d)))
        if (is_event_node(e->d_name)) add_device(e->d_name);
    closedir(d);
}

static void handle_inotify(int fd)
{
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *ie = (struct inotify_event *)p;
            if (ie->len && is_event_node(ie->name) && (ie->mask & (IN_CREATE | IN_ATTRIB)))
                add_device(ie->name);
            p += sizeof *ie + ie->len;
        }
    }
}

// ---------------------------------------------------------------- key state

static int held(int code)
{
    for (int i = 0; i < MAX_DEVS; i++)
        if (devs[i].fd >= 0 && (devs[i].down[code / 8] >> (code % 8) & 1)) return 1;
    return 0;
}

static int any_held(void)
{
    for (int i = 0; i < MAX_DEVS; i++) {
        if (devs[i].fd < 0) continue;
        for (size_t b = 0; b < sizeof devs[i].down; b++)
            if (devs[i].down[b]) return 1;
    }
    return 0;
}

static int hotkey_mods(void)
{
    return (held(KEY_LEFTCTRL) || held(KEY_RIGHTCTRL)) && (held(KEY_LEFTALT) || held(KEY_RIGHTALT));
}

// ---------------------------------------------------------------- state changes

static void go_local(const char *why)
{
    if (state == REMOTE) {
        for (int i = 0; i < MAX_DEVS; i++)
            if (devs[i].fd >= 0) grab(&devs[i], 0);
        if (client_ok) conn_send(client, MSG_LEAVE, NULL, 0);
    }
    if (state != LOCAL) logmsg("input -> local (%s)", why);
    state = LOCAL;
    for (int i = 0; i < MAX_DEVS; i++) devs[i].nframe = 0;
}

// ---------------------------------------------------------------- pointer scale

// How far the local cursor moves per mouse count, as a fraction of the widest
// screen, so the client can match it on its own display. COSMIC only: reads
// the libinput speed from its config and screen sizes from cosmic-randr.
// Returns 0 when unknown (not COSMIC, or acceleration is on, so there is no
// single factor).
// Run argv with its stdout captured into buf (NUL-terminated, truncated to fit),
// killing it after timeout seconds. Returns the length, or -1 if it couldn't run
// or timed out.
static long run_capture(char *const argv[], char *buf, size_t cap, double timeout)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        dup2(devnull, 0);
        dup2(p[1], 1);
        dup2(devnull, 2);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) { close(p[0]); return -1; }

    long n = 0;
    double deadline = now_sec() + timeout;
    for (;;) {
        double left = deadline - now_sec();
        struct pollfd pf = { .fd = p[0], .events = POLLIN };
        int r = left > 0 ? poll(&pf, 1, (int)(left * 1000) + 1) : 0;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { n = -1; break; } // timed out
        ssize_t got = read(p[0], buf + n, cap - 1 - (size_t)n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += got;
        if ((size_t)n == cap - 1) break;
    }
    close(p[0]);
    kill(pid, SIGKILL); // harmless if it already exited: it stays a zombie until reaped
    waitpid(pid, NULL, 0);
    if (n >= 0) buf[n] = 0;
    return n;
}

static double pointer_fraction(void)
{
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char path[512];
    if (xdg && *xdg) snprintf(path, sizeof path, "%s/cosmic/com.system76.CosmicComp/v1/input_default", xdg);
    else if (home) snprintf(path, sizeof path, "%s/.config/cosmic/com.system76.CosmicComp/v1/input_default", home);
    else return 0;

    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    int flat = 0;
    double speed = 0;
    while (fgets(line, sizeof line, f)) {
        char *s;
        if (strstr(line, "profile:") && strstr(line, "Flat")) flat = 1;
        if ((s = strstr(line, "speed:"))) speed = atof(s + 6);
    }
    fclose(f);
    if (!flat) return 0;

    // libinput's flat profile: logical pixels = counts * (1 + speed).
    double factor = 1 + speed;
    if (factor < 0.005) factor = 0.005;

    static char out[16384];
    char *argv[] = { "cosmic-randr", "list", "--kdl", NULL };
    if (run_capture(argv, out, sizeof out, 1.0) < 0) return 0;
    double widest = 0, scale = 1;
    int enabled = 0, rotated = 0, w = 0, h = 0;
    char *save = NULL;
    for (char *ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *s = ln;
        while (*s == ' ') s++;
        if (strncmp(s, "output ", 7) == 0) {
            enabled = strstr(s, "enabled=#true") != NULL;
            scale = 1, rotated = 0, w = h = 0;
        } else if (strncmp(s, "scale ", 6) == 0) {
            scale = atof(s + 6);
        } else if (strncmp(s, "transform ", 10) == 0) {
            rotated = strstr(s, "90") || strstr(s, "270");
        } else if (strncmp(s, "mode ", 5) == 0 && strstr(s, "current=#true")) {
            sscanf(s + 5, "%d %d", &w, &h);
        } else if (ln[0] == '}' && enabled && w > 0 && scale > 0) {
            double lw = (rotated ? h : w) / scale;
            if (lw > widest) widest = lw;
        }
    }
    return widest > 0 ? factor / widest : 0;
}

static void drop_client(const char *why);

static void go_remote(void)
{
    // Measure first: once the devices are grabbed, nothing may block for long,
    // or the hotkey to switch back goes unread. Re-read on each switch so
    // changes to the speed or displays apply.
    double f = pointer_fraction() * 1e9 + 0.5;
    uint32_t frac = f < 4e9 ? (uint32_t)f : 0;

    for (int i = 0; i < MAX_DEVS; i++) {
        if (devs[i].fd < 0) continue;
        grab(&devs[i], 1);
        devs[i].nframe = 0;
    }
    state = REMOTE;
    uint8_t body[4] = { frac, frac >> 8, frac >> 16, frac >> 24 };
    if (conn_send(client, MSG_ENTER, body, sizeof body) < 0) {
        drop_client("send failed"); // also takes input back
        return;
    }
    if (frac) logmsg("input -> client (pointer: %.1f%% of screen width per 100 counts)", frac / 1e5);
    else logmsg("input -> client");
}

static void drop_client(const char *why)
{
    if (client->fd < 0) return;
    logmsg("client disconnected (%s)", why);
    go_local("client gone");
    epoll_ctl(epfd, EPOLL_CTL_DEL, client->fd, NULL);
    conn_close(client);
    client_ok = 0;
}

// ---------------------------------------------------------------- input

static void flush_frame(device *dv)
{
    if (dv->nframe == 0) return;
    if (state == REMOTE && client_ok) {
        uint8_t buf[FRAME_EVENTS * WIRE_EVENT_SIZE];
        for (int i = 0; i < dv->nframe; i++) wire_event_put(buf + i * WIRE_EVENT_SIZE, &dv->frame[i]);
        // nframe > 0 here, so the loop above filled buf.
        // cppcheck-suppress uninitvar
        if (conn_send(client, MSG_INPUT, buf, (size_t)dv->nframe * WIRE_EVENT_SIZE) < 0)
            drop_client("send failed");
    }
    dv->nframe = 0;
}

// Queue one event for the client; a SYN_REPORT sends the frame.
static void emit(device *dv, uint16_t type, uint16_t code, int32_t value)
{
    if (type != EV_SYN && dv->nframe == FRAME_EVENTS - 1) {
        // Oversized frame: end it here and carry on in a new one.
        dv->frame[dv->nframe++] = (wire_event){ EV_SYN, SYN_REPORT, 0 };
        flush_frame(dv);
        if (state != REMOTE) return; // sending failed
    }
    dv->frame[dv->nframe++] = (wire_event){ type, code, value };
    if (type == EV_SYN) flush_frame(dv);
}

// Send releases for keys that were down in `was` but aren't now: after the
// kernel dropped events, or when a device goes away. Otherwise they stay held
// on the client.
static void release_missing(device *dv, const uint8_t *was)
{
    int any = 0;
    for (int code = 0; code < KEY_CNT && state == REMOTE; code++) {
        uint8_t bit = (uint8_t)(1 << (code % 8));
        if ((was[code / 8] & bit) && !(dv->down[code / 8] & bit)) {
            emit(dv, EV_KEY, (uint16_t)code, 0);
            any = 1;
        }
    }
    if (any && state == REMOTE) emit(dv, EV_SYN, SYN_REPORT, 0);
}

static void handle_event(device *dv, const struct input_event *ie)
{
    if (ie->type == EV_SYN && ie->code == SYN_DROPPED) {
        dv->dropped = 1;
        dv->nframe = 0;
        return;
    }
    if (dv->dropped) {
        if (ie->type == EV_SYN && ie->code == SYN_REPORT) {
            dv->dropped = 0;
            uint8_t was[sizeof dv->down];
            memcpy(was, dv->down, sizeof was);
            memset(dv->down, 0, sizeof dv->down);
            ioctl(dv->fd, EVIOCGKEY(sizeof dv->down), dv->down);
            if (state == REMOTE) release_missing(dv, was);
        }
        return;
    }

    if (ie->type == EV_KEY && ie->code < KEY_CNT) {
        if (ie->value) dv->down[ie->code / 8] |= (uint8_t)(1 << (ie->code % 8));
        else dv->down[ie->code / 8] &= (uint8_t)~(1 << (ie->code % 8));

        if (ie->value == 1 && hotkey_mods()) {
            if (ie->code == KEY_LEFT && state != LOCAL) {
                go_local("hotkey");
                return;
            }
            if (ie->code == KEY_RIGHT && state == LOCAL) {
                if (client_ok) {
                    state = PENDING; // grab once Ctrl/Alt/Right are released
                } else {
                    logmsg("hotkey pressed but no client is connected");
                }
                return;
            }
        }
    }

    if (state != REMOTE) return;

    int keep = ie->type == EV_KEY || ie->type == EV_REL || (ie->type == EV_SYN && ie->code == SYN_REPORT);
    if (!keep) return;
    emit(dv, ie->type, ie->code, ie->value);
}

static void handle_device(int slot)
{
    device *dv = &devs[slot];
    struct input_event ies[64];
    for (;;) {
        ssize_t n = read(dv->fd, ies, sizeof ies);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) break;
            remove_device(dv); // ENODEV: unplugged
            return;
        }
        if (n == 0) break;
        for (size_t i = 0; i < (size_t)n / sizeof ies[0]; i++) {
            handle_event(dv, &ies[i]);
            if (dv->fd < 0) return;
        }
    }
    if (state == PENDING && !any_held()) go_remote();
}

// ---------------------------------------------------------------- clipboard

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_decode(const char *s, size_t n, uint8_t *out)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        const char *p = strchr(B64, s[i]);
        if (!p || !s[i]) continue; // skips '=' padding and whitespace
        acc = acc << 6 | (uint32_t)(p - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    return o;
}

static void clip_start(void)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        dup2(p[1], 1);
        if (clip_failing) { // its error was already shown once; keep retries quiet
            int devnull = open("/dev/null", O_WRONLY);
            dup2(devnull, 2);
        }
        // One base64 line per clipboard change. With -S, entries a password
        // manager marked as secret (wl-paste reports CLIPBOARD_STATE=sensitive)
        // become a "*" line instead; their text is read and thrown away.
        const char *script = opt_skip_secret
            ? "if [ \"$CLIPBOARD_STATE\" = sensitive ]; then " BASE64 " >/dev/null; echo '*'; "
              "else " BASE64 " -w0; echo; fi"
            : BASE64 " -w0; echo";
        execlp(WL_PASTE, "wl-paste", "--no-newline", "--type", "text", "--watch",
               "/bin/sh", "-c", script, (char *)NULL);
        fprintf(stderr, "exec %s: %s\n", WL_PASTE, strerror(errno));
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) { close(p[0]); return; }
    clip_pid = pid;
    clip_fd = p[0];
    clip_started = now_sec();
    fcntl(clip_fd, F_SETFL, O_NONBLOCK);
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = TAG_CLIP };
    epoll_ctl(epfd, EPOLL_CTL_ADD, clip_fd, &ev);
}

static void clip_local_changed(const uint8_t *text, size_t len)
{
    uint8_t h[32];
    crypto_blake2b(h, 32, text, len);
    double t = now_sec();
    for (int i = 0; i < CLIP_PENDING; i++) {
        if (clip_pending[i].at > 0 && t - clip_pending[i].at < CLIP_ECHO_WAIT &&
            memcmp(h, clip_pending[i].hash, 32) == 0) {
            clip_pending[i].at = 0; // our own write echoing back
            memcpy(clip_last, h, 32);
            return;
        }
    }
    if (memcmp(h, clip_last, 32) == 0) return;
    memcpy(clip_last, h, 32);
    if (!client_ok || len == 0) return;
    if (len > CLIP_MAX) { logmsg("clipboard too large to sync (%zu bytes)", len); return; }
    if (verbose) logmsg("clipboard -> client (%zu bytes)", len);
    if (conn_send(client, MSG_CLIPBOARD, text, len) < 0) drop_client("send failed");
}

static void handle_clip(void)
{
    // One base64 line, decoded in place (output never overtakes input).
    static char line[CLIP_B64_MAX];
    static size_t len;
    static int overflow;
    char buf[65536];
    for (;;) {
        ssize_t n = read(clip_fd, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            // Usually the session isn't up yet or the compositor restarted.
            // A watcher that dies right away means data-control is unavailable.
            if (now_sec() - clip_started < 2.0) {
                if (!clip_failing)
                    logmsg("clipboard watcher (wl-paste) failed; retrying every %.0fs. On older "
                           "COSMIC set COSMIC_DATA_CONTROL_ENABLED=1 in the session environment.",
                           CLIP_RETRY);
                clip_failing = 1;
            } else {
                logmsg("clipboard watcher exited; restarting");
                clip_failing = 0;
            }
            epoll_ctl(epfd, EPOLL_CTL_DEL, clip_fd, NULL);
            close(clip_fd);
            clip_fd = -1;
            kill(clip_pid, SIGKILL); // make sure the wait below can't hang
            waitpid(clip_pid, NULL, 0);
            clip_retry_at = now_sec() + (clip_failing ? CLIP_RETRY : 0.5);
            crypto_wipe(line, len);
            len = 0;
            overflow = 0;
            return;
        }
        if (n < 0) return;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (len < sizeof line) line[len++] = buf[i];
                else overflow = 1;
                continue;
            }
            if (overflow) logmsg("clipboard too large to sync");
            else if (len == 1 && line[0] == '*') {
                if (verbose) logmsg("clipboard: not sending an entry marked as a password (-S)");
            } else clip_local_changed((uint8_t *)line, b64_decode(line, len, (uint8_t *)line));
            crypto_wipe(line, len);
            len = 0;
            overflow = 0;
        }
    }
}

static void clip_set(const uint8_t *text, size_t len)
{
    // Remember it in the oldest slot.
    int slot = 0;
    for (int i = 1; i < CLIP_PENDING; i++)
        if (clip_pending[i].at < clip_pending[slot].at) slot = i;
    crypto_blake2b(clip_pending[slot].hash, 32, text, len);
    clip_pending[slot].at = now_sec();

    // wl-copy reads the text from a memfd rather than a pipe, so writing it
    // can't block on wl-copy, and it runs detached (double fork) so we never
    // wait for it either: a stuck compositor must not stall the event loop
    // while the devices are grabbed.
    int fd = memfd_create("grabkvm-clip", MFD_CLOEXEC);
    if (fd < 0) { logmsg("memfd_create: %s", strerror(errno)); return; }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { logmsg("clipboard: write failed: %s", strerror(errno)); close(fd); return; }
        off += (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) _exit(0); // the grandchild runs wl-copy, orphaned
        // wl-copy leaves a daemon running to serve the selection; don't let it
        // hold on to our stdout/stderr.
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        dup2(fd, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
        execlp(WL_COPY, "wl-copy", "--type", "text/plain;charset=utf-8", (char *)NULL);
        _exit(127);
    }
    close(fd);
    if (pid > 0) waitpid(pid, NULL, 0); // the middle child exits at once
}

// ---------------------------------------------------------------- network

static void drop_pending(void)
{
    epoll_ctl(epfd, EPOLL_CTL_DEL, pend->fd, NULL);
    conn_close(pend);
}

// A new connection is handshaked on its own, without blocking the event loop.
// Only once it proves it holds the key does it replace the current client, so
// anyone who can reach the port but lacks the key can't knock the client off.
static void handle_listen(void)
{
    int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) return;
    // A real client finishes in one round trip, so a newer attempt replaces
    // an older one still pending.
    if (pend->fd >= 0) drop_pending();
    if (conn_hs_begin(pend, fd, g_psk, 1) < 0) return;
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = TAG_PENDING };
    epoll_ctl(epfd, EPOLL_CTL_ADD, pend->fd, &ev);
}

static void handle_client(void);

static void handle_pending(void)
{
    int r = conn_hs_step(pend);
    if (r == 0) return;
    if (r < 0) { drop_pending(); return; }

    if (client->fd >= 0) drop_client("replaced by new connection");
    conn_t *t = client;
    client = pend;
    pend = t;
    client_ok = 1;
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = TAG_CLIENT };
    epoll_ctl(epfd, EPOLL_CTL_MOD, client->fd, &ev);
    logmsg("client connected; press Ctrl+Alt+Right to switch to it");
    handle_client(); // anything that arrived right behind the HELLO
}

static void handle_client(void)
{
    if (conn_fill(client) < 0) { drop_client("closed"); return; }
    uint8_t type;
    const uint8_t *body;
    size_t len;
    int r;
    while ((r = conn_next(client, &type, &body, &len)) == 1) {
        switch (type) {
        case MSG_CLIPBOARD:
            if (verbose) logmsg("clipboard <- client (%zu bytes)", len);
            clip_set(body, len);
            break;
        default: break; // PING and anything newer
        }
        if (client->fd < 0) return;
    }
    if (r < 0) drop_client("bad frame");
}

// ---------------------------------------------------------------- main

static void usage(void)
{
    fprintf(stderr,
            "usage: grabkvm-server [options]\n"
            "       grabkvm-server install [options]   start at login (systemd user service)\n"
            "       grabkvm-server uninstall\n"
            "       grabkvm-server restart\n"
            "       grabkvm-server status [-f]         service state and log tail (-f: follow)\n"
            "  -p PORT    listen port (default %s)\n"
            "  -b ADDR    bind address (default all)\n"
            "  -K FILE    pre-shared key file (default %s)\n"
            "  -g         generate a new key file and exit\n"
            "  -x NAME    ignore input devices whose name contains NAME (repeatable)\n"
            "  -S         don't send clipboard entries a password manager marked as secret\n"
            "  -l         list input devices and exit\n"
            "  -v         verbose\n",
            GRABKVM_DEFAULT_PORT, psk_default_path());
}

int main(int argc, char **argv)
{
    const char *port = GRABKVM_DEFAULT_PORT, *bind_addr = NULL, *keyfile = NULL;
    int list = 0, gen = 0, install = 0;
    if (argc > 1 && strcmp(argv[1], "uninstall") == 0) return service_uninstall("grabkvm-server");
    if (argc > 1 && strcmp(argv[1], "restart") == 0) return service_restart("grabkvm-server");
    if (argc > 1 && strcmp(argv[1], "status") == 0)
        return service_status("grabkvm-server", argc > 2 && strcmp(argv[2], "-f") == 0);
    if (argc > 1 && strcmp(argv[1], "install") == 0) {
        install = 1;
        argc--;
        argv++;
    }
    int opt;
    while ((opt = getopt(argc, argv, "p:b:K:gx:lSvh")) != -1) {
        switch (opt) {
        case 'p': port = optarg; break;
        case 'b': bind_addr = optarg; break;
        case 'K': keyfile = optarg; break;
        case 'g': gen = 1; break;
        case 'x':
            if (nexcludes < MAX_EXCLUDES) excludes[nexcludes++] = optarg;
            break;
        case 'l': list = 1; break;
        case 'S': opt_skip_secret = 1; break;
        case 'v': verbose = 1; break;
        default: usage(); return 2;
        }
    }
    if (install && (gen || list)) { usage(); return 2; }
    if (gen) return psk_generate(keyfile) < 0;
    if (list) { list_devices(); return 0; }

    uint8_t psk[32];
    if (psk_load(keyfile, psk) < 0) return 1;
    if (install) {
        crypto_wipe(psk, sizeof psk);
        return service_install("grabkvm-server", argc - 1, argv + 1);
    }
    g_psk = psk;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    for (int i = 0; i < MAX_DEVS; i++) devs[i].fd = -1;

    epfd = epoll_create1(EPOLL_CLOEXEC);
    listen_fd = tcp_listen(bind_addr, port);
    if (listen_fd < 0) return 1;
    fcntl(listen_fd, F_SETFL, fcntl(listen_fd, F_GETFL) | O_NONBLOCK); // accept must not block
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = TAG_LISTEN };
    epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev);

    int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino >= 0 && inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB) >= 0) {
        ev = (struct epoll_event){ .events = EPOLLIN, .data.u32 = TAG_INOTIFY };
        epoll_ctl(epfd, EPOLL_CTL_ADD, ino, &ev);
    }

    scan_devices();
    int ndev = 0;
    for (int i = 0; i < MAX_DEVS; i++) ndev += devs[i].fd >= 0;
    if (ndev == 0)
        logmsg("no usable input devices; is this user in the 'input' group? (see -l)");

    clip_start();
    logmsg("listening on port %s", port);

    for (;;) {
        struct epoll_event evs[16];
        int n = epoll_wait(epfd, evs, 16, 1000);
        if (n < 0 && errno != EINTR) { perror("epoll_wait"); return 1; }
        for (int i = 0; i < n; i++) {
            uint32_t tag = evs[i].data.u32;
            if (tag == TAG_LISTEN) handle_listen();
            else if (tag == TAG_CLIENT) { if (client->fd >= 0) handle_client(); }
            else if (tag == TAG_PENDING) { if (pend->fd >= 0) handle_pending(); }
            else if (tag == TAG_INOTIFY) handle_inotify(ino);
            else if (tag == TAG_CLIP) { if (clip_fd >= 0) handle_clip(); }
            else if (tag >= TAG_DEV && tag < TAG_DEV + MAX_DEVS) {
                if (devs[tag - TAG_DEV].fd >= 0) handle_device((int)(tag - TAG_DEV));
            }
        }
        if (client_ok && conn_keepalive(client) < 0) drop_client("timeout");
        if (pend->fd >= 0 && now_sec() > pend->hs_deadline) {
            logmsg("handshake timed out");
            drop_pending();
        }
        if (clip_fd < 0 && now_sec() >= clip_retry_at) clip_start();
    }
}
