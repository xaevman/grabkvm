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

#define CLIP_MAX              (1u << 20) // largest clipboard text we sync
#define FRAME_HDR             (4 + 16)
#define GRABKVM_DEFAULT_PORT  "24842"
#define GRABKVM_PROTO_VERSION 1
#define MSG_MAX               (1 + CLIP_MAX) // type byte + body
#define PEER_TIMEOUT          15.0           // drop the peer after this much silence
#define PING_INTERVAL         5.0            // seconds between pings
#define WIRE_EVENT_SIZE       8

// Handshake phase of a Conn.
enum { HS_DONE = 0, HS_KEY, HS_HELLO };

enum {
    MSG_HELLO = 1,     // u32 LE protocol version
    MSG_INPUT = 2,     // server->client: n * WireEvent, ends with a SYN_REPORT
    MSG_ENTER = 3,     // server->client: input now belongs to the client; optional
                       // u32 LE: server cursor travel per mouse count, in billionths
                       // of its screen width (0 = unknown)
    MSG_LEAVE = 4,     // server->client: input taken back (hotkey), release everything
    MSG_CLIPBOARD = 5, // either way: UTF-8 text
    MSG_PING = 6,      // either way: keepalive, no body
};

// One connection, buffers included (~3 MB, so keep it static, not on the stack).
// The client has one; the server has two (the second for a connection still
// proving it holds the key), so nothing is allocated per connection.
typedef struct {
    int Fd;
    int Hs; // handshake phase (HS_*), HS_DONE once authenticated
    int IsServer;
    const uint8_t *Psk;
    uint8_t HsSecret[32], HsPub[32];
    double HsDeadline;
    uint8_t TxKey[32], RxKey[32];
    uint64_t TxCtr, RxCtr;
    size_t InOff, InLen; // unconsumed bytes are In[InOff .. InLen)
    double LastRx, LastTx;
    uint8_t In[FRAME_HDR + MSG_MAX];  // raw bytes received but not yet consumed
    uint8_t Plain[MSG_MAX];           // last decrypted message
    uint8_t Out[FRAME_HDR + MSG_MAX]; // frame being sent
} Conn;

// One evdev event as sent on the wire (8 bytes, little endian).
typedef struct {
    uint16_t Type;
    uint16_t Code;
    int32_t Value;
} WireEvent;

// ---------------------------------------------------------------- connections

void ConnClose (Conn *c);
// Read whatever is available. Returns -1 when the peer closed or errored.
int ConnFill (Conn *c);
// Blocking wrapper around ConnHsBegin and ConnHsStep, for the clients. Takes
// ownership of fd; returns 0 on success, -1 (with fd closed) on failure.
int ConnHandshake (Conn *c, int fd, const uint8_t psk[32], int isServer);
// Non-blocking handshake. ConnHsBegin takes ownership of fd (closing it on
// failure) and sends our key. Then call ConnHsStep whenever fd is readable:
// it returns 1 once the peer has proven it holds the PSK, 0 while more bytes are
// needed, -1 on failure (call ConnClose). Give up after c->HsDeadline.
int ConnHsBegin (Conn *c, int fd, const uint8_t psk[32], int isServer);
int ConnHsStep (Conn *c);
// Send a ping if due; returns -1 if the peer has gone quiet for too long.
int ConnKeepalive (Conn *c);
// Pop the next complete message. Returns 1 with *body valid until the next call,
// 0 if more bytes are needed, -1 on a protocol or authentication error.
int ConnNext (Conn *c, uint8_t *type, const uint8_t **body, size_t *len);
int ConnSend (Conn *c, uint8_t type, const void *body, size_t len);

// ---------------------------------------------------------------- keys

const char *PskDefaultPath (void);
// Write a fresh key to path (or the default), failing if it already exists.
int PskGenerate (const char *path);
// Load a 32-byte pre-shared key stored as 64 hex characters.
// path may be NULL for the default ($XDG_CONFIG_HOME or ~/.config)/grabkvm/psk.
// Refuses files readable by group or others.
int PskLoad (const char *path, uint8_t psk[32]);

// ---------------------------------------------------------------- sockets

int TcpConnect (const char *host, const char *port, double timeout);
int TcpListen (const char *bindAddr, const char *port);

// ---------------------------------------------------------------- utilities

void LogMsg (const char *fmt, ...) __attribute__((format(printf, 1, 2)));
double NowSec (void);
void RandomBytes (void *buf, size_t n);
// Release number and commit, e.g. "0.2.0 (e219d07)".
const char *VersionString (void);

// ---------------------------------------------------------------- wire events

void WireEventGet (WireEvent *ev, const uint8_t *src);
void WireEventPut (uint8_t *dst, const WireEvent *ev);
