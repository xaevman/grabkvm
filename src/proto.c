#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <monocypher.h>

#if defined(__linux__)
#include <sys/random.h>
#endif

#define HANDSHAKE_TIMEOUT 5.0
#define HELLO_MAX         256 // a HELLO frame longer than this is refused before decrypting
#define KEY_MSG           40  // magic + X25519 public key
#define SEND_TIMEOUT      2.0

static const uint8_t MAGIC[8] = {'G', 'R', 'A', 'B', 'K', 'V', 'M', 1};

static void derive (
    uint8_t out[32],
    const uint8_t psk[32],
    const char *label,
    const uint8_t shared[32],
    const uint8_t spub[32],
    const uint8_t cpub[32]);
static int hexVal (int c);
static int hsGotKey (Conn *c);
static void makeNonce (uint8_t nonce[24], uint64_t ctr);
static void setNonBlock (int fd, int on);
static void tuneSocket (int fd);
static int writeAll (int fd, const uint8_t *p, size_t n, double timeout);

// ---------------------------------------------------------------- connections

void ConnClose (Conn *c) {
    if (c->Fd >= 0) {
        close(c->Fd);
    }

    c->Fd = -1;
    crypto_wipe(c->TxKey, 32);
    crypto_wipe(c->RxKey, 32);
    crypto_wipe(c->Plain, sizeof c->Plain); // may hold clipboard text
    crypto_wipe(c->HsSecret, sizeof c->HsSecret);
    c->Hs = HS_DONE;
    c->InOff = c->InLen = 0;
}

int ConnFill (Conn *c) {
    size_t cap = FRAME_HDR + MSG_MAX;

    // Move what ConnNext left unconsumed (at most one partial frame, usually)
    // to the front. Once per fill rather than once per message.
    if (c->InOff > 0) {
        memmove(c->In, c->In + c->InOff, c->InLen - c->InOff);
        c->InLen -= c->InOff;
        c->InOff = 0;
    }

    for (;;) {
        if (c->InLen == cap) {
            return 0; // full; caller must drain with ConnNext
        }

        ssize_t r = recv(c->Fd, c->In + c->InLen, cap - c->InLen, 0);
        if (r > 0) {
            c->InLen += (size_t)r;
            c->LastRx = NowSec();
            continue;
        }

        if (r == 0) {
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
}

int ConnHandshake (Conn *c, int fd, const uint8_t psk[32], int isServer) {
    if (ConnHsBegin(c, fd, psk, isServer) < 0) {
        return -1;
    }

    for (;;) {
        double left = c->HsDeadline - NowSec();
        struct pollfd pf = {.fd = c->Fd, .events = POLLIN};
        int r = left > 0 ? poll(&pf, 1, (int)(left * 1000) + 1) : 0;
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            LogMsg("handshake timed out");
            break;
        }

        r = ConnHsStep(c);
        if (r == 1) {
            return 0;
        }
        if (r < 0) {
            break;
        }
    }

    ConnClose(c);
    return -1;
}

int ConnHsBegin (Conn *c, int fd, const uint8_t psk[32], int isServer) {
    // Reset everything but the (large) buffers.
    c->Fd = -1;
    c->Hs = HS_DONE;
    c->TxCtr = c->RxCtr = 0;
    c->InOff = c->InLen = 0;
    tuneSocket(fd);
    setNonBlock(fd, 1);

    RandomBytes(c->HsSecret, 32);
    crypto_x25519_public_key(c->HsPub, c->HsSecret);

    uint8_t mine[KEY_MSG];
    memcpy(mine, MAGIC, 8);
    memcpy(mine + 8, c->HsPub, 32);

    // 40 bytes on a fresh socket fit in the send buffer: this does not block.
    if (writeAll(fd, mine, sizeof mine, HANDSHAKE_TIMEOUT) < 0) {
        LogMsg("handshake I/O failed: %s", strerror(errno));
        crypto_wipe(c->HsSecret, 32);
        close(fd);
        return -1;
    }

    c->Fd = fd;
    c->Psk = psk;
    c->IsServer = isServer;
    c->Hs = HS_KEY;
    c->HsDeadline = NowSec() + HANDSHAKE_TIMEOUT;
    c->LastRx = c->LastTx = NowSec();
    return 0;
}

int ConnHsStep (Conn *c) {
    if (c->Fd < 0 || c->Hs == HS_DONE) {
        return -1;
    }

    if (ConnFill(c) < 0) {
        LogMsg("peer closed during handshake (wrong key?)");
        return -1;
    }

    if (c->Hs == HS_KEY) {
        if (c->InLen - c->InOff < KEY_MSG) {
            return 0;
        }
        if (hsGotKey(c) < 0) {
            return -1;
        }
    }

    // Wait for the peer's HELLO. A key mismatch shows up here as a MAC failure.
    if (c->InLen - c->InOff >= 4) {
        const uint8_t *f = c->In + c->InOff;
        uint32_t l = (uint32_t)f[0] << 24 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 8 | f[3];
        if (l > HELLO_MAX) {
            LogMsg("peer sent an oversized hello");
            return -1;
        }
    }

    uint8_t type;
    const uint8_t *body;
    size_t len;

    int got = ConnNext(c, &type, &body, &len);
    if (got < 0) {
        LogMsg("handshake failed: peer is using a different key");
        return -1;
    }
    if (got == 0) {
        return 0;
    }

    if (type != MSG_HELLO || len < 4 || body[0] != GRABKVM_PROTO_VERSION) {
        LogMsg("peer sent an unexpected hello (version mismatch?)");
        return -1;
    }

    c->Hs = HS_DONE;
    return 1;
}

int ConnKeepalive (Conn *c) {
    double t = NowSec();

    if (t - c->LastRx > PEER_TIMEOUT) {
        LogMsg("peer silent for %.0fs, dropping connection", t - c->LastRx);
        return -1;
    }

    if (t - c->LastTx >= PING_INTERVAL) {
        return ConnSend(c, MSG_PING, NULL, 0);
    }
    return 0;
}

int ConnNext (Conn *c, uint8_t *type, const uint8_t **body, size_t *len) {
    size_t avail = c->InLen - c->InOff;
    if (avail < FRAME_HDR) {
        return 0;
    }

    uint8_t *f = c->In + c->InOff;
    uint32_t l = (uint32_t)f[0] << 24 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 8 | f[3];
    if (l < 1 || l > MSG_MAX) {
        return -1;
    }
    if (avail < FRAME_HDR + l) {
        return 0;
    }

    uint8_t nonce[24];
    makeNonce(nonce, c->RxCtr);
    if (crypto_aead_unlock(c->Plain, f + 4, c->RxKey, nonce, f, 4, f + FRAME_HDR, l) != 0) {
        return -1;
    }
    c->RxCtr++;

    c->InOff += FRAME_HDR + l;
    if (c->InOff == c->InLen) {
        c->InOff = c->InLen = 0;
    }

    *type = c->Plain[0];
    *body = c->Plain + 1;
    *len = l - 1;
    return 1;
}

int ConnSend (Conn *c, uint8_t type, const void *body, size_t len) {
    if (c->Fd < 0 || len + 1 > MSG_MAX) {
        return -1;
    }

    uint32_t l = (uint32_t)(len + 1);
    uint8_t *f = c->Out;
    f[0] = (uint8_t)(l >> 24);
    f[1] = (uint8_t)(l >> 16);
    f[2] = (uint8_t)(l >> 8);
    f[3] = (uint8_t)l;

    uint8_t *ct = f + FRAME_HDR;
    ct[0] = type;
    if (len) {
        memcpy(ct + 1, body, len);
    }

    uint8_t nonce[24];
    makeNonce(nonce, c->TxCtr++);
    crypto_aead_lock(ct, f + 4, c->TxKey, nonce, f, 4, ct, l);

    if (writeAll(c->Fd, f, FRAME_HDR + l, SEND_TIMEOUT) < 0) {
        return -1;
    }

    c->LastTx = NowSec();
    return 0;
}

static void derive (
    uint8_t out[32],
    const uint8_t psk[32],
    const char *label,
    const uint8_t shared[32],
    const uint8_t spub[32],
    const uint8_t cpub[32]) {
    crypto_blake2b_ctx ctx;
    crypto_blake2b_keyed_init(&ctx, 32, psk, 32);
    crypto_blake2b_update(&ctx, (const uint8_t *)label, strlen(label));
    crypto_blake2b_update(&ctx, shared, 32);
    crypto_blake2b_update(&ctx, spub, 32);
    crypto_blake2b_update(&ctx, cpub, 32);
    crypto_blake2b_final(&ctx, out);
}

// Peer's key arrived: derive the session keys and send our HELLO.
static int hsGotKey (Conn *c) {
    const uint8_t *theirs = c->In + c->InOff;
    if (memcmp(theirs, MAGIC, 8) != 0) {
        LogMsg("peer is not speaking grabkvm protocol v%d", GRABKVM_PROTO_VERSION);
        return -1;
    }

    uint8_t shared[32];
    crypto_x25519(shared, c->HsSecret, theirs + 8);
    crypto_wipe(c->HsSecret, 32);

    static const uint8_t ZERO[32];
    if (crypto_verify32(shared, ZERO) == 0) {
        LogMsg("peer sent a degenerate public key");
        crypto_wipe(shared, 32);
        return -1;
    }

    const uint8_t *spub = c->IsServer ? c->HsPub : theirs + 8;
    const uint8_t *cpub = c->IsServer ? theirs + 8 : c->HsPub;
    uint8_t s2c[32], c2s[32];
    derive(s2c, c->Psk, "grabkvm v1 server->client", shared, spub, cpub);
    derive(c2s, c->Psk, "grabkvm v1 client->server", shared, spub, cpub);
    memcpy(c->TxKey, c->IsServer ? s2c : c2s, 32);
    memcpy(c->RxKey, c->IsServer ? c2s : s2c, 32);
    crypto_wipe(s2c, 32);
    crypto_wipe(c2s, 32);
    crypto_wipe(shared, 32);

    c->InOff += KEY_MSG;
    c->Hs = HS_HELLO;

    uint8_t hello[4] = {GRABKVM_PROTO_VERSION, 0, 0, 0};
    return ConnSend(c, MSG_HELLO, hello, sizeof hello);
}

static void makeNonce (uint8_t nonce[24], uint64_t ctr) {
    memset(nonce, 0, 24);
    for (int i = 0; i < 8; i++) {
        nonce[i] = (uint8_t)(ctr >> (8 * i));
    }
}

// ---------------------------------------------------------------- keys

const char *PskDefaultPath (void) {
    static char path[1024];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");

    if (xdg && *xdg) {
        snprintf(path, sizeof path, "%s/grabkvm/psk", xdg);
    } else {
        snprintf(path, sizeof path, "%s/.config/grabkvm/psk", home ? home : ".");
    }
    return path;
}

int PskGenerate (const char *path) {
    if (!path) {
        path = PskDefaultPath();
    }

    // Create parent directories (mode 700) as needed.
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = 0;
        if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
            LogMsg("mkdir %s: %s", dir, strerror(errno));
            return -1;
        }
        *p = '/';
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        LogMsg("cannot create %s: %s", path, strerror(errno));
        return -1;
    }

    uint8_t key[32];
    char hex[66];

    RandomBytes(key, sizeof key);
    for (int i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", key[i]);
    }
    hex[64] = '\n';
    hex[65] = 0;

    int ok = write(fd, hex, 65) == 65;
    close(fd);
    crypto_wipe(key, sizeof key);
    crypto_wipe(hex, sizeof hex);

    if (!ok) {
        LogMsg("writing %s failed", path);
        return -1;
    }
    LogMsg("wrote new key to %s; copy it to the other machine with the same 600 permissions", path);
    return 0;
}

int PskLoad (const char *path, uint8_t psk[32]) {
    if (!path) {
        path = PskDefaultPath();
    }

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        LogMsg("cannot open key %s: %s (create one with -g)", path, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) == 0 && (st.st_mode & 077)) {
        LogMsg("key %s is accessible by other users; run: chmod 600 %s", path, path);
        close(fd);
        return -1;
    }

    char buf[256];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 0) {
        n = 0;
    }
    buf[n] = 0;

    int nib = 0;
    for (char *p = buf; *p; p++) {
        if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            continue;
        }
        int v = hexVal(*p);
        if (v < 0 || nib >= 64) {
            nib = -1;
            break;
        }
        if (nib % 2 == 0) {
            psk[nib / 2] = (uint8_t)(v << 4);
        } else {
            psk[nib / 2] |= (uint8_t)v;
        }
        nib++;
    }

    crypto_wipe(buf, sizeof buf);
    if (nib != 64) {
        LogMsg("key %s must contain exactly 64 hex characters", path);
        crypto_wipe(psk, 32);
        return -1;
    }

    return 0;
}

static int hexVal (int c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// ---------------------------------------------------------------- sockets

int TcpConnect (const char *host, const char *port, double timeout) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res;
    int err = getaddrinfo(host, port, &hints, &res);
    if (err) {
        LogMsg("getaddrinfo %s:%s: %s", host, port, gai_strerror(err));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }

        fcntl(fd, F_SETFD, FD_CLOEXEC);
        setNonBlock(fd, 1);

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }

        if (errno == EINPROGRESS) {
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (poll(&p, 1, (int)(timeout * 1000)) == 1 &&
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                break;
            }
            if (soerr) {
                errno = soerr;
            } else {
                errno = ETIMEDOUT;
            }
        }

        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    if (fd >= 0) {
        tuneSocket(fd);
    }
    return fd;
}

int TcpListen (const char *bindAddr, const char *port) {
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *res;
    int err = getaddrinfo(bindAddr, port, &hints, &res);
    if (err) {
        LogMsg("getaddrinfo %s:%s: %s", bindAddr ? bindAddr : "*", port, gai_strerror(err));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }

        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 4) == 0) {
            break;
        }

        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    if (fd < 0) {
        LogMsg("cannot listen on port %s: %s", port, strerror(errno));
    } else {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
}

static void setNonBlock (int fd, int on) {
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
}

static void tuneSocket (int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

// Blocking-style I/O on a non-blocking socket, bounded by a deadline.
static int writeAll (int fd, const uint8_t *p, size_t n, double timeout) {
    double deadline = NowSec() + timeout;

    while (n > 0) {
#if defined(MSG_NOSIGNAL)
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, p, n, 0);
#endif

        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }

        if (w < 0 && errno == EINTR) {
            continue;
        }

        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            double left = deadline - NowSec();
            if (left <= 0) {
                errno = ETIMEDOUT;
                return -1;
            }
            struct pollfd pf = {.fd = fd, .events = POLLOUT};
            poll(&pf, 1, (int)(left * 1000) + 1);
            continue;
        }
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- utilities

void LogMsg (const char *fmt, ...) {
    char stamp[32];
    time_t t = time(NULL);
    strftime(stamp, sizeof stamp, "%H:%M:%S", localtime(&t));
    fprintf(stderr, "%s ", stamp);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

double NowSec (void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void RandomBytes (void *buf, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("getrandom");
            abort();
        }

        p += r;
        n -= (size_t)r;
    }
#endif
}

// ---------------------------------------------------------------- wire events

void WireEventGet (WireEvent *ev, const uint8_t *s) {
    ev->Type = (uint16_t)(s[0] | s[1] << 8);
    ev->Code = (uint16_t)(s[2] | s[3] << 8);
    ev->Value = (int32_t)((uint32_t)s[4] | (uint32_t)s[5] << 8 | (uint32_t)s[6] << 16 |
                          (uint32_t)s[7] << 24);
}

void WireEventPut (uint8_t *d, const WireEvent *ev) {
    uint32_t v = (uint32_t)ev->Value;

    d[0] = ev->Type & 0xff;
    d[1] = ev->Type >> 8;
    d[2] = ev->Code & 0xff;
    d[3] = ev->Code >> 8;
    d[4] = v & 0xff;
    d[5] = (v >> 8) & 0xff;
    d[6] = (v >> 16) & 0xff;
    d[7] = v >> 24;
}
