// grabkvm-dump: a test client that prints what the server sends.
// Command on stdin:   clip <text>      send clipboard text
#include "proto.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *port = GRABKVM_DEFAULT_PORT, *keyfile = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "p:K:h")) != -1) {
        switch (opt) {
        case 'p': port = optarg; break;
        case 'K': keyfile = optarg; break;
        default:
            fprintf(stderr, "usage: grabkvm-dump [-p PORT] [-K KEYFILE] HOST\n");
            return 2;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: grabkvm-dump [-p PORT] [-K KEYFILE] HOST\n");
        return 2;
    }
    uint8_t psk[32];
    if (psk_load(keyfile, psk) < 0) return 1;

    int fd = tcp_connect(argv[optind], port, 5.0);
    if (fd < 0) { logmsg("connect: %s", strerror(errno)); return 1; }
    static conn_t c;
    if (conn_handshake(&c, fd, psk, 0) < 0) return 1;
    logmsg("connected");

    // Unbuffered, so each fgets takes one line and poll still sees the rest.
    setvbuf(stdin, NULL, _IONBF, 0);
    char line[4096];
    for (;;) {
        struct pollfd p[2] = { { .fd = c.fd, .events = POLLIN }, { .fd = 0, .events = POLLIN } };
        poll(p, 2, 1000);
        if (p[1].revents & (POLLIN | POLLHUP)) { // POLLHUP alone at end of input
            if (!fgets(line, sizeof line, stdin)) break;
            line[strcspn(line, "\n")] = 0;
            if (strncmp(line, "clip ", 5) == 0) conn_send(&c, MSG_CLIPBOARD, line + 5, strlen(line + 5));
        }
        if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (conn_fill(&c) < 0) { logmsg("server closed"); return 1; }
            uint8_t type;
            const uint8_t *body;
            size_t len;
            int r;
            while ((r = conn_next(&c, &type, &body, &len)) == 1) {
                if (type == MSG_INPUT) {
                    for (size_t i = 0; i + WIRE_EVENT_SIZE <= len; i += WIRE_EVENT_SIZE) {
                        wire_event ev;
                        wire_event_get(&ev, body + i);
                        if (ev.type == 0) continue; // SYN_REPORT
                        printf("input type=%u code=%u value=%d\n", ev.type, ev.code, ev.value);
                    }
                } else if (type == MSG_ENTER) printf("ENTER\n");
                else if (type == MSG_LEAVE) printf("LEAVE\n");
                else if (type == MSG_CLIPBOARD) {
                    // Show control characters as '?' so the text can't drive the terminal.
                    fputs("CLIPBOARD ", stdout);
                    for (size_t i = 0; i < len; i++) {
                        int ch = body[i];
                        if ((ch < 0x20 && ch != '\n' && ch != '\t') || ch == 0x7f) ch = '?';
                        putchar(ch);
                    }
                    putchar('\n');
                }
                fflush(stdout);
            }
            if (r < 0) { logmsg("bad frame from server"); return 1; }
        }
        if (conn_keepalive(&c) < 0) return 1;
    }
    conn_close(&c);
    return 0;
}
