// An archived message as genesis's wad writes it (genesis_wad's src/tuimail.c): its records of the three types, and how
// a test brings them in, as a birth's loader does (src/born.c).
#ifndef TMAIL_TEST_ARCHIVED_H
#define TMAIL_TEST_ARCHIVED_H

#include "../src/keys.h"
#include "../src/store.h"

struct archived_rows {
    struct tmail_rec_keyed message, body;
    struct tmail_rec_keyed *parts;
    size_t parts_len;
};

static str archived_text(struct allocator *a, const struct lang_desc *desc, const void *record) {
    struct buf bytes;
    buf_init(&bytes, a);
    lang_encode(desc, record, &bytes);
    return buf_str(&bytes);
}

// m's account, uid, date and what else is known of it, and the message whole, as their rows.
static void archived_rows(struct allocator *a, struct tmail_rec_message m, str raw, struct archived_rows *out) {
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    struct buf key, place, order;
    buf_init(&key, a);
    buf_init(&place, a);
    buf_init(&order, a);
    tmail_key(&key, m.account, &folder, &m.uid);
    tmail_orders(m.account, folder, m.date, m.uid, &place, &order);
    m.folder = folder;
    m.size = (uint32_t)raw.len;
    m.place = buf_str(&place);
    m.account_order = buf_str(&order);
    *out = (struct archived_rows){.parts_len = raw.len <= TMAIL_INLINE_BODY ? 0 : (raw.len - 1) / TMAIL_BODY_PART + 1};
    out->message = (struct tmail_rec_keyed){buf_str(&key), archived_text(a, &tmail_rec_message_desc, &m)};
    out->parts = ALLOC_ZEROED(a, struct tmail_rec_keyed, out->parts_len + 1);
    for (size_t i = 0; i < out->parts_len; i++) {
        size_t at = i * TMAIL_BODY_PART;
        const struct tmail_rec_body_part part = {
            .raw = str_slice(raw, at, raw.len - at < TMAIL_BODY_PART ? raw.len - at : TMAIL_BODY_PART)};
        struct buf part_key;
        buf_init(&part_key, a);
        tmail_key_part(&part_key, buf_str(&key), (uint32_t)i);
        out->parts[i] =
            (struct tmail_rec_keyed){buf_str(&part_key), archived_text(a, &tmail_rec_body_part_desc, &part)};
    }
    const struct tmail_rec_body body = {.raw = out->parts_len == 0 ? raw : STR(""),
                                        .parts = (uint32_t)out->parts_len,
                                        .size = raw.len,
                                        .hash = out->parts_len == 0 ? 0 : tmail_hash(TMAIL_HASH_START, raw)};
    out->body = (struct tmail_rec_keyed){buf_str(&key), archived_text(a, &tmail_rec_body_desc, &body)};
}

[[maybe_unused]] static bool archived_bring(const struct tmail_store *s, struct tmail_rec_message m, str raw) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct archived_rows r;
    archived_rows(&arena.allocator, m, raw, &r);
    size_t put = 0;
    struct error err;
    bool in = tmail_bring(&s->line, STR("tuimail.body-part"), r.parts, r.parts_len, &put, &err) == status_ok &&
              tmail_bring(&s->line, STR("tuimail.message"), &r.message, 1, &put, &err) == status_ok &&
              tmail_bring_bodies(&s->line, &r.body, 1, &put, &err) == status_ok && put == r.parts_len + 2;
    alloc_arena_finish(&arena);
    return in;
}

#endif
