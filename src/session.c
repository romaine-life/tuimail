// The mail archive of tuimail's session (romaine-life/tuimail's `session`, on the home cluster), brought into tuimail's
// own from a copy of its store, session.db, laid for ix's start to take in (tmail_session_laid). The copy is only read,
// by old_db.c, each page checked and opened with the session's key. What it holds of a message becomes the records its
// archive folder keeps (tmail.h, TMAIL_ARCHIVE_FOLDER), as genesis's wad made them: the UID is the session's own number
// of the message, and one record an account it was in, with its places there. Bulk mail stays in the store (tmail_bulk).
// A record that is there already is left as it is. Beside the copy it is written how far that is in, so what is cut off
// anywhere goes on from there at the next start, and what is all in isn't read again. The store has the accounts'
// sign-ins too: they become ix's once the mail is fetched here, and then the copy goes.
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/platform_util.h>
#include <platform/core.h>
#include <platform/file.h>
#include <platform/secret.h>
#include <wad_born.h>

#include "decl.h"
#include "keys.h"
#include "store.h"

// What is put at once at most, about: a message's body is copied until then. And how often ix.log says how far it is.
enum : size_t { SESSION_PUTS = 64, SESSION_BYTES = (size_t)4 << 20U, SESSION_SAY_EVERY = 5000 };

// How far a copy is in, beside it as session.db-taken, written once what it says is in. Of that copy alone.
struct session_mark {
    uint8_t salt[16]; // the copy's first bytes, its own
    uint64_t length;
    int64_t last;  // the number of the last message seen to
    uint64_t all;  // 1: that is every one
    uint64_t read, bulk, unplaced, kept, put;
    uint64_t log; // the hash of the log beside the copy, 0 without one: a newer copy of the store may differ in that alone
};

struct session_place {
    int64_t message;
    uint32_t account, folder; // which of the names seen
    uint32_t uidvalidity, uid;
    int64_t seen_at, gone_at; // gone_at 0: still there
};

struct session_records {
    struct allocator *a;
    struct tmail_rec_keyed *items;
    size_t len, cap;
};

struct session {
    const struct lang_line *line;
    str path;
    struct session_mark mark; // written
    int64_t last;             // the last message gathered
    struct tmail_session_brought *out;
    struct error *err;
    enum status st;
    bool away; // it failed as home couldn't be asked or it rests, not by the copy
    struct tmail_bufs names; // accounts and folders, each once
    struct {
        struct allocator *a;
        struct session_place *items;
        size_t len, cap;
    } places; // by message, then account, once all are read
    size_t placed; // those of the messages read
    struct alloc_arena arena; // what is gathered, until it is put
    struct session_records messages, bodies, parts;
    size_t bytes;
};

static bool session_not(struct session *s, const char *what) {
    error_set(s->err, "the session's store holds %s", what);
    s->st = status_failed;
    return false;
}

static bool is_text(const struct tmail_old_value *v) {
    return v->kind == tmail_old_text;
}

static bool is_u32(const struct tmail_old_value *v) {
    return v->kind == tmail_old_int && v->i >= 0 && v->i <= UINT32_MAX;
}

static uint32_t session_name(struct session *s, str name) {
    for (size_t i = 0; i < s->names.len; i++) {
        if (str_eq(buf_str(&s->names.items[i]), name)) {
            return (uint32_t)i;
        }
    }
    tmail_bufs_push(&s->names, name, alloc_heap());
    return (uint32_t)(s->names.len - 1);
}

// archive_places: account, folder, uidvalidity, uid, message, seen_at, gone_at (null while it's there).
static bool session_place(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct session *s = ctx;
    if (n < 7 || !is_text(&c[0]) || !is_text(&c[1]) || !is_u32(&c[2]) || !is_u32(&c[3]) || c[4].kind != tmail_old_int ||
        c[5].kind != tmail_old_int || (c[6].kind != tmail_old_null && (c[6].kind != tmail_old_int || c[6].i == 0))) {
        return session_not(s, "a row of archive_places that isn't a message's place");
    }
    if (c[4].i <= s->mark.last) { // that message was seen to before
        return true;
    }
    struct session_place *p = DECL_PUSH(s->places, alloc_heap());
    *p = (struct session_place){.message = c[4].i,
                                .account = session_name(s, c[0].s),
                                .folder = session_name(s, c[1].s),
                                .uidvalidity = (uint32_t)c[2].i,
                                .uid = (uint32_t)c[3].i,
                                .seen_at = c[5].i,
                                .gone_at = c[6].kind == tmail_old_int ? c[6].i : 0};
    return true;
}

// By message, then account, then the first seen first, then folder and UID, so that a record is made the same each time.
static int session_order(const void *x, const void *y) {
    const struct session_place *p = x, *q = y;
    const int64_t a[] = {p->message, p->account, p->seen_at, p->folder, p->uid};
    const int64_t b[] = {q->message, q->account, q->seen_at, q->folder, q->uid};
    for (size_t i = 0; i < sizeof a / sizeof a[0]; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

// The sender as the session kept it ("Name <addr>", "\"Name, with marks\" <addr>", "<addr>" or the address alone).
static void session_sender(struct allocator *a, str shown, struct tmail_rec_message *m) {
    m->from_addr = shown;
    size_t lt = shown.len;
    while (lt > 0 && shown.ptr[lt - 1] != '<') {
        lt--;
    }
    if (lt == 0 || shown.ptr[shown.len - 1] != '>') {
        return;
    }
    m->from_addr = str_slice(shown, lt, shown.len - lt - 1);
    str name = tmail_trim(str_slice(shown, 0, lt - 1));
    if (name.len >= 2 && name.ptr[0] == '"' && name.ptr[name.len - 1] == '"') {
        struct buf plain;
        buf_init(&plain, a);
        for (size_t i = 1; i + 1 < name.len; i++) {
            i += name.ptr[i] == '\\' && i + 2 < name.len ? 1 : 0;
            buf_put_byte(&plain, name.ptr[i]);
        }
        name = buf_str(&plain);
    }
    m->from_name = name;
}

// The mark beside the copy at path: nothing said in it when there is none, or it is another copy's.
static struct session_mark session_marked(str path) {
    struct session_mark of = {}, there = {};
    struct platform_file file;
    struct error err;
    size_t got = 0;
    if (platform_file_open(path, platform_open_read, &file, &err) == status_ok) {
        if (platform_file_length(file, &of.length, &err) != status_ok ||
            platform_file_read_some(file, of.salt, sizeof of.salt, &got, &err) != status_ok) {
            of = (struct session_mark){};
        }
        platform_file_close(&file);
    }
    struct buf beside, bytes;
    buf_init(&beside, alloc_heap());
    buf_init(&bytes, alloc_heap());
    buf_format(&beside, "%.*s-wal", (int)path.len, path.ptr);
    if (platform_file_read(buf_str(&beside), &bytes, &err) == status_ok) {
        of.log = tmail_hash(TMAIL_HASH_START, buf_str(&bytes));
    }
    buf_clear(&bytes);
    buf_clear(&beside);
    buf_format(&beside, "%.*s-taken", (int)path.len, path.ptr);
    // One that a release before the log was looked at wrote ends there, and is taken at its word.
    there.log = of.log;
    if (platform_file_read(buf_str(&beside), &bytes, &err) == status_ok &&
        (bytes.len == sizeof there || bytes.len == offsetof(struct session_mark, log))) {
        memcpy(&there, bytes.ptr, bytes.len);
    }
    buf_drop(&bytes);
    buf_drop(&beside);
    return there.length == of.length && there.log == of.log && memcmp(there.salt, of.salt, sizeof of.salt) == 0 ? there : of;
}

// What is in now, all of it when all. One that isn't written costs time alone: the next start goes on from the one before.
static void session_mark(struct session *s, bool all) {
    const struct tmail_session_brought *b = s->out;
    struct session_mark *m = &s->mark;
    m->last = s->last;
    m->all = all ? 1 : 0;
    m->read = b->read, m->bulk = b->bulk, m->unplaced = b->unplaced, m->kept = b->kept, m->put = b->put;
    struct buf beside;
    struct error err;
    buf_init(&beside, alloc_heap());
    buf_format(&beside, "%.*s-taken", (int)s->path.len, s->path.ptr);
    (void)platform_file_replace_unsynced(buf_str(&beside), (str){(const char *)m, sizeof *m}, &err);
    buf_drop(&beside);
}

// Whether a file named rest lies beside the copy at path: whoever feels the loading at a PC halts it so. The next try, a
// minute on, goes on from there once the file is gone.
static bool session_rests(str path, struct error *err) {
    struct buf rest;
    buf_init(&rest, alloc_heap());
    platform_path_join(&rest, platform_path_parent(path), STR("rest"));
    const bool there = platform_is_file(buf_str(&rest));
    if (there) {
        error_set(err, "a file named rest lies beside the old mail session's copy");
    }
    buf_drop(&rest);
    return there;
}

static bool session_flush(struct session *s) {
    if (session_rests(s->path, s->err)) {
        s->st = status_failed;
        s->away = true;
        return false;
    }
    size_t more = 0;
    const struct {
        const char *type;
        const struct session_records *of;
        size_t *put;
    } in[] = {{WAD_BORN_TUIMAIL_MESSAGE, &s->messages, &s->out->put},
              {WAD_BORN_TUIMAIL_BODY_PART, &s->parts, &more},
              {WAD_BORN_TUIMAIL_BODY, &s->bodies, &more}};
    for (size_t i = 0; s->st == status_ok && i < sizeof in / sizeof in[0]; i++) {
        s->st = tmail_bring_archived(s->line, str_from(in[i].type), in[i].of->items, in[i].of->len, in[i].put, s->err);
        s->away = s->st != status_ok;
    }
    alloc_arena_finish(&s->arena);
    alloc_arena_init(&s->arena, alloc_heap());
    s->messages = s->bodies = s->parts = (struct session_records){.a = &s->arena.allocator};
    s->bytes = 0;
    if (s->st == status_ok) {
        session_mark(s, false);
    }
    return s->st == status_ok;
}

static str session_text(struct allocator *a, const struct lang_desc *desc, const void *record) {
    struct buf bytes;
    buf_init(&bytes, a);
    lang_encode(desc, record, &bytes);
    return buf_str(&bytes);
}

// The message in one account: its record, its body, and its body's parts when it is big.
static void session_keep(struct session *s, struct tmail_rec_message *m, str raw) {
    struct allocator *a = &s->arena.allocator;
    struct buf key, place, order;
    buf_init(&key, a);
    buf_init(&place, a);
    buf_init(&order, a);
    tmail_key(&key, m->account, &m->folder, &m->uid);
    tmail_orders(m->account, m->folder, m->date, m->uid, &place, &order);
    m->place = buf_str(&place);
    m->account_order = buf_str(&order);
    *DECL_PUSH(s->messages, a) = (struct tmail_rec_keyed){buf_str(&key), session_text(a, &tmail_rec_message_desc, m)};
    size_t parts = raw.len <= TMAIL_INLINE_BODY ? 0 : (raw.len - 1) / TMAIL_BODY_PART + 1;
    for (size_t i = 0; i < parts; i++) {
        size_t at = i * TMAIL_BODY_PART;
        const struct tmail_rec_body_part part = {
            .raw = str_slice(raw, at, raw.len - at < TMAIL_BODY_PART ? raw.len - at : TMAIL_BODY_PART)};
        struct buf part_key;
        buf_init(&part_key, a);
        tmail_key_part(&part_key, buf_str(&key), (uint32_t)i);
        *DECL_PUSH(s->parts, a) =
            (struct tmail_rec_keyed){buf_str(&part_key), session_text(a, &tmail_rec_body_part_desc, &part)};
    }
    const struct tmail_rec_body body = {.raw = parts == 0 ? raw : STR(""),
                                        .parts = (uint32_t)parts,
                                        .size = raw.len,
                                        .hash = parts == 0 ? 0 : tmail_hash(TMAIL_HASH_START, raw)};
    *DECL_PUSH(s->bodies, a) = (struct tmail_rec_keyed){buf_str(&key), session_text(a, &tmail_rec_body_desc, &body)};
    s->bytes += raw.len;
}

// The first of the places of a message, or of one after it.
static size_t session_places_of(const struct session *s, int64_t message) {
    size_t low = 0, high = s->places.len;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (s->places.items[mid].message < message) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

static void session_log(enum logline_level level, const char *what, const char *name, str value) {
    const struct platform_log_field field = {str_from(name), value, true};
    platform_log_fields(level, str_from(what), &field, 1);
}

static void session_say(const char *what, const struct tmail_session_brought *b) {
    struct buf counts;
    buf_init(&counts, alloc_heap());
    buf_format(&counts,
               "%zu messages read: %zu for the archive (%zu records new here), %zu bulk mail and %zu in no account "
               "left out",
               b->read, b->kept, b->put, b->bulk, b->unplaced);
    session_log(logline_level_info, what, "counts", buf_str(&counts));
    buf_drop(&counts);
}

// archive_messages: id (the rowid), hash, message_id, size, date, sender, recipients, subject, raw, kept_at.
static bool session_message(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    struct session *s = ctx;
    if (n < 10 || !is_text(&c[2]) || c[3].kind != tmail_old_int || c[4].kind != tmail_old_int || !is_text(&c[5]) ||
        !is_text(&c[6]) || !is_text(&c[7]) || c[8].kind != tmail_old_blob || c[9].kind != tmail_old_int) {
        return session_not(s, "a row of archive_messages that isn't a message");
    }
    if (rowid <= 0 || rowid >= TMAIL_ARCHIVE_FIRST) {
        return session_not(s, "a message whose number is ix's own to give");
    }
    str raw = c[8].s;
    s->last = rowid;
    s->out->read++;
    size_t i = session_places_of(s, rowid);
    const struct session_place *p = s->places.items;
    for (size_t k = i; k < s->places.len && p[k].message == rowid; k++) {
        s->placed++;
    }
    if (tmail_bulk(raw)) {
        s->out->bulk++;
        return true;
    }
    if (i == s->places.len || p[i].message != rowid) {
        s->out->unplaced++;
        return true;
    }
    s->out->kept++;
    struct allocator *a = &s->arena.allocator;
    struct tmail_rec_message m = {.folder = STR(TMAIL_ARCHIVE_FOLDER),
                                  .uid = (uint32_t)rowid,
                                  .message_id = c[2].s,
                                  .date = c[4].i,
                                  .to_list = c[6].s,
                                  .subject = c[7].s,
                                  .size = is_u32(&c[3]) ? (uint32_t)c[3].i : UINT32_MAX,
                                  .kept_at = c[9].i};
    session_sender(a, c[5].s, &m);
    while (i < s->places.len && p[i].message == rowid) {
        size_t first = i;
        while (i < s->places.len && p[i].message == rowid && p[i].account == p[first].account) {
            i++;
        }
        struct tmail_rec_archived_place *at = ALLOC_ZEROED(a, struct tmail_rec_archived_place, i - first);
        for (size_t k = first; k < i; k++) {
            at[k - first] = (struct tmail_rec_archived_place){.folder = buf_str(&s->names.items[p[k].folder]),
                                                              .uidvalidity = p[k].uidvalidity,
                                                              .uid = p[k].uid,
                                                              .seen_at = p[k].seen_at,
                                                              .gone_at = p[k].gone_at};
        }
        m.account = buf_str(&s->names.items[p[first].account]);
        m.archived.items = at;
        m.archived.len = i - first;
        session_keep(s, &m, raw);
    }
    if ((s->messages.len >= SESSION_PUTS || s->bytes >= SESSION_BYTES) && !session_flush(s)) {
        return false;
    }
    if (s->out->read % SESSION_SAY_EVERY == 0) {
        session_say("the old mail session's archive is being taken in", s->out);
    }
    return true;
}

STATUS static enum status session_rows(struct session *s, struct tmail_old_db *db, const char *table, int64_t after,
                                       tmail_old_row_fn *row) {
    struct tmail_err terr;
    bool found = false;
    enum status st = tmail_old_db_rows(db, str_from(table), after, row, s, &found, &terr);
    if (s->st != status_ok) {
        return status_failed; // said already
    }
    if (st != status_ok) {
        *s->err = terr.e;
    } else if (!found) {
        error_set(s->err, "the session's store has no table %s", table);
        st = status_failed;
    }
    return st;
}

// The store at path opened with key (nullptr: the one ix's secrets have); *refused when that failed by the copy itself.
STATUS static enum status session_open(str path, const uint8_t *key, struct tmail_old_db **db, bool *refused,
                                       struct error *err) {
    uint8_t own[TMAIL_SESSION_KEY];
    if (key == nullptr && tmail_session_key(own, err) != status_ok) {
        return status_failed;
    }
    struct tmail_err terr;
    enum status st = tmail_old_db_open(path, key != nullptr ? key : own, db, &terr);
    mbedtls_platform_zeroize(own, sizeof own);
    if (st != status_ok) {
        *err = terr.e;
        *refused = true;
    }
    return st;
}

enum status tmail_session_bring(const struct lang_line *line, str path, const uint8_t *key,
                                struct tmail_session_brought *out, struct error *err) {
    const struct session_mark mark = session_marked(path);
    *out = (struct tmail_session_brought){
        .read = mark.read, .bulk = mark.bulk, .unplaced = mark.unplaced, .kept = mark.kept, .put = mark.put};
    out->before = mark.all != 0;
    if (out->before) {
        return status_ok;
    }
    if (session_rests(path, err)) { // before the copy is opened, as each try reads its way to the first batch
        return status_failed;
    }
    struct tmail_old_db *db = nullptr;
    if (session_open(path, key, &db, &out->refused, err) != status_ok) {
        return status_failed;
    }
    out->logged = tmail_old_db_logged(db);
    struct session s = {.line = line, .path = path, .mark = mark, .last = mark.last, .out = out, .err = err};
    alloc_arena_init(&s.arena, alloc_heap());
    s.messages = s.bodies = s.parts = (struct session_records){.a = &s.arena.allocator};
    enum status st = session_rows(&s, db, "archive_places", TMAIL_OLD_ALL, session_place);
    if (st == status_ok && s.places.len > 0) {
        qsort(s.places.items, s.places.len, sizeof s.places.items[0], session_order);
    }
    if (st == status_ok) {
        st = session_rows(&s, db, "archive_messages", mark.last, session_message);
    }
    if (st == status_ok && !session_flush(&s)) {
        st = status_failed;
    }
    if (st == status_ok && s.placed != s.places.len) {
        error_set(err, "%zu places in the session's store are of messages it doesn't hold: the copy isn't whole",
                  s.places.len - s.placed);
        st = status_failed;
    }
    if (st == status_ok) {
        session_mark(&s, true);
    }
    out->refused = st != status_ok && !s.away;
    tmail_old_db_close(db);
    alloc_arena_finish(&s.arena);
    ALLOC_DROP(alloc_heap(), s.places.items, s.places.cap);
    tmail_bufs_drop(&s.names);
    return st;
}

// ---- its sign-ins

struct session_signs {
    struct alloc_arena arena; // all of it, in memory for secrets
    struct {
        struct allocator *a;
        struct secrets_brought *items;
        size_t len, cap;
    } all;
    bool over;
};

// credentials: the account's id, its refresh token (empty: signed out), kept_at.
static bool session_sign(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct session_signs *s = ctx;
    if (n < 2 || !is_text(&c[0]) || !is_text(&c[1]) || c[1].s.len == 0) {
        return true;
    }
    struct allocator *a = &s->arena.allocator;
    struct buf id, name, value;
    buf_init(&id, a);
    tmail_to_lower(tmail_trim(c[0].s), &id);
    buf_init(&name, a);
    tmail_sign_in_name(buf_str(&id), &name);
    buf_init(&value, a);
    buf_put(&value, c[1].s);
    *DECL_PUSH(s->all, a) = (struct secrets_brought){
        .name = buf_str(&name), .value = buf_str(&value), .about = STR("tuimail-session"), .over = s->over};
    return true;
}

// Those of the store, all in one change, but for those ix can't keep: ix.log says why, and *left is how many.
STATUS static enum status session_signs_put(struct session_signs *s, tmail_bring_secrets_fn *bring, size_t *left,
                                            struct error *err) {
    size_t n = 0, came[3] = {0, 0, 0};
    for (size_t i = 0; i < s->all.len; i++) {
        struct error why;
        if (secrets_bring_check(&s->all.items[i], tmail_version(), &why) == status_ok) {
            s->all.items[n++] = s->all.items[i];
        } else {
            session_log(logline_level_error, "a sign-in of the old mail session can't be ix's", "why", error_text(&why));
        }
    }
    *left = s->all.len - n;
    if (n > 0 && bring(s->all.items, n, tmail_version(), err) != status_ok) {
        return status_failed;
    }
    for (size_t i = 0; i < n; i++) {
        came[s->all.items[i].came]++;
    }
    struct buf counts;
    buf_init(&counts, alloc_heap());
    buf_format(&counts, "%zu in its store: %zu are ix's now, %zu ix had, %zu were deleted in ix", s->all.len,
               came[secrets_came_taken], came[secrets_came_had], came[secrets_came_deleted]);
    session_log(logline_level_info, "the old mail session's sign-ins are seen to", "counts", buf_str(&counts));
    buf_drop(&counts);
    return status_ok;
}

STATUS static enum status session_signs_bring(str dir, str path, const uint8_t *key, tmail_bring_secrets_fn *bring,
                                              size_t *left, bool *refused, struct error *err) {
    struct tmail_old_db *db = nullptr;
    if (session_open(path, key, &db, refused, err) != status_ok) {
        return status_failed;
    }
    tmail_old_db_secret(db);
    struct buf over;
    buf_init(&over, alloc_heap());
    platform_path_join(&over, dir, STR("over"));
    struct session_signs s = {.over = platform_is_file(buf_str(&over))};
    alloc_arena_init(&s.arena, platform_secret_heap());
    struct tmail_err terr;
    bool found = false;
    enum status st = tmail_old_db_rows(db, STR("credentials"), TMAIL_OLD_ALL, session_sign, &s, &found, &terr);
    tmail_old_db_close(db);
    if (st != status_ok) {
        *err = terr.e;
        *refused = true;
    } else {
        st = session_signs_put(&s, bring, left, err);
    }
    // Once: what ix makes of them afterwards is newer.
    struct error why;
    if (st == status_ok && s.over && platform_file_remove(buf_str(&over), &why) != status_ok) {
        session_log(logline_level_error, "the old mail session's sign-ins go over ix's again at the next start", "why",
                    error_text(&why));
    }
    alloc_arena_finish(&s.arena);
    buf_drop(&over);
    return st;
}

// ---- a copy laid

// The copy goes once in says all of it is in ix: by one rename first, so what lies there under its name is whole. And
// what a start left of one that was cut off as it did this.
static void session_gone(str dir, bool in) {
    struct buf gone;
    buf_init(&gone, alloc_heap());
    buf_format(&gone, "%.*s-gone", (int)dir.len, dir.ptr);
    struct error err;
    enum status st = platform_is_dir(buf_str(&gone)) ? platform_dir_remove_all(buf_str(&gone), &err) : status_ok;
    if (in && st == status_ok) {
        st = platform_file_rename(dir, buf_str(&gone), &err);
        st = st == status_ok ? platform_dir_remove_all(buf_str(&gone), &err) : st;
    }
    if (st != status_ok) {
        session_log(logline_level_error, "the copy of the old mail session's store isn't removed", "why", error_text(&err));
    } else if (in) {
        platform_log(logline_level_info, STR("the old mail session's archive and sign-ins are in ix; its copy is removed"));
    }
    buf_drop(&gone);
}

// A copy that can't be read: another try reads it no better, so it is out of the way of the next start, and stays.
static void session_refused(str dir, const struct error *why) {
    struct buf aside;
    buf_init(&aside, alloc_heap());
    buf_format(&aside, "%.*s-refused", (int)dir.len, dir.ptr);
    struct error err;
    (void)platform_dir_remove_all(buf_str(&aside), &err); // one refused before it
    const bool moved = platform_file_rename(dir, buf_str(&aside), &err) == status_ok;
    const struct platform_log_field fields[] = {{STR("why"), error_text(why), true},
                                                {STR("lies"), moved ? buf_str(&aside) : dir, true}};
    platform_log_fields(logline_level_error, STR("the copy of the old mail session's store isn't taken in"), fields, 2);
    buf_drop(&aside);
}

enum status tmail_session_laid(const struct lang_line *line, str dir, const uint8_t *key,
                               tmail_bring_secrets_fn *bring, struct error *err) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, dir, STR("session.db"));
    enum status st = status_ok;
    const bool laid = platform_is_file(buf_str(&path));
    bool in = false;
    if (laid) {
        struct tmail_session_brought got = {};
        size_t left = 0;
        st = bring != nullptr ? session_signs_bring(dir, buf_str(&path), key, bring, &left, &got.refused, err) : status_ok;
        st = st == status_ok ? tmail_session_bring(line, buf_str(&path), key, &got, err) : st;
        in = st == status_ok && bring != nullptr && left == 0;
        if (st == status_ok && left > 0) { // nothing else has them
            error_set(err, "it is in, but for %zu of its sign-ins, which ix can't keep", left);
            got.refused = true;
        }
        if (got.refused) {
            session_refused(dir, err);
            st = status_ok;
        } else if (st == status_ok && !got.before) {
            session_say(got.logged ? "the old mail session's archive is in ix, what was in its log too"
                                   : "the old mail session's archive is in ix; no session.db-wal was beside it",
                        &got);
        }
    }
    session_gone(dir, in);
    buf_drop(&path);
    return st;
}
