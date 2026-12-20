// grabkvm-dump: a test client that prints what the server sends.
// Command on stdin:   clip <text>      send clipboard text
#include "proto.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void printClipboard (const uint8_t *body, size_t len);
static void printInput (const uint8_t *body, size_t len);
static void printMessage (uint8_t type, const uint8_t *body, size_t len);
static int readServer (Conn *c);
static int readStdin (Conn *c);
static void usage (void);

// ---------------------------------------------------------------- input

// Handle everything the server has sent so far. Returns -1 once the connection
// is unusable.
static int readServer (Conn *c) {
    if (ConnFill(c) < 0) {
        LogMsg("server closed");
        return -1;
    }

    uint8_t type;
    const uint8_t *body;
    size_t len;
    int r;
    while ((r = ConnNext(c, &type, &body, &len)) == 1) {
        printMessage(type, body, len);
    }

    if (r < 0) {
        LogMsg("bad frame from server");
        return -1;
    }
    return 0;
}

// Read one command line from stdin. Returns -1 at end of input.
static int readStdin (Conn *c) {
    char line[4096];
    if (!fgets(line, sizeof line, stdin)) {
        return -1;
    }

    line[strcspn(line, "\n")] = 0;
    if (strncmp(line, "clip ", 5) == 0) {
        ConnSend(c, MSG_CLIPBOARD, line + 5, strlen(line + 5));
    }
    return 0;
}

// ---------------------------------------------------------------- output

// Show control characters as '?' so the text can't drive the terminal.
static void printClipboard (const uint8_t *body, size_t len) {
    fputs("CLIPBOARD ", stdout);
    for (size_t i = 0; i < len; i++) {
        int ch = body[i];
        if ((ch < 0x20 && ch != '\n' && ch != '\t') || ch == 0x7f) {
            ch = '?';
        }
        putchar(ch);
    }
    putchar('\n');
}

static void printInput (const uint8_t *body, size_t len) {
    for (size_t i = 0; i + WIRE_EVENT_SIZE <= len; i += WIRE_EVENT_SIZE) {
        WireEvent ev;
        WireEventGet(&ev, body + i);
        if (ev.Type == 0) {
            continue; // SYN_REPORT
        }
        printf("input type=%u code=%u value=%d\n", ev.Type, ev.Code, ev.Value);
    }
}

static void printMessage (uint8_t type, const uint8_t *body, size_t len) {
    if (type == MSG_INPUT) {
        printInput(body, len);
    } else if (type == MSG_ENTER) {
        printf("ENTER\n");
    } else if (type == MSG_LEAVE) {
        printf("LEAVE\n");
    } else if (type == MSG_CLIPBOARD) {
        printClipboard(body, len);
    }
    fflush(stdout);
}

// ---------------------------------------------------------------- main

static void usage (void) {
    fprintf(stderr, "usage: grabkvm-dump [-p PORT] [-K KEYFILE] HOST\n");
}

int main (int argc, char **argv) {
    const char *port = GRABKVM_DEFAULT_PORT, *keyfile = NULL;

    int opt;
    while ((opt = getopt(argc, argv, "p:K:h")) != -1) {
        switch (opt) {
            case 'p':
                port = optarg;
                break;
            case 'K':
                keyfile = optarg;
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

    uint8_t psk[32];
    if (PskLoad(keyfile, psk) < 0) {
        return 1;
    }

    int fd = TcpConnect(argv[optind], port, 5.0);
    if (fd < 0) {
        LogMsg("connect: %s", strerror(errno));
        return 1;
    }

    static Conn c;
    if (ConnHandshake(&c, fd, psk, 0) < 0) {
        return 1;
    }
    LogMsg("connected");

    // Unbuffered, so each fgets takes one line and poll still sees the rest.
    setvbuf(stdin, NULL, _IONBF, 0);

    for (;;) {
        struct pollfd p[2] = {{.fd = c.Fd, .events = POLLIN}, {.fd = 0, .events = POLLIN}};
        poll(p, 2, 1000);

        // POLLHUP alone means end of input.
        if ((p[1].revents & (POLLIN | POLLHUP)) && readStdin(&c) < 0) {
            break;
        }
        if ((p[0].revents & (POLLIN | POLLHUP | POLLERR)) && readServer(&c) < 0) {
            return 1;
        }

        if (ConnKeepalive(&c) < 0) {
            return 1;
        }
    }

    ConnClose(&c);
    return 0;
}
