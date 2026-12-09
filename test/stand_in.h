// A stand-in for tuimail's session in the PC's own tests (relay/stand_in.rs). The session itself
// lives in romaine-life/tuimail-session, so tuimail can't start it here. The stand-in speaks the
// same wire: a WebSocket at TMAIL_RELAY_PATH on 127.0.0.1 that lets in only the bearer token
// STAND_IN_TOKEN, says Accounts first, and answers each ToSession with what the test's answer
// gives. Everything a PC sends it is heard on its queue, in order. Every wait is bounded: a read
// waits at most STAND_IN_WAIT_MS, so a test that goes wrong fails rather than hangs.
#ifndef TMAIL_TEST_STAND_IN_H
#define TMAIL_TEST_STAND_IN_H

#include <string.h>

#include "../src/tmail.h"
#include "check.h"
#include "platform/ipc.h"

#define STAND_IN_TOKEN "stand-in-token"
#define STAND_IN_WAIT_MS 20'000u
#define STAND_IN_MAX_CONNS 16

// --- SHA-1 and base64, for the upgrade's Sec-WebSocket-Accept (RFC 6455 4.2.2) ------------------------

static inline uint32_t stand_in_rol(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32U - n));
}

static inline void stand_in_sha1(str data, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t total = ((data.len + 8) / 64 + 1) * 64;
    uint8_t *msg = ALLOC_ZEROED(alloc_heap(), uint8_t, total);
    memcpy(msg, data.ptr, data.len);
    msg[data.len] = 0x80;
    uint64_t bits = (uint64_t)data.len * 8;
    for (size_t i = 0; i < 8; i++) {
        msg[total - 1 - i] = (uint8_t)(bits >> (8 * i));
    }
    for (size_t chunk = 0; chunk < total; chunk += 64) {
        uint32_t w[80];
        for (size_t i = 0; i < 16; i++) {
            const uint8_t *p = &msg[chunk + 4 * i];
            w[i] = (uint32_t)p[0] << 24U | (uint32_t)p[1] << 16U | (uint32_t)p[2] << 8U | p[3];
        }
        for (size_t i = 16; i < 80; i++) {
            w[i] = stand_in_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0];
        uint32_t b = h[1];
        uint32_t c = h[2];
        uint32_t d = h[3];
        uint32_t e = h[4];
        for (size_t i = 0; i < 80; i++) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            uint32_t t = stand_in_rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = stand_in_rol(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    ALLOC_DROP(alloc_heap(), msg, total);
    for (size_t i = 0; i < 20; i++) {
        out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    }
}

static inline void stand_in_base64(const uint8_t *bytes, size_t n, struct buf *out) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)bytes[i] << 16U;
        v |= i + 1 < n ? (uint32_t)bytes[i + 1] << 8U : 0;
        v |= i + 2 < n ? bytes[i + 2] : 0;
        buf_put_byte(out, digits[(v >> 18U) & 63U]);
        buf_put_byte(out, digits[(v >> 12U) & 63U]);
        buf_put_byte(out, i + 1 < n ? digits[(v >> 6U) & 63U] : '=');
        buf_put_byte(out, i + 2 < n ? digits[v & 63U] : '=');
    }
}

// --- The server ---------------------------------------------------------------------------------------

struct stand_in_replies {
    struct allocator *a;
    struct tmail_from_session *items;
    size_t len;
    size_t cap;
};

// What the session says to m: replies pushed to out (each initialized by the answer).
typedef void stand_in_answer_fn(void *ctx, const struct tmail_to_session *m, struct stand_in_replies *out);

struct stand_in {
    struct platform_tcp_listener listener;
    uint16_t port;
    struct tmail_relay_address address;
    const char *const *accounts;
    size_t account_count;
    stand_in_answer_fn *answer;
    void *ctx;
    struct platform_queue *heard; // struct tmail_to_session
    struct platform_thread *acceptor;
    struct platform_mutex lock;
    struct platform_stream conns[STAND_IN_MAX_CONNS];
    struct platform_thread *threads[STAND_IN_MAX_CONNS];
    bool open[STAND_IN_MAX_CONNS];
    size_t count;
};

// Bytes read from a connection, consumed from the front.
struct stand_in_reader {
    struct platform_stream s;
    struct buf data;
    size_t at;
};

static inline bool stand_in_fill(struct stand_in_reader *r, size_t want) {
    while (r->data.len - r->at < want) {
        char chunk[4096];
        size_t got = 0;
        enum platform_stream_failure why;
        struct error e;
        if (platform_stream_read_within(r->s, chunk, sizeof chunk, STAND_IN_WAIT_MS, &got, &why, &e) != status_ok ||
            got == 0) {
            return false;
        }
        buf_put(&r->data, (str){chunk, got});
    }
    return true;
}

static inline bool stand_in_take(struct stand_in_reader *r, size_t n, str *out) {
    if (!stand_in_fill(r, n)) {
        return false;
    }
    *out = (str){r->data.ptr + r->at, n};
    r->at += n;
    return true;
}

// A header's value in the request's head, its name in any case.
static inline bool stand_in_header(str head, const char *name, str *value) {
    size_t n = strlen(name);
    size_t at = 0;
    while (at < head.len) {
        size_t end = at;
        while (end < head.len && head.ptr[end] != '\r') {
            end++;
        }
        str line = str_slice(head, at, end - at);
        if (line.len > n && line.ptr[n] == ':') {
            bool same = true;
            for (size_t i = 0; i < n && same; i++) {
                char c = line.ptr[i];
                same = (c >= 'A' && c <= 'Z' ? (char)(c + 32) : c) == name[i];
            }
            if (same) {
                *value = tmail_trim(str_slice(line, n + 1, line.len - n - 1));
                return true;
            }
        }
        at = end + 2;
    }
    return false;
}

static inline bool stand_in_write_frame(struct platform_stream s, uint8_t opcode, str payload) {
    struct buf frame;
    buf_init(&frame, alloc_heap());
    buf_put_byte(&frame, (char)(0x80U | opcode));
    if (payload.len < 126) {
        buf_put_byte(&frame, (char)payload.len);
    } else if (payload.len <= UINT16_MAX) {
        buf_put_byte(&frame, 126);
        buf_put_byte(&frame, (char)(payload.len >> 8U));
        buf_put_byte(&frame, (char)payload.len);
    } else {
        buf_put_byte(&frame, 127);
        for (int i = 7; i >= 0; i--) {
            buf_put_byte(&frame, (char)((uint64_t)payload.len >> (8U * (unsigned)i)));
        }
    }
    buf_put(&frame, payload);
    struct error e;
    bool ok = platform_stream_write_all(s, buf_str(&frame), &e) == status_ok;
    buf_drop(&frame);
    return ok;
}

static inline bool stand_in_send(struct platform_stream s, struct tmail_from_session *m) {
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    tmail_relay_encode_from(m, &bytes);
    tmail_from_session_drop(m);
    bool ok = stand_in_write_frame(s, 2, buf_str(&bytes));
    buf_drop(&bytes);
    return ok;
}

// The next whole message from the client: its opcode and payload (unmasked, appended).
static inline bool stand_in_read_message(struct stand_in_reader *r, uint8_t *opcode, struct buf *payload) {
    for (;;) {
        str head;
        if (!stand_in_take(r, 2, &head)) {
            return false;
        }
        bool fin = ((uint8_t)head.ptr[0] & 0x80U) != 0;
        uint8_t op = (uint8_t)head.ptr[0] & 0x0FU;
        uint64_t len = (uint8_t)head.ptr[1] & 0x7FU;
        str more;
        if (len >= 126) {
            size_t n = len == 126 ? 2 : 8;
            if (!stand_in_take(r, n, &more)) {
                return false;
            }
            len = 0;
            for (size_t i = 0; i < n; i++) {
                len = len << 8U | (uint8_t)more.ptr[i];
            }
        }
        str mask;
        str data;
        if (len > TMAIL_RELAY_MAX_MESSAGE || !stand_in_take(r, 4, &mask) || !stand_in_take(r, (size_t)len, &data)) {
            return false;
        }
        size_t from = payload->len;
        buf_put(payload, data);
        for (size_t i = 0; i < data.len; i++) {
            payload->ptr[from + i] = (char)(payload->ptr[from + i] ^ mask.ptr[i % 4]);
        }
        if (op != 0) {
            *opcode = op;
        }
        if (fin) {
            return true;
        }
    }
}

struct stand_in_conn {
    struct stand_in *s;
    size_t slot;
};

static inline void stand_in_serve(void *arg) {
    struct stand_in_conn *conn = arg;
    struct stand_in *s = conn->s;
    struct platform_stream stream = s->conns[conn->slot];
    ALLOC_DROP(alloc_heap(), conn, 1);
    struct stand_in_reader r = {.s = stream};
    buf_init(&r.data, alloc_heap());
    // The upgrade's head, up to its blank line.
    size_t end = 0;
    while (str_find(buf_str(&r.data), STR("\r\n\r\n")) == r.data.len && r.data.len < 16'384) {
        if (!stand_in_fill(&r, r.data.len + 1)) {
            goto done;
        }
    }
    end = str_find(buf_str(&r.data), STR("\r\n\r\n"));
    if (end == r.data.len) {
        goto done;
    }
    str head = str_slice(buf_str(&r.data), 0, end + 2);
    r.at = end + 4;
    str auth = {0};
    str key = {0};
    bool let_in = str_starts_with(head, STR("GET " TMAIL_RELAY_PATH " ")) &&
                  stand_in_header(head, "authorization", &auth) && str_eq(auth, STR("Bearer " STAND_IN_TOKEN)) &&
                  stand_in_header(head, "sec-websocket-key", &key);
    struct error e;
    if (!let_in) {
        (void)platform_stream_write_all(stream,
                                        STR("HTTP/1.1 401 Unauthorized\r\nContent-Length: 13\r\n"
                                            "Connection: close\r\n\r\ntoken refused"),
                                        &e);
        goto done;
    }
    struct buf accept;
    buf_init(&accept, alloc_heap());
    buf_put(&accept, key);
    buf_put(&accept, STR("258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
    uint8_t digest[20];
    stand_in_sha1(buf_str(&accept), digest);
    buf_clear(&accept);
    buf_put(&accept, STR("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: "));
    stand_in_base64(digest, sizeof digest, &accept);
    buf_put(&accept, STR("\r\n\r\n"));
    bool up = platform_stream_write_all(stream, buf_str(&accept), &e) == status_ok;
    buf_drop(&accept);
    struct tmail_from_session first;
    tmail_from_session_init(&first, tmail_from_session_accounts, alloc_heap());
    for (size_t i = 0; i < s->account_count; i++) {
        tmail_bufs_push(&first.accounts, str_from(s->accounts[i]), alloc_heap());
    }
    up = up && stand_in_send(stream, &first);
    if (!up) {
        tmail_from_session_drop(&first);
    }
    struct buf payload;
    buf_init(&payload, alloc_heap());
    while (up) {
        uint8_t opcode = 0;
        buf_clear(&payload);
        if (!stand_in_read_message(&r, &opcode, &payload) || opcode == 8) {
            break;
        }
        if (opcode == 9) {
            (void)stand_in_write_frame(stream, 10, buf_str(&payload));
            continue;
        }
        if (opcode != 2) {
            continue;
        }
        struct tmail_to_session m;
        if (!tmail_relay_decode_to(buf_str(&payload), &m, alloc_heap())) {
            fprintf(stderr, "stand-in: not a relay message\n");
            check_failures++;
            break;
        }
        struct stand_in_replies replies = {0};
        if (s->answer != nullptr) {
            s->answer(s->ctx, &m, &replies);
        }
        for (size_t i = 0; i < replies.len; i++) {
            if (up) {
                up = stand_in_send(stream, &replies.items[i]);
            } else {
                tmail_from_session_drop(&replies.items[i]);
            }
        }
        if (replies.a != nullptr) {
            ALLOC_DROP(replies.a, replies.items, replies.cap);
        }
        if (!platform_queue_send(s->heard, &m)) {
            tmail_to_session_drop(&m);
        }
    }
    buf_drop(&payload);
done:
    buf_drop(&r.data);
    platform_stream_shutdown(stream);
}

static inline void stand_in_accept(void *arg) {
    struct stand_in *s = arg;
    for (;;) {
        struct platform_stream stream;
        struct error e;
        if (platform_tcp_accept(&s->listener, &stream, &e) != status_ok) {
            return;
        }
        platform_mutex_lock(&s->lock);
        if (s->count == STAND_IN_MAX_CONNS) {
            platform_mutex_unlock(&s->lock);
            platform_stream_close(&stream);
            continue;
        }
        size_t slot = s->count++;
        s->conns[slot] = stream;
        s->open[slot] = true;
        struct stand_in_conn *conn = ALLOC_ZEROED(alloc_heap(), struct stand_in_conn, 1);
        *conn = (struct stand_in_conn){.s = s, .slot = slot};
        if (platform_thread_start(stand_in_serve, conn, 0, "stand-in conn", &s->threads[slot], &e) != status_ok) {
            ALLOC_DROP(alloc_heap(), conn, 1);
            s->threads[slot] = nullptr;
        }
        platform_mutex_unlock(&s->lock);
    }
}

// Starts it on a free port, serving accounts (kept by the caller) and answering with answer.
static inline void stand_in_start(struct stand_in *s, const char *const *accounts, size_t n, stand_in_answer_fn *answer,
                                  void *ctx) {
    *s = (struct stand_in){.accounts = accounts, .account_count = n, .answer = answer, .ctx = ctx};
    platform_mutex_init(&s->lock);
    s->heard = platform_queue_new(alloc_heap(), sizeof(struct tmail_to_session));
    bool in_use = false;
    struct error e;
    CHECK(platform_tcp_listen(0, &s->listener, &s->port, &in_use, &e) == status_ok);
    buf_init(&s->address.host, alloc_heap());
    buf_put(&s->address.host, STR("127.0.0.1"));
    s->address.port = s->port;
    CHECK(platform_thread_start(stand_in_accept, s, 0, "stand-in", &s->acceptor, &e) == status_ok);
}

// The next message the PC sent, waiting at most STAND_IN_WAIT_MS.
static inline bool stand_in_next_heard(struct stand_in *s, struct tmail_to_session *out) {
    bool got = platform_queue_recv_ms(s->heard, out, STAND_IN_WAIT_MS) == platform_recv_got;
    if (!got) {
        fprintf(stderr, "stand-in: the PC sent nothing in time\n");
    }
    return got;
}

// Drops every connection, as a session going away would.
static inline void stand_in_drop_all(struct stand_in *s) {
    platform_mutex_lock(&s->lock);
    for (size_t i = 0; i < s->count; i++) {
        platform_stream_shutdown(s->conns[i]);
    }
    platform_mutex_unlock(&s->lock);
}

static inline void stand_in_stop(struct stand_in *s) {
    platform_tcp_listener_stop(&s->listener);
    platform_thread_join(s->acceptor);
    stand_in_drop_all(s);
    for (size_t i = 0; i < s->count; i++) {
        if (s->threads[i] != nullptr) {
            platform_thread_join(s->threads[i]);
        }
        platform_stream_close(&s->conns[i]);
    }
    platform_tcp_listener_close(&s->listener);
    struct tmail_to_session m;
    while (platform_queue_try_recv(s->heard, &m)) {
        tmail_to_session_drop(&m);
    }
    platform_queue_unref(s->heard);
    tmail_relay_address_drop(&s->address);
    platform_mutex_finish(&s->lock);
}

STATUS static inline enum status stand_in_token(void *self, struct netclient_cancel *cancel, struct buf *out,
                                                struct tmail_err *err) {
    (void)self;
    (void)cancel;
    (void)err;
    buf_put(out, STR(STAND_IN_TOKEN));
    return status_ok;
}

static inline struct tmail_token_source stand_in_tokens(void) {
    return (struct tmail_token_source){.get = stand_in_token};
}

#endif
