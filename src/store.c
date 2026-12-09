// What tuimail keeps between runs, in tuimail.db (SQLite) in the data folder: store.rs on the
// world's SQLite. The tables, the SQL and what's cleaned on the way out are the Rust's, so either
// opens the other's cache.
#include "tmail.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "decl.h"
#include "platform.h"
#include "sqlite_world.h"

const char tmail_store_schema[] = "\n"
                                  "CREATE TABLE IF NOT EXISTS folders (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    name TEXT NOT NULL,\n"
                                  "    shown TEXT NOT NULL,\n"
                                  "    delimiter TEXT,\n"
                                  "    role TEXT,\n"
                                  "    selectable INTEGER NOT NULL DEFAULT 1,\n"
                                  "    uidvalidity INTEGER NOT NULL DEFAULT 0,\n"
                                  "    low INTEGER NOT NULL DEFAULT 0,\n"
                                  "    high INTEGER NOT NULL DEFAULT 0,\n"
                                  "    unread INTEGER NOT NULL DEFAULT 0,\n"
                                  "    total INTEGER NOT NULL DEFAULT 0,\n"
                                  "    PRIMARY KEY (account, name)\n"
                                  ");\n"
                                  "CREATE TABLE IF NOT EXISTS messages (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    folder TEXT NOT NULL,\n"
                                  "    uid INTEGER NOT NULL,\n"
                                  "    message_id TEXT NOT NULL,\n"
                                  "    in_reply_to TEXT NOT NULL,\n"
                                  "    refs TEXT NOT NULL,\n"
                                  "    date INTEGER NOT NULL,\n"
                                  "    from_name TEXT NOT NULL,\n"
                                  "    from_addr TEXT NOT NULL,\n"
                                  "    to_list TEXT NOT NULL,\n"
                                  "    cc_list TEXT NOT NULL,\n"
                                  "    subject TEXT NOT NULL,\n"
                                  "    attachments INTEGER NOT NULL DEFAULT 0,\n"
                                  "    seen INTEGER NOT NULL DEFAULT 0,\n"
                                  "    flagged INTEGER NOT NULL DEFAULT 0,\n"
                                  "    answered INTEGER NOT NULL DEFAULT 0,\n"
                                  "    draft INTEGER NOT NULL DEFAULT 0,\n"
                                  "    size INTEGER NOT NULL DEFAULT 0,\n"
                                  "    preview TEXT NOT NULL DEFAULT '',\n"
                                  "    pop_id TEXT,\n"
                                  "    tags TEXT NOT NULL DEFAULT '',\n"
                                  "    PRIMARY KEY (account, folder, uid)\n"
                                  ");\n"
                                  "CREATE INDEX IF NOT EXISTS messages_by_date ON messages(account, folder, date DESC);\n"
                                  "CREATE TABLE IF NOT EXISTS bodies (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    folder TEXT NOT NULL,\n"
                                  "    uid INTEGER NOT NULL,\n"
                                  "    raw BLOB NOT NULL,\n"
                                  "    PRIMARY KEY (account, folder, uid)\n"
                                  ");\n"
                                  "-- Deletes for good asked for and not yet confirmed by the server: made\n"
                                  "-- again at the next start, so quitting (or a lost connection) never leaves\n"
                                  "-- a message the user deleted on the server, or hidden there but kept.\n"
                                  "CREATE TABLE IF NOT EXISTS pending_deletes (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    folder TEXT NOT NULL,\n"
                                  "    uidvalidity INTEGER NOT NULL,\n"
                                  "    uid INTEGER NOT NULL,\n"
                                  "    PRIMARY KEY (account, folder, uid)\n"
                                  ");\n"
                                  "CREATE TABLE IF NOT EXISTS pop_seen (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    pop_id TEXT NOT NULL,\n"
                                  "    remove INTEGER NOT NULL DEFAULT 0,\n"
                                  "    PRIMARY KEY (account, pop_id)\n"
                                  ");\n"
                                  "-- POP3 accounts checked before: only a first check leaves older mail on\n"
                                  "-- the server, and `pop_seen` can't tell (it's emptied with the server).\n"
                                  "CREATE TABLE IF NOT EXISTS pop_checked (\n"
                                  "    account TEXT PRIMARY KEY\n"
                                  ");\n"
                                  "-- Changes made to mail, so they can be listed and undone: a row per\n"
                                  "-- action, and a `changed` row per message. Nothing a message says is kept\n"
                                  "-- here: it's looked up in the cache to show.\n"
                                  "CREATE TABLE IF NOT EXISTS changes (\n"
                                  "    id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
                                  "    at INTEGER NOT NULL,\n"
                                  "    who TEXT NOT NULL DEFAULT '',\n"
                                  "    kind TEXT NOT NULL,\n"
                                  "    tag TEXT NOT NULL DEFAULT '',\n"
                                  "    turned_on INTEGER NOT NULL DEFAULT 0,\n"
                                  "    undone INTEGER NOT NULL DEFAULT 0\n"
                                  ");\n"
                                  "CREATE TABLE IF NOT EXISTS changed (\n"
                                  "    change_id INTEGER NOT NULL,\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    folder TEXT NOT NULL,\n"
                                  "    uidvalidity INTEGER NOT NULL,\n"
                                  "    uid INTEGER NOT NULL,\n"
                                  "    message_id TEXT NOT NULL,\n"
                                  "    had INTEGER NOT NULL DEFAULT 0,\n"
                                  "    moved_to TEXT NOT NULL DEFAULT '',\n"
                                  "    new_uid INTEGER NOT NULL DEFAULT 0,\n"
                                  "    moved_uidvalidity INTEGER NOT NULL DEFAULT 0,\n"
                                  "    moved_floor INTEGER NOT NULL DEFAULT 0,\n"
                                  "    size INTEGER NOT NULL DEFAULT 0\n"
                                  ");\n"
                                  "CREATE INDEX IF NOT EXISTS changed_by_change ON changed(change_id);\n"
                                  "-- The last UID each folder kept here has given: never given again, so a\n"
                                  "-- UID held (a change, an agent's id, a question) can't come to mean\n"
                                  "-- another message.\n"
                                  "CREATE TABLE IF NOT EXISTS local_uids (\n"
                                  "    account TEXT NOT NULL,\n"
                                  "    folder TEXT NOT NULL,\n"
                                  "    last INTEGER NOT NULL,\n"
                                  "    PRIMARY KEY (account, folder)\n"
                                  ");\n"
                                  "CREATE TABLE IF NOT EXISTS addresses (\n"
                                  "    addr TEXT PRIMARY KEY,\n"
                                  "    name TEXT NOT NULL,\n"
                                  "    used INTEGER NOT NULL DEFAULT 0,\n"
                                  "    last INTEGER NOT NULL DEFAULT 0\n"
                                  ");\n";

#define STORE_MESSAGE_COLUMNS                                                                                      \
    "folder, uid, message_id, in_reply_to, refs, date, from_name, from_addr, to_list, cc_list, subject, "         \
    "attachments, seen, flagged, answered, draft, size, preview, tags"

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

// ---- SQL ----------------------------------------------------------------------------------------
//
// A statement's values, as rusqlite's params![] binds them: text, a number (bools as 0 and 1), null,
// bytes.

enum store_kind : uint8_t {
    store_kind_text,
    store_kind_int,
    store_kind_null,
    store_kind_blob,
};

struct store_value {
    str s;
    int64_t i;
    enum store_kind kind;
};

#define STORE_T(x) ((struct store_value){.kind = store_kind_text, .s = (x)})
#define STORE_I(x) ((struct store_value){.kind = store_kind_int, .i = (int64_t)(x)})
#define STORE_NULL ((struct store_value){.kind = store_kind_null})
#define STORE_B(x) ((struct store_value){.kind = store_kind_blob, .s = (x)})
// A value, or null when there's none (Option<&str>).
#define STORE_OPT(p) ((p) != nullptr ? STORE_T(*(p)) : STORE_NULL)
#define STORE_ARGS(...)                                                                                            \
    (const struct store_value[]){__VA_ARGS__},                                                                    \
        sizeof((const struct store_value[]){__VA_ARGS__}) / sizeof(struct store_value)
#define STORE_NONE nullptr, 0

STATUS static enum status store_failed(struct tmail_store *s, int rc, struct tmail_err *err) {
    tmail_fail(err, tmail_class_number(tmail_class_store, rc), "%s", sqlite3_errmsg(s->db));
    return status_failed;
}

STATUS static enum status store_batch(struct tmail_store *s, const char *sql, struct tmail_err *err) {
    int rc = sqlite3_exec(s->db, sql, nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK) {
        return store_failed(s, rc, err);
    }
    return status_ok;
}

STATUS static enum status store_prepare(struct tmail_store *s, str sql, sqlite3_stmt **st, struct tmail_err *err) {
    *st = nullptr;
    int rc = sqlite3_prepare_v2(s->db, sql.ptr, (int)sql.len, st, nullptr);
    if (rc != SQLITE_OK) {
        return store_failed(s, rc, err);
    }
    return status_ok;
}

// Binds values to st, from the start (after a reset when it ran before).
STATUS static enum status store_bind(struct tmail_store *s, sqlite3_stmt *st, const struct store_value *values,
                                     size_t n, struct tmail_err *err) {
    sqlite3_reset(st);
    for (size_t k = 0; k < n; k++) {
        int i = (int)k + 1;
        const struct store_value *v = &values[k];
        int rc = SQLITE_OK;
        switch (v->kind) {
        case store_kind_text:
            rc = v->s.len == 0 ? sqlite3_bind_text(st, i, "", 0, SQLITE_STATIC)
                               : sqlite3_bind_text64(st, i, v->s.ptr, v->s.len, SQLITE_STATIC, SQLITE_UTF8);
            break;
        case store_kind_int:
            rc = sqlite3_bind_int64(st, i, v->i);
            break;
        case store_kind_null:
            rc = sqlite3_bind_null(st, i);
            break;
        case store_kind_blob:
            rc = v->s.len == 0 ? sqlite3_bind_zeroblob(st, i, 0)
                               : sqlite3_bind_blob64(st, i, v->s.ptr, v->s.len, SQLITE_STATIC);
            break;
        }
        if (rc != SQLITE_OK) {
            return store_failed(s, rc, err);
        }
    }
    return status_ok;
}

// The next row: *row false at the end.
STATUS static enum status store_next(struct tmail_store *s, sqlite3_stmt *st, bool *row, struct tmail_err *err) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        *row = true;
        return status_ok;
    }
    *row = false;
    if (rc == SQLITE_DONE) {
        return status_ok;
    }
    return store_failed(s, rc, err);
}

// Runs a prepared statement that answers no rows, with these values (rusqlite's execute).
STATUS static enum status store_run(struct tmail_store *s, sqlite3_stmt *st, const struct store_value *values,
                                    size_t n, struct tmail_err *err) {
    if (store_bind(s, st, values, n, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    if (store_next(s, st, &row, err) != status_ok) {
        return status_failed;
    }
    if (row) {
        tmail_fail(err, TMAIL_CLASS(store), "Execute returned results - did you mean to call query?");
        return status_failed;
    }
    return status_ok;
}

// Prepares sql and runs it once.
STATUS static enum status store_exec(struct tmail_store *s, str sql, const struct store_value *values, size_t n,
                                     struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    if (store_prepare(s, sql, &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = store_run(s, st, values, n, err);
    sqlite3_finalize(st);
    return result;
}

// Prepares sql with these values, to step through its rows.
STATUS static enum status store_query(struct tmail_store *s, str sql, const struct store_value *values, size_t n,
                                      sqlite3_stmt **st, struct tmail_err *err) {
    if (store_prepare(s, sql, st, err) != status_ok) {
        return status_failed;
    }
    if (store_bind(s, *st, values, n, err) != status_ok) {
        sqlite3_finalize(*st);
        *st = nullptr;
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status store_begin(struct tmail_store *s, struct tmail_err *err) {
    return store_batch(s, "BEGIN DEFERRED", err);
}

STATUS static enum status store_commit(struct tmail_store *s, struct tmail_err *err) {
    return store_batch(s, "COMMIT", err);
}

// What a transaction dropped without its commit does.
static void store_rollback(struct tmail_store *s) {
    (void)sqlite3_exec(s->db, "ROLLBACK", nullptr, nullptr, nullptr);
}

// ---- columns, read as rusqlite's FromSql reads them ---------------------------------------------

static const char *store_type_name(int type) {
    switch (type) {
    case SQLITE_INTEGER:
        return "Integer";
    case SQLITE_FLOAT:
        return "Real";
    case SQLITE_TEXT:
        return "Text";
    case SQLITE_BLOB:
        return "Blob";
    default:
        return "Null";
    }
}

STATUS static enum status store_wrong_type(sqlite3_stmt *st, int i, struct tmail_err *err) {
    const char *name = sqlite3_column_name(st, i);
    tmail_fail(err, TMAIL_CLASS(store), "Invalid column type %s at index: %d, name: %s",
               store_type_name(sqlite3_column_type(st, i)), i, name != nullptr ? name : "");
    return status_failed;
}

static str store_column_str(sqlite3_stmt *st, int i) {
    const char *p = (const char *)sqlite3_column_text(st, i);
    int n = sqlite3_column_bytes(st, i);
    return p == nullptr ? STR("") : (str){p, (size_t)n};
}

// Text, appended.
STATUS static enum status store_text(sqlite3_stmt *st, int i, struct buf *out, struct tmail_err *err) {
    if (sqlite3_column_type(st, i) != SQLITE_TEXT) {
        return store_wrong_type(st, i, err);
    }
    buf_put(out, store_column_str(st, i));
    return status_ok;
}

// Text cleaned on one line, at most max characters, appended: read back cleaned, since the file
// could have been changed.
STATUS static enum status store_one(sqlite3_stmt *st, int i, size_t max, struct buf *out, struct tmail_err *err) {
    if (sqlite3_column_type(st, i) != SQLITE_TEXT) {
        return store_wrong_type(st, i, err);
    }
    tmail_one_line(store_column_str(st, i), max, out);
    return status_ok;
}

// Text or null (Option<String>), appended; *has false for null.
STATUS static enum status store_opt_text(sqlite3_stmt *st, int i, struct buf *out, bool *has,
                                         struct tmail_err *err) {
    *has = false;
    if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        return status_ok;
    }
    *has = true;
    return store_text(st, i, out, err);
}

STATUS static enum status store_i64(sqlite3_stmt *st, int i, int64_t *out, struct tmail_err *err) {
    if (sqlite3_column_type(st, i) != SQLITE_INTEGER) {
        return store_wrong_type(st, i, err);
    }
    *out = sqlite3_column_int64(st, i);
    return status_ok;
}

STATUS static enum status store_u32(sqlite3_stmt *st, int i, uint32_t *out, struct tmail_err *err) {
    int64_t v = 0;
    if (store_i64(st, i, &v, err) != status_ok) {
        return status_failed;
    }
    if (v < 0 || v > UINT32_MAX) {
        tmail_fail(err, TMAIL_CLASS(store), "Integer %" PRId64 " out of range at index %d", v, i);
        return status_failed;
    }
    *out = (uint32_t)v;
    return status_ok;
}

STATUS static enum status store_bool(sqlite3_stmt *st, int i, bool *out, struct tmail_err *err) {
    int64_t v = 0;
    if (store_i64(st, i, &v, err) != status_ok) {
        return status_failed;
    }
    *out = v != 0;
    return status_ok;
}

// A query's one number (COUNT, EXISTS, MAX), from its one row.
STATUS static enum status store_one_number(struct tmail_store *s, str sql, const struct store_value *values,
                                           size_t n, int64_t *out, struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    if (store_query(s, sql, values, n, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && !row) {
        tmail_fail(err, TMAIL_CLASS(store), "Query returned no rows");
        result = status_failed;
    }
    if (result == status_ok) {
        result = store_i64(st, 0, out, err);
    }
    sqlite3_finalize(st);
    return result;
}

STATUS static enum status store_one_u32(struct tmail_store *s, str sql, const struct store_value *values, size_t n,
                                        uint32_t *out, struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    if (store_query(s, sql, values, n, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && !row) {
        tmail_fail(err, TMAIL_CLASS(store), "Query returned no rows");
        result = status_failed;
    }
    if (result == status_ok) {
        result = store_u32(st, 0, out, err);
    }
    sqlite3_finalize(st);
    return result;
}

// A message from a row of STORE_MESSAGE_COLUMNS. out is initialized here, and owns nothing on
// failure.
STATUS static enum status store_message_row(sqlite3_stmt *st, struct tmail_message *out, struct allocator *a,
                                            struct tmail_err *err) {
    store_message_init(out, a);
    struct tmail_summary *m = &out->summary;
    struct buf tags;
    buf_init(&tags, alloc_heap());
    bool ok = store_text(st, 0, &out->folder, err) == status_ok && store_u32(st, 1, &out->uid, err) == status_ok &&
              store_one(st, 2, 300, &m->message_id, err) == status_ok &&
              store_one(st, 3, 300, &m->in_reply_to, err) == status_ok &&
              store_one(st, 4, 20'000, &m->references, err) == status_ok &&
              store_i64(st, 5, &m->date, err) == status_ok &&
              store_one(st, 6, TMAIL_MAX_NAME, &m->from.name, err) == status_ok &&
              store_one(st, 7, TMAIL_MAX_NAME, &m->from.addr, err) == status_ok &&
              store_one(st, 8, TMAIL_MAX_ADDRESSES, &m->to, err) == status_ok &&
              store_one(st, 9, TMAIL_MAX_ADDRESSES, &m->cc, err) == status_ok &&
              store_one(st, 10, TMAIL_MAX_SUBJECT, &m->subject, err) == status_ok &&
              store_bool(st, 11, &m->attachments, err) == status_ok &&
              store_bool(st, 12, &out->flags.seen, err) == status_ok &&
              store_bool(st, 13, &out->flags.flagged, err) == status_ok &&
              store_bool(st, 14, &out->flags.answered, err) == status_ok &&
              store_bool(st, 15, &out->flags.draft, err) == status_ok &&
              store_text(st, 18, &tags, err) == status_ok && store_u32(st, 16, &out->size, err) == status_ok &&
              store_one(st, 17, 300, &out->preview, err) == status_ok;
    if (ok) {
        tmail_tags_from_stored(buf_str(&tags), &out->flags.tags);
    }
    buf_drop(&tags);
    if (!ok) {
        tmail_message_drop(out);
        return status_failed;
    }
    return status_ok;
}

// Every row of st as a message, added to out.
STATUS static enum status store_message_rows(struct tmail_store *s, sqlite3_stmt *st, struct tmail_messages *out,
                                             struct allocator *a, struct tmail_err *err) {
    for (;;) {
        bool row = false;
        if (store_next(s, st, &row, err) != status_ok) {
            return status_failed;
        }
        if (!row) {
            return status_ok;
        }
        struct tmail_message m;
        if (store_message_row(st, &m, a, err) != status_ok) {
            return status_failed;
        }
        *DECL_PUSH(*out, a) = m;
    }
}

// The rows of sql, as messages, into out (emptied first; on failure empty).
STATUS static enum status store_messages_of(struct tmail_store *s, str sql, const struct store_value *values,
                                            size_t n, struct tmail_messages *out, struct allocator *a,
                                            struct tmail_err *err) {
    tmail_messages_drop(out);
    sqlite3_stmt *st = nullptr;
    if (store_query(s, sql, values, n, &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = store_message_rows(s, st, out, a, err);
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_messages_drop(out);
    }
    return result;
}

// The rows of sql, as text, into out (emptied first).
STATUS static enum status store_texts_of(struct tmail_store *s, str sql, const struct store_value *values, size_t n,
                                         struct tmail_bufs *out, struct allocator *a, struct tmail_err *err) {
    tmail_bufs_drop(out);
    sqlite3_stmt *st = nullptr;
    if (store_query(s, sql, values, n, &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    for (;;) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        struct buf *b = DECL_PUSH(*out, a);
        buf_init(b, out->a);
        result = store_text(st, 0, b, err);
        if (result != status_ok) {
            break;
        }
    }
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_bufs_drop(out);
    }
    return result;
}

// Writes deleted pages out of the journal, so removed mail is gone from the file.
static void store_scrub(struct tmail_store *s) {
    (void)sqlite3_exec(s->db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
}

static int64_t store_now(void) {
    int64_t ms = platform_unix_ms();
    return ms >= 0 ? ms / 1000 : -((-ms + 999) / 1000);
}

// ---- opening ------------------------------------------------------------------------------------

STATUS enum status tmail_store_migrate(struct tmail_store *s, struct tmail_err *err) {
    int64_t tagged = 0;
    if (store_one_number(s, STR("SELECT COUNT(*) FROM pragma_table_info('messages') WHERE name = 'tags'"),
                         STORE_NONE, &tagged, err) != status_ok) {
        return status_failed;
    }
    if (tagged == 0 &&
        store_batch(s, "ALTER TABLE messages ADD COLUMN tags TEXT NOT NULL DEFAULT '';", err) != status_ok) {
        return status_failed;
    }
    static const char *const columns[] = {"moved_uidvalidity", "moved_floor", "size"};
    for (size_t i = 0; i < sizeof columns / sizeof columns[0]; i++) {
        int64_t there = 0;
        if (store_one_number(s, STR("SELECT COUNT(*) FROM pragma_table_info('changed') WHERE name = ?1"),
                             STORE_ARGS(STORE_T(str_from(columns[i]))), &there, err) != status_ok) {
            return status_failed;
        }
        if (there == 0) {
            struct buf sql;
            buf_init(&sql, alloc_heap());
            buf_format(&sql, "ALTER TABLE changed ADD COLUMN %s INTEGER NOT NULL DEFAULT 0;", columns[i]);
            buf_put_byte(&sql, 0);
            enum status added = store_batch(s, sql.ptr, err);
            buf_drop(&sql);
            if (added != status_ok) {
                return status_failed;
            }
        }
    }
    return status_ok;
}

STATUS static enum status store_prune_changes(struct tmail_store *s, struct tmail_err *err);

STATUS enum status tmail_store_open(str path, struct tmail_store *out, struct tmail_err *err) {
    *out = (struct tmail_store){0};
    sqlite_world_memory();
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_shown(path, &shown);
    // Made here readable by its owner alone, so SQLite's journal files, which take the
    // database's permissions, are too. One already there is left as it is.
    struct platform_file file;
    struct error ignored;
    if (platform_file_open(path, platform_open_private, &file, &ignored) == status_ok) {
        platform_file_close(&file);
    }
    struct buf zpath;
    buf_init(&zpath, alloc_heap());
    buf_put(&zpath, path);
    buf_put_byte(&zpath, 0);
    // rusqlite's flags, and not through a link: the cache is the file in the data folder.
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI |
                SQLITE_OPEN_EXRESCODE | SQLITE_OPEN_NOFOLLOW;
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(zpath.ptr, &db, flags, nullptr);
    enum status result = status_ok;
    if (rc != SQLITE_OK) {
        if (db == nullptr) {
            tmail_fail(err, tmail_class_number(tmail_class_store, rc), "cannot open %.*s: %.*s", (int)shown.len,
                       shown.ptr, (int)path.len, path.ptr);
        } else if ((rc & 0xff) == SQLITE_CANTOPEN) {
            tmail_fail(err, tmail_class_number(tmail_class_store, rc), "cannot open %.*s: %s: %.*s", (int)shown.len,
                       shown.ptr, sqlite3_errmsg(db), (int)path.len, path.ptr);
        } else {
            tmail_fail(err, tmail_class_number(tmail_class_store, rc), "cannot open %.*s: %s", (int)shown.len,
                       shown.ptr, sqlite3_errmsg(db));
        }
        sqlite3_close(db);
        result = status_failed;
    }
    if (result == status_ok) {
        out->db = db;
        rc = sqlite3_busy_timeout(db, 5000);
        if (rc != SQLITE_OK) {
            tmail_fail(err, tmail_class_number(tmail_class_store, rc), "cannot open %.*s: %s", (int)shown.len,
                       shown.ptr, sqlite3_errmsg(db));
            result = status_failed;
        }
    }
    // Deleted rows (a message deleted) are overwritten, not left readable in the file's free
    // pages; under WAL once checkpointed, which removals do.
    if (result == status_ok) {
        result = store_batch(out, "PRAGMA journal_mode = WAL; PRAGMA secure_delete = ON;", err);
    }
    if (result == status_ok &&
        (store_batch(out, tmail_store_schema, err) != status_ok || tmail_store_migrate(out, err) != status_ok)) {
        struct tmail_err cause = *err;
        tmail_fail(err, cause.class, "cannot set up %.*s: %s", (int)shown.len, shown.ptr, cause.e.text);
        result = status_failed;
    }
    if (result == status_ok) {
        result = store_prune_changes(out, err);
    }
    if (result != status_ok) {
        tmail_store_close(out);
    }
    buf_drop(&zpath);
    buf_drop(&shown);
    return result;
}

void tmail_store_in_memory(struct tmail_store *out) {
    sqlite_world_memory();
    *out = (struct tmail_store){0};
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI |
                SQLITE_OPEN_EXRESCODE;
    if (sqlite3_open_v2(":memory:", &out->db, flags, nullptr) != SQLITE_OK) {
        fault("SQLite opens in memory");
    }
    (void)sqlite3_busy_timeout(out->db, 5000);
    struct tmail_err err;
    if (store_batch(out, tmail_store_schema, &err) != status_ok) {
        fault("the schema is valid: %s", err.e.text);
    }
}

void tmail_store_close(struct tmail_store *s) {
    if (s->db != nullptr) {
        sqlite3_close(s->db);
    }
    s->db = nullptr;
}

// ---- folders ------------------------------------------------------------------------------------

STATUS enum status tmail_store_folders(struct tmail_store *s, str account, struct tmail_folders *out,
                                       struct allocator *a, struct tmail_err *err) {
    tmail_folders_drop(out);
    sqlite3_stmt *st = nullptr;
    if (store_query(s,
                    STR("SELECT name, shown, delimiter, role, selectable, unread, total FROM folders\n"
                        "             WHERE account = ?1"),
                    STORE_ARGS(STORE_T(account)), &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    struct buf role;
    buf_init(&role, alloc_heap());
    for (;;) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        struct tmail_folder *f = DECL_PUSH(*out, a);
        tmail_folder_init(f, out->a);
        buf_clear(&role);
        bool has_role = false;
        bool ok = store_text(st, 0, &f->name, err) == status_ok && store_one(st, 1, 200, &f->shown, err) == status_ok &&
                  store_opt_text(st, 2, &f->delimiter, &f->has_delimiter, err) == status_ok &&
                  store_opt_text(st, 3, &role, &has_role, err) == status_ok &&
                  store_bool(st, 4, &f->selectable, err) == status_ok &&
                  store_u32(st, 5, &f->unread, err) == status_ok && store_u32(st, 6, &f->total, err) == status_ok;
        if (!ok) {
            result = status_failed;
            break;
        }
        f->role = has_role ? tmail_folder_role_parse(buf_str(&role)) : tmail_folder_none;
    }
    buf_drop(&role);
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_folders_drop(out);
        return status_failed;
    }
    tmail_sort_folders(out->items, out->len);
    return status_ok;
}

STATUS enum status tmail_store_set_folders(struct tmail_store *s, str account, const struct tmail_folder *folders,
                                           size_t n, struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    struct tmail_bufs old = {0};
    bool removed = false;
    sqlite3_stmt *put = nullptr;
    enum status result = store_texts_of(s, STR("SELECT name FROM folders WHERE account = ?1"),
                                        STORE_ARGS(STORE_T(account)), &old, alloc_heap(), err);
    for (size_t i = 0; result == status_ok && i < old.len; i++) {
        str name = buf_str(&old.items[i]);
        bool kept = false;
        for (size_t k = 0; k < n && !kept; k++) {
            kept = str_eq(buf_str(&folders[k].name), name);
        }
        if (kept) {
            continue;
        }
        static const char *const gone[] = {
            "DELETE FROM folders WHERE account = ?1 AND name = ?2",
            "DELETE FROM messages WHERE account = ?1 AND folder = ?2",
            "DELETE FROM bodies WHERE account = ?1 AND folder = ?2",
        };
        for (size_t t = 0; result == status_ok && t < sizeof gone / sizeof gone[0]; t++) {
            result = store_exec(s, str_from(gone[t]), STORE_ARGS(STORE_T(account), STORE_T(name)), err);
        }
        removed = true;
    }
    if (result == status_ok) {
        result = store_prepare(s,
                               STR("INSERT INTO folders (account, name, shown, delimiter, role, selectable)\n"
                                   "                 VALUES (?1, ?2, ?3, ?4, ?5, ?6)\n"
                                   "                 ON CONFLICT(account, name) DO UPDATE SET shown = excluded.shown,\n"
                                   "                     delimiter = excluded.delimiter, role = excluded.role,\n"
                                   "                     selectable = excluded.selectable"),
                               &put, err);
    }
    for (size_t i = 0; result == status_ok && i < n; i++) {
        const struct tmail_folder *f = &folders[i];
        str delimiter = buf_str(&f->delimiter);
        str role = tmail_folder_role_name(f->role);
        result = store_run(s, put,
                           STORE_ARGS(STORE_T(account), STORE_T(buf_str(&f->name)), STORE_T(buf_str(&f->shown)),
                                      f->has_delimiter ? STORE_T(delimiter) : STORE_NULL,
                                      f->role != tmail_folder_none ? STORE_T(role) : STORE_NULL,
                                      STORE_I(f->selectable)),
                           err);
    }
    sqlite3_finalize(put);
    tmail_bufs_drop(&old);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
        return status_failed;
    }
    if (removed) {
        store_scrub(s);
    }
    return status_ok;
}

STATUS enum status tmail_store_set_counts(struct tmail_store *s, str account, str folder, uint32_t unread,
                                          uint32_t total, struct tmail_err *err) {
    return store_exec(s, STR("UPDATE folders SET unread = ?3, total = ?4 WHERE account = ?1 AND name = ?2"),
                      STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(unread), STORE_I(total)), err);
}

STATUS enum status tmail_store_count(struct tmail_store *s, str account, str folder, uint32_t *unread,
                                     uint32_t *total, struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    if (store_query(s,
                    STR("SELECT COALESCE(SUM(seen = 0), 0), COUNT(*) FROM messages\n"
                        "             WHERE account = ?1 AND folder = ?2"),
                    STORE_ARGS(STORE_T(account), STORE_T(folder)), &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && !row) {
        tmail_fail(err, TMAIL_CLASS(store), "Query returned no rows");
        result = status_failed;
    }
    if (result == status_ok && (store_u32(st, 0, unread, err) != status_ok || store_u32(st, 1, total, err) != status_ok)) {
        result = status_failed;
    }
    sqlite3_finalize(st);
    return result;
}

STATUS enum status tmail_store_known(struct tmail_store *s, str account, str folder, struct tmail_known *out,
                                     struct tmail_err *err) {
    *out = (struct tmail_known){0};
    sqlite3_stmt *st = nullptr;
    if (store_query(s, STR("SELECT uidvalidity, low, high FROM folders WHERE account = ?1 AND name = ?2"),
                    STORE_ARGS(STORE_T(account), STORE_T(folder)), &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && row) {
        struct tmail_known k = {0};
        if (store_u32(st, 0, &k.uidvalidity, err) != status_ok || store_u32(st, 1, &k.low, err) != status_ok ||
            store_u32(st, 2, &k.high, err) != status_ok) {
            result = status_failed;
        } else {
            *out = k;
        }
    }
    sqlite3_finalize(st);
    return result;
}

STATUS enum status tmail_store_set_known(struct tmail_store *s, str account, str folder, struct tmail_known known,
                                         struct tmail_err *err) {
    return store_exec(s,
                      STR("UPDATE folders SET uidvalidity = ?3, low = ?4, high = ?5\n"
                          "             WHERE account = ?1 AND name = ?2"),
                      STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(known.uidvalidity), STORE_I(known.low),
                                 STORE_I(known.high)),
                      err);
}

STATUS enum status tmail_store_reset_folder(struct tmail_store *s, str account, str folder, struct tmail_err *err) {
    if (store_exec(s, STR("DELETE FROM messages WHERE account = ?1 AND folder = ?2"),
                   STORE_ARGS(STORE_T(account), STORE_T(folder)), err) != status_ok ||
        store_exec(s, STR("DELETE FROM bodies WHERE account = ?1 AND folder = ?2"),
                   STORE_ARGS(STORE_T(account), STORE_T(folder)), err) != status_ok ||
        store_exec(s,
                   STR("UPDATE folders SET uidvalidity = 0, low = 0, high = 0\n"
                       "             WHERE account = ?1 AND name = ?2"),
                   STORE_ARGS(STORE_T(account), STORE_T(folder)), err) != status_ok) {
        return status_failed;
    }
    store_scrub(s);
    return status_ok;
}

// ---- messages -----------------------------------------------------------------------------------

STATUS enum status tmail_store_messages(struct tmail_store *s, str account, str folder, size_t limit,
                                        struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    return store_messages_of(s,
                             STR("SELECT " STORE_MESSAGE_COLUMNS
                                 " FROM messages WHERE account = ?1 AND folder = ?2\n"
                                 "             ORDER BY date DESC, uid DESC LIMIT ?3"),
                             STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(limit)), out, a, err);
}

// The first row's message, if there is one.
STATUS static enum status store_message_of(struct tmail_store *s, str sql, const struct store_value *values,
                                           size_t n, struct tmail_message *out, bool *found, struct allocator *a,
                                           struct tmail_err *err) {
    *found = false;
    sqlite3_stmt *st = nullptr;
    if (store_query(s, sql, values, n, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && row) {
        result = store_message_row(st, out, a, err);
        *found = result == status_ok;
    }
    sqlite3_finalize(st);
    return result;
}

STATUS enum status tmail_store_message(struct tmail_store *s, str account, str folder, uint32_t uid,
                                       struct tmail_message *out, bool *found, struct allocator *a,
                                       struct tmail_err *err) {
    return store_message_of(s,
                            STR("SELECT " STORE_MESSAGE_COLUMNS " FROM messages\n"
                                "                     WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                            STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uid)), out, found, a, err);
}

STATUS enum status tmail_store_search(struct tmail_store *s, str account, const str *folder, str query, size_t limit,
                                      struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    return tmail_store_find(s, account, folder, &query, (struct tmail_narrow){0}, limit, out, a, err);
}

// text with \, % and _ escaped for LIKE ... ESCAPE '\', appended.
static void store_like_escaped(str text, struct buf *out) {
    for (size_t i = 0; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '\\' || c == '%' || c == '_') {
            buf_put_byte(out, '\\');
        }
        buf_put_byte(out, c);
    }
}

// The next word of text from *at (split_whitespace); false when there are no more.
static bool store_next_word(str text, size_t *at, str *word) {
    size_t i = *at;
    while (i < text.len) {
        size_t next = i;
        if (!tmail_is_whitespace(tmail_utf8_next(text, &next))) {
            break;
        }
        i = next;
    }
    if (i >= text.len) {
        *at = i;
        return false;
    }
    size_t end = i;
    while (end < text.len) {
        size_t next = end;
        if (tmail_is_whitespace(tmail_utf8_next(text, &next))) {
            break;
        }
        end = next;
    }
    *word = str_slice(text, i, end - i);
    *at = end;
    return true;
}

STATUS enum status tmail_store_find(struct tmail_store *s, str account, const str *folder, const str *query,
                                    struct tmail_narrow narrow, size_t limit, struct tmail_messages *out,
                                    struct allocator *a, struct tmail_err *err) {
    tmail_messages_drop(out);
    // At most 8 words; each a value, after the account, the folder and the date.
    enum { STORE_MAX_WORDS = 8 };
    struct buf words[STORE_MAX_WORDS];
    struct buf tagged[STORE_MAX_WORDS];
    size_t word_count = 0;
    size_t tag_count = 0;
    str text = query != nullptr ? *query : STR("");
    size_t at = 0;
    str w;
    for (size_t taken = 0; taken < STORE_MAX_WORDS && store_next_word(text, &at, &w); taken++) {
        buf_init(&tagged[tag_count], alloc_heap());
        if (tmail_tag_searched(w, &tagged[tag_count])) {
            tag_count++;
            continue;
        }
        buf_drop(&tagged[tag_count]);
        struct buf *word = &words[word_count++];
        buf_init(word, alloc_heap());
        buf_put_byte(word, '%');
        store_like_escaped(w, word);
        buf_put_byte(word, '%');
    }
    enum status result = status_ok;
    if (query == nullptr || word_count > 0 || tag_count > 0) {
        struct store_value values[3 + 2 * STORE_MAX_WORDS];
        size_t n = 0;
        struct buf sql;
        buf_init(&sql, alloc_heap());
        buf_put(&sql, STR("SELECT " STORE_MESSAGE_COLUMNS " FROM messages WHERE account = ?1"));
        values[n++] = STORE_T(account);
        if (folder != nullptr) {
            values[n++] = STORE_T(*folder);
            buf_format(&sql, " AND folder = ?%zu", n);
        }
        if (narrow.has_until) {
            values[n++] = STORE_I(narrow.until);
            buf_format(&sql, " AND date <= ?%zu", n);
        }
        if (narrow.unread_only) {
            buf_put(&sql, STR(" AND seen = 0"));
        }
        if (narrow.starred_only) {
            buf_put(&sql, STR(" AND flagged != 0"));
        }
        for (size_t i = 0; i < tag_count; i++) {
            values[n++] = STORE_T(buf_str(&tagged[i]));
            buf_format(&sql, " AND instr(' ' || tags || ' ', ' ' || ?%zu || ' ') > 0", n);
        }
        for (size_t i = 0; i < word_count; i++) {
            values[n++] = STORE_T(buf_str(&words[i]));
            buf_format(&sql,
                       " AND (subject LIKE ?%zu ESCAPE '\\' OR from_name LIKE ?%zu ESCAPE '\\'\n"
                       "                   OR from_addr LIKE ?%zu ESCAPE '\\' OR to_list LIKE ?%zu ESCAPE '\\'\n"
                       "                   OR cc_list LIKE ?%zu ESCAPE '\\' OR preview LIKE ?%zu ESCAPE '\\')",
                       n, n, n, n, n, n);
        }
        buf_format(&sql, " ORDER BY date DESC, uid DESC LIMIT %zu", limit);
        result = store_messages_of(s, buf_str(&sql), values, n, out, a, err);
        buf_drop(&sql);
    }
    for (size_t i = 0; i < word_count; i++) {
        buf_drop(&words[i]);
    }
    for (size_t i = 0; i < tag_count; i++) {
        buf_drop(&tagged[i]);
    }
    return result;
}

STATUS enum status tmail_store_add_headers(struct tmail_store *s, str account, str folder,
                                           const struct tmail_header *headers, size_t n, struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    sqlite3_stmt *put = nullptr;
    enum status result = store_prepare(
        s,
        STR("INSERT INTO messages (account, folder, uid, message_id, in_reply_to, refs, date,\n"
            "                     from_name, from_addr, to_list, cc_list, subject, attachments, seen, flagged,\n"
            "                     answered, draft, size, tags)\n"
            "                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16,\n"
            "                     ?17, ?18, ?19)\n"
            "                 ON CONFLICT(account, folder, uid) DO UPDATE SET\n"
            "                     seen = excluded.seen, flagged = excluded.flagged,\n"
            "                     answered = excluded.answered, draft = excluded.draft,\n"
            "                     tags = excluded.tags"),
        &put, err);
    struct buf tags;
    buf_init(&tags, alloc_heap());
    for (size_t i = 0; result == status_ok && i < n; i++) {
        const struct tmail_header *h = &headers[i];
        const struct tmail_summary *m = &h->summary;
        buf_clear(&tags);
        tmail_tags_to_stored(&h->flags.tags, &tags);
        result = store_run(s, put,
                           STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(h->uid),
                                      STORE_T(buf_str(&m->message_id)), STORE_T(buf_str(&m->in_reply_to)),
                                      STORE_T(buf_str(&m->references)), STORE_I(m->date),
                                      STORE_T(buf_str(&m->from.name)), STORE_T(buf_str(&m->from.addr)),
                                      STORE_T(buf_str(&m->to)), STORE_T(buf_str(&m->cc)),
                                      STORE_T(buf_str(&m->subject)), STORE_I(m->attachments),
                                      STORE_I(h->flags.seen), STORE_I(h->flags.flagged), STORE_I(h->flags.answered),
                                      STORE_I(h->flags.draft), STORE_I(h->size), STORE_T(buf_str(&tags))),
                           err);
    }
    buf_drop(&tags);
    sqlite3_finalize(put);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

STATUS enum status tmail_store_set_flags(struct tmail_store *s, str account, str folder,
                                         const struct tmail_uid_flags *flags, size_t n, struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    sqlite3_stmt *put = nullptr;
    enum status result = store_prepare(s,
                                       STR("UPDATE messages SET seen = ?4, flagged = ?5, answered = ?6, draft = ?7,\n"
                                           "                     tags = ?8\n"
                                           "                 WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                                       &put, err);
    struct buf tags;
    buf_init(&tags, alloc_heap());
    for (size_t i = 0; result == status_ok && i < n; i++) {
        const struct tmail_flags *f = &flags[i].flags;
        buf_clear(&tags);
        tmail_tags_to_stored(&f->tags, &tags);
        result = store_run(s, put,
                           STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(flags[i].uid), STORE_I(f->seen),
                                      STORE_I(f->flagged), STORE_I(f->answered), STORE_I(f->draft),
                                      STORE_T(buf_str(&tags))),
                           err);
    }
    buf_drop(&tags);
    sqlite3_finalize(put);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

static int store_compare_bufs(const void *a, const void *b) {
    return str_compare(buf_str((const struct buf *)a), buf_str((const struct buf *)b));
}

STATUS enum status tmail_store_all_tags(struct tmail_store *s, const str *accounts, size_t n,
                                        struct tmail_bufs *out, struct allocator *a, struct tmail_err *err) {
    tmail_bufs_drop(out);
    struct tmail_bufs all = {0};
    struct tmail_bufs rows = {0};
    struct tmail_bufs tags = {0};
    enum status result = status_ok;
    for (size_t i = 0; result == status_ok && i < n; i++) {
        result = store_texts_of(s, STR("SELECT DISTINCT tags FROM messages WHERE account = ?1 AND tags != '' LIMIT 5000"),
                                STORE_ARGS(STORE_T(accounts[i])), &rows, alloc_heap(), err);
        for (size_t r = 0; result == status_ok && r < rows.len; r++) {
            tmail_tags_from_stored(buf_str(&rows.items[r]), &tags);
            for (size_t t = 0; t < tags.len; t++) {
                tmail_bufs_push(&all, buf_str(&tags.items[t]), alloc_heap());
            }
        }
    }
    tmail_bufs_drop(&rows);
    tmail_bufs_drop(&tags);
    if (result == status_ok && all.len > 0) {
        qsort(all.items, all.len, sizeof all.items[0], store_compare_bufs);
        for (size_t i = 0; i < all.len && out->len < 500; i++) {
            if (i > 0 && str_eq(buf_str(&all.items[i]), buf_str(&all.items[i - 1]))) {
                continue;
            }
            tmail_bufs_push(out, buf_str(&all.items[i]), a);
        }
    }
    tmail_bufs_drop(&all);
    return result;
}

STATUS enum status tmail_store_uids(struct tmail_store *s, str account, str folder, uint32_t low, uint32_t high,
                                    struct tmail_u32s *out, struct allocator *a, struct tmail_err *err) {
    tmail_u32s_drop(out);
    sqlite3_stmt *st = nullptr;
    if (store_query(s, STR("SELECT uid FROM messages WHERE account = ?1 AND folder = ?2 AND uid BETWEEN ?3 AND ?4"),
                    STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(low), STORE_I(high)), &st,
                    err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    for (;;) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        uint32_t uid = 0;
        result = store_u32(st, 0, &uid, err);
        if (result != status_ok) {
            break;
        }
        *DECL_PUSH(*out, a) = uid;
    }
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_u32s_drop(out);
    }
    return result;
}

// Runs sql once for each uid, with the account, the folder and it, in one transaction.
STATUS static enum status store_each_uid(struct tmail_store *s, str sql, str account, str folder,
                                         const uint32_t *uids, size_t n, struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    if (store_prepare(s, sql, &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    for (size_t i = 0; result == status_ok && i < n; i++) {
        result = store_run(s, st, STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uids[i])), err);
    }
    sqlite3_finalize(st);
    return result;
}

STATUS enum status tmail_store_remove(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                      size_t n, struct tmail_err *err) {
    if (n == 0) {
        return status_ok;
    }
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    enum status result =
        store_each_uid(s, STR("DELETE FROM messages WHERE account = ?1 AND folder = ?2 AND uid = ?3"), account,
                       folder, uids, n, err);
    if (result == status_ok) {
        result = store_each_uid(s, STR("DELETE FROM bodies WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                                account, folder, uids, n, err);
    }
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
        return status_failed;
    }
    store_scrub(s);
    return status_ok;
}

STATUS enum status tmail_store_body(struct tmail_store *s, str account, str folder, uint32_t uid, struct buf *out,
                                    bool *found, struct tmail_err *err) {
    *found = false;
    sqlite3_stmt *st = nullptr;
    if (store_query(s, STR("SELECT raw FROM bodies WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                    STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uid)), &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && row) {
        if (sqlite3_column_type(st, 0) != SQLITE_BLOB) {
            result = store_wrong_type(st, 0, err);
        } else {
            const char *p = sqlite3_column_blob(st, 0);
            int len = sqlite3_column_bytes(st, 0);
            if (p != nullptr) {
                buf_put(out, (str){p, (size_t)len});
            }
            *found = true;
        }
    }
    sqlite3_finalize(st);
    return result;
}

STATUS static enum status store_keep_body(struct tmail_store *s, str account, str folder, uint32_t uid, str raw,
                                          struct tmail_err *err) {
    return store_exec(s, STR("INSERT OR REPLACE INTO bodies (account, folder, uid, raw) VALUES (?1, ?2, ?3, ?4)"),
                      STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uid), STORE_B(raw)), err);
}

STATUS enum status tmail_store_save_body(struct tmail_store *s, str account, str folder, uint32_t uid, str raw,
                                         struct tmail_err *err) {
    if (raw.len <= TMAIL_MAX_KEPT_BODY) {
        return store_keep_body(s, account, folder, uid, raw, err);
    }
    return status_ok;
}

STATUS enum status tmail_store_set_preview(struct tmail_store *s, str account, str folder, uint32_t uid,
                                           str preview, struct tmail_err *err) {
    struct buf one;
    buf_init(&one, alloc_heap());
    tmail_one_line(preview, 200, &one);
    enum status result =
        store_exec(s, STR("UPDATE messages SET preview = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                   STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uid), STORE_T(buf_str(&one))), err);
    buf_drop(&one);
    return result;
}

// ---- folders kept here --------------------------------------------------------------------------

STATUS enum status tmail_store_add_local(struct tmail_store *s, str account, str folder, str raw,
                                         const struct tmail_flags *flags, const str *pop_id, uint32_t *uid,
                                         struct tmail_err *err) {
    // Seen first: a message that can't be kept is never downloaded again and again.
    if (pop_id != nullptr && tmail_store_pop_skip(s, account, *pop_id, err) != status_ok) {
        return status_failed;
    }
    // Past every UID the folder has given, not only those it has now: a freed UID given to the
    // next message would make what held it (a change to undo, an agent's id, a question asked)
    // act on that one.
    if (store_one_u32(s,
                      STR("SELECT MAX(\n"
                          "                 COALESCE((SELECT MAX(uid) FROM messages WHERE account = ?1 AND folder = ?2), 0),\n"
                          "                 COALESCE((SELECT last FROM local_uids WHERE account = ?1 AND folder = ?2), 0)\n"
                          "             ) + 1"),
                      STORE_ARGS(STORE_T(account), STORE_T(folder)), uid, err) != status_ok ||
        store_exec(s,
                   STR("INSERT INTO local_uids (account, folder, last) VALUES (?1, ?2, ?3)\n"
                       "             ON CONFLICT (account, folder) DO UPDATE SET last = excluded.last"),
                   STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(*uid)), err) != status_ok) {
        return status_failed;
    }
    struct tmail_header header = {.flags = *flags, .uid = *uid, .size = (uint32_t)raw.len};
    tmail_summarize(raw, &header.summary, alloc_heap());
    enum status result = tmail_store_add_headers(s, account, folder, &header, 1, err);
    tmail_summary_drop(&header.summary);
    if (result == status_ok) {
        result = store_exec(s, STR("UPDATE messages SET pop_id = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                            STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(*uid), STORE_OPT(pop_id)), err);
    }
    // The only copy: kept whatever its size.
    if (result == status_ok) {
        result = store_keep_body(s, account, folder, *uid, raw, err);
    }
    return result;
}

STATUS enum status tmail_store_move_local(struct tmail_store *s, str account, str from, const uint32_t *uids,
                                          size_t n, str to, struct tmail_moves *out, struct allocator *a,
                                          struct tmail_err *err) {
    tmail_moves_drop(out);
    enum status result = status_ok;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    struct buf pop_id;
    buf_init(&pop_id, alloc_heap());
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
        sqlite3_stmt *st = nullptr;
        bool has_pop_id = false;
        buf_clear(&pop_id);
        result = store_query(s, STR("SELECT pop_id FROM messages WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                             STORE_ARGS(STORE_T(account), STORE_T(from), STORE_I(uids[i])), &st, err);
        if (result == status_ok) {
            bool row = false;
            result = store_next(s, st, &row, err);
            if (result == status_ok && !row) {
                tmail_fail(err, TMAIL_CLASS(store), "Query returned no rows");
                result = status_failed;
            }
            if (result == status_ok) {
                result = store_opt_text(st, 0, &pop_id, &has_pop_id, err);
            }
            sqlite3_finalize(st);
        }
        uint32_t new_uid = 0;
        if (result == status_ok) {
            result = tmail_store_add_local(s, account, to, buf_str(&raw), &message.flags, nullptr, &new_uid, err);
        }
        tmail_message_drop(&message);
        if (result == status_ok) {
            str id = buf_str(&pop_id);
            result =
                store_exec(s, STR("UPDATE messages SET pop_id = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3"),
                           STORE_ARGS(STORE_T(account), STORE_T(to), STORE_I(new_uid),
                                      has_pop_id ? STORE_T(id) : STORE_NULL),
                           err);
        }
        if (result == status_ok) {
            *DECL_PUSH(*out, a) = (struct tmail_moved){.from = uids[i], .to = new_uid};
        }
    }
    buf_drop(&raw);
    buf_drop(&pop_id);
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

STATUS enum status tmail_store_pop_seen(struct tmail_store *s, str account, struct tmail_bufs *out,
                                        struct allocator *a, struct tmail_err *err) {
    return store_texts_of(s, STR("SELECT pop_id FROM pop_seen WHERE account = ?1"), STORE_ARGS(STORE_T(account)), out,
                          a, err);
}

STATUS enum status tmail_store_add_pending_deletes(struct tmail_store *s, str account, str folder,
                                                   uint32_t uidvalidity, const uint32_t *uids, size_t n,
                                                   struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    sqlite3_stmt *st = nullptr;
    enum status result = store_prepare(s,
                                       STR("INSERT OR REPLACE INTO pending_deletes (account, folder, uidvalidity, uid)\n"
                                           "                 VALUES (?1, ?2, ?3, ?4)"),
                                       &st, err);
    for (size_t i = 0; result == status_ok && i < n; i++) {
        result = store_run(s, st, STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uidvalidity), STORE_I(uids[i])),
                           err);
    }
    sqlite3_finalize(st);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

STATUS enum status tmail_store_done_deletes(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                            size_t n, struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    enum status result =
        store_each_uid(s, STR("DELETE FROM pending_deletes WHERE account = ?1 AND folder = ?2 AND uid = ?3"), account,
                       folder, uids, n, err);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

STATUS enum status tmail_store_pending_deletes(struct tmail_store *s, str account,
                                               struct tmail_pending_deletes *out, struct allocator *a,
                                               struct tmail_err *err) {
    tmail_pending_deletes_drop(out);
    sqlite3_stmt *st = nullptr;
    if (store_query(s,
                    STR("SELECT folder, uidvalidity, uid FROM pending_deletes WHERE account = ?1\n"
                        "             ORDER BY folder, uidvalidity, uid"),
                    STORE_ARGS(STORE_T(account)), &st, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    struct buf folder;
    buf_init(&folder, alloc_heap());
    for (;;) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        buf_clear(&folder);
        uint32_t uidvalidity = 0;
        uint32_t uid = 0;
        if (store_text(st, 0, &folder, err) != status_ok || store_u32(st, 1, &uidvalidity, err) != status_ok ||
            store_u32(st, 2, &uid, err) != status_ok) {
            result = status_failed;
            break;
        }
        struct tmail_pending_delete *last = out->len > 0 ? &out->items[out->len - 1] : nullptr;
        if (last == nullptr || !str_eq(buf_str(&last->folder), buf_str(&folder)) || last->uidvalidity != uidvalidity) {
            last = DECL_PUSH(*out, a);
            buf_init(&last->folder, out->a);
            buf_put(&last->folder, buf_str(&folder));
            last->uidvalidity = uidvalidity;
        }
        *DECL_PUSH(last->uids, out->a) = uid;
    }
    buf_drop(&folder);
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_pending_deletes_drop(out);
    }
    return result;
}

STATUS enum status tmail_store_pop_skip(struct tmail_store *s, str account, str pop_id, struct tmail_err *err) {
    return store_exec(s, STR("INSERT OR IGNORE INTO pop_seen (account, pop_id) VALUES (?1, ?2)"),
                      STORE_ARGS(STORE_T(account), STORE_T(pop_id)), err);
}

STATUS enum status tmail_store_pop_skip_all(struct tmail_store *s, str account, const struct buf *pop_ids, size_t n,
                                            struct tmail_err *err) {
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    sqlite3_stmt *st = nullptr;
    enum status result = store_prepare(s, STR("INSERT OR IGNORE INTO pop_seen (account, pop_id) VALUES (?1, ?2)"), &st, err);
    for (size_t i = 0; result == status_ok && i < n; i++) {
        result = store_run(s, st, STORE_ARGS(STORE_T(account), STORE_T(buf_str(&pop_ids[i]))), err);
    }
    sqlite3_finalize(st);
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

STATUS enum status tmail_store_mark_pop_removal(struct tmail_store *s, str account, str folder,
                                                const uint32_t *uids, size_t n, struct tmail_err *err) {
    for (size_t i = 0; i < n; i++) {
        if (store_exec(s,
                       STR("UPDATE pop_seen SET remove = 1 WHERE account = ?1 AND pop_id =\n"
                           "                     (SELECT pop_id FROM messages WHERE account = ?1 AND folder = ?2 AND uid = ?3)"),
                       STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uids[i])), err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

STATUS enum status tmail_store_pop_removals(struct tmail_store *s, str account, struct tmail_bufs *out,
                                            struct allocator *a, struct tmail_err *err) {
    return store_texts_of(s, STR("SELECT pop_id FROM pop_seen WHERE account = ?1 AND remove = 1"),
                          STORE_ARGS(STORE_T(account)), out, a, err);
}

static int store_compare_strs(const void *a, const void *b) {
    return str_compare(*(const str *)a, *(const str *)b);
}

STATUS enum status tmail_store_pop_forget(struct tmail_store *s, str account, const struct buf *keep, size_t n,
                                          struct tmail_err *err) {
    struct tmail_bufs seen = {0};
    if (tmail_store_pop_seen(s, account, &seen, alloc_heap(), err) != status_ok) {
        return status_failed;
    }
    str *kept = n > 0 ? ALLOC_ZEROED(alloc_heap(), str, n) : nullptr;
    for (size_t i = 0; i < n; i++) {
        kept[i] = buf_str(&keep[i]);
    }
    if (n > 0) {
        qsort(kept, n, sizeof kept[0], store_compare_strs);
    }
    enum status result = store_begin(s, err);
    sqlite3_stmt *st = nullptr;
    if (result == status_ok) {
        result = store_prepare(s, STR("DELETE FROM pop_seen WHERE account = ?1 AND pop_id = ?2"), &st, err);
    }
    for (size_t i = 0; result == status_ok && i < seen.len; i++) {
        str id = buf_str(&seen.items[i]);
        if (n > 0 && bsearch(&id, kept, n, sizeof kept[0], store_compare_strs) != nullptr) {
            continue;
        }
        result = store_run(s, st, STORE_ARGS(STORE_T(account), STORE_T(id)), err);
    }
    sqlite3_finalize(st);
    if (result == status_ok) {
        result = store_commit(s, err);
    } else {
        store_rollback(s);
    }
    if (n > 0) {
        ALLOC_DROP(alloc_heap(), kept, n);
    }
    tmail_bufs_drop(&seen);
    return result;
}

STATUS enum status tmail_store_pop_checked(struct tmail_store *s, str account, bool *out, struct tmail_err *err) {
    int64_t v = 0;
    if (store_one_number(s,
                         STR("SELECT EXISTS (SELECT 1 FROM pop_checked WHERE account = ?1)\n"
                             "                 OR EXISTS (SELECT 1 FROM pop_seen WHERE account = ?1)"),
                         STORE_ARGS(STORE_T(account)), &v, err) != status_ok) {
        return status_failed;
    }
    *out = v != 0;
    return status_ok;
}

STATUS enum status tmail_store_set_pop_checked(struct tmail_store *s, str account, struct tmail_err *err) {
    return store_exec(s, STR("INSERT OR IGNORE INTO pop_checked (account) VALUES (?1)"), STORE_ARGS(STORE_T(account)),
                      err);
}

// ---- addresses ----------------------------------------------------------------------------------

STATUS enum status tmail_store_remember(struct tmail_store *s, const struct tmail_addr *addrs, size_t n, bool used,
                                        int64_t now, struct tmail_err *err) {
    for (size_t i = 0; i < n && i < 100; i++) {
        if (!tmail_valid_address(buf_str(&addrs[i].addr))) {
            continue;
        }
        if (store_exec(s,
                       STR("INSERT INTO addresses (addr, name, used, last) VALUES (lower(?1), ?2, ?3, ?4)\n"
                           "                 ON CONFLICT(addr) DO UPDATE SET\n"
                           "                     name = CASE\n"
                           "                         WHEN excluded.name = '' THEN addresses.name\n"
                           "                         WHEN addresses.name = '' THEN excluded.name\n"
                           "                         WHEN excluded.used = 1 AND addresses.used = 0 THEN excluded.name\n"
                           "                         ELSE addresses.name END,\n"
                           "                     used = addresses.used + excluded.used, last = MAX(addresses.last, excluded.last)"),
                       STORE_ARGS(STORE_T(buf_str(&addrs[i].addr)), STORE_T(buf_str(&addrs[i].name)), STORE_I(used),
                                  STORE_I(now)),
                       err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

STATUS enum status tmail_store_complete(struct tmail_store *s, str prefix, size_t limit, struct tmail_addrs *out,
                                        struct allocator *a, struct tmail_err *err) {
    tmail_addrs_drop(out);
    struct buf lower;
    buf_init(&lower, alloc_heap());
    tmail_to_lower(tmail_trim(prefix), &lower);
    if (lower.len == 0) {
        buf_drop(&lower);
        return status_ok;
    }
    struct buf starts;
    buf_init(&starts, alloc_heap());
    store_like_escaped(buf_str(&lower), &starts);
    buf_put_byte(&starts, '%');
    struct buf word;
    buf_init(&word, alloc_heap());
    buf_put(&word, STR("% "));
    buf_put(&word, buf_str(&starts));
    sqlite3_stmt *st = nullptr;
    enum status result = store_query(s,
                                     STR("SELECT name, addr FROM addresses\n"
                                         "             WHERE addr LIKE ?1 ESCAPE '\\' OR lower(name) LIKE ?1 ESCAPE '\\'\n"
                                         "                OR lower(name) LIKE ?2 ESCAPE '\\'\n"
                                         "             ORDER BY used DESC, last DESC LIMIT ?3"),
                                     STORE_ARGS(STORE_T(buf_str(&starts)), STORE_T(buf_str(&word)), STORE_I(limit)),
                                     &st, err);
    while (result == status_ok) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        struct tmail_addr *x = DECL_PUSH(*out, a);
        buf_init(&x->name, out->a);
        buf_init(&x->addr, out->a);
        if (store_one(st, 0, TMAIL_MAX_NAME, &x->name, err) != status_ok ||
            store_one(st, 1, TMAIL_MAX_NAME, &x->addr, err) != status_ok) {
            result = status_failed;
        }
    }
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_addrs_drop(out);
    }
    buf_drop(&lower);
    buf_drop(&starts);
    buf_drop(&word);
    return result;
}

// ---- changes ------------------------------------------------------------------------------------

STATUS enum status tmail_store_add_change(struct tmail_store *s, const struct tmail_change *change, int64_t now,
                                          int64_t *id, struct tmail_err *err) {
    str kind = STR("move");
    str tag = STR("");
    bool on = false;
    switch (change->what) {
    case tmail_what_seen:
        kind = STR("seen");
        on = change->on;
        break;
    case tmail_what_flagged:
        kind = STR("flagged");
        on = change->on;
        break;
    case tmail_what_tag:
        kind = STR("tag");
        tag = buf_str(&change->tag);
        on = change->on;
        break;
    case tmail_what_move:
        break;
    }
    if (store_begin(s, err) != status_ok) {
        return status_failed;
    }
    enum status result = store_exec(s,
                                    STR("INSERT INTO changes (at, who, kind, tag, turned_on, undone)\n"
                                        "             VALUES (?1, ?2, ?3, ?4, ?5, ?6)"),
                                    STORE_ARGS(STORE_I(change->at), STORE_T(buf_str(&change->who)), STORE_T(kind),
                                               STORE_T(tag), STORE_I(on), STORE_I(change->undone)),
                                    err);
    *id = sqlite3_last_insert_rowid(s->db);
    sqlite3_stmt *st = nullptr;
    if (result == status_ok) {
        result = store_prepare(s,
                               STR("INSERT INTO changed (change_id, account, folder, uidvalidity, uid, message_id,\n"
                                   "                     had, moved_to, new_uid, moved_uidvalidity, moved_floor, size)\n"
                                   "                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)"),
                               &st, err);
    }
    for (size_t i = 0; result == status_ok && i < change->messages.len; i++) {
        const struct tmail_changed *m = &change->messages.items[i];
        result = store_run(s, st,
                           STORE_ARGS(STORE_I(*id), STORE_T(buf_str(&m->account)), STORE_T(buf_str(&m->folder)),
                                      STORE_I(m->uidvalidity), STORE_I(m->uid), STORE_T(buf_str(&m->message_id)),
                                      STORE_I(m->had), STORE_T(buf_str(&m->moved_to)), STORE_I(m->new_uid),
                                      STORE_I(m->moved_uidvalidity), STORE_I(m->moved_floor), STORE_I(m->size)),
                           err);
    }
    sqlite3_finalize(st);
    if (result == status_ok) {
        result = store_exec(s, STR("DELETE FROM changes WHERE at < ?1 OR id <= ?2"),
                            STORE_ARGS(STORE_I(now - TMAIL_KEEP_CHANGES_FOR), STORE_I(*id - TMAIL_MAX_CHANGES)), err);
    }
    if (result == status_ok) {
        result = store_exec(s, STR("DELETE FROM changed WHERE change_id NOT IN (SELECT id FROM changes)"), STORE_NONE,
                            err);
    }
    if (result == status_ok) {
        result = store_commit(s, err);
    }
    if (result != status_ok) {
        store_rollback(s);
    }
    return result;
}

// The changes filter picks, after "at >= the oldest kept", with arg as ?2; with their messages, and
// without a tag changed by hand in the file to one that is no tag.
STATUS static enum status store_read_changes(struct tmail_store *s, const char *filter, int64_t arg,
                                             struct tmail_changes *out, struct allocator *a, struct tmail_err *err) {
    tmail_changes_drop(out);
    int64_t oldest = store_now() - TMAIL_KEEP_CHANGES_FOR;
    struct buf sql;
    buf_init(&sql, alloc_heap());
    buf_format(&sql, "SELECT id, at, who, kind, tag, turned_on, undone FROM changes WHERE %s", filter);
    sqlite3_stmt *st = nullptr;
    enum status result = store_query(s, buf_str(&sql), STORE_ARGS(STORE_I(oldest), STORE_I(arg)), &st, err);
    buf_drop(&sql);
    struct buf kind;
    buf_init(&kind, alloc_heap());
    while (result == status_ok) {
        bool row = false;
        result = store_next(s, st, &row, err);
        if (result != status_ok || !row) {
            break;
        }
        struct tmail_change *c = DECL_PUSH(*out, a);
        tmail_change_init(c, out->a);
        buf_clear(&kind);
        if (store_text(st, 3, &kind, err) != status_ok || store_bool(st, 5, &c->on, err) != status_ok) {
            result = status_failed;
            break;
        }
        str k = buf_str(&kind);
        if (str_eq(k, STR("seen"))) {
            c->what = tmail_what_seen;
        } else if (str_eq(k, STR("flagged"))) {
            c->what = tmail_what_flagged;
        } else if (str_eq(k, STR("tag"))) {
            c->what = tmail_what_tag;
            if (store_text(st, 4, &c->tag, err) != status_ok) {
                result = status_failed;
                break;
            }
        } else {
            c->what = tmail_what_move;
            c->on = false;
        }
        if (store_i64(st, 0, &c->id, err) != status_ok || store_i64(st, 1, &c->at, err) != status_ok ||
            store_one(st, 2, 60, &c->who, err) != status_ok || store_bool(st, 6, &c->undone, err) != status_ok) {
            result = status_failed;
            break;
        }
    }
    sqlite3_finalize(st);
    buf_drop(&kind);
    st = nullptr;
    if (result == status_ok) {
        result = store_prepare(s,
                               STR("SELECT account, folder, uidvalidity, uid, message_id, had, moved_to, new_uid,\n"
                                   "                 moved_uidvalidity, moved_floor, size\n"
                                   "             FROM changed WHERE change_id = ?1"),
                               &st, err);
    }
    for (size_t i = 0; result == status_ok && i < out->len; i++) {
        struct tmail_change *c = &out->items[i];
        result = store_bind(s, st, STORE_ARGS(STORE_I(c->id)), err);
        while (result == status_ok) {
            bool row = false;
            result = store_next(s, st, &row, err);
            if (result != status_ok || !row) {
                break;
            }
            struct tmail_changed *m = DECL_PUSH(c->messages, out->a);
            tmail_changed_init(m, out->a);
            if (store_text(st, 0, &m->account, err) != status_ok || store_text(st, 1, &m->folder, err) != status_ok ||
                store_u32(st, 2, &m->uidvalidity, err) != status_ok || store_u32(st, 3, &m->uid, err) != status_ok ||
                store_text(st, 4, &m->message_id, err) != status_ok || store_bool(st, 5, &m->had, err) != status_ok ||
                store_text(st, 6, &m->moved_to, err) != status_ok || store_u32(st, 7, &m->new_uid, err) != status_ok ||
                store_u32(st, 8, &m->moved_uidvalidity, err) != status_ok ||
                store_u32(st, 9, &m->moved_floor, err) != status_ok || store_u32(st, 10, &m->size, err) != status_ok) {
                result = status_failed;
            }
        }
    }
    sqlite3_finalize(st);
    if (result != status_ok) {
        tmail_changes_drop(out);
        return status_failed;
    }
    // A tag changed by hand in the file is no tag.
    struct buf normal;
    buf_init(&normal, alloc_heap());
    size_t kept = 0;
    for (size_t i = 0; i < out->len; i++) {
        struct tmail_change *c = &out->items[i];
        buf_clear(&normal);
        if (c->what == tmail_what_tag &&
            !(tmail_tag_normalize(buf_str(&c->tag), &normal) && str_eq(buf_str(&normal), buf_str(&c->tag)))) {
            tmail_change_drop(c);
            continue;
        }
        out->items[kept++] = *c;
    }
    out->len = kept;
    buf_drop(&normal);
    return status_ok;
}

STATUS enum status tmail_store_changes(struct tmail_store *s, size_t limit, struct tmail_changes *out,
                                       struct allocator *a, struct tmail_err *err) {
    return store_read_changes(s, "at >= ?1 ORDER BY id DESC LIMIT ?2", (int64_t)limit, out, a, err);
}

STATUS enum status tmail_store_change(struct tmail_store *s, int64_t id, struct tmail_change *out, bool *found,
                                      struct allocator *a, struct tmail_err *err) {
    *found = false;
    struct tmail_changes list = {0};
    if (store_read_changes(s, "at >= ?1 AND id = ?2", id, &list, a, err) != status_ok) {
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

STATUS enum status tmail_store_set_moved(struct tmail_store *s, str account, str folder, uint32_t uidvalidity,
                                         const uint32_t *uids, size_t n, str to, uint32_t to_uidvalidity,
                                         uint32_t floor, struct tmail_err *err) {
    sqlite3_stmt *st = nullptr;
    enum status result = store_prepare(s,
                                       STR("UPDATE changed SET moved_uidvalidity = ?6, moved_floor = ?7\n"
                                           "             WHERE account = ?1 AND folder = ?2 AND uidvalidity = ?3 AND uid = ?4\n"
                                           "                 AND moved_to = ?5 AND moved_floor = 0"),
                                       &st, err);
    for (size_t i = 0; result == status_ok && i < n; i++) {
        result = store_run(s, st,
                           STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_I(uidvalidity), STORE_I(uids[i]),
                                      STORE_T(to), STORE_I(to_uidvalidity), STORE_I(floor)),
                           err);
    }
    sqlite3_finalize(st);
    return result;
}

STATUS enum status tmail_store_forget_changed(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                              size_t n, struct tmail_err *err) {
    return store_each_uid(s,
                          STR("UPDATE changed SET message_id = ''\n"
                              "             WHERE account = ?1\n"
                              "                 AND ((folder = ?2 AND uid = ?3) OR (moved_to = ?2 AND new_uid = ?3))"),
                          account, folder, uids, n, err);
}

// Drops changes past TMAIL_KEEP_CHANGES_FOR (they're never shown), and what they kept about the
// messages, overwritten.
STATUS static enum status store_prune_changes(struct tmail_store *s, struct tmail_err *err) {
    int64_t oldest = store_now() - TMAIL_KEEP_CHANGES_FOR;
    if (store_exec(s, STR("DELETE FROM changes WHERE at < ?1"), STORE_ARGS(STORE_I(oldest)), err) != status_ok) {
        return status_failed;
    }
    int gone = sqlite3_changes(s->db);
    if (store_exec(s, STR("DELETE FROM changed WHERE change_id NOT IN (SELECT id FROM changes)"), STORE_NONE, err) !=
        status_ok) {
        return status_failed;
    }
    if (gone > 0) {
        store_scrub(s);
    }
    return status_ok;
}

STATUS enum status tmail_store_set_undone(struct tmail_store *s, int64_t id, struct tmail_err *err) {
    return store_exec(s, STR("UPDATE changes SET undone = 1 WHERE id = ?1"), STORE_ARGS(STORE_I(id)), err);
}

STATUS enum status tmail_store_message_with_id(struct tmail_store *s, str account, str folder, str message_id,
                                               struct tmail_message *out, bool *found, struct allocator *a,
                                               struct tmail_err *err) {
    *found = false;
    if (message_id.len == 0) {
        return status_ok;
    }
    sqlite3_stmt *st = nullptr;
    if (store_query(s,
                    STR("SELECT uid FROM messages WHERE account = ?1 AND folder = ?2 AND message_id = ?3\n"
                        "                 ORDER BY uid DESC LIMIT 1"),
                    STORE_ARGS(STORE_T(account), STORE_T(folder), STORE_T(message_id)), &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    uint32_t uid = 0;
    enum status result = store_next(s, st, &row, err);
    if (result == status_ok && row) {
        result = store_u32(st, 0, &uid, err);
    }
    sqlite3_finalize(st);
    if (result != status_ok || !row) {
        return result;
    }
    return tmail_store_message(s, account, folder, uid, out, found, a, err);
}

STATUS enum status tmail_store_forget_account(struct tmail_store *s, str account, struct tmail_err *err) {
    static const char *const tables[] = {
        "DELETE FROM folders WHERE account = ?1",         "DELETE FROM messages WHERE account = ?1",
        "DELETE FROM bodies WHERE account = ?1",          "DELETE FROM pop_seen WHERE account = ?1",
        "DELETE FROM pop_checked WHERE account = ?1",     "DELETE FROM pending_deletes WHERE account = ?1",
        "DELETE FROM changed WHERE account = ?1",         "DELETE FROM local_uids WHERE account = ?1",
    };
    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        if (store_exec(s, str_from(tables[i]), STORE_ARGS(STORE_T(account)), err) != status_ok) {
            return status_failed;
        }
    }
    if (store_exec(s, STR("DELETE FROM changes WHERE id NOT IN (SELECT change_id FROM changed)"), STORE_NONE, err) !=
        status_ok) {
        return status_failed;
    }
    store_scrub(s);
    return status_ok;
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
            (void)tmail_utf8_next(line, &i);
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
