// The mail archive as it is brought in, with its words: a birth's or a release's files (<house>\born\, ix/wad's
// wad_born.h) and the bodies on the house's log from before (brought.c). A message's words, and what its record lacks,
// are made here from its body on its way in, so what is in the database is searched from then on; the parts of a big one
// are in before it. A load cut off anywhere is run again from the start, and makes and puts what is missing alone. What
// the job that fetches the mail (fetch.h) has archived by itself by then isn't put a second time under another number:
// where the session saw it goes to ix's own.
#include <platform.h>
#include <wad_born.h>

#include "keys.h"
#include "store.h"

// What one call puts at most, about: well inside one change.
enum : size_t { BORN_RECORDS = 256, BORN_PUTS = 64, BORN_BYTES = (size_t)256 * 1024 };
// What a part's key has past its body's (tmail_key_part).
enum : size_t { BORN_PART_SUFFIX = 5 };

// ---- records put

enum status tmail_bring(const struct lang_line *line, str type, const struct tmail_rec_keyed *records, size_t count,
                        size_t *put, struct error *err) {
    enum status st = status_ok;
    for (size_t at = 0; st == status_ok && at < count;) {
        size_t n = 0;
        for (size_t bytes = 0; at + n < count && n < BORN_RECORDS && bytes < BORN_BYTES; n++) {
            bytes += records[at + n].bytes.len;
        }
        const struct tmail_rec_bring_ask ask = {
            .type = type, .records = {(struct tmail_rec_keyed *)&records[at], n}}; // only read
        struct tmail_rec_bring_answer got = {};
        st = tmail_line_ask(line, &tmail_rec_bring_call, alloc_heap(), &ask, &got, err);
        *put += got.put;
        at += n;
    }
    return st;
}

enum status tmail_bring_there(const struct lang_line *line, str type, const struct tmail_rec_keyed *records,
                              size_t count, bool *there, struct error *err) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_missing_ask ask = {.type = type};
    for (size_t i = 0; i < count; i++) {
        lang_strs_push(&arena.allocator, &ask.keys, records[i].key);
        there[i] = true;
    }
    struct tmail_rec_missing_answer got = {};
    enum status st = tmail_line_ask(line, &tmail_rec_missing_call, &arena.allocator, &ask, &got, err);
    for (size_t i = 0; st == status_ok && i < got.at.len; i++) {
        if (got.at.items[i] < count) {
            there[got.at.items[i]] = false;
        }
    }
    alloc_arena_finish(&arena);
    return st;
}

// The counter whose record says that what lay on the house's log is in.
#define BORN_LOG_BROUGHT STR("log:brought")

enum status tmail_brought_done(const struct lang_line *line, bool *done, struct error *err) {
    const struct tmail_rec_keyed mark = {.key = BORN_LOG_BROUGHT};
    return tmail_bring_there(line, STR("tuimail.counter"), &mark, 1, done, err);
}

enum status tmail_brought_say(const struct lang_line *line, struct error *err) {
    struct buf one;
    buf_init(&one, alloc_heap());
    lang_encode(&tmail_rec_counter_desc, &(struct tmail_rec_counter){.last = 1}, &one);
    const struct tmail_rec_keyed mark = {.key = BORN_LOG_BROUGHT, .bytes = buf_str(&one)};
    size_t put = 0;
    enum status st = tmail_bring(line, STR("tuimail.counter"), &mark, 1, &put, err);
    buf_drop(&one);
    return st;
}

// ---- a message's words

// Whether key is an archived message's: its folder, after its account, is the archive's (keys.h's tmail_key).
static bool born_archived(str key) {
    size_t at = 0, len = 0;
    while (at < key.len && key.ptr[at] >= '0' && key.ptr[at] <= '9' && len < key.len) {
        len = len * 10 + (size_t)(key.ptr[at++] - '0');
    }
    if (at >= key.len || len >= key.len - at) {
        return false;
    }
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    struct buf want;
    buf_init(&want, alloc_heap());
    buf_format(&want, "%zu:%.*s", folder.len, (int)folder.len, folder.ptr);
    bool is = str_starts_with(str_slice(key, at + 1 + len, key.len - at - 1 - len), buf_str(&want));
    buf_drop(&want);
    return is;
}

// The distinct words of text, each its first BORN_WORD bytes at most, as the index keeps one, in the order they come,
// a space between: what a search finds is the same, and nearly every message's are one piece.
enum : size_t { BORN_WORD = 64 };

static void born_words(struct allocator *a, str text, struct lang_strs *pieces) {
    size_t room = 1024, held = 0, at = 0;
    while (room < text.len / 4) {
        room *= 2; // four bytes a word and its space, at the least on the whole: grown when not
    }
    str *seen = ALLOC_ZEROED(a, str, room);
    struct buf piece;
    buf_init(&piece, a);
    for (str word; tmail_next_word(text, &at, &word);) {
        size_t len = word.len < BORN_WORD ? word.len : BORN_WORD;
        while (len < word.len && len > 0 && ((uint8_t)word.ptr[len] & 0xC0U) == 0x80U) {
            len--;
        }
        word = str_slice(word, 0, len);
        size_t slot = (size_t)tmail_hash(TMAIL_HASH_START, word) & (room - 1);
        while (seen[slot].len > 0 && !str_eq(seen[slot], word)) {
            slot = (slot + 1) & (room - 1);
        }
        if (seen[slot].len > 0 || word.len == 0) {
            continue;
        }
        seen[slot] = word;
        if (piece.len + 1 + word.len > TMAIL_WORDS_PIECE) {
            lang_strs_push(a, pieces, buf_str(&piece));
            buf_init(&piece, a);
        }
        if (piece.len > 0) {
            buf_put_byte(&piece, ' ');
        }
        buf_put(&piece, word);
        if (++held * 2 > room) {
            str *grown = ALLOC_ZEROED(a, str, room * 2);
            for (size_t i = 0; i < room; i++) {
                size_t to = (size_t)tmail_hash(TMAIL_HASH_START, seen[i]) & (room * 2 - 1);
                while (seen[i].len > 0 && grown[to].len > 0) {
                    to = (to + 1) & (room * 2 - 1);
                }
                if (seen[i].len > 0) {
                    grown[to] = seen[i];
                }
            }
            seen = grown;
            room *= 2;
        }
    }
    if (piece.len > 0) {
        lang_strs_push(a, pieces, buf_str(&piece));
    }
}

void tmail_archived_of(const struct tmail_archive_made *made, struct allocator *a, struct tmail_rec_archived *m) {
    born_words(a, lang_str_copy(a, buf_str(&made->words)), &m->words);
    m->parsed = made->parsed;
    m->in_reply_to = lang_str_copy(a, buf_str(&made->summary.in_reply_to));
    m->refs = lang_str_copy(a, buf_str(&made->summary.references));
    m->to_list = lang_str_copy(a, buf_str(&made->summary.to));
    m->cc_list = lang_str_copy(a, buf_str(&made->summary.cc));
    m->attachments = made->summary.attachments;
    m->preview = lang_str_copy(a, buf_str(&made->preview));
}

// ---- bodies put

struct born_bodies {
    const struct lang_line *line;
    struct alloc_arena arena; // what is gathered, let go as it is put
    struct tmail_rec_put_archived_ask ask;
    size_t bytes;
    size_t *put;
};

STATUS static enum status born_flush(struct born_bodies *b, struct error *err) {
    struct tmail_rec_put_archived_answer got = {};
    enum status st = b->ask.messages.len == 0 ? status_ok
                                              : tmail_line_ask(b->line, &tmail_rec_put_archived_call,
                                                               &b->arena.allocator, &b->ask, &got, err);
    *b->put += got.put;
    alloc_arena_finish(&b->arena);
    alloc_arena_init(&b->arena, alloc_heap());
    b->ask = (struct tmail_rec_put_archived_ask){};
    b->bytes = 0;
    return st;
}

// The parts of the body at key, each as it is in, put together; *whole false when they aren't what body says.
STATUS static enum status born_whole(const struct lang_line *line, str key, const struct tmail_rec_body *body,
                                     struct buf *raw, bool *whole, struct error *err) {
    struct tmail_rec_body_read_ask ask = {.key = key, .alone = true};
    enum status st = status_ok;
    *whole = true;
    for (; st == status_ok && *whole && ask.part < body->parts; ask.part++) {
        struct tmail_rec_body_read_answer got = {};
        st = tmail_line_ask(line, &tmail_rec_body_read_call, alloc_heap(), &ask, &got, err);
        *whole = got.found;
        buf_put(raw, got.raw);
        lang_clear(alloc_heap(), &tmail_rec_body_read_answer_desc, &got);
    }
    *whole = *whole && raw->len == body->size && tmail_hash(TMAIL_HASH_START, buf_str(raw)) == body->hash;
    return st;
}

STATUS static enum status born_body(struct born_bodies *b, const struct tmail_rec_keyed *k, struct error *err) {
    struct allocator *a = &b->arena.allocator;
    struct tmail_rec_body *body = ALLOC_ZEROED(a, struct tmail_rec_body, 1);
    if (lang_decode(a, &tmail_rec_body_desc, k->bytes, body, err) != status_ok) {
        return status_failed;
    }
    struct buf joined;
    buf_init(&joined, alloc_heap());
    bool whole = true;
    enum status st = body->parts == 0 ? status_ok : born_whole(b->line, k->key, body, &joined, &whole, err);
    struct tmail_archive_made made;
    tmail_archive_made_init(&made, alloc_heap());
    if (st == status_ok && whole) {
        tmail_archive_make(body->parts == 0 ? body->raw : buf_str(&joined), &made);
    }
    buf_drop(&joined);
    if (st == status_ok) {
        struct tmail_rec_archived *m = lang_list_push(a, &tmail_rec_archived_desc, &b->ask.messages);
        m->key = lang_str_copy(a, k->key);
        m->body = body;
        tmail_archived_of(&made, a, m);
        b->bytes += k->bytes.len + made.words.len;
    }
    tmail_archive_made_drop(&made);
    return st == status_ok && (b->ask.messages.len == BORN_PUTS || b->bytes >= BORN_BYTES) ? born_flush(b, err) : st;
}

enum status tmail_bring_bodies(const struct lang_line *line, const struct tmail_rec_keyed *records, size_t count,
                               size_t *put, struct error *err) {
    if (count == 0) {
        return status_ok;
    }
    struct born_bodies b = {.line = line, .put = put};
    bool *there = ALLOC_ZEROED(alloc_heap(), bool, count);
    alloc_arena_init(&b.arena, alloc_heap());
    enum status st = tmail_bring_there(line, STR("tuimail.body"), records, count, there, err);
    for (size_t i = 0; st == status_ok && i < count; i++) {
        if (!there[i]) {
            st = born_archived(records[i].key) ? born_body(&b, &records[i], err)
                                               : tmail_bring(line, STR("tuimail.body"), &records[i], 1, put, err);
        }
    }
    st = st == status_ok ? born_flush(&b, err) : st;
    alloc_arena_finish(&b.arena);
    ALLOC_DROP(alloc_heap(), there, count);
    return st;
}

// ---- a birth's, or a release's

struct born_file {
    const struct lang_line *line;
    str type;
    size_t put;
};

// Of the messages in keyed, n of them, those ix has archived itself are told where the session saw them, and left out
// of keyed; *left is how many aren't.
STATUS static enum status born_own(const struct lang_line *line, struct tmail_rec_keyed *keyed, size_t n, size_t *left,
                                   struct error *err) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct allocator *a = &arena.allocator;
    struct tmail_rec_message *m = ALLOC_ZEROED(a, struct tmail_rec_message, n + 1);
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < n; i++) {
        st = lang_decode(a, &tmail_rec_message_desc, keyed[i].bytes, &m[i], err);
    }
    *left = 0;
    for (size_t at = 0; st == status_ok && at < n;) {
        struct tmail_rec_in_archive_ask ask = {.account = m[at].account};
        struct tmail_rec_in_archive_answer got = {};
        for (size_t i = at; i < n && ask.messages.len < BORN_RECORDS && str_eq(m[i].account, ask.account); i++) {
            *(struct tmail_rec_likeness *)lang_list_push(a, &tmail_rec_likeness_desc, &ask.messages) =
                (struct tmail_rec_likeness){.message_id = m[i].message_id, .size = m[i].size};
        }
        st = tmail_line_ask(line, &tmail_rec_in_archive_call, a, &ask, &got, err);
        for (size_t i = 0; st == status_ok && i < ask.messages.len; i++, at++) {
            const bool own =
                i < got.found.len && got.found.items[i].here && got.found.items[i].number >= TMAIL_ARCHIVE_FIRST;
            if (!own) {
                keyed[(*left)++] = keyed[at];
            } else if (m[at].archived.len > 0) {
                const struct tmail_rec_keep_archived_ask keep = {.account = ask.account,
                                                                 .number = got.found.items[i].number,
                                                                 .at = m[at].kept_at,
                                                                 .places = m[at].archived};
                st = tmail_line_ask(line, &tmail_rec_keep_archived_call, a, &keep,
                                    &(struct tmail_rec_keep_archived_answer){}, err);
            }
        }
    }
    alloc_arena_finish(&arena);
    return st;
}

// Of an archive's bodies in keyed, or their parts, those whose message was left out are left out too.
STATUS static enum status born_with_message(const struct lang_line *line, struct tmail_rec_keyed *keyed, size_t n,
                                            bool parts, size_t *left, struct error *err) {
    const size_t suffix = parts ? BORN_PART_SUFFIX : 0;
    struct tmail_rec_keyed *of = ALLOC_ZEROED(alloc_heap(), struct tmail_rec_keyed, n + 1);
    bool *there = ALLOC_ZEROED(alloc_heap(), bool, n + 1);
    for (size_t i = 0; i < n; i++) {
        of[i].key = str_slice(keyed[i].key, 0, keyed[i].key.len > suffix ? keyed[i].key.len - suffix : 0);
    }
    *left = 0;
    enum status st = tmail_bring_there(line, STR("tuimail.message"), of, n, there, err);
    for (size_t i = 0; st == status_ok && i < n; i++) {
        if (there[i] || !born_archived(of[i].key)) {
            keyed[(*left)++] = keyed[i];
        }
    }
    ALLOC_DROP(alloc_heap(), there, n + 1);
    ALLOC_DROP(alloc_heap(), of, n + 1);
    return st;
}

STATUS static enum status born_put(void *ctx, const struct wad_born_record *records, size_t count,
                                   struct error *err) {
    struct born_file *f = ctx;
    if (count == 0) {
        return status_ok;
    }
    struct tmail_rec_keyed *keyed = ALLOC(alloc_heap(), struct tmail_rec_keyed, count);
    bool *there = ALLOC_ZEROED(alloc_heap(), bool, count);
    for (size_t i = 0; i < count; i++) {
        keyed[i] = (struct tmail_rec_keyed){.key = records[i].key, .bytes = records[i].bytes};
    }
    const bool bodies = str_eq(f->type, STR(WAD_BORN_TUIMAIL_BODY));
    const bool messages = str_eq(f->type, STR(WAD_BORN_TUIMAIL_MESSAGE));
    size_t left = count;
    enum status st = messages ? status_ok : born_with_message(f->line, keyed, count, !bodies, &left, err);
    if (st == status_ok && bodies) {
        st = tmail_bring_bodies(f->line, keyed, left, &f->put, err);
    } else if (st == status_ok) {
        // Those that are in aren't sent again: a load run again goes past them fast.
        size_t missing = 0;
        st = tmail_bring_there(f->line, f->type, keyed, left, there, err);
        for (size_t i = 0; st == status_ok && i < left; i++) {
            if (!there[i]) {
                keyed[missing++] = keyed[i];
            }
        }
        st = st == status_ok && messages ? born_own(f->line, keyed, missing, &missing, err) : st;
        st = st == status_ok ? tmail_bring(f->line, f->type, keyed, missing, &f->put, err) : st;
    }
    ALLOC_DROP(alloc_heap(), there, count);
    ALLOC_DROP(alloc_heap(), keyed, count);
    return st;
}

enum status tmail_born_over(const struct lang_line *line, str born, size_t *brought, struct error *err) {
    // The messages first, which say what the rest is of. A body last: it is put with what is made of it, from its parts,
    // into its message's record.
    static const char *const types[] = {WAD_BORN_TUIMAIL_MESSAGE, WAD_BORN_TUIMAIL_BODY_PART, WAD_BORN_TUIMAIL_BODY};
    *brought = 0;
    enum status st = status_ok;
    for (size_t t = 0; t < sizeof types / sizeof types[0] && st == status_ok; t++) {
        struct born_file f = {.line = line, .type = str_from(types[t])};
        struct buf path;
        buf_init(&path, alloc_heap());
        platform_path_join(&path, born, f.type);
        st = wad_born_load(buf_str(&path), born_put, &f, err);
        *brought += f.put;
        buf_drop(&path);
    }
    return st;
}

enum status tmail_born(str born, size_t *brought, struct error *err) {
    const struct lang_line line = tmail_line();
    return tmail_born_over(&line, born, brought, err);
}
