// Writing mail (app.rs's composer side): the composer opened for a new message, a reply, a
// forward or a saved draft; the message sent behind a question; kept in Drafts; files attached.
//
// Not as the Rust (ORD-362): a send refused for a password asks for none (passwords aren't
// ported: accounts sign in), and Ctrl-e's editor is dropped.
#include "app.h"
#include "tuimail/calls.h"
#include "store.h"
#include "split.h"

#include "decl.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/system.h"
#include "platform/thread.h"
#include "tmail.h"

// --- The composer ---------------------------------------------------------------------------------

void tmail_app_composer_close(struct tmail_app *app) {
    if (app->composer != nullptr) {
        tmail_composer_drop(app->composer);
        ALLOC_DROP(app->a, app->composer, 1);
        app->composer = nullptr;
    }
}

void tmail_app_compose(struct tmail_app *app, size_t account, enum tmail_compose_kind kind,
                       const struct tmail_draft *draft) {
    tmail_app_composer_close(app);
    app->composer = ALLOC(app->a, struct tmail_composer, 1);
    tmail_composer_init(app->composer, account, kind, draft, app->a);
}

// The account a new message is from: the message being read's, else the place's.
static size_t compose_account(const struct tmail_app *app) {
    if (app->reader != nullptr && app->focus == tmail_focus_reader) {
        return app->reader->account;
    }
    if (!app->place.all_inboxes) {
        return app->place.account;
    }
    const struct tmail_item *it = tmail_app_selected_item(app);
    return it != nullptr ? it->account : 0;
}

void tmail_app_pending_drop(struct tmail_app *app) {
    if (app->pending.has) {
        buf_drop(&app->pending.folder);
    }
    app->pending = (struct tmail_app_pending){0};
}

void tmail_app_compose_new(struct tmail_app *app) {
    if (app->accounts.len == 0) {
        return;
    }
    size_t account = compose_account(app);
    struct tmail_draft draft;
    tmail_draft_init(&draft, app->a);
    tmail_signature(&app->accounts.items[account].account, &draft.body);
    // A reply waiting for its message is given up: it won't open later over this one.
    tmail_app_pending_drop(app);
    tmail_app_compose(app, account, tmail_compose_new, &draft);
    tmail_draft_drop(&draft);
}

// A kept message as a key, if its account is still here and its UID still means it.
static bool compose_resolve(struct tmail_app *app, const struct tmail_kept *k) {
    return k->has && k->account < app->accounts.len &&
           tmail_app_still_means(app, k->account, buf_str(&k->folder), k->uidvalidity);
}

// Deletes the saved draft a sent or saved message replaces: in its own account, only if it's still
// that message. done: what was done, said; that the older draft stays too, when it can't be taken away now.
static void compose_replace_draft(struct tmail_app *app, const struct tmail_kept *draft_of, str done) {
    if (draft_of->has && draft_of->account < app->accounts.len) {
        uint32_t uid = draft_of->uid;
        str folder = buf_str(&draft_of->folder);
        uint32_t now = 0;
        if (!tmail_app_uidvalidity_read(app, draft_of->account, folder, &now) ||
            (compose_resolve(app, draft_of) &&
             !tmail_app_delete_forever(app, draft_of->account, folder, draft_of->uidvalidity, &uid, 1))) {
            tmail_app_errorf(app, "%.*s · The older draft stays in Drafts: the mail can't be reached now", (int)done.len,
                             done.ptr);
            return;
        }
    }
    tmail_app_info(app, done);
}

void tmail_app_put_elsewhere(struct tmail_app *app, size_t i, const struct tmail_kept *replying,
                             const struct tmail_kept *draft_of, str done) {
    if (replying->has && replying->account != i && compose_resolve(app, replying)) {
        const struct tmail_key key = {.account = replying->account, .folder = replying->folder, .uid = replying->uid};
        (void)tmail_app_set_flag(app, &key, 1, tmail_flag_answered, true);
    }
    if (draft_of->has && draft_of->account != i) {
        compose_replace_draft(app, draft_of, done);
    } else {
        tmail_app_info(app, done);
    }
}

// --- Replies, forwards and drafts, made on a thread of their own (quoting lays out HTML) ----------

struct compose_job {
    struct platform_queue *q;
    uint64_t job;
    struct buf account_id;
    // The app's: its accounts are made at the start and never change, and its jobs are joined
    // before they go.
    const struct tmail_account *account;
    enum tmail_pending_kind kind;
    struct buf raw;
    struct tmail_kept kept;
    bool archived; // the archive's copy: in no folder here, so a reply to it marks nothing answered
    struct lang_line line; // to ask for a letter that is being written
};

static void compose_job_free(struct compose_job *j) {
    platform_queue_unref(j->q);
    buf_drop(&j->account_id);
    buf_drop(&j->raw);
    tmail_kept_drop(&j->kept);
    ALLOC_DROP(alloc_heap(), j, 1);
}

static void compose_kept_copy(struct tmail_kept *to, const struct tmail_kept *from) {
    if (from->has) {
        tmail_kept_set(to, from->account, buf_str(&from->folder), from->uidvalidity, from->uid, alloc_heap());
    }
}

// The open letter that Drafts lists under uid, as it is now, and its key: only that and its version are written over.
static void compose_open_letter(struct compose_job *j, struct tmail_app_event *e) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_draft_answer got = {};
    struct error err;
    const struct tmail_rec_draft_ask ask = {.account = buf_str(&j->account_id), .uid = j->kept.uid};
    buf_clear(&j->raw);
    if (tmail_line_ask(&j->line, &tmail_rec_draft_call, &arena.allocator, &ask, &got, &err) == status_ok && got.drafts.len == 1 &&
        tmail_letter_key(e->letter, got.drafts.items[0].key)) {
        const struct tmail_rec_open_draft *d = &got.drafts.items[0];
        buf_put(&j->raw, d->raw);
        e->letter_version = d->version;
    }
    alloc_arena_finish(&arena);
}

static void compose_draft_run(void *arg) {
    struct compose_job *j = arg;
    struct allocator *a = alloc_heap();
    struct tmail_app_event *e = ALLOC_ZEROED(a, struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_drafted);
    e->job = j->job;
    buf_put(&e->account, buf_str(&j->account_id));
    const bool open = j->kind == tmail_pending_edit_draft && j->kept.has && j->kept.uid >= TMAIL_LETTER_FIRST;
    if (open) {
        compose_open_letter(j, e);
    }
    str raw = buf_str(&j->raw);
    struct tmail_parsed parsed;
    if (tmail_parse(raw, &parsed, a)) {
        e->has_draft = true;
        switch (j->kind) {
        case tmail_pending_reply:
        case tmail_pending_reply_all:
            tmail_reply(&parsed, j->account, j->kind == tmail_pending_reply_all, &e->draft, a);
            e->compose_kind = tmail_compose_reply;
            if (!j->archived) {
                compose_kept_copy(&e->replying, &j->kept);
            }
            break;
        case tmail_pending_forward:
            tmail_forward(&parsed, raw, j->account, &e->draft, a);
            e->compose_kind = tmail_compose_forward;
            break;
        case tmail_pending_edit_draft:
            tmail_from_saved(&parsed, raw, &e->draft, a);
            e->compose_kind = tmail_compose_draft;
            if (!open) {
                compose_kept_copy(&e->draft_of, &j->kept);
            }
            break;
        }
    }
    tmail_parsed_drop(&parsed);
    struct platform_queue *q = platform_queue_ref(j->q);
    compose_job_free(j);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

// Makes the message to write from message (i, folder, uid), its bytes raw, in the background.
void tmail_app_start_with(struct tmail_app *app, size_t i, str folder, uint32_t uid, str raw,
                          enum tmail_pending_kind kind) {
    // What its UID means now: saving the draft again deletes the one it was, which must be that one.
    uint32_t uidvalidity = 0;
    bool known = tmail_app_uidvalidity_read(app, i, folder, &uidvalidity);
    if (!known && kind == tmail_pending_edit_draft) {
        tmail_app_unreached(app, "Not opened in the composer");
        return;
    }
    struct allocator *a = alloc_heap();
    struct compose_job *j = ALLOC_ZEROED(a, struct compose_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    buf_init(&j->account_id, a);
    buf_put(&j->account_id, buf_str(&app->accounts.items[i].id));
    j->account = &app->accounts.items[i].account;
    j->kind = kind;
    j->line = app->store.line;
    buf_init(&j->raw, a);
    buf_put(&j->raw, raw);
    if (known) {
        tmail_kept_set(&j->kept, i, folder, uidvalidity, uid, a);
    }
    const struct tmail_app_reader *r = app->reader;
    j->archived = r != nullptr && r->has_archived && r->account == i && r->uid == uid &&
                  str_eq(buf_str(&r->folder), folder);
    if (!tmail_app_job_start(app, j->job, compose_draft_run, j)) {
        compose_job_free(j);
        tmail_app_error(app, STR("That message can't be read"));
    }
}

void tmail_app_start_from(struct tmail_app *app, size_t i, str folder, uint32_t uid, enum tmail_pending_kind kind) {
    if (kind == tmail_pending_edit_draft && uid >= TMAIL_LETTER_FIRST && tmail_store_at_service(&app->store)) {
        tmail_app_start_with(app, i, folder, uid, STR(""), kind); // asked for as it is now, not as the reader had it
        return;
    }
    struct buf raw;
    buf_init(&raw, app->a);
    enum tmail_body_at at = tmail_body_here;
    const struct tmail_app_reader *r = app->reader;
    if (r != nullptr && r->account == i && r->uid == uid && str_eq(buf_str(&r->folder), folder) && r->has_raw) {
        buf_put(&raw, buf_str(&r->raw));
    } else {
        struct tmail_err err;
        at = tmail_app_body(app, i, folder, uid, false, &raw, &err);
    }
    if (at == tmail_body_here) {
        tmail_app_start_with(app, i, folder, uid, buf_str(&raw), kind);
    } else if (at != tmail_body_coming && app->demo) {
        tmail_app_error(app, STR("That message isn't downloaded"));
    } else if (at != tmail_body_coming && str_eq(folder, STR(TMAIL_ASKED_FOLDER))) {
        tmail_app_error(app, STR("Its text isn't here any more"));
    } else if (at == tmail_body_coming || tmail_app_want_body(app, i, folder, uid)) {
        tmail_app_info(app, STR("Downloading the message…"));
        struct tmail_app_pending p = {.has = true, .kind = kind, .account = i, .uid = uid};
        buf_init(&p.folder, app->a);
        buf_put(&p.folder, folder);
        tmail_app_pending_drop(app);
        app->pending = p;
    }
    buf_drop(&raw);
}

void tmail_app_pending_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid, bool found, str raw,
                                  str why) {
    const struct tmail_app_pending *p = &app->pending;
    if (!p->has || p->account != i || p->uid != uid || !str_eq(buf_str(&p->folder), folder)) {
        return;
    }
    enum tmail_pending_kind kind = p->kind;
    tmail_app_pending_drop(app);
    if (found) {
        tmail_app_start_with(app, i, folder, uid, raw, kind);
    } else {
        tmail_app_errorf(app, "Not opened in the composer: %.*s", (int)why.len, why.ptr);
    }
}

void tmail_app_reply(struct tmail_app *app, enum tmail_pending_kind kind) {
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    if (targets.len == 1) {
        const struct tmail_key *k = &targets.items[0];
        tmail_app_start_from(app, k->account, buf_str(&k->folder), k->uid, kind);
    }
    tmail_keys_drop(&targets);
}

void tmail_app_on_drafted(struct tmail_app *app, struct tmail_app_event *e) {
    size_t i = 0;
    bool here = tmail_app_account_index(app, buf_str(&e->account), &i);
    if (e->has_draft && (app->composer != nullptr || app->confirm != nullptr)) {
        // A reply made ready late never takes the place of a message being written, or of the one
        // a question is about.
        tmail_app_info(app, STR("A message is open: finish it, then start the reply again"));
    } else if (e->has_draft && here) {
        tmail_app_compose(app, i, e->compose_kind, &e->draft);
        app->composer->replying = e->replying;
        app->composer->draft_of = e->draft_of;
        e->replying = (struct tmail_kept){0};
        e->draft_of = (struct tmail_kept){0};
        struct tmail_composer *c = app->composer;
        if (e->letter[0] != '\0') {
            tmail_app_writing_open(app, str_from(e->letter), e->letter_version);
        }
        if (c->draft_of.has && str_eq(buf_str(&c->draft_of.folder), STR(TMAIL_ASKED_FOLDER))) {
            tmail_app_not_done_of(app, i, c->draft_of.uid, c); // not a draft: something that wasn't done
        }
    } else {
        tmail_app_error(app, STR("That message can't be read"));
    }
}

// --- Keys -----------------------------------------------------------------------------------------

void tmail_app_on_composer_key(struct tmail_app *app, struct tui_key_event key) {
    struct tmail_composer *c = app->composer;
    if (c == nullptr) {
        return;
    }
    size_t n = app->accounts.len;
    switch (tmail_composer_on_key(c, key, &app->store)) {
    case tmail_composer_none:
        break;
    case tmail_composer_send:
        tmail_app_send_message(app, false, 0);
        break;
    case tmail_composer_save_draft:
        tmail_app_save_draft(app);
        break;
    case tmail_composer_close:
        if (tmail_composer_changed(c)) {
            struct tmail_confirm q = {.kind = tmail_confirm_close_composer};
            buf_init(&q.folder, app->a);
            tmail_app_ask(app, &q);
        } else {
            tmail_app_writing_leave(app);
            tmail_app_composer_close(app);
        }
        break;
    case tmail_composer_attach:
        tmail_app_prompt_close(app);
        app->prompt = tmail_app_prompt_new(app, tmail_prompt_attach, c->account, STR(""));
        break;
    case tmail_composer_previous_account:
        if (n > 1) {
            c->account = (c->account + n - 1) % n;
        }
        break;
    case tmail_composer_next_account:
        if (n > 1) {
            c->account = (c->account + 1) % n;
        }
        break;
    }
}

// --- Sending --------------------------------------------------------------------------------------

uint64_t tmail_app_send_print(const struct tmail_draft *draft, size_t account) {
    uint64_t i = account;
    return tmail_draft_print(draft) ^ ((i << 32U) | (i >> 32U));
}

// Asks about the composer's message before it's sent: every address it goes to and every file.
static void compose_ask_send(struct tmail_app *app, const struct tmail_draft *draft, const struct tmail_built *sent,
                             uint64_t print) {
    struct tmail_confirm q = {.kind = tmail_confirm_send, .print = print};
    buf_init(&q.folder, app->a);
    buf_init(&q.subject, app->a);
    buf_put(&q.subject, tmail_trim(buf_str(&draft->subject)));
    q.recipients = (struct tmail_bufs){.a = app->a};
    q.files = (struct tmail_bufs){.a = app->a};
    for (size_t k = 0; k < sent->rcpts.len; k++) {
        tmail_bufs_push(&q.recipients, buf_str(&sent->rcpts.items[k]), app->a);
    }
    struct buf name;
    buf_init(&name, app->a);
    for (size_t k = 0; k < draft->files.len; k++) {
        buf_clear(&name);
        tmail_draft_file_name(&draft->files.items[k], &name);
        tmail_bufs_push(&q.files, buf_str(&name), app->a);
    }
    buf_drop(&name);
    tmail_app_ask(app, &q);
}

// p, made from what the composer holds, put with what is asked of the servers: the composer waits for that alone
// (tmail_app_on_put).
static void compose_put(struct tmail_app *app, struct tmail_composer *c, struct tmail_app_putting *p) {
    if (c->replying.has) {
        compose_kept_copy(&p->replying, &c->replying);
    }
    if (c->draft_of.has) {
        compose_kept_copy(&p->draft_of, &c->draft_of);
    }
    if (c->again.has) {
        compose_kept_copy(&p->again, &c->again);
    }
    for (size_t k = 0; k < c->tried.len; k++) {
        tmail_tries_add(&p->tried, c->tried.items[k], alloc_heap());
    }
    bool draft = p->kind == tmail_app_put_draft;
    c->sending = tmail_app_put_start(app, p);
    if (!c->sending) {
        tmail_app_error(app, draft ? STR("Not saved: it couldn't be started") : STR("Not sent: it couldn't be started"));
    }
}

void tmail_app_send_message(struct tmail_app *app, bool has_confirmed, uint64_t confirmed) {
    struct tmail_composer *c = app->composer;
    if (c == nullptr) {
        return;
    }
    struct allocator *a = app->a;
    size_t i = c->account;
    const struct tmail_account *account = &app->accounts.items[i].account;
    struct tmail_draft draft;
    tmail_composer_draft(c, &draft);
    struct buf message_id;
    buf_init(&message_id, a);
    struct error e;
    struct tmail_built sent = {0};
    struct tmail_built copy = {0};
    bool has_sent = false;
    bool has_copy = false;
    int64_t date = platform_unix_ms() / 1000;
    enum status s = tmail_new_message_id(buf_str(&account->email), &message_id, &e);
    bool no_id = s != status_ok;
    if (s == status_ok) {
        s = tmail_build(&draft, account, buf_str(&message_id), date, false, &sent, a, &e);
        has_sent = s == status_ok;
    }
    if (s == status_ok) {
        s = tmail_build(&draft, account, buf_str(&message_id), date, true, &copy, a, &e);
        has_copy = s == status_ok;
    }
    if (no_id) {
        str why = error_text(&e);
        tmail_app_errorf(app, "Not sent: %.*s", (int)why.len, why.ptr);
    } else if (s != status_ok) {
        tmail_app_error(app, error_text(&e));
    } else if (sent.rcpts.len == 0) {
        tmail_app_error(app, STR("Who is it to? Write an address in To"));
    } else {
        uint64_t print = tmail_app_send_print(&draft, i);
        // What a yes was for may not be what's in the composer now (a paste, or another message in
        // its place): then ask about this one.
        bool changed = has_confirmed && confirmed != print;
        bool unasked = !has_confirmed || confirmed != print;
        bool no_subject = tmail_trim(buf_str(&draft.subject)).len == 0;
        if (unasked && (app->settings.confirm_send || app->ask_send || no_subject || changed)) {
            // Sent without a subject only after a yes, always.
            if (changed) {
                tmail_app_info(app, STR("The message changed: check it again"));
            }
            compose_ask_send(app, &draft, &sent, print);
        } else if (app->demo) {
            struct tmail_app_event *done = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
            tmail_app_event_init(done, tmail_app_sent);
            buf_put(&done->account, buf_str(&app->accounts.items[i].id));
            buf_put(&done->raw, buf_str(&copy.raw));
            done->to = (struct tmail_addrs){.a = alloc_heap()};
            for (size_t k = 0; k < sent.to.len; k++) {
                struct tmail_addr *x = DECL_PUSH(done->to, alloc_heap());
                buf_init(&x->name, alloc_heap());
                buf_init(&x->addr, alloc_heap());
                buf_put(&x->name, buf_str(&sent.to.items[k].name));
                buf_put(&x->addr, buf_str(&sent.to.items[k].addr));
            }
            if (c->replying.has) {
                compose_kept_copy(&done->replying, &c->replying);
            }
            if (c->draft_of.has) {
                compose_kept_copy(&done->draft_of, &c->draft_of);
            }
            c->sending = true;
            done->ok = true;
            tmail_app_post(app->events, done);
        } else {
            struct tmail_app_putting *p = tmail_app_putting_new(app, tmail_app_put_send, i);
            buf_put(&p->from, buf_str(&sent.from));
            for (size_t k = 0; k < sent.rcpts.len; k++) {
                tmail_bufs_push(&p->rcpts, buf_str(&sent.rcpts.items[k]), alloc_heap());
            }
            buf_put(&p->raw, buf_str(&copy.raw));
            if (tmail_account_save_sent(account)) {
                tmail_app_putting_in(p, app, i, tmail_folder_sent);
            }
            buf_put(&p->message_id, buf_str(&message_id));
            for (size_t k = 0; k < sent.to.len; k++) {
                struct tmail_addr *x = DECL_PUSH(p->to, alloc_heap());
                buf_init(&x->name, alloc_heap());
                buf_init(&x->addr, alloc_heap());
                buf_put(&x->name, buf_str(&sent.to.items[k].name));
                buf_put(&x->addr, buf_str(&sent.to.items[k].addr));
            }
            compose_put(app, c, p);
        }
    }
    if (has_sent) {
        tmail_built_drop(&sent);
    }
    if (has_copy) {
        tmail_built_drop(&copy);
    }
    buf_drop(&message_id);
    tmail_draft_drop(&draft);
}

void tmail_app_on_sent(struct tmail_app *app, struct tmail_app_event *e) {
    size_t i = 0;
    if (!tmail_app_account_index(app, buf_str(&e->account), &i)) {
        return;
    }
    tmail_app_composer_close(app);
    struct buf said;
    buf_init(&said, app->a);
    buf_put(&said, STR("Sent to "));
    tmail_plural(e->to.len, STR("recipient"), &said);
    tmail_app_info(app, buf_str(&said));
    struct tmail_err err;
    tmail_app_stored(STR("remember"),
                     tmail_store_remember(&app->store, e->to.items, e->to.len, true, platform_unix_ms() / 1000, &err),
                     &err);
    tmail_app_keep_sent_copy(app, i, buf_str(&e->raw));
    if (compose_resolve(app, &e->replying)) {
        struct tmail_key key = {.account = e->replying.account, .uid = e->replying.uid};
        buf_init(&key.folder, app->a);
        buf_put(&key.folder, buf_str(&e->replying.folder));
        (void)tmail_app_set_flag(app, &key, 1, tmail_flag_answered, true);
        buf_drop(&key.folder);
    }
    compose_replace_draft(app, &e->draft_of, buf_str(&said));
    buf_drop(&said);
}

// --- Drafts ---------------------------------------------------------------------------------------

void tmail_app_save_draft(struct tmail_app *app) {
    struct tmail_composer *c = app->composer;
    if (c == nullptr) {
        return;
    }
    struct allocator *a = app->a;
    size_t i = c->account;
    struct tmail_app_account *acc = &app->accounts.items[i];
    struct tmail_draft draft;
    tmail_composer_draft(c, &draft);
    struct buf message_id;
    buf_init(&message_id, a);
    struct error e;
    struct tmail_built built = {0};
    bool has_built = false;
    enum status s = tmail_new_message_id(buf_str(&acc->account.email), &message_id, &e);
    if (s == status_ok) {
        s = tmail_build(&draft, &acc->account, buf_str(&message_id), platform_unix_ms() / 1000, true, &built, a, &e);
        has_built = s == status_ok;
    }
    const struct tmail_folder *drafts = tmail_app_folder_for(acc, tmail_folder_drafts);
    struct buf folder;
    buf_init(&folder, a);
    // Which folder it is not known: the PC that fetches asks the server.
    buf_put(&folder, drafts != nullptr                            ? buf_str(&drafts->name)
                     : app->demo || tmail_app_folders_known(acc) ? STR("Drafts")
                                                                  : STR(""));
    str name = buf_str(&folder);
    struct tmail_flags flags = {.seen = true, .draft = true};
    if (s != status_ok) {
        str why = error_text(&e);
        tmail_app_errorf(app, "Not saved: %.*s", (int)why.len, why.ptr);
    } else if (app->demo) {
        uint32_t uid = 0;
        struct tmail_err err;
        enum status added =
            tmail_store_add_local(&app->store, buf_str(&acc->id), name, buf_str(&built.raw), &flags, &uid, &err);
        tmail_app_stored(STR("add_local"), added, &err);
        if (added == status_ok) {
            struct tmail_bufs folders = {.a = a};
            struct tmail_u32s uids = {.a = a};
            struct tmail_bufs raws = {.a = a};
            tmail_bufs_push(&folders, name, a);
            *DECL_PUSH(uids, a) = uid;
            tmail_bufs_push(&raws, buf_str(&built.raw), a);
            tmail_app_make_previews(app, i, &folders, &uids, &raws);
            tmail_bufs_drop(&folders);
            tmail_u32s_drop(&uids);
            tmail_bufs_drop(&raws);
        }
        tmail_app_refresh_counts(app, i, name);
        if (tmail_app_shows(app, i, name)) {
            tmail_app_reload(app);
        }
        struct tmail_kept draft_of = c->draft_of;
        c->draft_of = (struct tmail_kept){0};
        tmail_app_composer_close(app);
        compose_replace_draft(app, &draft_of, STR("Saved in Drafts"));
        tmail_kept_drop(&draft_of);
    } else {
        struct tmail_app_putting *p = tmail_app_putting_new(app, tmail_app_put_draft, i);
        buf_put(&p->raw, buf_str(&built.raw));
        tmail_app_putting_in(p, app, i, tmail_folder_drafts);
        buf_put(&p->message_id, buf_str(&message_id));
        compose_put(app, c, p);
    }
    buf_drop(&folder);
    if (has_built) {
        tmail_built_drop(&built);
    }
    buf_drop(&message_id);
    tmail_draft_drop(&draft);
}

// --- Attaching ------------------------------------------------------------------------------------

// A path as typed or dropped: quotes taken off, "\ " as a space, ~/ as the home folder (app.rs's
// unquote).
static void compose_unquote(str typed, struct buf *out) {
    str path = tmail_trim(typed);
    bool quoted = path.len >= 2 && ((path.ptr[0] == '\'' && path.ptr[path.len - 1] == '\'') ||
                                    (path.ptr[0] == '"' && path.ptr[path.len - 1] == '"'));
    struct buf plain;
    buf_init(&plain, out->a);
    if (quoted) {
        buf_put(&plain, str_slice(path, 1, path.len - 2));
    } else {
        for (size_t k = 0; k < path.len; k++) {
            if (path.ptr[k] == '\\' && k + 1 < path.len && path.ptr[k + 1] == ' ') {
                continue;
            }
            buf_put_byte(&plain, path.ptr[k]);
        }
    }
    str p = buf_str(&plain);
    struct buf home;
    buf_init(&home, out->a);
    if (str_starts_with(p, STR("~/")) && platform_home(&home)) {
        platform_path_join(out, buf_str(&home), str_slice(p, 2, p.len - 2));
    } else {
        buf_put(out, p);
    }
    buf_drop(&home);
    buf_drop(&plain);
}

void tmail_app_composer_paste(struct tmail_app *app, str pasted) {
    struct tmail_composer *c = app->composer;
    if (c == nullptr) {
        return;
    }
    struct buf path;
    buf_init(&path, app->a);
    compose_unquote(pasted, &path);
    str p = buf_str(&path);
    bool file = str_find(p, STR("\n")) >= p.len && platform_path_is_absolute(p) && !tmail_maybe_remote(p) &&
                platform_is_file(p);
    if (file && c->field != tmail_field_body) {
        tmail_app_attach(app, p);
    } else {
        // An address is offered for what he types, not for one pasted whole: Tab must not put another there.
        tmail_composer_paste(c, pasted, app->types ? &app->store : nullptr);
    }
    buf_drop(&path);
}

void tmail_app_attach(struct tmail_app *app, str typed) {
    struct allocator *a = app->a;
    struct buf path;
    buf_init(&path, a);
    compose_unquote(typed, &path);
    str p = buf_str(&path);
    if (p.len == 0) {
        buf_drop(&path);
        return;
    }
    if (!platform_path_is_absolute(p) || tmail_maybe_remote(p)) {
        tmail_app_error(app, STR("Give the file's full path (or drop it on the window)"));
        buf_drop(&path);
        return;
    }
    struct tmail_draft_file file;
    struct error e;
    if (tmail_draft_file_snapshot(p, &file, a, &e) != status_ok) {
        tmail_app_error(app, error_text(&e));
        buf_drop(&path);
        return;
    }
    if (app->composer != nullptr) {
        *DECL_PUSH(app->composer->files, a) = file;
    } else {
        tmail_draft_file_drop(&file);
    }
    // A path through a link says where the file really is.
    struct buf real;
    buf_init(&real, a);
    struct error ce;
    if (platform_canonicalize(p, &real, &ce) == status_ok && !str_eq(buf_str(&real), p)) {
        struct buf shown;
        struct buf real_shown;
        buf_init(&shown, a);
        buf_init(&real_shown, a);
        tmail_clean(p, &shown);
        tmail_clean(buf_str(&real), &real_shown);
        tmail_app_infof(app, "Attached %.*s, which is %.*s", (int)shown.len, shown.ptr, (int)real_shown.len,
                        real_shown.ptr);
        buf_drop(&shown);
        buf_drop(&real_shown);
    }
    buf_drop(&real);
    buf_drop(&path);
}
