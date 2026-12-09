// house: counter
// The relay's wire (relay/mod.rs): ToSession and FromSession as postcard 1.1 writes them, so the
// session, still Rust, reads what a PC writes and the other way round. Every field goes in the
// order its Rust struct or variant declares it; serde gives an enum variant its place in the enum,
// a Result Ok 0 and Err 1, an Option None 0 and Some 1, and a HashSet a sequence.
//
// Reading refuses what postcard refuses: a varint too long or past its type, a bool or an Option's
// tag that isn't 0 or 1, a variant past the enum's end, text that isn't UTF-8, and a length past
// the bytes left (so a frame can't make it hold more than the frame). Bytes after the message are
// passed over, as postcard's from_bytes passes them over.
#include "tmail.h"

#include <mbedtls/platform_util.h>
#include <string.h>

// --- Writing ---------------------------------------------------------------------------------------

static void put_varint(struct buf *out, uint64_t n) {
    while (n >= 0x80) {
        buf_put_byte(out, (char)(uint8_t)((n & 0x7FU) | 0x80U));
        n >>= 7U;
    }
    buf_put_byte(out, (char)(uint8_t)n);
}

static void put_i64(struct buf *out, int64_t n) {
    // Zigzag: 0, -1, 1, -2 ... as 0, 1, 2, 3 ...
    uint64_t u = (uint64_t)n;
    put_varint(out, (u << 1U) ^ (n < 0 ? UINT64_MAX : 0));
}

static void put_bool(struct buf *out, bool b) {
    buf_put_byte(out, b ? 1 : 0);
}

static void put_bytes(struct buf *out, str s) {
    put_varint(out, s.len);
    buf_put(out, s);
}

static void put_buf(struct buf *out, const struct buf *b) {
    put_bytes(out, buf_str(b));
}

static void put_bufs(struct buf *out, const struct tmail_bufs *list) {
    put_varint(out, list->len);
    for (size_t i = 0; i < list->len; i++) {
        put_buf(out, &list->items[i]);
    }
}

static void put_u32s(struct buf *out, const struct tmail_u32s *list) {
    put_varint(out, list->len);
    for (size_t i = 0; i < list->len; i++) {
        put_varint(out, list->items[i]);
    }
}

static void put_flags(struct buf *out, const struct tmail_flags *f) {
    put_bool(out, f->seen);
    put_bool(out, f->flagged);
    put_bool(out, f->answered);
    put_bool(out, f->draft);
    put_bufs(out, &f->tags);
}

static void put_header(struct buf *out, const struct tmail_header *h) {
    put_varint(out, h->uid);
    const struct tmail_summary *s = &h->summary;
    put_buf(out, &s->message_id);
    put_buf(out, &s->in_reply_to);
    put_buf(out, &s->references);
    put_i64(out, s->date);
    put_buf(out, &s->from.name);
    put_buf(out, &s->from.addr);
    put_buf(out, &s->to);
    put_buf(out, &s->cc);
    put_buf(out, &s->subject);
    put_bool(out, s->attachments);
    put_flags(out, &h->flags);
    put_varint(out, h->size);
}

static void put_headers(struct buf *out, const struct tmail_headers *list) {
    put_varint(out, list->len);
    for (size_t i = 0; i < list->len; i++) {
        put_header(out, &list->items[i]);
    }
}

static void put_folder(struct buf *out, const struct tmail_folder *f) {
    put_buf(out, &f->name);
    put_buf(out, &f->shown);
    put_bool(out, f->has_delimiter);
    if (f->has_delimiter) {
        put_buf(out, &f->delimiter);
    }
    // Role's variants are the C enum's order, none past them.
    put_bool(out, f->role != tmail_folder_none);
    if (f->role != tmail_folder_none) {
        put_varint(out, f->role);
    }
    put_bool(out, f->selectable);
    put_varint(out, f->unread);
    put_varint(out, f->total);
}

static void put_request(struct buf *out, const struct tmail_request *r) {
    put_varint(out, r->kind);
    switch (r->kind) {
    case tmail_request_folders:
        break;
    case tmail_request_sync:
        put_buf(out, &r->folder);
        put_varint(out, r->known.uidvalidity);
        put_varint(out, r->known.low);
        put_varint(out, r->known.high);
        put_varint(out, r->count);
        break;
    case tmail_request_older:
        put_buf(out, &r->folder);
        put_varint(out, r->below);
        put_varint(out, r->count);
        break;
    case tmail_request_body:
        put_buf(out, &r->folder);
        put_varint(out, r->uid);
        put_varint(out, r->uidvalidity);
        break;
    case tmail_request_flag:
        put_buf(out, &r->folder);
        put_u32s(out, &r->uids);
        put_varint(out, r->flag);
        put_bool(out, r->on);
        put_varint(out, r->uidvalidity);
        break;
    case tmail_request_move:
        put_buf(out, &r->folder);
        put_u32s(out, &r->uids);
        put_buf(out, &r->to);
        put_varint(out, r->uidvalidity);
        break;
    case tmail_request_delete:
    case tmail_request_headers:
        put_buf(out, &r->folder);
        put_u32s(out, &r->uids);
        put_varint(out, r->uidvalidity);
        break;
    case tmail_request_append:
        put_buf(out, &r->folder);
        put_buf(out, &r->raw);
        put_flags(out, &r->flags);
        put_varint(out, r->id);
        put_bool(out, r->retry);
        break;
    case tmail_request_move_back:
        put_buf(out, &r->folder);
        put_varint(out, r->uidvalidity);
        put_varint(out, r->floor);
        put_varint(out, r->moved.len);
        for (size_t i = 0; i < r->moved.len; i++) {
            put_buf(out, &r->moved.items[i].id);
            put_varint(out, r->moved.items[i].size);
        }
        put_buf(out, &r->to);
        break;
    case tmail_request_tag:
        put_buf(out, &r->folder);
        put_u32s(out, &r->uids);
        put_buf(out, &r->tag);
        put_bool(out, r->on);
        put_varint(out, r->uidvalidity);
        break;
    case tmail_request_search:
        put_buf(out, &r->folder);
        put_buf(out, &r->query);
        break;
    case tmail_request_pop:
        put_bufs(out, &r->seen);
        put_bufs(out, &r->remove);
        put_varint(out, r->count);
        put_bool(out, r->first_check);
        break;
    }
}

// Result<Option<Vec<u8>>, String>.
static void put_answer(struct buf *out, enum tmail_answer answer, const struct buf *bytes) {
    put_varint(out, answer == tmail_answer_failed ? 1 : 0);
    if (answer == tmail_answer_failed) {
        put_buf(out, bytes);
        return;
    }
    put_bool(out, answer == tmail_answer_found);
    if (answer == tmail_answer_found) {
        put_buf(out, bytes);
    }
}

// Option<String>.
static void put_error(struct buf *out, bool failed, const struct buf *error) {
    put_bool(out, failed);
    if (failed) {
        put_buf(out, error);
    }
}

static void put_event(struct buf *out, const struct tmail_event *e) {
    put_varint(out, e->kind);
    switch (e->kind) {
    case tmail_event_state:
        put_varint(out, e->state.kind);
        if (e->state.kind == tmail_state_offline) {
            put_buf(out, &e->state.why);
        } else if (e->state.kind == tmail_state_need_password) {
            put_bool(out, e->state.refused);
        }
        break;
    case tmail_event_folders:
        put_varint(out, e->folders.len);
        for (size_t i = 0; i < e->folders.len; i++) {
            put_folder(out, &e->folders.items[i]);
        }
        break;
    case tmail_event_synced: {
        const struct tmail_synced *s = &e->synced;
        put_buf(out, &s->folder);
        put_varint(out, s->uidvalidity);
        put_bool(out, s->reset);
        put_headers(out, &s->new_headers);
        put_varint(out, s->flags.len);
        for (size_t i = 0; i < s->flags.len; i++) {
            put_varint(out, s->flags.items[i].uid);
            put_flags(out, &s->flags.items[i].flags);
        }
        put_bool(out, s->checked);
        if (s->checked) {
            put_varint(out, s->checked_low);
            put_varint(out, s->checked_high);
        }
        put_varint(out, s->low);
        put_varint(out, s->high);
        put_varint(out, s->unread);
        put_varint(out, s->total);
        break;
    }
    case tmail_event_older:
        put_buf(out, &e->folder);
        put_headers(out, &e->headers);
        put_varint(out, e->low);
        break;
    case tmail_event_body:
        put_buf(out, &e->folder);
        put_varint(out, e->uid);
        put_answer(out, e->answer, &e->bytes);
        break;
    case tmail_event_searched:
        put_buf(out, &e->folder);
        put_buf(out, &e->query);
        put_headers(out, &e->headers);
        break;
    case tmail_event_done:
    case tmail_event_changed:
        put_buf(out, &e->folder);
        break;
    case tmail_event_moved:
        put_buf(out, &e->folder);
        put_varint(out, e->uidvalidity);
        put_u32s(out, &e->uids);
        put_buf(out, &e->to);
        put_varint(out, e->to_uidvalidity);
        put_varint(out, e->floor);
        break;
    case tmail_event_moved_back:
        put_buf(out, &e->folder);
        put_buf(out, &e->to);
        put_u32s(out, &e->uids);
        put_varint(out, e->count);
        break;
    case tmail_event_deleted:
        put_buf(out, &e->folder);
        put_u32s(out, &e->uids);
        put_bool(out, e->all);
        break;
    case tmail_event_waiting:
        put_varint(out, e->count);
        break;
    case tmail_event_appended:
        put_buf(out, &e->folder);
        put_varint(out, e->id);
        put_error(out, e->failed, &e->error);
        break;
    case tmail_event_headers:
        put_buf(out, &e->folder);
        put_headers(out, &e->headers);
        break;
    case tmail_event_failed:
        put_buf(out, &e->what);
        put_buf(out, &e->error);
        break;
    case tmail_event_popped: {
        const struct tmail_popped *p = &e->popped;
        put_varint(out, p->new_ids.len);
        for (size_t i = 0; i < p->new_ids.len; i++) {
            put_buf(out, &p->new_ids.items[i]);
            put_buf(out, &p->new_raws.items[i]);
        }
        put_bufs(out, &p->skipped);
        put_bufs(out, &p->on_server);
        put_bufs(out, &p->deleted);
        put_bool(out, p->more);
        break;
    }
    }
}

void tmail_relay_encode_to(const struct tmail_to_session *m, struct buf *out) {
    put_varint(out, m->kind);
    switch (m->kind) {
    case tmail_to_session_token:
        put_buf(out, &m->text);
        break;
    case tmail_to_session_open:
    case tmail_to_session_close:
    case tmail_to_session_retry:
        put_buf(out, &m->account);
        break;
    case tmail_to_session_request:
        put_buf(out, &m->account);
        put_request(out, &m->request);
        break;
    case tmail_to_session_send:
        put_buf(out, &m->account);
        put_varint(out, m->id);
        put_buf(out, &m->text);
        put_bufs(out, &m->to);
        put_buf(out, &m->raw);
        break;
    case tmail_to_session_credential:
        put_buf(out, &m->account);
        put_buf(out, &m->text);
        break;
    case tmail_to_session_search_archive:
        put_varint(out, m->id);
        put_buf(out, &m->text);
        break;
    case tmail_to_session_read_archived:
        put_varint(out, m->id);
        put_i64(out, m->message);
        break;
    }
}

void tmail_relay_encode_from(const struct tmail_from_session *m, struct buf *out) {
    put_varint(out, m->kind);
    switch (m->kind) {
    case tmail_from_session_accounts:
        put_bufs(out, &m->accounts);
        break;
    case tmail_from_session_event:
        put_buf(out, &m->account);
        put_event(out, &m->event);
        break;
    case tmail_from_session_sent:
        put_buf(out, &m->account);
        put_varint(out, m->id);
        put_error(out, m->failed, &m->error);
        break;
    case tmail_from_session_found:
        put_varint(out, m->id);
        put_varint(out, m->failed ? 1 : 0);
        if (m->failed) {
            put_buf(out, &m->error);
            break;
        }
        put_varint(out, m->found.len);
        for (size_t i = 0; i < m->found.len; i++) {
            const struct tmail_found *f = &m->found.items[i];
            put_i64(out, f->id);
            put_i64(out, f->date);
            put_buf(out, &f->sender);
            put_buf(out, &f->subject);
            put_varint(out, f->places.len);
            for (size_t k = 0; k < f->places.len; k++) {
                put_buf(out, &f->places.items[k].account);
                put_buf(out, &f->places.items[k].folder);
                put_bool(out, f->places.items[k].still);
            }
        }
        break;
    case tmail_from_session_archived:
        put_varint(out, m->id);
        put_answer(out, m->answer, &m->bytes);
        break;
    }
}

// --- Reading ---------------------------------------------------------------------------------------

struct reader {
    str s;
    size_t at;
    bool ok; // nothing has failed yet; once false, every read gives zeros
    struct allocator *a;
};

static size_t left(const struct reader *r) {
    return tmail_size_sub(r->s.len, r->at);
}

static bool fail(struct reader *r) {
    r->ok = false;
    return false;
}

// A varint of at most max_bytes bytes, whose last may hold at most last_max: postcard's checks.
static uint64_t get_varint(struct reader *r, unsigned max_bytes, uint8_t last_max) {
    uint64_t n = 0;
    unsigned shift = 0;
    for (unsigned i = 1; r->ok && i <= max_bytes; i++, shift += 7U) {
        if (left(r) == 0) {
            fail(r);
            break;
        }
        uint8_t b = (uint8_t)r->s.ptr[r->at];
        r->at = tmail_size_add(r->at, 1);
        n |= (uint64_t)(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) {
            if (i == max_bytes && b > last_max) {
                break;
            }
            return n;
        }
    }
    fail(r);
    return 0;
}

static uint32_t get_u32(struct reader *r) {
    return (uint32_t)get_varint(r, 5, 0x0F);
}

static uint64_t get_u64(struct reader *r) {
    return get_varint(r, 10, 0x01);
}

static int64_t get_i64(struct reader *r) {
    uint64_t u = get_u64(r);
    uint64_t half = u >> 1U;
    return (int64_t)(half ^ ((u & 1U) != 0 ? UINT64_MAX : 0));
}

static bool get_bool(struct reader *r) {
    if (!r->ok || left(r) == 0) {
        return fail(r);
    }
    uint8_t b = (uint8_t)r->s.ptr[r->at];
    r->at = tmail_size_add(r->at, 1);
    if (b > 1) {
        return fail(r);
    }
    return b == 1;
}

// A variant's place, which must be under n.
static uint32_t get_variant(struct reader *r, uint32_t n) {
    uint32_t v = get_u32(r);
    if (r->ok && v >= n) {
        fail(r);
        return 0;
    }
    return v;
}

// A length that the bytes left could hold (each item takes at least one byte).
static size_t get_len(struct reader *r) {
    uint64_t n = get_u64(r);
    if (r->ok && n > left(r)) {
        fail(r);
        return 0;
    }
    return (size_t)n;
}

static str get_raw(struct reader *r) {
    size_t n = get_len(r);
    if (!r->ok) {
        return (str){0};
    }
    str s = str_slice(r->s, r->at, n);
    r->at = tmail_size_add(r->at, n);
    return s;
}

static bool relay_valid_utf8(str s) {
    static const char replacement[] = "\xEF\xBF\xBD";
    size_t at = 0;
    while (at < s.len) {
        size_t from = at;
        if (tmail_utf8_next(s, &at) == 0xFFFD &&
            !str_eq(str_slice(s, from, tmail_size_sub(at, from)), (str){replacement, 3})) {
            return false;
        }
    }
    return true;
}

static void get_bytes(struct reader *r, struct buf *out) {
    buf_put(out, get_raw(r));
}

static void get_text(struct reader *r, struct buf *out) {
    str s = get_raw(r);
    if (r->ok && !relay_valid_utf8(s)) {
        fail(r);
        return;
    }
    buf_put(out, s);
}

static void get_texts(struct reader *r, struct tmail_bufs *out) {
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        struct buf *b = DECL_PUSH(*out, r->a);
        buf_init(b, r->a);
        get_text(r, b);
    }
}

static void get_u32s(struct reader *r, struct tmail_u32s *out) {
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        *DECL_PUSH(*out, r->a) = get_u32(r);
    }
}

static void get_flags(struct reader *r, struct tmail_flags *f) {
    f->seen = get_bool(r);
    f->flagged = get_bool(r);
    f->answered = get_bool(r);
    f->draft = get_bool(r);
    get_texts(r, &f->tags);
}

static void get_header(struct reader *r, struct tmail_header *h) {
    h->uid = get_u32(r);
    struct tmail_summary *s = &h->summary;
    get_text(r, &s->message_id);
    get_text(r, &s->in_reply_to);
    get_text(r, &s->references);
    s->date = get_i64(r);
    get_text(r, &s->from.name);
    get_text(r, &s->from.addr);
    get_text(r, &s->to);
    get_text(r, &s->cc);
    get_text(r, &s->subject);
    s->attachments = get_bool(r);
    get_flags(r, &h->flags);
    h->size = get_u32(r);
}

static void get_headers(struct reader *r, struct tmail_headers *out) {
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        struct tmail_header *h = DECL_PUSH(*out, r->a);
        tmail_header_init(h, r->a);
        get_header(r, h);
    }
}

static void get_folder(struct reader *r, struct tmail_folder *f) {
    get_text(r, &f->name);
    get_text(r, &f->shown);
    f->has_delimiter = get_bool(r);
    if (f->has_delimiter) {
        get_text(r, &f->delimiter);
    }
    f->role = tmail_folder_none;
    if (get_bool(r)) {
        f->role = (enum tmail_folder_role)get_variant(r, tmail_folder_none);
    }
    f->selectable = get_bool(r);
    f->unread = get_u32(r);
    f->total = get_u32(r);
}

static void get_request(struct reader *r, struct tmail_request *q) {
    q->kind = (enum tmail_request_kind)get_variant(r, tmail_request_pop + 1);
    if (!r->ok) {
        return;
    }
    switch (q->kind) {
    case tmail_request_folders:
        break;
    case tmail_request_sync:
        get_text(r, &q->folder);
        q->known.uidvalidity = get_u32(r);
        q->known.low = get_u32(r);
        q->known.high = get_u32(r);
        q->count = get_u32(r);
        break;
    case tmail_request_older:
        get_text(r, &q->folder);
        q->below = get_u32(r);
        q->count = get_u32(r);
        break;
    case tmail_request_body:
        get_text(r, &q->folder);
        q->uid = get_u32(r);
        q->uidvalidity = get_u32(r);
        break;
    case tmail_request_flag:
        get_text(r, &q->folder);
        get_u32s(r, &q->uids);
        q->flag = (enum tmail_flag_kind)get_variant(r, tmail_flag_answered + 1);
        q->on = get_bool(r);
        q->uidvalidity = get_u32(r);
        break;
    case tmail_request_move:
        get_text(r, &q->folder);
        get_u32s(r, &q->uids);
        get_text(r, &q->to);
        q->uidvalidity = get_u32(r);
        break;
    case tmail_request_delete:
    case tmail_request_headers:
        get_text(r, &q->folder);
        get_u32s(r, &q->uids);
        q->uidvalidity = get_u32(r);
        break;
    case tmail_request_append:
        get_text(r, &q->folder);
        get_bytes(r, &q->raw);
        get_flags(r, &q->flags);
        q->id = get_u64(r);
        q->retry = get_bool(r);
        break;
    case tmail_request_move_back: {
        get_text(r, &q->folder);
        q->uidvalidity = get_u32(r);
        q->floor = get_u32(r);
        size_t n = get_len(r);
        for (size_t i = 0; r->ok && i < n; i++) {
            struct tmail_moved_id *m = DECL_PUSH(q->moved, r->a);
            buf_init(&m->id, r->a);
            get_text(r, &m->id);
            m->size = get_u32(r);
        }
        get_text(r, &q->to);
        break;
    }
    case tmail_request_tag:
        get_text(r, &q->folder);
        get_u32s(r, &q->uids);
        get_text(r, &q->tag);
        q->on = get_bool(r);
        q->uidvalidity = get_u32(r);
        break;
    case tmail_request_search:
        get_text(r, &q->folder);
        get_text(r, &q->query);
        break;
    case tmail_request_pop:
        get_texts(r, &q->seen);
        get_texts(r, &q->remove);
        q->count = get_u32(r);
        q->first_check = get_bool(r);
        break;
    }
}

static void get_answer(struct reader *r, enum tmail_answer *answer, struct buf *bytes) {
    if (get_variant(r, 2) == 1) {
        *answer = tmail_answer_failed;
        get_text(r, bytes);
        return;
    }
    *answer = tmail_answer_gone;
    if (get_bool(r)) {
        *answer = tmail_answer_found;
        get_bytes(r, bytes);
    }
}

static void get_error(struct reader *r, bool *failed, struct buf *error) {
    *failed = get_bool(r);
    if (*failed) {
        get_text(r, error);
    }
}

static void get_synced(struct reader *r, struct tmail_synced *s) {
    get_text(r, &s->folder);
    s->uidvalidity = get_u32(r);
    s->reset = get_bool(r);
    get_headers(r, &s->new_headers);
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        struct tmail_uid_flags *u = DECL_PUSH(s->flags, r->a);
        *u = (struct tmail_uid_flags){.uid = get_u32(r)};
        get_flags(r, &u->flags);
    }
    s->checked = get_bool(r);
    if (s->checked) {
        s->checked_low = get_u32(r);
        s->checked_high = get_u32(r);
    }
    s->low = get_u32(r);
    s->high = get_u32(r);
    s->unread = get_u32(r);
    s->total = get_u32(r);
}

static void get_popped(struct reader *r, struct tmail_popped *p) {
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        struct buf *id = DECL_PUSH(p->new_ids, r->a);
        buf_init(id, r->a);
        get_text(r, id);
        struct buf *raw = DECL_PUSH(p->new_raws, r->a);
        buf_init(raw, r->a);
        get_bytes(r, raw);
    }
    get_texts(r, &p->skipped);
    get_texts(r, &p->on_server);
    get_texts(r, &p->deleted);
    p->more = get_bool(r);
}

static void get_event(struct reader *r, struct tmail_event *e) {
    // Made first whatever comes, so the caller drops what was read when the rest fails.
    enum tmail_event_kind kind = (enum tmail_event_kind)get_variant(r, tmail_event_popped + 1);
    tmail_event_init(e, r->ok ? kind : tmail_event_state, r->a);
    if (!r->ok) {
        return;
    }
    switch (kind) {
    case tmail_event_state:
        e->state.kind = (enum tmail_state_kind)get_variant(r, tmail_state_need_password + 1);
        if (e->state.kind == tmail_state_offline) {
            get_text(r, &e->state.why);
        } else if (e->state.kind == tmail_state_need_password) {
            e->state.refused = get_bool(r);
        }
        break;
    case tmail_event_folders: {
        size_t n = get_len(r);
        for (size_t i = 0; r->ok && i < n; i++) {
            struct tmail_folder *f = DECL_PUSH(e->folders, r->a);
            tmail_folder_init(f, r->a);
            get_folder(r, f);
        }
        break;
    }
    case tmail_event_synced:
        get_synced(r, &e->synced);
        break;
    case tmail_event_older:
        get_text(r, &e->folder);
        get_headers(r, &e->headers);
        e->low = get_u32(r);
        break;
    case tmail_event_body:
        get_text(r, &e->folder);
        e->uid = get_u32(r);
        get_answer(r, &e->answer, &e->bytes);
        break;
    case tmail_event_searched:
        get_text(r, &e->folder);
        get_text(r, &e->query);
        get_headers(r, &e->headers);
        break;
    case tmail_event_done:
    case tmail_event_changed:
        get_text(r, &e->folder);
        break;
    case tmail_event_moved:
        get_text(r, &e->folder);
        e->uidvalidity = get_u32(r);
        get_u32s(r, &e->uids);
        get_text(r, &e->to);
        e->to_uidvalidity = get_u32(r);
        e->floor = get_u32(r);
        break;
    case tmail_event_moved_back:
        get_text(r, &e->folder);
        get_text(r, &e->to);
        get_u32s(r, &e->uids);
        e->count = get_u64(r);
        break;
    case tmail_event_deleted:
        get_text(r, &e->folder);
        get_u32s(r, &e->uids);
        e->all = get_bool(r);
        break;
    case tmail_event_waiting:
        e->count = get_u64(r);
        break;
    case tmail_event_appended:
        get_text(r, &e->folder);
        e->id = get_u64(r);
        get_error(r, &e->failed, &e->error);
        break;
    case tmail_event_headers:
        get_text(r, &e->folder);
        get_headers(r, &e->headers);
        break;
    case tmail_event_failed:
        get_text(r, &e->what);
        get_text(r, &e->error);
        break;
    case tmail_event_popped:
        get_popped(r, &e->popped);
        break;
    }
}

bool tmail_relay_decode_to(str frame, struct tmail_to_session *out, struct allocator *a) {
    struct reader r = {.s = frame, .ok = true, .a = a};
    enum tmail_to_session_kind kind =
        (enum tmail_to_session_kind)get_variant(&r, tmail_to_session_read_archived + 1);
    tmail_to_session_init(out, r.ok ? kind : tmail_to_session_token, a);
    if (!r.ok) {
        return false;
    }
    switch (kind) {
    case tmail_to_session_token:
        get_text(&r, &out->text);
        break;
    case tmail_to_session_open:
    case tmail_to_session_close:
    case tmail_to_session_retry:
        get_text(&r, &out->account);
        break;
    case tmail_to_session_request:
        get_text(&r, &out->account);
        get_request(&r, &out->request);
        break;
    case tmail_to_session_send:
        get_text(&r, &out->account);
        out->id = get_u64(&r);
        get_text(&r, &out->text);
        get_texts(&r, &out->to);
        get_bytes(&r, &out->raw);
        break;
    case tmail_to_session_credential:
        get_text(&r, &out->account);
        get_text(&r, &out->text);
        break;
    case tmail_to_session_search_archive:
        out->id = get_u64(&r);
        get_text(&r, &out->text);
        break;
    case tmail_to_session_read_archived:
        out->id = get_u64(&r);
        out->message = get_i64(&r);
        break;
    }
    if (!r.ok) {
        tmail_to_session_drop(out);
        tmail_to_session_init(out, tmail_to_session_token, a);
    }
    return r.ok;
}

static void get_found(struct reader *r, struct tmail_founds *out) {
    size_t n = get_len(r);
    for (size_t i = 0; r->ok && i < n; i++) {
        struct tmail_found *f = DECL_PUSH(*out, r->a);
        tmail_found_init(f, r->a);
        f->id = get_i64(r);
        f->date = get_i64(r);
        get_text(r, &f->sender);
        get_text(r, &f->subject);
        size_t places = get_len(r);
        for (size_t k = 0; r->ok && k < places; k++) {
            struct tmail_place *p = DECL_PUSH(f->places, r->a);
            buf_init(&p->account, r->a);
            buf_init(&p->folder, r->a);
            get_text(r, &p->account);
            get_text(r, &p->folder);
            p->still = get_bool(r);
        }
    }
}

bool tmail_relay_decode_from(str frame, struct tmail_from_session *out, struct allocator *a) {
    struct reader r = {.s = frame, .ok = true, .a = a};
    enum tmail_from_session_kind kind =
        (enum tmail_from_session_kind)get_variant(&r, tmail_from_session_archived + 1);
    tmail_from_session_init(out, r.ok ? kind : tmail_from_session_accounts, a);
    if (!r.ok) {
        return false;
    }
    switch (kind) {
    case tmail_from_session_accounts:
        get_texts(&r, &out->accounts);
        break;
    case tmail_from_session_event:
        get_text(&r, &out->account);
        tmail_event_drop(&out->event);
        get_event(&r, &out->event);
        break;
    case tmail_from_session_sent:
        get_text(&r, &out->account);
        out->id = get_u64(&r);
        get_error(&r, &out->failed, &out->error);
        break;
    case tmail_from_session_found:
        out->id = get_u64(&r);
        out->failed = get_variant(&r, 2) == 1;
        if (out->failed) {
            get_text(&r, &out->error);
        } else {
            get_found(&r, &out->found);
        }
        break;
    case tmail_from_session_archived:
        out->id = get_u64(&r);
        get_answer(&r, &out->answer, &out->bytes);
        break;
    }
    if (!r.ok) {
        tmail_from_session_drop(out);
        tmail_from_session_init(out, tmail_from_session_accounts, a);
    }
    return r.ok;
}

// --- The messages' lives -----------------------------------------------------------------------------

void tmail_to_session_init(struct tmail_to_session *m, enum tmail_to_session_kind kind, struct allocator *a) {
    *m = (struct tmail_to_session){.kind = kind};
    buf_init(&m->account, a);
    buf_init(&m->text, a);
    buf_init(&m->raw, a);
    m->to.a = a;
    tmail_request_init(&m->request, tmail_request_folders, a);
}

void tmail_to_session_drop(struct tmail_to_session *m) {
    if (m->text.ptr != nullptr) {
        mbedtls_platform_zeroize(m->text.ptr, m->text.len);
    }
    buf_drop(&m->account);
    buf_drop(&m->text);
    buf_drop(&m->raw);
    tmail_bufs_drop(&m->to);
    tmail_request_drop(&m->request);
}

void tmail_found_init(struct tmail_found *f, struct allocator *a) {
    *f = (struct tmail_found){0};
    buf_init(&f->sender, a);
    buf_init(&f->subject, a);
    f->places.a = a;
}

void tmail_founds_drop(struct tmail_founds *list) {
    for (size_t i = 0; i < list->len; i++) {
        struct tmail_found *f = &list->items[i];
        buf_drop(&f->sender);
        buf_drop(&f->subject);
        for (size_t k = 0; k < f->places.len; k++) {
            buf_drop(&f->places.items[k].account);
            buf_drop(&f->places.items[k].folder);
        }
        if (f->places.items != nullptr) {
            ALLOC_DROP(f->places.a, f->places.items, f->places.cap);
        }
    }
    if (list->items != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_founds){.a = list->a};
}

void tmail_from_session_init(struct tmail_from_session *m, enum tmail_from_session_kind kind, struct allocator *a) {
    *m = (struct tmail_from_session){.kind = kind};
    buf_init(&m->account, a);
    buf_init(&m->error, a);
    buf_init(&m->bytes, a);
    m->accounts.a = a;
    m->found.a = a;
    tmail_event_init(&m->event, tmail_event_state, a);
}

void tmail_from_session_drop(struct tmail_from_session *m) {
    buf_drop(&m->account);
    buf_drop(&m->error);
    buf_drop(&m->bytes);
    tmail_bufs_drop(&m->accounts);
    tmail_founds_drop(&m->found);
    tmail_event_drop(&m->event);
}
