// What tuimail keeps between runs, as records on the house's log (gen/records/records.proto, the
// language's records over ix/house): each account's folders, their messages' headers, the messages
// opened, the deletes for good on their way, the addresses written to and the changes made. The
// cache tuimail kept before, tuimail.db, is read once and imported (old_db.c reads SQLite's file).
#include "tmail.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "decl.h"
#include "platform.h"
#include "retry.h"

#include "records/records.h"
#include "records/records.inc"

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

// ---- keys, orders and changes -------------------------------------------------------------------
//
// Every record is keyed by what store.c gives it: an account and a folder each as their length, a
// colon and their bytes, so any name keys exactly and an account's or a folder's records list together
// by their prefix; a UID as ten digits, so a folder's list in UID order.

// A change goes to the house once it holds this much, well under the house's 1 MiB entry, or this
// many records, under its 1024.
#define STORE_CHANGE_ROOM ((size_t)512 << 10U)
#define STORE_CHANGE_ITEMS 400U
// A message kept whole in its body record up to this; past it, in parts this big.
#define STORE_INLINE_BODY ((size_t)256 << 10U)
#define STORE_PART ((size_t)256 << 10U)
// How often a change another got to first is read and made again before it fails.
#define STORE_TRIES 8U

STATUS static enum status store_failed(struct tmail_err *err, const struct error *e) {
    tmail_fail_from(err, TMAIL_CLASS(store), e);
    return status_failed;
}

static void store_key_text(struct buf *key, str text) {
    buf_format(key, "%zu:", text.len);
    buf_put(key, text);
}

// The key of an account's, or (when folder is given) a folder's, records; and (when uid is) a message's.
static void store_key(struct buf *key, str account, const str *folder, const uint32_t *uid) {
    buf_clear(key);
    store_key_text(key, account);
    if (folder != nullptr) {
        store_key_text(key, *folder);
    }
    if (uid != nullptr) {
        buf_format(key, "%010" PRIu32, *uid);
    }
}

// FNV-1a, 64 bits: the folder's and the account's part of the list orders, and a big body's check.
static uint64_t store_hash(uint64_t h, str bytes) {
    for (size_t i = 0; i < bytes.len; i++) {
        h ^= (uint8_t)bytes.ptr[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}
#define STORE_HASH_START 0xCBF29CE484222325ULL

// An order that sorts as date, then UID, do: the hash, the date moved to unsigned, the UID, in hex.
static void store_order(struct buf *out, uint64_t hash, int64_t date, uint32_t uid) {
    buf_clear(out);
    buf_format(out, "%016" PRIx64 "%016" PRIx64 "%08" PRIx32, hash, (uint64_t)date ^ (1ULL << 63U), uid);
}

// The first and last order a hash has.
static void store_order_ends(uint64_t hash, struct buf *low, struct buf *high) {
    buf_clear(low);
    buf_clear(high);
    buf_format(low, "%016" PRIx64 "000000000000000000000000", hash);
    buf_format(high, "%016" PRIx64 "ffffffffffffffffffffffff", hash);
}

static uint64_t store_place_hash(str account, str folder) {
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, nullptr);
    uint64_t h = store_hash(STORE_HASH_START, buf_str(&key));
    buf_drop(&key);
    return h;
}

static uint64_t store_account_hash(str account) {
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, nullptr, nullptr);
    uint64_t h = store_hash(STORE_HASH_START, buf_str(&key));
    buf_drop(&key);
    return h;
}

static char store_ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

// SQL's lower(): ASCII letters alone, appended.
static void store_lower(str text, struct buf *out) {
    for (size_t i = 0; i < text.len; i++) {
        buf_put_byte(out, store_ascii_lower(text.ptr[i]));
    }
}

// Whether text starts with, or holds, word, ASCII letters in either case alike (SQL's LIKE).
static bool store_starts_like(str text, str word) {
    if (word.len > text.len) {
        return false;
    }
    for (size_t i = 0; i < word.len; i++) {
        if (store_ascii_lower(text.ptr[i]) != store_ascii_lower(word.ptr[i])) {
            return false;
        }
    }
    return true;
}

static bool store_holds_like(str text, str word) {
    for (size_t at = 0; at + word.len <= text.len; at++) {
        if (store_starts_like(str_slice(text, at, text.len - at), word)) {
            return true;
        }
    }
    return false;
}

static int64_t store_now(void) {
    int64_t ms = platform_unix_ms();
    return ms >= 0 ? ms / 1000 : -((-ms + 999) / 1000);
}

// A change of many records, applied as it fills and at the end.
struct store_batch {
    struct tmail_store *s;
    struct tmail_rec_records_change c;
};

static void store_batch_init(struct store_batch *b, struct tmail_store *s) {
    b->s = s;
    tmail_rec_records_change_init(&b->c, alloc_heap());
}

static bool store_batch_full(const struct store_batch *b) {
    return b->c.data.len >= STORE_CHANGE_ROOM || b->c.count >= STORE_CHANGE_ITEMS;
}

// Whether the change names key of type already: a record is named once a change.
static bool store_batch_has(const struct store_batch *b, const struct house_type *type, str key) {
    for (uint32_t i = 0; i < b->c.count; i++) {
        const struct tmail_rec_records_change_item *it = &b->c.items[i];
        if (it->type == type && str_eq(str_slice(buf_str(&b->c.data), it->key_at, it->key_len), key)) {
            return true;
        }
    }
    return false;
}

// Applies what the change holds, if anything, and empties it.
STATUS static enum status store_batch_apply(struct store_batch *b, bool *stale, struct tmail_err *err) {
    *stale = false;
    if (b->c.count == 0) {
        return status_ok;
    }
    struct error e;
    enum status s = tmail_rec_records_change_apply(b->s->host, &b->c, nullptr, stale, &e);
    tmail_rec_records_change_clear(&b->c);
    if (s != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

// Adds item i's puts and removals to b, reading the versions they name; *again: apply what b holds
// first, then call again for i (it names a record b names already).
typedef enum status store_step_fn(void *ctx, size_t i, struct store_batch *b, bool *again, struct tmail_err *err);

// Runs step for each of n items, the change applied as it fills and at the end. A change another got
// to first is read again and made again, up to tries times; then it fails, *stale set.
STATUS static enum status store_steps(struct tmail_store *s, size_t n, store_step_fn *step, void *ctx, unsigned tries,
                                      bool *stale, struct tmail_err *err) {
    struct store_batch b;
    store_batch_init(&b, s);
    size_t from = 0;
    size_t i = 0;
    unsigned tried = 0;
    bool flush = false;
    enum status result = status_ok;
    *stale = false;
    for (;;) {
        if (i < n && !flush && !store_batch_full(&b)) {
            bool again = false;
            result = step(ctx, i, &b, &again, err);
            if (result != status_ok) {
                break;
            }
            if (again) {
                flush = true;
            } else {
                i++;
            }
            continue;
        }
        flush = false;
        result = store_batch_apply(&b, stale, err);
        if (result != status_ok) {
            if (*stale && ++tried < tries) {
                result = status_ok;
                i = from;
                continue;
            }
            break;
        }
        tried = 0;
        from = i;
        if (i >= n) {
            break;
        }
    }
    tmail_rec_records_change_drop(&b.c);
    return result;
}

// items grown to hold more, from none.
#define STORE_GROW(items, cap)                                                                                     \
    do {                                                                                                           \
        size_t grown_ = (cap) == 0 ? 16 : (cap) * 2;                                                               \
        (items) = (cap) == 0 ? ALLOC_ZEROED(alloc_heap(), typeof(*(items)), grown_)                                \
                             : ALLOC_RESIZE(alloc_heap(), (items), (cap), grown_);                                 \
        (cap) = grown_;                                                                                            \
    } while (0)

// Keys listed and their versions.
struct store_keys {
    str prefix;
    struct buf data;
    struct {
        size_t at, len;
        uint64_t version;
    } *items;
    size_t len, cap;
    struct allocator *a;
};

static void store_keys_init(struct store_keys *k, str prefix) {
    *k = (struct store_keys){.prefix = prefix, .a = alloc_heap()};
    buf_init(&k->data, alloc_heap());
}

static void store_keys_drop(struct store_keys *k) {
    buf_drop(&k->data);
    ALLOC_DROP(alloc_heap(), k->items, k->cap);
    *k = (struct store_keys){0};
}

static str store_keys_key(const struct store_keys *k, size_t i) {
    return str_slice(buf_str(&k->data), k->items[i].at, k->items[i].len);
}

// A key listed: kept while it has the prefix.
static bool store_keys_seen(struct store_keys *k, str key, uint64_t version) {
    if (!str_starts_with(key, k->prefix)) {
        return false;
    }
    if (k->len == k->cap) {
        STORE_GROW(k->items, k->cap);
    }
    k->items[k->len].at = k->data.len;
    k->items[k->len].len = key.len;
    k->items[k->len].version = version;
    k->len++;
    buf_put(&k->data, key);
    return true;
}

// For a type: its records' keys with a prefix, and a removal put in a change.
#define STORE_SEEN(type)                                                                                           \
    static bool store_seen_##type(void *ctx, str key, uint64_t version, const struct tmail_rec_##type *r) {       \
        (void)r;                                                                                                   \
        return store_keys_seen(ctx, key, version);                                                                 \
    }

STORE_SEEN(folder)
STORE_SEEN(message)
STORE_SEEN(body)
STORE_SEEN(body_part)
STORE_SEEN(pending_delete)
STORE_SEEN(counter)

STATUS static enum status store_keys_folder(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_folder_list(s->host, alloc_heap(), out->prefix, store_seen_folder, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS static enum status store_keys_message(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_message_list(s->host, alloc_heap(), out->prefix, store_seen_message, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS static enum status store_keys_body(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_body_list(s->host, alloc_heap(), out->prefix, store_seen_body, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS static enum status store_keys_body_part(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_body_part_list(s->host, alloc_heap(), out->prefix, store_seen_body_part, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS static enum status store_keys_pending_delete(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_pending_delete_list(s->host, alloc_heap(), out->prefix, store_seen_pending_delete, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS static enum status store_keys_counter(struct tmail_store *s, struct store_keys *out, struct tmail_err *err) {
    struct error e;
    if (tmail_rec_counter_list(s->host, alloc_heap(), out->prefix, store_seen_counter, out, &e) != status_ok) {
        return store_failed(err, &e);
    }
    return status_ok;
}

struct store_type {
    enum status (*keys)(struct tmail_store *s, struct store_keys *out, struct tmail_err *err);
    void (*remove)(struct tmail_rec_records_change *c, str key, uint64_t version);
};

static const struct store_type store_folders = {store_keys_folder, tmail_rec_folder_change_remove};
static const struct store_type store_messages = {store_keys_message, tmail_rec_message_change_remove};
static const struct store_type store_bodies = {store_keys_body, tmail_rec_body_change_remove};
static const struct store_type store_parts = {store_keys_body_part, tmail_rec_body_part_change_remove};
static const struct store_type store_deletes = {store_keys_pending_delete, tmail_rec_pending_delete_change_remove};
static const struct store_type store_counters = {store_keys_counter, tmail_rec_counter_change_remove};

struct store_removing {
    const struct store_type *type;
    const struct store_keys *keys;
    str keep; // keys with this prefix stay (empty: none)
};

STATUS static enum status store_remove_step(void *ctx, size_t i, struct store_batch *b, bool *again, struct tmail_err *err) {
    (void)again;
    (void)err;
    struct store_removing *r = ctx;
    str key = store_keys_key(r->keys, i);
    if (r->keep.len == 0 || !str_starts_with(key, r->keep)) {
        r->type->remove(&b->c, key, r->keys->items[i].version);
    }
    return status_ok;
}

// Removes every record of type whose key starts with prefix, but those whose key starts with keep (empty: none);
// listed again when another change got to one first.
STATUS static enum status store_remove_prefix(struct tmail_store *s, const struct store_type *type, str prefix,
                                              str keep, struct tmail_err *err) {
    for (unsigned tried = 0;; tried++) {
        struct store_keys keys;
        store_keys_init(&keys, prefix);
        enum status result = type->keys(s, &keys, err);
        bool stale = false;
        if (result == status_ok && keys.len > 0) {
            struct store_removing r = {type, &keys, keep};
            result = store_steps(s, keys.len, store_remove_step, &r, 1, &stale, err);
        }
        store_keys_drop(&keys);
        if (result == status_ok || !stale || tried + 1 >= STORE_TRIES) {
            return result;
        }
    }
}

// A folder's messages, their bodies and their parts, removed; with no folder, the account's, but its archive's.
STATUS static enum status store_remove_mail(struct tmail_store *s, str account, const str *folder,
                                            struct tmail_err *err) {
    struct buf prefix;
    struct buf keep;
    buf_init(&prefix, alloc_heap());
    buf_init(&keep, alloc_heap());
    store_key(&prefix, account, folder, nullptr);
    if (folder == nullptr) {
        str archive = STR(TMAIL_ARCHIVE_FOLDER);
        store_key(&keep, account, &archive, nullptr);
    }
    enum status result = store_remove_prefix(s, &store_parts, buf_str(&prefix), buf_str(&keep), err);
    if (result == status_ok) {
        result = store_remove_prefix(s, &store_bodies, buf_str(&prefix), buf_str(&keep), err);
    }
    if (result == status_ok) {
        result = store_remove_prefix(s, &store_messages, buf_str(&prefix), buf_str(&keep), err);
    }
    buf_drop(&keep);
    buf_drop(&prefix);
    return result;
}

// ---- opening ------------------------------------------------------------------------------------

STATUS static enum status store_prune_changes(struct tmail_store *s, struct tmail_err *err);

STATUS enum status tmail_store_open(struct house_host *host, struct tmail_store *out, struct tmail_err *err) {
    *out = (struct tmail_store){.host = host};
    buf_init(&out->own, alloc_heap());
    struct error e;
    if (tmail_rec_records_declare(host, &e) != status_ok) {
        tmail_fail(err, TMAIL_CLASS(store), "cannot set up tuimail's records: %s", error_text(&e).ptr);
        buf_drop(&out->own);
        return status_failed;
    }
    if (store_prune_changes(out, err) != status_ok) {
        buf_drop(&out->own);
        return status_failed;
    }
    return status_ok;
}

struct store_leads {
    struct house_host *host;
    bool leads;
};

static void store_leads_on(void *ctx, struct house_node *node) {
    ((struct store_leads *)ctx)->leads = house_raft_role(house_node_raft(node)) == HOUSE_RAFT_LEADER;
}

// house tells no one when its election is over, so its own house is asked at a steady pace: one try.
static enum retry_try store_leads_try(void *ctx, uint32_t attempt, struct error *err) {
    (void)attempt;
    struct store_leads *leads = ctx;
    struct error e;
    if (house_host_call(leads->host, store_leads_on, leads, &e) != status_ok) {
        fault("tuimail's own house answers: %s", error_text(&e).ptr);
    }
    if (leads->leads) {
        return retry_done;
    }
    error_set(err, "it doesn't lead yet");
    return retry_again;
}

// Its first election: asked each millisecond for ten seconds at most, and the house used as it is after.
static const struct retry_plan store_first_election = {
    .what = STR("tuimail's own house's first election"), .limit_ms = 10000, .first_pause_ms = 1, .steady = true};

void tmail_store_alone(struct tmail_store *out) {
    static uint32_t made;
    struct buf temp;
    buf_init(&temp, alloc_heap());
    platform_temp_dir(&temp);
    struct buf leaf;
    buf_init(&leaf, alloc_heap());
    buf_format(&leaf, "tuimail-house-%u-%" PRIu32, (unsigned)platform_process_id(), ++made);
    *out = (struct tmail_store){0};
    buf_init(&out->own, alloc_heap());
    platform_path_join(&out->own, buf_str(&temp), buf_str(&leaf));
    buf_drop(&leaf);
    buf_drop(&temp);
    struct error e;
    (void)platform_dir_remove_all(buf_str(&out->own), &e);
    struct house_host_options o = {.dir = buf_str(&out->own)};
    static const uint32_t ids[] = {0};
    house_raft_options_default(&o.raft, 0, ids, 1);
    o.raft.heartbeat = 10;
    o.raft.election_min = 20;
    o.raft.election_max = 40;
    if (house_host_start(alloc_heap(), &o, &out->host, &e) != status_ok) {
        fault("tuimail's own house starts: %s", error_text(&e).ptr);
    }
    // It leads alone, once its first election is over.
    struct store_leads leads = {.host = out->host};
    struct error unled; // past its time it goes on as before: the records' declaration says what fails
    (void)retry_run(&store_first_election, nullptr, store_leads_try, &leads, &unled);
    if (tmail_rec_records_declare(out->host, &e) != status_ok) {
        fault("tuimail's records are declared: %s", error_text(&e).ptr);
    }
}

void tmail_store_close(struct tmail_store *s) {
    if (s->own.len > 0 && s->host != nullptr) {
        house_host_stop(s->host);
        struct error e;
        (void)platform_dir_remove_all(buf_str(&s->own), &e);
    }
    buf_drop(&s->own);
    s->host = nullptr;
}

// ---- folders ------------------------------------------------------------------------------------

struct store_folder_list {
    struct tmail_folders *out;
    struct allocator *a;
    str prefix;
    struct tmail_bufs *names; // or only their names, when given
    struct store_keys *keys;  // and their keys
};

static bool store_folder_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_folder *r) {
    struct store_folder_list *l = ctx;
    if (!str_starts_with(key, l->prefix)) {
        return false;
    }
    if (l->names != nullptr) {
        tmail_bufs_push(l->names, r->name, alloc_heap());
        store_keys_seen(l->keys, key, version);
        return true;
    }
    struct tmail_folder *f = DECL_PUSH(*l->out, l->a);
    tmail_folder_init(f, l->out->a);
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
    return true;
}

STATUS enum status tmail_store_folders(struct tmail_store *s, str account, struct tmail_folders *out,
                                       struct allocator *a, struct tmail_err *err) {
    tmail_folders_drop(out);
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    store_key(&prefix, account, nullptr, nullptr);
    struct store_folder_list l = {.out = out, .a = a, .prefix = buf_str(&prefix)};
    struct error e;
    enum status result = tmail_rec_folder_list(s->host, alloc_heap(), l.prefix, store_folder_seen, &l, &e);
    buf_drop(&prefix);
    if (result != status_ok) {
        tmail_folders_drop(out);
        return store_failed(err, &e);
    }
    tmail_sort_folders(out->items, out->len);
    return status_ok;
}

struct store_folders_put {
    str account;
    const struct tmail_folder *folders;
    struct buf key;
};

STATUS static enum status store_folder_put_step(void *ctx, size_t i, struct store_batch *b, bool *again,
                                         struct tmail_err *err) {
    struct store_folders_put *p = ctx;
    const struct tmail_folder *f = &p->folders[i];
    str name = buf_str(&f->name);
    store_key(&p->key, p->account, &name, nullptr);
    if (store_batch_has(b, &tmail_rec_folder_type, buf_str(&p->key))) {
        *again = true;
        return status_ok;
    }
    struct tmail_rec_folder r;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_folder_get(b->s->host, alloc_heap(), buf_str(&p->key), &r, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    // What the server says of it now; what's known of its state stays.
    struct tmail_rec_folder put = {
        .account = p->account,
        .name = name,
        .shown = buf_str(&f->shown),
        .delimiter = f->has_delimiter ? buf_str(&f->delimiter) : STR(""),
        .has_delimiter = f->has_delimiter,
        .role = tmail_folder_role_name(f->role),
        .selectable = f->selectable,
        .uidvalidity = r.uidvalidity,
        .low = r.low,
        .high = r.high,
        .unread = r.unread,
        .total = r.total,
    };
    tmail_rec_folder_change_put(&b->c, buf_str(&p->key), &put, version);
    tmail_rec_folder_clear(alloc_heap(), &r);
    return status_ok;
}

STATUS enum status tmail_store_set_folders(struct tmail_store *s, str account, const struct tmail_folder *folders,
                                           size_t n, struct tmail_err *err) {
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    store_key(&prefix, account, nullptr, nullptr);
    struct tmail_bufs old = {0};
    struct store_keys keys;
    store_keys_init(&keys, buf_str(&prefix));
    struct store_folder_list l = {.prefix = buf_str(&prefix), .names = &old, .keys = &keys};
    struct error e;
    enum status result = status_ok;
    if (tmail_rec_folder_list(s->host, alloc_heap(), l.prefix, store_folder_seen, &l, &e) != status_ok) {
        result = store_failed(err, &e);
    }
    // Folders gone from the server go, with their mail.
    for (size_t i = 0; result == status_ok && i < old.len; i++) {
        str name = buf_str(&old.items[i]);
        bool kept = false;
        for (size_t k = 0; k < n && !kept; k++) {
            kept = str_eq(buf_str(&folders[k].name), name);
        }
        if (kept) {
            continue;
        }
        result = store_remove_mail(s, account, &name, err);
        bool stale = false;
        if (result == status_ok &&
            tmail_rec_folder_remove(s->host, store_keys_key(&keys, i), keys.items[i].version, &stale, &e) != status_ok &&
            !stale) {
            result = store_failed(err, &e);
        }
    }
    store_keys_drop(&keys);
    tmail_bufs_drop(&old);
    buf_drop(&prefix);
    if (result == status_ok && n > 0) {
        struct store_folders_put p = {.account = account, .folders = folders};
        buf_init(&p.key, alloc_heap());
        bool stale = false;
        result = store_steps(s, n, store_folder_put_step, &p, STORE_TRIES, &stale, err);
        buf_drop(&p.key);
    }
    return result;
}

struct store_folder_edit {
    uint32_t unread, total;
    struct tmail_known known;
    bool counts;
};

static bool store_folder_edit(void *ctx, struct tmail_rec_folder *r, bool found) {
    const struct store_folder_edit *x = ctx;
    if (!found) {
        return false;
    }
    if (x->counts) {
        r->unread = x->unread;
        r->total = x->total;
    } else {
        r->uidvalidity = x->known.uidvalidity;
        r->low = x->known.low;
        r->high = x->known.high;
    }
    return true;
}

STATUS static enum status store_folder_update(struct tmail_store *s, str account, str folder,
                                              struct store_folder_edit *x, struct tmail_err *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, nullptr);
    struct error e;
    enum status result = tmail_rec_folder_update(s->host, alloc_heap(), buf_str(&key), store_folder_edit, x, &e);
    buf_drop(&key);
    return result == status_ok ? status_ok : store_failed(err, &e);
}

STATUS enum status tmail_store_set_counts(struct tmail_store *s, str account, str folder, uint32_t unread,
                                          uint32_t total, struct tmail_err *err) {
    struct store_folder_edit x = {.unread = unread, .total = total, .counts = true};
    return store_folder_update(s, account, folder, &x, err);
}

struct store_count {
    str prefix;
    uint32_t unread, total;
};

static bool store_count_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct store_count *c = ctx;
    if (!str_starts_with(key, c->prefix)) {
        return false;
    }
    c->total++;
    c->unread += r->seen ? 0U : 1U;
    return true;
}

STATUS enum status tmail_store_count(struct tmail_store *s, str account, str folder, uint32_t *unread,
                                     uint32_t *total, struct tmail_err *err) {
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    store_key(&prefix, account, &folder, nullptr);
    struct store_count c = {.prefix = buf_str(&prefix)};
    struct error e;
    enum status result = tmail_rec_message_list(s->host, alloc_heap(), c.prefix, store_count_seen, &c, &e);
    buf_drop(&prefix);
    if (result != status_ok) {
        return store_failed(err, &e);
    }
    *unread = c.unread;
    *total = c.total;
    return status_ok;
}

STATUS enum status tmail_store_known(struct tmail_store *s, str account, str folder, struct tmail_known *out,
                                     struct tmail_err *err) {
    *out = (struct tmail_known){0};
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, nullptr);
    struct tmail_rec_folder r;
    uint64_t version = 0;
    struct error e;
    enum status result = tmail_rec_folder_get(s->host, alloc_heap(), buf_str(&key), &r, &version, &e);
    buf_drop(&key);
    if (result != status_ok) {
        return store_failed(err, &e);
    }
    if (version != 0) {
        *out = (struct tmail_known){r.uidvalidity, r.low, r.high};
    }
    tmail_rec_folder_clear(alloc_heap(), &r);
    return status_ok;
}

STATUS enum status tmail_store_set_known(struct tmail_store *s, str account, str folder, struct tmail_known known,
                                         struct tmail_err *err) {
    struct store_folder_edit x = {.known = known};
    return store_folder_update(s, account, folder, &x, err);
}

STATUS enum status tmail_store_reset_folder(struct tmail_store *s, str account, str folder, struct tmail_err *err) {
    if (store_remove_mail(s, account, &folder, err) != status_ok) {
        return status_failed;
    }
    return tmail_store_set_known(s, account, folder, (struct tmail_known){0}, err);
}

// ---- messages -----------------------------------------------------------------------------------

// A message from its record, cleaned: read back cleaned, since what's kept may not be what this
// tuimail wrote. out is initialized here.
static void store_message_of(const struct tmail_rec_message *r, struct tmail_message *out, struct allocator *a) {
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

// What a list of messages reads: the account's, a folder's when given, and the filters find puts.
struct store_finding {
    str account;
    const str *folder;
    struct tmail_narrow narrow;
    const struct buf *words; // each found in a field, ASCII letters in either case alike
    size_t word_count;
    const struct buf *tags; // each a whole tag of it
    size_t tag_count;
    size_t limit;
    struct tmail_messages *out;
    struct allocator *a;
};

static bool store_tagged(str tags, str tag) {
    size_t at = 0;
    while (at <= tags.len) {
        size_t end = at;
        while (end < tags.len && tags.ptr[end] != ' ') {
            end++;
        }
        if (str_eq(str_slice(tags, at, end - at), tag)) {
            return true;
        }
        at = end + 1;
    }
    return false;
}

static bool store_found(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct store_finding *f = ctx;
    if (f->out->len >= f->limit) {
        return false;
    }
    // A hash two folders share: theirs alone. The account's own lists leave its archive out.
    if (!str_eq(r->account, f->account) || (f->folder != nullptr && !str_eq(r->folder, *f->folder)) ||
        (f->folder == nullptr && str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER)))) {
        return true;
    }
    if ((f->narrow.has_until && r->date > f->narrow.until) || (f->narrow.unread_only && r->seen) ||
        (f->narrow.starred_only && !r->flagged)) {
        return true;
    }
    for (size_t i = 0; i < f->tag_count; i++) {
        if (!store_tagged(r->tags, buf_str(&f->tags[i]))) {
            return true;
        }
    }
    for (size_t i = 0; i < f->word_count; i++) {
        str w = buf_str(&f->words[i]);
        if (!store_holds_like(r->subject, w) && !store_holds_like(r->from_name, w) &&
            !store_holds_like(r->from_addr, w) && !store_holds_like(r->to_list, w) &&
            !store_holds_like(r->cc_list, w) && !store_holds_like(r->preview, w)) {
            return true;
        }
    }
    store_message_of(r, DECL_PUSH(*f->out, f->a), f->out->a);
    return f->out->len < f->limit;
}

// The messages f picks, newest first (by date, then UID), into f->out (emptied first).
STATUS static enum status store_find(struct tmail_store *s, struct store_finding *f, struct tmail_err *err) {
    tmail_messages_drop(f->out);
    if (f->limit == 0) {
        return status_ok;
    }
    struct buf low;
    struct buf high;
    buf_init(&low, alloc_heap());
    buf_init(&high, alloc_heap());
    uint64_t hash = f->folder != nullptr ? store_place_hash(f->account, *f->folder) : store_account_hash(f->account);
    store_order_ends(hash, &low, &high);
    str lo = buf_str(&low);
    str hi = buf_str(&high);
    struct tmail_rec_records_range range = {.descending = true};
    struct error e;
    enum status result =
        f->folder != nullptr
            ? tmail_rec_message_list_by_place(s->host, alloc_heap(), &lo, &hi, &range, store_found, f, &e)
            : tmail_rec_message_list_by_account(s->host, alloc_heap(), &lo, &hi, &range, store_found, f, &e);
    buf_drop(&low);
    buf_drop(&high);
    if (result != status_ok) {
        tmail_messages_drop(f->out);
        return store_failed(err, &e);
    }
    return status_ok;
}

STATUS enum status tmail_store_messages(struct tmail_store *s, str account, str folder, size_t limit,
                                        struct tmail_messages *out, struct allocator *a, struct tmail_err *err) {
    struct store_finding f = {.account = account, .folder = &folder, .limit = limit, .out = out, .a = a};
    return store_find(s, &f, err);
}

STATUS enum status tmail_store_message(struct tmail_store *s, str account, str folder, uint32_t uid,
                                       struct tmail_message *out, bool *found, struct allocator *a,
                                       struct tmail_err *err) {
    *found = false;
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, &uid);
    struct tmail_rec_message r;
    uint64_t version = 0;
    struct error e;
    enum status result = tmail_rec_message_get(s->host, alloc_heap(), buf_str(&key), &r, &version, &e);
    buf_drop(&key);
    if (result != status_ok) {
        return store_failed(err, &e);
    }
    if (version != 0) {
        store_message_of(&r, out, a);
        *found = true;
    }
    tmail_rec_message_clear(alloc_heap(), &r);
    return status_ok;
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
    if (i >= text.len) {
        *at = i;
        return false;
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
    return true;
}

STATUS enum status tmail_store_find(struct tmail_store *s, str account, const str *folder, const str *query,
                                    struct tmail_narrow narrow, size_t limit, struct tmail_messages *out,
                                    struct allocator *a, struct tmail_err *err) {
    tmail_messages_drop(out);
    // At most 8 words.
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
        buf_init(&words[word_count], alloc_heap());
        buf_put(&words[word_count++], w);
    }
    enum status result = status_ok;
    if (query == nullptr || word_count > 0 || tag_count > 0) {
        struct store_finding f = {.account = account,
                                  .folder = folder,
                                  .narrow = narrow,
                                  .words = words,
                                  .word_count = word_count,
                                  .tags = tagged,
                                  .tag_count = tag_count,
                                  .limit = limit,
                                  .out = out,
                                  .a = a};
        result = store_find(s, &f, err);
    }
    for (size_t i = 0; i < word_count; i++) {
        buf_drop(&words[i]);
    }
    for (size_t i = 0; i < tag_count; i++) {
        buf_drop(&tagged[i]);
    }
    return result;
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

struct store_archive_finding {
    size_t limit;
    struct tmail_founds *out;
    struct store_keys keys; // the messages found by their bodies' words, to read after
};

static bool store_archive_found(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r, double score) {
    (void)key;
    (void)version;
    (void)score;
    struct store_archive_finding *f = ctx;
    if (str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER))) {
        store_archive_take(f->out, f->limit, r);
    }
    return true;
}

// Whether key is a piece of a message's words past its body's (TMAIL_ARCHIVE_WORDS_PIECE): a body's key, which ends in
// its UID's ten digits, then "w" and five digits.
static bool store_archive_piece(str key) {
    if (key.len < 16 || key.ptr[key.len - 6] != 'w') {
        return false;
    }
    for (size_t i = key.len - 16; i < key.len; i++) {
        if (i != key.len - 6 && (key.ptr[i] < '0' || key.ptr[i] > '9')) {
            return false;
        }
    }
    return true;
}

// The key of the message a body's or a piece's key is of.
static str store_archive_of(str key) {
    return store_archive_piece(key) ? str_slice(key, 0, key.len - 6) : key;
}

// A piece's key: its body's, "w" and its number.
static void store_archive_piece_key(struct buf *out, str body, size_t n) {
    buf_clear(out);
    buf_put(out, body);
    buf_format(out, "w%05zu", n);
}

// Where in keys key is, or keys->len.
static size_t store_keys_at(const struct store_keys *k, str key) {
    size_t i = 0;
    while (i < k->len && !str_eq(store_keys_key(k, i), key)) {
        i++;
    }
    return i;
}

static bool store_archive_worded_found(void *ctx, str key, uint64_t version, const struct tmail_rec_body *r,
                                       double score) {
    (void)r;
    (void)score;
    struct store_archive_finding *f = ctx;
    str of = store_archive_of(key);
    if (store_keys_at(&f->keys, of) == f->keys.len) {
        (void)store_keys_seen(&f->keys, of, version);
    }
    return true;
}

// The messages whose words are in more than one of their records, each of the words in one of them: those a piece of
// which has one of the words are gathered (pieces are few: a message's words past TMAIL_ARCHIVE_WORDS_PIECE), then each
// word is searched alone, and each gathered message marked by the words its records have.
struct store_pieces_finding {
    struct store_keys keys; // the messages gathered
    uint64_t *has;          // in step with keys: a bit for each word one of its records has
    uint64_t bit;           // the word searched for now; 0 while they're gathered
};

static bool store_pieces_found(void *ctx, str key, uint64_t version, const struct tmail_rec_body *r, double score) {
    (void)version;
    (void)r;
    (void)score;
    struct store_pieces_finding *p = ctx;
    str of = store_archive_of(key);
    size_t at = store_keys_at(&p->keys, of);
    if (p->bit == 0 && at == p->keys.len && store_archive_piece(key)) {
        (void)store_keys_seen(&p->keys, of, 0);
    } else if (p->bit != 0 && at < p->keys.len) {
        p->has[at] |= p->bit;
    }
    return true;
}

// Whether c is an ASCII letter or digit: the bytes of ASCII a word is made of, as the house reads words.
static bool store_ascii_word(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// The query's words as the house reads a record's: runs of what isn't an ASCII byte other than a letter or digit (a *
// after one kept with it), at most most; false past that.
static bool store_archive_words(str query, str *words, size_t most, size_t *n) {
    *n = 0;
    size_t i = 0;
    while (i < query.len) {
        while (i < query.len && (uint8_t)query.ptr[i] < 0x80 && !store_ascii_word((uint8_t)query.ptr[i])) {
            i++;
        }
        size_t from = i;
        while (i < query.len && ((uint8_t)query.ptr[i] >= 0x80 || store_ascii_word((uint8_t)query.ptr[i]))) {
            i++;
        }
        if (i < query.len && query.ptr[i] == '*' && i > from) {
            i++;
        }
        if (i > from) {
            if (*n == most) {
                return false;
            }
            words[(*n)++] = str_slice(query, from, i - from);
        }
    }
    return true;
}

// The messages a search of every word in one record misses: their words in more than one record, together having
// every word. Added to found (each once), after those found already.
STATUS static enum status store_archive_across(struct tmail_store *s, str query, struct store_keys *found,
                                               struct error *e) {
    enum { MOST = 64 };
    str words[MOST];
    size_t n = 0;
    if (!store_archive_words(query, words, MOST, &n) || n < 2) {
        return status_ok; // one word: the record that has it is found already
    }
    struct store_pieces_finding p = {0};
    store_keys_init(&p.keys, STR(""));
    enum status result =
        tmail_rec_body_search_words(s->host, alloc_heap(), query, false, 0, 0, store_pieces_found, &p, nullptr, e);
    if (result == status_ok && p.keys.len > 0) {
        p.has = ALLOC_ZEROED(alloc_heap(), uint64_t, p.keys.len);
        for (size_t i = 0; result == status_ok && i < n; i++) {
            p.bit = (uint64_t)1 << i;
            result = tmail_rec_body_search_words(s->host, alloc_heap(), words[i], true, 0, 0, store_pieces_found, &p,
                                                 nullptr, e);
        }
        uint64_t all = n == MOST ? UINT64_MAX : ((uint64_t)1 << n) - 1;
        for (size_t i = 0; result == status_ok && i < p.keys.len; i++) {
            str key = store_keys_key(&p.keys, i);
            if (p.has[i] == all && store_keys_at(found, key) == found->len) {
                (void)store_keys_seen(found, key, 0);
            }
        }
        ALLOC_DROP(alloc_heap(), p.has, p.keys.len);
    }
    store_keys_drop(&p.keys);
    return result;
}

STATUS enum status tmail_store_search_archive(struct tmail_store *s, str query, size_t limit, struct tmail_founds *out,
                                              struct allocator *a, struct tmail_err *err) {
    out->a = a;
    tmail_founds_drop(out);
    str words = tmail_trim(query);
    if (limit == 0 || words.len == 0) {
        return status_ok;
    }
    struct store_archive_finding f = {.limit = limit, .out = out};
    store_keys_init(&f.keys, STR(""));
    struct error e;
    // Their words first, as the session's index held them (only the archive's bodies have them), best first, those
    // whose words are in pieces too; then, for those not worded yet, who wrote them, to whom and what about.
    enum status result = tmail_rec_body_search_words(s->host, alloc_heap(), words, true, 0, 2 * (uint32_t)limit,
                                                     store_archive_worded_found, &f, nullptr, &e);
    if (result == status_ok) {
        result = store_archive_across(s, words, &f.keys, &e);
    }
    for (size_t i = 0; result == status_ok && i < f.keys.len; i++) {
        struct tmail_rec_message r;
        uint64_t version = 0;
        result = tmail_rec_message_get(s->host, alloc_heap(), store_keys_key(&f.keys, i), &r, &version, &e);
        if (result == status_ok && version != 0 && str_eq(r.folder, STR(TMAIL_ARCHIVE_FOLDER))) {
            store_archive_take(out, limit, &r);
        }
        tmail_rec_message_clear(alloc_heap(), &r);
    }
    store_keys_drop(&f.keys);
    if (result == status_ok) {
        result = tmail_rec_message_search_words(s->host, alloc_heap(), words, true, 0, 0, store_archive_found, &f,
                                                nullptr, &e);
    }
    if (result != status_ok) {
        tmail_founds_drop(out);
        return store_failed(err, &e);
    }
    return status_ok;
}

// The counter of how far an account's archive is worded: "words:", then its archive folder's key.
static void store_archive_words_key(struct buf *key, str account) {
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    buf_clear(key);
    buf_put(key, STR("words:"));
    store_key(key, account, &folder, nullptr);
}

struct store_unworded {
    size_t most;
    struct tmail_u32s *out;
};

static bool store_unworded_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_body *r) {
    (void)version;
    struct store_unworded *u = ctx;
    // A piece of a message's words, or a body whose words another PC made: nothing to make.
    if (store_archive_piece(key) || r->text.len > 0) {
        return true;
    }
    // The key ends in its UID, ten digits.
    uint32_t uid = 0;
    for (size_t i = key.len >= 10 ? key.len - 10 : 0; i < key.len; i++) {
        uid = uid * 10 + (uint32_t)(key.ptr[i] - '0');
    }
    *DECL_PUSH(*u->out, alloc_heap()) = uid;
    return u->out->len < u->most;
}

STATUS enum status tmail_store_archive_unworded(struct tmail_store *s, str account, size_t most,
                                                struct tmail_u32s *out, struct tmail_err *err) {
    struct buf key, prefix, after;
    buf_init(&key, alloc_heap());
    buf_init(&prefix, alloc_heap());
    buf_init(&after, alloc_heap());
    store_archive_words_key(&key, account);
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    store_key(&prefix, account, &folder, nullptr);
    struct tmail_rec_counter counter;
    uint64_t version = 0;
    struct error e;
    enum status result = tmail_rec_counter_get(s->host, alloc_heap(), buf_str(&key), &counter, &version, &e);
    if (result == status_ok && version != 0) {
        // Past the last worded and its pieces ("w" and digits sort before "x").
        uint32_t last = (uint32_t)counter.last;
        store_key(&after, account, &folder, &last);
        buf_put_byte(&after, 'x');
    }
    if (result == status_ok && most > 0) {
        // Read until most are found: pieces and bodies worded already are passed over.
        struct store_unworded u = {.most = out->len + most, .out = out};
        const struct tmail_rec_records_keys keys = {.prefix = buf_str(&prefix), .after = buf_str(&after)};
        result = tmail_rec_body_list_keys(s->host, alloc_heap(), &keys, store_unworded_seen, &u, &e);
    }
    buf_drop(&after);
    buf_drop(&prefix);
    buf_drop(&key);
    return result == status_ok ? status_ok : store_failed(err, &e);
}

// A record's words kept, unless it has them already (another PC made the same): the body's, which must be there, or a
// piece's, made here.
struct store_words {
    str text;
    bool piece;
};

static bool store_words_edit(void *ctx, struct tmail_rec_body *r, bool found) {
    const struct store_words *w = ctx;
    if ((!found && !w->piece) || r->text.len > 0) {
        return false; // gone since, or worded already
    }
    r->text = w->text;
    return true;
}

// The archived message's record given what its body's parse holds that the session's row didn't: as a message synced
// has them (store_message_record, tmail_store_set_preview), To and Cc apart (the row held them as one list, which
// to_list keeps until then). The rest of it is as the wad seeded it.
static bool store_archive_record_edit(void *ctx, struct tmail_rec_message *r, bool found) {
    const struct tmail_archive_made *m = ctx;
    if (!found || !str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER))) {
        return false;
    }
    str in_reply_to = buf_str(&m->summary.in_reply_to), refs = buf_str(&m->summary.references),
        to = buf_str(&m->summary.to), cc = buf_str(&m->summary.cc), preview = buf_str(&m->preview);
    if (str_eq(r->in_reply_to, in_reply_to) && str_eq(r->refs, refs) && str_eq(r->to_list, to) &&
        str_eq(r->cc_list, cc) && r->attachments == m->summary.attachments && str_eq(r->preview, preview)) {
        return false; // as another PC made it
    }
    r->in_reply_to = in_reply_to;
    r->refs = refs;
    r->to_list = to;
    r->cc_list = cc;
    r->attachments = m->summary.attachments;
    r->preview = preview;
    return true;
}

static bool store_worded_edit(void *ctx, struct tmail_rec_counter *r, bool found) {
    uint64_t uid = *(const uint32_t *)ctx;
    if (found && r->last >= uid) {
        return false;
    }
    r->last = uid;
    return true;
}

// Where the piece of words that begins at from ends: at most TMAIL_ARCHIVE_WORDS_PIECE on, after an ASCII byte that
// isn't a letter or digit (so no word is cut, as the house reads them) within the last 4 KiB of it, else at the start
// of a UTF-8 character (a run that long is past the longest word the house keeps anyway).
static size_t store_piece_end(str words, size_t from) {
    if (words.len - from <= TMAIL_ARCHIVE_WORDS_PIECE) {
        return words.len;
    }
    size_t end = from + TMAIL_ARCHIVE_WORDS_PIECE;
    for (size_t i = end; i > end - 4096; i--) {
        uint8_t c = (uint8_t)words.ptr[i - 1];
        if (c < 0x80 && !store_ascii_word(c)) {
            return i;
        }
    }
    while (end > from + 1 && ((uint8_t)words.ptr[end] & 0xC0) == 0x80) {
        end--;
    }
    return end;
}

STATUS enum status tmail_store_archive_worded(struct tmail_store *s, str account, uint32_t uid,
                                              const struct tmail_archive_made *made, struct tmail_err *err) {
    struct buf key, piece_key;
    buf_init(&key, alloc_heap());
    buf_init(&piece_key, alloc_heap());
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    store_key(&key, account, &folder, &uid);
    struct error e;
    struct tmail_rec_body body;
    uint64_t version = 0;
    enum status result = tmail_rec_body_get(s->host, alloc_heap(), buf_str(&key), &body, &version, &e);
    // Made already (another PC's pass got here first: what it made is the same), or gone since: nothing to make.
    bool make = result == status_ok && version != 0 && body.text.len == 0;
    tmail_rec_body_clear(alloc_heap(), &body);
    str words = buf_str(&made->words);
    size_t first = make ? store_piece_end(words, 0) : 0;
    // The pieces past the first, then the record, then the body's own piece: its words there say the rest is made.
    for (size_t at = first, n = 1; make && result == status_ok && at < words.len; n++) {
        size_t end = store_piece_end(words, at);
        struct store_words w = {.text = str_slice(words, at, end - at), .piece = true};
        store_archive_piece_key(&piece_key, buf_str(&key), n);
        result = tmail_rec_body_update(s->host, alloc_heap(), buf_str(&piece_key), store_words_edit, &w, &e);
        at = end;
    }
    if (make && result == status_ok && made->parsed) {
        result = tmail_rec_message_update(s->host, alloc_heap(), buf_str(&key), store_archive_record_edit,
                                          (void *)made, &e);
    }
    if (make && result == status_ok && first > 0) {
        struct store_words w = {.text = str_slice(words, 0, first)};
        result = tmail_rec_body_update(s->host, alloc_heap(), buf_str(&key), store_words_edit, &w, &e);
    }
    if (result == status_ok) {
        store_archive_words_key(&key, account);
        result = tmail_rec_counter_update(s->host, alloc_heap(), buf_str(&key), store_worded_edit, &uid, &e);
    }
    buf_drop(&piece_key);
    buf_drop(&key);
    return result == status_ok ? status_ok : store_failed(err, &e);
}

// A message's record from its headers, its orders made in place and order.
static void store_message_record(str account, str folder, const struct tmail_header *h, str tags, struct buf *place,
                                 struct buf *order, struct tmail_rec_message *r) {
    const struct tmail_summary *m = &h->summary;
    store_order(place, store_place_hash(account, folder), m->date, h->uid);
    store_order(order, store_account_hash(account), m->date, h->uid);
    *r = (struct tmail_rec_message){
        .account = account,
        .folder = folder,
        .uid = h->uid,
        .message_id = buf_str(&m->message_id),
        .in_reply_to = buf_str(&m->in_reply_to),
        .refs = buf_str(&m->references),
        .date = m->date,
        .from_name = buf_str(&m->from.name),
        .from_addr = buf_str(&m->from.addr),
        .to_list = buf_str(&m->to),
        .cc_list = buf_str(&m->cc),
        .subject = buf_str(&m->subject),
        .attachments = m->attachments,
        .seen = h->flags.seen,
        .flagged = h->flags.flagged,
        .answered = h->flags.answered,
        .draft = h->flags.draft,
        .size = h->size,
        .tags = tags,
        .place = buf_str(place),
        .account_order = buf_str(order),
    };
}

struct store_headers {
    str account;
    str folder;
    const struct tmail_header *headers;
    const struct tmail_uid_flags *flags; // set_flags': only those already kept, their flags alone
    struct buf key, tags, place, order;
};

STATUS static enum status store_headers_step(void *ctx, size_t i, struct store_batch *b, bool *again,
                                      struct tmail_err *err) {
    struct store_headers *p = ctx;
    uint32_t uid = p->flags != nullptr ? p->flags[i].uid : p->headers[i].uid;
    const struct tmail_flags *flags = p->flags != nullptr ? &p->flags[i].flags : &p->headers[i].flags;
    store_key(&p->key, p->account, &p->folder, &uid);
    if (store_batch_has(b, &tmail_rec_message_type, buf_str(&p->key))) {
        *again = true;
        return status_ok;
    }
    struct tmail_rec_message r;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_message_get(b->s->host, alloc_heap(), buf_str(&p->key), &r, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    buf_clear(&p->tags);
    tmail_tags_to_stored(&flags->tags, &p->tags);
    if (version == 0 && p->flags == nullptr) {
        struct tmail_rec_message put;
        store_message_record(p->account, p->folder, &p->headers[i], buf_str(&p->tags), &p->place, &p->order, &put);
        tmail_rec_message_change_put(&b->c, buf_str(&p->key), &put, 0);
    } else if (version != 0) {
        // Kept already: its flags and tags alone change.
        r.seen = flags->seen;
        r.flagged = flags->flagged;
        r.answered = flags->answered;
        r.draft = flags->draft;
        str kept_tags = r.tags;
        r.tags = buf_str(&p->tags);
        tmail_rec_message_change_put(&b->c, buf_str(&p->key), &r, version);
        r.tags = kept_tags;
    }
    tmail_rec_message_clear(alloc_heap(), &r);
    return status_ok;
}

STATUS static enum status store_put_headers(struct tmail_store *s, struct store_headers *p, size_t n,
                                            struct tmail_err *err) {
    buf_init(&p->key, alloc_heap());
    buf_init(&p->tags, alloc_heap());
    buf_init(&p->place, alloc_heap());
    buf_init(&p->order, alloc_heap());
    bool stale = false;
    enum status result = store_steps(s, n, store_headers_step, p, STORE_TRIES, &stale, err);
    buf_drop(&p->key);
    buf_drop(&p->tags);
    buf_drop(&p->place);
    buf_drop(&p->order);
    return result;
}

STATUS enum status tmail_store_add_headers(struct tmail_store *s, str account, str folder,
                                           const struct tmail_header *headers, size_t n, struct tmail_err *err) {
    struct store_headers p = {.account = account, .folder = folder, .headers = headers};
    return store_put_headers(s, &p, n, err);
}

STATUS enum status tmail_store_set_flags(struct tmail_store *s, str account, str folder,
                                         const struct tmail_uid_flags *flags, size_t n, struct tmail_err *err) {
    struct store_headers p = {.account = account, .folder = folder, .flags = flags};
    return store_put_headers(s, &p, n, err);
}

static int store_compare_bufs(const void *a, const void *b) {
    return str_compare(buf_str((const struct buf *)a), buf_str((const struct buf *)b));
}

struct store_tag_rows {
    str prefix;
    struct tmail_bufs *rows; // each different tags text, at most 5000
};

static bool store_tag_row(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct store_tag_rows *t = ctx;
    if (!str_starts_with(key, t->prefix)) {
        return false;
    }
    if (r->tags.len == 0) {
        return true;
    }
    for (size_t i = 0; i < t->rows->len; i++) {
        if (str_eq(buf_str(&t->rows->items[i]), r->tags)) {
            return true;
        }
    }
    tmail_bufs_push(t->rows, r->tags, alloc_heap());
    return t->rows->len < 5000;
}

STATUS enum status tmail_store_all_tags(struct tmail_store *s, const str *accounts, size_t n,
                                        struct tmail_bufs *out, struct allocator *a, struct tmail_err *err) {
    tmail_bufs_drop(out);
    struct tmail_bufs all = {0};
    struct tmail_bufs rows = {0};
    struct tmail_bufs tags = {0};
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    enum status result = status_ok;
    for (size_t i = 0; result == status_ok && i < n; i++) {
        tmail_bufs_drop(&rows);
        store_key(&prefix, accounts[i], nullptr, nullptr);
        struct store_tag_rows t = {.prefix = buf_str(&prefix), .rows = &rows};
        struct error e;
        if (tmail_rec_message_list(s->host, alloc_heap(), t.prefix, store_tag_row, &t, &e) != status_ok) {
            result = store_failed(err, &e);
        }
        for (size_t r = 0; result == status_ok && r < rows.len; r++) {
            tmail_tags_from_stored(buf_str(&rows.items[r]), &tags);
            for (size_t k = 0; k < tags.len; k++) {
                tmail_bufs_push(&all, buf_str(&tags.items[k]), alloc_heap());
            }
        }
    }
    buf_drop(&prefix);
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

struct store_uid_range {
    str prefix;
    uint32_t high;
    struct tmail_u32s *out;
    struct allocator *a;
};

static bool store_uid_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct store_uid_range *u = ctx;
    if (!str_starts_with(key, u->prefix) || r->uid > u->high) {
        return false;
    }
    *DECL_PUSH(*u->out, u->a) = r->uid;
    return true;
}

STATUS enum status tmail_store_uids(struct tmail_store *s, str account, str folder, uint32_t low, uint32_t high,
                                    struct tmail_u32s *out, struct allocator *a, struct tmail_err *err) {
    tmail_u32s_drop(out);
    if (low > high) {
        return status_ok;
    }
    struct buf prefix;
    struct buf after;
    buf_init(&prefix, alloc_heap());
    buf_init(&after, alloc_heap());
    store_key(&prefix, account, &folder, nullptr);
    // From the first key past low's less one: low's own, or the prefix's.
    if (low > 0) {
        uint32_t before = low - 1;
        store_key(&after, account, &folder, &before);
    } else {
        buf_put(&after, buf_str(&prefix));
    }
    struct store_uid_range u = {.prefix = buf_str(&prefix), .high = high, .out = out, .a = a};
    struct error e;
    enum status result = tmail_rec_message_list(s->host, alloc_heap(), buf_str(&after), store_uid_seen, &u, &e);
    buf_drop(&prefix);
    buf_drop(&after);
    if (result != status_ok) {
        tmail_u32s_drop(out);
        return store_failed(err, &e);
    }
    return status_ok;
}

// What a message's body puts in a change to remove it whole: the body and every part of it.
STATUS static enum status store_body_remove(struct store_batch *b, str key, struct tmail_err *err) {
    struct tmail_rec_body body;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_body_get(b->s->host, alloc_heap(), key, &body, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    tmail_rec_body_clear(alloc_heap(), &body);
    if (version != 0) {
        tmail_rec_body_change_remove(&b->c, key, version);
    }
    struct store_keys parts;
    store_keys_init(&parts, key);
    enum status result = store_keys_body_part(b->s, &parts, err);
    for (size_t i = 0; result == status_ok && i < parts.len; i++) {
        tmail_rec_body_part_change_remove(&b->c, store_keys_key(&parts, i), parts.items[i].version);
    }
    store_keys_drop(&parts);
    return result;
}

struct store_removes {
    str account;
    str folder;
    const uint32_t *uids;
    struct buf key;
};

STATUS static enum status store_remove_uid_step(void *ctx, size_t i, struct store_batch *b, bool *again,
                                         struct tmail_err *err) {
    struct store_removes *p = ctx;
    store_key(&p->key, p->account, &p->folder, &p->uids[i]);
    if (store_batch_has(b, &tmail_rec_message_type, buf_str(&p->key)) ||
        store_batch_has(b, &tmail_rec_body_type, buf_str(&p->key))) {
        *again = true;
        return status_ok;
    }
    struct tmail_rec_message r;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_message_get(b->s->host, alloc_heap(), buf_str(&p->key), &r, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    tmail_rec_message_clear(alloc_heap(), &r);
    if (version != 0) {
        tmail_rec_message_change_remove(&b->c, buf_str(&p->key), version);
    }
    return store_body_remove(b, buf_str(&p->key), err);
}

STATUS enum status tmail_store_remove(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                      size_t n, struct tmail_err *err) {
    struct store_removes p = {.account = account, .folder = folder, .uids = uids};
    buf_init(&p.key, alloc_heap());
    bool stale = false;
    enum status result = store_steps(s, n, store_remove_uid_step, &p, STORE_TRIES, &stale, err);
    buf_drop(&p.key);
    return result;
}

// The message kept at key, appended to out: whole, or its parts' bytes when they come to its size and
// hash (a body half-written as it crashed is none).
STATUS static enum status store_body_at(struct tmail_store *s, str key, struct buf *out, bool *found,
                                        struct tmail_err *err) {
    *found = false;
    struct tmail_rec_body body;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_body_get(s->host, alloc_heap(), key, &body, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    enum status result = status_ok;
    if (version != 0 && body.parts == 0) {
        buf_put(out, body.raw);
        *found = true;
    } else if (version != 0) {
        size_t start = out->len;
        struct buf part_key;
        buf_init(&part_key, alloc_heap());
        bool whole = true;
        for (uint32_t i = 0; whole && result == status_ok && i < body.parts; i++) {
            buf_clear(&part_key);
            buf_put(&part_key, key);
            buf_format(&part_key, "%05" PRIu32, i);
            struct tmail_rec_body_part part;
            uint64_t v = 0;
            if (tmail_rec_body_part_get(s->host, alloc_heap(), buf_str(&part_key), &part, &v, &e) != status_ok) {
                result = store_failed(err, &e);
                break;
            }
            whole = v != 0;
            buf_put(out, part.raw);
            tmail_rec_body_part_clear(alloc_heap(), &part);
        }
        buf_drop(&part_key);
        str got = str_slice(buf_str(out), start, out->len - start);
        if (result == status_ok && whole && got.len == body.size && store_hash(STORE_HASH_START, got) == body.hash) {
            *found = true;
        } else {
            out->len = start;
        }
    }
    tmail_rec_body_clear(alloc_heap(), &body);
    return result;
}

STATUS enum status tmail_store_body(struct tmail_store *s, str account, str folder, uint32_t uid, struct buf *out,
                                    bool *found, struct tmail_err *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, &uid);
    enum status result = store_body_at(s, buf_str(&key), out, found, err);
    buf_drop(&key);
    return result;
}

struct store_parts_put {
    str key;
    str raw;
    struct buf part_key;
};

STATUS static enum status store_part_step(void *ctx, size_t i, struct store_batch *b, bool *again, struct tmail_err *err) {
    (void)again;
    struct store_parts_put *p = ctx;
    buf_clear(&p->part_key);
    buf_put(&p->part_key, p->key);
    buf_format(&p->part_key, "%05zu", i);
    struct tmail_rec_body_part part;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_body_part_get(b->s->host, alloc_heap(), buf_str(&p->part_key), &part, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    tmail_rec_body_part_clear(alloc_heap(), &part);
    size_t at = i * STORE_PART;
    size_t len = p->raw.len - at < STORE_PART ? p->raw.len - at : STORE_PART;
    struct tmail_rec_body_part put = {.raw = str_slice(p->raw, at, len)};
    tmail_rec_body_part_change_put(&b->c, buf_str(&p->part_key), &put, version);
    return status_ok;
}

// Keeps raw at key: whole in its body record when it fits, else its parts first and the body naming
// them last, with the parts a body kept before had past them removed. With only_new, a body kept
// already stays.
STATUS static enum status store_keep_body(struct tmail_store *s, str key, str raw, bool only_new,
                                          struct tmail_err *err) {
    size_t parts = raw.len <= STORE_INLINE_BODY ? 0 : (raw.len + STORE_PART - 1) / STORE_PART;
    struct tmail_rec_body old;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_body_get(s->host, alloc_heap(), key, &old, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    tmail_rec_body_clear(alloc_heap(), &old);
    if (only_new && version != 0) {
        return status_ok;
    }
    enum status result = status_ok;
    bool stale = false;
    if (parts > 0) {
        struct store_parts_put p = {.key = key, .raw = raw};
        buf_init(&p.part_key, alloc_heap());
        result = store_steps(s, parts, store_part_step, &p, STORE_TRIES, &stale, err);
        buf_drop(&p.part_key);
    }
    struct buf part_key;
    buf_init(&part_key, alloc_heap());
    for (unsigned tried = 0; result == status_ok; tried++) {
        struct store_batch b;
        store_batch_init(&b, s);
        if (tmail_rec_body_get(s->host, alloc_heap(), key, &old, &version, &e) != status_ok) {
            result = store_failed(err, &e);
        } else {
            tmail_rec_body_clear(alloc_heap(), &old);
            struct tmail_rec_body put = {
                .raw = parts == 0 ? raw : STR(""),
                .parts = (uint32_t)parts,
                .size = raw.len,
                .hash = parts == 0 ? 0 : store_hash(STORE_HASH_START, raw),
            };
            tmail_rec_body_change_put(&b.c, key, &put, version);
            // Parts past these, a bigger message's before, go.
            struct store_keys old_parts;
            store_keys_init(&old_parts, key);
            result = store_keys_body_part(s, &old_parts, err);
            for (size_t i = 0; result == status_ok && i < old_parts.len; i++) {
                str k = store_keys_key(&old_parts, i);
                buf_clear(&part_key);
                buf_put(&part_key, key);
                buf_format(&part_key, "%05zu", parts);
                if (str_compare(k, buf_str(&part_key)) >= 0) {
                    tmail_rec_body_part_change_remove(&b.c, k, old_parts.items[i].version);
                }
            }
            store_keys_drop(&old_parts);
            if (result == status_ok) {
                result = store_batch_apply(&b, &stale, err);
            }
        }
        tmail_rec_records_change_drop(&b.c);
        if (result == status_ok || !stale || tried + 1 >= STORE_TRIES) {
            break;
        }
        result = status_ok;
    }
    buf_drop(&part_key);
    return result;
}

STATUS enum status tmail_store_save_body(struct tmail_store *s, str account, str folder, uint32_t uid, str raw,
                                         struct tmail_err *err) {
    if (raw.len > TMAIL_MAX_KEPT_BODY) {
        return status_ok;
    }
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, &uid);
    enum status result = store_keep_body(s, buf_str(&key), raw, false, err);
    buf_drop(&key);
    return result;
}

static bool store_preview_edit(void *ctx, struct tmail_rec_message *r, bool found) {
    if (!found) {
        return false;
    }
    r->preview = buf_str(ctx);
    return true;
}

STATUS enum status tmail_store_set_preview(struct tmail_store *s, str account, str folder, uint32_t uid,
                                           str preview, struct tmail_err *err) {
    struct buf one;
    buf_init(&one, alloc_heap());
    tmail_one_line(preview, 200, &one);
    struct buf key;
    buf_init(&key, alloc_heap());
    store_key(&key, account, &folder, &uid);
    struct error e;
    enum status result = tmail_rec_message_update(s->host, alloc_heap(), buf_str(&key), store_preview_edit, &one, &e);
    buf_drop(&key);
    buf_drop(&one);
    return result == status_ok ? status_ok : store_failed(err, &e);
}

// ---- folders kept here --------------------------------------------------------------------------

static void store_local_key(struct buf *key, str account, const str *folder) {
    buf_clear(key);
    buf_put(key, STR("local:"));
    store_key_text(key, account);
    if (folder != nullptr) {
        store_key_text(key, *folder);
    }
}

struct store_last {
    str prefix;
    uint32_t last;
};

static bool store_last_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct store_last *l = ctx;
    if (!str_starts_with(key, l->prefix)) {
        return false;
    }
    l->last = r->uid;
    return true;
}

STATUS enum status tmail_store_add_local(struct tmail_store *s, str account, str folder, str raw,
                                         const struct tmail_flags *flags, uint32_t *uid, struct tmail_err *err) {
    // Past every UID the folder has given, not only those it has now: a freed UID given to the
    // next message would make what held it (a change to undo, an agent's id, a question asked)
    // act on that one.
    struct buf key;
    struct buf prefix;
    buf_init(&key, alloc_heap());
    buf_init(&prefix, alloc_heap());
    store_local_key(&key, account, &folder);
    store_key(&prefix, account, &folder, nullptr);
    enum status result = status_ok;
    for (unsigned tried = 0;; tried++) {
        struct store_last l = {.prefix = buf_str(&prefix)};
        struct tmail_rec_counter counter;
        uint64_t version = 0;
        struct error e;
        if (tmail_rec_message_list(s->host, alloc_heap(), l.prefix, store_last_seen, &l, &e) != status_ok ||
            tmail_rec_counter_get(s->host, alloc_heap(), buf_str(&key), &counter, &version, &e) != status_ok) {
            result = store_failed(err, &e);
            break;
        }
        uint64_t last = counter.last > l.last ? counter.last : l.last;
        if (last >= UINT32_MAX) {
            tmail_fail(err, TMAIL_CLASS(store), "the folder has given every UID");
            result = status_failed;
            break;
        }
        *uid = (uint32_t)last + 1;
        bool stale = false;
        struct tmail_rec_counter put = {.last = *uid};
        if (tmail_rec_counter_put(s->host, buf_str(&key), &put, &version, &stale, &e) == status_ok) {
            break;
        }
        if (!stale || tried + 1 >= STORE_TRIES) {
            result = store_failed(err, &e);
            break;
        }
    }
    buf_drop(&prefix);
    if (result == status_ok) {
        struct tmail_header header = {.flags = *flags, .uid = *uid, .size = (uint32_t)raw.len};
        tmail_summarize(raw, &header.summary, alloc_heap());
        result = tmail_store_add_headers(s, account, folder, &header, 1, err);
        tmail_summary_drop(&header.summary);
    }
    // The only copy: kept whatever its size.
    if (result == status_ok) {
        store_key(&key, account, &folder, uid);
        result = store_keep_body(s, buf_str(&key), raw, false, err);
    }
    buf_drop(&key);
    return result;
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

struct store_deletes_put {
    str account;
    str folder;
    uint32_t uidvalidity;
    const uint32_t *uids;
    bool done; // removed, not put
    struct buf key;
};

STATUS static enum status store_delete_step(void *ctx, size_t i, struct store_batch *b, bool *again, struct tmail_err *err) {
    struct store_deletes_put *p = ctx;
    store_key(&p->key, p->account, &p->folder, &p->uids[i]);
    if (store_batch_has(b, &tmail_rec_pending_delete_type, buf_str(&p->key))) {
        *again = true;
        return status_ok;
    }
    struct tmail_rec_pending_delete r;
    uint64_t version = 0;
    struct error e;
    if (tmail_rec_pending_delete_get(b->s->host, alloc_heap(), buf_str(&p->key), &r, &version, &e) != status_ok) {
        return store_failed(err, &e);
    }
    tmail_rec_pending_delete_clear(alloc_heap(), &r);
    if (p->done) {
        if (version != 0) {
            tmail_rec_pending_delete_change_remove(&b->c, buf_str(&p->key), version);
        }
        return status_ok;
    }
    struct tmail_rec_pending_delete put = {
        .account = p->account, .folder = p->folder, .uidvalidity = p->uidvalidity, .uid = p->uids[i]};
    tmail_rec_pending_delete_change_put(&b->c, buf_str(&p->key), &put, version);
    return status_ok;
}

STATUS static enum status store_put_deletes(struct tmail_store *s, struct store_deletes_put *p, size_t n,
                                        struct tmail_err *err) {
    buf_init(&p->key, alloc_heap());
    bool stale = false;
    enum status result = store_steps(s, n, store_delete_step, p, STORE_TRIES, &stale, err);
    buf_drop(&p->key);
    return result;
}

STATUS enum status tmail_store_add_pending_deletes(struct tmail_store *s, str account, str folder,
                                                   uint32_t uidvalidity, const uint32_t *uids, size_t n,
                                                   struct tmail_err *err) {
    struct store_deletes_put p = {.account = account, .folder = folder, .uidvalidity = uidvalidity, .uids = uids};
    return store_put_deletes(s, &p, n, err);
}

STATUS enum status tmail_store_done_deletes(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                            size_t n, struct tmail_err *err) {
    struct store_deletes_put p = {.account = account, .folder = folder, .uids = uids, .done = true};
    return store_put_deletes(s, &p, n, err);
}

struct store_delete_row {
    struct buf folder;
    uint32_t uidvalidity;
    uint32_t uid;
};

struct store_delete_rows {
    str prefix;
    struct store_delete_row *items;
    size_t len, cap;
};

static bool store_delete_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_pending_delete *r) {
    (void)version;
    struct store_delete_rows *d = ctx;
    if (!str_starts_with(key, d->prefix)) {
        return false;
    }
    if (d->len == d->cap) {
        STORE_GROW(d->items, d->cap);
    }
    struct store_delete_row *row = &d->items[d->len++];
    buf_init(&row->folder, alloc_heap());
    buf_put(&row->folder, r->folder);
    row->uidvalidity = r->uidvalidity;
    row->uid = r->uid;
    return true;
}

static int store_delete_order(const void *a, const void *b) {
    const struct store_delete_row *x = a;
    const struct store_delete_row *y = b;
    int c = str_compare(buf_str(&x->folder), buf_str(&y->folder));
    if (c != 0) {
        return c;
    }
    if (x->uidvalidity != y->uidvalidity) {
        return x->uidvalidity < y->uidvalidity ? -1 : 1;
    }
    return x->uid < y->uid ? -1 : x->uid > y->uid ? 1 : 0;
}

STATUS enum status tmail_store_pending_deletes(struct tmail_store *s, str account,
                                               struct tmail_pending_deletes *out, struct allocator *a,
                                               struct tmail_err *err) {
    tmail_pending_deletes_drop(out);
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    store_key(&prefix, account, nullptr, nullptr);
    struct store_delete_rows d = {.prefix = buf_str(&prefix)};
    struct error e;
    enum status result = tmail_rec_pending_delete_list(s->host, alloc_heap(), d.prefix, store_delete_seen, &d, &e);
    if (result != status_ok) {
        result = store_failed(err, &e);
    }
    if (result == status_ok && d.len > 0) {
        qsort(d.items, d.len, sizeof d.items[0], store_delete_order);
    }
    for (size_t i = 0; result == status_ok && i < d.len; i++) {
        const struct store_delete_row *row = &d.items[i];
        struct tmail_pending_delete *last = out->len > 0 ? &out->items[out->len - 1] : nullptr;
        if (last == nullptr || !str_eq(buf_str(&last->folder), buf_str(&row->folder)) ||
            last->uidvalidity != row->uidvalidity) {
            last = DECL_PUSH(*out, a);
            buf_init(&last->folder, out->a);
            buf_put(&last->folder, buf_str(&row->folder));
            last->uidvalidity = row->uidvalidity;
        }
        *DECL_PUSH(last->uids, out->a) = row->uid;
    }
    for (size_t i = 0; i < d.len; i++) {
        buf_drop(&d.items[i].folder);
    }
    ALLOC_DROP(alloc_heap(), d.items, d.cap);
    buf_drop(&prefix);
    return result;
}

// ---- addresses ----------------------------------------------------------------------------------

struct store_remembered {
    str addr; // lower case
    str name;
    bool used;
    int64_t now;
};

static bool store_remember_edit(void *ctx, struct tmail_rec_address *r, bool found) {
    const struct store_remembered *x = ctx;
    if (!found) {
        *r = (struct tmail_rec_address){.addr = x->addr, .name = x->name, .used = x->used ? 1 : 0, .last = x->now};
        return true;
    }
    // A name seen never replaces one known, nor does a name sent to an address already written to.
    if (x->name.len > 0 && (r->name.len == 0 || (x->used && r->used == 0))) {
        r->name = x->name;
    }
    r->used += x->used ? 1 : 0;
    r->last = r->last > x->now ? r->last : x->now;
    return true;
}

STATUS enum status tmail_store_remember(struct tmail_store *s, const struct tmail_addr *addrs, size_t n, bool used,
                                        int64_t now, struct tmail_err *err) {
    struct buf lower;
    buf_init(&lower, alloc_heap());
    enum status result = status_ok;
    for (size_t i = 0; result == status_ok && i < n && i < 100; i++) {
        if (!tmail_valid_address(buf_str(&addrs[i].addr))) {
            continue;
        }
        buf_clear(&lower);
        store_lower(buf_str(&addrs[i].addr), &lower);
        struct store_remembered x = {.addr = buf_str(&lower), .name = buf_str(&addrs[i].name), .used = used, .now = now};
        struct error e;
        if (tmail_rec_address_update(s->host, alloc_heap(), x.addr, store_remember_edit, &x, &e) != status_ok) {
            result = store_failed(err, &e);
        }
    }
    buf_drop(&lower);
    return result;
}

struct store_completing {
    str starts;   // the prefix, lower case
    struct buf word; // " " and it: a word of the name starting with it
    struct store_known_addr {
        struct buf name, addr;
        int64_t used, last;
    } *items;
    size_t len, cap;
};

static bool store_address_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_address *r) {
    (void)key;
    (void)version;
    struct store_completing *c = ctx;
    if (!store_starts_like(r->addr, c->starts) && !store_starts_like(r->name, c->starts) &&
        !store_holds_like(r->name, buf_str(&c->word))) {
        return true;
    }
    if (c->len == c->cap) {
        STORE_GROW(c->items, c->cap);
    }
    struct store_known_addr *k = &c->items[c->len++];
    buf_init(&k->name, alloc_heap());
    buf_init(&k->addr, alloc_heap());
    buf_put(&k->name, r->name);
    buf_put(&k->addr, r->addr);
    k->used = r->used;
    k->last = r->last;
    return true;
}

static int store_most_used(const void *a, const void *b) {
    const struct store_known_addr *x = a;
    const struct store_known_addr *y = b;
    if (x->used != y->used) {
        return x->used > y->used ? -1 : 1;
    }
    return x->last > y->last ? -1 : x->last < y->last ? 1 : 0;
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
    struct store_completing c = {.starts = buf_str(&lower)};
    buf_init(&c.word, alloc_heap());
    buf_put_byte(&c.word, ' ');
    buf_put(&c.word, buf_str(&lower));
    struct error e;
    enum status result = tmail_rec_address_list(s->host, alloc_heap(), STR(""), store_address_seen, &c, &e);
    if (result != status_ok) {
        result = store_failed(err, &e);
    }
    if (result == status_ok && c.len > 0) {
        qsort(c.items, c.len, sizeof c.items[0], store_most_used);
    }
    for (size_t i = 0; result == status_ok && i < c.len && out->len < limit; i++) {
        struct tmail_addr *x = DECL_PUSH(*out, a);
        buf_init(&x->name, out->a);
        buf_init(&x->addr, out->a);
        tmail_one_line(buf_str(&c.items[i].name), TMAIL_MAX_NAME, &x->name);
        tmail_one_line(buf_str(&c.items[i].addr), TMAIL_MAX_NAME, &x->addr);
    }
    for (size_t i = 0; i < c.len; i++) {
        buf_drop(&c.items[i].name);
        buf_drop(&c.items[i].addr);
    }
    ALLOC_DROP(alloc_heap(), c.items, c.cap);
    buf_drop(&c.word);
    buf_drop(&lower);
    return result;
}

// ---- changes ------------------------------------------------------------------------------------

static void store_change_key(struct buf *key, int64_t id) {
    buf_clear(key);
    buf_format(key, "%020" PRId64, id);
}

static str store_kind_name(const struct tmail_change *c, bool *on) {
    *on = c->what != tmail_what_move && c->on;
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

// A change's record, its messages' in rows (as many as the change has), made from c.
static void store_change_record(const struct tmail_change *c, struct tmail_rec_changed *rows,
                                struct tmail_rec_change *r) {
    bool on = false;
    str kind = store_kind_name(c, &on);
    for (size_t i = 0; i < c->messages.len; i++) {
        const struct tmail_changed *m = &c->messages.items[i];
        rows[i] = (struct tmail_rec_changed){
            .account = buf_str(&m->account),
            .folder = buf_str(&m->folder),
            .uidvalidity = m->uidvalidity,
            .uid = m->uid,
            .message_id = buf_str(&m->message_id),
            .had = m->had,
            .moved_to = buf_str(&m->moved_to),
            .new_uid = m->new_uid,
            .moved_uidvalidity = m->moved_uidvalidity,
            .moved_floor = m->moved_floor,
            .size = m->size,
        };
    }
    *r = (struct tmail_rec_change){
        .id = c->id,
        .at = c->at,
        .who = buf_str(&c->who),
        .kind = kind,
        .tag = c->what == tmail_what_tag ? buf_str(&c->tag) : STR(""),
        .turned_on = on,
        .undone = c->undone,
        .messages = {rows, c->messages.len},
    };
}

// Puts c at its id, as read at version, in b.
static void store_change_put(struct store_batch *b, const struct tmail_change *c, uint64_t version,
                             struct buf *key) {
    struct tmail_rec_changed *rows = ALLOC_ZEROED(alloc_heap(), struct tmail_rec_changed, c->messages.len + 1);
    struct tmail_rec_change r;
    store_change_record(c, rows, &r);
    store_change_key(key, c->id);
    tmail_rec_change_change_put(&b->c, buf_str(key), &r, version);
    ALLOC_DROP(alloc_heap(), rows, c->messages.len + 1);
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

// Every change kept, oldest first, and the version each was read at.
struct store_all_changes {
    struct tmail_changes list;
    uint64_t *versions;
    size_t cap;
};

static bool store_change_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_change *r) {
    (void)key;
    struct store_all_changes *all = ctx;
    struct tmail_change *c = DECL_PUSH(all->list, alloc_heap());
    store_change_of(r, c, alloc_heap());
    if (all->list.len > all->cap) {
        STORE_GROW(all->versions, all->cap);
    }
    all->versions[all->list.len - 1] = version;
    return true;
}

static void store_all_changes_drop(struct store_all_changes *all) {
    tmail_changes_drop(&all->list);
    ALLOC_DROP(alloc_heap(), all->versions, all->cap);
    *all = (struct store_all_changes){0};
}

STATUS static enum status store_all_changes(struct tmail_store *s, struct store_all_changes *out,
                                            struct tmail_err *err) {
    store_all_changes_drop(out);
    struct error e;
    if (tmail_rec_change_list(s->host, alloc_heap(), STR(""), store_change_seen, out, &e) != status_ok) {
        store_all_changes_drop(out);
        return store_failed(err, &e);
    }
    return status_ok;
}

// Puts (or, where gone is set, removes) each change of all marked in edited, in changes of many.
struct store_changes_edit {
    struct store_all_changes *all;
    const bool *edited;
    const bool *gone;
    struct buf key;
};

STATUS static enum status store_change_edit_step(void *ctx, size_t i, struct store_batch *b, bool *again,
                                          struct tmail_err *err) {
    (void)again;
    (void)err;
    struct store_changes_edit *x = ctx;
    if (!x->edited[i]) {
        return status_ok;
    }
    const struct tmail_change *c = &x->all->list.items[i];
    if (x->gone != nullptr && x->gone[i]) {
        store_change_key(&x->key, c->id);
        tmail_rec_change_change_remove(&b->c, buf_str(&x->key), x->all->versions[i]);
    } else {
        store_change_put(b, c, x->all->versions[i], &x->key);
    }
    return status_ok;
}

// Reads every change, lets edit mark those it changed (and those to go), writes them back; all of it
// again when another change got there first.
typedef void store_changes_fn(void *ctx, struct store_all_changes *all, bool *edited, bool *gone);

STATUS static enum status store_edit_changes(struct tmail_store *s, store_changes_fn *edit, void *ctx,
                                             struct tmail_err *err) {
    struct store_all_changes all = {0};
    enum status result = status_ok;
    for (unsigned tried = 0;; tried++) {
        result = store_all_changes(s, &all, err);
        if (result != status_ok) {
            break;
        }
        size_t n = all.list.len;
        bool *edited = ALLOC_ZEROED(alloc_heap(), bool, n + 1);
        bool *gone = ALLOC_ZEROED(alloc_heap(), bool, n + 1);
        edit(ctx, &all, edited, gone);
        struct store_changes_edit x = {.all = &all, .edited = edited, .gone = gone};
        buf_init(&x.key, alloc_heap());
        bool stale = false;
        result = store_steps(s, n, store_change_edit_step, &x, 1, &stale, err);
        buf_drop(&x.key);
        ALLOC_DROP(alloc_heap(), edited, n + 1);
        ALLOC_DROP(alloc_heap(), gone, n + 1);
        if (result == status_ok || !stale || tried + 1 >= STORE_TRIES) {
            break;
        }
    }
    store_all_changes_drop(&all);
    return result;
}

struct store_adding {
    const struct tmail_change *change;
    int64_t now;
    int64_t id;
};

STATUS enum status tmail_store_add_change(struct tmail_store *s, const struct tmail_change *change, int64_t now,
                                          int64_t *id, struct tmail_err *err) {
    struct store_all_changes all = {0};
    struct buf key;
    buf_init(&key, alloc_heap());
    enum status result = status_ok;
    for (unsigned tried = 0;; tried++) {
        struct tmail_rec_counter counter;
        uint64_t counter_version = 0;
        struct error e;
        result = store_all_changes(s, &all, err);
        if (result == status_ok &&
            tmail_rec_counter_get(s->host, alloc_heap(), STR("change"), &counter, &counter_version, &e) != status_ok) {
            result = store_failed(err, &e);
        }
        if (result != status_ok) {
            break;
        }
        // Never an id given before, the counter's or one still kept.
        int64_t last = (int64_t)counter.last;
        if (all.list.len > 0 && all.list.items[all.list.len - 1].id > last) {
            last = all.list.items[all.list.len - 1].id;
        }
        *id = last + 1;
        struct store_batch b;
        store_batch_init(&b, s);
        struct tmail_rec_counter next = {.last = (uint64_t)*id};
        tmail_rec_counter_change_put(&b.c, STR("change"), &next, counter_version);
        struct tmail_change kept = *change;
        kept.id = *id;
        store_change_put(&b, &kept, 0, &key);
        // Those past their time, or past the newest TMAIL_MAX_CHANGES, go.
        for (size_t i = 0; i < all.list.len && b.c.count < STORE_CHANGE_ITEMS; i++) {
            const struct tmail_change *c = &all.list.items[i];
            if (c->at < now - TMAIL_KEEP_CHANGES_FOR || c->id <= *id - TMAIL_MAX_CHANGES) {
                store_change_key(&key, c->id);
                tmail_rec_change_change_remove(&b.c, buf_str(&key), all.versions[i]);
            }
        }
        bool stale = false;
        result = store_batch_apply(&b, &stale, err);
        tmail_rec_records_change_drop(&b.c);
        if (result == status_ok || !stale || tried + 1 >= STORE_TRIES) {
            break;
        }
    }
    buf_drop(&key);
    store_all_changes_drop(&all);
    return result;
}

static int store_newest_first(const void *a, const void *b) {
    const struct tmail_change *x = a;
    const struct tmail_change *y = b;
    return x->id > y->id ? -1 : x->id < y->id ? 1 : 0;
}

// The changes kept, the newest first, at most limit, none older than TMAIL_KEEP_CHANGES_FOR, and only
// id's when only_id; without a tag changed by hand to one that is no tag.
STATUS static enum status store_read_changes(struct tmail_store *s, size_t limit, const int64_t *only_id,
                                             struct tmail_changes *out, struct allocator *a, struct tmail_err *err) {
    tmail_changes_drop(out);
    int64_t oldest = store_now() - TMAIL_KEEP_CHANGES_FOR;
    struct store_all_changes all = {0};
    if (store_all_changes(s, &all, err) != status_ok) {
        return status_failed;
    }
    if (all.list.len > 0) {
        qsort(all.list.items, all.list.len, sizeof all.list.items[0], store_newest_first);
    }
    struct buf normal;
    buf_init(&normal, alloc_heap());
    for (size_t i = 0; i < all.list.len; i++) {
        struct tmail_change *c = &all.list.items[i];
        buf_clear(&normal);
        bool wanted = out->len < limit && c->at >= oldest && (only_id == nullptr || c->id == *only_id);
        if (wanted && c->what == tmail_what_tag &&
            !(tmail_tag_normalize(buf_str(&c->tag), &normal) && str_eq(buf_str(&normal), buf_str(&c->tag)))) {
            wanted = false;
        }
        if (!wanted) {
            continue;
        }
        // Copied into a's.
        struct tmail_change *kept = DECL_PUSH(*out, a);
        tmail_change_init(kept, out->a);
        kept->id = c->id;
        kept->at = c->at;
        kept->what = c->what;
        kept->on = c->on;
        kept->undone = c->undone;
        buf_put(&kept->who, buf_str(&c->who));
        buf_put(&kept->tag, buf_str(&c->tag));
        for (size_t k = 0; k < c->messages.len; k++) {
            const struct tmail_changed *x = &c->messages.items[k];
            struct tmail_changed *m = DECL_PUSH(kept->messages, out->a);
            tmail_changed_init(m, out->a);
            buf_put(&m->account, buf_str(&x->account));
            buf_put(&m->folder, buf_str(&x->folder));
            m->uidvalidity = x->uidvalidity;
            m->uid = x->uid;
            buf_put(&m->message_id, buf_str(&x->message_id));
            m->had = x->had;
            buf_put(&m->moved_to, buf_str(&x->moved_to));
            m->new_uid = x->new_uid;
            m->moved_uidvalidity = x->moved_uidvalidity;
            m->moved_floor = x->moved_floor;
            m->size = x->size;
        }
    }
    buf_drop(&normal);
    store_all_changes_drop(&all);
    return status_ok;
}

STATUS enum status tmail_store_changes(struct tmail_store *s, size_t limit, struct tmail_changes *out,
                                       struct allocator *a, struct tmail_err *err) {
    return store_read_changes(s, limit, nullptr, out, a, err);
}

STATUS enum status tmail_store_change(struct tmail_store *s, int64_t id, struct tmail_change *out, bool *found,
                                      struct allocator *a, struct tmail_err *err) {
    *found = false;
    struct tmail_changes list = {0};
    if (store_read_changes(s, 1, &id, &list, a, err) != status_ok) {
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

static bool store_has_uid(const uint32_t *uids, size_t n, uint32_t uid) {
    for (size_t i = 0; i < n; i++) {
        if (uids[i] == uid) {
            return true;
        }
    }
    return false;
}

struct store_moved {
    str account, folder, to;
    uint32_t uidvalidity, to_uidvalidity, floor;
    const uint32_t *uids;
    size_t n;
    bool forget; // forget_changed's: their Message-IDs go
};

static void store_moved_edit(void *ctx, struct store_all_changes *all, bool *edited, bool *gone) {
    (void)gone;
    const struct store_moved *x = ctx;
    for (size_t i = 0; i < all->list.len; i++) {
        struct tmail_change *c = &all->list.items[i];
        for (size_t k = 0; k < c->messages.len; k++) {
            struct tmail_changed *m = &c->messages.items[k];
            if (!str_eq(buf_str(&m->account), x->account)) {
                continue;
            }
            if (x->forget) {
                bool here = str_eq(buf_str(&m->folder), x->folder) && store_has_uid(x->uids, x->n, m->uid);
                bool there = str_eq(buf_str(&m->moved_to), x->folder) && store_has_uid(x->uids, x->n, m->new_uid);
                if ((here || there) && m->message_id.len > 0) {
                    buf_clear(&m->message_id);
                    edited[i] = true;
                }
            } else if (str_eq(buf_str(&m->folder), x->folder) && m->uidvalidity == x->uidvalidity &&
                       store_has_uid(x->uids, x->n, m->uid) && str_eq(buf_str(&m->moved_to), x->to) &&
                       m->moved_floor == 0) {
                m->moved_uidvalidity = x->to_uidvalidity;
                m->moved_floor = x->floor;
                edited[i] = true;
            }
        }
    }
}

STATUS enum status tmail_store_set_moved(struct tmail_store *s, str account, str folder, uint32_t uidvalidity,
                                         const uint32_t *uids, size_t n, str to, uint32_t to_uidvalidity,
                                         uint32_t floor, struct tmail_err *err) {
    struct store_moved x = {.account = account,
                            .folder = folder,
                            .to = to,
                            .uidvalidity = uidvalidity,
                            .to_uidvalidity = to_uidvalidity,
                            .floor = floor,
                            .uids = uids,
                            .n = n};
    return store_edit_changes(s, store_moved_edit, &x, err);
}

STATUS enum status tmail_store_forget_changed(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                              size_t n, struct tmail_err *err) {
    struct store_moved x = {.account = account, .folder = folder, .uids = uids, .n = n, .forget = true};
    return store_edit_changes(s, store_moved_edit, &x, err);
}

static void store_prune_edit(void *ctx, struct store_all_changes *all, bool *edited, bool *gone) {
    int64_t oldest = *(const int64_t *)ctx;
    for (size_t i = 0; i < all->list.len; i++) {
        edited[i] = gone[i] = all->list.items[i].at < oldest;
    }
}

// Drops changes past TMAIL_KEEP_CHANGES_FOR: they're never shown.
STATUS static enum status store_prune_changes(struct tmail_store *s, struct tmail_err *err) {
    int64_t oldest = store_now() - TMAIL_KEEP_CHANGES_FOR;
    return store_edit_changes(s, store_prune_edit, &oldest, err);
}

static bool store_undone_edit(void *ctx, struct tmail_rec_change *r, bool found) {
    (void)ctx;
    if (!found) {
        return false;
    }
    r->undone = true;
    return true;
}

STATUS enum status tmail_store_set_undone(struct tmail_store *s, int64_t id, struct tmail_err *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    store_change_key(&key, id);
    struct error e;
    enum status result = tmail_rec_change_update(s->host, alloc_heap(), buf_str(&key), store_undone_edit, nullptr, &e);
    buf_drop(&key);
    return result == status_ok ? status_ok : store_failed(err, &e);
}

struct store_with_id {
    str account, folder, message_id;
    uint32_t uid;
    bool found;
};

static bool store_with_id_seen(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct store_with_id *w = ctx;
    if (str_eq(r->message_id, w->message_id) && str_eq(r->account, w->account) && str_eq(r->folder, w->folder) &&
        (!w->found || r->uid > w->uid)) {
        w->uid = r->uid;
        w->found = true;
    }
    return true;
}

STATUS enum status tmail_store_message_with_id(struct tmail_store *s, str account, str folder, str message_id,
                                               struct tmail_message *out, bool *found, struct allocator *a,
                                               struct tmail_err *err) {
    *found = false;
    if (message_id.len == 0) {
        return status_ok;
    }
    struct store_with_id w = {.account = account, .folder = folder, .message_id = message_id};
    struct error e;
    if (tmail_rec_message_list_by_message_id(s->host, alloc_heap(), &message_id, &message_id, nullptr,
                                             store_with_id_seen, &w, &e) != status_ok) {
        return store_failed(err, &e);
    }
    if (!w.found) {
        return status_ok;
    }
    return tmail_store_message(s, account, folder, w.uid, out, found, a, err);
}

static void store_forget_edit(void *ctx, struct store_all_changes *all, bool *edited, bool *gone) {
    str account = *(const str *)ctx;
    for (size_t i = 0; i < all->list.len; i++) {
        struct tmail_change *c = &all->list.items[i];
        size_t kept = 0;
        for (size_t k = 0; k < c->messages.len; k++) {
            if (str_eq(buf_str(&c->messages.items[k].account), account)) {
                tmail_changed_drop(&c->messages.items[k]);
                continue;
            }
            c->messages.items[kept++] = c->messages.items[k];
        }
        edited[i] = kept != c->messages.len || kept == 0;
        gone[i] = kept == 0;
        c->messages.len = kept;
    }
}

STATUS enum status tmail_store_forget_account(struct tmail_store *s, str account, struct tmail_err *err) {
    struct buf prefix;
    buf_init(&prefix, alloc_heap());
    store_key(&prefix, account, nullptr, nullptr);
    enum status result = store_remove_mail(s, account, nullptr, err);
    if (result == status_ok) {
        result = store_remove_prefix(s, &store_folders, buf_str(&prefix), STR(""), err);
    }
    if (result == status_ok) {
        result = store_remove_prefix(s, &store_deletes, buf_str(&prefix), STR(""), err);
    }
    if (result == status_ok) {
        store_local_key(&prefix, account, nullptr);
        result = store_remove_prefix(s, &store_counters, buf_str(&prefix), STR(""), err);
    }
    if (result == status_ok) {
        result = store_edit_changes(s, store_forget_edit, &account, err);
    }
    buf_drop(&prefix);
    return result;
}

// ---- the old cache, imported once ---------------------------------------------------------------

struct store_import {
    struct tmail_store *s;
    struct store_batch b;
    enum status result;
    struct tmail_err *err;
    struct buf key, place, order;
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

// Applies the change when it's full (or at the end); false, the import failed, when it fails.
static bool store_import_flush(struct store_import *im, bool end) {
    if (im->result != status_ok) {
        return false;
    }
    if (!end && !store_batch_full(&im->b)) {
        return true;
    }
    bool stale = false;
    im->result = store_batch_apply(&im->b, &stale, im->err);
    return im->result == status_ok;
}

// The version kept at key of a type, through its get: 0 for none.
#define STORE_IMPORT_VERSION(type)                                                                                 \
    static bool store_import_has_##type(struct store_import *im, str key) {                                        \
        struct tmail_rec_##type r;                                                                                 \
        uint64_t version = 0;                                                                                      \
        struct error e;                                                                                            \
        if (tmail_rec_##type##_get(im->s->host, alloc_heap(), key, &r, &version, &e) != status_ok) {               \
            im->result = store_failed(im->err, &e);                                                                \
            return true;                                                                                           \
        }                                                                                                          \
        tmail_rec_##type##_clear(alloc_heap(), &r);                                                                \
        return version != 0;                                                                                       \
    }

STORE_IMPORT_VERSION(folder)
STORE_IMPORT_VERSION(message)
STORE_IMPORT_VERSION(pending_delete)
STORE_IMPORT_VERSION(address)
STORE_IMPORT_VERSION(change)

// folders: account, name, shown, delimiter, role, selectable, uidvalidity, low, high, unread, total.
static bool store_import_folder(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    str account = old_text(c, n, 0);
    str name = old_text(c, n, 1);
    store_key(&im->key, account, &name, nullptr);
    if (store_import_has_folder(im, buf_str(&im->key))) {
        return im->result == status_ok;
    }
    struct tmail_rec_folder r = {
        .account = account,
        .name = name,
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
    tmail_rec_folder_change_put(&im->b.c, buf_str(&im->key), &r, 0);
    return store_import_flush(im, false);
}

// messages: account, folder, uid, message_id, in_reply_to, refs, date, from_name, from_addr, to_list,
// cc_list, subject, attachments, seen, flagged, answered, draft, size, preview, pop_id, tags.
static bool store_import_message(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    str account = old_text(c, n, 0);
    str folder = old_text(c, n, 1);
    uint32_t uid = old_u32(c, n, 2);
    store_key(&im->key, account, &folder, &uid);
    if (store_import_has_message(im, buf_str(&im->key))) {
        return im->result == status_ok;
    }
    int64_t date = old_int(c, n, 6);
    store_order(&im->place, store_place_hash(account, folder), date, uid);
    store_order(&im->order, store_account_hash(account), date, uid);
    struct tmail_rec_message r = {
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
        .place = buf_str(&im->place),
        .account_order = buf_str(&im->order),
    };
    tmail_rec_message_change_put(&im->b.c, buf_str(&im->key), &r, 0);
    return store_import_flush(im, false);
}

// bodies: account, folder, uid, raw. Each in changes of its own, as a body kept here is.
static bool store_import_body(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    str account = old_text(c, n, 0);
    str folder = old_text(c, n, 1);
    uint32_t uid = old_u32(c, n, 2);
    store_key(&im->key, account, &folder, &uid);
    im->result = store_keep_body(im->s, buf_str(&im->key), old_text(c, n, 3), true, im->err);
    return im->result == status_ok;
}

// pending_deletes: account, folder, uidvalidity, uid.
static bool store_import_delete(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    str account = old_text(c, n, 0);
    str folder = old_text(c, n, 1);
    uint32_t uid = old_u32(c, n, 3);
    store_key(&im->key, account, &folder, &uid);
    if (store_import_has_pending_delete(im, buf_str(&im->key))) {
        return im->result == status_ok;
    }
    struct tmail_rec_pending_delete r = {
        .account = account, .folder = folder, .uidvalidity = old_u32(c, n, 2), .uid = uid};
    tmail_rec_pending_delete_change_put(&im->b.c, buf_str(&im->key), &r, 0);
    return store_import_flush(im, false);
}

struct store_counter_max {
    uint64_t last;
};

static bool store_counter_max_edit(void *ctx, struct tmail_rec_counter *r, bool found) {
    uint64_t last = ((const struct store_counter_max *)ctx)->last;
    if (found && r->last >= last) {
        return false;
    }
    r->last = last;
    return true;
}

// local_uids: account, folder, last.
static bool store_import_local(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    str account = old_text(c, n, 0);
    str folder = old_text(c, n, 1);
    store_local_key(&im->key, account, &folder);
    struct store_counter_max x = {.last = old_u32(c, n, 2)};
    struct error e;
    if (tmail_rec_counter_update(im->s->host, alloc_heap(), buf_str(&im->key), store_counter_max_edit, &x, &e) !=
        status_ok) {
        im->result = store_failed(im->err, &e);
    }
    return im->result == status_ok;
}

// addresses: addr, name, used, last.
static bool store_import_address(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
    buf_clear(&im->key);
    store_lower(old_text(c, n, 0), &im->key);
    if (im->key.len == 0 || store_import_has_address(im, buf_str(&im->key))) {
        return im->result == status_ok;
    }
    struct tmail_rec_address r = {
        .addr = buf_str(&im->key), .name = old_text(c, n, 1), .used = old_int(c, n, 2), .last = old_int(c, n, 3)};
    tmail_rec_address_change_put(&im->b.c, buf_str(&im->key), &r, 0);
    return store_import_flush(im, false);
}

// changes: id (the rowid), at, who, kind, tag, turned_on, undone. Those past their time aren't kept.
static bool store_import_change(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    struct store_import *im = ctx;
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
static bool store_import_changed(void *ctx, int64_t rowid, const struct tmail_old_value *c, size_t n) {
    (void)rowid;
    struct store_import *im = ctx;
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
    if (tmail_old_db_open(path, &db, err) != status_ok) {
        return status_failed;
    }
    struct store_import im = {.s = s, .err = err, .oldest = store_now() - TMAIL_KEEP_CHANGES_FOR};
    store_batch_init(&im.b, s);
    buf_init(&im.key, alloc_heap());
    buf_init(&im.place, alloc_heap());
    buf_init(&im.order, alloc_heap());
    static const struct {
        const char *table;
        tmail_old_row_fn *row;
    } tables[] = {
        {"folders", store_import_folder},     {"messages", store_import_message},
        {"bodies", store_import_body},        {"pending_deletes", store_import_delete},
        {"local_uids", store_import_local},   {"addresses", store_import_address},
        {"changes", store_import_change},     {"changed", store_import_changed},
    };
    for (size_t t = 0; im.result == status_ok && t < sizeof tables / sizeof tables[0]; t++) {
        bool found = false;
        enum status read = tmail_old_db_rows(db, str_from(tables[t].table), tables[t].row, &im, &found, err);
        if (read != status_ok) {
            im.result = status_failed;
        }
        (void)store_import_flush(&im, true);
    }
    // The changes, with their messages, and the counter past every id the old cache gave.
    for (size_t i = 0; im.result == status_ok && i < im.changes.len; i++) {
        const struct tmail_change *c = &im.changes.items[i];
        store_change_key(&im.key, c->id);
        if (store_import_has_change(&im, buf_str(&im.key)) || im.result != status_ok) {
            continue;
        }
        store_change_put(&im.b, c, 0, &im.key);
        (void)store_import_flush(&im, false);
    }
    (void)store_import_flush(&im, true);
    if (im.result == status_ok && im.last_change > 0) {
        struct store_counter_max x = {.last = (uint64_t)im.last_change};
        struct error e;
        if (tmail_rec_counter_update(s->host, alloc_heap(), STR("change"), store_counter_max_edit, &x, &e) !=
            status_ok) {
            im.result = store_failed(err, &e);
        }
    }
    tmail_changes_drop(&im.changes);
    tmail_rec_records_change_drop(&im.b.c);
    buf_drop(&im.key);
    buf_drop(&im.place);
    buf_drop(&im.order);
    tmail_old_db_close(db);
    if (im.result != status_ok) {
        tmail_err_context(err, STR("importing the old cache"));
    }
    return im.result;
}

// path with suffix after it.
static void store_path_with(struct buf *out, str path, str suffix) {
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
        store_path_with(&from, path, str_from(moves[i][0]));
        store_path_with(&to, path, str_from(moves[i][1]));
        struct error e;
        if (platform_is_file(buf_str(&from)) && platform_file_rename(buf_str(&from), buf_str(&to), &e) != status_ok) {
            result = store_failed(err, &e);
        }
    }
    buf_drop(&from);
    buf_drop(&to);
    return result;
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
