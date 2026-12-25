// net.rs, ported: connections to mail servers, TCP through ix/platform and TLS through ix/netclient's
// stream on mbedTLS (the Rust's tokio-rustls with rustls-platform-verifier), the lines read from
// them capped, and every wait with a limit.
#include "tmail.h"

#include <platform/core.h>
#include <platform/ipc.h>
#include <platform/text.h>

#include "netclient.h"
#include "tmail_doors.h"

// What a buffered reader holds at most: tokio's BufReader's 8 KiB.
#define NET_READER_SIZE ((size_t)8 << 10)

// --- Waits ----------------------------------------------------------------------------------------

// When ms from now ends (0: never).
static uint64_t net_deadline(uint64_t ms) {
    return ms == 0 ? 0 : platform_timer_ms() + ms;
}

// What's left of a deadline, at least 1 ms so that 0 never means "no limit"; *over once it's passed.
static uint64_t net_left(uint64_t deadline, bool *over) {
    *over = false;
    if (deadline == 0) {
        return 0;
    }
    uint64_t now = platform_timer_ms();
    if (now >= deadline) {
        *over = true;
        return 1;
    }
    return deadline - now;
}

// --- Lines ----------------------------------------------------------------------------------------

void tmail_reader_init(struct tmail_reader *r, struct tmail_io io) {
    *r = (struct tmail_reader){.io = io};
    r->buf = ALLOC(alloc_heap(), char, NET_READER_SIZE);
}

void tmail_reader_drop(struct tmail_reader *r) {
    ALLOC_DROP(alloc_heap(), r->buf, NET_READER_SIZE);
    r->buf = nullptr;
}

bool tmail_reader_buffered(const struct tmail_reader *r) {
    return r->at < r->len;
}

enum status tmail_reader_write(struct tmail_reader *r, str bytes, uint64_t ms, struct tmail_err *err) {
    return r->io.write(r->io.self, bytes, ms, err);
}

// Reads more into the buffer once it's all been used; *got 0 at the end.
STATUS static enum status net_fill(struct tmail_reader *r, uint64_t ms, size_t *got, struct tmail_err *err) {
    r->at = 0;
    r->len = 0;
    if (r->io.read(r->io.self, r->buf, NET_READER_SIZE, ms, got, err) != status_ok) {
        return status_failed;
    }
    r->len = *got;
    return status_ok;
}

enum status tmail_read_line(struct tmail_reader *r, size_t max, uint64_t ms, struct buf *line,
                            enum tmail_line_failure *why, struct tmail_err *err) {
    uint64_t deadline = net_deadline(ms);
    size_t held = 0;
    size_t start = line->len;
    for (;;) {
        if (r->at == r->len) {
            bool over = false;
            uint64_t left = net_left(deadline, &over);
            size_t got = 0;
            if (over) {
                tmail_fail(err, TMAIL_CLASS(timeout), "i/o timeout");
            }
            if (over || net_fill(r, left, &got, err) != status_ok) {
                *why = err->class.kind == tmail_class_timeout ? tmail_line_timed_out : tmail_line_other;
                return status_failed;
            }
            if (got == 0) {
                *why = tmail_line_closed;
                tmail_fail(err, tmail_class_word(tmail_class_io, STR("UnexpectedEof")),
                           "the server closed the connection");
                return status_failed;
            }
        }
        str available = {&r->buf[r->at], r->len - r->at};
        size_t end = str_find(available, STR("\n"));
        bool done = end < available.len;
        size_t used = done ? end + 1 : available.len;
        if (held + used > max) {
            *why = tmail_line_too_long;
            tmail_fail(err, tmail_class_word(tmail_class_io, STR("InvalidData")), "the server sent a line too long");
            return status_failed;
        }
        buf_put(line, str_slice(available, 0, used));
        held += used;
        r->at += used;
        if (done) {
            line->len--;
            if (line->len > start && line->ptr[line->len - 1] == '\r') {
                line->len--;
            }
            return status_ok;
        }
    }
}

enum status tmail_read_exact(struct tmail_reader *r, size_t n, uint64_t ms, struct buf *out,
                             enum tmail_line_failure *why, struct tmail_err *err) {
    uint64_t deadline = net_deadline(ms);
    buf_reserve(out, n);
    while (n > 0) {
        if (r->at == r->len) {
            bool over = false;
            uint64_t left = net_left(deadline, &over);
            size_t got = 0;
            if (over) {
                tmail_fail(err, TMAIL_CLASS(timeout), "i/o timeout");
            }
            if (over || net_fill(r, left, &got, err) != status_ok) {
                *why = err->class.kind == tmail_class_timeout ? tmail_line_timed_out : tmail_line_other;
                return status_failed;
            }
            if (got == 0) {
                *why = tmail_line_closed;
                tmail_fail(err, tmail_class_word(tmail_class_io, STR("UnexpectedEof")),
                           "the server closed the connection");
                return status_failed;
            }
        }
        size_t take = r->len - r->at < n ? r->len - r->at : n;
        buf_put(out, (str){&r->buf[r->at], take});
        r->at += take;
        n -= take;
    }
    return status_ok;
}

// --- Logins ---------------------------------------------------------------------------------------

static bool net_has_breaker(str s) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c == '\r' || c == '\n' || c == '\0' || c == '\x01') {
            return true;
        }
    }
    return false;
}

enum status tmail_check_login(str user, str secret, struct tmail_err *err) {
    if (net_has_breaker(user) || net_has_breaker(secret)) {
        tmail_fail(err, TMAIL_CLASS(other), "the username or password has a line break or control character in it");
        return status_failed;
    }
    return status_ok;
}

// --- Endpoints and trust --------------------------------------------------------------------------

void tmail_endpoint_shown(const struct tmail_endpoint *e, struct buf *out) {
    tmail_one_line(e->host, 80, out);
    buf_format(out, ":%u", (unsigned)e->port);
}

// The host without the brackets of an IPv6 address.
static str net_bare_host(str host) {
    while (host.len > 0 && (host.ptr[0] == '[' || host.ptr[0] == ']')) {
        host = str_slice(host, 1, host.len - 1);
    }
    while (host.len > 0 && (host.ptr[host.len - 1] == '[' || host.ptr[host.len - 1] == ']')) {
        host.len--;
    }
    return host;
}

static bool net_ascii_eq_lower(str s, str lower) {
    if (s.len != lower.len) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != lower.ptr[i]) {
            return false;
        }
    }
    return true;
}

enum status tmail_tls_trust(str certificate, struct netclient_tls_trust **out, struct tmail_err *err) {
    *out = nullptr;
    struct buf pem;
    buf_init(&pem, alloc_heap());
    struct buf shown;
    buf_init(&shown, alloc_heap());
    enum status result = status_ok;
    if (certificate.len > 0) {
        tmail_shown(certificate, &shown);
        bool missing = false;
        struct error why;
        if (tmail_read_capped(certificate, (uint64_t)1 << 20, &pem, &missing, &why) != status_ok) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't a certificate file tuimail can read: %s", (int)shown.len,
                       shown.ptr, why.text);
            result = status_failed;
        } else if (missing) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't a certificate file tuimail can read: it isn't there",
                       (int)shown.len, shown.ptr);
            result = status_failed;
        } else if (pem.len == 0) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s has no certificate in it", (int)shown.len, shown.ptr);
            result = status_failed;
        }
    }
    if (result == status_ok) {
        struct error why;
        if (netclient_tls_trust_new(buf_str(&pem), out, &why) != status_ok) {
            str words = error_text(&why);
            if (str_eq(words, STR("no certificate in it"))) {
                tmail_fail(err, TMAIL_CLASS(other), "%.*s has no certificate in it", (int)shown.len, shown.ptr);
            } else if (str_starts_with(words, STR("a certificate in it"))) {
                tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't a PEM certificate: %s", (int)shown.len, shown.ptr,
                           why.text);
            } else {
                tmail_fail(err, TMAIL_CLASS(other), "%s", why.text);
            }
            result = status_failed;
        }
    }
    buf_drop(&shown);
    buf_drop(&pem);
    return result;
}

// --- Connections ----------------------------------------------------------------------------------

struct tmail_conn {
    struct platform_stream stream;
    struct netclient_tls *tls; // nullptr while plain
    void (*using)(void *ctx, struct tmail_conn *conn, bool up); // the endpoint's
    void (*came)(void *ctx, size_t bytes);
    void *ctx;
};

// The class of a failed read or write on the TCP stream.
static struct tmail_class net_stream_class(enum platform_stream_failure why) {
    switch (why) {
    case platform_stream_timed_out:
        return TMAIL_CLASS(timeout);
    case platform_stream_dropped:
        return tmail_class_word(tmail_class_io, STR("ConnectionReset"));
    case platform_stream_other:
        break;
    }
    return tmail_class_word(tmail_class_io, STR("Other"));
}

// The class of a failed TLS call.
static struct tmail_class net_tls_class(enum netclient_tls_failure why) {
    switch (why) {
    case netclient_tls_timed_out:
        return TMAIL_CLASS(timeout);
    case netclient_tls_dropped:
        return tmail_class_word(tmail_class_io, STR("ConnectionReset"));
    case netclient_tls_io:
        break;
    case netclient_tls_certificate:
        return tmail_class_word(tmail_class_tls, STR("certificate"));
    case netclient_tls_handshake:
        return tmail_class_word(tmail_class_tls, STR("handshake"));
    }
    return tmail_class_word(tmail_class_io, STR("Other"));
}

STATUS static enum status net_conn_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                                 struct tmail_err *err) {
    struct tmail_conn *c = self;
    struct error e;
    if (c->tls != nullptr) {
        enum netclient_tls_failure why = netclient_tls_io;
        if (netclient_tls_read(c->tls, buffer, cap, ms, got, &why, &e) != status_ok) {
            tmail_fail_from(err, net_tls_class(why), &e);
            return status_failed;
        }
    } else {
        enum platform_stream_failure why = platform_stream_other;
        if (platform_stream_read_within(c->stream, buffer, cap, ms, got, &why, &e) != status_ok) {
            tmail_fail_from(err, net_stream_class(why), &e);
            return status_failed;
        }
    }
    if (c->came != nullptr) {
        c->came(c->ctx, *got);
    }
    return status_ok;
}

STATUS static enum status net_conn_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    struct tmail_conn *c = self;
    struct error e;
    if (c->tls != nullptr) {
        enum netclient_tls_failure why = netclient_tls_io;
        if (netclient_tls_write(c->tls, bytes, ms, &why, &e) != status_ok) {
            tmail_fail_from(err, net_tls_class(why), &e);
            return status_failed;
        }
        return status_ok;
    }
    enum platform_stream_failure why = platform_stream_other;
    size_t sent = 0;
    if (platform_stream_write_within(c->stream, bytes, ms, &sent, &why, &e) != status_ok) {
        tmail_fail_from(err, net_stream_class(why), &e);
        return status_failed;
    }
    return status_ok;
}

struct tmail_io tmail_conn_io(struct tmail_conn *c) {
    return (struct tmail_io){.self = c, .read = net_conn_read, .write = net_conn_write};
}

void tmail_conn_shutdown(struct tmail_conn *c) {
    platform_stream_shutdown(c->stream);
}

void tmail_conn_close(struct tmail_conn *c) {
    if (c == nullptr) {
        return;
    }
    if (c->using != nullptr) {
        c->using(c->ctx, c, false);
    }
    netclient_tls_free(c->tls);
    platform_stream_close(&c->stream);
    ALLOC_DROP(alloc_heap(), c, 1);
}

// Whether ip (as text) is a loopback address: 127.0.0.0/8 or ::1.
static bool net_is_loopback(str ip) {
    return str_starts_with(ip, STR("127.")) || str_eq(ip, STR("::1"));
}

// "context: cause", failing with class.
static void net_fail_with(struct tmail_err *err, struct tmail_class class, str context, const struct error *cause) {
    tmail_fail(err, class, "%.*s: %s", (int)context.len, context.ptr, cause->text);
}

typedef enum status net_door_fn(const struct decl_door_test *test, str host, uint16_t port, uint64_t ms,
                                 uint32_t retry_cap_s, struct platform_stream *out, enum platform_stream_failure *why,
                                 struct error *err);

// The door a connection for way to host at port goes through (doors.h): a server on this computer through the
// local one, any other through its way's door at that port. nullptr, said in cause, when none reaches it.
static net_door_fn *net_door(enum tmail_way way, str host, uint16_t port, struct error *cause) {
    if (tmail_is_local(host)) {
        return tmail_door_local_dial;
    }
    static const struct {
        enum tmail_way way;
        const char *far;
        net_door_fn *dial;
    } doors[] = {
        {tmail_way_imap, tmail_door_imap_far, tmail_door_imap_dial},
        {tmail_way_imap, tmail_door_imap_starttls_far, tmail_door_imap_starttls_dial},
        {tmail_way_smtp, tmail_door_smtps_far, tmail_door_smtps_dial},
        {tmail_way_smtp, tmail_door_submission_far, tmail_door_submission_dial},
        {tmail_way_smtp, tmail_door_smtp_far, tmail_door_smtp_dial},
        {tmail_way_token, tmail_door_microsoft_token_far, tmail_door_microsoft_token_dial},
        {tmail_way_token, tmail_door_google_token_far, tmail_door_google_token_dial},
        {tmail_way_unsubscribe, tmail_door_unsubscribe_far, tmail_door_unsubscribe_dial},
    };
    struct buf asked;
    buf_init(&asked, alloc_heap());
    buf_format(&asked, "tcp://%.*s:%u", (int)host.len, host.ptr, (unsigned)port);
    net_door_fn *found = nullptr;
    for (size_t i = 0; i < sizeof doors / sizeof doors[0] && found == nullptr; i++) {
        str rest;
        if (doors[i].way == way && decl_door_fits(str_from(doors[i].far), buf_str(&asked), &rest) && rest.len == 0) {
            found = doors[i].dial;
        }
    }
    if (found == nullptr) {
        error_set(cause, "%.*s:%u isn't a server tuimail's doors reach (its doors.h)", (int)host.len, host.ptr,
                  (unsigned)port);
    }
    buf_drop(&asked);
    return found;
}

// Dials host at port through way's door, each address it resolves to until one answers, within deadline. On
// failure its words are in cause and *timed_out says whether the time ran out.
STATUS static enum status net_dial(str host, uint16_t port, enum tmail_way way, uint64_t deadline,
                                   struct platform_stream *stream, struct buf *dialed, bool *timed_out,
                                   struct tmail_class *class, struct error *cause) {
    *timed_out = false;
    *class = tmail_class_word(tmail_class_io, STR("Other"));
    net_door_fn *door = net_door(way, host, port, cause);
    if (door == nullptr) {
        return status_failed;
    }
    bool over = false;
    uint64_t left = net_left(deadline, &over);
    if (over) {
        *timed_out = true;
        return status_failed;
    }
    // A server on this computer is dialed as 127.0.0.1, the local door's far end.
    if (door == tmail_door_local_dial) {
        host = STR("127.0.0.1");
    }
    // A connect's retries capped at two seconds: Windows retries a SYN answered with a reset for about four.
    enum platform_stream_failure why = platform_stream_other;
    if (door(nullptr, host, port, left, 2, stream, &why, cause) != status_ok) {
        *timed_out = why == platform_stream_timed_out;
        return status_failed;
    }
    buf_put(dialed, host);
    return status_ok;
}

enum status tmail_connect(const struct tmail_endpoint *e, enum tmail_way way, struct tmail_conn **out,
                          struct tmail_err *err) {
    *out = nullptr;
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_endpoint_shown(e, &shown);
    enum status result = status_ok;
    if (e->security == tmail_security_none && !tmail_is_local(e->host)) {
        tmail_fail(err, TMAIL_CLASS(other), "refusing to connect to %.*s without TLS", (int)shown.len, shown.ptr);
        buf_drop(&shown);
        return status_failed;
    }
    str host = net_bare_host(e->host);
    if (e->security == tmail_security_none && net_ascii_eq_lower(host, STR("localhost"))) {
        host = STR("127.0.0.1");
    }
    uint64_t deadline = net_deadline(TMAIL_CONNECT_MS);
    struct platform_stream stream = {.socket = -1};
    struct buf dialed;
    buf_init(&dialed, alloc_heap());
    bool timed_out = false;
    struct tmail_class class;
    struct error cause;
    if (net_dial(e->at.len > 0 ? e->at : host, e->port, way, deadline, &stream, &dialed, &timed_out, &class, &cause) != status_ok) {
        if (timed_out) {
            tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer", (int)shown.len, shown.ptr);
        } else {
            struct buf context;
            buf_init(&context, alloc_heap());
            buf_format(&context, "cannot connect to %.*s", (int)shown.len, shown.ptr);
            net_fail_with(err, class, buf_str(&context), &cause);
            buf_drop(&context);
        }
        result = status_failed;
    } else if (e->security == tmail_security_none && !net_is_loopback(buf_str(&dialed))) {
        // The address it answered on, as Rust's peer_addr says it.
        tmail_fail(err, TMAIL_CLASS(other), "%.*s:%u isn't on this computer: not sending it a password without TLS",
                   (int)dialed.len, dialed.ptr, (unsigned)e->port);
        platform_stream_close(&stream);
        result = status_failed;
    }
    struct tmail_conn *c = nullptr;
    if (result == status_ok) {
        c = ALLOC(alloc_heap(), struct tmail_conn, 1);
        *c = (struct tmail_conn){.stream = stream, .using = e->using, .came = e->came, .ctx = e->ctx};
        if (c->using != nullptr) {
            c->using(c->ctx, c, true);
        }
        if (e->security == tmail_security_tls && tmail_start_tls(c, e, err) != status_ok) {
            tmail_conn_close(c);
            c = nullptr;
            result = status_failed;
        }
    }
    *out = c;
    buf_drop(&dialed);
    buf_drop(&shown);
    return result;
}

enum status tmail_start_tls(struct tmail_conn *c, const struct tmail_endpoint *e, struct tmail_err *err) {
    if (c->tls != nullptr) {
        tmail_fail(err, TMAIL_CLASS(other), "the connection is already encrypted");
        return status_failed;
    }
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_endpoint_shown(e, &shown);
    enum status result = status_ok;
    str host = net_bare_host(e->host);
    if (host.len == 0) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't a server name", (int)shown.len, shown.ptr);
        result = status_failed;
    } else {
        enum netclient_tls_failure why = netclient_tls_io;
        struct error cause;
        if (netclient_tls_open(c->stream, host, e->trust, TMAIL_CONNECT_MS, &c->tls, &why, &cause) != status_ok) {
            if (why == netclient_tls_timed_out) {
                tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't finish the TLS handshake", (int)shown.len,
                           shown.ptr);
            } else {
                struct buf context;
                buf_init(&context, alloc_heap());
                buf_format(&context, "TLS with %.*s failed", (int)shown.len, shown.ptr);
                net_fail_with(err, net_tls_class(why), buf_str(&context), &cause);
                buf_drop(&context);
            }
            c->tls = nullptr;
            result = status_failed;
        }
    }
    buf_drop(&shown);
    return result;
}
