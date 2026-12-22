// What he asked of the mail servers, on any PC, made on them in the order it was asked (fetch.h, tuimail.asked and
// tuimail.pending-delete). A refusal is kept with its reason until a window has shown it; what a lost connection cut
// off is made again once it is back, three times at most.
//
// But a message sent. It is "begun" in the database before the server is given it. One found begun may have gone: it is
// looked for in the folder its copy goes to, and when it isn't there he is told that it may have been sent, its text
// kept. It is never sent again by itself.
#include "fetch_in.h"

#include "tuimail/calls.h"

// How often a connection may be lost over one of them before it is given up.
#define ASKED_TRIES 3U
// Deletes the server left marked only (another program's wait there too) are made again this much later.
#define ASKED_DELETE_AGAIN_MS ((uint64_t)60 * 60 * 1000)
// And one whose message was still listed as it was looked at: its window takes it off in a moment, or never meant it.
#define ASKED_NOT_YET_MS ((uint64_t)60 * 1000)

#define ASKED_UNSURE                                                                                                   \
    STR("It may have been sent: the connection was lost as the server took it. Look in Sent before sending it again; " \
        "its text is kept")

static bool asked_is(const struct tmail_rec_asked *r, const char *kind) { return str_eq(r->kind, str_from(kind)); }

// ---- what is said of one

STATUS static enum status asked_set(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, str state,
                                    str why) {
    const struct tmail_rec_set_asked_ask ask = {
        .account = buf_str(&a->id), .id = r->id, .state = state, .why = why, .at = tmail_fetch_now()};
    return tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask, &(struct tmail_rec_set_asked_answer){});
}

// Says a server is about to be given r. *gone: he took it back, it is made, or another PC has begun to send it, so none
// is.
STATUS static enum status asked_begin(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, bool *gone) {
    const struct tmail_rec_set_asked_ask ask = {
        .account = buf_str(&a->id), .id = r->id, .state = STR("begun"), .at = tmail_fetch_now()};
    struct tmail_rec_set_asked_answer got = {};
    enum status st = tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask, &got);
    *gone = st == status_ok && got.gone;
    return st;
}

static enum tmail_fetch_end asked_failed(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, str why) {
    // What was shown of it isn't so: the folder is compared whole.
    struct tmail_fetch_folder *f = tmail_fetch_folder(a, r->folder);
    if (f != nullptr) {
        f->full_at = 0;
        f->unread = UINT32_MAX; // and its counts
    }
    return asked_set(a, r, STR("failed"), why) == status_ok ? tmail_fetch_more : tmail_fetch_home;
}

static enum tmail_fetch_end asked_refused(struct tmail_fetch_account *a, const struct tmail_rec_asked *r,
                                          const struct tmail_err *err) {
    struct buf why;
    buf_init(&why, alloc_heap());
    tmail_one_line(tmail_err_text(err), 300, &why);
    enum tmail_fetch_end end = asked_failed(a, r, buf_str(&why));
    buf_drop(&why);
    return end;
}

// It is made. What the server did isn't undone by a database that can't be told, so that is tried a few times.
static enum tmail_fetch_end asked_done(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, bool copied) {
    const struct tmail_rec_set_asked_ask ask = {
        .account = buf_str(&a->id), .id = r->id, .copied = copied, .at = tmail_fetch_now()};
    for (unsigned tries = 0; tries < ASKED_TRIES; tries++) {
        if (tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask, &(struct tmail_rec_set_asked_answer){}) ==
            status_ok) {
            return tmail_fetch_more;
        }
        if (!retry_pause(a->stop, 500)) {
            break;
        }
    }
    return tmail_fetch_home;
}

static void asked_look(struct tmail_fetch_account *a, str folder) {
    struct tmail_fetch_folder *f = tmail_fetch_folder(a, folder);
    if (f != nullptr) {
        f->quick_at = 0;
        f->unread = UINT32_MAX; // the window counted what he did itself: the counts are put again, whatever they are
    } else {
        a->folders_at = 0; // it was made for this
    }
}

static void asked_later(struct tmail_fetch_account *a, uint64_t ms) {
    uint64_t at = platform_timer_ms() + ms;
    a->asked_at = at < a->asked_at ? at : a->asked_at;
}

// ---- on the IMAP server

STATUS static enum status asked_handle(struct tmail_fetch_account *a, const struct tmail_request *q,
                                       struct tmail_err *err) {
    tmail_made_drop(&a->got);
    return tmail_imap_handle(&a->im, q, &a->got, err);
}

// Whether folder has a message with r's Message-ID, but the draft it stands for.
static enum tmail_fetch_end asked_there(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, str folder,
                                        bool *there) {
    *there = false;
    struct tmail_imap_selected selected;
    struct tmail_err err;
    if (tmail_imap_select(&a->im, folder, &selected, &err) != status_ok) {
        return tmail_fetch_failed(&err); // there is no such folder, or it can't be looked in
    }
    tmail_imap_selected_drop(&selected);
    struct tmail_u32s uids = {0};
    const struct tmail_imap_moved one = {.id = r->message_id};
    uint32_t floor = str_eq(folder, r->draft_folder) ? r->draft_uid + 1 : 1;
    enum status s = tmail_imap_find_moved(&a->im, &one, 1, floor, &uids, &err);
    *there = s == status_ok && uids.len > 0;
    tmail_u32s_drop(&uids);
    return s == status_ok ? tmail_fetch_more : tmail_fetch_failed(&err);
}

static void asked_request(const struct tmail_rec_asked *r, struct tmail_request *q) {
    enum tmail_request_kind kind = tmail_request_flag;
    kind = asked_is(r, "tag") ? tmail_request_tag : kind;
    kind = asked_is(r, "move") ? tmail_request_move : kind;
    kind = asked_is(r, "move back") ? tmail_request_move_back : kind;
    kind = asked_is(r, "append") ? tmail_request_append : kind;
    tmail_request_init(q, kind, alloc_heap());
    q->flag = asked_is(r, "seen") ? tmail_flag_seen : asked_is(r, "flagged") ? tmail_flag_flagged : tmail_flag_answered;
    q->on = r->on;
    q->uidvalidity = r->uidvalidity;
    q->floor = r->floor;
    q->flags.seen = true;
    q->flags.draft = r->draft;
    buf_put(&q->folder, r->folder);
    buf_put(&q->to, r->to);
    buf_put(&q->tag, r->tag);
    for (size_t i = 0; i < r->uids.len; i++) {
        *DECL_PUSH(q->uids, alloc_heap()) = r->uids.items[i];
    }
    for (size_t i = 0; i < r->moved.len; i++) {
        struct tmail_moved_id *m = DECL_PUSH(q->moved, alloc_heap());
        buf_init(&m->id, alloc_heap());
        buf_put(&m->id, r->moved.items[i].message_id);
        m->size = r->moved.items[i].size;
    }
}

// What follows here from r made on the server: messages moved have left their folder, and an undo of it finds them.
static enum tmail_fetch_end asked_made(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    str account = buf_str(&a->id);
    struct tmail_err err;
    enum status st = status_ok;
    size_t left = 0;
    if (asked_is(r, "move")) {
        st = tmail_store_set_moved(&a->store, account, r->folder, r->uidvalidity, r->uids.items, r->uids.len, r->to,
                                   a->got.to_uidvalidity, a->got.floor, &err);
        st = st == status_ok ? tmail_fetch_gone(a, r->folder, r->uids.items, r->uids.len) : st;
        asked_look(a, r->to);
    } else if (asked_is(r, "move back")) {
        st = tmail_fetch_gone(a, r->folder, a->got.uids.items, a->got.uids.len);
        left = a->tried_id == r->id ? 0 : r->moved.len - a->got.uids.len; // moved the time before, when it was cut off
        asked_look(a, r->to);
    }
    asked_look(a, r->folder);
    if (st != status_ok) {
        return tmail_fetch_home;
    }
    if (left == 0) {
        return asked_done(a, r, false);
    }
    struct buf why;
    buf_init(&why, alloc_heap());
    buf_format(&why, "%zu of them weren't in the folder they had been moved to any more, so stay where they are", left);
    enum tmail_fetch_end end = asked_failed(a, r, buf_str(&why));
    buf_drop(&why);
    return end;
}

STATUS static enum status asked_raw(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, struct buf *raw,
                                    bool *found) {
    struct tmail_err err;
    return tmail_store_body(&a->store, buf_str(&a->id), STR(TMAIL_ASKED_FOLDER), r->id, raw, found, &err);
}

// The folder r's message is put in: the one it names or, as the window didn't know it, the server's own for drafts or
// for what was sent (tmail_imap_handle's too, which makes one the server hasn't).
static enum tmail_fetch_end asked_folder(struct tmail_fetch_account *a, const struct tmail_rec_asked *r,
                                         struct buf *out) {
    buf_put(out, r->folder);
    if (out->len > 0) {
        return tmail_fetch_more;
    }
    struct tmail_folders all = {0};
    struct tmail_err err;
    if (tmail_imap_folders(&a->im, &a->account, &all, &err) != status_ok) {
        return tmail_fetch_failed(&err);
    }
    const enum tmail_folder_role role = r->draft ? tmail_folder_drafts : tmail_folder_sent;
    for (size_t i = 0; i < all.len && out->len == 0; i++) {
        if (all.items[i].role == role) {
            buf_put(out, buf_str(&all.items[i].name));
        }
    }
    tmail_folders_drop(&all);
    return tmail_fetch_more;
}

static enum tmail_fetch_end asked_change(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    struct tmail_request q;
    asked_request(r, &q);
    enum tmail_fetch_end end = tmail_fetch_more;
    bool there = false, found = true, gone = false;
    if (asked_is(r, "append")) {
        // Put once: one that may have been is looked for first.
        struct buf in;
        buf_init(&in, alloc_heap());
        end = asked_folder(a, r, &in);
        if (end == tmail_fetch_more && in.len > 0) {
            buf_clear(&q.folder);
            buf_put(&q.folder, buf_str(&in)); // the same it is looked for in, should it be cut off
            end = str_eq(r->state, STR("begun")) ? asked_there(a, r, buf_str(&in), &there) : end;
        }
        buf_drop(&in);
        if (end == tmail_fetch_more && !there &&
            (asked_raw(a, r, &q.raw, &found) != status_ok ||
             (found && asked_begin(a, r, &gone) != status_ok))) {
            end = tmail_fetch_home;
        }
    }
    struct tmail_err err;
    if (end != tmail_fetch_more || gone) {
        // As it was.
    } else if (!found) {
        end = asked_failed(a, r, STR("its text isn't here"));
    } else if (there || asked_handle(a, &q, &err) == status_ok) {
        end = asked_made(a, r);
    } else {
        end = tmail_fetch_failed(&err);
        end = end == tmail_fetch_more ? asked_refused(a, r, &err) : end;
    }
    tmail_request_drop(&q);
    return end;
}

// ---- sending

// raw without its Bcc header: what is sent of the copy he keeps.
static void asked_without_bcc(str raw, struct buf *out) {
    bool header = true, bcc = false;
    for (size_t at = 0; at < raw.len;) {
        str rest = str_slice(raw, at, raw.len - at);
        size_t end = str_find(rest, STR("\n"));
        str line = str_slice(rest, 0, end < rest.len ? end + 1 : rest.len);
        at += line.len;
        header = header && line.ptr[0] != '\n' && !(line.ptr[0] == '\r' && line.len <= 2);
        bool folded = line.ptr[0] == ' ' || line.ptr[0] == '\t';
        bcc = header && ((folded && bcc) || (!folded && tmail_begins_like(line, STR("bcc:"))));
        if (!header) {
            buf_put(out, line);
            buf_put(out, str_slice(raw, at, raw.len - at));
            return;
        }
        if (!bcc) {
            buf_put(out, line);
        }
    }
}

// A message that may have been sent, never known: found in Sent, it was; else, once it has had its time, he is told.
static enum tmail_fetch_end asked_unsure(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    str sent = r->to;
    for (size_t i = 0; sent.len == 0 && i < a->folders.len; i++) {
        sent = a->folders.items[i].role == tmail_folder_sent ? buf_str(&a->folders.items[i].name) : sent;
    }
    bool there = false;
    enum tmail_fetch_end end = sent.len > 0 ? asked_there(a, r, sent, &there) : tmail_fetch_more;
    if (end != tmail_fetch_more) {
        return end;
    }
    if (there) {
        asked_look(a, sent);
        return asked_done(a, r, true);
    }
    if (tmail_fetch_now() - r->begun < tmail_fetch_paces_of(a)->look_s) {
        asked_later(a, tmail_fetch_paces_of(a)->again_ms); // the server may still be putting it there
        return tmail_fetch_idle;
    }
    return asked_failed(a, r, ASKED_UNSURE);
}

// A sending server that couldn't be reached, or let go before it was given anything: the message waits, listed with why,
// and is tried until it goes or he takes it back.
static enum tmail_fetch_end asked_unsent(struct tmail_fetch_account *a, const struct tmail_rec_asked *r,
                                         const struct tmail_err *err) {
    enum tmail_class_kind k = err->class.kind;
    bool passing = k == tmail_class_timeout || k == tmail_class_io || k == tmail_class_connection_lost;
    if (!passing) {
        return asked_refused(a, r, err);
    }
    // Not before then, though what is said of it here is news of what is asked.
    uint64_t wait = 6 * tmail_fetch_paces_of(a)->again_ms;
    a->send_at = platform_timer_ms() + wait;
    asked_later(a, wait);
    if (str_eq(r->state, STR("waiting")) && r->why.len > 0) {
        return tmail_fetch_idle;
    }
    struct buf why;
    buf_init(&why, alloc_heap());
    tmail_one_line(tmail_err_text(err), 300, &why);
    enum status st = asked_set(a, r, STR("waiting"), buf_str(&why));
    buf_drop(&why);
    return st == status_ok ? tmail_fetch_idle : tmail_fetch_home;
}

static enum tmail_fetch_end asked_send(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    if (str_eq(r->state, STR("begun"))) {
        return asked_unsure(a, r);
    }
    uint64_t now = platform_timer_ms();
    if (now < a->send_at) {
        asked_later(a, a->send_at - now);
        return tmail_fetch_idle;
    }
    struct buf raw, out;
    buf_init(&raw, alloc_heap());
    buf_init(&out, alloc_heap());
    struct tmail_smtp s;
    struct tmail_err err;
    bool found = false, gone = false;
    enum tmail_fetch_end end = tmail_fetch_more;
    if (asked_raw(a, r, &raw, &found) != status_ok) {
        end = tmail_fetch_home;
    } else if (!found) {
        end = asked_failed(a, r, STR("its text isn't here"));
    } else if (tmail_smtp_login_with(a->creds, &a->smtp, &s, &err) != status_ok) {
        end = tmail_fetch_ended(a) ? tmail_fetch_home : asked_unsent(a, r, &err);
    } else {
        asked_without_bcc(buf_str(&raw), &out);
        struct tmail_rec_asked begun = *r;
        begun.state = STR("begun");
        begun.begun = tmail_fetch_now();
        if (!tmail_fetch_may(a) || asked_begin(a, r, &gone) != status_ok) {
            end = tmail_fetch_home;
        } else if (gone) {
            struct tmail_err ignored;
            (void)tmail_smtp_quit(&s, &ignored);
        } else if (tmail_smtp_send_mail(&s, r->from, r->recipients.items, r->recipients.len, buf_str(&out), &err) ==
                   status_ok) {
            end = asked_done(a, r, false);
            struct tmail_err ignored;
            (void)tmail_smtp_quit(&s, &ignored);
        } else if (s.given) {
            tmail_fetch_log(a, STR("sending"), err.class);
            end = asked_unsure(a, &begun);
        } else {
            tmail_fetch_log(a, STR("sending"), err.class);
            end = asked_unsent(a, &begun, &err);
        }
        tmail_smtp_drop(&s);
    }
    buf_drop(&out);
    buf_drop(&raw);
    return end;
}

// ---- each in its turn

static enum tmail_fetch_end asked_check(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    if (r->folder.len > 0) {
        asked_look(a, r->folder);
        return asked_done(a, r, false);
    }
    enum tmail_fetch_end end = asked_done(a, r, false);
    for (size_t i = 0; i < a->folders.len; i++) {
        a->folders.items[i].quick_at = 0;
    }
    a->folders_at = 0;
    tmail_fetch_accounts_again(a);
    return end;
}

static enum tmail_fetch_end asked_bodies(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    struct buf why;
    buf_init(&why, alloc_heap());
    enum tmail_fetch_end end = tmail_fetch_more;
    for (size_t i = 0; end == tmail_fetch_more && why.len == 0 && i < r->uids.len; i++) {
        end = tmail_fetch_body(a, r->folder, r->uidvalidity, r->uids.items[i], &why);
    }
    if (end == tmail_fetch_more) {
        end = why.len > 0 ? asked_failed(a, r, buf_str(&why)) : asked_done(a, r, false);
    }
    buf_drop(&why);
    return end;
}

static enum tmail_fetch_end asked_one(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    if (asked_is(r, "check")) {
        return asked_check(a, r);
    }
    if (asked_is(r, "body")) {
        return asked_bodies(a, r);
    }
    if (asked_is(r, "send")) {
        return asked_send(a, r);
    }
    static const char *const changes[] = {"seen", "flagged", "answered", "tag", "move", "move back", "append"};
    for (size_t i = 0; i < sizeof changes / sizeof changes[0]; i++) {
        if (asked_is(r, changes[i])) {
            return asked_change(a, r);
        }
    }
    return asked_failed(a, r, STR("this ix doesn't know what that is"));
}

// The connection lost over the one numbered id (0: the deletes): whether it has been often enough to give it up.
static bool asked_given_up(struct tmail_fetch_account *a, uint32_t id) {
    a->tried = a->tried > 0 && a->tried_id == id ? a->tried + 1 : 1;
    a->tried_id = id;
    if (a->tried < ASKED_TRIES) {
        return false;
    }
    a->tried = 0;
    a->tried_id = 0;
    return true;
}

// The deletes for good of one folder, under one UIDVALIDITY: off the server, or why not kept for him to read.
static enum tmail_fetch_end asked_delete(struct tmail_fetch_account *a, const struct tmail_rec_pending_delete *d,
                                         struct lang_u32s uids) {
    str account = buf_str(&a->id);
    struct tmail_request q;
    struct tmail_err err;
    // One whose message is still listed wasn't meant, or not yet: the window that asked for it takes the message off
    // its list once it knows the delete is kept, and says "Not deleted" when it doesn't.
    struct tmail_u32s listed = {0};
    if (tmail_store_uids(&a->store, account, d->folder, uids.items[0], uids.items[uids.len - 1], &listed, alloc_heap(),
                         &err) != status_ok) {
        return tmail_fetch_home;
    }
    size_t meant = 0;
    for (size_t i = 0; i < uids.len; i++) {
        if (!tmail_u32s_has(&listed, uids.items[i])) {
            uids.items[meant++] = uids.items[i];
        }
    }
    tmail_u32s_drop(&listed);
    if (meant < uids.len) {
        a->deletes_at = platform_timer_ms() + ASKED_NOT_YET_MS;
        asked_later(a, ASKED_NOT_YET_MS);
    }
    uids.len = meant;
    if (meant == 0) {
        return tmail_fetch_more;
    }
    tmail_request_init(&q, tmail_request_delete, alloc_heap());
    buf_put(&q.folder, d->folder);
    q.uidvalidity = d->uidvalidity;
    for (size_t i = 0; i < uids.len; i++) {
        *DECL_PUSH(q.uids, alloc_heap()) = uids.items[i];
    }
    enum status s = asked_handle(a, &q, &err);
    tmail_request_drop(&q);
    bool refused = s != status_ok && tmail_imap_said(&err);
    if (s != status_ok && !refused) {
        if (tmail_fetch_ended(a) || !asked_given_up(a, 0)) {
            return tmail_fetch_lost;
        }
    }
    if (s == status_ok && !a->got.all) {
        a->deletes_at = platform_timer_ms() + ASKED_DELETE_AGAIN_MS;
        return tmail_fetch_more;
    }
    enum status st = status_ok;
    if (s != status_ok) {
        struct buf why;
        buf_init(&why, alloc_heap());
        tmail_one_line(tmail_err_text(&err), 300, &why);
        struct tmail_rec_asked failed = {.account = account,
                                         .at = tmail_fetch_now(),
                                         .pc = tmail_fetch_pc(a),
                                         .kind = STR("delete"),
                                         .folder = d->folder,
                                         .uidvalidity = d->uidvalidity,
                                         .uids = uids,
                                         .state = STR("failed"),
                                         .why = buf_str(&why)};
        st = tmail_fetch_ask(a, &tmail_rec_ask_call, alloc_heap(), &(struct tmail_rec_ask_ask){.asked = &failed},
                             &(struct tmail_rec_ask_answer){});
        buf_drop(&why);
        struct tmail_fetch_folder *f = tmail_fetch_folder(a, d->folder);
        if (f != nullptr) {
            f->full_at = 0; // they are there still
        }
    } else {
        st = tmail_fetch_gone(a, d->folder, uids.items, uids.len);
        asked_look(a, d->folder);
    }
    st = st == status_ok ? tmail_store_done_deletes(&a->store, account, d->folder, uids.items, uids.len, &err) : st;
    return st != status_ok ? tmail_fetch_home : s == status_ok || refused ? tmail_fetch_more : tmail_fetch_lost;
}

static enum tmail_fetch_end asked_deletes(struct tmail_fetch_account *a, struct allocator *arena,
                                          const struct tmail_rec_pending_delete_list *deletes) {
    enum tmail_fetch_end end = tmail_fetch_more;
    for (size_t i = 0; end == tmail_fetch_more && i < deletes->len && a->deletes_at <= platform_timer_ms();) {
        const struct tmail_rec_pending_delete *d = &deletes->items[i];
        struct lang_u32s uids = {.items = ALLOC(arena, uint32_t, 200)};
        while (i < deletes->len && uids.len < 200 && str_eq(deletes->items[i].folder, d->folder) &&
               deletes->items[i].uidvalidity == d->uidvalidity) {
            uids.items[uids.len++] = deletes->items[i++].uid;
        }
        end = tmail_fetch_may(a) ? asked_delete(a, d, uids) : tmail_fetch_home;
    }
    return end;
}

enum tmail_fetch_end tmail_fetch_asked(struct tmail_fetch_account *a) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_asks_answer got = {};
    const struct tmail_rec_asks_ask ask = {.account = buf_str(&a->id), .to_make = true};
    enum tmail_fetch_end end = tmail_fetch_ask(a, &tmail_rec_asks_call, &arena.allocator, &ask, &got) == status_ok
                                   ? tmail_fetch_more
                                   : tmail_fetch_home;
    bool did = false;
    for (size_t i = 0; end == tmail_fetch_more && i < got.asked.len; i++) {
        const struct tmail_rec_asked *r = &got.asked.items[i];
        if (tmail_fetch_is_aside(r)) {
            continue;
        }
        end = tmail_fetch_may(a) ? asked_one(a, r) : tmail_fetch_home;
        if (end == tmail_fetch_lost && !tmail_fetch_ended(a) && asked_given_up(a, r->id)) {
            str why = asked_is(r, "send") ? ASKED_UNSURE : STR("The connection was lost over it three times: given up");
            (void)asked_failed(a, r, why);
        }
        a->tried = end == tmail_fetch_more && a->tried_id == r->id ? 0 : a->tried;
        did = did || end == tmail_fetch_more;
        end = end == tmail_fetch_idle ? tmail_fetch_more : end; // left waiting; the next needn't
    }
    uint64_t now = platform_timer_ms();
    if (got.deletes.len > 0 && a->deletes_at > now) {
        asked_later(a, a->deletes_at - now);
    } else if (end == tmail_fetch_more && got.deletes.len > 0) {
        end = asked_deletes(a, &arena.allocator, &got.deletes);
        did = true;
    }
    if (end == tmail_fetch_more && got.more && did) {
        a->asked_at = 0;
    }
    alloc_arena_finish(&arena);
    return end == tmail_fetch_more && !did ? tmail_fetch_idle : end;
}
