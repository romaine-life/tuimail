// oauth.rs, ported: signing in with Microsoft or Google (OAuth2) without a program of the user's.
// The browser opens on the provider's sign-in page, the provider sends it back to a listener of
// tuimail's on this computer with a code, and tuimail trades the code for tokens. The refresh token,
// which lasts, goes to the keychain (secrets.c); access tokens, which last an hour, are got with it
// as needed and kept in memory.
//
// - PKCE (RFC 7636, S256) and a random state: a code is only good to the tuimail that asked for
//   it, and a callback is only taken if it carries the state.
// - The listener is on the loopback addresses only (both at one port), takes one sign-in, and stops
//   after TMAIL_SIGN_IN_FOR_MS.
// - Tokens come over HTTPS through net.c, as mail does, with a time limit and a size cap, and are
//   checked before they're used in a login.
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <stddef.h>
#include <yyjson.h>

#include "tmail.h"

#include <platform/core.h>
#include <platform/ipc.h>
#include <platform/thread.h>

str tmail_provider_name(enum tmail_provider provider) {
    switch (provider) {
    case tmail_provider_none:
        return STR("");
    case tmail_provider_microsoft:
        return STR("Microsoft");
    case tmail_provider_google:
        return STR("Google");
    }
    return STR("");
}

static const str oauth_microsoft_smtp[] = {STR("smtp.office365.com"), STR("smtp-mail.outlook.com")};
static const str oauth_google_smtp[] = {STR("smtp.gmail.com")};

size_t tmail_provider_smtp_hosts(enum tmail_provider provider, const str **hosts) {
    switch (provider) {
    case tmail_provider_none:
        *hosts = nullptr;
        return 0;
    case tmail_provider_microsoft:
        *hosts = oauth_microsoft_smtp;
        return sizeof oauth_microsoft_smtp / sizeof oauth_microsoft_smtp[0];
    case tmail_provider_google:
        *hosts = oauth_google_smtp;
        return sizeof oauth_google_smtp / sizeof oauth_google_smtp[0];
    }
    *hosts = nullptr;
    return 0;
}

static const str oauth_microsoft_hosts[] = {STR("outlook.office365.com"), STR("outlook.office.com"),
                                            STR("imap-mail.outlook.com"), STR("pop-mail.outlook.com")};
static const str oauth_google_hosts[] = {STR("imap.gmail.com"), STR("pop.gmail.com")};

static bool oauth_listed(str host, const str *list, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (str_eq(host, list[i])) {
            return true;
        }
    }
    return false;
}

enum tmail_provider tmail_oauth_provider_for(const struct tmail_account *account) {
    struct buf host;
    buf_init(&host, alloc_heap());
    tmail_to_lower(tmail_trim(buf_str(&account->host)), &host);
    str h = buf_str(&host);
    while (h.len > 0 && h.ptr[h.len - 1] == '.') {
        h.len--;
    }
    enum tmail_provider provider = tmail_provider_none;
    if (oauth_listed(h, oauth_microsoft_hosts, sizeof oauth_microsoft_hosts / sizeof oauth_microsoft_hosts[0])) {
        provider = tmail_provider_microsoft;
    } else if (oauth_listed(h, oauth_google_hosts, sizeof oauth_google_hosts / sizeof oauth_google_hosts[0])) {
        provider = tmail_provider_google;
    }
    buf_drop(&host);
    return provider;
}

// tuimail's own apps, by provider: Google's secret for a desktop app isn't one, and Microsoft has none.
static const struct {
    str id;
    str secret;
} oauth_built_in_apps[] = {
    [tmail_provider_none] = {STR(""), STR("")},
    [tmail_provider_microsoft] = {STR(TMAIL_MICROSOFT_CLIENT_ID), STR("")},
    [tmail_provider_google] = {STR(TMAIL_GOOGLE_CLIENT_ID), STR(TMAIL_GOOGLE_CLIENT_SECRET)},
};

bool tmail_oauth_client_for(const struct tmail_account *account, struct tmail_oauth_client *out) {
    enum tmail_provider provider = tmail_oauth_provider_for(account);
    if (provider == tmail_provider_none) {
        return false;
    }
    str id = tmail_trim(buf_str(&account->oauth_client_id));
    str secret = tmail_trim(buf_str(&account->oauth_client_secret));
    if (id.len == 0) {
        id = oauth_built_in_apps[provider].id;
        secret = oauth_built_in_apps[provider].secret;
    }
    if (id.len == 0) {
        return false;
    }
    *out = (struct tmail_oauth_client){.provider = provider, .id = id, .secret = secret};
    return true;
}

bool tmail_oauth_built_in(const struct tmail_account *account) {
    return account->auth == tmail_auth_oauth2 && account->password_command.len == 0;
}

// --- The providers' endpoints ---------------------------------------------------------------------------

static str oauth_authorize(enum tmail_provider provider) {
    return provider == tmail_provider_microsoft ? STR("https://login.microsoftonline.com/common/oauth2/v2.0/authorize")
                                                : STR("https://accounts.google.com/o/oauth2/v2/auth");
}

// The token endpoint: host and path.
static str oauth_token_host(enum tmail_provider provider) {
    return provider == tmail_provider_microsoft ? STR("login.microsoftonline.com") : STR("oauth2.googleapis.com");
}

static str oauth_token_path(enum tmail_provider provider) {
    return provider == tmail_provider_microsoft ? STR("/common/oauth2/v2.0/token") : STR("/token");
}

static str oauth_scope(enum tmail_provider provider) {
    return provider == tmail_provider_microsoft
               ? STR("https://outlook.office.com/IMAP.AccessAsUser.All https://outlook.office.com/POP.AccessAsUser.All "
                     "https://outlook.office.com/SMTP.Send offline_access")
               : STR("https://mail.google.com/");
}

// Where the browser is sent back: Microsoft registers localhost, Google the loopback address; the
// port is the listener's.
static void oauth_redirect(enum tmail_provider provider, uint16_t port, struct buf *out) {
    buf_format(out, "%s:%u", provider == tmail_provider_microsoft ? "http://localhost" : "http://127.0.0.1",
               (unsigned)port);
}

// --- Forms and queries ------------------------------------------------------------------------------

static bool oauth_unreserved(unsigned char b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '-' || b == '.' ||
           b == '_' || b == '~';
}

void tmail_oauth_encode(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        unsigned char b = (unsigned char)s.ptr[i];
        if (oauth_unreserved(b)) {
            buf_put_byte(out, (char)b);
        } else {
            buf_format(out, "%%%02X", (unsigned)b);
        }
    }
}

void tmail_oauth_form(const struct tmail_oauth_param *params, size_t n, struct buf *out) {
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            buf_put_byte(out, '&');
        }
        tmail_oauth_encode(params[i].name, out);
        buf_put_byte(out, '=');
        tmail_oauth_encode(params[i].value, out);
    }
}

static int oauth_hex_digit(char c) {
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

// Two characters as u8::from_str_radix(_, 16) reads them: hex digits, or a + and one.
static bool oauth_hex_byte(char a, char b, unsigned char *out) {
    int lo = oauth_hex_digit(b);
    if (lo < 0) {
        return false;
    }
    if (a == '+') {
        *out = (unsigned char)lo;
        return true;
    }
    int hi = oauth_hex_digit(a);
    if (hi < 0) {
        return false;
    }
    *out = (unsigned char)((hi << 4) | lo);
    return true;
}

// s percent-decoded, + as a space, appended; false when a % isn't two hex digits or the result
// isn't UTF-8.
static bool oauth_decode(str s, struct buf *out) {
    size_t start = out->len;
    size_t i = 0;
    while (i < s.len) {
        char c = s.ptr[i];
        if (c == '%') {
            unsigned char b = 0;
            if (s.len - i < 3 || !oauth_hex_byte(s.ptr[i + 1], s.ptr[i + 2], &b)) {
                return false;
            }
            buf_put_byte(out, (char)b);
            i += 3;
        } else {
            buf_put_byte(out, c == '+' ? ' ' : c);
            i++;
        }
    }
    str got = str_slice(buf_str(out), start, out->len - start);
    size_t at = 0;
    while (at < got.len) {
        size_t before = at;
        uint32_t ch = tmail_utf8_next(got, &at);
        if (ch == 0xFFFD && !(at - before == 3 && (unsigned char)got.ptr[before] == 0xEF &&
                              (unsigned char)got.ptr[before + 1] == 0xBF && (unsigned char)got.ptr[before + 2] == 0xBD)) {
            return false;
        }
    }
    return true;
}

void tmail_oauth_parse_query(str query, struct tmail_bufs *names, struct tmail_bufs *values) {
    size_t taken = 0;
    size_t at = 0;
    while (taken < 50) {
        size_t end = at + str_find(str_slice(query, at, query.len - at), STR("&"));
        str pair = str_slice(query, at, end - at);
        size_t eq = str_find(pair, STR("="));
        str name = str_slice(pair, 0, eq);
        str value = eq < pair.len ? str_slice(pair, eq + 1, pair.len - eq - 1) : STR("");
        struct buf k;
        buf_init(&k, alloc_heap());
        struct buf v;
        buf_init(&v, alloc_heap());
        if (oauth_decode(name, &k) && oauth_decode(value, &v)) {
            tmail_bufs_push(names, buf_str(&k), alloc_heap());
            tmail_bufs_push(values, buf_str(&v), alloc_heap());
        }
        buf_drop(&k);
        buf_drop(&v);
        taken++;
        if (end >= query.len) {
            break;
        }
        at = end + 1;
    }
}

// --- PKCE -----------------------------------------------------------------------------------------------

enum status tmail_oauth_random_token(struct buf *out, struct tmail_err *err) {
    uint8_t bytes[32];
    struct error e;
    if (platform_random(bytes, sizeof bytes, &e) != status_ok) {
        tmail_fail(err, TMAIL_CLASS(other), "the system's random numbers failed");
        return status_failed;
    }
    tmail_base64_encode(tmail_base64_url, (str){.ptr = (const char *)bytes, .len = sizeof bytes}, out);
    mbedtls_platform_zeroize(bytes, sizeof bytes);
    return status_ok;
}

enum status tmail_oauth_challenge(str verifier, struct buf *out, struct tmail_err *err) {
    struct error e;
    if (netclient_crypto_start(&e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(other), &e);
        return status_failed;
    }
    uint8_t digest[32];
    size_t n = 0;
    psa_status_t st =
        psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)verifier.ptr, verifier.len, digest, sizeof digest, &n);
    if (st != PSA_SUCCESS || n != sizeof digest) {
        tmail_fail(err, TMAIL_CLASS(other), "sha256: PSA status %d", (int)st);
        return status_failed;
    }
    tmail_base64_encode(tmail_base64_url, (str){.ptr = (const char *)digest, .len = sizeof digest}, out);
    return status_ok;
}

// --- The listener on the loopback ---------------------------------------------------------------------

enum status tmail_oauth_loopback(uint16_t *port, struct platform_tcp_listener listeners[2], size_t *count,
                                 struct tmail_err *err) {
    *count = 0;
    *port = 0;
    for (int tries = 0; tries < 20; tries++) {
        uint16_t got = 0;
        bool in_use = false;
        struct error e;
        if (platform_tcp_listen(0, &listeners[0], &got, &in_use, &e) != status_ok) {
            tmail_fail(err, tmail_class_word(tmail_class_io, STR("Other")), "cannot listen for the browser: %s",
                       e.text);
            return status_failed;
        }
        uint16_t also = 0;
        bool no_ipv6 = false;
        if (platform_tcp_listen_v6(got, &listeners[1], &also, &in_use, &no_ipv6, &e) == status_ok) {
            *port = got;
            *count = 2;
            return status_ok;
        }
        if (no_ipv6) {
            *port = got;
            *count = 1;
            return status_ok;
        }
        // Taken there: another port.
        platform_tcp_listener_close(&listeners[0]);
    }
    tmail_fail(err, tmail_class_word(tmail_class_io, STR("Other")),
               "cannot listen for the browser: no port is free on both loopback addresses");
    return status_failed;
}

// A platform stream as an io, for the browser's connections.
STATUS static enum status oauth_stream_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                                            struct tmail_err *err) {
    const struct platform_stream *s = self;
    enum platform_stream_failure why = platform_stream_other;
    struct error e;
    if (platform_stream_read_within(*s, buffer, cap, ms, got, &why, &e) != status_ok) {
        tmail_fail_from(err, why == platform_stream_timed_out ? TMAIL_CLASS(timeout) : TMAIL_CLASS(other), &e);
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status oauth_stream_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    const struct platform_stream *s = self;
    enum platform_stream_failure why = platform_stream_other;
    size_t sent = 0;
    struct error e;
    if (platform_stream_write_within(*s, bytes, ms, &sent, &why, &e) != status_ok) {
        tmail_fail_from(err, why == platform_stream_timed_out ? TMAIL_CLASS(timeout) : TMAIL_CLASS(other), &e);
        return status_failed;
    }
    return status_ok;
}

// How long the browser has to send its request, and to take the page.
#define OAUTH_REQUEST_MS 10'000u
// The most of a request's head read.
#define OAUTH_MAX_HEAD (8u << 10)

// The browser's page: plain text in HTML, nothing loaded. Write failures are ignored, as the
// browser may have gone.
static void oauth_respond(struct tmail_io io, const char *status, const char *message) {
    struct buf body;
    buf_init(&body, alloc_heap());
    buf_format(&body,
               "<!doctype html><meta charset=utf-8><title>tuimail</title>"
               "<body style=\"font:16px system-ui;margin:4em auto;max-width:32em\"><p>%s</p>",
               message);
    struct buf reply;
    buf_init(&reply, alloc_heap());
    buf_format(&reply,
               "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\n"
               "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'\r\n"
               "Content-Length: %zu\r\nConnection: close\r\n\r\n",
               status, body.len);
    buf_put(&reply, buf_str(&body));
    struct tmail_err ignored;
    (void)io.write(io.self, buf_str(&reply), OAUTH_REQUEST_MS, &ignored);
    buf_drop(&reply);
    buf_drop(&body);
}

// Reads until the end of a request's head, at most max bytes, all within ms; a head the
// connection ended before is what came.
STATUS static enum status oauth_read_head(struct tmail_io io, size_t max, uint64_t ms, struct buf *head,
                                          struct tmail_err *err) {
    uint64_t deadline = platform_timer_ms() + ms;
    char chunk[1024];
    while (str_find(buf_str(head), STR("\r\n\r\n")) == head->len) {
        uint64_t now = platform_timer_ms();
        if (now >= deadline) {
            tmail_fail(err, TMAIL_CLASS(timeout), "too slow");
            return status_failed;
        }
        size_t got = 0;
        if (io.read(io.self, chunk, sizeof chunk, deadline - now, &got, err) != status_ok) {
            if (err->class.kind == tmail_class_timeout) {
                tmail_fail(err, TMAIL_CLASS(timeout), "too slow");
            }
            return status_failed;
        }
        if (got == 0) {
            break;
        }
        buf_put(head, (str){.ptr = chunk, .len = got});
        if (head->len > max) {
            tmail_fail(err, TMAIL_CLASS(other), "too long");
            return status_failed;
        }
    }
    return status_ok;
}

// The value of the first pair named name, or nullptr.
static const struct buf *oauth_get(const struct tmail_bufs *names, const struct tmail_bufs *values, str name) {
    for (size_t i = 0; i < names->len; i++) {
        if (str_eq(buf_str(&names->items[i]), name)) {
            return &values->items[i];
        }
    }
    return nullptr;
}

// The head as String::from_utf8_lossy reads it: a byte that isn't UTF-8 as U+FFFD.
static void oauth_lossy(str bytes, struct buf *out) {
    size_t at = 0;
    while (at < bytes.len) {
        tmail_utf8_put(out, tmail_utf8_next(bytes, &at));
    }
}

enum status tmail_oauth_callback(struct tmail_io io, str state, enum tmail_oauth_return *answer, struct buf *text,
                                 struct tmail_err *err) {
    *answer = tmail_oauth_not_ours;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    if (oauth_read_head(io, OAUTH_MAX_HEAD, OAUTH_REQUEST_MS, &raw, err) != status_ok) {
        buf_drop(&raw);
        return status_failed;
    }
    struct buf head;
    buf_init(&head, alloc_heap());
    oauth_lossy(buf_str(&raw), &head);
    buf_drop(&raw);
    str line = str_slice(buf_str(&head), 0, str_find(buf_str(&head), STR("\n")));
    if (line.len > 0 && line.ptr[line.len - 1] == '\r') {
        line.len--;
    }
    // "GET <target> HTTP/...", three words split at single spaces.
    size_t one = str_find(line, STR(" "));
    str method = str_slice(line, 0, one);
    str rest = one < line.len ? str_slice(line, one + 1, line.len - one - 1) : STR("");
    size_t two = str_find(rest, STR(" "));
    str target = str_slice(rest, 0, two);
    str version = two < rest.len ? str_slice(rest, two + 1, rest.len - two - 1) : STR("");
    if (one == line.len || two == rest.len || !str_eq(method, STR("GET")) || str_find(version, STR(" ")) < version.len ||
        !str_starts_with(version, STR("HTTP/"))) {
        buf_drop(&head);
        tmail_fail(err, TMAIL_CLASS(other), "not a request");
        return status_failed;
    }
    str query = str_starts_with(target, STR("/?")) ? str_slice(target, 2, target.len - 2) : STR("");
    struct tmail_bufs names = {0};
    struct tmail_bufs values = {0};
    tmail_oauth_parse_query(query, &names, &values);
    const struct buf *got_state = oauth_get(&names, &values, STR("state"));
    const struct buf *error = oauth_get(&names, &values, STR("error"));
    const struct buf *code = oauth_get(&names, &values, STR("code"));
    if (got_state == nullptr || !str_eq(buf_str(got_state), state)) {
        oauth_respond(io, "404 Not Found", "Nothing here.");
    } else if (error != nullptr) {
        oauth_respond(io, "200 OK", "The sign-in didn't finish. You can close this tab.");
        const struct buf *description = oauth_get(&names, &values, STR("error_description"));
        buf_put(text, STR("the sign-in was refused: "));
        tmail_one_line(buf_str(description != nullptr ? description : error), 200, text);
        *answer = tmail_oauth_refused;
    } else if (code == nullptr || code->len == 0 || code->len > TMAIL_MAX_TOKEN) {
        oauth_respond(io, "400 Bad Request", "No code came back.");
    } else {
        oauth_respond(io, "200 OK", "Signed in to tuimail. You can close this tab and go back to your terminal.");
        buf_put(text, buf_str(code));
        *answer = tmail_oauth_code;
    }
    tmail_bufs_drop(&names);
    tmail_bufs_drop(&values);
    buf_drop(&head);
    return status_ok;
}

// --- Waiting for the browser ------------------------------------------------------------------------------

// Connections served at once: one that sends nothing (another program that sees the port) can't
// keep the browser's return waiting.
#define OAUTH_SERVED 16

// What a connection brought back, or that the sign-in was given up.
struct oauth_answer {
    bool stopped;
    enum tmail_oauth_return what;
    struct buf text; // the code, or the refusal's words
};

struct tmail_sign_in {
    struct buf url;
    enum tmail_provider provider;
    struct buf client_id;
    struct buf client_secret;
    struct buf verifier;
    struct buf state;
    struct buf redirect;
    uint16_t port;
    struct platform_tcp_listener listeners[2];
    size_t listening;
    struct platform_thread *acceptors[2];
    size_t accepting;
    // The connections being served, each on a thread of its own, and whether the wait is over.
    struct platform_mutex lock;
    struct platform_cond idle;
    size_t serving;
    bool used[OAUTH_SERVED];
    struct platform_stream open[OAUTH_SERVED];
    bool over;
    bool torn_down;
    struct platform_queue *answers; // struct oauth_answer
};

struct oauth_serve {
    struct tmail_sign_in *s;
    size_t slot;
};

static void oauth_answer_drop(struct oauth_answer *a) {
    tmail_secret_drop(&a->text);
}

static void oauth_serve_run(void *arg) {
    struct oauth_serve *job = arg;
    struct tmail_sign_in *s = job->s;
    size_t slot = job->slot;
    ALLOC_DROP(alloc_heap(), job, 1);
    struct platform_stream *stream = &s->open[slot];
    struct tmail_io io = {.self = stream, .read = oauth_stream_read, .write = oauth_stream_write};
    struct oauth_answer a = {.what = tmail_oauth_not_ours};
    buf_init(&a.text, alloc_heap());
    struct tmail_err err;
    if (tmail_oauth_callback(io, buf_str(&s->state), &a.what, &a.text, &err) == status_ok &&
        a.what != tmail_oauth_not_ours && platform_queue_send(s->answers, &a)) {
        buf_init(&a.text, alloc_heap());
    }
    oauth_answer_drop(&a);
    platform_mutex_lock(&s->lock);
    platform_stream_close(stream);
    s->used[slot] = false;
    s->serving--;
    if (s->serving == 0) {
        platform_cond_broadcast(&s->idle);
    }
    platform_mutex_unlock(&s->lock);
}

struct oauth_accept {
    struct tmail_sign_in *s;
    struct platform_tcp_listener *listener;
};

// Takes one listener's connections until it's stopped, each served on a thread of its own: at
// most OAUTH_SERVED at once, past which a connection is closed unread.
static void oauth_accept_run(void *arg) {
    struct oauth_accept *job = arg;
    struct tmail_sign_in *s = job->s;
    struct platform_tcp_listener *listener = job->listener;
    ALLOC_DROP(alloc_heap(), job, 1);
    for (;;) {
        struct platform_stream stream;
        struct error e;
        if (platform_tcp_accept(listener, &stream, &e) != status_ok) {
            platform_mutex_lock(&s->lock);
            bool over = s->over;
            platform_mutex_unlock(&s->lock);
            if (over) {
                return;
            }
            // A connection that failed as it came (or the OS out of sockets for a moment): wait on,
            // not in a tight loop.
            platform_retry_pause_ms(50);
            continue;
        }
        platform_mutex_lock(&s->lock);
        size_t slot = OAUTH_SERVED;
        for (size_t i = 0; i < OAUTH_SERVED && !s->over; i++) {
            if (!s->used[i]) {
                slot = i;
                break;
            }
        }
        if (slot == OAUTH_SERVED) {
            platform_mutex_unlock(&s->lock);
            platform_stream_close(&stream);
            continue;
        }
        s->used[slot] = true;
        s->open[slot] = stream;
        s->serving++;
        platform_mutex_unlock(&s->lock);
        struct oauth_serve *serve = ALLOC(alloc_heap(), struct oauth_serve, 1);
        *serve = (struct oauth_serve){.s = s, .slot = slot};
        struct platform_thread *t = nullptr;
        if (platform_thread_start(oauth_serve_run, serve, (size_t)256 * 1024, "tuimail-sign-in", &t, &e) !=
            status_ok) {
            ALLOC_DROP(alloc_heap(), serve, 1);
            platform_mutex_lock(&s->lock);
            platform_stream_close(&s->open[slot]);
            s->used[slot] = false;
            s->serving--;
            if (s->serving == 0) {
                platform_cond_broadcast(&s->idle);
            }
            platform_mutex_unlock(&s->lock);
            continue;
        }
        platform_thread_detach(t);
    }
}

// Starts taking the browser's connections.
STATUS static enum status oauth_accepting(struct tmail_sign_in *s, struct tmail_err *err) {
    for (size_t i = 0; i < s->listening; i++) {
        struct oauth_accept *job = ALLOC(alloc_heap(), struct oauth_accept, 1);
        *job = (struct oauth_accept){.s = s, .listener = &s->listeners[i]};
        struct error e;
        if (platform_thread_start(oauth_accept_run, job, (size_t)256 * 1024, "tuimail-sign-in-listen",
                                  &s->acceptors[i], &e) != status_ok) {
            ALLOC_DROP(alloc_heap(), job, 1);
            tmail_fail_from(err, TMAIL_CLASS(other), &e);
            return status_failed;
        }
        s->accepting = i + 1;
    }
    return status_ok;
}

// Ends the wait: the listeners stop, the connections being served end, and their threads are
// waited for.
static void oauth_tear_down(struct tmail_sign_in *s) {
    if (s->torn_down) {
        return;
    }
    s->torn_down = true;
    platform_mutex_lock(&s->lock);
    s->over = true;
    for (size_t i = 0; i < OAUTH_SERVED; i++) {
        if (s->used[i]) {
            platform_stream_shutdown(s->open[i]);
        }
    }
    platform_mutex_unlock(&s->lock);
    for (size_t i = 0; i < s->listening; i++) {
        platform_tcp_listener_stop(&s->listeners[i]);
    }
    for (size_t i = 0; i < s->accepting; i++) {
        platform_thread_join(s->acceptors[i]);
    }
    s->accepting = 0;
    platform_mutex_lock(&s->lock);
    while (s->serving > 0) {
        platform_cond_wait(&s->idle, &s->lock);
    }
    platform_mutex_unlock(&s->lock);
    for (size_t i = 0; i < s->listening; i++) {
        platform_tcp_listener_close(&s->listeners[i]);
    }
    s->listening = 0;
    struct oauth_answer a;
    while (platform_queue_try_recv(s->answers, &a)) {
        oauth_answer_drop(&a);
    }
}

enum status tmail_sign_in_code(struct tmail_sign_in *s, uint64_t ms, struct buf *code, struct tmail_err *err) {
    if (s->listening == 0 || s->torn_down) {
        tmail_fail(err, TMAIL_CLASS(other), "no listener");
        return status_failed;
    }
    if (oauth_accepting(s, err) != status_ok) {
        oauth_tear_down(s);
        return status_failed;
    }
    struct oauth_answer a = {0};
    enum status st = status_failed;
    switch (platform_queue_recv_ms(s->answers, &a, ms)) {
    case platform_recv_got:
        if (a.stopped) {
            tmail_fail(err, TMAIL_CLASS(other), "the sign-in was given up");
        } else if (a.what == tmail_oauth_refused) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s", (int)a.text.len, a.text.ptr);
        } else {
            buf_put(code, buf_str(&a.text));
            st = status_ok;
        }
        oauth_answer_drop(&a);
        break;
    case platform_recv_timeout:
    case platform_recv_closed:
        tmail_fail(err, TMAIL_CLASS(other), "the sign-in wasn't finished in time");
        break;
    }
    oauth_tear_down(s);
    return st;
}

void tmail_sign_in_stop(struct tmail_sign_in *s) {
    struct oauth_answer a = {.stopped = true};
    buf_init(&a.text, alloc_heap());
    (void)platform_queue_send(s->answers, &a);
}

str tmail_sign_in_url(const struct tmail_sign_in *s) {
    return buf_str(&s->url);
}

uint16_t tmail_sign_in_port(const struct tmail_sign_in *s) {
    return s->port;
}

str tmail_sign_in_state(const struct tmail_sign_in *s) {
    return buf_str(&s->state);
}

void tmail_sign_in_free(struct tmail_sign_in *s) {
    if (s == nullptr) {
        return;
    }
    oauth_tear_down(s);
    platform_queue_unref(s->answers);
    platform_cond_finish(&s->idle);
    platform_mutex_finish(&s->lock);
    buf_drop(&s->url);
    buf_drop(&s->client_id);
    tmail_secret_drop(&s->client_secret);
    tmail_secret_drop(&s->verifier);
    buf_drop(&s->state);
    buf_drop(&s->redirect);
    ALLOC_DROP(alloc_heap(), s, 1);
}

enum status tmail_sign_in_start(const struct tmail_oauth_client *client, str email, struct tmail_sign_in **out,
                                struct tmail_err *err) {
    *out = nullptr;
    struct tmail_sign_in *s = ALLOC(alloc_heap(), struct tmail_sign_in, 1);
    *s = (struct tmail_sign_in){.provider = client->provider};
    buf_init(&s->url, alloc_heap());
    buf_init(&s->client_id, alloc_heap());
    buf_init(&s->client_secret, alloc_heap());
    buf_init(&s->verifier, alloc_heap());
    buf_init(&s->state, alloc_heap());
    buf_init(&s->redirect, alloc_heap());
    buf_put(&s->client_id, client->id);
    buf_put(&s->client_secret, client->secret);
    platform_mutex_init(&s->lock);
    platform_cond_init(&s->idle);
    s->answers = platform_queue_new(alloc_heap(), sizeof(struct oauth_answer));
    s->torn_down = false;
    if (tmail_oauth_loopback(&s->port, s->listeners, &s->listening, err) != status_ok ||
        tmail_oauth_random_token(&s->verifier, err) != status_ok ||
        tmail_oauth_random_token(&s->state, err) != status_ok) {
        tmail_sign_in_free(s);
        return status_failed;
    }
    oauth_redirect(client->provider, s->port, &s->redirect);
    struct buf challenge;
    buf_init(&challenge, alloc_heap());
    if (tmail_oauth_challenge(buf_str(&s->verifier), &challenge, err) != status_ok) {
        buf_drop(&challenge);
        tmail_sign_in_free(s);
        return status_failed;
    }
    struct tmail_oauth_param params[10] = {
        {STR("client_id"), client->id},
        {STR("response_type"), STR("code")},
        {STR("redirect_uri"), buf_str(&s->redirect)},
        {STR("scope"), oauth_scope(client->provider)},
        {STR("state"), buf_str(&s->state)},
        {STR("login_hint"), email},
        {STR("code_challenge_method"), STR("S256")},
        {STR("code_challenge"), buf_str(&challenge)},
    };
    size_t n = 8;
    if (client->provider == tmail_provider_google) {
        // A refresh token every time, not only the first.
        params[n++] = (struct tmail_oauth_param){STR("access_type"), STR("offline")};
        params[n++] = (struct tmail_oauth_param){STR("prompt"), STR("consent")};
    }
    buf_put(&s->url, oauth_authorize(client->provider));
    buf_put_byte(&s->url, '?');
    tmail_oauth_form(params, n, &s->url);
    buf_drop(&challenge);
    *out = s;
    return status_ok;
}

// --- Tokens --------------------------------------------------------------------------------------------

// The answer's string field name: *present false when it's missing or null; false when it's there
// as something else, which serde refuses.
static bool oauth_string_field(yyjson_val *root, const char *name, str *value, bool *present) {
    *present = false;
    *value = STR("");
    yyjson_val *v = yyjson_obj_get(root, name);
    if (v == nullptr || yyjson_is_null(v)) {
        return true;
    }
    if (!yyjson_is_str(v)) {
        return false;
    }
    *value = (str){.ptr = yyjson_get_str(v), .len = yyjson_get_len(v)};
    *present = true;
    return true;
}

// The fields serde's TokenAnswer reads, each at most once, as serde refuses a field twice.
static bool oauth_no_repeats(yyjson_val *root) {
    static const char *const names[] = {"access_token", "refresh_token", "expires_in", "error", "error_description"};
    size_t seen[5] = {0};
    yyjson_obj_iter it = yyjson_obj_iter_with(root);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != nullptr) {
        str k = {.ptr = yyjson_get_str(key), .len = yyjson_get_len(key)};
        for (size_t i = 0; i < 5; i++) {
            if (str_eq(k, str_from(names[i])) && ++seen[i] > 1) {
                return false;
            }
        }
    }
    return true;
}

// A token that can be used in a login: printable ASCII, not empty, at most TMAIL_MAX_TOKEN.
static bool oauth_usable(str t) {
    if (t.len == 0 || t.len > TMAIL_MAX_TOKEN) {
        return false;
    }
    for (size_t i = 0; i < t.len; i++) {
        unsigned char b = (unsigned char)t.ptr[i];
        if (b < 0x21 || b > 0x7E) {
            return false;
        }
    }
    return true;
}

enum status tmail_oauth_tokens_from(enum tmail_provider provider, uint16_t status, str body, struct tmail_tokens *out,
                                    struct tmail_err *err) {
    str name = tmail_provider_name(provider);
    yyjson_doc *doc = yyjson_read(body.ptr, body.len, 0);
    yyjson_val *root = doc != nullptr ? yyjson_doc_get_root(doc) : nullptr;
    str access = STR("");
    str refresh = STR("");
    str error = STR("");
    str description = STR("");
    bool has_access = false;
    bool has_refresh = false;
    bool has_error = false;
    bool has_description = false;
    uint64_t expires_in = 3600;
    bool read = root != nullptr && yyjson_is_obj(root) && oauth_no_repeats(root) &&
                oauth_string_field(root, "access_token", &access, &has_access) &&
                oauth_string_field(root, "refresh_token", &refresh, &has_refresh) &&
                oauth_string_field(root, "error", &error, &has_error) &&
                oauth_string_field(root, "error_description", &description, &has_description);
    if (read) {
        // access_token is a String, not an Option: null doesn't read.
        yyjson_val *a = yyjson_obj_get(root, "access_token");
        yyjson_val *e = yyjson_obj_get(root, "expires_in");
        if (a != nullptr && yyjson_is_null(a)) {
            read = false;
        } else if (e != nullptr && !yyjson_is_null(e)) {
            read = yyjson_is_uint(e);
            expires_in = read ? yyjson_get_uint(e) : 0;
        }
    }
    enum status st = status_failed;
    if (!read) {
        tmail_fail(err, tmail_class_number(tmail_class_http, status), "%.*s's answer didn't read (HTTP %u)",
                   (int)name.len, name.ptr, (unsigned)status);
    } else if (has_error) {
        struct buf said;
        buf_init(&said, alloc_heap());
        tmail_one_line(has_description ? description : error, 200, &said);
        if (str_eq(error, STR("invalid_grant"))) {
            // The refresh token is no good any more: only a new sign-in helps.
            tmail_fail(err, TMAIL_CLASS(sign_in_again), "sign in again: %.*s", (int)said.len, said.ptr);
        } else {
            tmail_fail(err, tmail_class_word(tmail_class_sign_in_refused, tmail_oauth_error(error)), "%.*s refused: %.*s",
                       (int)name.len, name.ptr, (int)said.len, said.ptr);
        }
        buf_drop(&said);
    } else if (status < 200 || status >= 300) {
        tmail_fail(err, tmail_class_number(tmail_class_http, status), "%.*s answered HTTP %u", (int)name.len, name.ptr,
                   (unsigned)status);
    } else if (!oauth_usable(access)) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s gave no usable token", (int)name.len, name.ptr);
    } else {
        tmail_tokens_drop(out);
        tmail_tokens_init(out);
        buf_put(&out->access, access);
        if (has_refresh && oauth_usable(refresh)) {
            buf_put(&out->refresh, refresh);
        }
        uint64_t lasts_s = expires_in < 60 ? 60 : expires_in > 86'400 ? 86'400 : expires_in; // a minute to a day
        uint64_t lasts = lasts_s * 1000;
        out->renew_at_ms = platform_timer_ms() + (lasts > TMAIL_TOKEN_EARLY_MS ? lasts - TMAIL_TOKEN_EARLY_MS : 0);
        st = status_ok;
    }
    yyjson_doc_free(doc);
    return st;
}

// Asks the provider's token endpoint, over TLS with the system's trust, within
// TMAIL_OAUTH_HTTP_MS once connected.
STATUS static enum status oauth_token_request(enum tmail_provider provider, const struct tmail_oauth_param *params,
                                              size_t n, struct tmail_tokens *out, struct tmail_err *err) {
    str host = oauth_token_host(provider);
    struct netclient_tls_trust *trust = nullptr;
    if (tmail_tls_trust(STR(""), &trust, err) != status_ok) {
        return status_failed;
    }
    struct tmail_endpoint e = {.host = host, .port = 443, .security = tmail_security_tls, .trust = trust};
    struct tmail_conn *conn = nullptr;
    if (tmail_connect(&e, &conn, err) != status_ok) {
        netclient_tls_trust_free(trust);
        return status_failed;
    }
    struct buf form;
    buf_init(&form, alloc_heap());
    tmail_oauth_form(params, n, &form);
    struct buf body;
    buf_init(&body, alloc_heap());
    uint16_t status = 0;
    enum status st = tmail_http_post_form(tmail_conn_io(conn), host, oauth_token_path(provider), STR("application/json"),
                                          buf_str(&form), TMAIL_OAUTH_HTTP_MS, &status, &body, err);
    tmail_conn_close(conn);
    netclient_tls_trust_free(trust);
    tmail_secret_drop(&form);
    if (st != status_ok && err->class.kind == tmail_class_timeout) {
        tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer in time", (int)host.len, host.ptr);
    }
    if (st == status_ok) {
        st = tmail_oauth_tokens_from(provider, status, buf_str(&body), out, err);
    }
    tmail_secret_drop(&body);
    return st;
}

enum status tmail_oauth_refresh(const struct tmail_oauth_client *client, str refresh, struct tmail_tokens *out,
                                struct tmail_err *err) {
    struct tmail_oauth_param params[4] = {
        {STR("grant_type"), STR("refresh_token")},
        {STR("refresh_token"), refresh},
        {STR("client_id"), client->id},
    };
    size_t n = 3;
    if (client->secret.len > 0) {
        params[n++] = (struct tmail_oauth_param){STR("client_secret"), client->secret};
    }
    return oauth_token_request(client->provider, params, n, out, err);
}

enum status tmail_sign_in_finish(struct tmail_sign_in *s, struct tmail_tokens *out, struct tmail_err *err) {
    struct buf code;
    buf_init(&code, alloc_heap());
    if (tmail_sign_in_code(s, TMAIL_SIGN_IN_FOR_MS, &code, err) != status_ok) {
        tmail_secret_drop(&code);
        return status_failed;
    }
    struct tmail_oauth_param params[6] = {
        {STR("grant_type"), STR("authorization_code")},
        {STR("code"), buf_str(&code)},
        {STR("redirect_uri"), buf_str(&s->redirect)},
        {STR("client_id"), buf_str(&s->client_id)},
        {STR("code_verifier"), buf_str(&s->verifier)},
    };
    size_t n = 5;
    if (s->client_secret.len > 0) {
        params[n++] = (struct tmail_oauth_param){STR("client_secret"), buf_str(&s->client_secret)};
    }
    enum status st = oauth_token_request(s->provider, params, n, out, err);
    tmail_secret_drop(&code);
    if (st == status_ok && out->refresh.len == 0) {
        str name = tmail_provider_name(s->provider);
        tmail_fail(err, TMAIL_CLASS(other), "%.*s gave no refresh token", (int)name.len, name.ptr);
        return status_failed;
    }
    return st;
}
