// The cache tuimail kept before the records (tuimail.db, SQLite's file, read by old_db.c), put in its database once by
// its call Bring, each record where there is none of its key, and then renamed.
#include "store.h"

#include "decl.h"
#include "keys.h"
#include "platform/core.h"
#include "platform/file.h"

// What is put at once at most, about.
enum : size_t { IMPORT_PUTS = 256, IMPORT_BYTES = (size_t)256 << 10U };

struct import {
    struct tmail_store *s;
    enum status result;
    struct tmail_err *err;
    const char *type; // of the records gathered, which are the arena's until they are put
    struct alloc_arena arena;
    struct tmail_rec_keyed items[IMPORT_PUTS];
    size_t len, bytes;
    struct tmail_changes changes; // the changes table's, then their messages, put at its end
    int64_t oldest;
    int64_t last_change;
};

static str old_text(const struct tmail_old_value *cols, size_t n, size_t i) {
    return i < n && (cols[i].kind == tmail_old_text || cols[i].kind == tmail_old_blob) ? cols[i].s : STR("");
}

static int64_t old_int(const struct tmail_old_value *cols, size_t n, size_t i) {
    return i < n && cols[i].kind == tmail_old_int ? cols[i].i : 0;
}

static uint32_t old_u32(const struct tmail_old_value *cols, size_t n, size_t i) {
    int64_t v = old_int(cols, n, i);
    return v < 0 || v > UINT32_MAX ? 0 : (uint32_t)v;
}

static void import_failed(struct import *im, const struct error *e) {
    tmail_fail_from(im->err, TMAIL_CLASS(store), e);
    im->result = status_failed;
}

// Puts what is gathered; false, the import failed, when it can't be.
static bool import_flush(struct import *im) {
    struct error e;
    size_t put = 0;
    if (im->result == status_ok && im->len > 0 &&
        tmail_bring(&im->s->line, str_from(im->type), im->items, im->len, &put, &e) != status_ok) {
        import_failed(im, &e);
    }
    alloc_arena_finish(&im->arena);
    alloc_arena_init(&im->arena, alloc_heap());
    im->len = 0;
    im->bytes = 0;
    return im->result == status_ok;
}

// A key, or another text of what is gathered.
static struct buf import_text(struct import *im) {
    struct buf b;
    buf_init(&b, &im->arena.allocator);
    return b;
}

static str import_key(struct import *im, str account, str folder, const uint32_t *uid) {
    struct buf key = import_text(im);
    tmail_key(&key, account, &folder, uid);
    return buf_str(&key);
}

// A record gathered, as desc writes it, under key, the arena's; one type's between two flushes.
static bool import_put(struct import *im, const char *type, str key, const struct lang_desc *desc,
                       const void *record) {
    struct buf bytes = import_text(im);
    lang_encode(desc, record, &bytes);
    im->type = type;
    im->items[im->len++] = (struct tmail_rec_keyed){.key = key, .bytes = buf_str(&bytes)};
    im->bytes += bytes.len;
    return (im->len < IMPORT_PUTS && im->bytes < IMPORT_BYTES) || import_flush(im);
}

// folders: account, name, shown, delimiter, role, selectable, uidvalidity, low, high, unread, total.
static bool import_folder(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    const struct tmail_rec_folder r = {
        .account = old_text(c, n, 0),
        .name = old_text(c, n, 1),
        .shown = old_text(c, n, 2),
        .delimiter = old_text(c, n, 3),
        .has_delimiter = n > 3 && c[3].kind != tmail_old_null,
        .role = old_text(c, n, 4),
        .selectable = n <= 5 || old_int(c, n, 5) != 0,
        .uidvalidity = old_u32(c, n, 6),
        .low = old_u32(c, n, 7),
        .high = old_u32(c, n, 8),
        .unread = old_u32(c, n, 9),
        .total = old_u32(c, n, 10),
    };
    return import_put(im, "tuimail.folder", import_key(im, r.account, r.name, nullptr), &tmail_rec_folder_desc, &r);
}

// messages: account, folder, uid, message_id, in_reply_to, refs, date, from_name, from_addr, to_list,
// cc_list, subject, attachments, seen, flagged, answered, draft, size, preview, pop_id, tags.
static bool import_message(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    str account = old_text(c, n, 0);
    str folder = old_text(c, n, 1);
    uint32_t uid = old_u32(c, n, 2);
    int64_t date = old_int(c, n, 6);
    struct buf place = import_text(im), order = import_text(im);
    tmail_orders(account, folder, date, uid, &place, &order);
    const struct tmail_rec_message r = {
        .account = account,
        .folder = folder,
        .uid = uid,
        .message_id = old_text(c, n, 3),
        .in_reply_to = old_text(c, n, 4),
        .refs = old_text(c, n, 5),
        .date = date,
        .from_name = old_text(c, n, 7),
        .from_addr = old_text(c, n, 8),
        .to_list = old_text(c, n, 9),
        .cc_list = old_text(c, n, 10),
        .subject = old_text(c, n, 11),
        .attachments = old_int(c, n, 12) != 0,
        .seen = old_int(c, n, 13) != 0,
        .flagged = old_int(c, n, 14) != 0,
        .answered = old_int(c, n, 15) != 0,
        .draft = old_int(c, n, 16) != 0,
        .size = old_u32(c, n, 17),
        .preview = old_text(c, n, 18),
        .tags = old_text(c, n, 20),
        .place = buf_str(&place),
        .account_order = buf_str(&order),
    };
    return import_put(im, "tuimail.message", import_key(im, account, folder, &uid), &tmail_rec_message_desc, &r);
}

// bodies: account, folder, uid, raw. A big one's parts go in before it, as a body kept here does (store.c); of one that
// is there, none.
static bool import_body(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    str folder = old_text(c, n, 1);
    uint32_t uid = old_u32(c, n, 2);
    str raw = old_text(c, n, 3);
    struct buf key; // kept over the parts' flushes
    buf_init(&key, alloc_heap());
    tmail_key(&key, old_text(c, n, 0), &folder, &uid);
    size_t parts = raw.len <= TMAIL_INLINE_BODY ? 0 : (raw.len + TMAIL_BODY_PART - 1) / TMAIL_BODY_PART;
    bool there = false;
    if (parts > 0 && import_flush(im)) {
        const struct tmail_rec_keyed one = {.key = buf_str(&key)};
        struct error e;
        if (tmail_bring_there(&im->s->line, STR("tuimail.body"), &one, 1, &there, &e) != status_ok) {
            import_failed(im, &e);
        }
    }
    for (size_t i = 0; im->result == status_ok && !there && i < parts; i++) {
        size_t at = i * TMAIL_BODY_PART;
        size_t len = raw.len - at < TMAIL_BODY_PART ? raw.len - at : TMAIL_BODY_PART;
        struct buf part = import_text(im);
        tmail_key_part(&part, buf_str(&key), (uint32_t)i);
        const struct tmail_rec_body_part r = {.raw = str_slice(raw, at, len)};
        (void)import_put(im, "tuimail.body-part", buf_str(&part), &tmail_rec_body_part_desc, &r);
    }
    if ((parts == 0 || import_flush(im)) && im->result == status_ok && !there) {
        const struct tmail_rec_body r = {.raw = parts == 0 ? raw : STR(""),
                                         .parts = (uint32_t)parts,
                                         .size = raw.len,
                                         .hash = parts == 0 ? 0 : tmail_hash(TMAIL_HASH_START, raw)};
        (void)import_put(im, "tuimail.body", lang_str_copy(&im->arena.allocator, buf_str(&key)), &tmail_rec_body_desc,
                         &r);
    }
    buf_drop(&key);
    return im->result == status_ok;
}

// pending_deletes: account, folder, uidvalidity, uid.
static bool import_delete(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    const struct tmail_rec_pending_delete r = {.account = old_text(c, n, 0),
                                               .folder = old_text(c, n, 1),
                                               .uidvalidity = old_u32(c, n, 2),
                                               .uid = old_u32(c, n, 3)};
    return import_put(im, "tuimail.pending-delete", import_key(im, r.account, r.folder, &r.uid),
                      &tmail_rec_pending_delete_desc, &r);
}

// local_uids: account, folder, last.
static bool import_local(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    str folder = old_text(c, n, 1);
    struct buf key = import_text(im);
    tmail_key_local(&key, old_text(c, n, 0), &folder);
    const struct tmail_rec_counter r = {.last = old_u32(c, n, 2)};
    return import_put(im, "tuimail.counter", buf_str(&key), &tmail_rec_counter_desc, &r);
}

// addresses: addr, name, used, last.
static bool import_address(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    struct buf key = import_text(im);
    tmail_lower_ascii(old_text(c, n, 0), &key);
    if (key.len == 0) {
        return true;
    }
    const struct tmail_rec_address r = {
        .addr = buf_str(&key), .name = old_text(c, n, 1), .used = old_int(c, n, 2), .last = old_int(c, n, 3)};
    return import_put(im, "tuimail.address", buf_str(&key), &tmail_rec_address_desc, &r);
}

// changes: id (the rowid), at, who, kind, tag, turned_on, undone. Those past their time aren't kept.
static bool import_change(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    struct import *im = ctx;
    im->last_change = rowid > im->last_change ? rowid : im->last_change;
    int64_t at = old_int(c, n, 1);
    if (at < im->oldest) {
        return true;
    }
    struct tmail_change *x = DECL_PUSH(im->changes, alloc_heap());
    tmail_change_init(x, alloc_heap());
    x->id = rowid;
    x->at = at;
    buf_put(&x->who, old_text(c, n, 2));
    str kind = old_text(c, n, 3);
    x->on = old_int(c, n, 5) != 0;
    x->undone = old_int(c, n, 6) != 0;
    if (str_eq(kind, STR("seen"))) {
        x->what = tmail_what_seen;
    } else if (str_eq(kind, STR("flagged"))) {
        x->what = tmail_what_flagged;
    } else if (str_eq(kind, STR("tag"))) {
        x->what = tmail_what_tag;
        buf_put(&x->tag, old_text(c, n, 4));
    } else {
        x->what = tmail_what_move;
        x->on = false;
    }
    return true;
}

// changed: change_id, account, folder, uidvalidity, uid, message_id, had, moved_to, new_uid,
// moved_uidvalidity, moved_floor, size.
static bool import_changed(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct import *im = ctx;
    int64_t id = old_int(c, n, 0);
    // The changes are in id order.
    size_t lo = 0;
    size_t hi = im->changes.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (im->changes.items[mid].id < id) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == im->changes.len || im->changes.items[lo].id != id) {
        return true;
    }
    struct tmail_change *x = &im->changes.items[lo];
    struct tmail_changed *m = DECL_PUSH(x->messages, alloc_heap());
    tmail_changed_init(m, alloc_heap());
    buf_put(&m->account, old_text(c, n, 1));
    buf_put(&m->folder, old_text(c, n, 2));
    m->uidvalidity = old_u32(c, n, 3);
    m->uid = old_u32(c, n, 4);
    buf_put(&m->message_id, old_text(c, n, 5));
    m->had = old_int(c, n, 6) != 0;
    buf_put(&m->moved_to, old_text(c, n, 7));
    m->new_uid = old_u32(c, n, 8);
    m->moved_uidvalidity = old_u32(c, n, 9);
    m->moved_floor = old_u32(c, n, 10);
    m->size = old_u32(c, n, 11);
    return true;
}

STATUS enum status tmail_store_import(struct tmail_store *s, str path, struct tmail_err *err) {
    struct tmail_old_db *db = nullptr;
    if (tmail_old_db_open(path, nullptr, &db, err) != status_ok) {
        return status_failed;
    }
    struct import *im = ALLOC_ZEROED(alloc_heap(), struct import, 1);
    im->s = s;
    im->err = err;
    im->oldest = platform_unix_ms() / 1000 - TMAIL_KEEP_CHANGES_FOR;
    alloc_arena_init(&im->arena, alloc_heap());
    static const struct {
        const char *table;
        tmail_old_row_fn *row;
    } tables[] = {
        {"folders", import_folder},     {"messages", import_message}, {"bodies", import_body},
        {"pending_deletes", import_delete}, {"local_uids", import_local}, {"addresses", import_address},
        {"changes", import_change},     {"changed", import_changed},
    };
    for (size_t t = 0; im->result == status_ok && t < sizeof tables / sizeof tables[0]; t++) {
        bool found = false;
        if (tmail_old_db_rows(db, str_from(tables[t].table), TMAIL_OLD_ALL, tables[t].row, im, &found, err) != status_ok) {
            im->result = status_failed;
        }
        (void)import_flush(im);
    }
    // The changes, with their messages, and the counter past every id the old cache gave.
    for (size_t i = 0; im->result == status_ok && i < im->changes.len; i++) {
        struct buf key = import_text(im);
        tmail_key_change(&key, im->changes.items[i].id);
        struct tmail_rec_change r;
        tmail_change_record(&im->changes.items[i], &im->arena.allocator, &r);
        (void)import_put(im, "tuimail.change", buf_str(&key), &tmail_rec_change_desc, &r);
    }
    if (import_flush(im) && im->last_change > 0) {
        const struct tmail_rec_counter r = {.last = (uint64_t)im->last_change};
        (void)import_put(im, "tuimail.counter", STR("change"), &tmail_rec_counter_desc, &r);
        (void)import_flush(im);
    }
    enum status result = im->result;
    tmail_changes_drop(&im->changes);
    alloc_arena_finish(&im->arena);
    ALLOC_DROP(alloc_heap(), im, 1);
    tmail_old_db_close(db);
    if (result != status_ok) {
        tmail_err_context(err, STR("importing the old cache"));
    }
    return result;
}

// path with suffix after it.
static void import_path_with(struct buf *out, str path, str suffix) {
    buf_clear(out);
    buf_put(out, path);
    buf_put(out, suffix);
}

STATUS enum status tmail_store_import_old(struct tmail_store *s, str path, struct tmail_err *err) {
    if (!platform_is_file(path)) {
        return status_ok;
    }
    if (tmail_store_import(s, path, err) != status_ok) {
        return status_failed;
    }
    // Kept as it was, beside its log, where nothing reads it again.
    static const char *const moves[][2] = {
        {"", ".imported"}, {"-wal", ".imported-wal"}, {"-shm", ".imported-shm"}};
    struct buf from;
    struct buf to;
    buf_init(&from, alloc_heap());
    buf_init(&to, alloc_heap());
    enum status result = status_ok;
    for (size_t i = 0; result == status_ok && i < sizeof moves / sizeof moves[0]; i++) {
        import_path_with(&from, path, str_from(moves[i][0]));
        import_path_with(&to, path, str_from(moves[i][1]));
        struct error e;
        if (platform_is_file(buf_str(&from)) && platform_file_rename(buf_str(&from), buf_str(&to), &e) != status_ok) {
            tmail_fail_from(err, TMAIL_CLASS(store), &e);
            result = status_failed;
        }
    }
    buf_drop(&from);
    buf_drop(&to);
    return result;
}

