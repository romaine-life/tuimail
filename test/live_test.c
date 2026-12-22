// live.rs: tuimail against a real mail server, GreenMail, which speaks IMAP and SMTP over TLS with a
// certificate of its own, trusted here as an account's `certificate` is. They run where
// GREENMAIL_CERT names that certificate, as in the C suite's check-services (ORD-550), which starts
// GreenMail on the job's network with its two accounts, alice and bob, and sets IMAP_HOST,
// IMAPS_PORT and the rest (pipeline-templates' services.mjs); elsewhere they say so and pass, as
// live.rs's are ignored. Locally, with Docker, live.rs's commands start it and fetch its
// certificate; then `GREENMAIL_CERT=/tmp/greenmail.pem bootstrap test ix/tuimail=<folder>`.
//
// They share alice's and bob's mail, so they run one after another. live.rs's POP3 test isn't
// ported: the C has no POP3 (ORD-362).
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/ipc.h"
#include "platform/system.h"
#include "platform/text.h"
#include "platform/thread.h"

#include "retry.h"

#define A alloc_heap()
// How long one thing asked of the server may take (live.rs's next: 20 s).
#define LIVE_WAIT_MS 20'000u

static bool live_has(str hay, str needle) {
    return str_find(hay, needle) < hay.len;
}

// --- GreenMail's place --------------------------------------------------------------------------------

// GreenMail's address: localhost, unless it is elsewhere, as on CI's job network.
static void live_host(enum platform_env_name name, struct buf *out) {
    buf_clear(out);
    if (!platform_env(name, out) || out->len == 0) {
        buf_clear(out);
        buf_put(out, STR("localhost"));
    }
}

// usual, unless GreenMail is published elsewhere.
static uint16_t live_port(enum platform_env_name name, uint16_t usual) {
    struct buf v;
    buf_init(&v, A);
    uint32_t port = usual;
    if (platform_env(name, &v) && v.len > 0) {
        port = 0;
        for (size_t i = 0; i < v.len; i++) {
            char c = v.ptr[i];
            CHECK(c >= '0' && c <= '9' && port < 65'536);
            port = port * 10 + (uint32_t)(c - '0');
        }
        CHECK(port > 0 && port < 65'536);
    }
    buf_drop(&v);
    return (uint16_t)port;
}

static void live_set(struct buf *field, str text) {
    buf_drop(field);
    buf_init(field, A);
    buf_put(field, text);
}

// user's account at GreenMail: IMAP and SMTP over TLS, its certificate trusted.
static void live_account(struct tmail_account *account, const char *user, str cert) {
    tmail_account_init(account, A);
    struct buf text;
    buf_init(&text, A);
    live_set(&account->name, str_from(user));
    buf_format(&text, "%s@example.com", user);
    live_set(&account->email, buf_str(&text));
    buf_clear(&text);
    buf_format(&text, "%s Tester", user);
    live_set(&account->display_name, buf_str(&text));
    account->protocol = tmail_protocol_imap;
    live_host(platform_env_imap_host, &text);
    live_set(&account->host, buf_str(&text));
    account->port.some = true;
    account->port.value = live_port(platform_env_imaps_port, 3993);
    account->security = tmail_security_tls;
    live_host(platform_env_smtp_host, &text);
    live_set(&account->smtp_host, buf_str(&text));
    account->smtp_port.some = true;
    account->smtp_port.value = live_port(platform_env_smtps_port, 3465);
    account->smtp_security = tmail_security_tls;
    account->certificate.some = true;
    live_set(&account->certificate.value, cert);
    buf_drop(&text);
}

// --- Signed in ------------------------------------------------------------------------------------------

struct live {
    struct tmail_account account;
    struct tmail_credentials *creds;
    struct netclient_tls_trust *trust;
    struct tmail_endpoint incoming;
    struct tmail_endpoint smtp;
};

// Says why something the test needs failed, if it did.
static bool live_ok(enum status s, const char *what, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "%s: %s\n", what, err->e.text);
    }
    return s == status_ok;
}

static bool live_start(struct live *l, const char *user, str cert, str secret) {
    *l = (struct live){0};
    live_account(&l->account, user, cert);
    struct tmail_err err;
    if (!live_ok(tmail_tls_trust(cert, &l->trust, &err), "GreenMail's certificate", &err)) {
        return false;
    }
    l->creds = tmail_credentials_new(&l->account, false);
    tmail_credentials_set(l->creds, secret);
    l->incoming = (struct tmail_endpoint){.host = buf_str(&l->account.host),
                                          .port = l->account.port.value,
                                          .security = l->account.security,
                                          .trust = l->trust};
    l->smtp = (struct tmail_endpoint){.host = buf_str(&l->account.smtp_host),
                                      .port = l->account.smtp_port.value,
                                      .security = l->account.smtp_security,
                                      .trust = l->trust};
    return true;
}

static void live_drop(struct live *l) {
    if (l->creds != nullptr) {
        tmail_credentials_unref(l->creds);
    }
    netclient_tls_trust_free(l->trust);
    decl_drop(&tmail_account_decl, &l->account);
}

// A message from from to to, its subject and a body naming it, sent as tuimail sends.
static bool live_send(struct live *from, const char *to, str subject) {
    struct tmail_draft draft;
    tmail_draft_init(&draft, A);
    buf_put(&draft.to, str_from(to));
    buf_put(&draft.subject, subject);
    buf_format(&draft.body, "Body of %.*s.\nhttps://example.com/%.*s\n", (int)subject.len, subject.ptr,
               (int)subject.len, subject.ptr);
    struct buf id;
    buf_init(&id, A);
    struct error e;
    struct tmail_err err;
    struct tmail_built built = {0};
    bool made = tmail_new_message_id(buf_str(&from->account.email), &id, &e) == status_ok &&
                tmail_build(&draft, &from->account, buf_str(&id), platform_unix_ms() / 1000, false, &built, A, &e) ==
                    status_ok;
    bool ok = made && built.rcpts.len == 1;
    struct tmail_smtp s;
    if (ok && live_ok(tmail_smtp_login_with(from->creds, &from->smtp, &s, &err), "signing in to send", &err)) {
        str rcpt = buf_str(&built.rcpts.items[0]);
        ok = live_ok(tmail_smtp_send_mail(&s, buf_str(&built.from), &rcpt, 1, buf_str(&built.raw), &err), "sending",
                     &err);
        (void)tmail_smtp_quit(&s, &err);
        tmail_smtp_drop(&s);
    } else {
        ok = false;
    }
    if (made) {
        tmail_built_drop(&built);
    }
    buf_drop(&id);
    tmail_draft_drop(&draft);
    return ok;
}

// what, then a number no other run had.
static void live_unique(const char *what, struct buf *out) {
    uint64_t n = 0;
    struct error err;
    CHECK(platform_random(&n, sizeof n, &err) == status_ok);
    buf_format(out, "%s-%llx", what, (unsigned long long)n);
}

// --- What a folder has ----------------------------------------------------------------------------------

// The headers of everything in folder, which stays selected; its UIDVALIDITY.
static uint32_t live_headers(struct tmail_imap *im, const char *folder, struct tmail_headers *out) {
    struct tmail_err err;
    struct tmail_imap_selected selected;
    if (!live_ok(tmail_imap_select(im, str_from(folder), &selected, &err), "opening a folder", &err)) {
        return 0;
    }
    uint32_t uidvalidity = selected.uidvalidity;
    tmail_imap_selected_drop(&selected);
    struct tmail_u32s uids = {0};
    if (live_ok(tmail_imap_search(im, STR("ALL"), &uids, &err), "searching", &err) && uids.len > 0) {
        (void)live_ok(tmail_imap_headers(im, uids.items, uids.len, out, &err), "headers", &err);
    }
    tmail_u32s_drop(&uids);
    return uidvalidity;
}

static size_t live_titled(const struct tmail_headers *list, str subject, uint32_t *uids, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < list->len && n < cap; i++) {
        if (str_eq(buf_str(&list->items[i].summary.subject), subject)) {
            uids[n++] = list->items[i].uid;
        }
    }
    return n;
}

// The flags of uid in the selected folder are flagged, not seen, and these tags.
static bool live_flags_are(struct tmail_imap *im, uint32_t uid, const char *const *tags, size_t n) {
    struct tmail_uid_flags_list list = {0};
    struct tmail_err err;
    bool same = live_ok(tmail_imap_flags(im, uid, uid, &list, &err), "flags", &err) && list.len == 1 &&
                list.items[0].flags.flagged && !list.items[0].flags.seen && list.items[0].flags.tags.len == n;
    for (size_t i = 0; same && i < n; i++) {
        same = str_eq(buf_str(&list.items[0].flags.tags.items[i]), str_from(tags[i]));
    }
    tmail_uid_flags_list_drop(&list);
    return same;
}

// --- What is asked of it -------------------------------------------------------------------------------

static void live_request(struct tmail_request *r, enum tmail_request_kind kind, const char *folder,
                         uint32_t uidvalidity, const uint32_t *uids, size_t n) {
    tmail_request_init(r, kind, A);
    buf_put(&r->folder, str_from(folder));
    r->uidvalidity = uidvalidity;
    for (size_t i = 0; i < n; i++) {
        *DECL_PUSH(r->uids, A) = uids[i];
    }
}

// Asks r (dropped); out is the caller's when it's done.
static bool live_do(struct tmail_imap *im, struct tmail_request *r, struct tmail_made *out) {
    struct tmail_err err;
    bool ok = live_ok(tmail_imap_handle(im, r, out, &err), "a change", &err);
    tmail_request_drop(r);
    return ok;
}

static bool live_tag(struct tmail_imap *im, uint32_t uidvalidity, uint32_t uid, const char *tag, bool on) {
    struct tmail_request r;
    struct tmail_made made;
    live_request(&r, tmail_request_tag, "INBOX", uidvalidity, &uid, 1);
    buf_put(&r.tag, str_from(tag));
    r.on = on;
    return live_do(im, &r, &made);
}

static bool live_append(struct tmail_imap *im, const char *folder, str raw, bool seen) {
    struct tmail_request r;
    struct tmail_made made;
    live_request(&r, tmail_request_append, folder, 0, nullptr, 0);
    buf_put(&r.raw, raw);
    r.flags.seen = seen;
    return live_do(im, &r, &made);
}

// Moved to Archive, found there by its Message-ID and size and moved back, and a second time nothing's there.
static void live_moves_and_undoes(struct tmail_imap *im, uint32_t uidvalidity, const struct tmail_header *h) {
    struct tmail_request r;
    struct tmail_made moved = {0};
    live_request(&r, tmail_request_move, "INBOX", uidvalidity, &h->uid, 1);
    buf_put(&r.to, STR("Archive"));
    CHECK(live_do(im, &r, &moved) && moved.to_uidvalidity != 0 && moved.floor != 0);
    for (size_t round = 0; round < 2; round++) {
        struct tmail_made back = {0};
        live_request(&r, tmail_request_move_back, "Archive", moved.to_uidvalidity, nullptr, 0);
        r.floor = moved.floor;
        buf_put(&r.to, STR("INBOX"));
        struct tmail_moved_id *m = DECL_PUSH(r.moved, A);
        buf_init(&m->id, A);
        buf_put(&m->id, buf_str(&h->summary.message_id));
        m->size = h->size;
        m = DECL_PUSH(r.moved, A);
        buf_init(&m->id, A);
        buf_put(&m->id, STR("nowhere@example.com"));
        CHECK(live_do(im, &r, &back) && back.uids.len == 1 - round);
        tmail_made_drop(&back);
    }
}

// Put in Archive (seen), twice, and in a folder that isn't there, which is made for it; those in Archive are then
// deleted for good.
static void live_appends_and_deletes(struct tmail_imap *im, str raw, str subject) {
    CHECK(live_append(im, "Archive", raw, true) && live_append(im, "Archive", raw, true) &&
          live_append(im, "Made by tuimail", raw, false));
    struct tmail_headers there = {0};
    uint32_t uids[4];
    uint32_t uidvalidity = live_headers(im, "Archive", &there);
    size_t n = live_titled(&there, subject, uids, 4);
    CHECK(n == 2);
    tmail_headers_drop(&there);
    struct tmail_request r;
    struct tmail_made made = {0};
    live_request(&r, tmail_request_delete, "Archive", uidvalidity, uids, n);
    CHECK(live_do(im, &r, &made) && made.all);
    (void)live_headers(im, "Archive", &there);
    CHECK(live_titled(&there, subject, uids, 4) == 0);
    tmail_headers_drop(&there);
}

// --- New mail told -------------------------------------------------------------------------------------

struct live_wait {
    struct live *l;
    bool changed;
};

static void live_wait_run(void *arg) {
    struct live_wait *w = arg;
    struct tmail_imap im;
    struct tmail_err err;
    if (!live_ok(tmail_imap_login_with(w->l->creds, &w->l->incoming, &im, &err), "signing in to wait", &err)) {
        return;
    }
    struct tmail_imap_selected selected;
    if (live_ok(tmail_imap_examine(&im, STR("INBOX"), &selected, &err), "opening the inbox", &err)) {
        tmail_imap_selected_drop(&selected);
        (void)live_ok(tmail_imap_idle(&im, LIVE_WAIT_MS, &w->changed, &err), "waiting", &err);
    }
    tmail_imap_drop(&im);
}

static void live_new_mail_is_told(struct live *alice, struct live *bob) {
    struct live_wait w = {.l = bob};
    struct platform_thread *t = nullptr;
    struct error e;
    struct buf pushed;
    buf_init(&pushed, A);
    live_unique("pushed", &pushed);
    CHECK(platform_thread_start(live_wait_run, &w, 0, "live-wait", &t, &e) == status_ok);
    // Let it get to waiting first.
    struct retry_stop *pause = retry_stop_new();
    (void)retry_pause(pause, 2000);
    retry_stop_free(pause);
    CHECK(live_send(alice, "bob@example.com", buf_str(&pushed)));
    platform_thread_join(t);
    CHECK(w.changed);
    buf_drop(&pushed);
}

// --- The tests ------------------------------------------------------------------------------------------

static void live_mail_is_read_changed_moved_and_told_of(str cert) {
    struct live alice;
    struct live bob;
    bool started = live_start(&alice, "alice", cert, STR("secret"));
    started = live_start(&bob, "bob", cert, STR("secret")) && started;
    struct buf subject;
    buf_init(&subject, A);
    live_unique("hello", &subject);
    struct tmail_imap im;
    struct tmail_err err;
    bool going = started && live_send(&alice, "bob@example.com", buf_str(&subject)) &&
                 live_ok(tmail_imap_login_with(bob.creds, &bob.incoming, &im, &err), "signing in", &err);
    CHECK(going);
    if (going) {
        (void)tmail_imap_create(&im, STR("Archive"), &err); // there from a run before, maybe
        struct tmail_folders folders = {0};
        CHECK(live_ok(tmail_imap_folders(&im, &bob.account, &folders, &err), "folders", &err));
        bool inbox = false;
        bool archive = false;
        for (size_t i = 0; i < folders.len; i++) {
            inbox = inbox || folders.items[i].role == tmail_folder_inbox;
            archive = archive || str_eq(buf_str(&folders.items[i].name), STR("Archive"));
        }
        CHECK(inbox && archive);
        tmail_folders_drop(&folders);

        struct tmail_headers headers = {0};
        uint32_t uidvalidity = live_headers(&im, "INBOX", &headers);
        const struct tmail_header *h = nullptr;
        for (size_t i = 0; i < headers.len; i++) {
            h = str_eq(buf_str(&headers.items[i].summary.subject), buf_str(&subject)) ? &headers.items[i] : h;
        }
        CHECK(h != nullptr && uidvalidity > 0);
        struct buf raw;
        buf_init(&raw, A);
        if (h != nullptr) {
            CHECK(str_eq(buf_str(&h->summary.from.addr), STR("alice@example.com")) && !h->flags.seen);
            bool found = false;
            CHECK(live_ok(tmail_imap_body(&im, h->uid, &raw, &found, &err), "the text", &err) && found);
            CHECK(live_has(buf_str(&raw), buf_str(&subject)));

            struct tmail_request r;
            struct tmail_made made;
            live_request(&r, tmail_request_flag, "INBOX", uidvalidity, &h->uid, 1);
            r.flag = tmail_flag_flagged;
            r.on = true;
            CHECK(live_do(&im, &r, &made));
            // Tags go on as keywords (one spelled in UTF-7), are read back as tags, and come off.
            CHECK(live_tag(&im, uidvalidity, h->uid, "work", true));
            CHECK(live_tag(&im, uidvalidity, h->uid, "công_việc", true));
            CHECK(live_flags_are(&im, h->uid, (const char *const[]){"công_việc", "work"}, 2));
            CHECK(live_tag(&im, uidvalidity, h->uid, "work", false));
            CHECK(live_flags_are(&im, h->uid, (const char *const[]){"công_việc"}, 1));

            live_moves_and_undoes(&im, uidvalidity, h);
            live_appends_and_deletes(&im, buf_str(&raw), buf_str(&subject));
            live_new_mail_is_told(&alice, &bob);
        }
        buf_drop(&raw);
        tmail_headers_drop(&headers);
        tmail_imap_logout(&im);
    }
    buf_drop(&subject);
    live_drop(&alice);
    live_drop(&bob);
}

static void live_a_wrong_password_asks_him_to_sign_in(str cert) {
    struct live bob;
    bool started = live_start(&bob, "bob", cert, STR("wrong"));
    CHECK(started);
    struct tmail_imap im;
    struct tmail_err err;
    if (started) {
        CHECK(tmail_imap_login_with(bob.creds, &bob.incoming, &im, &err) != status_ok);
        struct tmail_state state = {0};
        buf_init(&state.why, A);
        tmail_login_failed(&err, &state);
        CHECK(state.kind == tmail_state_need_password && state.refused);
        buf_drop(&state.why);
    }
    live_drop(&bob);
}

int main(void) {
    struct buf cert;
    buf_init(&cert, A);
    if (!platform_env(platform_env_greenmail_cert, &cert) || cert.len == 0) {
        printf("live_test: no GreenMail here (GREENMAIL_CERT names its certificate in the C suite's check-services)\n");
    } else {
        live_mail_is_read_changed_moved_and_told_of(buf_str(&cert));
        live_a_wrong_password_asks_him_to_sign_in(buf_str(&cert));
    }
    buf_drop(&cert);
    return check_end("live_test");
}
