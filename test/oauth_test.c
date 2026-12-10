// oauth.rs's tests carried over. live_oauth_providers_answer_a_token_request, which the Rust ran by
// hand against the real providers (cargo test -- --ignored), isn't: a test here doesn't reach the
// internet. New: a sign-in given up from another thread, or not finished in time, ends its wait;
// and one a release handed across goes on and takes the browser's code.
#include "../src/tmail.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "platform.h"

#include "check.h"

static struct allocator *heap(void) {
    return alloc_heap();
}

static void set(struct buf *field, const char *text) {
    buf_drop(field);
    buf_init(field, heap());
    buf_put(field, str_from(text));
}

static bool has(str hay, const char *needle) {
    return str_find(hay, str_from(needle)) < hay.len;
}

static void answers_nothing(void *ctx, struct serve_request *req) {
    (void)ctx;
    serve_close(req);
}

static void the_browser_comes_back_to_tuimail_on_both_loopback_addresses(void) {
    // Ports held on [::1] by another program: never one tuimail takes on 127.0.0.1 alone.
    enum { HELD = 300 };
    static struct platform_tcp_listener held[HELD];
    size_t holding = 0;
    struct error e;
    while (holding < HELD) {
        uint16_t port = 0;
        bool in_use = false;
        bool no_ipv6 = false;
        if (platform_tcp_listen_v6(0, &held[holding], &port, &in_use, &no_ipv6, &e) != status_ok) {
            break;
        }
        holding++;
    }
    for (int i = 0; i < 30; i++) {
        struct serve_server server;
        struct tmail_err err;
        CHECK(tmail_oauth_loopback(&server, answers_nothing, nullptr, &err) == status_ok);
        // With no IPv6 loopback here, 127.0.0.1's alone.
        CHECK(server.listening == (holding == 0 ? 1U : 2U));
        CHECK(server.port != 0);
        serve_stop(&server);
    }
    for (size_t i = 0; i < holding; i++) {
        platform_tcp_listener_close(&held[i]);
    }
}

static void the_pkce_challenge_is_rfc_7636s(void) {
    struct buf got;
    buf_init(&got, heap());
    struct tmail_err err;
    // RFC 7636, appendix B.
    CHECK(tmail_oauth_challenge(STR("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"), &got, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM")));
    struct buf a;
    buf_init(&a, heap());
    struct buf b;
    buf_init(&b, heap());
    CHECK(tmail_oauth_random_token(&a, &err) == status_ok);
    CHECK(tmail_oauth_random_token(&b, &err) == status_ok);
    CHECK(!str_eq(buf_str(&a), buf_str(&b)));
    CHECK(a.len == 43);
    buf_drop(&a);
    buf_drop(&b);
    buf_drop(&got);
}

static void forms_and_queries_go_both_ways(void) {
    struct buf form;
    buf_init(&form, heap());
    const struct tmail_oauth_param params[] = {{STR("scope"), STR("a b/c")}, {STR("x"), STR("\xc3\xa9&=")}};
    tmail_oauth_form(params, 2, &form);
    CHECK(str_eq(buf_str(&form), STR("scope=a%20b%2Fc&x=%C3%A9%26%3D")));
    buf_drop(&form);
    struct tmail_bufs names = {0};
    struct tmail_bufs values = {0};
    tmail_oauth_parse_query(STR("code=M.C1%2B2&state=abc&error_description=Not+now"), &names, &values);
    CHECK(names.len == 3 && values.len == 3);
    if (names.len == 3 && values.len == 3) {
        CHECK(str_eq(buf_str(&names.items[0]), STR("code")) && str_eq(buf_str(&values.items[0]), STR("M.C1+2")));
        CHECK(str_eq(buf_str(&names.items[1]), STR("state")) && str_eq(buf_str(&values.items[1]), STR("abc")));
        CHECK(str_eq(buf_str(&names.items[2]), STR("error_description")) &&
              str_eq(buf_str(&values.items[2]), STR("Not now")));
    }
    tmail_bufs_drop(&names);
    tmail_bufs_drop(&values);
    names = (struct tmail_bufs){0};
    values = (struct tmail_bufs){0};
    tmail_oauth_parse_query(STR("bad=%zz"), &names, &values);
    CHECK(names.len == 0);
    // Not UTF-8 once decoded, and a % at the end: left out too.
    tmail_oauth_parse_query(STR("a=%FF&b=%4&c=1"), &names, &values);
    CHECK(names.len == 1 && str_eq(buf_str(&values.items[0]), STR("1")));
    tmail_bufs_drop(&names);
    tmail_bufs_drop(&values);
}

static void providers_and_clients_come_from_the_servers(void) {
    struct tmail_account outlook;
    tmail_account_init(&outlook, heap());
    set(&outlook.email, "me@outlook.com");
    set(&outlook.host, "outlook.office365.com");
    outlook.auth = tmail_auth_oauth2;
    CHECK(tmail_oauth_provider_for(&outlook) == tmail_provider_microsoft);
    CHECK(tmail_oauth_built_in(&outlook));
    struct tmail_oauth_client client;
    // tuimail has none of its own yet: the account's.
    CHECK(tmail_oauth_client_for(&outlook, &client) == (sizeof TMAIL_MICROSOFT_CLIENT_ID > 1));
    set(&outlook.oauth_client_id, "abc");
    CHECK(tmail_oauth_client_for(&outlook, &client) && str_eq(client.id, STR("abc")));
    set(&outlook.host, "imap.gmail.com");
    CHECK(tmail_oauth_client_for(&outlook, &client) && client.provider == tmail_provider_google);
    set(&outlook.host, "imap.example.org");
    CHECK(!tmail_oauth_client_for(&outlook, &client));
    struct buf *word = DECL_PUSH(outlook.password_command, heap());
    buf_init(word, heap());
    buf_put(word, STR("/bin/echo"));
    CHECK(!tmail_oauth_built_in(&outlook));
    decl_drop(&tmail_account_decl, &outlook);
}

// Everything that must stay out of the log, as logfile_test's.
static const str private_words[] = {
    STR("private.person@example.org"), STR("Merger talks"), STR("Clients/Acme"), STR("ya29.access-token"),
    STR("1//refresh-token"),
};

// The error says the provider's words, but its class and so the log line have none of them.
static void kept_out(const struct tmail_err *err, struct tmail_class class) {
    bool any = false;
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        any = any || str_find(tmail_err_text(err), private_words[i]) < tmail_err_text(err).len;
    }
    CHECK(any);
    CHECK(tmail_class_eq(err->class, class));
    struct buf line;
    buf_init(&line, heap());
    tmail_log_failure_line(STR("checking for mail"), 1, err->class, &line);
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        CHECK(str_find(buf_str(&line), private_words[i]) == line.len);
    }
    buf_drop(&line);
}

static void refused_with(const char *error, struct tmail_err *err) {
    struct buf body;
    buf_init(&body, heap());
    buf_format(&body, "{\"error\":\"%s\",\"error_description\":\"", error);
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        buf_put(&body, i > 0 ? STR(" ") : STR(""));
        buf_put(&body, private_words[i]);
    }
    buf_put(&body, STR("\"}"));
    struct tmail_tokens t;
    tmail_tokens_init(&t);
    CHECK(tmail_oauth_tokens_from(tmail_provider_google, 400, buf_str(&body), &t, err) == status_failed);
    tmail_tokens_drop(&t);
    buf_drop(&body);
}

static void a_refusal_is_its_code_and_not_the_providers_words(void) {
    struct tmail_err err;
    refused_with("invalid_client", &err);
    kept_out(&err, tmail_class_word(tmail_class_sign_in_refused, STR("invalid_client")));
    refused_with("private.person@example.org", &err);
    kept_out(&err, tmail_class_word(tmail_class_sign_in_refused, STR("unknown")));
    refused_with("invalid_grant", &err);
    kept_out(&err, TMAIL_CLASS(sign_in_again));
    struct tmail_tokens t;
    tmail_tokens_init(&t);
    CHECK(tmail_oauth_tokens_from(tmail_provider_google, 502, STR("<html>private"), &t, &err) == status_failed);
    CHECK(tmail_class_eq(err.class, tmail_class_number(tmail_class_http, 502)));
    tmail_tokens_drop(&t);
}

static void tokens_are_checked_and_a_lost_sign_in_is_said(void) {
    struct tmail_tokens t;
    tmail_tokens_init(&t);
    struct tmail_err err;
    CHECK(tmail_oauth_tokens_from(tmail_provider_microsoft, 200,
                                  STR("{\"access_token\":\"at\",\"refresh_token\":\"rt\",\"expires_in\":3600}"), &t,
                                  &err) == status_ok);
    CHECK(str_eq(buf_str(&t.access), STR("at")) && str_eq(buf_str(&t.refresh), STR("rt")));
    CHECK(tmail_tokens_fresh(&t));
    CHECK(tmail_oauth_tokens_from(tmail_provider_microsoft, 400,
                                  STR("{\"error\":\"invalid_grant\",\"error_description\":\"AADSTS70008: expired\"}"),
                                  &t, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_sign_in_again);
    CHECK(str_eq(tmail_err_text(&err), STR("sign in again: AADSTS70008: expired")));
    static const str bad[] = {
        STR("{\"access_token\":\"\"}"),       STR("{\"access_token\":\"a\\r\\nb\"}"),
        STR("{\"error\":\"invalid_client\"}"), STR("<html>"),
        STR("{\"access_token\":null}"),       STR("{\"access_token\":\"x\",\"expires_in\":-1}"),
        STR("{\"access_token\":\"x\",\"access_token\":\"y\"}"),
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(tmail_oauth_tokens_from(tmail_provider_google, 200, bad[i], &t, &err) == status_failed);
    }
    CHECK(tmail_oauth_tokens_from(tmail_provider_google, 500, STR("{\"access_token\":\"x\"}"), &t, &err) ==
          status_failed);
    // No refresh token, nulls and fields it doesn't know: the access token alone, for an hour.
    CHECK(tmail_oauth_tokens_from(tmail_provider_google, 200,
                                  STR("{\"access_token\":\"x\",\"refresh_token\":null,\"scope\":\"s\"}"), &t,
                                  &err) == status_ok);
    CHECK(str_eq(buf_str(&t.access), STR("x")) && t.refresh.len == 0);
    tmail_tokens_drop(&t);
}

// A browser: GETs target from the listener on 127.0.0.1 at port and reads the page to its end.
static void browser_get(uint16_t port, str target, struct buf *page) {
    struct platform_stream s;
    enum platform_stream_failure why;
    struct error e;
    if (platform_tcp_dial(STR("127.0.0.1"), port, 5000, 0, &s, &why, &e) != status_ok) {
        CHECK(false);
        return;
    }
    struct buf request;
    buf_init(&request, heap());
    buf_format(&request, "GET %.*s HTTP/1.1\r\nHost: x\r\n\r\n", (int)target.len, target.ptr);
    size_t sent = 0;
    CHECK(platform_stream_write_within(s, buf_str(&request), 5000, &sent, &why, &e) == status_ok);
    buf_drop(&request);
    char chunk[1024];
    for (;;) {
        size_t got = 0;
        if (platform_stream_read_within(s, chunk, sizeof chunk, 10'000, &got, &why, &e) != status_ok || got == 0) {
            break;
        }
        buf_put(page, (str){chunk, got});
    }
    platform_stream_close(&s);
}

struct browser {
    uint16_t port;
    str state;
    struct buf last_page;
};

static void browser_run(void *arg) {
    struct browser *b = arg;
    struct buf page;
    buf_init(&page, heap());
    // A favicon, and a callback with another state: not taken.
    browser_get(b->port, STR("/favicon.ico"), &page);
    CHECK(str_starts_with(buf_str(&page), STR("HTTP/1.1 404")));
    buf_clear(&page);
    browser_get(b->port, STR("/?code=evil&state=nope"), &page);
    CHECK(str_starts_with(buf_str(&page), STR("HTTP/1.1 404")));
    buf_drop(&page);
    struct buf target;
    buf_init(&target, heap());
    buf_format(&target, "/?code=the-code&state=%.*s", (int)b->state.len, b->state.ptr);
    browser_get(b->port, buf_str(&target), &b->last_page);
    buf_drop(&target);
}

static void the_browser_comes_back_with_the_code_and_only_ours_counts(void) {
    struct tmail_oauth_client client = {.provider = tmail_provider_google, .id = STR("id"), .secret = STR("")};
    struct tmail_sign_in *s = nullptr;
    struct tmail_err err;
    CHECK(tmail_sign_in_start(&client, STR("me@gmail.com"), &s, &err) == status_ok);
    if (s == nullptr) {
        return;
    }
    str url = tmail_sign_in_url(s);
    CHECK(str_starts_with(url, STR("https://accounts.google.com/o/oauth2/v2/auth?client_id=id&")));
    CHECK(has(url, "login_hint=me%40gmail.com"));
    CHECK(has(url, "code_challenge_method=S256"));
    CHECK(has(url, "access_type=offline&prompt=consent"));
    struct browser b = {.port = tmail_sign_in_port(s), .state = tmail_sign_in_state(s)};
    buf_init(&b.last_page, heap());
    struct platform_thread *t = nullptr;
    struct error e;
    CHECK(platform_thread_start(browser_run, &b, 0, "browser", &t, &e) == status_ok);
    struct buf code;
    buf_init(&code, heap());
    CHECK(tmail_sign_in_code(s, 30'000, &code, &err) == status_ok);
    CHECK(str_eq(buf_str(&code), STR("the-code")));
    platform_thread_join(t);
    CHECK(has(buf_str(&b.last_page), "Signed in to tuimail"));
    buf_drop(&b.last_page);
    buf_drop(&code);
    tmail_sign_in_free(s);
}

// Microsoft's link comes back to localhost, with its scopes and no Google-only parameters.
static void microsofts_link_comes_back_to_localhost(void) {
    struct tmail_oauth_client client = {.provider = tmail_provider_microsoft, .id = STR("app"), .secret = STR("")};
    struct tmail_sign_in *s = nullptr;
    struct tmail_err err;
    CHECK(tmail_sign_in_start(&client, STR("me@outlook.com"), &s, &err) == status_ok);
    if (s == nullptr) {
        return;
    }
    str url = tmail_sign_in_url(s);
    CHECK(str_starts_with(url, STR("https://login.microsoftonline.com/common/oauth2/v2.0/authorize?client_id=app&"
                                   "response_type=code&redirect_uri=http%3A%2F%2Flocalhost%3A")));
    CHECK(has(url, "&scope=https%3A%2F%2Foutlook.office.com%2FIMAP.AccessAsUser.All%20"));
    CHECK(has(url, "offline_access&state="));
    CHECK(!has(url, "prompt="));
    tmail_sign_in_free(s);
}

struct stopper {
    struct tmail_sign_in *s;
};

static void stopper_run(void *arg) {
    struct stopper *st = arg;
    platform_retry_pause_ms(50);
    tmail_sign_in_stop(st->s);
}

// Given up from another thread, the wait ends at once; and without the browser, when its time is
// up.
static void a_sign_in_given_up_or_too_slow_ends_its_wait(void) {
    struct tmail_oauth_client client = {.provider = tmail_provider_google, .id = STR("id"), .secret = STR("")};
    struct tmail_sign_in *s = nullptr;
    struct tmail_err err;
    CHECK(tmail_sign_in_start(&client, STR("me@gmail.com"), &s, &err) == status_ok);
    if (s == nullptr) {
        return;
    }
    struct stopper st = {s};
    struct platform_thread *t = nullptr;
    struct error e;
    CHECK(platform_thread_start(stopper_run, &st, 0, "stopper", &t, &e) == status_ok);
    struct buf code;
    buf_init(&code, heap());
    uint64_t start = platform_timer_ms();
    CHECK(tmail_sign_in_code(s, 60'000, &code, &err) == status_failed);
    CHECK(platform_timer_ms() - start < 30'000);
    CHECK(str_eq(tmail_err_text(&err), STR("the sign-in was given up")));
    platform_thread_join(t);
    tmail_sign_in_free(s);

    CHECK(tmail_sign_in_start(&client, STR("me@gmail.com"), &s, &err) == status_ok);
    if (s == nullptr) {
        buf_drop(&code);
        return;
    }
    CHECK(tmail_sign_in_code(s, 100, &code, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("the sign-in wasn't finished in time")));
    tmail_sign_in_free(s);
    buf_drop(&code);
}

// A sign-in waiting in the browser that a release handed across (ORD-728): it goes on, on the
// listener it was given, with the state and verifier it came with, and takes the browser's code.
// One that didn't come across whole is refused, the socket it was given closed.
static void a_sign_in_handed_across_takes_the_browsers_code(void) {
    struct platform_tcp_listener v4;
    uint16_t port = 0;
    bool in_use = false;
    struct error e;
    CHECK(platform_tcp_listen(0, &v4, &port, &in_use, &e) == status_ok);
    struct tmail_oauth_client client = {.provider = tmail_provider_google, .id = STR("id"), .secret = STR("")};
    struct tmail_sign_in_kept k = {.state = STR("st8"),
                                   .verifier = STR("ver"),
                                   .redirect = STR("http://127.0.0.1/"),
                                   .port = port,
                                   .sockets = {atomic_load(&v4.socket)},
                                   .sockets_len = 1,
                                   .wait_ms = 10'000};
    struct tmail_sign_in *s = nullptr;
    struct tmail_err err;
    CHECK(tmail_sign_in_resume(&client, &k, &s, &err) == status_ok);
    if (s == nullptr) {
        return;
    }
    struct tmail_sign_in_kept again;
    tmail_sign_in_keep(s, &again);
    CHECK(again.sockets_len == 1 && again.sockets[0] == k.sockets[0] && again.port == port);
    CHECK(str_eq(again.state, STR("st8")) && str_eq(again.verifier, STR("ver")));
    CHECK(str_eq(again.redirect, STR("http://127.0.0.1/")));
    struct platform_stream browser;
    CHECK(platform_tcp_connect(port, &browser, &e) == status_ok);
    CHECK(platform_stream_write_all(browser, STR("GET /?code=c0de&state=st8 HTTP/1.1\r\nHost: x\r\n\r\n"), &e) ==
          status_ok);
    struct buf code;
    buf_init(&code, heap());
    CHECK(tmail_sign_in_code(s, 10'000, &code, &err) == status_ok);
    CHECK(str_eq(buf_str(&code), STR("c0de")));
    platform_stream_close(&browser);
    tmail_sign_in_free(s);
    buf_drop(&code);

    CHECK(platform_tcp_listen(0, &v4, &port, &in_use, &e) == status_ok);
    struct tmail_sign_in_kept part = {
        .state = STR("st8"), .port = port, .sockets = {atomic_load(&v4.socket)}, .sockets_len = 1};
    CHECK(tmail_sign_in_resume(&client, &part, &s, &err) == status_failed);
    CHECK(s == nullptr);
}

static void a_refused_sign_in_is_said(void) {
    enum tmail_oauth_return answer = tmail_oauth_not_ours;
    struct buf text;
    buf_init(&text, heap());
    uint16_t status = 0;
    const char *page = "";
    struct tmail_err err;
    CHECK(tmail_oauth_callback(STR("GET"), STR("/?error=access_denied&error_description=The+user+said+no&state=s"),
                               STR("s"), &answer, &text, &status, &page, &err) == status_ok);
    CHECK(answer == tmail_oauth_refused);
    CHECK(has(buf_str(&text), "The user said no"));
    CHECK(status == 200);
    // Not a GET: closed unanswered.
    CHECK(tmail_oauth_callback(STR("POST"), STR("/"), STR("s"), &answer, &text, &status, &page, &err) ==
          status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("not a request")));
    // No code: a 400, and not taken.
    CHECK(tmail_oauth_callback(STR("GET"), STR("/?state=s&code="), STR("s"), &answer, &text, &status, &page, &err) ==
          status_ok);
    CHECK(answer == tmail_oauth_not_ours);
    CHECK(status == 400);
    CHECK(str_eq(str_from(page), STR("No code came back.")));
    buf_drop(&text);
}

int main(void) {
    // mbedTLS's PSA is set up once and kept, before what's counted.
    struct error e;
    CHECK(netclient_crypto_start(&e) == status_ok);
    size_t before = alloc_live();
    the_browser_comes_back_to_tuimail_on_both_loopback_addresses();
    the_pkce_challenge_is_rfc_7636s();
    forms_and_queries_go_both_ways();
    providers_and_clients_come_from_the_servers();
    a_refusal_is_its_code_and_not_the_providers_words();
    tokens_are_checked_and_a_lost_sign_in_is_said();
    the_browser_comes_back_with_the_code_and_only_ours_counts();
    microsofts_link_comes_back_to_localhost();
    a_sign_in_given_up_or_too_slow_ends_its_wait();
    a_refused_sign_in_is_said();
    a_sign_in_handed_across_takes_the_browsers_code();
    CHECK(alloc_live() == before);
    return check_end("oauth");
}
