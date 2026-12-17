// Shared wire protocol, crypto and helpers for grabkvm server and clients.
//
// Connection setup (both sides send first, then read):
//   magic "GRABKVM\1" (8) || ephemeral X25519 public key (32)
// Session keys:
//   shared = X25519(my_secret, peer_public)
//   key_dir = BLAKE2b-256(key = PSK, label_dir || shared || server_pub || client_pub)
// Every message after that is a frame:
//   u32 BE length L || 16-byte MAC || L bytes XChaCha20-Poly1305 ciphertext
// with the length header as associated data and a per-direction counter nonce.
// The first frame each way is MSG_HELLO; decrypting it proves the peer holds the PSK.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define GRABKVM_PROTO_VERSION 1
#define GRABKVM_DEFAULT_PORT  "24842"

#define CLIP_MAX       (1u << 20)          // largest clipboard text we sync
#define MSG_MAX        (1 + CLIP_MAX)      // type byte + body
#define FRAME_HDR      (4 + 16)

#define PING_INTERVAL  5.0                 // seconds between pings
#define PEER_TIMEOUT   15.0                // drop the peer after this much silence

enum {
    MSG_HELLO     = 1, // u32 LE protocol version
    MSG_INPUT     = 2, // server->client: n * wire_event, ends with a SYN_REPORT
    MSG_ENTER     = 3, // server->client: input now belongs to the client; optional
                       // u32 LE: server cursor travel per mouse count, in billionths
                       // of its screen width (0 = unknown)
    MSG_LEAVE     = 4, // server->client: input taken back (hotkey), release everything
    MSG_CLIPBOARD = 5, // either way: UTF-8 text
    MSG_PING      = 6, // either way: keepalive, no body
};

// One evdev event as sent on the wire (8 bytes, little endian).
typedef struct {
    uint16_t type;
    uint16_t code;
    int32_t  value;
} wire_event;

#define WIRE_EVENT_SIZE 8
void wire_event_put(uint8_t *dst, const wire_event *ev);
void wire_event_get(wire_event *ev, const uint8_t *src);

// One connection, buffers included (~3 MB, so keep it static, not on the stack).
// The client has one; the server has two (the second for a connection still
// proving it holds the key), so nothing is allocated per connection.
typedef struct {
    int      fd;
    int      hs;                   // handshake phase (HS_*), HS_DONE once authenticated
    int      is_server;
    const uint8_t *psk;
    uint8_t  hs_secret[32], hs_pub[32];
    double   hs_deadline;
    uint8_t  tx_key[32], rx_key[32];
    uint64_t tx_ctr, rx_ctr;
    size_t   in_off, in_len;       // unconsumed bytes are in[in_off .. in_len)
    double   last_rx, last_tx;
    uint8_t  in[FRAME_HDR + MSG_MAX];  // raw bytes received but not yet consumed
    uint8_t  plain[MSG_MAX];           // last decrypted message
    uint8_t  out[FRAME_HDR + MSG_MAX]; // frame being sent
} conn_t;

// Load a 32-byte pre-shared key stored as 64 hex characters.
// path may be NULL for the default ($XDG_CONFIG_HOME or ~/.config)/grabkvm/psk.
// Refuses files readable by group or others.
int  psk_load(const char *path, uint8_t psk[32]);
// Write a fresh key to path (or the default), failing if it already exists.
int  psk_generate(const char *path);
const char *psk_default_path(void);

void random_bytes(void *buf, size_t n);
double now_sec(void);
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

int  tcp_listen(const char *bind_addr, const char *port);
int  tcp_connect(const char *host, const char *port, double timeout);

enum { HS_DONE = 0, HS_KEY, HS_HELLO };

// Non-blocking handshake. conn_hs_begin takes ownership of fd (closing it on
// failure) and sends our key. Then call conn_hs_step whenever fd is readable:
// it returns 1 once the peer has proven it holds the PSK, 0 while more bytes are
// needed, -1 on failure (call conn_close). Give up after c->hs_deadline.
int  conn_hs_begin(conn_t *c, int fd, const uint8_t psk[32], int is_server);
int  conn_hs_step(conn_t *c);
// Blocking wrapper around the two above, for the clients. Takes ownership of
// fd; returns 0 on success, -1 (with fd closed) on failure.
int  conn_handshake(conn_t *c, int fd, const uint8_t psk[32], int is_server);
int  conn_send(conn_t *c, uint8_t type, const void *body, size_t len);
// Read whatever is available. Returns -1 when the peer closed or errored.
int  conn_fill(conn_t *c);
// Pop the next complete message. Returns 1 with *body valid until the next call,
// 0 if more bytes are needed, -1 on a protocol or authentication error.
int  conn_next(conn_t *c, uint8_t *type, const uint8_t **body, size_t *len);
void conn_close(conn_t *c);
// Send a ping if due; returns -1 if the peer has gone quiet for too long.
int  conn_keepalive(conn_t *c);
