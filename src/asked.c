// The window and the mail servers (app.h, "What is asked of the servers"): what he does here is asked for in tuimail's
// database, and what the servers have, how each account does and how what was asked went is heard from it. The PC that
// fetches for the house is the only one that speaks to a server (fetch.h).
#include "app.h"
#include "split.h"

#include "keys.h"
#include "platform/core.h"
#include "platform/system.h"
#include "platform/thread.h"
#include "store.h"

#include "language/follow.h"

#include <retry.h>

#include <stdlib.h>

// One ask names this many messages at most.
#define ASKS_ITEMS ((size_t)200)
// A letter's own number at the service: from the first, any of so many (the service's src/relay/letters.rs).
#define ASKS_LETTERS 1'000'000'000U
#define ASKS_LETTER_NUMBERS 500'000'000U
// The messages of a place that are followed: the newest, or those from the list's on.
#define ASKS_PAGE 200U
// The most new messages told of at once, one by one.
#define ASKS_ANNOUNCED 20U
// A PC that fetches takes a search up at once: after this long without one, none does. And one taken up is over, or
// its PC gone, after this long.
#define ASKS_TAKEN_MS 5000U
#define ASKS_SEARCHED_MS 90000U
// What a search found is taken off by this PC's next window when the one that asked is gone so many seconds.
#define ASKS_LEFT 600
// Said when what is asked had no answer: it may have been put with what is asked of the servers all the same.
#define ASKS_UNKNOWN "Not known whether it will be done: "
#define ASKS_NOT_DONE STR(" \xC2\xB7 E lists what wasn't done")

// Something asked here whose end this window waits for.
enum asks_kind : uint8_t {
    asks_body,
    asks_send,
    asks_draft,
    asks_unsubscribe,
    asks_click,
    asks_search,
};
struct asks_mine {
    enum asks_kind kind;
    size_t account;
    uint32_t id;
    bool seen; // it was among what is asked: once it isn't, it is made
    struct buf folder;
    uint32_t uid;
    size_t recipients;
    uint64_t batch;
    size_t n;
};

// What is followed of one account.
struct asks_account {
    struct lang_follow *folders;
    struct lang_follow *page; // nullptr: its mail isn't shown
    struct buf folder;        // the page's
    bool has_until;
    int64_t until;
};

struct tmail_app_asks {
    struct platform_queue *q;
    _Atomic bool told; // there is news on the queue already
    struct lang_follow *asked;
    struct lang_follow *accounts;
    struct asks_account *of; // as many as the app has accounts
    size_t len;
    struct tmail_rec_asks_answer now; // what is asked of every account
    struct buf pc;                    // this PC's name
    struct {
        struct allocator *a;
        struct asks_mine *items;
        size_t len;
        size_t cap;
    } mine;
};

static void asks_told(void *ctx) {
    struct tmail_app_asks *s = ctx;
    if (atomic_exchange(&s->told, true)) {
        return;
    }
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_news);
    tmail_app_post(s->q, e);
}

static struct lang_follow *asks_follow(struct tmail_app *app, const struct lang_call *call, const void *in) {
    struct lang_follow *f = nullptr;
    struct error e;
    const struct lang_follow_config config = {
        .line = &app->store.line, .call = call, .in = in, .told = asks_told, .ctx = app->asks};
    if (lang_follow_start(&config, &f, &e) != status_ok) {
        tmail_app_errorf(app, "What changes in the mail can't be followed: %s", e.text);
        return nullptr;
    }
    return f;
}

void tmail_app_follow(struct tmail_app *app) {
    if (app->demo || app->asks != nullptr) {
        return;
    }
    struct tmail_app_asks *s = ALLOC_ZEROED(app->a, struct tmail_app_asks, 1);
    app->asks = s;
    s->q = platform_queue_ref(app->events);
    buf_init(&s->pc, app->a);
    platform_hostname(&s->pc);
    s->len = app->accounts.len;
    s->of = ALLOC_ZEROED(app->a, struct asks_account, s->len + 1);
    s->asked = asks_follow(app, &tmail_rec_asks_call, &(struct tmail_rec_asks_ask){});
    s->accounts = asks_follow(app, &tmail_rec_accounts_call, &(struct tmail_rec_accounts_ask){});
    for (size_t i = 0; i < s->len; i++) {
        buf_init(&s->of[i].folder, app->a);
        s->of[i].folders = asks_follow(app, &tmail_rec_folders_call,
                                       &(struct tmail_rec_folders_ask){.account = buf_str(&app->accounts.items[i].id)});
    }
    tmail_app_follow_place(app);
    tmail_app_search_server(app); // one that was on when the last window ended
}

void tmail_app_follow_end(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    if (s == nullptr) {
        return;
    }
    tmail_app_search_server_end(app);
    lang_follow_end(s->asked);
    lang_follow_end(s->accounts);
    for (size_t i = 0; i < s->len; i++) {
        lang_follow_end(s->of[i].folders);
        lang_follow_end(s->of[i].page);
        buf_drop(&s->of[i].folder);
    }
    ALLOC_DROP(app->a, s->of, s->len + 1);
    lang_clear(alloc_heap(), &tmail_rec_asks_answer_desc, &s->now);
    for (size_t k = 0; k < s->mine.len; k++) {
        buf_drop(&s->mine.items[k].folder);
    }
    if (s->mine.a != nullptr) {
        ALLOC_DROP(s->mine.a, s->mine.items, s->mine.cap);
    }
    buf_drop(&s->pc);
    platform_queue_unref(s->q);
    ALLOC_DROP(app->a, s, 1);
    app->asks = nullptr;
}

// ---- asking

// A letter with its text, or a list's one click, given to the cluster's tuimail under a number of its own from here: never one
// that was given before, so what is asked again is known by the numbers in before.
STATUS static enum status asks_give(const struct lang_line *line, struct allocator *a, struct tmail_rec_asked *r, const struct tmail_rec_asked_before_list *before,
                                    str raw, struct tmail_rec_ask_answer *got, struct error *err) {
    uint32_t some = 0;
    if (platform_random((uint8_t *)&some, sizeof some, err) != status_ok) {
        return status_failed;
    }
    r->id = TMAIL_SPLIT_FIRST + ASKS_LETTERS + some % ASKS_LETTER_NUMBERS;
    return tmail_line_ask(line, &tmail_rec_send_call, a, &(struct tmail_rec_send_ask){.asked = r, .before = *before, .raw = raw}, got, err);
}

// Puts r, whose account is i's; its id in *id. Said on the status line when it can't be.
static bool asks_put(struct tmail_app *app, size_t i, struct tmail_rec_asked *r, uint32_t *id) {
    struct buf pc;
    buf_init(&pc, app->a);
    platform_hostname(&pc);
    r->account = buf_str(&app->accounts.items[i].id);
    r->at = platform_unix_ms() / 1000;
    r->pc = buf_str(&pc);
    r->who = app->who;
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_ask_answer got = {};
    struct error e;
    const bool there = str_eq(r->kind, STR("unsubscribe")) && tmail_store_at_service(&app->store);
    bool ok = there ? asks_give(&app->store.line, &arena.allocator, r, &(struct tmail_rec_asked_before_list){}, (str){}, &got, &e) == status_ok
                    : tmail_store_line_ask(&app->store, &tmail_rec_ask_call, &arena.allocator,
                             &(struct tmail_rec_ask_ask){.asked = r}, &got, &e) == status_ok;
    const bool refused = got.refused.len > 0;
    *id = got.id;
    if (!ok) {
        tmail_app_errorf(app, ASKS_UNKNOWN "%s · E lists it if it is", e.text);
    } else if (refused) {
        tmail_app_errorf(app, "Not done: %.*s", (int)got.refused.len, got.refused.ptr);
    }
    alloc_arena_finish(&arena);
    buf_drop(&pc);
    return ok && !refused;
}

static bool asks_is(const struct tmail_rec_asked *r, const char *kind) { return str_eq(r->kind, str_from(kind)); }

static bool asks_failed(const struct tmail_rec_asked *r) { return str_eq(r->state, STR("failed")); }

// Whether it changes something on the server, and not only fetches from it.
static bool asks_changes(const struct tmail_rec_asked *r) {
    return !asks_is(r, "body") && !asks_is(r, "check") && !asks_is(r, "search");
}

size_t tmail_app_send(struct tmail_app *app, size_t i, struct tmail_rec_asked *r) {
    size_t all = r->uids.len + r->moved.len;
    if (app->sent.sent != nullptr) {
        app->sent.sent(app->sent.self, i, r);
    }
    if (app->demo) {
        return all > 0 ? all : 1;
    }
    uint32_t id = 0;
    if (all == 0) {
        return asks_put(app, i, r, &id) ? 1 : 0;
    }
    size_t asked = 0;
    while (asked < all) {
        size_t some = all - asked < ASKS_ITEMS ? all - asked : ASKS_ITEMS;
        struct tmail_rec_asked one = *r;
        if (r->uids.len > 0) {
            one.uids.items = &r->uids.items[asked];
            one.uids.len = some;
        } else {
            one.moved.items = &r->moved.items[asked];
            one.moved.len = some;
        }
        if (!asks_put(app, i, &one, &id)) {
            break;
        }
        asked += some;
        app->accounts.items[i].waiting += asks_changes(r); // counted at once
    }
    return asked;
}

void tmail_app_check(struct tmail_app *app, size_t i, str folder) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (app->demo || (folder.len > 0 && tmail_bufs_has(&acc->syncing, folder))) {
        return;
    }
    if (tmail_app_send(app, i, &(struct tmail_rec_asked){.kind = STR("check"), .folder = folder}) > 0) {
        str shown = folder.len > 0 ? folder : tmail_app_inbox(acc);
        if (!tmail_bufs_has(&acc->syncing, shown)) {
            tmail_bufs_push(&acc->syncing, shown, app->a);
        }
    }
}

static struct asks_mine *asks_mine_new(struct tmail_app *app, enum asks_kind kind, size_t i, uint32_t id) {
    struct asks_mine *m = DECL_PUSH(app->asks->mine, app->a);
    *m = (struct asks_mine){.kind = kind, .account = i, .id = id};
    buf_init(&m->folder, app->a);
    return m;
}

bool tmail_app_want_body(struct tmail_app *app, size_t i, str folder, uint32_t uid) {
    struct tmail_rec_asked r = {
        .kind = STR("body"), .folder = folder, .uidvalidity = tmail_app_uidvalidity(app, i, folder), .uids = {&uid, 1}};
    struct tmail_app_asks *s = app->asks;
    if (s == nullptr) {
        return tmail_app_send(app, i, &r) > 0;
    }
    for (size_t k = 0; k < s->mine.len; k++) {
        const struct asks_mine *m = &s->mine.items[k];
        if (m->kind == asks_body && m->account == i && m->uid == uid && str_eq(buf_str(&m->folder), folder)) {
            return true;
        }
    }
    uint32_t id = 0;
    if (!asks_put(app, i, &r, &id)) {
        return false;
    }
    struct asks_mine *m = asks_mine_new(app, asks_body, i, id);
    buf_put(&m->folder, folder);
    m->uid = uid;
    return true;
}

// Takes one that failed off what is asked: he has dealt with it, or nobody needs to.
static bool asks_give_up(struct tmail_app *app, str account, uint32_t id) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct error e;
    const struct tmail_rec_set_asked_ask ask = {
        .account = account, .id = id, .given_up = true, .at = platform_unix_ms() / 1000};
    bool ok = tmail_store_line_ask(&app->store, &tmail_rec_set_asked_call, &arena.allocator, &ask,
                             &(struct tmail_rec_set_asked_answer){}, &e) == status_ok;
    alloc_arena_finish(&arena);
    if (!ok) {
        tmail_app_errorf(app, "Still listed: %s", e.text);
    }
    return ok;
}

// ---- a search on the server

static void asks_search_end(struct tmail_app *app, size_t i) {
    struct tmail_app_searching *s = &app->accounts.items[i].searching;
    if (s->state == tmail_searching_asked && app->asks != nullptr) {
        for (size_t k = 0; k < app->asks->mine.len; k++) {
            struct asks_mine *m = &app->asks->mine.items[k];
            if (m->kind == asks_search && m->id == s->id && m->account == i) {
                buf_drop(&m->folder);
                app->asks->mine.items[k] = app->asks->mine.items[--app->asks->mine.len];
                break;
            }
        }
        (void)asks_give_up(app, buf_str(&app->accounts.items[i].id), s->id);
    }
    s->state = tmail_searching_none;
    s->uids.len = 0;
}

void tmail_app_search_server_end(struct tmail_app *app) {
    for (size_t i = 0; i < app->accounts.len; i++) {
        asks_search_end(app, i);
    }
}

static void asks_search_begin(struct tmail_app *app, size_t i, str folder) {
    struct tmail_app_searching *s = &app->accounts.items[i].searching;
    if (tmail_store_at_service(&app->store)) {
        // Every message's whole text is at the service, so no mail server need be asked.
        struct tmail_err err;
        buf_clear(&s->folder);
        buf_put(&s->folder, folder);
        s->state = tmail_store_search_text(&app->store, buf_str(&app->accounts.items[i].id), folder, buf_str(&app->search), &s->uids, app->a, &err) == status_ok
                       ? tmail_searching_found
                       : tmail_searching_failed;
        if (s->state == tmail_searching_failed) {
            tmail_app_errorf(app, "The whole texts weren't searched: %.*s", (int)tmail_err_text(&err).len, tmail_err_text(&err).ptr);
        }
        return;
    }
    struct tmail_rec_asked r = {.kind = STR("search"), .folder = folder, .query = buf_str(&app->search)};
    if (app->sent.sent != nullptr) {
        app->sent.sent(app->sent.self, i, &r);
    }
    uint32_t id = 0;
    if (app->asks == nullptr || !asks_put(app, i, &r, &id)) {
        return;
    }
    s->state = tmail_searching_asked;
    s->id = id;
    s->at_ms = platform_timer_ms();
    s->begun = s->told = false;
    buf_clear(&s->folder);
    buf_put(&s->folder, folder);
    (void)asks_mine_new(app, asks_search, i, id);
}

void tmail_app_search_server(struct tmail_app *app) {
    tmail_app_search_server_end(app);
    if (!app->has_search || app->demo) {
        return;
    }
    for (size_t i = 0; i < app->accounts.len; i++) {
        if (app->place.all_inboxes) {
            asks_search_begin(app, i, tmail_app_inbox(&app->accounts.items[i]));
        } else if (i == app->place.account) {
            asks_search_begin(app, i, buf_str(&app->place.folder));
        }
    }
    if (tmail_store_at_service(&app->store)) {
        tmail_app_reload(app); // with those found in the texts
    }
}

// ix itself put a letter in that folder: the cluster's tuimail lists it once it has looked, which it does now rather than at its next turn.
static void asks_look(struct tmail_app *app, size_t i, enum tmail_folder_role role) {
    const struct tmail_folder *folder = tmail_app_folder_for(&app->accounts.items[i], role);
    if (folder == nullptr || !tmail_store_at_service(&app->store)) {
        return;
    }
    const struct tmail_rec_asked r = {.account = buf_str(&app->accounts.items[i].id), .kind = STR("look"), .folder = buf_str(&folder->name)};
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct error e;
    (void)tmail_store_line_ask(&app->store, &tmail_rec_ask_call, &arena.allocator, &(struct tmail_rec_ask_ask){.asked = (struct tmail_rec_asked *)&r},
                               &(struct tmail_rec_ask_answer){}, &e); // one that isn't made: it finds the letter by itself
    alloc_arena_finish(&arena);
}

// Whether no PC fetches, as far as can be told: none has taken the search, or it was taken long ago.
static uint64_t asks_nobody_from(const struct tmail_app_searching *s) {
    return s->at_ms + (s->begun ? ASKS_SEARCHED_MS : ASKS_TAKEN_MS);
}

static bool asks_nobody(const struct tmail_app_searching *s) {
    return platform_timer_ms() >= asks_nobody_from(s);
}

static bool asks_offline(const struct tmail_app_account *acc) {
    return acc->state.kind == tmail_state_offline || acc->state.kind == tmail_state_need_password;
}

static bool asks_search_waits(const struct tmail_app_account *acc) {
    return acc->searching.state == tmail_searching_asked && (asks_offline(acc) || asks_nobody(&acc->searching));
}

// Why account i's search isn't over, after its name when several are searched.
static void asks_search_why(const struct tmail_app *app, size_t i, struct buf *out) {
    const struct tmail_app_account *acc = &app->accounts.items[i];
    if (app->place.all_inboxes && asks_search_waits(acc)) {
        tmail_app_account_name(app, i, out);
        buf_put(out, STR(": "));
    }
    if (acc->state.kind == tmail_state_need_password) {
        buf_put(out, STR("The server is searched once you have signed in: P on the account's row."));
    } else if (asks_offline(acc)) {
        buf_put(out, STR("The server is searched once it can be reached: "));
        tmail_one_line(buf_str(&acc->state.why), 200, out);
    } else if (asks_nobody(&acc->searching)) {
        buf_put(out, STR("The server is searched once a PC fetches the mail: none does now."));
    } else {
        buf_put(out, STR("The server looks through whole messages…"));
    }
}

uint64_t tmail_app_searching_due(const struct tmail_app *app) {
    uint64_t due = UINT64_MAX;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_searching *s = &app->accounts.items[i].searching;
        if (s->state == tmail_searching_asked && !s->told && asks_nobody_from(s) < due) {
            due = asks_nobody_from(s);
        }
    }
    return due;
}

void tmail_app_searching_look(struct tmail_app *app) {
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        if (acc->searching.told || !asks_search_waits(acc)) {
            continue;
        }
        acc->searching.told = true;
        struct buf said;
        buf_init(&said, app->a);
        asks_search_why(app, i, &said);
        tmail_app_info(app, buf_str(&said));
        buf_drop(&said);
    }
}

void tmail_app_searching_said(const struct tmail_app *app, bool why, struct buf *out) {
    // One that waits is said before one that is under way.
    size_t of = app->accounts.len;
    bool waits = false;
    for (size_t i = 0; i < app->accounts.len && !waits; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        waits = asks_search_waits(acc);
        of = waits || (of == app->accounts.len && acc->searching.state == tmail_searching_asked) ? i : of;
    }
    if (of == app->accounts.len) {
        return;
    }
    if (why) {
        asks_search_why(app, of, out);
    } else {
        buf_put(out, waits ? STR(" · the server's wait") : STR(" · searching the server"));
    }
}

// The server's search is over: found, failed with why, or, as r is nullptr, taken off by another window.
static void asks_searched(struct tmail_app *app, const struct asks_mine *m, const struct tmail_rec_asked *r) {
    struct tmail_app_searching *s = &app->accounts.items[m->account].searching;
    if (s->state != tmail_searching_asked || s->id != m->id) {
        return;
    }
    s->state = tmail_searching_none;
    if (r == nullptr) {
        return;
    }
    struct buf name;
    buf_init(&name, app->a);
    tmail_app_folder_name(app, m->account, buf_str(&s->folder), &name);
    if (asks_failed(r)) {
        s->state = tmail_searching_failed;
        struct buf why;
        buf_init(&why, app->a);
        tmail_one_line(r->why, 300, &why);
        tmail_app_errorf(app, "The server didn't search %.*s: %.*s", (int)name.len, name.ptr, (int)why.len, why.ptr);
        buf_drop(&why);
    } else {
        s->state = tmail_searching_found;
        for (size_t k = 0; k < r->uids.len; k++) {
            *DECL_PUSH(s->uids, app->a) = r->uids.items[k];
        }
        tmail_app_reload(app);
        // In all inboxes each server answers in its own time: all found so far.
        size_t n = 0;
        for (size_t i = 0; i < app->accounts.len; i++) {
            n += app->accounts.items[i].searching.uids.len;
        }
        struct buf said;
        buf_init(&said, app->a);
        tmail_plural(n, STR("message"), &said);
        if (app->place.all_inboxes) {
            tmail_app_infof(app, "The servers found %.*s in the inboxes", (int)said.len, said.ptr);
        } else {
            tmail_app_infof(app, "The server found %.*s in %.*s", (int)said.len, said.ptr, (int)name.len, name.ptr);
        }
        buf_drop(&said);
    }
    buf_drop(&name);
    (void)asks_give_up(app, buf_str(&app->accounts.items[m->account].id), m->id);
}

// ---- a list's one click

bool tmail_app_click(struct tmail_app *app, size_t i, str folder, uint32_t uid, str link, uint64_t batch, size_t n,
                     struct buf *why) {
    struct tmail_rec_asked r = {.kind = STR("unsubscribe"),
                                .folder = folder,
                                .uidvalidity = tmail_app_uidvalidity(app, i, folder),
                                .uids = {&uid, 1},
                                .link = link};
    uint32_t id = 0;
    if (app->asks == nullptr) {
        return tmail_app_send(app, i, &r) > 0;
    }
    if (!asks_put(app, i, &r, &id)) {
        str said = buf_str(&app->status.text);
        size_t from = str_starts_with(said, STR(ASKS_UNKNOWN)) ? STR(ASKS_UNKNOWN).len : 0;
        buf_put(why, str_slice(said, from, said.len - from));
        return false;
    }
    struct asks_mine *m = asks_mine_new(app, asks_click, i, id);
    m->batch = batch;
    m->n = n;
    return true;
}

// ---- a message to send, or to put in a folder

struct tmail_app_putting *tmail_app_putting_new(const struct tmail_app *app, enum tmail_app_putting_kind kind,
                                                size_t i) {
    struct allocator *a = alloc_heap();
    struct tmail_app_putting *p = ALLOC_ZEROED(a, struct tmail_app_putting, 1);
    p->kind = kind;
    buf_init(&p->account, a);
    buf_put(&p->account, buf_str(&app->accounts.items[i].id));
    buf_init(&p->from, a);
    p->rcpts = (struct tmail_bufs){.a = a};
    buf_init(&p->raw, a);
    buf_init(&p->folder, a);
    buf_init(&p->message_id, a);
    buf_init(&p->who, a);
    p->to = (struct tmail_addrs){.a = a};
    return p;
}

struct asks_put_job {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_store store;
    struct tmail_app_putting *p;
    size_t account;   // p's
    struct buf again; // the account's id of what is given up
    struct tmail_bufs tried; // and of each of what was asked for before
};

static str asks_folder_named(enum tmail_folder_role role) {
    return role == tmail_folder_drafts ? STR("Drafts") : STR("Sent");
}

void tmail_app_putting_in(struct tmail_app_putting *p, const struct tmail_app *app, size_t i,
                          enum tmail_folder_role role) {
    const struct tmail_app_account *acc = &app->accounts.items[i];
    const struct tmail_folder *f = tmail_app_folder_for(acc, role);
    buf_clear(&p->folder);
    p->find = tmail_app_folders_known(acc) ? tmail_folder_none : role;
    if (p->find == tmail_folder_none) {
        buf_put(&p->folder, f != nullptr ? buf_str(&f->name) : asks_folder_named(role)); // the server gets it if new
    }
}

// The folder that wasn't known to the window: no guess is made while the mail can't be asked.
STATUS static enum status asks_put_where(struct asks_put_job *j, struct tmail_err *err) {
    struct tmail_app_putting *p = j->p;
    if (p->find == tmail_folder_none) {
        return status_ok;
    }
    struct tmail_folders all = {0};
    if (tmail_store_folders(&j->store, buf_str(&p->account), &all, alloc_heap(), err) != status_ok) {
        return status_failed;
    }
    buf_clear(&p->folder);
    for (size_t k = 0; k < all.len && p->folder.len == 0; k++) {
        if (all.items[k].role == p->find) {
            buf_put(&p->folder, buf_str(&all.items[k].name));
        }
    }
    if (p->folder.len == 0) {
        buf_put(&p->folder, asks_folder_named(p->find));
    }
    tmail_folders_drop(&all);
    return status_ok;
}

void tmail_app_putting_free(struct tmail_app_putting *p) {
    if (p == nullptr) {
        return;
    }
    buf_drop(&p->account);
    buf_drop(&p->from);
    tmail_bufs_drop(&p->rcpts);
    buf_drop(&p->raw);
    buf_drop(&p->folder);
    buf_drop(&p->message_id);
    buf_drop(&p->who);
    tmail_kept_drop(&p->replying);
    tmail_kept_drop(&p->draft_of);
    tmail_kept_drop(&p->again);
    tmail_tries_drop(&p->tried);
    tmail_addrs_drop(&p->to);
    ALLOC_DROP(alloc_heap(), p, 1);
}

// Its text first, under the id it is asked with after: so what is asked always has its text.
STATUS static enum status asks_put_whole(struct asks_put_job *j, struct allocator *a, struct tmail_err *err) {
    struct tmail_app_putting *p = j->p;
    str account = buf_str(&p->account);
    if (asks_put_where(j, err) != status_ok) {
        return status_failed;
    }
    struct error e;
    // Where he asked for it before with no answer, there it is asked again: the other place can't know whether it went.
    const bool there = tmail_store_at_service(&j->store) && (p->tried.len == 0 || p->tried.items[0].id >= TMAIL_SPLIT_FIRST);
    if (!there && p->tried.len > 0 && p->tried.items[0].id >= TMAIL_SPLIT_FIRST) {
        p->refused = true;
        tmail_fail(err, TMAIL_CLASS(store), "it was given to the cluster's tuimail before, which may have sent it: look in Sent first");
        return status_failed;
    }
    struct tmail_rec_next_uid_answer next = {};
    const struct tmail_rec_next_uid_ask ask = {.account = account, .folder = STR(TMAIL_ASKED_FOLDER)};
    if (!there && tmail_line_ask(&j->store.line, &tmail_rec_next_uid_call, a, &ask, &next, &e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        return status_failed;
    }
    if (!there && tmail_store_keep_body(&j->store, account, STR(TMAIL_ASKED_FOLDER), next.uid, buf_str(&p->raw), err) !=
        status_ok) {
        return status_failed;
    }
    bool send = p->kind != tmail_app_put_draft;
    struct buf pc;
    buf_init(&pc, a);
    platform_hostname(&pc);
    str *rcpts = ALLOC(a, str, p->rcpts.len + 1);
    for (size_t k = 0; k < p->rcpts.len; k++) {
        rcpts[k] = buf_str(&p->rcpts.items[k]);
    }
    struct tmail_rec_asked r = {.account = account,
                                .id = next.uid,
                                .at = platform_unix_ms() / 1000,
                                .pc = buf_str(&pc),
                                .who = buf_str(&p->who),
                                .kind = send ? STR("send") : STR("append"),
                                .message_id = buf_str(&p->message_id),
                                .draft = !send};
    struct tmail_summary said;
    tmail_summarize(buf_str(&p->raw), &said, a);
    r.subject = buf_str(&said.subject); // in a's memory, as r's
    if (send) {
        r.from = buf_str(&p->from);
        r.recipients = (struct lang_strs){rcpts, p->rcpts.len};
        r.to = buf_str(&p->folder);
    } else {
        r.folder = buf_str(&p->folder);
    }
    // Those of another account of his the window sees to: a row is about one.
    if (send && p->replying.has && p->replying.account == j->account) {
        r.folder = buf_str(&p->replying.folder);
        r.uidvalidity = p->replying.uidvalidity;
        r.uids = (struct lang_u32s){&p->replying.uid, 1};
    }
    if (p->draft_of.has && p->draft_of.account == j->account) {
        r.draft_folder = buf_str(&p->draft_of.folder);
        r.draft_uidvalidity = p->draft_of.uidvalidity;
        r.draft_uid = p->draft_of.uid;
    }
    // What he asked for before with no answer goes in the same change, or this one is refused: one is made.
    struct tmail_rec_ask_ask put = {.asked = &r};
    for (size_t k = 0; k < p->tried.len; k++) {
        *(struct tmail_rec_asked_before *)lang_list_push(a, &tmail_rec_asked_before_desc, &put.before) =
            (struct tmail_rec_asked_before){.account = buf_str(&j->tried.items[k]),
                                            .id = p->tried.items[k].id,
                                            .draft = p->tried.items[k].draft};
    }
    struct tmail_rec_ask_answer got = {};
    const enum status asked = there ? asks_give(&j->store.line, a, &r, &put.before, buf_str(&p->raw), &got, &e)
                                    : tmail_line_ask(&j->store.line, &tmail_rec_ask_call, a, &put, &got, &e);
    p->id = there ? r.id : next.uid;
    if (asked != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        return status_failed;
    }
    if (got.refused.len > 0) {
        p->refused = true;
        tmail_fail(err, TMAIL_CLASS(store), "%.*s", (int)got.refused.len, got.refused.ptr);
        return status_failed;
    }
    if (p->again.has) {
        // Still listed when this fails: he can take it off.
        const struct tmail_rec_set_asked_ask up = {
            .account = buf_str(&j->again), .id = p->again.uid, .given_up = true, .at = r.at};
        (void)tmail_line_ask(&j->store.line, &tmail_rec_set_asked_call, a, &up, &(struct tmail_rec_set_asked_answer){},
                             &e);
    }
    return status_ok;
}

static void asks_put_job_free(struct asks_put_job *j) {
    platform_queue_unref(j->q);
    tmail_app_putting_free(j->p);
    buf_drop(&j->again);
    tmail_bufs_drop(&j->tried);
    ALLOC_DROP(alloc_heap(), j, 1);
}

static void asks_put_run(void *arg) {
    struct asks_put_job *j = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_put);
    e->job = j->job;
    buf_put(&e->account, buf_str(&j->p->account));
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_err err;
    e->ok = asks_put_whole(j, &arena.allocator, &err) == status_ok;
    alloc_arena_finish(&arena);
    if (!e->ok) {
        tmail_one_line(tmail_err_text(&err), 300, &e->error);
    }
    e->put = j->p;
    j->p = nullptr;
    struct platform_queue *q = platform_queue_ref(j->q);
    asks_put_job_free(j);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

bool tmail_app_put_start(struct tmail_app *app, struct tmail_app_putting *p) {
    struct asks_put_job *j = ALLOC_ZEROED(alloc_heap(), struct asks_put_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->store = (struct tmail_store){.line = app->store.line};
    j->p = p;
    buf_init(&j->again, alloc_heap());
    if (p->again.has && p->again.account < app->accounts.len) {
        buf_put(&j->again, buf_str(&app->accounts.items[p->again.account].id));
    }
    j->tried = (struct tmail_bufs){.a = alloc_heap()};
    for (size_t k = 0; k < p->tried.len; k++) {
        tmail_bufs_push(&j->tried, buf_str(&app->accounts.items[p->tried.items[k].account].id), alloc_heap());
    }
    if (tmail_app_account_index(app, buf_str(&p->account), &j->account) &&
        tmail_app_job_start(app, j->job, asks_put_run, j)) {
        return true;
    }
    asks_put_job_free(j);
    return false;
}

void tmail_app_on_put(struct tmail_app *app, struct tmail_app_event *e) {
    struct tmail_app_putting *p = e->put;
    size_t i = 0;
    if (p == nullptr || !tmail_app_account_index(app, buf_str(&e->account), &i)) {
        return;
    }
    str why = buf_str(&e->error);
    if (p->kind == tmail_app_put_unsubscribe) {
        if (!e->ok) {
            tmail_app_agent_mailed(app, p->batch, p->n, false,
                                   p->id != 0 && !p->refused
                                       ? STR("nobody answered as it was asked for, so it may be yet. Don't ask again: E lists it "
                                             "if it waits")
                                       : why);
        } else if (app->asks != nullptr) {
            struct asks_mine *m = asks_mine_new(app, asks_unsubscribe, i, p->id);
            m->batch = p->batch;
            m->n = p->n;
        }
        return;
    }
    bool send = p->kind == tmail_app_put_send;
    if (!e->ok) {
        if (app->composer != nullptr) {
            app->composer->sending = false;
            if (p->id != 0) {
                tmail_tries_add(&app->composer->tried,
                                (struct tmail_try){.account = i, .id = p->id, .draft = !send}, app->a);
            }
        }
        if (p->id != 0 && !p->refused) {
            tmail_app_errorf(app, "Not known whether it was %s: %.*s. Ask again and the first is looked for, so it is done once",
                             send ? "sent" : "saved in Drafts", (int)why.len, why.ptr);
            return;
        }
        tmail_app_errorf(app, "%s: %.*s", send ? "Not sent" : "Not saved in Drafts", (int)why.len, why.ptr);
        return;
    }
    // It is his to lose no more: the servers are asked for it whatever becomes of this window.
    tmail_app_composer_close(app);
    if (send) {
        struct tmail_err err;
        tmail_app_stored(
            STR("remember"),
            tmail_store_remember(&app->store, p->to.items, p->to.len, true, platform_unix_ms() / 1000, &err), &err);
    }
    struct buf done;
    buf_init(&done, app->a);
    enum tmail_state_kind state = app->accounts.items[i].state.kind;
    if (state == tmail_state_offline || state == tmail_state_need_password) {
        buf_format(&done, "It is %s by itself once %s · E lists it, to take back", send ? "sent" : "saved in Drafts",
                   state == tmail_state_offline ? "the server can be reached" : "you have signed in");
    } else {
        buf_put(&done, send ? STR("Sending…") : STR("Saving in Drafts…"));
    }
    tmail_app_put_elsewhere(app, i, &p->replying, &p->draft_of, buf_str(&done));
    buf_drop(&done);
    app->accounts.items[i].waiting++;
    if (app->asks != nullptr) {
        struct asks_mine *m = asks_mine_new(app, send ? asks_send : asks_draft, i, p->id);
        m->recipients = p->to.len;
    }
}

// ---- how what was asked went

static const struct tmail_rec_asked *asks_row(const struct tmail_app *app, size_t i, uint32_t id) {
    const struct tmail_app_asks *s = app->asks;
    str account = buf_str(&app->accounts.items[i].id);
    for (size_t k = 0; s != nullptr && k < s->now.asked.len; k++) {
        const struct tmail_rec_asked *r = &s->now.asked.items[k];
        if (r->id == id && str_eq(r->account, account)) {
            return r;
        }
    }
    return nullptr;
}

// One he is to know of; a message that couldn't be fetched, and a search, are said where they were asked.
static bool asks_refused(const struct tmail_rec_asked *r) {
    return asks_failed(r) && !asks_is(r, "body") && !asks_is(r, "search");
}

size_t tmail_app_not_done(const struct tmail_app *app) {
    size_t n = 0;
    const struct tmail_app_asks *s = app->asks;
    for (size_t k = 0; s != nullptr && k < s->now.asked.len; k++) {
        n += asks_refused(&s->now.asked.items[k]);
    }
    return n;
}

// A message he sent, or saved in Drafts, that is still to go.
static bool asks_to_go(const struct tmail_rec_asked *r) {
    return !asks_failed(r) && (asks_is(r, "send") || (asks_is(r, "append") && r->draft));
}

size_t tmail_app_to_go(const struct tmail_app *app) {
    size_t n = 0;
    const struct tmail_app_asks *s = app->asks;
    for (size_t k = 0; s != nullptr && k < s->now.asked.len; k++) {
        n += asks_to_go(&s->now.asked.items[k]);
    }
    return n;
}

static void asks_subject(const struct tmail_rec_asked *r, struct buf *out) {
    if (r->subject.len > 0) {
        buf_put(out, STR(": “"));
        tmail_one_line(r->subject, 60, out);
        buf_put(out, STR("”"));
    }
}

// "Not starred, 2 messages in Inbox": what r would have done; "To be sent": what it does yet. Appended.
static void asks_describe(const struct tmail_app *app, size_t i, const struct tmail_rec_asked *r, struct buf *out) {
    struct buf to;
    buf_init(&to, app->a);
    if (asks_is(r, "send")) {
        buf_put(out, asks_failed(r) ? STR("Not sent") : STR("To be sent"));
        if (r->recipients.len > 0) {
            buf_put(out, STR(", to "));
            tmail_one_line(r->recipients.items[0], 60, out);
            if (r->recipients.len > 1) {
                buf_format(out, " and %zu more", r->recipients.len - 1);
            }
        }
        asks_subject(r, out);
        buf_drop(&to);
        return;
    }
    if (asks_is(r, "append")) {
        buf_put(out, asks_to_go(r) ? STR("To be saved in Drafts")
                     : r->draft    ? STR("Not saved in Drafts")
                                   : STR("Sent, but the copy in Sent wasn't kept"));
        asks_subject(r, out);
        buf_drop(&to);
        return;
    }
    if (asks_is(r, "seen")) {
        buf_put(out, r->on ? STR("Not marked read") : STR("Not marked unread"));
    } else if (asks_is(r, "flagged")) {
        buf_put(out, r->on ? STR("Not starred") : STR("Not unstarred"));
    } else if (asks_is(r, "answered")) {
        buf_put(out, STR("Not marked answered"));
    } else if (asks_is(r, "tag")) {
        buf_put(out, r->on ? STR("Not tagged ") : STR("Not taken off: "));
        tmail_one_line(r->tag, 60, out);
    } else if (asks_is(r, "move") || asks_is(r, "move back")) {
        tmail_app_folder_name(app, i, r->to, &to);
        buf_format(out, "Not moved%s to %.*s", asks_is(r, "move") ? "" : " back", (int)to.len, to.ptr);
    } else if (asks_is(r, "delete")) {
        buf_put(out, STR("Not deleted"));
    } else if (asks_is(r, "unsubscribe")) {
        buf_put(out, STR("Not unsubscribed"));
        struct tmail_unsub_target target;
        if (tmail_one_click_target(r->link, &target, app->a)) {
            buf_put(out, STR(" at "));
            tmail_one_line(buf_str(&target.host), 60, out);
            tmail_unsub_target_drop(&target);
        }
    } else {
        buf_put(out, STR("Not checked"));
    }
    size_t n = r->uids.len + r->moved.len;
    if (n > 0) {
        buf_put(out, STR(", "));
        tmail_plural(n, STR("message"), out);
    }
    if (r->folder.len > 0) {
        buf_put(out, STR(" in "));
        tmail_app_folder_name(app, i, r->folder, out);
    }
    buf_drop(&to);
}

static void asks_say_refused(struct tmail_app *app, size_t i, const struct tmail_rec_asked *r, str after) {
    struct buf what;
    buf_init(&what, app->a);
    asks_describe(app, i, r, &what);
    buf_put(&what, STR(": "));
    tmail_one_line(r->why, 300, &what);
    buf_put(&what, after);
    tmail_app_error(app, buf_str(&what));
    buf_drop(&what);
}

static void asks_ended(struct tmail_app *app, const struct asks_mine *m, const struct tmail_rec_asked *failed) {
    str account = buf_str(&app->accounts.items[m->account].id);
    str why = failed != nullptr ? failed->why : STR("");
    str folder = buf_str(&m->folder);
    switch (m->kind) {
    case asks_body: {
        struct buf raw;
        buf_init(&raw, app->a);
        struct tmail_err err;
        const enum tmail_body_at at =
            failed == nullptr ? tmail_app_body(app, m->account, folder, m->uid, false, &raw, &err) : tmail_body_none;
        if (at == tmail_body_unread) {
            tmail_app_body_came(app, m->account, folder, m->uid, tmail_answer_failed, tmail_err_text(&err));
        } else if (at != tmail_body_coming) {
            enum tmail_answer answer = failed != nullptr       ? tmail_answer_failed
                                       : at == tmail_body_here ? tmail_answer_found
                                                               : tmail_answer_gone;
            tmail_app_body_came(app, m->account, folder, m->uid, answer, failed != nullptr ? why : buf_str(&raw));
        }
        buf_drop(&raw);
        if (failed != nullptr) {
            (void)asks_give_up(app, account, m->id); // said where he opened it
        }
        break;
    }
    case asks_send:
        if (failed == nullptr) {
            struct buf said;
            buf_init(&said, app->a);
            buf_put(&said, STR("Sent to "));
            tmail_plural(m->recipients, STR("recipient"), &said);
            tmail_app_info(app, buf_str(&said));
            buf_drop(&said);
            asks_look(app, m->account, tmail_folder_sent);
        }
        break;
    case asks_draft:
        if (failed == nullptr) {
            asks_look(app, m->account, tmail_folder_drafts);
            tmail_app_info(app, STR("Saved in Drafts"));
        }
        break;
    case asks_unsubscribe:
        tmail_app_agent_mailed(app, m->batch, m->n, failed == nullptr, why);
        break;
    case asks_click:
        if (failed == nullptr) {
            tmail_app_info(app, STR("Unsubscribed with one click"));
        }
        tmail_app_agent_clicked(app, m->batch, m->n, failed == nullptr, why);
        break;
    case asks_search:
        break; // asks_searched
    }
}

// Those of this window's that ended.
static void asks_mine_look(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    bool unknown = false;
    for (size_t k = 0; k < s->mine.len; k++) {
        struct asks_mine *m = &s->mine.items[k];
        m->seen = m->seen || asks_row(app, m->account, m->id) != nullptr;
        unknown = unknown || !m->seen;
    }
    if (unknown && !s->now.more) {
        // Asked for after this answer was made, or made on the server before it was: asked now, which one it is.
        struct tmail_rec_asks_answer now = {};
        struct error e;
        if (tmail_store_line_ask(&app->store, &tmail_rec_asks_call, alloc_heap(), &(struct tmail_rec_asks_ask){}, &now,
                           &e) != status_ok) {
            return;
        }
        lang_clear(alloc_heap(), &tmail_rec_asks_answer_desc, &s->now);
        s->now = now;
    }
    for (size_t k = 0; k < s->mine.len;) {
        struct asks_mine m = s->mine.items[k];
        const struct tmail_rec_asked *r = asks_row(app, m.account, m.id);
        bool sending = m.kind == asks_send || m.kind == asks_unsubscribe;
        bool sent = r != nullptr && sending && asks_is(r, "append"); // its copy is what waits
        bool found = r != nullptr && str_eq(r->state, STR("found"));
        if (m.kind == asks_search && r != nullptr && m.id == app->accounts.items[m.account].searching.id) {
            app->accounts.items[m.account].searching.begun = str_eq(r->state, STR("begun"));
        }
        if ((r == nullptr && s->now.more) || (r != nullptr && !sent && !found && !asks_failed(r))) {
            k++;
            continue;
        }
        for (size_t j = k + 1; j < s->mine.len; j++) {
            s->mine.items[j - 1] = s->mine.items[j];
        }
        s->mine.len--; // what follows from it may ask for more
        if (m.kind == asks_search) {
            asks_searched(app, &m, r);
        } else {
            asks_ended(app, &m, sent ? nullptr : r);
        }
        buf_drop(&m.folder);
    }
}

static bool asks_listed(const struct tmail_rec_asks_answer *in, const struct tmail_rec_asked *r) {
    for (size_t k = 0; k < in->asked.len; k++) {
        const struct tmail_rec_asked *o = &in->asked.items[k];
        if (o->id == r->id && asks_refused(o) && str_eq(o->account, r->account)) {
            return true;
        }
    }
    return false;
}

static void asks_counted(struct tmail_app *app) {
    const struct tmail_rec_asks_answer *now = &app->asks->now;
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        str id = buf_str(&acc->id);
        acc->waiting = 0;
        tmail_bufs_drop(&acc->syncing);
        for (size_t k = 0; k < now->asked.len; k++) {
            const struct tmail_rec_asked *r = &now->asked.items[k];
            if (!str_eq(r->account, id) || asks_failed(r) || str_eq(r->state, STR("found"))) {
                continue;
            }
            acc->waiting += asks_changes(r);
            if (asks_is(r, "check")) {
                tmail_bufs_push(&acc->syncing, r->folder.len > 0 ? r->folder : tmail_app_inbox(acc), app->a);
            }
        }
        for (size_t k = 0; k < now->deletes.len; k++) {
            acc->waiting += str_eq(now->deletes.items[k].account, id);
        }
    }
}

static void asks_on_asked(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    struct tmail_rec_asks_answer got = {};
    struct error e;
    for (enum lang_follow_news n; (n = lang_follow_take(s->asked, &got, &e)) != lang_follow_none;) {
        if (n != lang_follow_answered) {
            continue; // the accounts say what is lost
        }
        struct tmail_rec_asks_answer before = s->now;
        s->now = got;
        got = (struct tmail_rec_asks_answer){};
        for (size_t k = 0; k < s->now.asked.len; k++) {
            const struct tmail_rec_asked *r = &s->now.asked.items[k];
            size_t i = 0;
            bool found = str_eq(r->state, STR("found"));
            if (!(asks_failed(r) || found) || !tmail_app_account_index(app, r->account, &i)) {
                continue;
            }
            if (asks_refused(r)) {
                if (!asks_listed(&before, r)) {
                    asks_say_refused(app, i, r, ASKS_NOT_DONE);
                }
                continue;
            }
            // A search's may be another window's of this PC, which has it in a moment.
            bool soon = asks_is(r, "search") && (platform_unix_ms() / 1000) - r->at < ASKS_LEFT;
            bool waited = soon || !str_eq(r->pc, buf_str(&s->pc));
            for (size_t m = 0; m < s->mine.len && !waited; m++) {
                waited = s->mine.items[m].account == i && s->mine.items[m].id == r->id;
            }
            if (!waited) {
                (void)asks_give_up(app, r->account, r->id); // the window that opened it is gone
            }
        }
        lang_clear(alloc_heap(), &tmail_rec_asks_answer_desc, &before);
        asks_mine_look(app);
        asks_counted(app);
    }
}

// ---- the accounts and their folders

static void asks_state(struct tmail_app *app, size_t i, enum tmail_state_kind kind, str why) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (kind == tmail_state_need_password && acc->state.kind != kind) {
        // Signing in is the one way left (ORD-362: no password prompt, no password_command).
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_account_name(app, i, &name);
        tmail_app_errorf(app, "%.*s needs you to sign in: P on its row opens your browser", (int)name.len, name.ptr);
        buf_drop(&name);
    }
    // Why it's offline, once, until it was back.
    if (kind == tmail_state_offline && !acc->said_offline) {
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_account_name(app, i, &name);
        tmail_app_errorf(app, "%.*s is offline, and tried again by itself: %.*s", (int)name.len, name.ptr, (int)why.len,
                         why.ptr);
        buf_drop(&name);
    }
    acc->said_offline = kind == tmail_state_offline;
    acc->state.kind = kind;
    buf_clear(&acc->state.why);
    buf_put(&acc->state.why, why);
}

static void asks_on_accounts(struct tmail_app *app) {
    struct tmail_rec_accounts_answer got = {};
    struct error e;
    for (enum lang_follow_news n; (n = lang_follow_take(app->asks->accounts, &got, &e)) != lang_follow_none;) {
        for (size_t i = 0; i < app->accounts.len; i++) {
            if (n != lang_follow_answered) {
                asks_state(app, i, tmail_state_offline, STR("no PC that keeps the mail can be asked"));
                continue;
            }
            for (size_t k = 0; k < got.accounts.len; k++) {
                const struct tmail_rec_account *r = &got.accounts.items[k];
                if (!str_eq(r->account, buf_str(&app->accounts.items[i].id))) {
                    continue;
                }
                enum tmail_state_kind kind = str_eq(r->state, STR("online"))    ? tmail_state_online
                                             : str_eq(r->state, STR("sign in")) ? tmail_state_need_password
                                                                                : tmail_state_offline;
                asks_state(app, i, kind, r->why);
            }
        }
        if (n == lang_follow_answered) {
            lang_clear(alloc_heap(), &tmail_rec_accounts_answer_desc, &got);
        }
    }
}

// The unread messages of account i's folder past from, up to to: told of, the newest when there are many.
static void asks_announce(struct tmail_app *app, size_t i, str folder, uint32_t from, uint32_t to) {
    str id = buf_str(&app->accounts.items[i].id);
    struct tmail_u32s uids = {0};
    struct tmail_err err;
    if (tmail_store_uids(&app->store, id, folder, from + 1, to, &uids, app->a, &err) != status_ok) {
        tmail_u32s_drop(&uids);
        return;
    }
    struct buf account;
    buf_init(&account, app->a);
    if (app->accounts.len > 1) {
        tmail_app_account_name(app, i, &account);
    }
    for (size_t k = uids.len > ASKS_ANNOUNCED ? uids.len - ASKS_ANNOUNCED : 0; k < uids.len; k++) {
        struct tmail_message m;
        bool found = false;
        if (tmail_store_message(&app->store, id, folder, uids.items[k], &m, &found, app->a, &err) == status_ok &&
            found) {
            if (!m.flags.seen) {
                tmail_notifier_add(&app->notifier, buf_str(&account), tmail_addr_short(&m.summary.from),
                                   buf_str(&m.summary.subject));
            }
            tmail_message_drop(&m);
        }
    }
    buf_drop(&account);
    tmail_u32s_drop(&uids);
}

// folder was made again on the server: its UIDs mean other messages, so nothing here may act on the old.
static void asks_made_again(struct tmail_app *app, size_t i, str folder) {
    if (app->reader != nullptr && app->reader->account == i && str_eq(buf_str(&app->reader->folder), folder)) {
        tmail_app_reader_close(app);
        if (app->focus == tmail_focus_reader) {
            app->focus = tmail_focus_list;
        }
    }
    for (size_t k = app->marked.len; k-- > 0;) {
        const struct tmail_key *m = &app->marked.items[k];
        if (m->account == i && str_eq(buf_str(&m->folder), folder)) {
            (void)tmail_keys_take(&app->marked, m->account, folder, m->uid);
        }
    }
}

static void asks_folders(struct tmail_app *app, size_t i, const struct tmail_rec_folders_answer *got) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    struct tmail_folders before = acc->folders;
    acc->folders = (struct tmail_folders){0};
    tmail_folders_of(got->folders.items, got->folders.len, &acc->folders, app->a);
    bool placed = app->place.all_inboxes || app->place.account != i;
    for (size_t k = 0; k < acc->folders.len; k++) {
        const struct tmail_folder *f = &acc->folders.items[k];
        str name = buf_str(&f->name);
        placed = placed || str_eq(name, buf_str(&app->place.folder));
        for (size_t j = 0; j < before.len; j++) {
            const struct tmail_folder *b = &before.items[j];
            if (!str_eq(buf_str(&b->name), name)) {
                continue;
            }
            if (b->known.uidvalidity != 0 && b->known.uidvalidity != f->known.uidvalidity) {
                asks_made_again(app, i, name);
            } else if (b->known.high > 0 && f->known.high > b->known.high && f->role == tmail_folder_inbox) {
                asks_announce(app, i, name, b->known.high, f->known.high);
            }
            if (f->known.low < b->known.low && tmail_app_shows(app, i, name)) {
                app->older_came = true;
            }
            break;
        }
    }
    tmail_folders_drop(&before);
    if (!placed) {
        tmail_app_place_set(app, false, i, tmail_app_inbox(acc));
        tmail_app_reload(app);
    }
}

static void asks_on_folders(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    for (size_t i = 0; i < s->len; i++) {
        struct tmail_rec_folders_answer got = {};
        struct error e;
        for (enum lang_follow_news n;
             s->of[i].folders != nullptr && (n = lang_follow_take(s->of[i].folders, &got, &e)) != lang_follow_none;) {
            if (n == lang_follow_answered) {
                asks_folders(app, i, &got);
                lang_clear(alloc_heap(), &tmail_rec_folders_answer_desc, &got);
            }
        }
    }
}

// ---- the list

void tmail_app_follow_place(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    for (size_t i = 0; s != nullptr && i < s->len; i++) {
        struct asks_account *f = &s->of[i];
        if (!app->place.all_inboxes && app->place.account != i) {
            lang_follow_end(f->page);
            f->page = nullptr;
            continue;
        }
        str folder = app->place.all_inboxes ? tmail_app_inbox(&app->accounts.items[i]) : buf_str(&app->place.folder);
        // Scrolled past the newest: those from the newest one on the screen.
        bool has_until = false;
        int64_t until = 0;
        for (size_t k = app->list_scroll; k < app->items.len && k < app->list_scroll + app->list_rows; k++) {
            const struct tmail_item *it = &app->items.items[k];
            if (app->list_scroll + app->list_rows > ASKS_PAGE / 2 && it->account == i) {
                until = !has_until || it->message.summary.date > until ? it->message.summary.date : until;
                has_until = true;
            }
        }
        if (f->page != nullptr && str_eq(buf_str(&f->folder), folder) && f->has_until == has_until &&
            f->until == until) {
            continue;
        }
        const struct tmail_rec_find_ask ask = {.account = buf_str(&app->accounts.items[i].id),
                                               .in_folder = true,
                                               .folder = folder,
                                               .has_until = has_until,
                                               .until = until,
                                               .most = ASKS_PAGE};
        if (f->page == nullptr) {
            f->page = asks_follow(app, &tmail_rec_find_call, &ask);
        } else {
            lang_follow_ask(f->page, &ask);
        }
        buf_clear(&f->folder);
        buf_put(&f->folder, folder);
        f->has_until = has_until;
        f->until = until;
    }
}

static bool asks_same_flags(const struct tmail_flags *x, const struct tmail_flags *y) {
    bool same = x->seen == y->seen && x->flagged == y->flagged && x->answered == y->answered && x->draft == y->draft &&
                x->tags.len == y->tags.len;
    for (size_t t = 0; same && t < x->tags.len; t++) {
        same = str_eq(buf_str(&x->tags.items[t]), buf_str(&y->tags.items[t]));
    }
    return same;
}

// The page as the database has it now: what changed of the messages listed shown, and the list read again when one
// came or went.
static void asks_page(struct tmail_app *app, size_t i, const struct tmail_rec_find_answer *got) {
    const struct asks_account *f = &app->asks->of[i];
    str folder = buf_str(&f->folder);
    bool *there = ALLOC_ZEROED(app->a, bool, app->items.len + 1);
    bool other = false;
    for (size_t k = 0; k < got->messages.len; k++) {
        struct tmail_message m;
        tmail_message_of(&got->messages.items[k], &m, app->a);
        struct tmail_item *it = nullptr;
        for (size_t j = 0; j < app->items.len && it == nullptr; j++) {
            struct tmail_item *x = &app->items.items[j];
            if (x->message.uid == m.uid && x->account == i && str_eq(buf_str(&x->message.folder), folder)) {
                it = x;
                there[j] = true;
            }
        }
        other = other || it == nullptr;
        if (it != nullptr && !asks_same_flags(&it->message.flags, &m.flags)) {
            tmail_flags_drop(&it->message.flags);
            tmail_app_flags_copy(&it->message.flags, &m.flags, app->a);
        }
        if (it != nullptr && m.preview.len > 0 && !str_eq(buf_str(&it->message.preview), buf_str(&m.preview))) {
            buf_clear(&it->message.preview);
            buf_put(&it->message.preview, buf_str(&m.preview));
        }
        struct tmail_app_reader *r = app->reader;
        if (r != nullptr && r->account == i && r->uid == m.uid && str_eq(buf_str(&r->folder), folder)) {
            tmail_flags_drop(&r->message.flags);
            tmail_app_flags_copy(&r->message.flags, &m.flags, app->a);
        }
        tmail_message_drop(&m);
    }
    // One listed that the page would have, were it still there.
    bool all = got->next.len == 0;
    int64_t oldest = got->messages.len > 0 ? got->messages.items[got->messages.len - 1].date : 0;
    for (size_t j = 0; (all || got->messages.len > 0) && j < app->items.len && !other; j++) {
        const struct tmail_item *it = &app->items.items[j];
        int64_t date = it->message.summary.date;
        other = !there[j] && it->account == i && str_eq(buf_str(&it->message.folder), folder) &&
                (all || date > oldest) && (!f->has_until || date <= f->until);
    }
    ALLOC_DROP(app->a, there, app->items.len + 1);
    if (other && !app->has_search) {
        tmail_app_reload(app);
    }
}

static void asks_on_pages(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    for (size_t i = 0; i < s->len; i++) {
        struct tmail_rec_find_answer got = {};
        struct error e;
        for (enum lang_follow_news n;
             s->of[i].page != nullptr && (n = lang_follow_take(s->of[i].page, &got, &e)) != lang_follow_none;) {
            if (n == lang_follow_answered) {
                if (tmail_app_shows(app, i, buf_str(&s->of[i].folder))) {
                    asks_page(app, i, &got);
                }
                lang_clear(alloc_heap(), &tmail_rec_find_answer_desc, &got);
            }
        }
    }
}

void tmail_app_on_news(struct tmail_app *app) {
    struct tmail_app_asks *s = app->asks;
    if (s == nullptr) {
        return;
    }
    atomic_store(&s->told, false); // before it is taken: what comes meanwhile is told again
    tmail_keys_clear(&app->meant); // a folder's UIDs may mean other messages now
    if (s->accounts != nullptr) {
        asks_on_accounts(app);
    }
    asks_on_folders(app);
    asks_on_pages(app);
    if (s->asked != nullptr) {
        asks_on_asked(app);
    }
    tmail_app_older_shown(app);
    tmail_app_follow_place(app);
}

// ---- what wasn't done, and what is still to be sent

static int asks_newest_first(const void *x, const void *y) {
    const struct tmail_rec_asked *a = *(const struct tmail_rec_asked *const *)x;
    const struct tmail_rec_asked *b = *(const struct tmail_rec_asked *const *)y;
    return (a->at < b->at) - (a->at > b->at);
}

void tmail_app_pick_not_done(struct tmail_app *app) {
    struct allocator *a = app->a;
    size_t n = tmail_app_not_done(app) + tmail_app_to_go(app);
    if (n == 0) {
        tmail_app_info(app, STR("Nothing was refused, and no message waits to be sent"));
        return;
    }
    const struct tmail_rec_asks_answer *now = &app->asks->now;
    const struct tmail_rec_asked **rows = ALLOC(a, const struct tmail_rec_asked *, n);
    size_t len = 0;
    for (size_t k = 0; k < now->asked.len; k++) {
        if (asks_refused(&now->asked.items[k]) || asks_to_go(&now->asked.items[k])) {
            rows[len++] = &now->asked.items[k];
        }
    }
    qsort(rows, len, sizeof(rows[0]), asks_newest_first);
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_not_done;
    buf_init(&p->folder, a);
    buf_init(&p->title, a);
    buf_put(&p->title, STR(" To be sent, and not done "));
    struct buf item;
    buf_init(&item, a);
    for (size_t k = 0; k < len; k++) {
        size_t i = 0;
        if (!tmail_app_account_index(app, rows[k]->account, &i)) {
            continue;
        }
        buf_clear(&item);
        tmail_short_date(rows[k]->at, platform_unix_ms() / 1000, &item);
        buf_put(&item, STR("  "));
        if (rows[k]->who.len > 0) {
            buf_put(&item, STR("AI agent "));
            tmail_one_line(rows[k]->who, 40, &item);
            buf_put(&item, STR(": "));
        }
        asks_describe(app, i, rows[k], &item);
        if (rows[k]->why.len > 0) {
            buf_put(&item, STR(": "));
            tmail_one_line(rows[k]->why, 300, &item);
        }
        tmail_bufs_push(&p->items, buf_str(&item), a);
        tmail_bufs_push(&p->targets, rows[k]->account, a);
        *DECL_PUSH(p->ids, a) = rows[k]->id;
    }
    buf_drop(&item);
    ALLOC_DROP(a, rows, n);
    tmail_app_picker_close(app);
    app->picker = p;
}

// What he chose of E's list, done on a job: the database may be long in answering.
struct tmail_app_dealing {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_store store;
    struct retry_stop *stop;
    struct buf account; // its id
    uint32_t id;
    bool take_back; // before a server has it: it is listed as not sent, its text kept, until he sends it or takes it off
    bool give_up;   // it goes off the list
    bool open;      // its text is written on with
    bool found;     // the text
    struct buf raw;
};

void tmail_app_dealing_free(struct tmail_app_dealing *d) {
    if (d == nullptr) {
        return;
    }
    platform_queue_unref(d->q);
    retry_stop_free(d->stop);
    buf_drop(&d->account);
    buf_drop(&d->raw);
    ALLOC_DROP(alloc_heap(), d, 1);
}

static void asks_deal_run(void *arg) {
    struct tmail_app_dealing *d = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_dealt);
    e->job = d->job;
    e->deal = d;
    e->ok = true;
    if (d->take_back || d->give_up) {
        struct alloc_arena arena;
        alloc_arena_init(&arena, alloc_heap());
        struct error err;
        const struct tmail_rec_set_asked_ask ask = {.account = buf_str(&d->account),
                                                    .id = d->id,
                                                    .taken_back = d->take_back,
                                                    .given_up = d->give_up,
                                                    .why = d->take_back ? STR("taken back, its text kept") : STR(""),
                                                    .at = platform_unix_ms() / 1000};
        e->ok = tmail_store_line_ask(&d->store, &tmail_rec_set_asked_call, &arena.allocator, &ask,
                                     &(struct tmail_rec_set_asked_answer){}, &err) == status_ok;
        alloc_arena_finish(&arena);
        if (!e->ok) {
            buf_put(&e->error, error_text(&err));
        }
    }
    struct tmail_err unread;
    if (e->ok && d->open &&
        tmail_store_body(&d->store, buf_str(&d->account), STR(TMAIL_ASKED_FOLDER), d->id, &d->raw, &d->found,
                         &unread) != status_ok) {
        d->found = false;
        tmail_one_line(tmail_err_text(&unread), 300, &e->error);
    }
    struct platform_queue *q = platform_queue_ref(d->q);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

static void asks_deal(struct tmail_app *app, const struct tmail_rec_asked *r, bool take_back, bool give_up, bool open) {
    if (app->dealing != nullptr) {
        tmail_app_info(app, STR("The one before is still being seen to"));
        return;
    }
    struct tmail_app_dealing *d = ALLOC_ZEROED(alloc_heap(), struct tmail_app_dealing, 1);
    d->q = platform_queue_ref(app->events);
    d->job = tmail_app_job_id(app);
    d->stop = retry_stop_new();
    d->store = (struct tmail_store){.line = app->store.line, .stop = d->stop};
    buf_init(&d->account, alloc_heap());
    buf_put(&d->account, r->account);
    buf_init(&d->raw, alloc_heap());
    d->id = r->id;
    d->take_back = take_back;
    d->give_up = give_up;
    d->open = open;
    if (tmail_app_job_start(app, d->job, asks_deal_run, d)) {
        app->dealing = d->stop;
    } else {
        tmail_app_dealing_free(d);
        tmail_app_error(app, STR("That can't be done now: try again"));
    }
}

void tmail_app_on_dealt(struct tmail_app *app, struct tmail_app_event *e) {
    const struct tmail_app_dealing *d = e->deal;
    app->dealing = nullptr;
    size_t i = 0;
    str why = buf_str(&e->error);
    if (!e->ok) {
        tmail_app_errorf(app, "%s: %.*s", d->take_back ? "Not taken back" : "Still listed", (int)why.len, why.ptr);
    } else if (d->give_up) {
        tmail_app_info(app, STR("Taken off the list"));
    } else if (!d->open) {
        tmail_app_info(app, STR("Not sent: E still lists it, with its text"));
    } else if (d->found && tmail_app_account_index(app, buf_str(&d->account), &i)) {
        tmail_app_start_with(app, i, STR(TMAIL_ASKED_FOLDER), d->id, buf_str(&d->raw), tmail_pending_edit_draft);
    } else if (why.len > 0) {
        tmail_app_errorf(app, "Its text can't be read now, E still lists it: %.*s", (int)why.len, why.ptr);
    } else {
        tmail_app_error(app, STR("Its text isn't here any more"));
    }
}

void tmail_app_not_done_open(struct tmail_app *app, const struct tmail_picker *p, bool dismiss) {
    size_t i = 0;
    if (p->selected >= p->ids.len || !tmail_app_account_index(app, buf_str(&p->targets.items[p->selected]), &i)) {
        return;
    }
    const struct tmail_rec_asked *r = asks_row(app, i, (uint32_t)p->ids.items[p->selected]);
    if (r == nullptr) {
        tmail_app_info(app, STR("That was dealt with already"));
    } else if (asks_to_go(r)) {
        asks_deal(app, r, true, false, !dismiss);
    } else if (dismiss) {
        asks_deal(app, r, false, true, false);
    } else if (asks_is(r, "send") || (asks_is(r, "append") && r->draft)) {
        asks_deal(app, r, false, false, true);
    } else {
        asks_say_refused(app, i, r, STR(""));
    }
}

void tmail_app_not_done_of(struct tmail_app *app, size_t i, uint32_t id, struct tmail_composer *c) {
    const struct tmail_rec_asked *r = asks_row(app, i, id);
    tmail_kept_drop(&c->draft_of);
    c->draft_of = (struct tmail_kept){0};
    tmail_kept_set(&c->again, i, STR(TMAIL_ASKED_FOLDER), 0, id, app->a);
    if (r == nullptr) {
        return;
    }
    if (asks_is(r, "send") && r->uids.len > 0) {
        tmail_kept_set(&c->replying, i, r->folder, r->uidvalidity, r->uids.items[0], app->a);
    }
    if (r->draft_uid != 0) {
        tmail_kept_set(&c->draft_of, i, r->draft_folder, r->draft_uidvalidity, r->draft_uid, app->a);
    }
}
