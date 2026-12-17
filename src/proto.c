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

static const uint8_t MAGIC[8] = { 'G', 'R', 'A', 'B', 'K', 'V', 'M', 1 };
#define HANDSHAKE_TIMEOUT 5.0
#define SEND_TIMEOUT      2.0

// ---------------------------------------------------------------- misc

void random_bytes(void *buf, size_t n)
{
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("getrandom");
            abort();
        }
        p += r;
        n -= (size_t)r;
    }
#endif
}

double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void logmsg(const char *fmt, ...)
{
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

void wire_event_put(uint8_t *d, const wire_event *ev)
{
    uint32_t v = (uint32_t)ev->value;
    d[0] = ev->type & 0xff; d[1] = ev->type >> 8;
    d[2] = ev->code & 0xff; d[3] = ev->code >> 8;
    d[4] = v & 0xff; d[5] = (v >> 8) & 0xff; d[6] = (v >> 16) & 0xff; d[7] = v >> 24;
}

void wire_event_get(wire_event *ev, const uint8_t *s)
{
    ev->type  = (uint16_t)(s[0] | s[1] << 8);
    ev->code  = (uint16_t)(s[2] | s[3] << 8);
    ev->value = (int32_t)((uint32_t)s[4] | (uint32_t)s[5] << 8 | (uint32_t)s[6] << 16 | (uint32_t)s[7] << 24);
}

// ---------------------------------------------------------------- keys

const char *psk_default_path(void)
{
    static char path[1024];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && *xdg)
        snprintf(path, sizeof path, "%s/grabkvm/psk", xdg);
    else
        snprintf(path, sizeof path, "%s/.config/grabkvm/psk", home ? home : ".");
    return path;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int psk_load(const char *path, uint8_t psk[32])
{
    if (!path) path = psk_default_path();
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        logmsg("cannot open key %s: %s (create one with -g)", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && (st.st_mode & 077)) {
        logmsg("key %s is accessible by other users; run: chmod 600 %s", path, path);
        close(fd);
        return -1;
    }
    char buf[256];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;

    int nib = 0;
    for (char *p = buf; *p; p++) {
        if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') continue;
        int v = hexval(*p);
        if (v < 0 || nib >= 64) { nib = -1; break; }
        if (nib % 2 == 0) psk[nib / 2] = (uint8_t)(v << 4);
        else psk[nib / 2] |= (uint8_t)v;
        nib++;
    }
    crypto_wipe(buf, sizeof buf);
    if (nib != 64) {
        logmsg("key %s must contain exactly 64 hex characters", path);
        crypto_wipe(psk, 32);
        return -1;
    }
    return 0;
}

int psk_generate(const char *path)
{
    if (!path) path = psk_default_path();

    // Create parent directories (mode 700) as needed.
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
            logmsg("mkdir %s: %s", dir, strerror(errno));
            return -1;
        }
        *p = '/';
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        logmsg("cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    uint8_t key[32];
    char hex[66];
    random_bytes(key, sizeof key);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    hex[64] = '\n';
    hex[65] = 0;
    int ok = write(fd, hex, 65) == 65;
    close(fd);
    crypto_wipe(key, sizeof key);
    crypto_wipe(hex, sizeof hex);
    if (!ok) {
        logmsg("writing %s failed", path);
        return -1;
    }
    logmsg("wrote new key to %s; copy it to the other machine with the same 600 permissions", path);
    return 0;
}

// ---------------------------------------------------------------- sockets

static void tune_socket(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

static void set_nonblock(int fd, int on)
{
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
}

int tcp_listen(const char *bind_addr, const char *port)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE };
    struct addrinfo *res;
    int err = getaddrinfo(bind_addr, port, &hints, &res);
    if (err) {
        logmsg("getaddrinfo %s:%s: %s", bind_addr ? bind_addr : "*", port, gai_strerror(err));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 4) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) logmsg("cannot listen on port %s: %s", port, strerror(errno));
    else fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

int tcp_connect(const char *host, const char *port, double timeout)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res;
    int err = getaddrinfo(host, port, &hints, &res);
    if (err) {
        logmsg("getaddrinfo %s:%s: %s", host, port, gai_strerror(err));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        set_nonblock(fd, 1);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        if (errno == EINPROGRESS) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (poll(&p, 1, (int)(timeout * 1000)) == 1 &&
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0)
                break;
            if (soerr) errno = soerr;
            else errno = ETIMEDOUT;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) tune_socket(fd);
    return fd;
}

// Blocking-style I/O on a non-blocking socket, bounded by a deadline.
static int write_all(int fd, const uint8_t *p, size_t n, double timeout)
{
    double deadline = now_sec() + timeout;
    while (n > 0) {
#if defined(MSG_NOSIGNAL)
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, p, n, 0);
#endif
        if (w > 0) { p += w; n -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            double left = deadline - now_sec();
            if (left <= 0) { errno = ETIMEDOUT; return -1; }
            struct pollfd pf = { .fd = fd, .events = POLLOUT };
            poll(&pf, 1, (int)(left * 1000) + 1);
            continue;
        }
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- frames

static void make_nonce(uint8_t nonce[24], uint64_t ctr)
{
    memset(nonce, 0, 24);
    for (int i = 0; i < 8; i++) nonce[i] = (uint8_t)(ctr >> (8 * i));
}

static void derive(uint8_t out[32], const uint8_t psk[32], const char *label,
                   const uint8_t shared[32], const uint8_t spub[32], const uint8_t cpub[32])
{
    crypto_blake2b_ctx ctx;
    crypto_blake2b_keyed_init(&ctx, 32, psk, 32);
    crypto_blake2b_update(&ctx, (const uint8_t *)label, strlen(label));
    crypto_blake2b_update(&ctx, shared, 32);
    crypto_blake2b_update(&ctx, spub, 32);
    crypto_blake2b_update(&ctx, cpub, 32);
    crypto_blake2b_final(&ctx, out);
}

#define KEY_MSG    40  // magic + X25519 public key
#define HELLO_MAX  256 // a HELLO frame longer than this is refused before decrypting

int conn_hs_begin(conn_t *c, int fd, const uint8_t psk[32], int is_server)
{
    // Reset everything but the (large) buffers.
    c->fd = -1;
    c->hs = HS_DONE;
    c->tx_ctr = c->rx_ctr = 0;
    c->in_off = c->in_len = 0;
    tune_socket(fd);
    set_nonblock(fd, 1);

    random_bytes(c->hs_secret, 32);
    crypto_x25519_public_key(c->hs_pub, c->hs_secret);
    uint8_t mine[KEY_MSG];
    memcpy(mine, MAGIC, 8);
    memcpy(mine + 8, c->hs_pub, 32);
    // 40 bytes on a fresh socket fit in the send buffer: this does not block.
    if (write_all(fd, mine, sizeof mine, HANDSHAKE_TIMEOUT) < 0) {
        logmsg("handshake I/O failed: %s", strerror(errno));
        crypto_wipe(c->hs_secret, 32);
        close(fd);
        return -1;
    }
    c->fd = fd;
    c->psk = psk;
    c->is_server = is_server;
    c->hs = HS_KEY;
    c->hs_deadline = now_sec() + HANDSHAKE_TIMEOUT;
    c->last_rx = c->last_tx = now_sec();
    return 0;
}

// Peer's key arrived: derive the session keys and send our HELLO.
static int hs_got_key(conn_t *c)
{
    const uint8_t *theirs = c->in + c->in_off;
    if (memcmp(theirs, MAGIC, 8) != 0) {
        logmsg("peer is not speaking grabkvm protocol v%d", GRABKVM_PROTO_VERSION);
        return -1;
    }
    uint8_t shared[32];
    crypto_x25519(shared, c->hs_secret, theirs + 8);
    crypto_wipe(c->hs_secret, 32);
    static const uint8_t zero[32];
    if (crypto_verify32(shared, zero) == 0) {
        logmsg("peer sent a degenerate public key");
        crypto_wipe(shared, 32);
        return -1;
    }
    const uint8_t *spub = c->is_server ? c->hs_pub : theirs + 8;
    const uint8_t *cpub = c->is_server ? theirs + 8 : c->hs_pub;
    uint8_t s2c[32], c2s[32];
    derive(s2c, c->psk, "grabkvm v1 server->client", shared, spub, cpub);
    derive(c2s, c->psk, "grabkvm v1 client->server", shared, spub, cpub);
    memcpy(c->tx_key, c->is_server ? s2c : c2s, 32);
    memcpy(c->rx_key, c->is_server ? c2s : s2c, 32);
    crypto_wipe(s2c, 32);
    crypto_wipe(c2s, 32);
    crypto_wipe(shared, 32);

    c->in_off += KEY_MSG;
    c->hs = HS_HELLO;

    uint8_t hello[4] = { GRABKVM_PROTO_VERSION, 0, 0, 0 };
    return conn_send(c, MSG_HELLO, hello, sizeof hello);
}

int conn_hs_step(conn_t *c)
{
    if (c->fd < 0 || c->hs == HS_DONE) return -1;
    if (conn_fill(c) < 0) {
        logmsg("peer closed during handshake (wrong key?)");
        return -1;
    }
    if (c->hs == HS_KEY) {
        if (c->in_len - c->in_off < KEY_MSG) return 0;
        if (hs_got_key(c) < 0) return -1;
    }

    // Wait for the peer's HELLO. A key mismatch shows up here as a MAC failure.
    if (c->in_len - c->in_off >= 4) {
        const uint8_t *f = c->in + c->in_off;
        uint32_t L = (uint32_t)f[0] << 24 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 8 | f[3];
        if (L > HELLO_MAX) {
            logmsg("peer sent an oversized hello");
            return -1;
        }
    }
    uint8_t type;
    const uint8_t *body;
    size_t len;
    int got = conn_next(c, &type, &body, &len);
    if (got < 0) {
        logmsg("handshake failed: peer is using a different key");
        return -1;
    }
    if (got == 0) return 0;
    if (type != MSG_HELLO || len < 4 || body[0] != GRABKVM_PROTO_VERSION) {
        logmsg("peer sent an unexpected hello (version mismatch?)");
        return -1;
    }
    c->hs = HS_DONE;
    return 1;
}

int conn_handshake(conn_t *c, int fd, const uint8_t psk[32], int is_server)
{
    if (conn_hs_begin(c, fd, psk, is_server) < 0) return -1;
    for (;;) {
        double left = c->hs_deadline - now_sec();
        struct pollfd pf = { .fd = c->fd, .events = POLLIN };
        int r = left > 0 ? poll(&pf, 1, (int)(left * 1000) + 1) : 0;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            logmsg("handshake timed out");
            break;
        }
        r = conn_hs_step(c);
        if (r == 1) return 0;
        if (r < 0) break;
    }
    conn_close(c);
    return -1;
}

int conn_send(conn_t *c, uint8_t type, const void *body, size_t len)
{
    if (c->fd < 0 || len + 1 > MSG_MAX) return -1;
    uint32_t L = (uint32_t)(len + 1);
    uint8_t *f = c->out;
    f[0] = (uint8_t)(L >> 24); f[1] = (uint8_t)(L >> 16); f[2] = (uint8_t)(L >> 8); f[3] = (uint8_t)L;
    uint8_t *ct = f + FRAME_HDR;
    ct[0] = type;
    if (len) memcpy(ct + 1, body, len);
    uint8_t nonce[24];
    make_nonce(nonce, c->tx_ctr++);
    crypto_aead_lock(ct, f + 4, c->tx_key, nonce, f, 4, ct, L);
    if (write_all(c->fd, f, FRAME_HDR + L, SEND_TIMEOUT) < 0) return -1;
    c->last_tx = now_sec();
    return 0;
}

int conn_fill(conn_t *c)
{
    size_t cap = FRAME_HDR + MSG_MAX;
    // Move what conn_next left unconsumed (at most one partial frame, usually)
    // to the front. Once per fill rather than once per message.
    if (c->in_off > 0) {
        memmove(c->in, c->in + c->in_off, c->in_len - c->in_off);
        c->in_len -= c->in_off;
        c->in_off = 0;
    }
    for (;;) {
        if (c->in_len == cap) return 0; // full; caller must drain with conn_next
        ssize_t r = recv(c->fd, c->in + c->in_len, cap - c->in_len, 0);
        if (r > 0) {
            c->in_len += (size_t)r;
            c->last_rx = now_sec();
            continue;
        }
        if (r == 0) return -1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

int conn_next(conn_t *c, uint8_t *type, const uint8_t **body, size_t *len)
{
    size_t avail = c->in_len - c->in_off;
    if (avail < FRAME_HDR) return 0;
    uint8_t *f = c->in + c->in_off;
    uint32_t L = (uint32_t)f[0] << 24 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 8 | f[3];
    if (L < 1 || L > MSG_MAX) return -1;
    if (avail < FRAME_HDR + L) return 0;

    uint8_t nonce[24];
    make_nonce(nonce, c->rx_ctr);
    if (crypto_aead_unlock(c->plain, f + 4, c->rx_key, nonce, f, 4, f + FRAME_HDR, L) != 0)
        return -1;
    c->rx_ctr++;

    c->in_off += FRAME_HDR + L;
    if (c->in_off == c->in_len) c->in_off = c->in_len = 0;

    *type = c->plain[0];
    *body = c->plain + 1;
    *len = L - 1;
    return 1;
}

void conn_close(conn_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    crypto_wipe(c->tx_key, 32);
    crypto_wipe(c->rx_key, 32);
    crypto_wipe(c->plain, sizeof c->plain); // may hold clipboard text
    crypto_wipe(c->hs_secret, sizeof c->hs_secret);
    c->hs = HS_DONE;
    c->in_off = c->in_len = 0;
}

int conn_keepalive(conn_t *c)
{
    double t = now_sec();
    if (t - c->last_rx > PEER_TIMEOUT) {
        logmsg("peer silent for %.0fs, dropping connection", t - c->last_rx);
        return -1;
    }
    if (t - c->last_tx >= PING_INTERVAL) return conn_send(c, MSG_PING, NULL, 0);
    return 0;
}
