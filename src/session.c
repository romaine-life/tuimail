// The mail archive of tuimail's session (romaine-life/tuimail's `session`, on the home cluster), brought into tuimail's
// own from a copy of its store, session.db: `tuimail archive <the copy>`. The copy is only read, by old_db.c, each page
// checked and opened with the session's key. What it holds of a message becomes the records its archive folder keeps
// (tmail.h, TMAIL_ARCHIVE_FOLDER), as genesis's wad made them: the UID is the session's own number of the message, and
// one record an account it was in, with its places there. Bulk mail stays in the store (tmail_bulk). A record that is
// there already is left as it is, so a bringing cut off anywhere is run again from the start.
#include <stdlib.h>
#include <string.h>

#include <platform/core.h>
#include <platform/file.h>

#include "decl.h"
#include "keys.h"
#include "store.h"

// What is put at once at most, about: a message's body is copied until then. And how often it says how far it is.
enum : size_t { SESSION_PUTS = 64, SESSION_BYTES = (size_t)4 << 20U, SESSION_SAY_EVERY = 5000 };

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
    struct tmail_session_brought *out;
    void (*say)(str text);
    struct error *err;
    enum status st;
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

static bool session_flush(struct session *s) {
    size_t parts = 0;
    if (s->st == status_ok) {
        s->st = tmail_bring(s->line, STR("tuimail.body-part"), s->parts.items, s->parts.len, &parts, s->err);
    }
    if (s->st == status_ok) {
        s->st = tmail_bring(s->line, STR("tuimail.message"), s->messages.items, s->messages.len, &s->out->put, s->err);
    }
    size_t bodies = 0;
    if (s->st == status_ok) { // last: with its words, from its parts, into its message's record
        s->st = tmail_bring_bodies(s->line, s->bodies.items, s->bodies.len, &bodies, s->err);
    }
    alloc_arena_finish(&s->arena);
    alloc_arena_init(&s->arena, alloc_heap());
    s->messages = s->bodies = s->parts = (struct session_records){.a = &s->arena.allocator};
    s->bytes = 0;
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

static void session_say(const struct session *s) {
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_format(&line, "%zu messages read, %zu records new here\n", s->out->read, s->out->put);
    s->say(buf_str(&line));
    buf_drop(&line);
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
        session_say(s);
    }
    return true;
}

STATUS static enum status session_rows(struct session *s, struct tmail_old_db *db, const char *table,
                                       tmail_old_row_fn *row) {
    struct tmail_err terr;
    bool found = false;
    enum status st = tmail_old_db_rows(db, str_from(table), row, s, &found, &terr);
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

enum status tmail_session_bring(const struct lang_line *line, str path, const uint8_t key[static TMAIL_SESSION_KEY],
                                void (*say)(str text), struct tmail_session_brought *out, struct error *err) {
    *out = (struct tmail_session_brought){0};
    struct tmail_old_db *db = nullptr;
    struct tmail_err terr;
    if (tmail_old_db_open(path, key, &db, &terr) != status_ok) {
        *err = terr.e;
        return status_failed;
    }
    out->logged = tmail_old_db_logged(db);
    struct session s = {.line = line, .out = out, .say = say, .err = err, .st = status_ok};
    alloc_arena_init(&s.arena, alloc_heap());
    s.messages = s.bodies = s.parts = (struct session_records){.a = &s.arena.allocator};
    enum status st = session_rows(&s, db, "archive_places", session_place);
    if (st == status_ok && s.places.len > 0) {
        qsort(s.places.items, s.places.len, sizeof s.places.items[0], session_order);
    }
    if (st == status_ok) {
        st = session_rows(&s, db, "archive_messages", session_message);
    }
    if (st == status_ok && !session_flush(&s)) {
        st = status_failed;
    }
    if (st == status_ok && s.placed != s.places.len) {
        error_set(err, "%zu places in the session's store are of messages it doesn't hold: the copy isn't whole",
                  s.places.len - s.placed);
        st = status_failed;
    }
    tmail_old_db_close(db);
    alloc_arena_finish(&s.arena);
    ALLOC_DROP(alloc_heap(), s.places.items, s.places.cap);
    tmail_bufs_drop(&s.names);
    return st;
}
