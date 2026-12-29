// tuimail's mail, asked: over its line, from any PC, by its named calls (gen/tuimail/calls.proto), of its database where
// ix's backend keeps it (src/backend.c). An answer's rows are made what the app shows here, cleaned, a page at a time.
#include "store.h"
#include "split.h"

#include <stdlib.h>
#include <string.h>

#include "decl.h"
#include "keys.h"
#include "platform/core.h"
#include "platform/thread.h"

#include "tuimail/calls.h"
#include "tuimail/calls.inc"
#include "tuimail/types.inc"

// ---- lists --------------------------------------------------------------------------------------

str tmail_folder_role_name(enum tmail_folder_role role) {
    switch (role) {
    case tmail_folder_inbox:
        return STR("inbox");
    case tmail_folder_drafts:
        return STR("drafts");
    case tmail_folder_sent:
        return STR("sent");
    case tmail_folder_archive:
        return STR("archive");
    case tmail_folder_all:
        return STR("all");
    case tmail_folder_flagged:
        return STR("flagged");
    case tmail_folder_junk:
        return STR("junk");
    case tmail_folder_trash:
        return STR("trash");
    case tmail_folder_none:
        return STR("");
    }
    return STR("");
}

enum tmail_folder_role tmail_folder_role_parse(str name) {
    for (enum tmail_folder_role r = tmail_folder_inbox; r < tmail_folder_none; r++) {
        if (str_eq(name, tmail_folder_role_name(r))) {
            return r;
        }
    }
    return tmail_folder_none;
}

void tmail_folder_init(struct tmail_folder *f, struct allocator *a) {
    *f = (struct tmail_folder){.role = tmail_folder_none, .selectable = true};
    buf_init(&f->name, a);
    buf_init(&f->shown, a);
    buf_init(&f->delimiter, a);
}

void tmail_folder_drop(struct tmail_folder *f) {
    buf_drop(&f->name);
    buf_drop(&f->shown);
    buf_drop(&f->delimiter);
}

void tmail_folders_drop(struct tmail_folders *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_folder_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_folders){0};
}

void tmail_flags_drop(struct tmail_flags *f) {
    tmail_bufs_drop(&f->tags);
}

void tmail_header_init(struct tmail_header *h, struct allocator *a) {
    *h = (struct tmail_header){0};
    tmail_summary_init(&h->summary, a);
}

void tmail_header_drop(struct tmail_header *h) {
    tmail_summary_drop(&h->summary);
    tmail_flags_drop(&h->flags);
}

static void store_message_init(struct tmail_message *m, struct allocator *a) {
    *m = (struct tmail_message){0};
    buf_init(&m->folder, a);
    tmail_summary_init(&m->summary, a);
    buf_init(&m->preview, a);
}

void tmail_message_drop(struct tmail_message *m) {
    buf_drop(&m->folder);
    tmail_summary_drop(&m->summary);
    tmail_flags_drop(&m->flags);
    buf_drop(&m->preview);
}

void tmail_messages_drop(struct tmail_messages *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_message_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_messages){0};
}

void tmail_u32s_drop(struct tmail_u32s *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_u32s){0};
}

void tmail_moves_drop(struct tmail_moves *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_moves){0};
}

void tmail_pending_deletes_drop(struct tmail_pending_deletes *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].folder);
        tmail_u32s_drop(&list->items[i].uids);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_pending_deletes){0};
}

void tmail_changed_init(struct tmail_changed *c, struct allocator *a) {
    *c = (struct tmail_changed){0};
    buf_init(&c->account, a);
    buf_init(&c->folder, a);
    buf_init(&c->message_id, a);
    buf_init(&c->moved_to, a);
}

void tmail_changed_drop(struct tmail_changed *c) {
    buf_drop(&c->account);
    buf_drop(&c->folder);
    buf_drop(&c->message_id);
    buf_drop(&c->moved_to);
}

void tmail_change_init(struct tmail_change *c, struct allocator *a) {
    *c = (struct tmail_change){.what = tmail_what_move};
    buf_init(&c->who, a);
    buf_init(&c->tag, a);
}

void tmail_change_drop(struct tmail_change *c) {
    buf_drop(&c->who);
    buf_drop(&c->tag);
    for (size_t i = 0; i < c->messages.len; i++) {
        tmail_changed_drop(&c->messages.items[i]);
    }
    if (c->messages.a != nullptr) {
        ALLOC_DROP(c->messages.a, c->messages.items, c->messages.cap);
    }
    c->messages = (struct tmail_changed_list){0};
}

void tmail_changes_drop(struct tmail_changes *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_change_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_changes){0};
}

// ---- the line -----------------------------------------------------------------------------------

STATUS static enum status store_no_line(void *ctx, str ask, struct retry_stop *stop, struct buf *answer,
                                        struct error *err) {
    (void)ctx, (void)ask, (void)stop, (void)answer;
    error_set(err, "this ix has no line to tuimail's database");
    return status_failed;
}

static struct {
    struct platform_mutex lock;
    struct lang_line line;
} store_line = {.lock = PLATFORM_MUTEX_INIT, .line = {.carrier = {.carry = store_no_line}}};

void tmail_line_set(struct lang_line line) {
    platform_mutex_lock(&store_line.lock);
    bool none = line.here == nullptr && line.carrier.carry == nullptr;
    store_line.line = none ? (struct lang_line){.carrier = {.carry = store_no_line}} : line;
    platform_mutex_unlock(&store_line.lock);
}

struct lang_line tmail_line(void) {
    platform_mutex_lock(&store_line.lock);
    struct lang_line line = store_line.line;
    platform_mutex_unlock(&store_line.lock);
    return line;
}

static struct {
    struct platform_mutex lock;
    bool (*on)(void); // nullptr: never
    struct lang_line line;
} store_window = {.lock = PLATFORM_MUTEX_INIT};

void tmail_window_service_set(struct lang_line service, bool (*on)(void)) {
    const struct lang_line line = tmail_split_line(service, tmail_line(), false);
    platform_mutex_lock(&store_window.lock);
    store_window.on = on;
    store_window.line = line;
    platform_mutex_unlock(&store_window.lock);
}

static struct lang_line store_window_line(void) {
    platform_mutex_lock(&store_window.lock);
    bool (*on)(void) = store_window.on;
    const struct lang_line line = store_window.line;
    platform_mutex_unlock(&store_window.lock);
    return on != nullptr && on() ? line : tmail_line();
}

bool tmail_store_at_service(const struct tmail_store *s) { return tmail_split_is(&s->line); }

// How often a change that another got to first is asked again before it fails.
#define STORE_TRIES 50U
// What one ask carries at most: well inside one change.
#define STORE_ASK_ITEMS ((size_t)200)
#define STORE_ASK_BYTES ((size_t)256 << 10U)
// The rows one page of a list asks for, and at the service, where each page is a request to another machine.
#define STORE_PAGE 200U
#define STORE_PAGE_AT_SERVICE 500U

enum status tmail_line_ask_until(const struct lang_line *line, struct retry_stop *stop, const struct lang_call *call,
                                 struct allocator *a, const void *in, void *out, struct error *err) {
    const struct lang_asking how = {.stop = stop};
    enum status s = status_failed;
    bool stale = true;
    for (unsigned tries = 0; stale && tries < STORE_TRIES; tries++) {
        stale = false;
        s = lang_line_ask(line, call, a, in, out, &how, &stale, err);
    }
    return s;
}

enum status tmail_line_ask(const struct lang_line *line, const struct lang_call *call, struct allocator *a,
                           const void *in, void *out, struct error *err) {
    return tmail_line_ask_until(line, nullptr, call, a, in, out, err);
}

// One ask of the store's, whose answer is the arena's; its failure as the app's.
struct store_asking {
    struct alloc_arena arena;
    struct allocator *a;
};

static void store_begin(struct store_asking *q) {
    alloc_arena_init(&q->arena, alloc_heap());
    q->a = &q->arena.allocator;
}

static void store_end(struct store_asking *q) {
    alloc_arena_finish(&q->arena);
}

STATUS static enum status store_failed(struct tmail_err *err, const struct error *e) {
    tmail_fail_from(err, TMAIL_CLASS(store), e);
    return status_failed;
}

// What ends one ask's wait: the store's stop, or its limit's.
struct store_waiting {
    struct retry_stop *stop;
};

STATUS static enum status store_silent(struct error *err) {
    error_set(err, "the PC that keeps the mail doesn't answer");
    return status_failed;
}

STATUS static enum status store_wait(struct tmail_store *s, struct store_waiting *w, struct error *err) {
    w->stop = s->limit == nullptr ? s->stop : tmail_limit_begin(s->limit);
    return s->limit != nullptr && w->stop == nullptr ? store_silent(err) : status_ok;
}

STATUS static enum status store_waited(struct tmail_store *s, enum status st, struct error *err) {
    return s->limit != nullptr && tmail_limit_end(s->limit, st == status_ok) ? store_silent(err) : st;
}

enum status tmail_store_line_ask(struct tmail_store *s, const struct lang_call *call, struct allocator *a,
                                 const void *in, void *out, struct error *err) {
    struct store_waiting w;
    enum status st = store_wait(s, &w, err);
    return st == status_ok ? store_waited(s, tmail_line_ask_until(&s->line, w.stop, call, a, in, out, err), err) : st;
}

STATUS static enum status store_ask(struct tmail_store *s, struct store_asking *q, const struct lang_call *call,
                                    const void *in, void *out, struct tmail_err *err) {
    struct error e;
    return tmail_store_line_ask(s, call, q->a, in, out, &e) == status_ok ? status_ok : store_failed(err, &e);
}

// An ask whose answer says nothing.
STATUS static enum status store_do(struct tmail_store *s, const struct lang_call *call, const void *in, void *out,
                                   struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    enum status st = store_ask(s, &q, call, in, out, err);
    store_end(&q);
    return st;
}

static int64_t store_now(void) {
    int64_t ms = platform_unix_ms();
    return ms >= 0 ? ms / 1000 : -((-ms + 999) / 1000);
}

STATUS enum status tmail_store_open(struct tmail_store *s, struct tmail_err *err) {
    return tmail_store_open_on(s, store_window_line(), err);
}

enum status tmail_store_open_on(struct tmail_store *s, struct lang_line line, struct tmail_err *err) {
    s->line = line;
    // Changes past their time are never shown.
    const struct tmail_rec_edit_changes_ask old = {.edit = tmail_rec_changes_edit_old,
                                                   .since = store_now() - TMAIL_KEEP_CHANGES_FOR};
    const enum status st = store_do(s, &tmail_rec_edit_changes_call, &old, &(struct tmail_rec_edit_changes_answer){}, err);
    s->away = st != status_ok;
    return st;
}

// ---- folders ------------------------------------------------------------------------------------

void tmail_folders_of(const struct tmail_rec_folder *rows, size_t n, struct tmail_folders *out, struct allocator *a) {
    for (size_t i = 0; i < n; i++) {
        const struct tmail_rec_folder *r = &rows[i];
        struct tmail_folder *f = DECL_PUSH(*out, a);
        tmail_folder_init(f, out->a);
        buf_put(&f->name, r->name);
        tmail_one_line(r->shown, 200, &f->shown);
        f->has_delimiter = r->has_delimiter;
        if (r->has_delimiter) {
            buf_put(&f->delimiter, r->delimiter);
        }
        f->role = tmail_folder_role_parse(r->role);
        f->selectable = r->selectable;
        f->unread = r->unread;
        f->total = r->total;
        f->known = (struct tmail_known){r->uidvalidity, r->low, r->high};
    }
    tmail_sort_folders(out->items, out->len);
}

STATUS enum status tmail_store_folders(struct tmail_store *s, str account, struct tmail_folders *out,
                                       struct allocator *a, struct tmail_err *err) {
    tmail_folders_drop(out);
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_folders_answer got = {};
    enum status st =
        store_ask(s, &q, &tmail_rec_folders_call, &(struct tmail_rec_folders_ask){.account = account}, &got, err);
    if (st == status_ok) {
        tmail_folders_of(got.folders.items, got.folders.len, out, a);
    }
    store_end(&q);
    return st;
}

STATUS enum status tmail_store_set_folders(struct tmail_store *s, str account, const struct tmail_folder *folders,
                                           size_t n, struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_set_folders_ask ask = {.account = account};
    for (size_t i = 0; i < n; i++) {
        const struct tmail_folder *f = &folders[i];
        struct tmail_rec_folder *r = lang_list_push(q.a, &tmail_rec_folder_desc, &ask.folders);
        r->name = buf_str(&f->name);
        r->shown = buf_str(&f->shown);
        r->delimiter = f->has_delimiter ? buf_str(&f->delimiter) : STR("");
        r->has_delimiter = f->has_delimiter;
        r->role = tmail_folder_role_name(f->role);
        r->selectable = f->selectable;
    }
    struct tmail_rec_set_folders_answer got = {.more = true};
    enum status st = status_ok;
    while (st == status_ok && got.more) {
        got = (struct tmail_rec_set_folders_answer){};
        st = store_ask(s, &q, &tmail_rec_set_folders_call, &ask, &got, err);
    }
    store_end(&q);
    return st;
}

STATUS static enum status store_set_folder(struct tmail_store *s, const struct tmail_rec_set_folder_ask *ask,
                                           struct tmail_err *err) {
    return store_do(s, &tmail_rec_set_folder_call, ask, &(struct tmail_rec_set_folder_answer){}, err);
}

STATUS enum status tmail_store_set_counts(struct tmail_store *s, str account, str folder, uint32_t unread,
                                          uint32_t total, struct tmail_err *err) {
    return store_set_folder(s,
                            &(struct tmail_rec_set_folder_ask){.account = account,
                                                               .folder = folder,
                                                               .counts = true,
                                                               .unread = unread,
                                                               .total = total},
                            err);
}

STATUS enum status tmail_store_count(struct tmail_store *s, str account, str folder, uint32_t *unread,
                                     uint32_t *total, struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_count_ask ask = {.account = account, .folder = folder};
    uint32_t seen_unread = 0, seen = 0;
    enum status st = status_ok;
    do {
        struct tmail_rec_count_answer got = {};
        st = store_ask(s, &q, &tmail_rec_count_call, &ask, &got, err);
        seen_unread += got.unread;
        seen += got.total;
        ask.after = got.next;
    } while (st == status_ok && ask.after.len > 0);
    store_end(&q);
    if (st == status_ok) {
        *unread = seen_unread;
        *total = seen;
    }
    return st;
}

STATUS enum status tmail_store_known(struct tmail_store *s, str account, str folder, struct tmail_known *out,
                                     struct tmail_err *err) {
    *out = (struct tmail_known){0};
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_folders_answer got = {};
    enum status st = store_ask(s, &q, &tmail_rec_folders_call,
                               &(struct tmail_rec_folders_ask){.account = account, .one = true, .folder = folder}, &got,
                               err);
    if (st == status_ok && got.folders.len > 0) {
        const struct tmail_rec_folder *r = &got.folders.items[0];
        *out = (struct tmail_known){r->uidvalidity, r->low, r->high};
    }
    store_end(&q);
    return st;
}

STATUS static enum status store_forget(struct tmail_store *s, const struct tmail_rec_forget_ask *ask,
                                       struct tmail_err *err) {
    struct tmail_rec_forget_answer got = {.more = true};
    enum status st = status_ok;
    while (st == status_ok && got.more) {
        got = (struct tmail_rec_forget_answer){};
        st = store_do(s, &tmail_rec_forget_call, ask, &got, err);
    }
    return st;
}

STATUS enum status tmail_store_forget_account(struct tmail_store *s, str account, struct tmail_err *err) {
    return store_forget(s, &(struct tmail_rec_forget_ask){.account = account}, err);
}

// ---- messages -----------------------------------------------------------------------------------

// A message from its record, cleaned: read back cleaned, since what's kept may not be what this
// tuimail wrote. out is initialized here.
void tmail_message_of(const struct tmail_rec_message *r, struct tmail_message *out, struct allocator *a) {
    store_message_init(out, a);
    struct tmail_summary *m = &out->summary;
    buf_put(&out->folder, r->folder);
    out->uid = r->uid;
    tmail_one_line(r->message_id, 300, &m->message_id);
    tmail_one_line(r->in_reply_to, 300, &m->in_reply_to);
    tmail_one_line(r->refs, 20'000, &m->references);
    m->date = r->date;
    tmail_one_line(r->from_name, TMAIL_MAX_NAME, &m->from.name);
    tmail_one_line(r->from_addr, TMAIL_MAX_NAME, &m->from.addr);
    tmail_one_line(r->to_list, TMAIL_MAX_ADDRESSES, &m->to);
    tmail_one_line(r->cc_list, TMAIL_MAX_ADDRESSES, &m->cc);
    tmail_one_line(r->subject, TMAIL_MAX_SUBJECT, &m->subject);
    m->attachments = r->attachments;
    out->flags.seen = r->seen;
    out->flags.flagged = r->flagged;
    out->flags.answered = r->answered;
    out->flags.draft = r->draft;
    tmail_tags_from_stored(r->tags, &out->flags.tags);
    out->size = r->size;
    tmail_one_line(r->preview, 300, &out->preview);
}

// The messages ask picks, newest first (by date, then UID), at most limit, into out (emptied first), a page at a time.
STATUS static enum status store_find(struct tmail_store *s, struct tmail_rec_find_ask *ask, size_t limit,
                                     struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    tmail_messages_drop(out);
    enum status st = status_ok;
    struct buf after;
    buf_init(&after, alloc_heap());
    for (bool more = limit > 0; st == status_ok && more;) {
        struct store_asking q;
        store_begin(&q);
        size_t left = limit - out->len;
        const uint32_t page = tmail_store_at_service(s) ? STORE_PAGE_AT_SERVICE : STORE_PAGE;
        ask->most = left < page ? (uint32_t)left : page;
        ask->after = buf_str(&after);
        struct tmail_rec_find_answer got = {};
        st = store_ask(s, &q, &tmail_rec_find_call, ask, &got, err);
        for (size_t i = 0; st == status_ok && i < got.messages.len; i++) {
            tmail_message_of(&got.messages.items[i], DECL_PUSH(*out, a), out->a);
        }
        buf_clear(&after);
        buf_put(&after, got.next);
        more = after.len > 0 && out->len < limit;
        store_end(&q);
    }
    buf_drop(&after);
    if (st != status_ok) {
        tmail_messages_drop(out);
    }
    return st;
}

STATUS enum status tmail_store_messages(struct tmail_store *s, str account, str folder, size_t limit,
                                        struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    struct tmail_rec_find_ask ask = {.account = account, .in_folder = true, .folder = folder};
    return store_find(s, &ask, limit, out, a, err);
}

STATUS enum status tmail_store_messages_of(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                           size_t n, struct tmail_messages *out, struct allocator *a,
                                           struct tmail_err *err) {
    tmail_messages_drop(out);
    enum status st = status_ok;
    for (size_t from = 0; st == status_ok && from < n;) {
        struct store_asking q;
        store_begin(&q);
        size_t many = n - from < STORE_PAGE ? n - from : STORE_PAGE;
        struct tmail_rec_find_ask ask = {.account = account, .in_folder = true, .folder = folder, .most = (uint32_t)many,
                                         .uids = {.items = (uint32_t *)&uids[from], .len = many}};
        struct tmail_rec_find_answer got = {};
        st = store_ask(s, &q, &tmail_rec_find_call, &ask, &got, err);
        size_t to = from + many;
        for (size_t i = 0; st == status_ok && i < got.messages.len; i++) {
            const struct tmail_rec_message *m = &got.messages.items[i];
            size_t at = from;
            while (at < from + many && uids[at] != m->uid) {
                at++;
            }
            if (at == from + many) {
                continue; // not asked for: an ix from before this call gives the folder's newest
            }
            tmail_message_of(m, DECL_PUSH(*out, a), a);
            if (got.next.len > 0 && i + 1 == got.messages.len) {
                to = at + 1;
            }
        }
        from = to;
        store_end(&q);
    }
    if (st != status_ok) {
        tmail_messages_drop(out);
    }
    return st;
}

STATUS static enum status store_header(struct tmail_store *s, const struct tmail_rec_header_ask *ask,
                                       struct tmail_message *out, bool *found, struct allocator *a,
                                       struct tmail_err *err) {
    *found = false;
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_header_answer got = {};
    enum status st = store_ask(s, &q, &tmail_rec_header_call, ask, &got, err);
    if (st == status_ok && got.found && got.message != nullptr) {
        tmail_message_of(got.message, out, a);
        *found = true;
    }
    store_end(&q);
    return st;
}

STATUS enum status tmail_store_message(struct tmail_store *s, str account, str folder, uint32_t uid,
                                       struct tmail_message *out, bool *found, struct allocator *a,
                                       struct tmail_err *err) {
    return store_header(s, &(struct tmail_rec_header_ask){.account = account, .folder = folder, .uid = uid}, out, found,
                        a, err);
}

STATUS enum status tmail_store_message_with_id(struct tmail_store *s, str account, str folder, str message_id,
                                               struct tmail_message *out, bool *found, struct allocator *a,
                                               struct tmail_err *err) {
    *found = false;
    return message_id.len == 0
               ? status_ok
               : store_header(
                     s,
                     &(struct tmail_rec_header_ask){.account = account, .folder = folder, .message_id = message_id},
                     out, found, a, err);
}

STATUS enum status tmail_store_search(struct tmail_store *s, str account, const str *folder, str query, size_t limit,
                                      struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    return tmail_store_find(s, account, folder, &query, (struct tmail_narrow){0}, limit, out, a, err);
}

// The next word of text from *at (split_whitespace); false when there are no more.
static bool store_next_word(str text, size_t *at, str *word) {
    size_t i = *at;
    while (i < text.len) {
        size_t next = i;
        if (!tmail_is_whitespace(utf8_next(text, &next))) {
            break;
        }
        i = next;
    }
    size_t end = i;
    while (end < text.len) {
        size_t next = end;
        if (tmail_is_whitespace(utf8_next(text, &next))) {
            break;
        }
        end = next;
    }
    *word = str_slice(text, i, end - i);
    *at = end;
    return end > i;
}

// A search's words, at most 8, those that are tags apart.
static void store_words(struct store_asking *q, str query, struct lang_strs *words, struct lang_strs *tags) {
    enum { STORE_MAX_WORDS = 8 };
    size_t at = 0;
    str w;
    for (size_t taken = 0; taken < STORE_MAX_WORDS && store_next_word(query, &at, &w); taken++) {
        struct buf tag;
        buf_init(&tag, q->a);
        if (tmail_tag_searched(w, &tag)) {
            lang_strs_push(q->a, tags, buf_str(&tag));
        } else {
            lang_strs_push(q->a, words, w);
        }
    }
}

STATUS enum status tmail_store_search_text(struct tmail_store *s, str account, str folder, str query, struct tmail_u32s *out,
                                           struct allocator *a, struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_search_text_ask ask = {.account = account, .folder = folder};
    store_words(&q, query, &ask.words, &ask.tags);
    struct tmail_rec_search_text_answer got = {};
    const enum status st = ask.words.len == 0 ? status_ok : store_ask(s, &q, &tmail_rec_search_text_call, &ask, &got, err);
    for (size_t i = 0; st == status_ok && i < got.uids.len; i++) {
        *DECL_PUSH(*out, a) = got.uids.items[i];
    }
    store_end(&q);
    return st;
}

STATUS enum status tmail_store_find(struct tmail_store *s, str account, const str *folder, const str *query,
                                    struct tmail_narrow narrow, size_t limit, struct tmail_messages *out,
                                    struct allocator *a, struct tmail_err *err) {
    tmail_messages_drop(out);
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_find_ask ask = {.account = account,
                                     .in_folder = folder != nullptr,
                                     .folder = folder != nullptr ? *folder : STR(""),
                                     .has_until = narrow.has_until,
                                     .until = narrow.until,
                                     .unread_only = narrow.unread_only,
                                     .starred_only = narrow.starred_only};
    if (query != nullptr) {
        store_words(&q, *query, &ask.words, &ask.tags);
    }
    const bool some = query == nullptr || ask.words.len > 0 || ask.tags.len > 0;
    enum status st = some ? store_find(s, &ask, limit, out, a, err) : status_ok;
    store_end(&q);
    return st;
}

void tmail_message_record(uint32_t uid, const struct tmail_header *h, const struct tmail_flags *f, struct allocator *a,
                          struct tmail_rec_message *r) {
    struct buf tags;
    buf_init(&tags, a);
    tmail_tags_to_stored(&f->tags, &tags);
    if (h != nullptr) {
        const struct tmail_summary *m = &h->summary;
        r->message_id = buf_str(&m->message_id);
        r->in_reply_to = buf_str(&m->in_reply_to);
        r->refs = buf_str(&m->references);
        r->date = m->date;
        r->from_name = buf_str(&m->from.name);
        r->from_addr = buf_str(&m->from.addr);
        r->to_list = buf_str(&m->to);
        r->cc_list = buf_str(&m->cc);
        r->subject = buf_str(&m->subject);
        r->attachments = m->attachments;
        r->size = h->size;
    }
    r->uid = uid;
    r->seen = f->seen;
    r->flagged = f->flagged;
    r->answered = f->answered;
    r->draft = f->draft;
    r->tags = buf_str(&tags);
}

// Headers put, or the flags of those kept, a page an ask.
STATUS static enum status store_put_headers(struct tmail_store *s, str account, str folder,
                                            const struct tmail_header *headers, const struct tmail_uid_flags *flags,
                                            size_t n, struct tmail_err *err) {
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < n;) {
        struct store_asking q;
        store_begin(&q);
        struct tmail_rec_put_headers_ask ask = {
            .account = account, .folder = folder, .flags_alone = flags != nullptr};
        for (size_t bytes = 0; i < n && ask.messages.len < STORE_ASK_ITEMS && bytes < STORE_ASK_BYTES; i++) {
            struct tmail_rec_message *r = lang_list_push(q.a, &tmail_rec_message_desc, &ask.messages);
            if (flags != nullptr) {
                tmail_message_record(flags[i].uid, nullptr, &flags[i].flags, q.a, r);
            } else {
                tmail_message_record(headers[i].uid, &headers[i], &headers[i].flags, q.a, r);
            }
            bytes += r->refs.len + r->to_list.len + r->cc_list.len + r->subject.len;
        }
        st = store_ask(s, &q, &tmail_rec_put_headers_call, &ask, &(struct tmail_rec_put_headers_answer){}, err);
        store_end(&q);
    }
    return st;
}

STATUS enum status tmail_store_add_headers(struct tmail_store *s, str account, str folder,
                                           const struct tmail_header *headers, size_t n, struct tmail_err *err) {
    return store_put_headers(s, account, folder, headers, nullptr, n, err);
}

STATUS enum status tmail_store_set_flags(struct tmail_store *s, str account, str folder,
                                         const struct tmail_uid_flags *flags, size_t n, struct tmail_err *err) {
    return store_put_headers(s, account, folder, nullptr, flags, n, err);
}

static int store_compare_bufs(const void *a, const void *b) {
    return str_compare(buf_str((const struct buf *)a), buf_str((const struct buf *)b));
}

STATUS enum status tmail_store_all_tags(struct tmail_store *s, const str *accounts, size_t n,
                                        struct tmail_bufs *out, struct allocator *a, struct tmail_err *err) {
    tmail_bufs_drop(out);
    struct tmail_bufs all = {0};
    struct tmail_bufs tags = {0};
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_tags_ask ask = {};
    for (size_t i = 0; i < n; i++) {
        lang_strs_push(q.a, &ask.accounts, accounts[i]);
    }
    enum status st = status_ok;
    do {
        struct tmail_rec_tags_answer got = {};
        st = store_ask(s, &q, &tmail_rec_tags_call, &ask, &got, err);
        for (size_t i = 0; st == status_ok && i < got.tags.len; i++) {
            tmail_tags_from_stored(got.tags.items[i], &tags);
            for (size_t k = 0; k < tags.len; k++) {
                tmail_bufs_push(&all, buf_str(&tags.items[k]), alloc_heap());
            }
        }
        ask.after = got.next;
    } while (st == status_ok && ask.after.len > 0);
    store_end(&q);
    tmail_bufs_drop(&tags);
    if (st == status_ok && all.len > 0) {
        qsort(all.items, all.len, sizeof all.items[0], store_compare_bufs);
        for (size_t i = 0; i < all.len && out->len < 500; i++) {
            if (i > 0 && str_eq(buf_str(&all.items[i]), buf_str(&all.items[i - 1]))) {
                continue;
            }
            tmail_bufs_push(out, buf_str(&all.items[i]), a);
        }
    }
    tmail_bufs_drop(&all);
    return st;
}

STATUS enum status tmail_store_uids(struct tmail_store *s, str account, str folder, uint32_t low, uint32_t high,
                                    struct tmail_u32s *out, struct allocator *a, struct tmail_err *err) {
    tmail_u32s_drop(out);
    enum status st = status_ok;
    for (bool more = low <= high; st == status_ok && more;) {
        struct store_asking q;
        store_begin(&q);
        struct tmail_rec_uids_answer got = {};
        st = store_ask(s, &q, &tmail_rec_uids_call,
                       &(struct tmail_rec_uids_ask){.account = account, .folder = folder, .low = low, .high = high},
                       &got, err);
        for (size_t i = 0; st == status_ok && i < got.uids.len; i++) {
            *DECL_PUSH(*out, a) = got.uids.items[i];
        }
        more = got.more && got.uids.len > 0;
        low = more ? out->items[out->len - 1] + 1 : low;
        store_end(&q);
    }
    if (st != status_ok) {
        tmail_u32s_drop(out);
    }
    return st;
}

STATUS enum status tmail_store_remove(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                      size_t n, struct tmail_err *err) {
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < n;) {
        size_t some = n - i < STORE_ASK_ITEMS ? n - i : STORE_ASK_ITEMS;
        struct tmail_rec_remove_answer got = {};
        st = store_do(s, &tmail_rec_remove_call,
                      &(struct tmail_rec_remove_ask){
                          .account = account, .folder = folder, .uids = {(uint32_t *)&uids[i], some}}, // only read
                      &got, err);
        i += got.done > 0 ? got.done : some;
    }
    return st;
}

// ---- bodies -------------------------------------------------------------------------------------

// How long the window's thread reads a message's parts itself: at home some MB come in that time. The rest of a message
// with files is not waited for: it is read beside the window then, from its first part on.
#define STORE_SOON_MS 250U

// The message key names, from all its parts. late: only while they come soon; past that nothing is given and *late set.
STATUS static enum status store_whole(const struct lang_line *line, struct retry_stop *stop, str key, struct buf *out,
                                      bool *found, bool *late, struct error *err) {
    *found = false;
    size_t start = out->len;
    const uint64_t began = platform_timer_ms();
    struct tmail_rec_body_read_ask ask = {.key = key};
    enum status st = status_ok;
    for (bool more = true; st == status_ok && more; ask.part++) {
        struct store_asking q;
        store_begin(&q);
        struct tmail_rec_body_read_answer got = {};
        st = tmail_line_ask_until(line, stop, &tmail_rec_body_read_call, q.a, &ask, &got, err);
        more = false;
        if (st == status_ok && got.found) {
            buf_put(out, got.raw);
            more = ask.part + 1 < got.parts;
            // The parts' bytes when they come to its size and hash: one half-written is none.
            str all = str_slice(buf_str(out), start, out->len - start);
            *found = got.parts == 0 || (!more && all.len == got.size && tmail_hash(TMAIL_HASH_START, all) == got.hash);
            if (more && late != nullptr && platform_timer_ms() - began > STORE_SOON_MS) {
                *late = true;
                more = false;
            }
        }
        store_end(&q);
    }
    if (st != status_ok || !*found) {
        *found = false;
        out->len = start;
    }
    return st;
}

enum status tmail_line_body(const struct lang_line *line, str key, struct buf *out, bool *found, struct error *err) {
    return store_whole(line, nullptr, key, out, found, nullptr, err);
}

STATUS static enum status store_body(struct tmail_store *s, str key, struct buf *out, bool *found, bool *late,
                                     struct error *err) {
    struct store_waiting w;
    enum status st = store_wait(s, &w, err);
    return st == status_ok ? store_waited(s, store_whole(&s->line, w.stop, key, out, found, late, err), err) : st;
}

STATUS enum status tmail_store_body(struct tmail_store *s, str account, str folder, uint32_t uid, struct buf *out,
                                    bool *found, struct tmail_err *err) {
    return tmail_store_body_soon(s, account, folder, uid, out, found, nullptr, err);
}

STATUS enum status tmail_store_body_soon(struct tmail_store *s, str account, str folder, uint32_t uid,
                                         struct buf *out, bool *found, bool *late, struct tmail_err *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    tmail_key(&key, account, &folder, &uid);
    struct error e;
    enum status st = store_body(s, buf_str(&key), out, found, late, &e);
    if (st == status_ok && !*found && (late == nullptr || !*late) && !str_eq(folder, STR(TMAIL_ARCHIVE_FOLDER))) {
        // The archive has it, when it was fetched for that.
        struct store_asking q;
        store_begin(&q);
        struct tmail_rec_header_answer got = {};
        const struct tmail_rec_header_ask ask = {.account = account, .folder = folder, .uid = uid};
        st = tmail_store_line_ask(s, &tmail_rec_header_call, q.a, &ask, &got, &e);
        uint32_t number = st == status_ok && got.found && got.message != nullptr ? got.message->kept_as : 0;
        store_end(&q);
        if (number != 0) {
            tmail_key(&key, account, &STR(TMAIL_ARCHIVE_FOLDER), &number);
            st = store_body(s, buf_str(&key), out, found, late, &e);
        }
    }
    buf_drop(&key);
    return st == status_ok ? status_ok : store_failed(err, &e);
}

enum status tmail_store_parts(struct tmail_store *s, str key, str raw, struct tmail_rec_body *body,
                              struct tmail_err *err) {
    size_t parts = raw.len <= TMAIL_INLINE_BODY ? 0 : (raw.len + TMAIL_BODY_PART - 1) / TMAIL_BODY_PART;
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < parts; i++) {
        size_t at = i * TMAIL_BODY_PART;
        size_t len = raw.len - at < TMAIL_BODY_PART ? raw.len - at : TMAIL_BODY_PART;
        st = store_do(s, &tmail_rec_put_part_call,
                      &(struct tmail_rec_put_part_ask){.key = key, .part = (uint32_t)i, .raw = str_slice(raw, at, len)},
                      &(struct tmail_rec_put_part_answer){}, err);
    }
    *body = (struct tmail_rec_body){.raw = parts == 0 ? raw : STR(""),
                                    .parts = (uint32_t)parts,
                                    .size = raw.len,
                                    .hash = parts == 0 ? 0 : tmail_hash(TMAIL_HASH_START, raw)};
    return st;
}

// Whole in its body's record when it fits, else its parts first and the body naming them last.
STATUS enum status tmail_store_keep_body(struct tmail_store *s, str account, str folder, uint32_t uid, str raw,
                                         struct tmail_err *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    tmail_key(&key, account, &folder, &uid);
    struct tmail_rec_body body;
    enum status st = tmail_store_parts(s, buf_str(&key), raw, &body, err);
    if (st == status_ok) {
        st = store_do(s, &tmail_rec_put_body_call,
                      &(struct tmail_rec_put_body_ask){.key = buf_str(&key), .body = &body},
                      &(struct tmail_rec_put_body_answer){}, err);
    }
    buf_drop(&key);
    return st;
}

STATUS enum status tmail_store_set_preview(struct tmail_store *s, str account, str folder, uint32_t uid,
                                           str preview, struct tmail_err *err) {
    struct buf one;
    buf_init(&one, alloc_heap());
    tmail_one_line(preview, 200, &one);
    enum status st = store_do(s, &tmail_rec_set_preview_call,
                              &(struct tmail_rec_set_preview_ask){
                                  .account = account, .folder = folder, .uid = uid, .preview = buf_str(&one)},
                              &(struct tmail_rec_set_preview_answer){}, err);
    buf_drop(&one);
    return st;
}

// ---- folders kept here --------------------------------------------------------------------------

STATUS enum status tmail_store_add_local(struct tmail_store *s, str account, str folder, str raw,
                                         const struct tmail_flags *flags, uint32_t *uid, struct tmail_err *err) {
    struct tmail_rec_next_uid_answer got = {};
    if (store_do(s, &tmail_rec_next_uid_call, &(struct tmail_rec_next_uid_ask){.account = account, .folder = folder},
                 &got, err) != status_ok) {
        return status_failed;
    }
    *uid = got.uid;
    struct tmail_header header = {.flags = *flags, .uid = *uid, .size = (uint32_t)raw.len};
    tmail_summarize(raw, &header.summary, alloc_heap());
    enum status st = tmail_store_add_headers(s, account, folder, &header, 1, err);
    tmail_summary_drop(&header.summary);
    // The only copy: kept whatever its size.
    return st == status_ok ? tmail_store_keep_body(s, account, folder, *uid, raw, err) : st;
}

STATUS enum status tmail_store_move_local(struct tmail_store *s, str account, str from, const uint32_t *uids,
                                          size_t n, str to, struct tmail_moves *out, struct allocator *a,
                                          struct tmail_err *err) {
    tmail_moves_drop(out);
    enum status result = status_ok;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    for (size_t i = 0; result == status_ok && i < n; i++) {
        bool found = false;
        buf_clear(&raw);
        result = tmail_store_body(s, account, from, uids[i], &raw, &found, err);
        if (result != status_ok || !found) {
            continue;
        }
        struct tmail_message message;
        result = tmail_store_message(s, account, from, uids[i], &message, &found, alloc_heap(), err);
        if (result != status_ok || !found) {
            continue;
        }
        uint32_t new_uid = 0;
        result = tmail_store_add_local(s, account, to, buf_str(&raw), &message.flags, &new_uid, err);
        tmail_message_drop(&message);
        if (result == status_ok) {
            *DECL_PUSH(*out, a) = (struct tmail_moved){.from = uids[i], .to = new_uid};
        }
    }
    buf_drop(&raw);
    // Only what was copied goes.
    if (result == status_ok && out->len > 0) {
        uint32_t *gone = ALLOC_ZEROED(alloc_heap(), uint32_t, out->len);
        for (size_t i = 0; i < out->len; i++) {
            gone[i] = out->items[i].from;
        }
        result = tmail_store_remove(s, account, from, gone, out->len, err);
        ALLOC_DROP(alloc_heap(), gone, out->len);
    }
    if (result != status_ok) {
        tmail_moves_drop(out);
    }
    return result;
}

// ---- deletes for good on their way --------------------------------------------------------------

STATUS static enum status store_set_deletes(struct tmail_store *s, struct tmail_rec_set_deletes_ask ask,
                                            const uint32_t *uids, size_t n, struct tmail_u32s *noted,
                                            struct allocator *a, struct tmail_err *err) {
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < n; i += ask.uids.len) {
        ask.uids.items = (uint32_t *)&uids[i]; // only read
        ask.uids.len = n - i < STORE_ASK_ITEMS ? n - i : STORE_ASK_ITEMS;
        struct store_asking q;
        store_begin(&q);
        struct tmail_rec_set_deletes_answer got = {};
        st = store_ask(s, &q, &tmail_rec_set_deletes_call, &ask, &got, err);
        for (size_t k = 0; st == status_ok && noted != nullptr && k < got.uids.len; k++) {
            *DECL_PUSH(*noted, a) = got.uids.items[k];
        }
        store_end(&q);
    }
    return st;
}

STATUS enum status tmail_store_add_pending_deletes(struct tmail_store *s, str account, str folder,
                                                   uint32_t uidvalidity, const uint32_t *uids, size_t n,
                                                   struct tmail_u32s *noted, struct allocator *a,
                                                   struct tmail_err *err) {
    return store_set_deletes(
        s, (struct tmail_rec_set_deletes_ask){.account = account, .folder = folder, .uidvalidity = uidvalidity}, uids,
        n, noted, a, err);
}

STATUS enum status tmail_store_done_deletes(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                            size_t n, struct tmail_err *err) {
    return store_set_deletes(s, (struct tmail_rec_set_deletes_ask){.account = account, .folder = folder, .done = true},
                             uids, n, nullptr, nullptr, err);
}

STATUS enum status tmail_store_pending_deletes(struct tmail_store *s, str account,
                                               struct tmail_pending_deletes *out, struct allocator *a,
                                               struct tmail_err *err) {
    tmail_pending_deletes_drop(out);
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_deletes_answer got = {};
    enum status st =
        store_ask(s, &q, &tmail_rec_deletes_call, &(struct tmail_rec_deletes_ask){.account = account}, &got, err);
    for (size_t i = 0; st == status_ok && i < got.deletes.len; i++) {
        const struct tmail_rec_pending_delete *r = &got.deletes.items[i];
        struct tmail_pending_delete *last = out->len > 0 ? &out->items[out->len - 1] : nullptr;
        if (last == nullptr || !str_eq(buf_str(&last->folder), r->folder) || last->uidvalidity != r->uidvalidity) {
            last = DECL_PUSH(*out, a);
            buf_init(&last->folder, out->a);
            buf_put(&last->folder, r->folder);
            last->uidvalidity = r->uidvalidity;
        }
        *DECL_PUSH(last->uids, out->a) = r->uid;
    }
    store_end(&q);
    return st;
}

// ---- addresses ----------------------------------------------------------------------------------

STATUS enum status tmail_store_remember(struct tmail_store *s, const struct tmail_addr *addrs, size_t n, bool used,
                                        int64_t now, struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_remember_ask ask = {.used = used, .now = now};
    for (size_t i = 0; i < n && i < 100; i++) {
        if (!tmail_valid_address(buf_str(&addrs[i].addr))) {
            continue;
        }
        struct buf lower;
        buf_init(&lower, q.a);
        tmail_lower_ascii(buf_str(&addrs[i].addr), &lower);
        struct tmail_rec_address *r = lang_list_push(q.a, &tmail_rec_address_desc, &ask.addresses);
        r->addr = buf_str(&lower);
        r->name = buf_str(&addrs[i].name);
    }
    enum status st = ask.addresses.len == 0 ? status_ok
                                            : store_ask(s, &q, &tmail_rec_remember_call, &ask,
                                                        &(struct tmail_rec_remember_answer){}, err);
    store_end(&q);
    return st;
}

STATUS enum status tmail_store_complete(struct tmail_store *s, str prefix, size_t limit, struct tmail_addrs *out,
                                        struct allocator *a, struct tmail_err *err) {
    tmail_addrs_drop(out);
    struct store_asking q;
    store_begin(&q);
    struct buf lower;
    buf_init(&lower, q.a);
    tmail_to_lower(tmail_trim(prefix), &lower);
    struct tmail_rec_complete_answer got = {};
    const struct tmail_rec_complete_ask ask = {.begins = buf_str(&lower),
                                               .most = limit < STORE_PAGE ? (uint32_t)limit : STORE_PAGE};
    enum status st = lower.len == 0 ? status_ok : store_ask(s, &q, &tmail_rec_complete_call, &ask, &got, err);
    for (size_t i = 0; st == status_ok && i < got.addresses.len; i++) {
        struct tmail_addr *x = DECL_PUSH(*out, a);
        buf_init(&x->name, out->a);
        buf_init(&x->addr, out->a);
        tmail_one_line(got.addresses.items[i].name, TMAIL_MAX_NAME, &x->name);
        tmail_one_line(got.addresses.items[i].addr, TMAIL_MAX_NAME, &x->addr);
    }
    store_end(&q);
    return st;
}

// ---- changes ------------------------------------------------------------------------------------

static str store_kind_name(const struct tmail_change *c) {
    switch (c->what) {
    case tmail_what_seen:
        return STR("seen");
    case tmail_what_flagged:
        return STR("flagged");
    case tmail_what_tag:
        return STR("tag");
    case tmail_what_move:
        break;
    }
    return STR("move");
}

void tmail_change_record(const struct tmail_change *c, struct allocator *a, struct tmail_rec_change *r) {
    *r = (struct tmail_rec_change){.id = c->id,
                                   .at = c->at,
                                   .who = buf_str(&c->who),
                                   .kind = store_kind_name(c),
                                   .tag = c->what == tmail_what_tag ? buf_str(&c->tag) : STR(""),
                                   .turned_on = c->what != tmail_what_move && c->on,
                                   .undone = c->undone};
    for (size_t i = 0; i < c->messages.len; i++) {
        const struct tmail_changed *m = &c->messages.items[i];
        struct tmail_rec_changed *x = lang_list_push(a, &tmail_rec_changed_desc, &r->messages);
        x->account = buf_str(&m->account);
        x->folder = buf_str(&m->folder);
        x->uidvalidity = m->uidvalidity;
        x->uid = m->uid;
        x->message_id = buf_str(&m->message_id);
        x->had = m->had;
        x->moved_to = buf_str(&m->moved_to);
        x->new_uid = m->new_uid;
        x->moved_uidvalidity = m->moved_uidvalidity;
        x->moved_floor = m->moved_floor;
        x->size = m->size;
    }
}

static void store_change_of(const struct tmail_rec_change *r, struct tmail_change *c, struct allocator *a) {
    tmail_change_init(c, a);
    c->id = r->id;
    c->at = r->at;
    tmail_one_line(r->who, 60, &c->who);
    c->undone = r->undone;
    c->on = r->turned_on;
    if (str_eq(r->kind, STR("seen"))) {
        c->what = tmail_what_seen;
    } else if (str_eq(r->kind, STR("flagged"))) {
        c->what = tmail_what_flagged;
    } else if (str_eq(r->kind, STR("tag"))) {
        c->what = tmail_what_tag;
        buf_put(&c->tag, r->tag);
    } else {
        c->what = tmail_what_move;
        c->on = false;
    }
    for (size_t i = 0; i < r->messages.len; i++) {
        const struct tmail_rec_changed *x = &r->messages.items[i];
        struct tmail_changed *m = DECL_PUSH(c->messages, a);
        tmail_changed_init(m, a);
        buf_put(&m->account, x->account);
        buf_put(&m->folder, x->folder);
        m->uidvalidity = x->uidvalidity;
        m->uid = x->uid;
        buf_put(&m->message_id, x->message_id);
        m->had = x->had;
        buf_put(&m->moved_to, x->moved_to);
        m->new_uid = x->new_uid;
        m->moved_uidvalidity = x->moved_uidvalidity;
        m->moved_floor = x->moved_floor;
        m->size = x->size;
    }
}

STATUS enum status tmail_store_add_change(struct tmail_store *s, const struct tmail_change *change, int64_t now,
                                          int64_t *id, struct tmail_err *err) {
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_change r;
    tmail_change_record(change, q.a, &r);
    struct tmail_rec_add_change_answer got = {};
    enum status st = store_ask(s, &q, &tmail_rec_add_change_call,
                               &(struct tmail_rec_add_change_ask){.change = &r, .now = now}, &got, err);
    *id = got.id;
    store_end(&q);
    return st;
}

// The changes kept, the newest first, at most limit, none older than TMAIL_KEEP_CHANGES_FOR, and only id's when it
// isn't 0; without a tag changed by hand to one that is no tag.
STATUS static enum status store_read_changes(struct tmail_store *s, size_t limit, int64_t id,
                                             struct tmail_changes *out, struct allocator *a, struct tmail_err *err) {
    tmail_changes_drop(out);
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_changes_answer got = {};
    enum status st = store_ask(s, &q, &tmail_rec_changes_call,
                               &(struct tmail_rec_changes_ask){.most = limit < UINT32_MAX ? (uint32_t)limit : UINT32_MAX,
                                                               .since = store_now() - TMAIL_KEEP_CHANGES_FOR,
                                                               .id = id},
                               &got, err);
    for (size_t i = 0; st == status_ok && i < got.changes.len; i++) {
        const struct tmail_rec_change *r = &got.changes.items[i];
        struct buf normal;
        buf_init(&normal, q.a);
        if (str_eq(r->kind, STR("tag")) &&
            !(tmail_tag_normalize(r->tag, &normal) && str_eq(buf_str(&normal), r->tag))) {
            continue;
        }
        store_change_of(r, DECL_PUSH(*out, a), out->a);
    }
    store_end(&q);
    return st;
}

STATUS enum status tmail_store_changes(struct tmail_store *s, size_t limit, struct tmail_changes *out,
                                       struct allocator *a, struct tmail_err *err) {
    return store_read_changes(s, limit, 0, out, a, err);
}

STATUS enum status tmail_store_change(struct tmail_store *s, int64_t id, struct tmail_change *out, bool *found,
                                      struct allocator *a, struct tmail_err *err) {
    *found = false;
    struct tmail_changes list = {0};
    if (id == 0) {
        return status_ok; // no change's
    }
    if (store_read_changes(s, 1, id, &list, a, err) != status_ok) {
        return status_failed;
    }
    if (list.len > 0) {
        *out = list.items[list.len - 1];
        list.len--;
        *found = true;
    }
    tmail_changes_drop(&list);
    return status_ok;
}

STATUS static enum status store_edit_changes(struct tmail_store *s, const struct tmail_rec_edit_changes_ask *ask,
                                             struct tmail_err *err) {
    return store_do(s, &tmail_rec_edit_changes_call, ask, &(struct tmail_rec_edit_changes_answer){}, err);
}

STATUS enum status tmail_store_set_moved(struct tmail_store *s, str account, str folder, uint32_t uidvalidity,
                                         const uint32_t *uids, size_t n, str to, uint32_t to_uidvalidity,
                                         uint32_t floor, struct tmail_err *err) {
    return store_edit_changes(s,
                              &(struct tmail_rec_edit_changes_ask){.edit = tmail_rec_changes_edit_moved,
                                                                   .account = account,
                                                                   .folder = folder,
                                                                   .uidvalidity = uidvalidity,
                                                                   .uids = {(uint32_t *)uids, n}, // only read
                                                                   .to = to,
                                                                   .to_uidvalidity = to_uidvalidity,
                                                                   .floor = floor},
                              err);
}

STATUS enum status tmail_store_forget_changed(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                              size_t n, struct tmail_err *err) {
    return store_edit_changes(s,
                              &(struct tmail_rec_edit_changes_ask){.edit = tmail_rec_changes_edit_erased,
                                                                   .account = account,
                                                                   .folder = folder,
                                                                   .uids = {(uint32_t *)uids, n}}, // only read
                              err);
}

STATUS enum status tmail_store_set_undone(struct tmail_store *s, int64_t id, struct tmail_err *err) {
    return store_edit_changes(
        s, &(struct tmail_rec_edit_changes_ask){.edit = tmail_rec_changes_edit_undone, .id = id}, err);
}

// ---- the archive --------------------------------------------------------------------------------

void tmail_founds_drop(struct tmail_founds *list) {
    for (size_t i = 0; i < list->len; i++) {
        struct tmail_found *f = &list->items[i];
        buf_drop(&f->account);
        buf_drop(&f->sender);
        buf_drop(&f->subject);
        for (size_t k = 0; k < f->places.len; k++) {
            buf_drop(&f->places.items[k].account);
            buf_drop(&f->places.items[k].folder);
        }
        if (f->places.a != nullptr) {
            ALLOC_DROP(f->places.a, f->places.items, f->places.cap);
        }
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_founds){.a = list->a};
}

// An archived message's record taken into what was found: a new one while there's room, or its places added to the
// one found already (the same message in another account), first seen first.
static void store_archive_take(struct tmail_founds *out, size_t limit, const struct tmail_rec_message *r) {
    struct tmail_found *found = nullptr;
    for (size_t i = 0; i < out->len && found == nullptr; i++) {
        found = out->items[i].id == r->uid ? &out->items[i] : nullptr;
    }
    if (found == nullptr) {
        if (out->len >= limit) {
            return;
        }
        found = DECL_PUSH(*out, out->a);
        *found = (struct tmail_found){.id = r->uid, .date = r->date, .places = {.a = out->a}};
        buf_init(&found->account, out->a);
        buf_init(&found->sender, out->a);
        buf_init(&found->subject, out->a);
        buf_put(&found->account, r->account);
        // As the session said it: "Name <addr>", or the address alone.
        bool named = r->from_name.len > 0 && !str_eq(r->from_name, r->from_addr);
        if (named) {
            tmail_one_line(r->from_name, TMAIL_MAX_NAME, &found->sender);
            buf_put(&found->sender, STR(" <"));
        }
        tmail_one_line(r->from_addr, TMAIL_MAX_NAME, &found->sender);
        if (named) {
            buf_put_byte(&found->sender, '>');
        }
        tmail_one_line(r->subject, TMAIL_MAX_SUBJECT, &found->subject);
    } else {
        for (size_t k = 0; k < found->places.len; k++) {
            if (str_eq(buf_str(&found->places.items[k].account), r->account)) {
                return; // this account's places are in already
            }
        }
    }
    for (size_t k = 0; k < r->archived.len; k++) {
        const struct tmail_rec_archived_place *from = &r->archived.items[k];
        size_t at = found->places.len;
        while (at > 0 && found->places.items[at - 1].seen_at > from->seen_at) {
            at--;
        }
        (void)DECL_PUSH(found->places, out->a);
        memmove(&found->places.items[at + 1], &found->places.items[at],
                (found->places.len - 1 - at) * sizeof found->places.items[0]);
        struct tmail_place *place = &found->places.items[at];
        *place = (struct tmail_place){.seen_at = from->seen_at, .still = from->gone_at == 0};
        buf_init(&place->account, out->a);
        buf_init(&place->folder, out->a);
        buf_put(&place->account, r->account);
        buf_put(&place->folder, from->folder);
    }
}

STATUS enum status tmail_store_search_archive(struct tmail_store *s, str query, size_t limit, struct tmail_founds *out,
                                              struct allocator *a, struct tmail_err *err) {
    out->a = a;
    tmail_founds_drop(out);
    str words = tmail_trim(query);
    if (limit == 0 || words.len == 0) {
        return status_ok;
    }
    struct store_asking q;
    store_begin(&q);
    struct tmail_rec_search_archive_answer got = {};
    // Twice as many: a message in both accounts is found twice, and said once.
    enum status st = store_ask(s, &q, &tmail_rec_search_archive_call,
                               &(struct tmail_rec_search_archive_ask){.words = words, .most = 2 * (uint32_t)limit},
                               &got, err);
    for (size_t i = 0; st == status_ok && i < got.messages.len; i++) {
        store_archive_take(out, limit, &got.messages.items[i]);
    }
    store_end(&q);
    return st;
}

// ---- previews and the sidebar's order -----------------------------------------------------------

void tmail_preview(str text, struct buf *out) {
    struct buf joined;
    buf_init(&joined, alloc_heap());
    size_t chars = 0;
    size_t at = 0;
    // str::lines: split at \n, a \r before it dropped; no last empty line.
    while (at < text.len) {
        size_t end = at;
        while (end < text.len && text.ptr[end] != '\n') {
            end++;
        }
        str line = str_slice(text, at, end - at);
        at = end < text.len ? end + 1 : end;
        if (line.len > 0 && line.ptr[line.len - 1] == '\r') {
            line.len--;
        }
        line = tmail_trim(line);
        if (str_eq(line, STR("--")) || str_starts_with(line, STR("-- "))) {
            break;
        }
        if (line.len == 0 || line.ptr[0] == '>') {
            continue;
        }
        if (joined.len > 0) {
            buf_put_byte(&joined, ' ');
            chars++;
        }
        buf_put(&joined, line);
        for (size_t i = 0; i < line.len;) {
            (void)utf8_next(line, &i);
            chars++;
        }
        if (chars > 200) {
            break;
        }
    }
    tmail_one_line(buf_str(&joined), 200, out);
    buf_drop(&joined);
}

static bool store_folder_before(const struct tmail_folder *a, const struct tmail_folder *b, struct buf *ka,
                                struct buf *kb) {
    if (a->role != b->role) {
        return a->role < b->role;
    }
    buf_clear(ka);
    buf_clear(kb);
    tmail_to_lower(buf_str(&a->shown), ka);
    tmail_to_lower(buf_str(&b->shown), kb);
    return str_compare(buf_str(ka), buf_str(kb)) < 0;
}

void tmail_sort_folders(struct tmail_folder *folders, size_t n) {
    struct buf ka;
    struct buf kb;
    buf_init(&ka, alloc_heap());
    buf_init(&kb, alloc_heap());
    // An insertion sort: stable, as sort_by is.
    for (size_t i = 1; i < n; i++) {
        for (size_t k = i; k > 0 && store_folder_before(&folders[k], &folders[k - 1], &ka, &kb); k--) {
            struct tmail_folder t = folders[k];
            folders[k] = folders[k - 1];
            folders[k - 1] = t;
        }
    }
    buf_drop(&ka);
    buf_drop(&kb);
}
