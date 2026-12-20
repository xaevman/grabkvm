#include "service.h"
#include "proto.h"

#include <errno.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern char **environ;

#if defined(__APPLE__)
#define LABEL_PREFIX "com.github.xaevman."
#endif

static int execArgv (char *const argv[]);
static const char *home (void);
static int mkdirs (const char *path);
static int run (char *const argv[]);
static int selfPath (char out[PATH_MAX]);
static int stablePath (const char *name, char out[PATH_MAX]);
#if defined(__APPLE__)
static void bootout (const char *name);
static void plistPath (const char *name, char out[PATH_MAX]);
static void xmlEscaped (FILE *f, const char *s);
#else
static void unitPath (const char *name, char out[PATH_MAX]);
static void unitQuoted (FILE *f, const char *s);
#endif

// ---------------------------------------------------------------- common

// Replace this process with argv (used to hand the terminal to a log viewer).
static int execArgv (char *const argv[]) {
    fflush(stdout);
    execvp(argv[0], argv);
    LogMsg("cannot run %s: %s", argv[0], strerror(errno));
    return 1;
}

static const char *home (void) {
    const char *h = getenv("HOME");
    return h && *h ? h : ".";
}

static int mkdirs (const char *path) {
    char dir[PATH_MAX + 2];
    snprintf(dir, sizeof dir, "%s/", path);

    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }

        *p = 0;
        if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
            LogMsg("mkdir %s: %s", dir, strerror(errno));
            return -1;
        }
        *p = '/';
    }

    return 0;
}

static int run (char *const argv[]) {
    pid_t pid;
    int err = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (err) {
        LogMsg("cannot run %s: %s", argv[0], strerror(err));
        return -1;
    }

    int status;
    pid_t r;
    while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
    }

    if (r < 0) {
        return -1;
    }

    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int selfPath (char out[PATH_MAX]) {
#if defined(__APPLE__)
    char raw[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, out)) {
        return -1;
    }
#else
    if (!realpath("/proc/self/exe", out)) {
        return -1;
    }
#endif
    return 0;
}

// Find the Nix profile path (a symlink that follows upgrades) for this binary.
static int stablePath (const char *name, char out[PATH_MAX]) {
    char self[PATH_MAX], cand[PATH_MAX], real[PATH_MAX];
    if (selfPath(self) < 0) {
        LogMsg("cannot determine this program's path");
        return -1;
    }

    const char *xdgState = getenv("XDG_STATE_HOME");
    char state[PATH_MAX];
    if (xdgState && *xdgState) {
        snprintf(state, sizeof state, "%s", xdgState);
    } else {
        snprintf(state, sizeof state, "%s/.local/state", home());
    }

    const char *fmts[] = {"%s/.nix-profile/bin/%s", "%s/nix/profile/bin/%s"};
    const char *bases[] = {home(), state};
    for (int i = 0; i < 2; i++) {
        snprintf(cand, sizeof cand, fmts[i], bases[i], name);
        if (realpath(cand, real) && strcmp(real, self) == 0) {
            snprintf(out, PATH_MAX, "%s", cand);
            return 0;
        }
    }

    LogMsg(
        "%s is not the copy in your Nix profile. Install it there first, then run\n"
        "install from the profile copy:\n"
        "  nix profile add github:xaevman/grabkvm\n"
        "  %s install ...",
        self,
        name);
    return -1;
}

#if defined(__APPLE__)
// ---------------------------------------------------------------- launchd

int ServiceInstall (const char *name, int argc, char **argv) {
    char exe[PATH_MAX], plist[PATH_MAX], logdir[PATH_MAX];
    if (stablePath(name, exe) < 0) {
        return 1;
    }

    plistPath(name, plist);
    snprintf(logdir, sizeof logdir, "%s/Library/Logs", home());
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/Library/LaunchAgents", home());
    if (mkdirs(dir) < 0 || mkdirs(logdir) < 0) {
        return 1;
    }

    FILE *f = fopen(plist, "w");
    if (!f) {
        LogMsg("cannot write %s: %s", plist, strerror(errno));
        return 1;
    }

    fprintf(
        f,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "  <key>Label</key><string>" LABEL_PREFIX "%s</string>\n"
        "  <key>ProgramArguments</key>\n  <array>\n    <string>",
        name);

    xmlEscaped(f, exe);
    fputs("</string>\n", f);
    for (int i = 0; i < argc; i++) {
        fputs("    <string>", f);
        xmlEscaped(f, argv[i]);
        fputs("</string>\n", f);
    }

    fprintf(
        f,
        "  </array>\n"
        "  <key>RunAtLoad</key><true/>\n"
        "  <key>KeepAlive</key><true/>\n"
        "  <key>ThrottleInterval</key><integer>5</integer>\n"
        "  <key>ProcessType</key><string>Interactive</string>\n"
        "  <key>LimitLoadToSessionType</key><string>Aqua</string>\n"
        "  <key>StandardErrorPath</key><string>%s/%s.log</string>\n"
        "</dict>\n</plist>\n",
        logdir,
        name);
    if (fclose(f) != 0) {
        LogMsg("writing %s failed", plist);
        return 1;
    }

    bootout(name);
    char domain[64];
    snprintf(domain, sizeof domain, "gui/%d", (int)getuid());
    char *bs[] = {"launchctl", "bootstrap", domain, plist, NULL};
    if (run(bs) != 0) {
        return 1;
    }

    LogMsg("installed %s; it starts at login and restarts if it exits", plist);
    LogMsg("log: %s/%s.log", logdir, name);
    LogMsg(
        "macOS needs Accessibility permission for %s itself (not your terminal): "
        "System Settings > Privacy & Security > Accessibility. After a Nix upgrade the "
        "binary changes, so remove and re-add it there.",
        exe);
    return 0;
}

int ServiceRestart (const char *name) {
    char target[256];
    snprintf(target, sizeof target, "gui/%d/" LABEL_PREFIX "%s", (int)getuid(), name);
    char *kick[] = {"launchctl", "kickstart", "-k", target, NULL};
    if (run(kick) != 0) {
        LogMsg("restart failed; is it installed? (%s install ...)", name);
        return 1;
    }

    LogMsg("restarted %s", name);
    return 0;
}

int ServiceStatus (const char *name, int follow) {
    char label[128], log[PATH_MAX];
    snprintf(label, sizeof label, LABEL_PREFIX "%s", name);
    snprintf(log, sizeof log, "%s/Library/Logs/%s.log", home(), name);

    char *list[] = {"launchctl", "list", label, NULL};
    if (run(list) != 0) {
        printf("%s is not loaded (run: %s install ...)\n", label, name);
    }

    printf("\n==> %s <==\n", log);
    char *tailOnce[] = {"tail", "-n", "20", log, NULL};
    char *tailFollow[] = {"tail", "-n", "20", "-F", log, NULL};
    return execArgv(follow ? tailFollow : tailOnce);
}

int ServiceUninstall (const char *name) {
    char plist[PATH_MAX];
    plistPath(name, plist);
    bootout(name);

    if (unlink(plist) < 0 && errno != ENOENT) {
        LogMsg("cannot remove %s: %s", plist, strerror(errno));
        return 1;
    }

    LogMsg("removed %s", plist);
    return 0;
}

static void bootout (const char *name) {
    char target[256];
    snprintf(target, sizeof target, "gui/%d/" LABEL_PREFIX "%s", (int)getuid(), name);
    char *argv[] = {"launchctl", "bootout", target, NULL};
    run(argv); // fails harmlessly if it isn't loaded
}

static void plistPath (const char *name, char out[PATH_MAX]) {
    snprintf(out, PATH_MAX, "%s/Library/LaunchAgents/" LABEL_PREFIX "%s.plist", home(), name);
}

static void xmlEscaped (FILE *f, const char *s) {
    for (; *s; s++) {
        switch (*s) {
            case '&':
                fputs("&amp;", f);
                break;
            case '<':
                fputs("&lt;", f);
                break;
            case '>':
                fputs("&gt;", f);
                break;
            default:
                fputc(*s, f);
        }
    }
}

#else
// ---------------------------------------------------------------- systemd

int ServiceInstall (const char *name, int argc, char **argv) {
    char exe[PATH_MAX], unit[PATH_MAX], dir[PATH_MAX];
    if (stablePath(name, exe) < 0) {
        return 1;
    }

    unitPath(name, unit);
    snprintf(dir, sizeof dir, "%s", unit);
    *strrchr(dir, '/') = 0;
    if (mkdirs(dir) < 0) {
        return 1;
    }

    FILE *f = fopen(unit, "w");
    if (!f) {
        LogMsg("cannot write %s: %s", unit, strerror(errno));
        return 1;
    }

    fprintf(
        f,
        "[Unit]\n"
        "Description=grabkvm: %s\n"
        "PartOf=graphical-session.target\n"
        "After=graphical-session.target\n"
        "\n"
        "[Service]\n"
        "ExecStart=",
        name);

    unitQuoted(f, exe);
    for (int i = 0; i < argc; i++) {
        fputc(' ', f);
        unitQuoted(f, argv[i]);
    }

    fputs(
        "\n"
        "Restart=always\n"
        "RestartSec=3\n"
        "\n"
        "[Install]\n"
        "WantedBy=graphical-session.target\n",
        f);
    if (fclose(f) != 0) {
        LogMsg("writing %s failed", unit);
        return 1;
    }

    char svc[128];
    snprintf(svc, sizeof svc, "%s.service", name);
    char *reload[] = {"systemctl", "--user", "daemon-reload", NULL};
    char *enable[] = {"systemctl", "--user", "enable", svc, NULL};
    char *restart[] = {"systemctl", "--user", "restart", svc, NULL};
    if (run(reload) != 0 || run(enable) != 0 || run(restart) != 0) {
        return 1;
    }

    LogMsg("installed %s; it starts with your desktop session", unit);
    LogMsg("log: journalctl --user -u %s -f", name);
    return 0;
}

int ServiceRestart (const char *name) {
    char svc[128];
    snprintf(svc, sizeof svc, "%s.service", name);
    char *restart[] = {"systemctl", "--user", "restart", svc, NULL};
    if (run(restart) != 0) {
        return 1;
    }

    LogMsg("restarted %s", name);
    return 0;
}

int ServiceStatus (const char *name, int follow) {
    char svc[128];
    snprintf(svc, sizeof svc, "%s.service", name);

    if (!follow) {
        char *status[] = {"systemctl", "--user", "status", "--no-pager", "-n", "20", svc, NULL};
        return execArgv(status);
    }

    char *status[] = {"systemctl", "--user", "status", "--no-pager", "-n", "0", svc, NULL};
    run(status);

    char *journal[] = {"journalctl", "--user", "-u", svc, "-n", "20", "-f", NULL};
    return execArgv(journal);
}

int ServiceUninstall (const char *name) {
    char unit[PATH_MAX], svc[128];
    unitPath(name, unit);
    snprintf(svc, sizeof svc, "%s.service", name);

    char *disable[] = {"systemctl", "--user", "disable", "--now", svc, NULL};
    run(disable); // fine if it was never installed

    if (unlink(unit) < 0 && errno != ENOENT) {
        LogMsg("cannot remove %s: %s", unit, strerror(errno));
        return 1;
    }

    char *reload[] = {"systemctl", "--user", "daemon-reload", NULL};
    run(reload);
    LogMsg("removed %s", unit);
    return 0;
}

static void unitPath (const char *name, char out[PATH_MAX]) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, PATH_MAX, "%s/systemd/user/%s.service", xdg, name);
    } else {
        snprintf(out, PATH_MAX, "%s/.config/systemd/user/%s.service", home(), name);
    }
}

// Quote one ExecStart word: "..." with C escapes, and % / $ doubled. Control
// characters become \xHH so a newline can't start a new line of the unit.
static void unitQuoted (FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch < 0x20 || ch == 0x7f) {
            fprintf(f, "\\x%02x", ch);
            continue;
        }

        if (ch == '"' || ch == '\\') {
            fputc('\\', f);
        }
        if (ch == '%' || ch == '$') {
            fputc(ch, f);
        }
        fputc(ch, f);
    }
    fputc('"', f);
}
#endif
