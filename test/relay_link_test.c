// relay/client.rs's and relay/pc.rs's tests carried over: a PC against the stand-in session.
#include "../src/app.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform/core.h"
#include "sqlite_world.h"
#include "stand_in.h"

#define A alloc_heap()

static bool has(str text, const char *part) {
    return str_find(text, str_from(part)) < text.len;
}

static void addresses_are_tls_but_to_this_computer(void) {
    struct tmail_relay_address a;
    struct tmail_err err;
    CHECK(tmail_relay_address_parse(STR("https://tuimail.home.romaine.life"), &a, &err) == status_ok);
    CHECK(str_eq(buf_str(&a.host), STR("tuimail.home.romaine.life")) && a.port == 443 && a.tls);
    tmail_relay_address_drop(&a);
    CHECK(tmail_relay_address_parse(STR("https://x.y:8443/"), &a, &err) == status_ok);
    CHECK(a.port == 8443 && str_eq(buf_str(&a.host), STR("x.y")));
    tmail_relay_address_drop(&a);
    CHECK(tmail_relay_address_parse(STR("http://127.0.0.1:9"), &a, &err) == status_ok);
    CHECK(!a.tls && a.port == 9);
    tmail_relay_address_drop(&a);
    CHECK(tmail_relay_address_parse(STR("http://tuimail.home.romaine.life"), &a, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("\"http://tuimail.home.romaine.life\": mail goes to the session only over TLS")));
    CHECK(tmail_relay_address_parse(STR("ftp://x.y"), &a, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("\"ftp://x.y\" isn't an https:// address")));
    CHECK(tmail_relay_address_parse(STR("https://x y"), &a, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("\"https://x y\" isn't a host name")));
    CHECK(tmail_relay_address_parse(STR("https://x.y:port"), &a, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("\"https://x.y:port\" has no port number after its ':'")));
}

// --- The client ---------------------------------------------------------------------------------------------

struct heard_here {
    struct platform_queue *messages; // struct tmail_from_session
};

static void heard_message(void *self, struct tmail_from_session *m) {
    struct heard_here *h = self;
    if (!platform_queue_send(h->messages, m)) {
        tmail_from_session_drop(m);
    }
}

static void heard_end(void *self) {
    (void)self;
}

static bool next_from(struct heard_here *h, struct tmail_from_session *out) {
    bool got = platform_queue_recv_ms(h->messages, out, STAND_IN_WAIT_MS) == platform_recv_got;
    if (!got) {
        fprintf(stderr, "the session said nothing in time\n");
    }
    return got;
}

// The session's worker answers a request by saying it's connecting.
static void answer_connecting(void *ctx, const struct tmail_to_session *m, struct stand_in_replies *out) {
    (void)ctx;
    if (m->kind != tmail_to_session_request || m->request.kind != tmail_request_folders) {
        return;
    }
    struct tmail_from_session *reply = DECL_PUSH(*out, A);
    tmail_from_session_init(reply, tmail_from_session_event, A);
    buf_put(&reply->account, buf_str(&m->account));
    reply->event.state.kind = tmail_state_connecting;
}

static void what_a_pc_sends_reaches_the_session_and_its_answers_come_back(void) {
    static const char *const accounts[] = {"a"};
    struct stand_in session;
    stand_in_start(&session, accounts, 1, answer_connecting, nullptr);
    struct heard_here here = {.messages = platform_queue_new(A, sizeof(struct tmail_from_session))};
    struct tmail_relay_sink sink = {.self = &here, .message = heard_message, .ended = heard_end};
    struct tmail_relay *conn = nullptr;
    struct tmail_err err;
    CHECK(tmail_relay_connect(&session.address, stand_in_tokens(), nullptr, sink, &conn, &err) == status_ok);
    if (conn != nullptr) {
        struct tmail_from_session m;
        if (next_from(&here, &m)) {
            CHECK(m.kind == tmail_from_session_accounts && m.accounts.len == 1 &&
                  str_eq(buf_str(&m.accounts.items[0]), STR("a")));
            tmail_from_session_drop(&m);
        }
        struct tmail_to_session ask;
        tmail_to_session_init(&ask, tmail_to_session_request, A);
        buf_put(&ask.account, STR("a"));
        CHECK(tmail_relay_send(conn, &ask));
        struct tmail_to_session heard;
        if (stand_in_next_heard(&session, &heard)) {
            CHECK(heard.kind == tmail_to_session_request && heard.request.kind == tmail_request_folders &&
                  str_eq(buf_str(&heard.account), STR("a")));
            tmail_to_session_drop(&heard);
        }
        if (next_from(&here, &m)) {
            CHECK(m.kind == tmail_from_session_event && str_eq(buf_str(&m.account), STR("a")) &&
                  m.event.kind == tmail_event_state && m.event.state.kind == tmail_state_connecting);
            tmail_from_session_drop(&m);
        }
        tmail_relay_close(conn);
    }
    stand_in_stop(&session);
    struct tmail_from_session left;
    while (platform_queue_try_recv(here.messages, &left)) {
        tmail_from_session_drop(&left);
    }
    platform_queue_unref(here.messages);
}

STATUS static enum status bad_token(void *self, struct netclient_cancel *cancel, struct buf *out,
                                    struct tmail_err *err) {
    (void)self;
    (void)cancel;
    (void)err;
    buf_put(out, STR("not a token"));
    return status_ok;
}

static void a_token_the_session_refuses_is_said_so(void) {
    struct stand_in session;
    stand_in_start(&session, nullptr, 0, nullptr, nullptr);
    struct tmail_relay_sink sink = {.message = heard_message, .ended = heard_end};
    struct tmail_relay *conn = nullptr;
    struct tmail_err err;
    struct tmail_token_source bad = {.get = bad_token};
    CHECK(tmail_relay_connect(&session.address, bad, nullptr, sink, &conn, &err) == status_failed);
    CHECK(has(tmail_err_text(&err), "refused this PC's token"));
    stand_in_stop(&session);
}

// --- The link ------------------------------------------------------------------------------------------------

// A port on this computer nothing answers.
static uint16_t closed_port(void) {
    struct platform_tcp_listener l;
    uint16_t port = 0;
    bool in_use = false;
    struct error e;
    CHECK(platform_tcp_listen(0, &l, &port, &in_use, &e) == status_ok);
    platform_tcp_listener_close(&l);
    return port;
}

static void set(struct buf *field, str text) {
    buf_drop(field);
    buf_init(field, A);
    buf_put(field, text);
}

static struct tmail_credentials *creds_at(uint16_t port) {
    struct tmail_account account;
    tmail_account_init(&account, A);
    set(&account.name, STR("A"));
    set(&account.email, STR("a@example.com"));
    set(&account.host, STR("127.0.0.1"));
    account.port.some = true;
    account.port.value = port;
    account.security = tmail_security_none;
    set(&account.smtp_host, STR("127.0.0.1"));
    account.smtp_port.some = true;
    account.smtp_port.value = port;
    account.smtp_security = tmail_security_none;
    struct tmail_credentials *creds = tmail_credentials_new(&account, false);
    decl_drop(&tmail_account_decl, &account);
    return creds;
}

struct events {
    struct platform_queue *q; // struct tmail_event
};

static void to_events(void *self, struct tmail_event *e) {
    struct events *events = self;
    if (!platform_queue_send(events->q, e)) {
        tmail_event_drop(e);
    }
}

static void events_drop(struct events *events) {
    struct tmail_event e;
    while (platform_queue_try_recv(events->q, &e)) {
        tmail_event_drop(&e);
    }
    platform_queue_unref(events->q);
}

// Waits for an event pick takes, passing over others; false when none came in time. A picked event
// is kept in *out.
static bool until(struct events *events, bool (*pick)(const struct tmail_event *e), struct tmail_event *out) {
    uint64_t end = platform_timer_ms() + STAND_IN_WAIT_MS;
    for (;;) {
        uint64_t now = platform_timer_ms();
        if (now >= end || platform_queue_recv_ms(events->q, out, end - now) != platform_recv_got) {
            fprintf(stderr, "no such event in time\n");
            return false;
        }
        if (pick(out)) {
            return true;
        }
        tmail_event_drop(out);
    }
}

static bool offline_no_server(const struct tmail_event *e) {
    return e->kind == tmail_event_state && e->state.kind == tmail_state_offline &&
           str_eq(buf_str(&e->state.why), STR("the server didn't answer"));
}

static void answer_offline(void *ctx, const struct tmail_to_session *m, struct stand_in_replies *out) {
    (void)ctx;
    if (m->kind != tmail_to_session_request || m->request.kind != tmail_request_folders) {
        return;
    }
    struct tmail_from_session *reply = DECL_PUSH(*out, A);
    tmail_from_session_init(reply, tmail_from_session_event, A);
    buf_put(&reply->account, buf_str(&m->account));
    reply->event.state.kind = tmail_state_offline;
    buf_put(&reply->event.state.why, STR("the server didn't answer"));
}

static void ask(struct tmail_worker *w, enum tmail_request_kind kind) {
    struct tmail_request r;
    tmail_request_init(&r, kind, A);
    tmail_worker_ask(w, &r);
}

static void an_accounts_requests_reach_the_session_and_its_events_come_back(void) {
    static const char *const accounts[] = {"a@example.com"};
    struct stand_in session;
    stand_in_start(&session, accounts, 1, answer_offline, nullptr);
    struct tmail_session_link *link = tmail_session_link_start(&session.address, stand_in_tokens());
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_credentials *creds = creds_at(closed_port());
    struct tmail_worker *w =
        tmail_session_link_spawn(link, creds, nullptr, (struct tmail_sink){.self = &events, .event = to_events});
    CHECK(tmail_worker_is_remote(w));
    tmail_worker_give_sign_in(w, STR("refresh"));
    ask(w, tmail_request_folders);
    struct tmail_event e;
    if (until(&events, offline_no_server, &e)) {
        tmail_event_drop(&e);
    }
    // The session was told, in order: the account is open, the sign-in made here, the request.
    struct tmail_to_session heard;
    if (stand_in_next_heard(&session, &heard)) {
        CHECK(heard.kind == tmail_to_session_open && str_eq(buf_str(&heard.account), STR("a@example.com")));
        tmail_to_session_drop(&heard);
    }
    if (stand_in_next_heard(&session, &heard)) {
        CHECK(heard.kind == tmail_to_session_credential && str_eq(buf_str(&heard.account), STR("a@example.com")) &&
              str_eq(buf_str(&heard.text), STR("refresh")));
        tmail_to_session_drop(&heard);
    }
    if (stand_in_next_heard(&session, &heard)) {
        CHECK(heard.kind == tmail_to_session_request && heard.request.kind == tmail_request_folders &&
              str_eq(buf_str(&heard.account), STR("a@example.com")));
        tmail_to_session_drop(&heard);
    }
    tmail_worker_stop(w);
    tmail_session_link_stop(link);
    tmail_credentials_unref(creds);
    stand_in_stop(&session);
    events_drop(&events);
}

static bool connecting_not_failed(const struct tmail_event *e) {
    CHECK(!(e->kind == tmail_event_failed && str_eq(buf_str(&e->what), STR("listing folders"))));
    return e->kind == tmail_event_state && e->state.kind == tmail_state_connecting;
}

static void a_request_made_before_the_link_connects_waits_for_it(void) {
    static const char *const accounts[] = {"a@example.com"};
    struct stand_in session;
    stand_in_start(&session, accounts, 1, answer_connecting, nullptr);
    struct tmail_session_link *link = tmail_session_link_start(&session.address, stand_in_tokens());
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_credentials *creds = creds_at(closed_port());
    struct tmail_worker *w =
        tmail_session_link_spawn(link, creds, nullptr, (struct tmail_sink){.self = &events, .event = to_events});
    // Asked at once, as the app does as it starts, before the link has connected: it waits for
    // the session rather than failing, and the session answers it.
    tmail_worker_give_sign_in(w, STR("refresh"));
    ask(w, tmail_request_folders);
    struct tmail_event e;
    if (until(&events, connecting_not_failed, &e)) {
        tmail_event_drop(&e);
    }
    bool asked = false;
    struct tmail_to_session heard;
    while (!asked && stand_in_next_heard(&session, &heard)) {
        asked = heard.kind == tmail_to_session_request && heard.request.kind == tmail_request_folders;
        tmail_to_session_drop(&heard);
    }
    CHECK(asked);
    tmail_worker_stop(w);
    tmail_session_link_stop(link);
    tmail_credentials_unref(creds);
    stand_in_stop(&session);
    events_drop(&events);
}

static bool offline_for_the_session(const struct tmail_event *e) {
    return e->kind == tmail_event_state && e->state.kind == tmail_state_offline &&
           has(buf_str(&e->state.why), "session");
}

static bool waiting(const struct tmail_event *e) {
    return e->kind == tmail_event_waiting;
}

static bool failed(const struct tmail_event *e) {
    return e->kind == tmail_event_failed;
}

static void while_the_session_is_out_of_reach_reads_fail_changes_wait_and_sends_dont_go(void) {
    struct tmail_relay_address address = {.port = closed_port()};
    buf_init(&address.host, A);
    buf_put(&address.host, STR("127.0.0.1"));
    struct tmail_session_link *link = tmail_session_link_start(&address, stand_in_tokens());
    tmail_relay_address_drop(&address);
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_credentials *creds = creds_at(closed_port());
    struct tmail_worker *w =
        tmail_session_link_spawn(link, creds, nullptr, (struct tmail_sink){.self = &events, .event = to_events});
    struct tmail_event e;
    if (until(&events, offline_for_the_session, &e)) {
        tmail_event_drop(&e);
    }
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_flag, A);
    buf_put(&r.folder, STR("INBOX"));
    *DECL_PUSH(r.uids, A) = 1;
    r.flag = tmail_flag_seen;
    r.on = true;
    r.uidvalidity = 1;
    tmail_worker_ask(w, &r);
    if (until(&events, waiting, &e)) {
        CHECK(e.count == 1);
        tmail_event_drop(&e);
    }
    tmail_request_init(&r, tmail_request_sync, A);
    buf_put(&r.folder, STR("INBOX"));
    r.count = 10;
    tmail_worker_ask(w, &r);
    if (until(&events, failed, &e)) {
        tmail_event_drop(&e);
    }
    str to = STR("b@example.com");
    struct tmail_err err;
    CHECK(tmail_worker_send(w, STR("a@example.com"), &to, 1, STR("x"), &err) == status_failed);
    CHECK(has(tmail_err_text(&err), "can't reach tuimail's session"));
    tmail_worker_stop(w);
    tmail_session_link_stop(link);
    tmail_credentials_unref(creds);
    events_drop(&events);
}

static const char archived_raw[] =
    "From: ann@example.com\r\nSubject: Boat insurance\r\nMessage-ID: <b@x>\r\n\r\nRenewal attached.\r\n";

static void answer_archive(void *ctx, const struct tmail_to_session *m, struct stand_in_replies *out) {
    (void)ctx;
    if (m->kind == tmail_to_session_search_archive && str_eq(buf_str(&m->text), STR("renewal"))) {
        struct tmail_from_session *reply = DECL_PUSH(*out, A);
        tmail_from_session_init(reply, tmail_from_session_found, A);
        reply->id = m->id;
        struct tmail_found *f = DECL_PUSH(reply->found, A);
        tmail_found_init(f, A);
        f->id = 41;
        buf_put(&f->sender, STR("ann@example.com"));
        buf_put(&f->subject, STR("Boat insurance"));
        struct tmail_place *p = DECL_PUSH(f->places, A);
        buf_init(&p->account, A);
        buf_init(&p->folder, A);
        buf_put(&p->account, STR("a"));
        buf_put(&p->folder, STR("INBOX"));
    } else if (m->kind == tmail_to_session_read_archived && m->message == 41) {
        struct tmail_from_session *reply = DECL_PUSH(*out, A);
        tmail_from_session_init(reply, tmail_from_session_archived, A);
        reply->id = m->id;
        buf_put(&reply->bytes, STR(archived_raw));
    }
}

static void a_pc_searches_and_reads_the_sessions_archive(void) {
    static const char *const accounts[] = {"a@example.com"};
    struct stand_in session;
    stand_in_start(&session, accounts, 1, answer_archive, nullptr);
    struct tmail_session_link *link = tmail_session_link_start(&session.address, stand_in_tokens());
    // An account's opening is heard once the link is up: then the archive is asked.
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_credentials *creds = creds_at(closed_port());
    struct tmail_worker *w =
        tmail_session_link_spawn(link, creds, nullptr, (struct tmail_sink){.self = &events, .event = to_events});
    struct tmail_to_session heard;
    if (stand_in_next_heard(&session, &heard)) {
        CHECK(heard.kind == tmail_to_session_open);
        tmail_to_session_drop(&heard);
    }
    struct tmail_founds found = {0};
    bool search_failed = true;
    struct buf error;
    buf_init(&error, A);
    tmail_session_link_search_archive(link, STR("renewal"), &found, &search_failed, &error);
    CHECK(!search_failed && found.len == 1);
    if (found.len == 1) {
        struct tmail_found *f = &found.items[0];
        CHECK(f->id == 41 && f->date == 0 && str_eq(buf_str(&f->sender), STR("ann@example.com")) &&
              str_eq(buf_str(&f->subject), STR("Boat insurance")) && f->places.len == 1);
        CHECK(f->places.len == 1 && str_eq(buf_str(&f->places.items[0].folder), STR("INBOX")) &&
              !f->places.items[0].still);
    }
    tmail_founds_drop(&found);
    enum tmail_answer answer = tmail_answer_failed;
    struct buf bytes;
    buf_init(&bytes, A);
    tmail_session_link_read_archived(link, 41, &answer, &bytes);
    CHECK(answer == tmail_answer_found && str_eq(buf_str(&bytes), STR(archived_raw)));
    buf_drop(&bytes);
    buf_drop(&error);
    tmail_worker_stop(w);
    tmail_session_link_stop(link);
    tmail_credentials_unref(creds);
    stand_in_stop(&session);
    events_drop(&events);
}

// --- Home tokens -------------------------------------------------------------------------------------------

// What a stand-in for ix/auth-client's home token was asked, and what it answers.
static struct {
    int asked;
    char role[32];
    bool had_cancel;
    const char *token; // nullptr: it fails as auth-client does
    bool wait;         // waits until its cancel ends, then fails
} asked;

STATUS static enum status stand_in_home_token(struct netclient_cancel *cancel, str role, struct authclient_credentials *c,
                                              struct authclient_error *err) {
    asked.asked++;
    (void)snprintf(asked.role, sizeof asked.role, "%.*s", (int)role.len, role.ptr);
    asked.had_cancel = cancel != nullptr;
    authclient_credentials_init(c);
    if (asked.wait) {
        enum netclient_ended why = netclient_cancel_wait(cancel);
        *err = (struct authclient_error){};
        str words = netclient_ended_text(why);
        error_set(&err->text, "%.*s", (int)words.len, words.ptr);
        return status_failed;
    }
    if (asked.token == nullptr) {
        *err = (struct authclient_error){.auth = true, .detail_at = 18};
        error_set(&err->text, "machine sign-in: this machine is not registered; run romaine-auth enroll");
        return status_failed;
    }
    buf_put(&c->token, str_from(asked.token));
    return status_ok;
}

static const struct tmail_home_asker stand_in_asker = {.ask = stand_in_home_token};

static void a_pc_signs_in_to_the_session_with_its_home_token(void) {
    CHECK(tmail_home_auth_client.ask == authclient_home_token);
    asked = (typeof(asked)){.token = STAND_IN_TOKEN};
    struct stand_in session;
    stand_in_start(&session, nullptr, 0, nullptr, nullptr);
    struct tmail_relay_sink sink = {.message = heard_message, .ended = heard_end};
    struct heard_here here = {.messages = platform_queue_new(A, sizeof(struct tmail_from_session))};
    sink.self = &here;
    struct tmail_relay *conn = nullptr;
    struct tmail_err err;
    CHECK(tmail_relay_connect(&session.address, tmail_home_tokens(&stand_in_asker), nullptr, sink, &conn, &err) ==
          status_ok);
    CHECK(asked.asked == 1 && strcmp(asked.role, "tuimail") == 0 && asked.had_cancel);
    if (conn != nullptr) {
        struct tmail_from_session m;
        if (next_from(&here, &m)) {
            CHECK(m.kind == tmail_from_session_accounts);
            tmail_from_session_drop(&m);
        }
        tmail_relay_close(conn);
    }
    stand_in_stop(&session);
    struct tmail_from_session left;
    while (platform_queue_try_recv(here.messages, &left)) {
        tmail_from_session_drop(&left);
    }
    platform_queue_unref(here.messages);
}

static void a_home_token_that_cant_be_had_is_said_so(void) {
    struct tmail_token_source tokens = tmail_home_tokens(&stand_in_asker);
    struct buf token;
    buf_init(&token, A);
    struct tmail_err err;
    // auth-client's words, after what was being done.
    asked = (typeof(asked)){};
    struct tmail_relay_address nowhere;
    CHECK(tmail_relay_address_parse(STR("http://127.0.0.1:9"), &nowhere, &err) == status_ok);
    struct tmail_relay_sink sink = {.message = heard_message, .ended = heard_end};
    struct tmail_relay *conn = nullptr;
    CHECK(tmail_relay_connect(&nowhere, tokens, nullptr, sink, &conn, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("cannot get a token for the session: machine sign-in: this machine is not "
                                           "registered; run romaine-auth enroll")));
    CHECK(tmail_class_eq(err.class, TMAIL_CLASS(other)));
    tmail_relay_address_drop(&nowhere);
    // An empty token is no token.
    asked = (typeof(asked)){.token = ""};
    CHECK(tokens.get(tokens.self, nullptr, &token, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("the home token is empty")) && token.len == 0);
    // Stopping ends the wait for one, and isn't a timeout.
    asked = (typeof(asked)){.wait = true};
    struct netclient_cancel *stop = netclient_cancel_new();
    netclient_cancel_cancel(stop);
    CHECK(tokens.get(tokens.self, stop, &token, &err) == status_failed);
    CHECK(asked.asked == 1 && tmail_class_eq(err.class, TMAIL_CLASS(other)) &&
          str_eq(tmail_err_text(&err), STR("context canceled")));
    netclient_cancel_unref(stop);
    buf_drop(&token);
}

// --- A sign-in kept from before the session -------------------------------------------------------------

// The session can't sign the account in until it's given a sign-in; once given one, it's online.
static void answer_needs_a_sign_in(void *ctx, const struct tmail_to_session *m, struct stand_in_replies *out) {
    (void)ctx;
    if (m->kind != tmail_to_session_open && m->kind != tmail_to_session_credential) {
        return;
    }
    struct tmail_from_session *reply = DECL_PUSH(*out, A);
    tmail_from_session_init(reply, tmail_from_session_event, A);
    buf_put(&reply->account, buf_str(&m->account));
    reply->event.kind = tmail_event_state;
    reply->event.state.kind = m->kind == tmail_to_session_open ? tmail_state_need_password : tmail_state_online;
}

// app.rs's offer_kept_sign_in, which the Rust didn't test: a PC's keychain sign-in from before the
// session goes to the session once it can't sign the account in, and once the account is online
// through it, the keychain keeps nothing for it.
static void a_pcs_kept_sign_in_goes_to_the_session_and_leaves_the_keychain(void) {
    if (!tmail_init_keychain()) {
        (void)printf("a_pcs_kept_sign_in_goes_to_the_session_and_leaves_the_keychain: SKIPPED, no keychain\n");
        return;
    }
    char email[80];
    uint64_t r = 0;
    struct error e;
    CHECK(platform_random(&r, sizeof r, &e) == status_ok);
    int len = snprintf(email, sizeof email, "tuimail-c-test-%llx@outlook.com", (unsigned long long)r);
    struct tmail_account account;
    tmail_account_init(&account, A);
    struct buf *fields[] = {&account.email, &account.host, &account.smtp_host, &account.oauth_client_id};
    const str values[] = {{email, (size_t)len}, STR("outlook.office365.com"), STR("smtp-mail.outlook.com"),
                          STR("my-app")};
    for (size_t k = 0; k < 4; k++) {
        buf_drop(fields[k]);
        buf_init(fields[k], A);
        buf_put(fields[k], values[k]);
    }
    account.auth = tmail_auth_oauth2;
    CHECK(tmail_oauth_built_in(&account));
    struct buf id;
    buf_init(&id, A);
    tmail_account_id(&account, &id);
    buf_put_byte(&id, 0);
    struct buf key;
    buf_init(&key, A);
    tmail_token_key(str_from(id.ptr), &key);
    struct tmail_err err;
    if (tmail_keychain_set(buf_str(&key), STR("kept-refresh"), &err) != status_ok) {
        (void)printf("a_pcs_kept_sign_in_goes_to_the_session_and_leaves_the_keychain: SKIPPED, no keychain in this "
                     "session: %s\n",
                     err.e.text);
        decl_drop(&tmail_account_decl, &account);
        buf_drop(&key);
        buf_drop(&id);
        return;
    }
    const char *const accounts[] = {id.ptr};
    struct stand_in session;
    stand_in_start(&session, accounts, 1, answer_needs_a_sign_in, nullptr);

    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, A);
    struct tmail_app app;
    tmail_app_init(&app, A, &store, &settings, nullptr, 0, true, nullptr, false);
    app.link = tmail_session_link_start(&session.address, stand_in_tokens());
    (void)tmail_app_add_account(&app, &account);
    CHECK(app.accounts.items[0].worker != nullptr && tmail_worker_is_remote(app.accounts.items[0].worker));

    // Online, it says so, and the keychain's entry goes.
    struct buf kept;
    buf_init(&kept, A);
    bool found = true;
    bool said = false;
    uint64_t end = platform_timer_ms() + STAND_IN_WAIT_MS;
    while (platform_timer_ms() < end && (!said || found)) {
        (void)tmail_app_wait_event(&app, 100);
        said = said || (app.has_status && has(buf_str(&app.status.text), "its sign-in is the session's now"));
        if (said && app.jobs.len == 0) {
            buf_clear(&kept);
            CHECK(tmail_keychain_get(buf_str(&key), &kept, &found, &err) == status_ok);
        }
    }
    CHECK(said && !found);
    CHECK(app.accounts.items[0].state.kind == tmail_state_online && !app.status.error);

    // The session was told the account is open, then given the sign-in this PC kept.
    struct tmail_to_session heard;
    if (stand_in_next_heard(&session, &heard)) {
        CHECK(heard.kind == tmail_to_session_open);
        tmail_to_session_drop(&heard);
    }
    bool given = false;
    while (!given && stand_in_next_heard(&session, &heard)) {
        given = heard.kind == tmail_to_session_credential;
        CHECK(!given || str_eq(buf_str(&heard.text), STR("kept-refresh")));
        tmail_to_session_drop(&heard);
    }
    CHECK(given);

    // Asked again, nothing is kept to offer: the account needs signing in, said once.
    struct tmail_event again;
    tmail_event_init(&again, tmail_event_state, A);
    again.state.kind = tmail_state_need_password;
    tmail_app_on_worker(&app, 0, &again);
    CHECK(app.status.error && has(buf_str(&app.status.text), "needs you to sign in"));
    CHECK(app.accounts.items[0].state.kind == tmail_state_need_password);

    (void)tmail_keychain_delete(buf_str(&key), &err);
    buf_drop(&kept);
    tmail_app_drop(&app);
    stand_in_stop(&session);
    decl_drop(&tmail_account_decl, &account);
    buf_drop(&key);
    buf_drop(&id);
}

int main(void) {
    struct error e;
    CHECK(netclient_crypto_start(&e) == status_ok);
    // netclient keeps process-wide state from its first connection until exit: made before the count.
    what_a_pc_sends_reaches_the_session_and_its_answers_come_back();
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process), and so
    // are the system's certificates, which an account's trust starts from.
    (void)tmail_is_alphanumeric(0xE9);
    struct netclient_tls_trust *trust = nullptr;
    struct tmail_err err;
    CHECK(tmail_tls_trust(STR(""), &trust, &err) == status_ok);
    netclient_tls_trust_free(trust);
    size_t before = alloc_live();
    // SQLite starts in sqlite_world_memory, inside what's counted: what it keeps until it's shut
    // down goes back at the sqlite3_shutdown below (the app's store, in the kept sign-in's test).
    sqlite_world_memory();
    addresses_are_tls_but_to_this_computer();
    what_a_pc_sends_reaches_the_session_and_its_answers_come_back();
    a_token_the_session_refuses_is_said_so();
    an_accounts_requests_reach_the_session_and_its_events_come_back();
    a_request_made_before_the_link_connects_waits_for_it();
    while_the_session_is_out_of_reach_reads_fail_changes_wait_and_sends_dont_go();
    a_pc_searches_and_reads_the_sessions_archive();
    a_pc_signs_in_to_the_session_with_its_home_token();
    a_home_token_that_cant_be_had_is_said_so();
    a_pcs_kept_sign_in_goes_to_the_session_and_leaves_the_keychain();
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("relay_link_test");
}
