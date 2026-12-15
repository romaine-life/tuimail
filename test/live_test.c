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

// --- A worker and what it says ------------------------------------------------------------------------

struct live {
    struct tmail_account account;
    struct platform_queue *events; // struct tmail_event
    struct tmail_worker *w;
};

static void live_to_events(void *self, struct tmail_event *e) {
    struct platform_queue *q = self;
    if (!platform_queue_send(q, e)) {
        tmail_event_drop(e);
    }
}

// Starts the account's worker (account filled first), signing in with secret.
static bool live_start(struct live *l, str secret) {
    l->events = platform_queue_new(A, sizeof(struct tmail_event));
    l->w = nullptr;
    struct tmail_err err;
    struct netclient_tls_trust *trust = nullptr;
    if (tmail_tls_trust(buf_str(&l->account.certificate.value), &trust, &err) != status_ok) {
        fprintf(stderr, "GreenMail's certificate: %s\n", err.e.text);
        return false;
    }
    struct tmail_credentials *creds = tmail_credentials_new(&l->account, false);
    tmail_credentials_set(creds, secret);
    bool ok = tmail_worker_spawn(creds, trust, (struct tmail_sink){.self = l->events, .event = live_to_events}, &l->w,
                                 &err) == status_ok;
    if (!ok) {
        fprintf(stderr, "starting the worker: %s\n", err.e.text);
        l->w = nullptr;
    }
    tmail_credentials_unref(creds);
    return ok;
}

static void live_stop(struct live *l) {
    if (l->w != nullptr) {
        tmail_worker_stop(l->w);
        l->w = nullptr;
    }
}

// Once every worker is stopped and their threads have ended.
static void live_drop(struct live *l) {
    struct tmail_event e;
    while (platform_queue_try_recv(l->events, &e)) {
        tmail_event_drop(&e);
    }
    platform_queue_unref(l->events);
    decl_drop(&tmail_account_decl, &l->account);
}

// The next event of kind (about folder, when one is named), skipping others, within ms; a failure
// fails the test, as live.rs's next panics.
static bool live_next_within(struct live *l, enum tmail_event_kind kind, const char *folder, uint64_t ms,
                             struct tmail_event *out) {
    uint64_t end = platform_timer_ms() + ms;
    for (;;) {
        uint64_t now = platform_timer_ms();
        if (now >= end || platform_queue_recv_ms(l->events, out, end - now) != platform_recv_got) {
            fprintf(stderr, "no event %d%s%s in time\n", (int)kind, folder != nullptr ? " about " : "",
                    folder != nullptr ? folder : "");
            return false;
        }
        if (out->kind == tmail_event_failed) {
            fprintf(stderr, "%.*s: %.*s\n", (int)out->what.len, out->what.ptr, (int)out->error.len, out->error.ptr);
            tmail_event_drop(out);
            return false;
        }
        // A check says its folder with what it found.
        str about = out->kind == tmail_event_synced ? buf_str(&out->synced.folder) : buf_str(&out->folder);
        if (out->kind == kind && (folder == nullptr || str_eq(about, str_from(folder)))) {
            return true;
        }
        tmail_event_drop(out);
    }
}

static bool live_next(struct live *l, enum tmail_event_kind kind, const char *folder, struct tmail_event *out) {
    return live_next_within(l, kind, folder, LIVE_WAIT_MS, out);
}

// The next state of kind, skipping everything else, within ms; a failure on the way fails the test
// when failing says so (live.rs's wait for Offline panics on one; its wait for NeedPassword doesn't).
static bool live_state_within(struct live *l, enum tmail_state_kind kind, uint64_t ms, bool failing, bool *refused) {
    uint64_t end = platform_timer_ms() + ms;
    for (;;) {
        uint64_t now = platform_timer_ms();
        struct tmail_event e;
        if (now >= end || platform_queue_recv_ms(l->events, &e, end - now) != platform_recv_got) {
            fprintf(stderr, "the worker wasn't %d in time\n", (int)kind);
            return false;
        }
        if (failing && e.kind == tmail_event_failed) {
            fprintf(stderr, "%.*s: %.*s\n", (int)e.what.len, e.what.ptr, (int)e.error.len, e.error.ptr);
            tmail_event_drop(&e);
            return false;
        }
        bool found = e.kind == tmail_event_state && e.state.kind == kind;
        if (found && refused != nullptr) {
            *refused = e.state.refused;
        }
        tmail_event_drop(&e);
        if (found) {
            return true;
        }
    }
}

// --- What's asked of it -------------------------------------------------------------------------------

static void live_ask_folders(struct live *l) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_folders, A);
    tmail_worker_ask(l->w, &r);
}

static void live_ask_sync(struct live *l, const char *folder, struct tmail_known known, uint32_t count) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_sync, A);
    buf_put(&r.folder, str_from(folder));
    r.known = known;
    r.count = count;
    tmail_worker_ask(l->w, &r);
}

static void live_ask_body(struct live *l, uint32_t uidvalidity, uint32_t uid) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_body, A);
    buf_put(&r.folder, STR("INBOX"));
    r.uidvalidity = uidvalidity;
    r.uid = uid;
    tmail_worker_ask(l->w, &r);
}

static void live_ask_on(struct live *l, enum tmail_request_kind kind, const char *folder, uint32_t uidvalidity,
                        const uint32_t *uids, size_t n, struct tmail_request *r) {
    tmail_request_init(r, kind, A);
    buf_put(&r->folder, str_from(folder));
    r->uidvalidity = uidvalidity;
    for (size_t i = 0; i < n; i++) {
        *DECL_PUSH(r->uids, A) = uids[i];
    }
    (void)l;
}

static void live_ask_flag(struct live *l, uint32_t uidvalidity, uint32_t uid) {
    struct tmail_request r;
    live_ask_on(l, tmail_request_flag, "INBOX", uidvalidity, &uid, 1, &r);
    r.flag = tmail_flag_flagged;
    r.on = true;
    tmail_worker_ask(l->w, &r);
}

static void live_ask_tag(struct live *l, uint32_t uidvalidity, uint32_t uid, const char *tag, bool on) {
    struct tmail_request r;
    live_ask_on(l, tmail_request_tag, "INBOX", uidvalidity, &uid, 1, &r);
    buf_put(&r.tag, str_from(tag));
    r.on = on;
    tmail_worker_ask(l->w, &r);
}

static void live_ask_move(struct live *l, uint32_t uidvalidity, uint32_t uid, const char *to) {
    struct tmail_request r;
    live_ask_on(l, tmail_request_move, "INBOX", uidvalidity, &uid, 1, &r);
    buf_put(&r.to, str_from(to));
    tmail_worker_ask(l->w, &r);
}

static void live_ask_search(struct live *l, str query) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_search, A);
    buf_put(&r.folder, STR("INBOX"));
    buf_put(&r.query, query);
    tmail_worker_ask(l->w, &r);
}

static void live_ask_append(struct live *l, const char *folder, str raw, bool seen, uint64_t id) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_append, A);
    buf_put(&r.folder, str_from(folder));
    buf_put(&r.raw, raw);
    r.flags.seen = seen;
    r.id = id;
    r.retry = false;
    tmail_worker_ask(l->w, &r);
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
    struct error err;
    struct tmail_built built;
    bool ok = tmail_new_message_id(buf_str(&from->account.email), &id, &err) == status_ok;
    if (ok) {
        ok = tmail_build(&draft, &from->account, buf_str(&id), platform_unix_ms() / 1000, false, &built, A, &err) ==
             status_ok;
        if (ok) {
            enum : size_t { MAX_RCPTS = 8 };
            str rcpts[MAX_RCPTS];
            size_t n = 0;
            for (size_t i = 0; i < built.rcpts.len && n < MAX_RCPTS; i++) {
                rcpts[n++] = buf_str(&built.rcpts.items[i]);
            }
            struct tmail_err terr;
            ok = tmail_worker_send(from->w, buf_str(&built.from), rcpts, n, buf_str(&built.raw), &terr) == status_ok;
            if (!ok) {
                fprintf(stderr, "sending: %s\n", terr.e.text);
            }
        }
        tmail_built_drop(&built);
    }
    if (!ok) {
        fprintf(stderr, "building the message: %s\n", err.text);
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

static const struct tmail_header *live_titled(const struct tmail_headers *list, str subject) {
    for (size_t i = 0; i < list->len; i++) {
        if (str_eq(buf_str(&list->items[i].summary.subject), subject)) {
            return &list->items[i];
        }
    }
    return nullptr;
}

static const struct tmail_flags *live_flags_of(const struct tmail_synced *s, uint32_t uid) {
    for (size_t i = 0; i < s->flags.len; i++) {
        if (s->flags.items[i].uid == uid) {
            return &s->flags.items[i].flags;
        }
    }
    return nullptr;
}

// The tags uid has after a check of INBOX from known.
static bool live_tags_are(struct live *bob, struct tmail_known known, uint32_t uid, const char *const *tags,
                          size_t n) {
    live_ask_sync(bob, "INBOX", known, 100);
    struct tmail_event e;
    if (!live_next(bob, tmail_event_synced, nullptr, &e)) {
        return false;
    }
    const struct tmail_flags *flags = live_flags_of(&e.synced, uid);
    bool same = flags != nullptr && flags->tags.len == n;
    for (size_t i = 0; same && i < n; i++) {
        same = str_eq(buf_str(&flags->tags.items[i]), str_from(tags[i]));
    }
    tmail_event_drop(&e);
    return same;
}

// The UIDs a search of INBOX for query finds.
static bool live_search(struct live *bob, str query, uint32_t *uids, size_t cap, size_t *n) {
    live_ask_search(bob, query);
    struct tmail_event e;
    *n = 0;
    if (!live_next(bob, tmail_event_searched, nullptr, &e)) {
        return false;
    }
    for (size_t i = 0; i < e.headers.len && *n < cap; i++) {
        uids[(*n)++] = e.headers.items[i].uid;
    }
    bool all = e.headers.len <= cap;
    tmail_event_drop(&e);
    return all;
}

// --- live_imap_sync_read_flag_move_search_and_idle ----------------------------------------------------

// What the first check of INBOX found of the message sent.
struct live_sent {
    struct tmail_known known;
    uint32_t uid;
    uint32_t size;
    struct buf message_id;
};

static bool live_first_check(struct live *bob, str subject, struct live_sent *out) {
    live_ask_sync(bob, "INBOX", (struct tmail_known){0}, 100);
    struct tmail_event e;
    if (!live_next(bob, tmail_event_synced, nullptr, &e)) {
        return false;
    }
    const struct tmail_header *h = live_titled(&e.synced.new_headers, subject);
    CHECK(h != nullptr);
    if (h != nullptr) {
        CHECK(str_eq(buf_str(&h->summary.from.addr), STR("alice@example.com")));
        CHECK(str_eq(buf_str(&h->summary.from.name), STR("alice Tester")));
        CHECK(!h->flags.seen);
        CHECK(e.synced.uidvalidity > 0 && e.synced.high >= h->uid);
        out->uid = h->uid;
        out->size = h->size;
        buf_put(&out->message_id, buf_str(&h->summary.message_id));
    }
    out->known = (struct tmail_known){.uidvalidity = e.synced.uidvalidity, .low = e.synced.low, .high = e.synced.high};
    tmail_event_drop(&e);
    return h != nullptr;
}

// Moved to Archive, found there by its Message-ID and size and moved back (one not there is said to
// be missing), and a second time nothing's there; then to Archive again under its new UID.
static void live_moves_and_undoes(struct live *bob, const struct live_sent *sent, str subject) {
    live_ask_move(bob, sent->known.uidvalidity, sent->uid, "Archive");
    struct tmail_event e;
    uint32_t to_uidvalidity = 0;
    uint32_t floor = 0;
    if (live_next(bob, tmail_event_moved, nullptr, &e)) {
        to_uidvalidity = e.to_uidvalidity;
        floor = e.floor;
        tmail_event_drop(&e);
    }
    CHECK(to_uidvalidity != 0 && floor != 0);
    if (live_next(bob, tmail_event_done, "Archive", &e)) {
        tmail_event_drop(&e);
    }
    CHECK(sent->message_id.len > 0);
    const size_t expected[] = {1, 0};
    for (size_t round = 0; round < 2; round++) {
        struct tmail_request r;
        tmail_request_init(&r, tmail_request_move_back, A);
        buf_put(&r.folder, STR("Archive"));
        r.uidvalidity = to_uidvalidity;
        r.floor = floor;
        buf_put(&r.to, STR("INBOX"));
        struct tmail_moved_id *m = DECL_PUSH(r.moved, A);
        buf_init(&m->id, A);
        buf_put(&m->id, buf_str(&sent->message_id));
        m->size = sent->size;
        m = DECL_PUSH(r.moved, A);
        buf_init(&m->id, A);
        buf_put(&m->id, STR("nowhere@example.com"));
        m->size = 0;
        tmail_worker_ask(bob->w, &r);
        if (live_next(bob, tmail_event_moved_back, nullptr, &e)) {
            CHECK(e.uids.len == expected[round] && e.count == 2);
            tmail_event_drop(&e);
        } else {
            CHECK(false);
        }
    }
    uint32_t back[4];
    size_t n = 0;
    CHECK(live_search(bob, subject, back, 4, &n) && n == 1);
    if (n == 1) {
        live_ask_move(bob, sent->known.uidvalidity, back[0], "Archive");
        if (live_next(bob, tmail_event_done, "Archive", &e)) {
            tmail_event_drop(&e);
        } else {
            CHECK(false);
        }
    }
}

// Appended to Archive (seen) and to a folder that isn't there, which is made for it; both copies in
// Archive are then deleted for good.
static void live_appends_and_deletes(struct live *bob, str raw, str subject) {
    live_ask_append(bob, "Archive", raw, true, 7);
    struct tmail_event e;
    if (live_next(bob, tmail_event_appended, "Archive", &e)) {
        CHECK(e.id == 7 && !e.failed);
        tmail_event_drop(&e);
    } else {
        CHECK(false);
    }
    live_ask_append(bob, "Made by tuimail", raw, false, 8);
    if (live_next(bob, tmail_event_appended, "Made by tuimail", &e)) {
        CHECK(e.id == 8 && !e.failed); // the folder was made
        tmail_event_drop(&e);
    } else {
        CHECK(false);
    }
    live_ask_sync(bob, "Archive", (struct tmail_known){0}, 100);
    if (!live_next(bob, tmail_event_synced, "Archive", &e)) {
        CHECK(false);
        return;
    }
    uint32_t copies[4];
    size_t n = 0;
    bool any_seen = false;
    for (size_t i = 0; i < e.synced.new_headers.len && n < 4; i++) {
        const struct tmail_header *h = &e.synced.new_headers.items[i];
        if (str_eq(buf_str(&h->summary.subject), subject)) {
            copies[n++] = h->uid;
            any_seen = any_seen || h->flags.seen;
        }
    }
    CHECK(n == 2); // moved, and appended
    CHECK(any_seen);
    struct tmail_known known = {.uidvalidity = e.synced.uidvalidity, .low = e.synced.low, .high = e.synced.high};
    tmail_event_drop(&e);
    struct tmail_request r;
    live_ask_on(bob, tmail_request_delete, "Archive", known.uidvalidity, copies, n, &r);
    tmail_worker_ask(bob->w, &r);
    live_ask_sync(bob, "Archive", known, 100);
    if (live_next(bob, tmail_event_synced, "Archive", &e)) {
        for (size_t i = 0; i < n; i++) {
            CHECK(live_flags_of(&e.synced, copies[i]) == nullptr); // deleted for good
        }
        tmail_event_drop(&e);
    } else {
        CHECK(false);
    }
}

static void live_imap_sync_read_flag_move_search_and_idle(str cert) {
    struct live alice;
    struct live bob;
    live_account(&alice.account, "alice", cert);
    live_account(&bob.account, "bob", cert);
    bool started = live_start(&alice, STR("secret"));
    started = live_start(&bob, STR("secret")) && started;
    CHECK(started);

    // A folder to move into, made directly.
    struct tmail_imap im;
    struct tmail_err err;
    if (started && tmail_imap_login_with(tmail_worker_credentials(bob.w), tmail_worker_incoming(bob.w), &im, &err) ==
                       status_ok) {
        (void)tmail_imap_create(&im, STR("Archive"), &err);
        tmail_imap_logout(&im);
    }

    struct buf subject;
    buf_init(&subject, A);
    live_unique("hello", &subject);
    struct live_sent sent = {0};
    buf_init(&sent.message_id, A);
    struct buf raw;
    buf_init(&raw, A);
    struct tmail_event e;
    bool going = started && live_send(&alice, "bob@example.com", buf_str(&subject));
    CHECK(going);

    if (going) {
        live_ask_folders(&bob);
        going = live_next(&bob, tmail_event_folders, nullptr, &e);
        CHECK(going);
    }
    if (going) {
        bool inbox = false;
        bool archive = false;
        for (size_t i = 0; i < e.folders.len; i++) {
            const struct tmail_folder *f = &e.folders.items[i];
            inbox = inbox || (f->role == tmail_folder_inbox && f->total >= 1);
            archive = archive || str_eq(buf_str(&f->name), STR("Archive"));
        }
        CHECK(inbox && archive);
        tmail_event_drop(&e);
        going = live_first_check(&bob, buf_str(&subject), &sent);
    }

    if (going) {
        live_ask_body(&bob, sent.known.uidvalidity, sent.uid);
        going = live_next(&bob, tmail_event_body, "INBOX", &e);
        CHECK(going && e.uid == sent.uid && e.answer == tmail_answer_found);
    }
    if (going) {
        buf_put(&raw, buf_str(&e.bytes));
        tmail_event_drop(&e);
        struct tmail_parsed parsed;
        CHECK(tmail_parse(buf_str(&raw), &parsed, A));
        struct buf said;
        buf_init(&said, A);
        buf_format(&said, "Body of %.*s.", (int)subject.len, subject.ptr);
        CHECK(parsed.has_text && live_has(buf_str(&parsed.text), buf_str(&said)));
        buf_drop(&said);
        tmail_parsed_drop(&parsed);

        // Flags set, then seen by the next check.
        live_ask_flag(&bob, sent.known.uidvalidity, sent.uid);
        live_ask_sync(&bob, "INBOX", sent.known, 100);
        going = live_next(&bob, tmail_event_synced, nullptr, &e);
        CHECK(going);
    }
    if (going) {
        const struct tmail_flags *flags = live_flags_of(&e.synced, sent.uid);
        CHECK(flags != nullptr && flags->flagged && !flags->seen); // PEEK didn't mark it read
        tmail_event_drop(&e);

        // Tags go on as keywords (one spelled in UTF-7), are read back as tags, are found by tag:,
        // and come off.
        live_ask_tag(&bob, sent.known.uidvalidity, sent.uid, "work", true);
        live_ask_tag(&bob, sent.known.uidvalidity, sent.uid, "công_việc", true);
        const char *const both[] = {"công_việc", "work"};
        CHECK(live_tags_are(&bob, sent.known, sent.uid, both, 2));
        uint32_t found[4];
        size_t n = 0;
        CHECK(live_search(&bob, STR("tag:work"), found, 4, &n) && n == 1 && found[0] == sent.uid);
        live_ask_tag(&bob, sent.known.uidvalidity, sent.uid, "work", false);
        const char *const one[] = {"công_việc"};
        CHECK(live_tags_are(&bob, sent.known, sent.uid, one, 1));
        CHECK(live_search(&bob, buf_str(&subject), found, 4, &n) && n == 1);

        // New mail shows through IDLE without asking.
        struct buf pushed;
        buf_init(&pushed, A);
        live_unique("pushed", &pushed);
        CHECK(live_send(&alice, "bob@example.com", buf_str(&pushed)));
        buf_drop(&pushed);
        if (live_next(&bob, tmail_event_changed, "INBOX", &e)) {
            tmail_event_drop(&e);
        } else {
            CHECK(false);
        }

        live_moves_and_undoes(&bob, &sent, buf_str(&subject));
        live_appends_and_deletes(&bob, buf_str(&raw), buf_str(&subject));
    }

    buf_drop(&raw);
    buf_drop(&sent.message_id);
    buf_drop(&subject);
    live_stop(&alice);
    live_stop(&bob);
    CHECK(tmail_workers_wait(LIVE_WAIT_MS));
    live_drop(&alice);
    live_drop(&bob);
}

// --- live_a_wrong_password_asks_again -----------------------------------------------------------------

static void live_a_wrong_password_asks_again(str cert) {
    struct live bob;
    live_account(&bob.account, "bob", cert);
    bool started = live_start(&bob, STR("wrong"));
    CHECK(started);
    if (started) {
        live_ask_folders(&bob);
        bool refused = false;
        CHECK(live_state_within(&bob, tmail_state_need_password, LIVE_WAIT_MS, false, &refused) && refused);
    }
    live_stop(&bob);
    CHECK(tmail_workers_wait(LIVE_WAIT_MS));
    live_drop(&bob);
}

// --- live_a_change_made_offline_reaches_the_server_once_back ------------------------------------------

// A TCP proxy on this computer to GreenMail's IMAP port that can be cut (every connection closed,
// new ones refused) and restored, as live.rs's Proxy.
enum : size_t { LIVE_PROXY_MAX = 16 };

struct live_pump {
    struct platform_stream from;
    struct platform_stream to;
};

struct live_proxy {
    struct platform_tcp_listener listener;
    uint16_t port;
    struct buf ip; // GreenMail's address, as the dial takes it
    uint16_t to_port;
    struct platform_mutex lock;
    bool up;
    size_t n;
    struct platform_stream inbound[LIVE_PROXY_MAX];
    struct platform_stream outbound[LIVE_PROXY_MAX];
    struct live_pump pumps[2 * LIVE_PROXY_MAX];
    struct platform_thread *threads[2 * LIVE_PROXY_MAX];
    struct platform_thread *acceptor;
};

// Copies from one end to the other until either ends, then ends the other.
static void live_pump_run(void *arg) {
    struct live_pump *p = arg;
    char chunk[16'384];
    for (;;) {
        size_t got = 0;
        struct error err;
        if (platform_stream_read(p->from, chunk, sizeof chunk, &got, &err) != status_ok || got == 0) {
            break;
        }
        if (platform_stream_write_all(p->to, (str){chunk, got}, &err) != status_ok) {
            break;
        }
    }
    platform_stream_shutdown(p->to);
    platform_stream_shutdown(p->from);
}

static void live_proxy_accept(void *arg) {
    struct live_proxy *x = arg;
    for (;;) {
        struct platform_stream in;
        struct error err;
        if (platform_tcp_accept(&x->listener, &in, &err) != status_ok) {
            return;
        }
        platform_mutex_lock(&x->lock);
        struct platform_stream out;
        enum platform_stream_failure why;
        bool keep = x->up && x->n < LIVE_PROXY_MAX &&
                    platform_tcp_dial(buf_str(&x->ip), x->to_port, 5'000, 0, &out, &why, &err) == status_ok;
        if (!keep) {
            platform_stream_close(&in);
            platform_mutex_unlock(&x->lock);
            continue;
        }
        size_t i = x->n;
        x->inbound[i] = in;
        x->outbound[i] = out;
        x->pumps[2 * i] = (struct live_pump){.from = in, .to = out};
        x->pumps[2 * i + 1] = (struct live_pump){.from = out, .to = in};
        bool started = platform_thread_start(live_pump_run, &x->pumps[2 * i], 0, "pump in", &x->threads[2 * i], &err) ==
                       status_ok;
        CHECK(started);
        bool back = started && platform_thread_start(live_pump_run, &x->pumps[2 * i + 1], 0, "pump out",
                                                     &x->threads[2 * i + 1], &err) == status_ok;
        CHECK(!started || back);
        if (!started) {
            x->threads[2 * i] = nullptr;
        }
        if (!back) {
            x->threads[2 * i + 1] = nullptr;
        }
        x->n++;
        platform_mutex_unlock(&x->lock);
    }
}

static bool live_proxy_start(struct live_proxy *x, str host, uint16_t to_port) {
    *x = (struct live_proxy){.to_port = to_port, .up = true};
    buf_init(&x->ip, A);
    platform_mutex_init(&x->lock);
    struct platform_buf_list addresses;
    platform_buf_list_init(&addresses, A);
    enum platform_lookup_failure lookup;
    struct error err;
    bool ok = platform_net_lookup(host, &addresses, &lookup, &err) == status_ok && addresses.len > 0;
    if (ok) {
        buf_put(&x->ip, buf_str(&addresses.items[0]));
    } else {
        fprintf(stderr, "GreenMail's address: %s\n", err.text);
    }
    platform_buf_list_drop(&addresses);
    bool in_use = false;
    ok = ok && platform_tcp_listen(0, &x->listener, &x->port, &in_use, &err) == status_ok;
    ok = ok && platform_thread_start(live_proxy_accept, x, 0, "proxy", &x->acceptor, &err) == status_ok;
    return ok;
}

static void live_proxy_cut(struct live_proxy *x) {
    platform_mutex_lock(&x->lock);
    x->up = false;
    for (size_t i = 0; i < x->n; i++) {
        platform_stream_shutdown(x->inbound[i]);
        platform_stream_shutdown(x->outbound[i]);
    }
    platform_mutex_unlock(&x->lock);
}

static void live_proxy_restore(struct live_proxy *x) {
    platform_mutex_lock(&x->lock);
    x->up = true;
    platform_mutex_unlock(&x->lock);
}

static void live_proxy_stop(struct live_proxy *x) {
    live_proxy_cut(x);
    platform_tcp_listener_stop(&x->listener);
    if (x->acceptor != nullptr) {
        platform_thread_join(x->acceptor);
    }
    for (size_t i = 0; i < 2 * x->n; i++) {
        if (x->threads[i] != nullptr) {
            platform_thread_join(x->threads[i]);
        }
    }
    for (size_t i = 0; i < x->n; i++) {
        platform_stream_close(&x->inbound[i]);
        platform_stream_close(&x->outbound[i]);
    }
    platform_tcp_listener_close(&x->listener);
    platform_mutex_finish(&x->lock);
    buf_drop(&x->ip);
}

static void live_a_change_made_offline_reaches_the_server_once_back(str cert) {
    struct live alice;
    struct live bob;
    live_account(&alice.account, "alice", cert);
    live_account(&bob.account, "bob", cert);
    struct live_proxy proxy;
    bool started = live_proxy_start(&proxy, buf_str(&bob.account.host), bob.account.port.value);
    CHECK(started);
    live_set(&bob.account.host, STR("127.0.0.1"));
    bob.account.port.value = proxy.port;
    started = live_start(&alice, STR("secret")) && started;
    started = live_start(&bob, STR("secret")) && started;
    CHECK(started);
    struct buf subject;
    buf_init(&subject, A);
    live_unique("offline", &subject);
    bool going = started && live_send(&alice, "bob@example.com", buf_str(&subject));
    CHECK(going);
    struct tmail_event e;
    uint32_t uid = 0;
    struct tmail_known known = {0};
    if (going) {
        live_ask_sync(&bob, "INBOX", (struct tmail_known){0}, 500);
        going = live_next(&bob, tmail_event_synced, nullptr, &e);
        CHECK(going);
    }
    if (going) {
        const struct tmail_header *h = live_titled(&e.synced.new_headers, buf_str(&subject));
        CHECK(h != nullptr);
        uid = h != nullptr ? h->uid : 0;
        known = (struct tmail_known){.uidvalidity = e.synced.uidvalidity, .low = e.synced.low, .high = e.synced.high};
        tmail_event_drop(&e);
        going = uid != 0;
    }
    if (going) {
        live_proxy_cut(&proxy);
        live_ask_flag(&bob, known.uidvalidity, uid);
        // The connection is found gone; the change is held, not dropped.
        CHECK(live_state_within(&bob, tmail_state_offline, LIVE_WAIT_MS, true, nullptr));
        live_proxy_restore(&proxy);
        // Back once the worker tries again (every 30 s), the held change first.
        CHECK(live_state_within(&bob, tmail_state_online, 45'000, false, nullptr));
        live_ask_sync(&bob, "INBOX", known, 500);
        if (live_next_within(&bob, tmail_event_synced, nullptr, 30'000, &e)) {
            const struct tmail_flags *flags = live_flags_of(&e.synced, uid);
            CHECK(flags != nullptr && flags->flagged); // the change made offline reached the server
            tmail_event_drop(&e);
        } else {
            CHECK(false);
        }
    }
    buf_drop(&subject);
    live_stop(&alice);
    live_stop(&bob);
    CHECK(tmail_workers_wait(LIVE_WAIT_MS));
    live_proxy_stop(&proxy);
    live_drop(&alice);
    live_drop(&bob);
}

int main(void) {
    struct buf cert;
    buf_init(&cert, A);
    if (!platform_env(platform_env_greenmail_cert, &cert) || cert.len == 0) {
        printf("live_test: no GreenMail here (GREENMAIL_CERT names its certificate in the C suite's check-services)\n");
    } else {
        live_imap_sync_read_flag_move_search_and_idle(buf_str(&cert));
        live_a_wrong_password_asks_again(buf_str(&cert));
        live_a_change_made_offline_reaches_the_server_once_back(buf_str(&cert));
    }
    buf_drop(&cert);
    // Each worker runs on a detached thread, whose record platform frees only after the worker has
    // said it ended, so a count here could catch one on its way out (as worker_test says). Base's
    // report at exit, which waits for platform's threads first, checks this test for leaks.
    return check_end("live_test");
}
