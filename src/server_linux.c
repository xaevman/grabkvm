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
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <monocypher.h>

// Helper programs; the Nix package build bakes in absolute store paths.
#ifndef BASE64
#define BASE64 "base64"
#endif
#define CLIP_B64_MAX   (4 * ((CLIP_MAX + 2) / 3))
#define CLIP_ECHO_WAIT 5.0 // seconds a pending echo (see s_clip_pending) is waited for
#define CLIP_PENDING   8
#define CLIP_RETRY     5.0
#define FRAME_EVENTS   128
#define MAX_DEVS       32
#define MAX_EXCLUDES   16
#ifndef WL_COPY
#define WL_COPY "wl-copy"
#endif
#ifndef WL_PASTE
#define WL_PASTE "wl-paste"
#endif

enum { KIND_NONE = 0, KIND_KEYBOARD = 1, KIND_MOUSE = 2 };

// epoll tags; devices use TAG_DEV + slot
enum { TAG_LISTEN = 1, TAG_CLIENT, TAG_PENDING, TAG_INOTIFY, TAG_CLIP, TAG_DEV = 100 };

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

typedef struct {
    int Fd; // -1 when the slot is free
    int Kind;
    int Dropped;   // saw SYN_DROPPED, discarding until SYN_REPORT
    char Node[32]; // "event12"
    char Name[128];
    uint8_t Down[KEY_CNT / 8 + 1];
    WireEvent Frame[FRAME_EVENTS];
    int NFrame;
} Device;

typedef struct {
    uint8_t Hash[32];
    double At;
} PendingClip;

typedef enum { LOCAL, PENDING, REMOTE } State;

// s_conns comes first: s_client and s_pend point into it.
static Conn s_conns[2] = {{.Fd = -1}, {.Fd = -1}};

static Conn *s_client = &s_conns[0]; // the authenticated client
static int s_client_ok;
static int s_clip_failing;
static int s_clip_fd = -1;
static uint8_t s_clip_last[32]; // last text sent, so repeat notifications aren't resent
// wl-paste output: one base64 line per clipboard change, assembled here.
static char s_clip_line[CLIP_B64_MAX];
static size_t s_clip_line_len;
static int s_clip_overflow; // the line didn't fit; it is dropped when it ends
// Echo suppression. Each text we set from the client shows up once more from
// wl-paste; those hashes wait here until that echo arrives (or they expire).
// Several can be in flight when the clipboard changes quickly.
static PendingClip s_clip_pending[CLIP_PENDING];
static pid_t s_clip_pid;
static double s_clip_retry_at;
static double s_clip_started;
static Device s_devs[MAX_DEVS];
static int s_epfd;
static const char *s_excludes[MAX_EXCLUDES];
static int s_listen_fd = -1;
static int s_nexcludes;
static int s_opt_skip_secret;      // don't send clipboard entries marked as passwords
static Conn *s_pend = &s_conns[1]; // a new connection still in its handshake
static const uint8_t *s_psk;
static State s_state = LOCAL;
static int s_verbose;

static void addDevice (const char *node);
static void addExclude (const char *name);
static int anyHeld (void);
static size_t b64Decode (const char *s, size_t n, uint8_t *out);
static int classify (const char *node);
static void clipAddByte (char ch);
static void clipEndLine (void);
static void clipLocalChanged (const uint8_t *text, size_t len);
static void clipResetLine (void);
static void clipSet (const uint8_t *text, size_t len);
static void clipStart (void);
static void clipWatcherExited (void);
static void dispatchEvent (uint32_t tag, int inotifyFd);
static void dropClient (const char *why);
static void dropPending (void);
static void emit (Device *dv, uint16_t type, uint16_t code, int32_t value);
static int excluded (const char *name);
static void flushFrame (Device *dv);
static void goLocal (const char *why);
static void goRemote (void);
static int grab (Device *dv, int on);
static void handleClient (void);
static void handleClip (void);
static void handleDevice (int slot);
static void handleEvent (Device *dv, const struct input_event *ie);
static int handleHotkey (int code);
static void handleInotify (int fd);
static void handleListen (void);
static void handlePending (void);
static int held (int code);
static int hotkeyMods (void);
static int isEventNode (const char *s);
static const char *kindStr (int k);
static void listDevices (void);
static double pointerFraction (void);
static void releaseMissing (Device *dv, const uint8_t *was);
static void removeDevice (Device *dv);
static void resyncAfterDrop (Device *dv, const struct input_event *ie);
static long runCapture (char *const argv[], char *buf, size_t cap, double timeout);
static void scanDevices (void);
static int sysfsBit (const char *node, const char *cap, int bit);
static void sysfsName (const char *node, char *out, size_t outsz);
static void usage (void);

// ---------------------------------------------------------------- clipboard

static size_t b64Decode (const char *s, size_t n, uint8_t *out) {
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;

    for (size_t i = 0; i < n; i++) {
        const char *p = strchr(B64, s[i]);
        if (!p || !s[i]) {
            continue; // skips '=' padding and whitespace
        }
        acc = acc << 6 | (uint32_t)(p - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }

    return o;
}

// One byte of wl-paste output. A newline ends the line for one clipboard change.
static void clipAddByte (char ch) {
    if (ch == '\n') {
        clipEndLine();
        return;
    }
    if (s_clip_line_len == sizeof s_clip_line) {
        s_clip_overflow = 1;
        return;
    }

    s_clip_line[s_clip_line_len++] = ch;
}

static void clipEndLine (void) {
    if (s_clip_overflow) {
        LogMsg("clipboard too large to sync");
    } else if (s_clip_line_len == 1 && s_clip_line[0] == '*') {
        if (s_verbose) {
            LogMsg("clipboard: not sending an entry marked as a password (-S)");
        }
    } else {
        // Decoded in place: the output never overtakes the input.
        size_t n = b64Decode(s_clip_line, s_clip_line_len, (uint8_t *)s_clip_line);
        clipLocalChanged((uint8_t *)s_clip_line, n);
    }

    clipResetLine();
}

static void clipLocalChanged (const uint8_t *text, size_t len) {
    uint8_t h[32];
    crypto_blake2b(h, 32, text, len);
    double t = NowSec();

    for (int i = 0; i < CLIP_PENDING; i++) {
        if (s_clip_pending[i].At > 0 && t - s_clip_pending[i].At < CLIP_ECHO_WAIT &&
            memcmp(h, s_clip_pending[i].Hash, 32) == 0) {
            s_clip_pending[i].At = 0; // our own write echoing back
            memcpy(s_clip_last, h, 32);
            return;
        }
    }

    if (memcmp(h, s_clip_last, 32) == 0) {
        return;
    }
    memcpy(s_clip_last, h, 32);

    if (!s_client_ok || len == 0) {
        return;
    }
    if (len > CLIP_MAX) {
        LogMsg("clipboard too large to sync (%zu bytes)", len);
        return;
    }

    if (s_verbose) {
        LogMsg("clipboard -> client (%zu bytes)", len);
    }
    if (ConnSend(s_client, MSG_CLIPBOARD, text, len) < 0) {
        dropClient("send failed");
    }
}

static void clipResetLine (void) {
    crypto_wipe(s_clip_line, s_clip_line_len);
    s_clip_line_len = 0;
    s_clip_overflow = 0;
}

static void clipSet (const uint8_t *text, size_t len) {
    // Remember it in the oldest slot.
    int slot = 0;
    for (int i = 1; i < CLIP_PENDING; i++) {
        if (s_clip_pending[i].At < s_clip_pending[slot].At) {
            slot = i;
        }
    }

    crypto_blake2b(s_clip_pending[slot].Hash, 32, text, len);
    s_clip_pending[slot].At = NowSec();

    // wl-copy reads the text from a memfd rather than a pipe, so writing it
    // can't block on wl-copy, and it runs detached (double fork) so we never
    // wait for it either: a stuck compositor must not stall the event loop
    // while the devices are grabbed.
    int fd = memfd_create("grabkvm-clip", MFD_CLOEXEC);
    if (fd < 0) {
        LogMsg("memfd_create: %s", strerror(errno));
        return;
    }

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            LogMsg("clipboard: write failed: %s", strerror(errno));
            close(fd);
            return;
        }
        off += (size_t)w;
    }

    lseek(fd, 0, SEEK_SET);
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) {
            _exit(0); // the grandchild runs wl-copy, orphaned
        }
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
    if (pid > 0) {
        waitpid(pid, NULL, 0); // the middle child exits at once
    }
}

static void clipStart (void) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) {
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        dup2(p[1], 1);
        if (s_clip_failing) { // its error was already shown once; keep retries quiet
            int devnull = open("/dev/null", O_WRONLY);
            dup2(devnull, 2);
        }

        // One base64 line per clipboard change. With -S, entries a password
        // manager marked as secret (wl-paste reports CLIPBOARD_STATE=sensitive)
        // become a "*" line instead; their text is read and thrown away.
        const char *script = s_opt_skip_secret
                                 ? "if [ \"$CLIPBOARD_STATE\" = sensitive ]; then " BASE64
                                   " >/dev/null; echo '*'; "
                                   "else " BASE64 " -w0; echo; fi"
                                 : BASE64 " -w0; echo";
        execlp(
            WL_PASTE,
            "wl-paste",
            "--no-newline",
            "--type",
            "text",
            "--watch",
            "/bin/sh",
            "-c",
            script,
            (char *)NULL);
        fprintf(stderr, "exec %s: %s\n", WL_PASTE, strerror(errno));
        _exit(127);
    }

    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return;
    }

    s_clip_pid = pid;
    s_clip_fd = p[0];
    s_clip_started = NowSec();
    fcntl(s_clip_fd, F_SETFL, O_NONBLOCK);

    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = TAG_CLIP};
    epoll_ctl(s_epfd, EPOLL_CTL_ADD, s_clip_fd, &ev);
}

// Usually the session isn't up yet or the compositor restarted. A watcher that
// dies right away means data-control is unavailable.
static void clipWatcherExited (void) {
    if (NowSec() - s_clip_started >= 2.0) {
        LogMsg("clipboard watcher exited; restarting");
        s_clip_failing = 0;
    } else if (!s_clip_failing) {
        LogMsg(
            "clipboard watcher (wl-paste) failed; retrying every %.0fs. On older "
            "COSMIC set COSMIC_DATA_CONTROL_ENABLED=1 in the session environment.",
            CLIP_RETRY);
        s_clip_failing = 1;
    }

    epoll_ctl(s_epfd, EPOLL_CTL_DEL, s_clip_fd, NULL);
    close(s_clip_fd);
    s_clip_fd = -1;
    kill(s_clip_pid, SIGKILL); // make sure the wait below can't hang
    waitpid(s_clip_pid, NULL, 0);
    s_clip_retry_at = NowSec() + (s_clip_failing ? CLIP_RETRY : 0.5);

    clipResetLine();
}

static void handleClip (void) {
    char buf[65536];

    for (;;) {
        ssize_t n = read(s_clip_fd, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            clipWatcherExited();
            return;
        }
        if (n < 0) {
            return;
        }

        for (ssize_t i = 0; i < n; i++) {
            clipAddByte(buf[i]);
        }
    }
}

// ---------------------------------------------------------------- device discovery

static void addDevice (const char *node) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].Fd >= 0 && strcmp(s_devs[i].Node, node) == 0) {
            return;
        }
    }

    int kind = classify(node);
    if (!kind) {
        return;
    }

    char name[128];
    sysfsName(node, name, sizeof name);
    if (excluded(name)) {
        return;
    }

    int slot = -1;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].Fd < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        LogMsg("too many input devices, ignoring %s", node);
        return;
    }

    char path[64];
    snprintf(path, sizeof path, "/dev/input/%s", node);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        // Freshly created nodes get their permissions from udev a moment later;
        // the IN_ATTRIB that follows retries.
        if (errno != EACCES || s_verbose) {
            LogMsg("open %s (%s): %s", path, name, strerror(errno));
        }
        return;
    }

    Device *dv = &s_devs[slot];
    memset(dv, 0, sizeof *dv);
    dv->Fd = fd;
    dv->Kind = kind;
    snprintf(dv->Node, sizeof dv->Node, "%s", node);
    snprintf(dv->Name, sizeof dv->Name, "%s", name);
    ioctl(fd, EVIOCGKEY(sizeof dv->Down), dv->Down);

    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = TAG_DEV + (uint32_t)slot};
    epoll_ctl(s_epfd, EPOLL_CTL_ADD, fd, &ev);
    LogMsg("using %s %s (%s)", kindStr(kind), node, name);
    if (s_state == REMOTE) {
        grab(dv, 1);
    }
}

static void addExclude (const char *name) {
    if (s_nexcludes == MAX_EXCLUDES) {
        LogMsg("too many -x options; ignoring -x %s", name);
        return;
    }

    s_excludes[s_nexcludes++] = name;
}

static int classify (const char *node) {
    if (sysfsBit(node, "key", KEY_A) && sysfsBit(node, "key", KEY_Z) &&
        sysfsBit(node, "key", KEY_SPACE)) {
        return KIND_KEYBOARD;
    }

    if (sysfsBit(node, "rel", REL_X) && sysfsBit(node, "rel", REL_Y) &&
        sysfsBit(node, "key", BTN_LEFT)) {
        return KIND_MOUSE;
    }
    return KIND_NONE;
}

static int excluded (const char *name) {
    for (int i = 0; i < s_nexcludes; i++) {
        if (strcasestr(name, s_excludes[i])) {
            return 1;
        }
    }
    return 0;
}

static int grab (Device *dv, int on) {
    if (ioctl(dv->Fd, EVIOCGRAB, (void *)(intptr_t)on) < 0) {
        LogMsg("%s %s (%s): %s", on ? "grab" : "ungrab", dv->Node, dv->Name, strerror(errno));
        return -1;
    }
    return 0;
}

static void handleInotify (int fd) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *ie = (struct inotify_event *)p;
            if (ie->len && isEventNode(ie->name) && (ie->mask & (IN_CREATE | IN_ATTRIB))) {
                addDevice(ie->name);
            }
            p += sizeof *ie + ie->len;
        }
    }
}

static int isEventNode (const char *s) {
    return strncmp(s, "event", 5) == 0 && s[5] >= '0' && s[5] <= '9';
}

static const char *kindStr (int k) {
    return k == KIND_KEYBOARD ? "keyboard" : k == KIND_MOUSE ? "mouse" : "-";
}

static void listDevices (void) {
    DIR *d = opendir("/sys/class/input");
    if (!d) {
        perror("/sys/class/input");
        return;
    }

    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isEventNode(e->d_name)) {
            continue;
        }

        char name[128];
        sysfsName(e->d_name, name, sizeof name);
        int k = classify(e->d_name);
        printf(
            "%-8s %-9s %s%s\n",
            e->d_name,
            kindStr(k),
            name,
            k && excluded(name) ? "  (excluded)" : "");
    }

    closedir(d);
}

static void removeDevice (Device *dv) {
    LogMsg("removed %s (%s)", dv->Node, dv->Name);

    // Keys it had down will never send their release; do it for them.
    uint8_t was[sizeof dv->Down];
    memcpy(was, dv->Down, sizeof was);
    memset(dv->Down, 0, sizeof dv->Down);
    releaseMissing(dv, was);

    epoll_ctl(s_epfd, EPOLL_CTL_DEL, dv->Fd, NULL);
    close(dv->Fd);
    dv->Fd = -1;
}

static void scanDevices (void) {
    DIR *d = opendir("/dev/input");
    if (!d) {
        perror("/dev/input");
        return;
    }

    struct dirent *e;
    while ((e = readdir(d))) {
        if (isEventNode(e->d_name)) {
            addDevice(e->d_name);
        }
    }

    closedir(d);
}

// sysfs capability files are hex longs, most significant word first.
static int sysfsBit (const char *node, const char *cap, int bit) {
    char path[256], buf[1024];
    snprintf(path, sizeof path, "/sys/class/input/%s/device/capabilities/%s", node, cap);
    FILE *f = fopen(path, "re");
    if (!f) {
        return 0;
    }
    if (!fgets(buf, sizeof buf, f)) {
        buf[0] = 0;
    }
    fclose(f);

    unsigned long words[64];
    int n = 0;
    for (char *tok = strtok(buf, " \n"); tok && n < 64; tok = strtok(NULL, " \n")) {
        words[n++] = strtoul(tok, NULL, 16);
    }

    int bpl = (int)(8 * sizeof(unsigned long));
    int idx = bit / bpl;
    if (idx >= n) {
        return 0;
    }
    return (words[n - 1 - idx] >> (bit % bpl)) & 1;
}

static void sysfsName (const char *node, char *out, size_t outsz) {
    char path[256];
    snprintf(path, sizeof path, "/sys/class/input/%s/device/name", node);
    FILE *f = fopen(path, "re");
    out[0] = 0;
    if (f) {
        if (fgets(out, (int)outsz, f)) {
            out[strcspn(out, "\n")] = 0;
        }
        fclose(f);
    }
}

// ---------------------------------------------------------------- event loop

// Route one epoll event to its handler. A handler that ran earlier in the same
// batch may have closed the fd this event is for, so check it is still open.
static void dispatchEvent (uint32_t tag, int inotifyFd) {
    if (tag == TAG_LISTEN) {
        handleListen();
        return;
    }
    if (tag == TAG_INOTIFY) {
        handleInotify(inotifyFd);
        return;
    }

    if (tag == TAG_CLIENT) {
        if (s_client->Fd >= 0) {
            handleClient();
        }
        return;
    }
    if (tag == TAG_PENDING) {
        if (s_pend->Fd >= 0) {
            handlePending();
        }
        return;
    }
    if (tag == TAG_CLIP) {
        if (s_clip_fd >= 0) {
            handleClip();
        }
        return;
    }

    if (tag < TAG_DEV || tag >= TAG_DEV + MAX_DEVS) {
        return;
    }
    if (s_devs[tag - TAG_DEV].Fd >= 0) {
        handleDevice((int)(tag - TAG_DEV));
    }
}

// ---------------------------------------------------------------- input

// Queue one event for the client; a SYN_REPORT sends the frame.
static void emit (Device *dv, uint16_t type, uint16_t code, int32_t value) {
    if (type != EV_SYN && dv->NFrame == FRAME_EVENTS - 1) {
        // Oversized frame: end it here and carry on in a new one.
        dv->Frame[dv->NFrame++] = (WireEvent){EV_SYN, SYN_REPORT, 0};
        flushFrame(dv);
        if (s_state != REMOTE) {
            return; // sending failed
        }
    }

    dv->Frame[dv->NFrame++] = (WireEvent){type, code, value};
    if (type == EV_SYN) {
        flushFrame(dv);
    }
}

static void flushFrame (Device *dv) {
    if (dv->NFrame == 0) {
        return;
    }

    if (s_state == REMOTE && s_client_ok) {
        uint8_t buf[FRAME_EVENTS * WIRE_EVENT_SIZE];
        for (int i = 0; i < dv->NFrame; i++) {
            WireEventPut(buf + i * WIRE_EVENT_SIZE, &dv->Frame[i]);
        }

        // NFrame > 0 here, so the loop above filled buf.
        // cppcheck-suppress uninitvar
        if (ConnSend(s_client, MSG_INPUT, buf, (size_t)dv->NFrame * WIRE_EVENT_SIZE) < 0) {
            dropClient("send failed");
        }
    }

    dv->NFrame = 0;
}

static void handleDevice (int slot) {
    Device *dv = &s_devs[slot];
    struct input_event ies[64];

    for (;;) {
        ssize_t n = read(dv->Fd, ies, sizeof ies);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                break;
            }
            removeDevice(dv); // ENODEV: unplugged
            return;
        }
        if (n == 0) {
            break;
        }

        for (size_t i = 0; i < (size_t)n / sizeof ies[0]; i++) {
            handleEvent(dv, &ies[i]);
            if (dv->Fd < 0) {
                return;
            }
        }
    }

    if (s_state == PENDING && !anyHeld()) {
        goRemote();
    }
}

static void handleEvent (Device *dv, const struct input_event *ie) {
    if (ie->type == EV_SYN && ie->code == SYN_DROPPED) {
        dv->Dropped = 1;
        dv->NFrame = 0;
        return;
    }
    if (dv->Dropped) {
        resyncAfterDrop(dv, ie);
        return;
    }

    if (ie->type == EV_KEY && ie->code < KEY_CNT) {
        if (ie->value) {
            dv->Down[ie->code / 8] |= (uint8_t)(1 << (ie->code % 8));
        } else {
            dv->Down[ie->code / 8] &= (uint8_t)~(1 << (ie->code % 8));
        }

        if (ie->value == 1 && handleHotkey(ie->code)) {
            return;
        }
    }

    if (s_state != REMOTE) {
        return;
    }

    int keep =
        ie->type == EV_KEY || ie->type == EV_REL || (ie->type == EV_SYN && ie->code == SYN_REPORT);
    if (!keep) {
        return;
    }
    emit(dv, ie->type, ie->code, ie->value);
}

// Ctrl+Alt+Left/Right, called on a key press. Returns 1 if the key was the
// hotkey and has been acted on.
static int handleHotkey (int code) {
    if (!hotkeyMods()) {
        return 0;
    }

    if (code == KEY_LEFT && s_state != LOCAL) {
        goLocal("hotkey");
        return 1;
    }
    if (code != KEY_RIGHT || s_state != LOCAL) {
        return 0;
    }

    if (s_client_ok) {
        s_state = PENDING; // grab once Ctrl/Alt/Right are released
    } else {
        LogMsg("hotkey pressed but no client is connected");
    }
    return 1;
}

// Send releases for keys that were down in `was` but aren't now: after the
// kernel dropped events, or when a device goes away. Otherwise they stay held
// on the client.
static void releaseMissing (Device *dv, const uint8_t *was) {
    int any = 0;
    for (int code = 0; code < KEY_CNT && s_state == REMOTE; code++) {
        uint8_t bit = (uint8_t)(1 << (code % 8));
        if ((was[code / 8] & bit) && !(dv->Down[code / 8] & bit)) {
            emit(dv, EV_KEY, (uint16_t)code, 0);
            any = 1;
        }
    }

    if (any && s_state == REMOTE) {
        emit(dv, EV_SYN, SYN_REPORT, 0);
    }
}

// After SYN_DROPPED, events are discarded until the next SYN_REPORT. Then the
// key state is read back from the kernel, and keys released meanwhile are
// released on the client too.
static void resyncAfterDrop (Device *dv, const struct input_event *ie) {
    if (ie->type != EV_SYN || ie->code != SYN_REPORT) {
        return;
    }

    dv->Dropped = 0;
    uint8_t was[sizeof dv->Down];
    memcpy(was, dv->Down, sizeof was);
    memset(dv->Down, 0, sizeof dv->Down);
    ioctl(dv->Fd, EVIOCGKEY(sizeof dv->Down), dv->Down);

    if (s_state == REMOTE) {
        releaseMissing(dv, was);
    }
}

// ---------------------------------------------------------------- key state

static int anyHeld (void) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].Fd < 0) {
            continue;
        }
        for (size_t b = 0; b < sizeof s_devs[i].Down; b++) {
            if (s_devs[i].Down[b]) {
                return 1;
            }
        }
    }
    return 0;
}

static int held (int code) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].Fd >= 0 && (s_devs[i].Down[code / 8] >> (code % 8) & 1)) {
            return 1;
        }
    }
    return 0;
}

static int hotkeyMods (void) {
    return (held(KEY_LEFTCTRL) || held(KEY_RIGHTCTRL)) && (held(KEY_LEFTALT) || held(KEY_RIGHTALT));
}

// ---------------------------------------------------------------- network

static void dropClient (const char *why) {
    if (s_client->Fd < 0) {
        return;
    }

    LogMsg("client disconnected (%s)", why);
    goLocal("client gone");
    epoll_ctl(s_epfd, EPOLL_CTL_DEL, s_client->Fd, NULL);
    ConnClose(s_client);
    s_client_ok = 0;
}

static void dropPending (void) {
    epoll_ctl(s_epfd, EPOLL_CTL_DEL, s_pend->Fd, NULL);
    ConnClose(s_pend);
}

static void handleClient (void) {
    if (ConnFill(s_client) < 0) {
        dropClient("closed");
        return;
    }

    uint8_t type;
    const uint8_t *body;
    size_t len;
    int r;
    while ((r = ConnNext(s_client, &type, &body, &len)) == 1) {
        // PING and any message type newer than this server are ignored.
        if (type == MSG_CLIPBOARD) {
            if (s_verbose) {
                LogMsg("clipboard <- client (%zu bytes)", len);
            }
            clipSet(body, len);
        }

        if (s_client->Fd < 0) {
            return;
        }
    }

    if (r < 0) {
        dropClient("bad frame");
    }
}

// A new connection is handshaked on its own, without blocking the event loop.
// Only once it proves it holds the key does it replace the current client, so
// anyone who can reach the port but lacks the key can't knock the client off.
static void handleListen (void) {
    int fd = accept4(s_listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        return;
    }

    // A real client finishes in one round trip, so a newer attempt replaces
    // an older one still pending.
    if (s_pend->Fd >= 0) {
        dropPending();
    }
    if (ConnHsBegin(s_pend, fd, s_psk, 1) < 0) {
        return;
    }

    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = TAG_PENDING};
    epoll_ctl(s_epfd, EPOLL_CTL_ADD, s_pend->Fd, &ev);
}

static void handlePending (void) {
    int r = ConnHsStep(s_pend);
    if (r == 0) {
        return;
    }
    if (r < 0) {
        dropPending();
        return;
    }

    if (s_client->Fd >= 0) {
        dropClient("replaced by new connection");
    }

    Conn *t = s_client;
    s_client = s_pend;
    s_pend = t;
    s_client_ok = 1;

    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = TAG_CLIENT};
    epoll_ctl(s_epfd, EPOLL_CTL_MOD, s_client->Fd, &ev);
    LogMsg("client connected; press Ctrl+Alt+Right to switch to it");
    handleClient(); // anything that arrived right behind the HELLO
}

// ---------------------------------------------------------------- pointer scale

// How far the local cursor moves per mouse count, as a fraction of the widest
// screen, so the client can match it on its own display. COSMIC only: reads
// the libinput speed from its config and screen sizes from cosmic-randr.
// Returns 0 when unknown (not COSMIC, or acceleration is on, so there is no
// single factor).
static double pointerFraction (void) {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char path[512];
    if (xdg && *xdg) {
        snprintf(path, sizeof path, "%s/cosmic/com.system76.CosmicComp/v1/input_default", xdg);
    } else if (home) {
        snprintf(
            path, sizeof path, "%s/.config/cosmic/com.system76.CosmicComp/v1/input_default", home);
    } else {
        return 0;
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }

    char line[256];
    int flat = 0;
    double speed = 0;
    while (fgets(line, sizeof line, f)) {
        char *s;
        if (strstr(line, "profile:") && strstr(line, "Flat")) {
            flat = 1;
        }
        if ((s = strstr(line, "speed:"))) {
            speed = atof(s + 6);
        }
    }

    fclose(f);
    if (!flat) {
        return 0;
    }

    // libinput's flat profile: logical pixels = counts * (1 + speed).
    double factor = 1 + speed;
    if (factor < 0.005) {
        factor = 0.005;
    }

    static char out[16384];
    char *argv[] = {"cosmic-randr", "list", "--kdl", NULL};
    if (runCapture(argv, out, sizeof out, 1.0) < 0) {
        return 0;
    }

    double widest = 0, scale = 1;
    int enabled = 0, rotated = 0, w = 0, h = 0;
    char *save = NULL;
    for (char *ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *s = ln;
        while (*s == ' ') {
            s++;
        }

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
            if (lw > widest) {
                widest = lw;
            }
        }
    }
    return widest > 0 ? factor / widest : 0;
}

// Run argv with its stdout captured into buf (NUL-terminated, truncated to fit),
// killing it after timeout seconds. Returns the length, or -1 if it couldn't run
// or timed out.
static long runCapture (char *const argv[], char *buf, size_t cap, double timeout) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) {
        return -1;
    }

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
    if (pid < 0) {
        close(p[0]);
        return -1;
    }

    long n = 0;
    double deadline = NowSec() + timeout;
    for (;;) {
        double left = deadline - NowSec();
        struct pollfd pf = {.fd = p[0], .events = POLLIN};
        int r = left > 0 ? poll(&pf, 1, (int)(left * 1000) + 1) : 0;
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            n = -1;
            break;
        } // timed out

        ssize_t got = read(p[0], buf + n, cap - 1 - (size_t)n);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        n += got;
        if ((size_t)n == cap - 1) {
            break;
        }
    }

    close(p[0]);
    kill(pid, SIGKILL); // harmless if it already exited: it stays a zombie until reaped
    waitpid(pid, NULL, 0);
    if (n >= 0) {
        buf[n] = 0;
    }
    return n;
}

// ---------------------------------------------------------------- state changes

static void goLocal (const char *why) {
    if (s_state == REMOTE) {
        for (int i = 0; i < MAX_DEVS; i++) {
            if (s_devs[i].Fd >= 0) {
                grab(&s_devs[i], 0);
            }
        }

        if (s_client_ok) {
            ConnSend(s_client, MSG_LEAVE, NULL, 0);
        }
    }

    if (s_state != LOCAL) {
        LogMsg("input -> local (%s)", why);
    }

    s_state = LOCAL;
    for (int i = 0; i < MAX_DEVS; i++) {
        s_devs[i].NFrame = 0;
    }
}

static void goRemote (void) {
    // Measure first: once the devices are grabbed, nothing may block for long,
    // or the hotkey to switch back goes unread. Re-read on each switch so
    // changes to the speed or displays apply.
    double f = pointerFraction() * 1e9 + 0.5;
    uint32_t frac = f < 4e9 ? (uint32_t)f : 0;

    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].Fd < 0) {
            continue;
        }
        grab(&s_devs[i], 1);
        s_devs[i].NFrame = 0;
    }

    s_state = REMOTE;
    uint8_t body[4] = {frac, frac >> 8, frac >> 16, frac >> 24};
    if (ConnSend(s_client, MSG_ENTER, body, sizeof body) < 0) {
        dropClient("send failed"); // also takes input back
        return;
    }

    if (frac) {
        LogMsg("input -> client (pointer: %.1f%% of screen width per 100 counts)", frac / 1e5);
    } else {
        LogMsg("input -> client");
    }
}

// ---------------------------------------------------------------- main

static void usage (void) {
    fprintf(
        stderr,
        "usage: grabkvm-server [options]\n"
        "       grabkvm-server install [options]   start at login (systemd user service)\n"
        "       grabkvm-server uninstall\n"
        "       grabkvm-server restart\n"
        "       grabkvm-server version\n"
        "       grabkvm-server status [-f]         service state and log tail (-f: follow)\n"
        "  -p PORT    listen port (default %s)\n"
        "  -b ADDR    bind address (default all)\n"
        "  -K FILE    pre-shared key file (default %s)\n"
        "  -g         generate a new key file and exit\n"
        "  -x NAME    ignore input devices whose name contains NAME (repeatable)\n"
        "  -S         don't send clipboard entries a password manager marked as secret\n"
        "  -l         list input devices and exit\n"
        "  -v         verbose\n",
        GRABKVM_DEFAULT_PORT,
        PskDefaultPath());
}

int main (int argc, char **argv) {
    const char *port = GRABKVM_DEFAULT_PORT, *bindAddr = NULL, *keyfile = NULL;
    int list = 0, gen = 0, install = 0;

    if (argc > 1 && strcmp(argv[1], "version") == 0) {
        printf("grabkvm-server %s\n", VersionString());
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "uninstall") == 0) {
        return ServiceUninstall("grabkvm-server");
    }
    if (argc > 1 && strcmp(argv[1], "restart") == 0) {
        return ServiceRestart("grabkvm-server");
    }
    if (argc > 1 && strcmp(argv[1], "status") == 0) {
        return ServiceStatus("grabkvm-server", argc > 2 && strcmp(argv[2], "-f") == 0);
    }
    if (argc > 1 && strcmp(argv[1], "install") == 0) {
        install = 1;
        argc--;
        argv++;
    }

    int opt;
    while ((opt = getopt(argc, argv, "p:b:K:gx:lSvh")) != -1) {
        switch (opt) {
            case 'p':
                port = optarg;
                break;
            case 'b':
                bindAddr = optarg;
                break;
            case 'K':
                keyfile = optarg;
                break;
            case 'g':
                gen = 1;
                break;
            case 'x':
                addExclude(optarg);
                break;
            case 'l':
                list = 1;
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

    if (install && (gen || list)) {
        usage();
        return 2;
    }

    if (gen) {
        return PskGenerate(keyfile) < 0;
    }
    if (list) {
        listDevices();
        return 0;
    }

    uint8_t psk[32];
    if (PskLoad(keyfile, psk) < 0) {
        return 1;
    }
    if (install) {
        crypto_wipe(psk, sizeof psk);
        return ServiceInstall("grabkvm-server", argc - 1, argv + 1);
    }
    s_psk = psk;

    LogMsg("grabkvm-server %s", VersionString());

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    for (int i = 0; i < MAX_DEVS; i++) {
        s_devs[i].Fd = -1;
    }

    s_epfd = epoll_create1(EPOLL_CLOEXEC);
    s_listen_fd = TcpListen(bindAddr, port);
    if (s_listen_fd < 0) {
        return 1;
    }
    fcntl(s_listen_fd, F_SETFL, fcntl(s_listen_fd, F_GETFL) | O_NONBLOCK); // accept must not block
    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = TAG_LISTEN};
    epoll_ctl(s_epfd, EPOLL_CTL_ADD, s_listen_fd, &ev);

    int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino >= 0 && inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB) >= 0) {
        ev = (struct epoll_event){.events = EPOLLIN, .data.u32 = TAG_INOTIFY};
        epoll_ctl(s_epfd, EPOLL_CTL_ADD, ino, &ev);
    }

    scanDevices();
    int ndev = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        ndev += s_devs[i].Fd >= 0;
    }
    if (ndev == 0) {
        LogMsg("no usable input devices; is this user in the 'input' group? (see -l)");
    }

    clipStart();
    LogMsg("listening on port %s", port);

    for (;;) {
        struct epoll_event evs[16];
        int n = epoll_wait(s_epfd, evs, 16, 1000);
        if (n < 0 && errno != EINTR) {
            perror("epoll_wait");
            return 1;
        }

        for (int i = 0; i < n; i++) {
            dispatchEvent(evs[i].data.u32, ino);
        }

        if (s_client_ok && ConnKeepalive(s_client) < 0) {
            dropClient("timeout");
        }
        if (s_pend->Fd >= 0 && NowSec() > s_pend->HsDeadline) {
            LogMsg("handshake timed out");
            dropPending();
        }
        if (s_clip_fd < 0 && NowSec() >= s_clip_retry_at) {
            clipStart();
        }
    }
}
