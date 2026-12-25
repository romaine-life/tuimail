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
#include "tmail_doors.h"

#include <platform/core.h>
#include <platform/hand.h>
#include <platform/ipc.h>
#include <platform/secret.h>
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

// Two characters as u8::from_str_radix(_, 16) reads them: hex digits, or a + and one.
static bool oauth_hex_byte(char a, char b, unsigned char *out) {
    int lo = hex_digit_value(b);
    if (lo < 0) {
        return false;
    }
    if (a == '+') {
        *out = (unsigned char)lo;
        return true;
    }
    int hi = hex_digit_value(a);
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
        uint32_t ch = utf8_next(got, &at);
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
    base64_encode(out, base64_url_raw, (str){.ptr = (const char *)bytes, .len = sizeof bytes});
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
    base64_encode(out, base64_url_raw, (str){.ptr = (const char *)digest, .len = sizeof digest});
    return status_ok;
}

// --- The listener on the loopback ---------------------------------------------------------------------

// How long the browser has to send its request, and to take the page.
#define OAUTH_REQUEST_MS 10'000u
// The most of a request's head read.
#define OAUTH_MAX_HEAD (8u << 10)
// Connections served at once: one that sends nothing (another program that sees the port) can't
// keep the browser's return waiting.
#define OAUTH_SERVED 16

// The listener's options.
static struct serve_options oauth_serve_options(void) {
    return (struct serve_options){
        .max_head = OAUTH_MAX_HEAD,
        .head_ms = OAUTH_REQUEST_MS,
        .write_ms = OAUTH_REQUEST_MS,
        .max_open = OAUTH_SERVED,
        .thread = "tuimail-sign-in",
    };
}

enum status tmail_oauth_loopback(struct serve_server *server, serve_handler *handler, void *ctx,
                                 struct tmail_err *err) {
    struct serve_options o = oauth_serve_options();
    struct error e;
    struct decl_door_open door; // its door (doors.h): both loopbacks, at a port the OS picks
    if (tmail_door_sign_in(nullptr, &door, &e) != status_ok || serve_start(server, &door, &o, handler, ctx, &e) != status_ok) {
        tmail_fail(err, tmail_class_word(tmail_class_io, STR("Other")), "cannot listen for the browser: %s", e.text);
        return status_failed;
    }
    return status_ok;
}

// The browser's page: plain text in HTML, nothing loaded. A failure to write it is dropped, as the
// browser may have gone.
static void oauth_page(struct serve_request *req, uint16_t status, const char *message) {
    struct buf body;
    buf_init(&body, alloc_heap());
    buf_format(&body,
               "<!doctype html><meta charset=utf-8><title>tuimail</title>"
               "<body style=\"font:16px system-ui;margin:4em auto;max-width:32em\"><p>%s</p>",
               message);
    struct serve_field csp = {STR("Content-Security-Policy"), STR("default-src 'none'; style-src 'unsafe-inline'")};
    serve_reply(req, status, STR("text/html; charset=utf-8"), buf_str(&body), &csp, 1);
    buf_drop(&body);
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
        utf8_encode(out, utf8_next(bytes, &at));
    }
}

enum status tmail_oauth_callback(str method, str target, str state, enum tmail_oauth_return *answer,
                                 struct buf *text, uint16_t *status, const char **page, struct tmail_err *err) {
    *answer = tmail_oauth_not_ours;
    *status = 0;
    *page = "";
    if (!str_eq(method, STR("GET"))) {
        tmail_fail(err, TMAIL_CLASS(other), "not a request");
        return status_failed;
    }
    // The target as String::from_utf8_lossy read the head: a byte that isn't UTF-8 as U+FFFD.
    struct buf head;
    buf_init(&head, alloc_heap());
    oauth_lossy(target, &head);
    target = buf_str(&head);
    str query = str_starts_with(target, STR("/?")) ? str_slice(target, 2, target.len - 2) : STR("");
    struct tmail_bufs names = {0};
    struct tmail_bufs values = {0};
    tmail_oauth_parse_query(query, &names, &values);
    const struct buf *got_state = oauth_get(&names, &values, STR("state"));
    const struct buf *error = oauth_get(&names, &values, STR("error"));
    const struct buf *code = oauth_get(&names, &values, STR("code"));
    if (got_state == nullptr || !str_eq(buf_str(got_state), state)) {
        *status = 404;
        *page = "Nothing here.";
    } else if (error != nullptr) {
        *status = 200;
        *page = "The sign-in didn't finish. You can close this tab.";
        const struct buf *description = oauth_get(&names, &values, STR("error_description"));
        buf_put(text, STR("the sign-in was refused: "));
        tmail_one_line(buf_str(description != nullptr ? description : error), 200, text);
        *answer = tmail_oauth_refused;
    } else if (code == nullptr || code->len == 0 || code->len > TMAIL_MAX_TOKEN) {
        *status = 400;
        *page = "No code came back.";
    } else {
        *status = 200;
        *page = "Signed in to tuimail. You can close this tab and go back to your terminal.";
        buf_put(text, buf_str(code));
        *answer = tmail_oauth_code;
    }
    tmail_bufs_drop(&names);
    tmail_bufs_drop(&values);
    buf_drop(&head);
    return status_ok;
}

// --- Waiting for the browser ------------------------------------------------------------------------------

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
    uint64_t wait_ms;           // how long the browser has to come back
    struct serve_server server; // the browser's listener
    bool listening;
    bool torn_down;
    struct platform_queue *answers; // struct oauth_answer
};

static void oauth_answer_drop(struct oauth_answer *a) {
    tmail_secret_drop(&a->text);
}

// One request from the browser, on the listener's thread for its connection: answered, and what
// it brought back passed to the wait.
static void oauth_handle(void *ctx, struct serve_request *req) {
    struct tmail_sign_in *s = ctx;
    struct oauth_answer a = {.what = tmail_oauth_not_ours};
    buf_init(&a.text, alloc_heap());
    uint16_t status = 0;
    const char *page = "";
    struct tmail_err err;
    if (tmail_oauth_callback(req->method, req->target, buf_str(&s->state), &a.what, &a.text, &status, &page,
                             &err) != status_ok) {
        serve_close(req);
    } else {
        oauth_page(req, status, page);
        if (a.what != tmail_oauth_not_ours && platform_queue_send(s->answers, &a)) {
            buf_init(&a.text, alloc_heap());
        }
    }
    oauth_answer_drop(&a);
}

// Ends the wait: the listener stops, the connections being served end and are waited for, and an
// answer none took is dropped.
static void oauth_tear_down(struct tmail_sign_in *s) {
    if (s->torn_down) {
        return;
    }
    s->torn_down = true;
    if (s->listening) {
        serve_stop(&s->server);
        s->listening = false;
    }
    struct oauth_answer a;
    while (platform_queue_try_recv(s->answers, &a)) {
        oauth_answer_drop(&a);
    }
}

enum status tmail_sign_in_code(struct tmail_sign_in *s, uint64_t ms, struct buf *code, struct tmail_err *err) {
    if (!s->listening || s->torn_down) {
        tmail_fail(err, TMAIL_CLASS(other), "no listener");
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
    return s->server.port;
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
    buf_drop(&s->url);
    buf_drop(&s->client_id);
    tmail_secret_drop(&s->client_secret);
    tmail_secret_drop(&s->verifier);
    buf_drop(&s->state);
    buf_drop(&s->redirect);
    ALLOC_DROP(alloc_heap(), s, 1);
}

// A sign-in for client, not yet listening.
static struct tmail_sign_in *oauth_sign_in_new(const struct tmail_oauth_client *client) {
    struct tmail_sign_in *s = ALLOC(alloc_heap(), struct tmail_sign_in, 1);
    *s = (struct tmail_sign_in){.provider = client->provider, .wait_ms = TMAIL_SIGN_IN_FOR_MS};
    buf_init(&s->url, alloc_heap());
    buf_init(&s->client_id, alloc_heap());
    buf_init(&s->client_secret, alloc_heap());
    buf_init(&s->verifier, alloc_heap());
    buf_init(&s->state, alloc_heap());
    buf_init(&s->redirect, alloc_heap());
    buf_put(&s->client_id, client->id);
    buf_put(&s->client_secret, client->secret);
    s->answers = platform_queue_new(alloc_heap(), sizeof(struct oauth_answer));
    s->torn_down = false;
    return s;
}

enum status tmail_sign_in_resume(const struct tmail_oauth_client *client, const struct tmail_sign_in_kept *k,
                                 struct tmail_sign_in **out, struct tmail_err *err) {
    *out = nullptr;
    if (k->sockets_len == 0 || k->state.len == 0 || k->verifier.len == 0 || k->redirect.len == 0) {
        for (size_t i = 0; i < k->sockets_len && i < 2; i++) {
            platform_handle_close((struct platform_handle){platform_handle_socket, k->sockets[i]});
        }
        tmail_fail(err, TMAIL_CLASS(other), "the sign-in didn't come across whole");
        return status_failed;
    }
    struct tmail_sign_in *s = oauth_sign_in_new(client);
    s->wait_ms = k->wait_ms;
    buf_put(&s->verifier, k->verifier);
    buf_put(&s->state, k->state);
    buf_put(&s->redirect, k->redirect);
    // The state first: the listener's threads read it from the start.
    // The sockets its door opened, which a release handed across (ORD-728).
    struct serve_options o = oauth_serve_options();
    struct decl_door_open door = {.sockets = {k->sockets[0], k->sockets_len > 1 ? k->sockets[1] : -1},
                                  .len = k->sockets_len < 2 ? k->sockets_len : 2,
                                  .port = k->port};
    struct error e;
    s->listening = serve_start(&s->server, &door, &o, oauth_handle, s, &e) == status_ok;
    if (!s->listening) {
        tmail_fail(err, tmail_class_word(tmail_class_io, STR("Other")), "cannot listen for the browser: %s", e.text);
        tmail_sign_in_free(s);
        return status_failed;
    }
    *out = s;
    return status_ok;
}

void tmail_sign_in_keep(struct tmail_sign_in *s, struct tmail_sign_in_kept *out) {
    *out = (struct tmail_sign_in_kept){
        .state = buf_str(&s->state),
        .verifier = buf_str(&s->verifier),
        .redirect = buf_str(&s->redirect),
        .port = s->server.port,
    };
    if (s->listening && !s->torn_down) {
        out->sockets_len = serve_sockets(&s->server, out->sockets);
    }
}

enum status tmail_sign_in_start(const struct tmail_oauth_client *client, str email, struct tmail_sign_in **out,
                                struct tmail_err *err) {
    *out = nullptr;
    struct tmail_sign_in *s = oauth_sign_in_new(client);
    // The state first: the listener's threads read it from the start.
    if (tmail_oauth_random_token(&s->verifier, err) != status_ok ||
        tmail_oauth_random_token(&s->state, err) != status_ok) {
        tmail_sign_in_free(s);
        return status_failed;
    }
    s->listening = tmail_oauth_loopback(&s->server, oauth_handle, s, err) == status_ok;
    if (!s->listening) {
        tmail_sign_in_free(s);
        return status_failed;
    }
    oauth_redirect(client->provider, s->server.port, &s->redirect);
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
    const size_t room = yyjson_read_max_memory_usage(body.len, 0);
    char *pool = ALLOC(platform_secret_heap(), char, room);
    yyjson_alc alc;
    yyjson_doc *doc = yyjson_alc_pool_init(&alc, pool, room)
                          ? yyjson_read_opts((char *)body.ptr, body.len, 0, &alc, nullptr) // read only without INSITU
                          : nullptr;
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
    } else if (has_error && status < 500 && status != 429) { // else the server's own trouble: asked again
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
    ALLOC_DROP(platform_secret_heap(), pool, room);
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
    if (tmail_connect(&e, tmail_way_token, &conn, err) != status_ok) {
        netclient_tls_trust_free(trust);
        return status_failed;
    }
    struct buf form;
    buf_init(&form, platform_secret_heap());
    tmail_oauth_form(params, n, &form);
    struct buf body;
    buf_init(&body, platform_secret_heap());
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
    buf_init(&code, platform_secret_heap());
    if (tmail_sign_in_code(s, s->wait_ms, &code, err) != status_ok) {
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
