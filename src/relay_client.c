// One connection to tuimail's session (relay/client.rs): the WebSocket at TMAIL_RELAY_PATH, the
// PC's token at the upgrade and again every TMAIL_TOKEN_EVERY_MS, frames each one relay message.
// A thread of its own (the pump) is the only one that touches the WebSocket: it waits for the
// session's next message until the next renewal is due, and a send wakes it (netclient_ws_wake)
// to write what was queued. A frame that isn't a relay message, a text frame, a close or a failure
// ends the connection.
#include "tmail.h"
#include "tmail_doors.h"

#include <stdatomic.h>

#include "platform/core.h"

// Connecting and the upgrade's answer, each.
#define CONNECT_FOR_MS 20'000u

// "url" as Rust's {:?} shows a string: quoted, with its quotes and backslashes escaped. shown is
// one line already.
static void relay_quoted(str shown, struct buf *out) {
    buf_put_byte(out, '"');
    for (size_t i = 0; i < shown.len; i++) {
        if (shown.ptr[i] == '"' || shown.ptr[i] == '\\') {
            buf_put_byte(out, '\\');
        }
        buf_put_byte(out, shown.ptr[i]);
    }
    buf_put_byte(out, '"');
}

// A port as Rust's u16::from_str reads one: an optional +, then digits.
static bool relay_port(str s, uint16_t *out) {
    size_t i = s.len > 0 && s.ptr[0] == '+' ? 1 : 0;
    if (i == s.len) {
        return false;
    }
    uint32_t n = 0;
    for (; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') {
            return false;
        }
        n = n * 10 + (uint32_t)(s.ptr[i] - '0');
        if (n > UINT16_MAX) {
            return false;
        }
    }
    *out = (uint16_t)n;
    return true;
}

enum status tmail_relay_address_parse(str url, struct tmail_relay_address *out, struct tmail_err *err) {
    struct buf one;
    buf_init(&one, alloc_heap());
    tmail_one_line(url, 80, &one);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    relay_quoted(buf_str(&one), &shown);
    buf_drop(&one);
    enum status s = status_failed;
    bool tls = str_starts_with(url, STR("https://"));
    if (!tls && !str_starts_with(url, STR("http://"))) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't an https:// address", (int)shown.len, shown.ptr);
        goto done;
    }
    str rest = str_slice(url, tls ? 8 : 7, url.len - (tls ? 8 : 7));
    while (rest.len > 0 && rest.ptr[rest.len - 1] == '/') {
        rest.len--;
    }
    str host = rest;
    uint16_t port = tls ? 443 : 80;
    size_t colon = rest.len;
    while (colon > 0 && rest.ptr[colon - 1] != ':') {
        colon--;
    }
    if (colon > 0) {
        str after = str_slice(rest, colon, rest.len - colon);
        if (str_find(after, STR("]")) == after.len) {
            host = str_slice(rest, 0, colon - 1);
            if (!relay_port(after, &port)) {
                tmail_fail(err, TMAIL_CLASS(other), "%.*s has no port number after its ':'", (int)shown.len,
                           shown.ptr);
                goto done;
            }
        }
    }
    if (!tmail_valid_host(host)) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't a host name", (int)shown.len, shown.ptr);
        goto done;
    }
    if (!tls && !tmail_is_local(host)) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s: mail goes to the session only over TLS", (int)shown.len,
                   shown.ptr);
        goto done;
    }
    buf_init(&out->host, alloc_heap());
    buf_put(&out->host, host);
    out->port = port;
    out->tls = tls;
    s = status_ok;
done:
    buf_drop(&shown);
    return s;
}

void tmail_relay_address_drop(struct tmail_relay_address *a) {
    buf_drop(&a->host);
}

struct tmail_relay {
    struct netclient_client *client;
    struct netclient_ws *ws;
    struct tmail_token_source tokens;
    struct netclient_cancel *stop; // ends a renewal's wait for a token: the caller's cancel, or close
    struct tmail_relay_sink sink;
    struct platform_queue *outgoing; // struct buf: frames to send, in order
    struct platform_mutex lock;
    bool ended; // the pump has ended: sends fail
    atomic_bool closing;
    struct platform_thread *pump;
};

// netclient writes a line for each retry and failure to stderr without a log: tuimail draws there.
static void relay_quiet(void *ctx, str line) {
    (void)ctx;
    (void)line;
}

// Whether text can be a header's value, as the http crate's HeaderValue takes one.
static bool relay_header_value(str text) {
    for (size_t i = 0; i < text.len; i++) {
        unsigned char c = (unsigned char)text.ptr[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) {
            return false;
        }
    }
    return true;
}

static bool relay_send_frame(struct tmail_relay *r, str bytes) {
    struct netclient_error e;
    return netclient_ws_send(r->ws, netclient_ws_binary, bytes, &e) == status_ok;
}

static bool relay_send_token(struct tmail_relay *r) {
    struct buf token;
    buf_init(&token, alloc_heap());
    struct tmail_err err;
    bool going = true;
    if (r->tokens.get(r->tokens.self, r->stop, &token, &err) == status_ok) {
        struct tmail_to_session m;
        tmail_to_session_init(&m, tmail_to_session_token, alloc_heap());
        buf_put(&m.text, buf_str(&token));
        struct buf frame;
        buf_init(&frame, alloc_heap());
        tmail_relay_encode_to(&m, &frame);
        tmail_to_session_drop(&m);
        going = relay_send_frame(r, buf_str(&frame));
        tmail_secret_drop(&frame);
    }
    tmail_secret_drop(&token);
    return going;
}

static void relay_pump(void *arg) {
    struct tmail_relay *r = arg;
    uint64_t renew_at = tmail_size_add(platform_timer_ms(), TMAIL_TOKEN_EVERY_MS);
    struct buf payload;
    buf_init(&payload, alloc_heap());
    bool going = true;
    while (going && !atomic_load(&r->closing)) {
        struct buf frame;
        while (going && platform_queue_try_recv(r->outgoing, &frame)) {
            going = relay_send_frame(r, buf_str(&frame));
            tmail_secret_drop(&frame);
        }
        uint64_t now = platform_timer_ms();
        if (going && now >= renew_at) {
            going = relay_send_token(r);
            renew_at = tmail_size_add(now, TMAIL_TOKEN_EVERY_MS);
        }
        if (!going || atomic_load(&r->closing)) {
            break;
        }
        enum netclient_ws_kind kind = netclient_ws_none;
        struct netclient_error e;
        buf_clear(&payload);
        if (netclient_ws_recv(r->ws, renew_at - now, &kind, &payload, &e) != status_ok) {
            break;
        }
        switch (kind) {
        case netclient_ws_none:
        case netclient_ws_ping:
        case netclient_ws_pong:
            break;
        case netclient_ws_binary: {
            struct tmail_from_session m;
            if (!tmail_relay_decode_from(buf_str(&payload), &m, alloc_heap())) {
                going = false;
                break;
            }
            r->sink.message(r->sink.self, &m);
            break;
        }
        case netclient_ws_text:
        case netclient_ws_close:
        case netclient_ws_end:
            going = false;
            break;
        }
    }
    buf_drop(&payload);
    platform_mutex_lock(&r->lock);
    r->ended = true;
    platform_mutex_unlock(&r->lock);
    if (atomic_load(&r->closing)) {
        // Closed by this side: the session is told (a close's payload: 1000, normal).
        struct netclient_error e;
        (void)netclient_ws_send(r->ws, netclient_ws_close, STR("\x03\xe8"), &e);
    } else {
        r->sink.ended(r->sink.self);
    }
}

static void relay_free(struct tmail_relay *r) {
    struct buf frame;
    while (platform_queue_try_recv(r->outgoing, &frame)) {
        tmail_secret_drop(&frame);
    }
    platform_queue_unref(r->outgoing);
    netclient_ws_free(r->ws);
    netclient_client_free(r->client);
    netclient_cancel_unref(r->stop);
    platform_mutex_finish(&r->lock);
    ALLOC_DROP(alloc_heap(), r, 1);
}

enum status tmail_relay_connect(const struct tmail_relay_address *address, struct tmail_token_source tokens,
                                struct netclient_cancel *cancel, struct tmail_relay_sink sink, struct tmail_relay **out,
                                struct tmail_err *err) {
    struct buf token;
    buf_init(&token, alloc_heap());
    if (tokens.get(tokens.self, cancel, &token, err) != status_ok) {
        tmail_secret_drop(&token);
        tmail_err_context(err, STR("cannot get a token for the session"));
        return status_failed;
    }
    if (!relay_header_value(buf_str(&token))) {
        tmail_secret_drop(&token);
        tmail_fail(err, TMAIL_CLASS(other), "the token isn't one a header can carry");
        return status_failed;
    }
    struct buf url;
    buf_init(&url, alloc_heap());
    str host = buf_str(&address->host);
    buf_format(&url, "%s://%.*s:%u" TMAIL_RELAY_PATH, address->tls ? "wss" : "ws", (int)host.len, host.ptr,
               (unsigned)address->port);
    struct buf bearer;
    buf_init(&bearer, alloc_heap());
    buf_put(&bearer, STR("Bearer "));
    buf_put(&bearer, buf_str(&token));
    tmail_secret_drop(&token);
    struct netclient_header header = {.name = STR("Authorization"), .value = buf_str(&bearer)};
    struct netclient_options options = {
        .dial_ms = CONNECT_FOR_MS,
        .headers_ms = CONNECT_FOR_MS,
        .log = relay_quiet,
        .no_retry = true,
    };
    struct tmail_relay *r = ALLOC_ZEROED(alloc_heap(), struct tmail_relay, 1);
    r->client = netclient_client_new(&options);
    r->tokens = tokens;
    r->stop = cancel != nullptr ? netclient_cancel_child(cancel) : netclient_cancel_new();
    r->sink = sink;
    platform_mutex_init(&r->lock);
    atomic_init(&r->closing, false);
    r->outgoing = platform_queue_new(alloc_heap(), sizeof(struct buf));
    struct netclient_ws_request request = {
        .url = buf_str(&url),
        .headers = &header,
        .header_count = 1,
        .cancel = cancel,
        .max_message = TMAIL_RELAY_MAX_MESSAGE,
    };
    struct netclient_error e;
    // The session's door (doors.h), or a test's stand-in on loopback.
    struct decl_door_test test;
    bool stand_in = decl_door_stand_in(request.url, &test);
    enum status s = tmail_door_relay_ws(stand_in ? &test : nullptr, r->client, &request, &r->ws, &e);
    tmail_secret_drop(&bearer);
    buf_drop(&url);
    if (s != status_ok) {
        if (e.timeout) {
            struct tmail_endpoint endpoint = {.host = host, .port = address->port};
            struct buf shown;
            buf_init(&shown, alloc_heap());
            tmail_endpoint_shown(&endpoint, &shown);
            tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer", (int)shown.len, shown.ptr);
            buf_drop(&shown);
        } else {
            str detail = str_slice(error_text(&e.text), e.detail_at, error_text(&e.text).len - e.detail_at);
            tmail_fail(err, TMAIL_CLASS(connection_lost), "the session didn't take the connection: %.*s",
                       (int)detail.len, detail.ptr);
        }
        relay_free(r);
        return status_failed;
    }
    uint16_t status = netclient_ws_status(r->ws);
    if (status != 101) {
        if (status == 401) {
            tmail_fail(err, tmail_class_number(tmail_class_http, status), "the session refused this PC's token");
        } else {
            str line = netclient_ws_status_line(r->ws);
            tmail_fail(err, tmail_class_number(tmail_class_http, status),
                       "the session didn't take the connection: HTTP error: %.*s", (int)line.len, line.ptr);
        }
        relay_free(r);
        return status_failed;
    }
    struct error te;
    if (platform_thread_start(relay_pump, r, 0, "tuimail relay", &r->pump, &te) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(other), &te);
        relay_free(r);
        return status_failed;
    }
    *out = r;
    return status_ok;
}

bool tmail_relay_send(struct tmail_relay *r, struct tmail_to_session *m) {
    struct buf frame;
    buf_init(&frame, alloc_heap());
    tmail_relay_encode_to(m, &frame);
    tmail_to_session_drop(m);
    platform_mutex_lock(&r->lock);
    bool sent = !r->ended && platform_queue_send(r->outgoing, &frame);
    platform_mutex_unlock(&r->lock);
    if (!sent) {
        tmail_secret_drop(&frame);
        return false;
    }
    netclient_ws_wake(r->ws);
    return true;
}

void tmail_relay_close(struct tmail_relay *r) {
    if (r == nullptr) {
        return;
    }
    atomic_store(&r->closing, true);
    netclient_cancel_cancel(r->stop);
    netclient_ws_wake(r->ws);
    platform_thread_join(r->pump);
    relay_free(r);
}
