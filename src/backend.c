// tuimail's database (tuimail_database.h), and its named calls (gen/tuimail/calls.proto), answered on the database's
// thread. What is kept and how is here alone; what is shown of it is the asker's (src/store.c). Nothing here reaches a
// mail server.
#include "tuimail_database.h"

#include <stdlib.h>
#include <string.h>

#include "keys.h"

#include "tuimail/records.h"
#include "tuimail/records.inc"

enum : uint32_t {
    BE_SCAN = 2000, // the rows a call reads at most, as it looks for some
    BE_UIDS = 20000,
    BE_REMOVES = 200, // the records one removes
    BE_TAGS = 200,
};
enum : size_t {
    BE_GIVES = (size_t)400 << 10U,   // the bytes of rows one gives, about
    BE_TAKES_OUT = (size_t)4 << 20U, // the bytes of the records one removes, about
};

#define BE_S(s) (int)(s).len, (s).ptr

enum status tmail_database_init(struct lang_backend *kept, struct error *err) {
    return lang_backend_init(kept, &tmail_rec_records_tables, err);
}

enum status tmail_database_open(struct house_host *host, struct lang_backend *kept, struct lang_db **out,
                                struct error *err) {
    const struct lang_db_options options = {.tables = &tmail_rec_records_tables, .backend = kept};
    if (lang_db_open(host, &options, out, err) != status_ok) {
        return status_failed;
    }
    if (tmail_rec_records_declare(host, err) == status_ok) {
        return status_ok;
    }
    struct error closing;
    (void)lang_db_close(*out, &closing); // what stopped it is said in err
    *out = nullptr;
    return status_failed;
}

// A key, or another text, being made: the call's.
static struct buf be_text(struct allocator *a) {
    struct buf b;
    buf_init(&b, a);
    return b;
}

static str be_key(struct allocator *a, str account, const str *folder, const uint32_t *uid) {
    struct buf key = be_text(a);
    tmail_key(&key, account, folder, uid);
    return buf_str(&key);
}

// Room for one more of len in items, from the call's arena: doubled at each power of two.
#define BE_ROOM(a, items, len)                                                                                     \
    do {                                                                                                           \
        if (((len) & ((len)-1)) == 0) {                                                                            \
            typeof(items) grown_ = ALLOC_ZEROED(a, typeof(*(items)), (len) == 0 ? 1 : (len)*2);                    \
            for (size_t at_ = 0; at_ < (len); at_++) {                                                             \
                grown_[at_] = (items)[at_];                                                                        \
            }                                                                                                      \
            (items) = grown_;                                                                                      \
        }                                                                                                          \
    } while (0)

// ---- folders

struct be_folders {
    struct allocator *a;
    struct tmail_rec_folder_list *out;
    uint64_t **versions; // when given
    str prefix;
};

static bool be_folder(void *ctx, str key, uint64_t version, const struct tmail_rec_folder *r) {
    struct be_folders *f = ctx;
    if (!str_starts_with(key, f->prefix)) {
        return false;
    }
    if (f->versions != nullptr) {
        BE_ROOM(f->a, *f->versions, f->out->len);
        (*f->versions)[f->out->len] = version;
    }
    const struct tmail_rec_folder *kept = lang_copy(f->a, &tmail_rec_folder_desc, r);
    *(struct tmail_rec_folder *)lang_list_push(f->a, &tmail_rec_folder_desc, f->out) = *kept;
    return true;
}

STATUS static enum status be_folders(struct house_node *node, struct allocator *a, str account,
                                     struct tmail_rec_folder_list *out, uint64_t **versions, struct error *err) {
    struct be_folders f = {.a = a, .out = out, .versions = versions, .prefix = be_key(a, account, nullptr, nullptr)};
    return tmail_rec_folder_list_on(node, a, f.prefix, be_folder, &f, err);
}

enum status tmail_rec_folders_on(struct house_node *node, struct allocator *a, const struct tmail_rec_folders_ask *in,
                                 struct tmail_rec_folders_answer *out, struct error *err) {
    if (!in->one) {
        return be_folders(node, a, in->account, &out->folders, nullptr, err);
    }
    struct tmail_rec_folder one;
    uint64_t version = 0;
    enum status st =
        tmail_rec_folder_get_on(node, a, be_key(a, in->account, &in->folder, nullptr), &one, &version, err);
    if (st == status_ok && version != 0) {
        *(struct tmail_rec_folder *)lang_list_push(a, &tmail_rec_folder_desc, &out->folders) = one;
    }
    return st;
}

struct be_count {
    struct allocator *a;
    struct tmail_rec_count_answer *out;
    str last;
    uint32_t seen;
};

static bool be_counted(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct be_count *c = ctx;
    c->out->total++;
    c->out->unread += r->seen ? 0U : 1U;
    if (++c->seen == BE_SCAN) {
        c->last = lang_str_copy(c->a, key);
        return false;
    }
    return true;
}

enum status tmail_rec_count_on(struct house_node *node, struct allocator *a, const struct tmail_rec_count_ask *in,
                               struct tmail_rec_count_answer *out, struct error *err) {
    struct be_count c = {.a = a, .out = out};
    const struct tmail_rec_records_keys keys = {.prefix = be_key(a, in->account, &in->folder, nullptr),
                                                .after = in->after};
    enum status st = tmail_rec_message_list_keys_on(node, alloc_heap(), &keys, be_counted, &c, err);
    out->next = c.last;
    return st;
}

STATUS static enum status be_folder_set(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                        const struct tmail_rec_set_folder_ask *in, struct error *err) {
    str key = be_key(a, in->account, &in->folder, nullptr);
    struct tmail_rec_folder r;
    uint64_t version = 0;
    if (tmail_rec_folder_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    if (version == 0) {
        return status_ok;
    }
    if (in->counts) {
        r.unread = in->unread;
        r.total = in->total;
    } else {
        r.uidvalidity = in->uidvalidity;
        r.low = in->low;
        r.high = in->high;
    }
    return tmail_rec_folder_put_in(w, key, &r, &version, err);
}

enum status tmail_rec_set_folder_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                    const struct tmail_rec_set_folder_ask *in,
                                    struct tmail_rec_set_folder_answer *out, struct error *err) {
    (void)out;
    return be_folder_set(node, w, a, in, err);
}

// ---- mail removed

// Keys listed, and what their records come to.
struct be_keys {
    struct allocator *a;
    str keep; // those that begin with it aren't (empty: none)
    str *keys;
    uint64_t *versions;
    size_t len, most, bytes, most_bytes;
    bool full;
};

static struct be_keys be_keys_page(struct allocator *a) {
    return (struct be_keys){.a = a, .most = BE_REMOVES, .most_bytes = BE_TAKES_OUT};
}

static bool be_keys_take(struct be_keys *k, str key, uint64_t version, size_t bytes) {
    if (k->keep.len > 0 && str_starts_with(key, k->keep)) {
        return true;
    }
    if (k->len == k->most || k->bytes >= k->most_bytes) {
        k->full = true;
        return false;
    }
    BE_ROOM(k->a, k->keys, k->len);
    BE_ROOM(k->a, k->versions, k->len);
    k->keys[k->len] = lang_str_copy(k->a, key);
    k->versions[k->len++] = version;
    k->bytes += key.len + bytes;
    return true;
}

STATUS static enum status be_folder_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_message_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_body_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_body_part_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_words_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_pending_delete_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_counter_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
// A type's records whose keys begin with prefix removed, as far as k goes; bytes_of: what one, r, comes to.
#define BE_REMOVE(type, bytes_of)                                                                                  \
    static bool be_##type##_key(void *ctx, str key, uint64_t version, const struct tmail_rec_##type *r) {          \
        (void)r;                                                                                                   \
        return be_keys_take(ctx, key, version, bytes_of);                                                          \
    }                                                                                                              \
    static enum status be_##type##_remove(struct house_node *node, struct lang_writing *w, str prefix,             \
                                                 struct be_keys *k, struct error *err) {                           \
        const struct tmail_rec_records_keys keys = {.prefix = prefix};                                             \
        size_t from = k->len;                                                                                      \
        enum status st = tmail_rec_##type##_list_keys_on(node, alloc_heap(), &keys, be_##type##_key, k, err);      \
        for (size_t i = from; st == status_ok && i < k->len; i++) {                                                \
            st = tmail_rec_##type##_remove_in(w, k->keys[i], k->versions[i], err);                                 \
        }                                                                                                          \
        return st;                                                                                                 \
    }
BE_REMOVE(folder, 100)
BE_REMOVE(message, 1000)
BE_REMOVE(body, r->raw.len)
BE_REMOVE(body_part, r->raw.len)
BE_REMOVE(words, r->text.len)
BE_REMOVE(pending_delete, 100)
BE_REMOVE(counter, 0)

typedef enum status be_remove_fn(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                 struct error *err);

// The mail whose keys begin with prefix removed, but k's keep: a page of it; k->full while there is more. The parts
// first and the headers last, so what is cut off half-way still names what is left.
STATUS static enum status be_mail_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                         struct error *err) {
    static be_remove_fn *const types[] = {be_body_part_remove, be_words_remove, be_body_remove, be_message_remove};
    enum status st = status_ok;
    for (size_t t = 0; st == status_ok && !k->full && t < sizeof types / sizeof types[0]; t++) {
        st = types[t](node, w, prefix, k, err);
    }
    return st;
}

enum status tmail_rec_set_folders_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_set_folders_ask *in,
                                     struct tmail_rec_set_folders_answer *out, struct error *err) {
    struct tmail_rec_folder_list old = {};
    uint64_t *versions = nullptr;
    enum status st = be_folders(node, a, in->account, &old, &versions, err);
    // Folders gone from the server go, with their mail.
    struct be_keys k = be_keys_page(a);
    for (size_t i = 0; st == status_ok && i < old.len; i++) {
        str name = old.items[i].name;
        bool kept = false;
        for (size_t n = 0; n < in->folders.len && !kept; n++) {
            kept = str_eq(in->folders.items[n].name, name);
        }
        if (kept) {
            continue;
        }
        str key = be_key(a, in->account, &name, nullptr);
        st = be_mail_remove(node, w, key, &k, err);
        if (st == status_ok && k.full) {
            out->more = true;
            return status_ok;
        }
        st = st == status_ok ? tmail_rec_folder_remove_in(w, key, versions[i], err) : st;
    }
    for (size_t n = 0; st == status_ok && n < in->folders.len; n++) {
        // What the server says of it now; what's known of its state stays.
        struct tmail_rec_folder put = in->folders.items[n];
        str key = be_key(a, in->account, &put.name, nullptr);
        struct tmail_rec_folder r = {};
        uint64_t version = 0;
        st = tmail_rec_folder_get_on(node, a, key, &r, &version, err);
        put.account = in->account;
        put.uidvalidity = r.uidvalidity;
        put.low = r.low;
        put.high = r.high;
        put.unread = r.unread;
        put.total = r.total;
        st = st == status_ok ? tmail_rec_folder_put_in(w, key, &put, &version, err) : st;
    }
    return st;
}

// A body with all of its parts and words, however many: a message goes whole.
STATUS static enum status be_body_gone(struct house_node *node, struct lang_writing *w, struct allocator *a, str key,
                                       struct be_keys *k, struct error *err) {
    struct be_keys all = {.a = a, .most = SIZE_MAX, .most_bytes = SIZE_MAX};
    enum status st = be_body_part_remove(node, w, key, &all, err);
    st = st == status_ok ? be_words_remove(node, w, key, &all, err) : st;
    st = st == status_ok ? be_body_remove(node, w, key, &all, err) : st;
    k->bytes += all.bytes;
    return st;
}

enum status tmail_rec_remove_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                const struct tmail_rec_remove_ask *in, struct tmail_rec_remove_answer *out,
                                struct error *err) {
    struct be_keys k = be_keys_page(a);
    enum status st = status_ok;
    for (; st == status_ok && out->done < in->uids.len && out->done < k.most && k.bytes < k.most_bytes; out->done++) {
        str key = be_key(a, in->account, &in->folder, &in->uids.items[out->done]);
        struct tmail_rec_message r;
        uint64_t version = 0;
        st = tmail_rec_message_get_on(node, a, key, &r, &version, err);
        if (st == status_ok && version != 0) {
            st = tmail_rec_message_remove_in(w, key, version, err);
        }
        st = st == status_ok ? be_body_gone(node, w, a, key, &k, err) : st;
    }
    return st;
}

// ---- changes made to mail

struct be_changes {
    struct allocator *a;
    struct tmail_rec_change *items; // oldest first
    uint64_t *versions;
    size_t len;
};

static bool be_change(void *ctx, str key, uint64_t version, const struct tmail_rec_change *r) {
    (void)key;
    struct be_changes *c = ctx;
    BE_ROOM(c->a, c->items, c->len);
    BE_ROOM(c->a, c->versions, c->len);
    const struct tmail_rec_change *kept = lang_copy(c->a, &tmail_rec_change_desc, r);
    c->items[c->len] = *kept;
    c->versions[c->len++] = version;
    return true;
}

STATUS static enum status be_changes(struct house_node *node, struct allocator *a, struct be_changes *out,
                                     struct error *err) {
    *out = (struct be_changes){.a = a};
    return tmail_rec_change_list_on(node, a, STR(""), be_change, out, err);
}

static str be_change_key(struct allocator *a, int64_t id) {
    struct buf key = be_text(a);
    tmail_key_change(&key, id);
    return buf_str(&key);
}

enum status tmail_rec_changes_on(struct house_node *node, struct allocator *a, const struct tmail_rec_changes_ask *in,
                                 struct tmail_rec_changes_answer *out, struct error *err) {
    struct be_changes all;
    if (be_changes(node, a, &all, err) != status_ok) {
        return status_failed;
    }
    for (size_t i = all.len; i > 0 && out->changes.len < in->most; i--) {
        const struct tmail_rec_change *c = &all.items[i - 1];
        if (c->at < in->since || (in->id != 0 && c->id != in->id)) {
            continue;
        }
        *(struct tmail_rec_change *)lang_list_push(a, &tmail_rec_change_desc, &out->changes) = *c;
    }
    return status_ok;
}

enum status tmail_rec_add_change_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                    const struct tmail_rec_add_change_ask *in,
                                    struct tmail_rec_add_change_answer *out, struct error *err) {
    if (in->change == nullptr) {
        error_set(err, "a change is given to be kept");
        return status_failed;
    }
    struct be_changes all;
    struct tmail_rec_counter counter;
    uint64_t version = 0;
    if (be_changes(node, a, &all, err) != status_ok ||
        tmail_rec_counter_get_on(node, a, STR("change"), &counter, &version, err) != status_ok) {
        return status_failed;
    }
    // Never an id given before, the counter's or one still kept.
    int64_t last = (int64_t)counter.last;
    if (all.len > 0 && all.items[all.len - 1].id > last) {
        last = all.items[all.len - 1].id;
    }
    out->id = last + 1;
    counter.last = (uint64_t)out->id;
    enum status st = tmail_rec_counter_put_in(w, STR("change"), &counter, &version, err);
    struct tmail_rec_change kept = *in->change;
    kept.id = out->id;
    version = 0;
    st = st == status_ok ? tmail_rec_change_put_in(w, be_change_key(a, kept.id), &kept, &version, err) : st;
    for (size_t i = 0; st == status_ok && i < all.len; i++) {
        const struct tmail_rec_change *c = &all.items[i];
        if (c->at < in->now - TMAIL_KEEP_CHANGES_FOR || c->id <= out->id - TMAIL_MAX_CHANGES) {
            st = tmail_rec_change_remove_in(w, be_change_key(a, c->id), all.versions[i], err);
        }
    }
    return st;
}

static bool be_has_uid(const struct lang_u32s *uids, uint32_t uid) {
    for (size_t i = 0; i < uids->len; i++) {
        if (uids->items[i] == uid) {
            return true;
        }
    }
    return false;
}

// The edit made of c; whether it changed anything, and *gone when c is to go.
static bool be_change_edit(const struct tmail_rec_edit_changes_ask *in, struct tmail_rec_change *c, bool *gone) {
    if (in->edit == tmail_rec_changes_edit_undone) {
        bool now = c->id == in->id && !c->undone;
        c->undone = c->undone || now;
        return now;
    }
    if (in->edit == tmail_rec_changes_edit_old) {
        *gone = c->at < in->since;
        return *gone;
    }
    bool edited = false;
    for (size_t k = 0; k < c->messages.len; k++) {
        struct tmail_rec_changed *m = &c->messages.items[k];
        if (!str_eq(m->account, in->account)) {
            continue;
        }
        if (in->edit == tmail_rec_changes_edit_erased) {
            bool here = str_eq(m->folder, in->folder) && be_has_uid(&in->uids, m->uid);
            bool there = str_eq(m->moved_to, in->folder) && be_has_uid(&in->uids, m->new_uid);
            if ((here || there) && m->message_id.len > 0) {
                m->message_id = STR("");
                edited = true;
            }
        } else if (in->edit == tmail_rec_changes_edit_moved && str_eq(m->folder, in->folder) &&
                   m->uidvalidity == in->uidvalidity && be_has_uid(&in->uids, m->uid) &&
                   str_eq(m->moved_to, in->to) && m->moved_floor == 0) {
            m->moved_uidvalidity = in->to_uidvalidity;
            m->moved_floor = in->floor;
            edited = true;
        }
    }
    return edited;
}

enum status tmail_rec_edit_changes_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                      const struct tmail_rec_edit_changes_ask *in,
                                      struct tmail_rec_edit_changes_answer *out, struct error *err) {
    (void)out;
    struct be_changes all;
    enum status st = be_changes(node, a, &all, err);
    for (size_t i = 0; st == status_ok && i < all.len; i++) {
        bool gone = false;
        if (!be_change_edit(in, &all.items[i], &gone)) {
            continue;
        }
        str key = be_change_key(a, all.items[i].id);
        st = gone ? tmail_rec_change_remove_in(w, key, all.versions[i], err)
                  : tmail_rec_change_put_in(w, key, &all.items[i], &all.versions[i], err);
    }
    return st;
}

// What the changes say of an account's messages gone, and with it those that then say nothing.
STATUS static enum status be_changes_forget(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                            str account, struct error *err) {
    struct be_changes all;
    enum status st = be_changes(node, a, &all, err);
    for (size_t i = 0; st == status_ok && i < all.len; i++) {
        struct tmail_rec_change *c = &all.items[i];
        size_t kept = 0;
        for (size_t k = 0; k < c->messages.len; k++) {
            if (!str_eq(c->messages.items[k].account, account)) {
                c->messages.items[kept++] = c->messages.items[k];
            }
        }
        if (kept == c->messages.len && kept > 0) {
            continue;
        }
        c->messages.len = kept;
        str key = be_change_key(a, c->id);
        st = kept == 0 ? tmail_rec_change_remove_in(w, key, all.versions[i], err)
                       : tmail_rec_change_put_in(w, key, c, &all.versions[i], err);
    }
    return st;
}

enum status tmail_rec_forget_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                const struct tmail_rec_forget_ask *in, struct tmail_rec_forget_answer *out,
                                struct error *err) {
    struct be_keys k = be_keys_page(a);
    str archive = STR(TMAIL_ARCHIVE_FOLDER);
    k.keep = in->in_folder ? STR("") : be_key(a, in->account, &archive, nullptr);
    str prefix = be_key(a, in->account, in->in_folder ? &in->folder : nullptr, nullptr);
    enum status st = be_mail_remove(node, w, prefix, &k, err);
    if (st == status_ok && !k.full && in->in_folder) {
        // Its UIDs mean other messages now.
        const struct tmail_rec_set_folder_ask fresh = {.account = in->account, .folder = in->folder};
        return be_folder_set(node, w, a, &fresh, err);
    }
    if (st == status_ok && !k.full) {
        struct buf local = be_text(a);
        tmail_key_local(&local, in->account, nullptr);
        st = be_folder_remove(node, w, prefix, &k, err);
        st = st == status_ok ? be_pending_delete_remove(node, w, prefix, &k, err) : st;
        st = st == status_ok ? be_counter_remove(node, w, buf_str(&local), &k, err) : st;
    }
    out->more = k.full;
    return st == status_ok && !k.full ? be_changes_forget(node, w, a, in->account, err) : st;
}

// ---- messages

struct be_find {
    const struct tmail_rec_find_ask *in;
    struct allocator *a;
    struct tmail_rec_find_answer *out;
    size_t bytes;
    uint32_t seen;
};

static bool be_tagged(str tags, str tag) {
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

static bool be_wanted(const struct tmail_rec_find_ask *in, const struct tmail_rec_message *r) {
    // A hash two folders share: theirs alone. The account's own lists leave its archive out.
    if (!str_eq(r->account, in->account) || (in->in_folder && !str_eq(r->folder, in->folder)) ||
        (!in->in_folder && str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER)))) {
        return false;
    }
    if ((in->has_until && r->date > in->until) || (in->unread_only && r->seen) || (in->starred_only && !r->flagged)) {
        return false;
    }
    for (size_t i = 0; i < in->tags.len; i++) {
        if (!be_tagged(r->tags, in->tags.items[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < in->words.len; i++) {
        str w = in->words.items[i];
        if (!tmail_holds_like(r->subject, w) && !tmail_holds_like(r->from_name, w) &&
            !tmail_holds_like(r->from_addr, w) && !tmail_holds_like(r->to_list, w) &&
            !tmail_holds_like(r->cc_list, w) && !tmail_holds_like(r->preview, w)) {
            return false;
        }
    }
    return true;
}

static size_t be_message_bytes(const struct tmail_rec_message *r) {
    return 300 + r->refs.len + r->to_list.len + r->cc_list.len + r->subject.len + r->preview.len;
}

static bool be_found(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct be_find *f = ctx;
    if (be_wanted(f->in, r)) {
        const struct tmail_rec_message *kept = lang_copy(f->a, &tmail_rec_message_desc, r);
        *(struct tmail_rec_message *)lang_list_push(f->a, &tmail_rec_message_desc, &f->out->messages) = *kept;
        f->bytes += be_message_bytes(r);
    }
    if (++f->seen < BE_SCAN && f->out->messages.len < f->in->most && f->bytes < BE_GIVES) {
        return true;
    }
    f->out->next = lang_str_copy(f->a, f->in->in_folder ? r->place : r->account_order);
    return false;
}

enum status tmail_rec_find_on(struct house_node *node, struct allocator *a, const struct tmail_rec_find_ask *in,
                              struct tmail_rec_find_answer *out, struct error *err) {
    if (in->most == 0) {
        return status_ok;
    }
    struct buf low = be_text(a), high = be_text(a);
    tmail_order_ends(in->account, in->in_folder ? &in->folder : nullptr, &low, &high);
    str lo = buf_str(&low), hi = in->after.len > 0 ? in->after : buf_str(&high);
    const struct tmail_rec_records_range range = {.descending = true, .high_exclusive = in->after.len > 0};
    struct be_find f = {.in = in, .a = a, .out = out};
    return in->in_folder ? tmail_rec_message_list_by_place_on(node, alloc_heap(), &lo, &hi, &range, be_found, &f, err)
                         : tmail_rec_message_list_by_account_on(node, alloc_heap(), &lo, &hi, &range, be_found, &f, err);
}

struct be_with_id {
    const struct tmail_rec_header_ask *in;
    struct allocator *a;
    struct tmail_rec_message *newest;
};

static bool be_with_id(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct be_with_id *w = ctx;
    if (str_eq(r->account, w->in->account) && str_eq(r->folder, w->in->folder) &&
        (w->newest == nullptr || r->uid > w->newest->uid)) {
        w->newest = lang_copy(w->a, &tmail_rec_message_desc, r);
    }
    return true;
}

enum status tmail_rec_header_on(struct house_node *node, struct allocator *a, const struct tmail_rec_header_ask *in,
                                struct tmail_rec_header_answer *out, struct error *err) {
    if (in->message_id.len > 0) {
        struct be_with_id w = {.in = in, .a = a};
        enum status st = tmail_rec_message_list_by_message_id_on(node, alloc_heap(), &in->message_id, &in->message_id,
                                                                 nullptr, be_with_id, &w, err);
        out->message = w.newest;
        out->found = w.newest != nullptr;
        return st;
    }
    struct tmail_rec_message *m = ALLOC_ZEROED(a, struct tmail_rec_message, 1);
    uint64_t version = 0;
    enum status st =
        tmail_rec_message_get_on(node, a, be_key(a, in->account, &in->folder, &in->uid), m, &version, err);
    out->found = version != 0;
    out->message = out->found ? m : nullptr;
    return st;
}

struct be_uids {
    struct allocator *a;
    struct tmail_rec_uids_answer *out;
    uint32_t high;
};

static bool be_uid(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct be_uids *u = ctx;
    if (r->uid > u->high) {
        return false;
    }
    if (u->out->uids.len == BE_UIDS) {
        u->out->more = true;
        return false;
    }
    BE_ROOM(u->a, u->out->uids.items, u->out->uids.len);
    u->out->uids.items[u->out->uids.len++] = r->uid;
    return true;
}

enum status tmail_rec_uids_on(struct house_node *node, struct allocator *a, const struct tmail_rec_uids_ask *in,
                              struct tmail_rec_uids_answer *out, struct error *err) {
    if (in->low > in->high) {
        return status_ok;
    }
    // From the first key past low's less one: low's own, or the folder's first.
    uint32_t before = in->low - 1;
    const struct tmail_rec_records_keys keys = {
        .prefix = be_key(a, in->account, &in->folder, nullptr),
        .after = in->low > 0 ? be_key(a, in->account, &in->folder, &before) : STR("")};
    struct be_uids u = {.a = a, .out = out, .high = in->high};
    return tmail_rec_message_list_keys_on(node, alloc_heap(), &keys, be_uid, &u, err);
}

struct be_tag {
    const struct tmail_rec_tags_ask *in;
    struct allocator *a;
    str tags; // the first ones past the last, on a message of one of the accounts
    bool found;
    uint32_t seen;
};

static bool be_tag(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct be_tag *t = ctx;
    bool ours = ++t->seen == BE_SCAN; // so many of another account's: offered too
    for (size_t i = 0; i < t->in->accounts.len && !ours; i++) {
        ours = str_eq(r->account, t->in->accounts.items[i]);
    }
    if (ours) {
        t->tags = lang_str_copy(t->a, r->tags);
        t->found = true;
    }
    return !ours;
}

enum status tmail_rec_tags_on(struct house_node *node, struct allocator *a, const struct tmail_rec_tags_ask *in,
                              struct tmail_rec_tags_answer *out, struct error *err) {
    str last = in->after;
    while (out->tags.len < BE_TAGS) {
        struct be_tag t = {.in = in, .a = a};
        const struct tmail_rec_records_range past = {.low_exclusive = true};
        if (tmail_rec_message_list_by_tags_on(node, alloc_heap(), &last, nullptr, &past, be_tag, &t, err) !=
            status_ok) {
            return status_failed;
        }
        if (!t.found) {
            return status_ok;
        }
        lang_strs_push(a, &out->tags, t.tags);
        last = t.tags;
    }
    out->next = last;
    return status_ok;
}

enum status tmail_rec_put_headers_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_put_headers_ask *in,
                                     struct tmail_rec_put_headers_answer *out, struct error *err) {
    (void)out;
    for (size_t i = 0; i < in->messages.len; i++) {
        const struct tmail_rec_message *m = &in->messages.items[i];
        str key = be_key(a, in->account, &in->folder, &m->uid);
        struct tmail_rec_message put;
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, key, &put, &version, err) != status_ok) {
            return status_failed;
        }
        if (version == 0) {
            if (in->flags_alone) {
                continue;
            }
            struct buf place = be_text(a), order = be_text(a);
            tmail_orders(in->account, in->folder, m->date, m->uid, &place, &order);
            put = *m;
            put.account = in->account;
            put.folder = in->folder;
            put.place = buf_str(&place);
            put.account_order = buf_str(&order);
        } else {
            // Kept already: its flags and tags alone change.
            if (put.seen == m->seen && put.flagged == m->flagged && put.answered == m->answered &&
                put.draft == m->draft && str_eq(put.tags, m->tags)) {
                continue;
            }
            put.seen = m->seen;
            put.flagged = m->flagged;
            put.answered = m->answered;
            put.draft = m->draft;
            put.tags = m->tags;
        }
        if (tmail_rec_message_put_in(w, key, &put, &version, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

enum status tmail_rec_set_preview_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_set_preview_ask *in,
                                     struct tmail_rec_set_preview_answer *out, struct error *err) {
    (void)out;
    str key = be_key(a, in->account, &in->folder, &in->uid);
    struct tmail_rec_message r;
    uint64_t version = 0;
    if (tmail_rec_message_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    if (version == 0 || str_eq(r.preview, in->preview)) {
        return status_ok;
    }
    r.preview = in->preview;
    return tmail_rec_message_put_in(w, key, &r, &version, err);
}

// ---- bodies

static str be_part_key(struct allocator *a, str body, uint32_t part) {
    struct buf key = be_text(a);
    tmail_key_part(&key, body, part);
    return buf_str(&key);
}

static str be_words_at(struct allocator *a, str body, uint32_t piece) {
    struct buf key = be_text(a);
    tmail_key_words(&key, body, piece);
    return buf_str(&key);
}

enum status tmail_rec_body_read_on(struct house_node *node, struct allocator *a,
                                   const struct tmail_rec_body_read_ask *in, struct tmail_rec_body_read_answer *out,
                                   struct error *err) {
    struct tmail_rec_body body = {.parts = 1};
    uint64_t version = 0;
    if (!in->alone && tmail_rec_body_get_on(node, a, in->key, &body, &version, err) != status_ok) {
        return status_failed;
    }
    if (!in->alone && version == 0) {
        return status_ok;
    }
    out->parts = body.parts;
    out->size = body.size;
    out->hash = body.hash;
    out->raw = body.raw;
    out->found = true;
    if (body.parts > 0) {
        struct tmail_rec_body_part part;
        if (tmail_rec_body_part_get_on(node, a, be_part_key(a, in->key, in->part), &part, &version, err) != status_ok) {
            return status_failed;
        }
        out->raw = part.raw;
        out->found = version != 0;
    }
    return status_ok;
}

enum status tmail_rec_put_part_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                  const struct tmail_rec_put_part_ask *in, struct tmail_rec_put_part_answer *out,
                                  struct error *err) {
    (void)out;
    str key = be_part_key(a, in->key, in->part);
    struct tmail_rec_body_part part;
    uint64_t version = 0;
    if (tmail_rec_body_part_get_on(node, a, key, &part, &version, err) != status_ok) {
        return status_failed;
    }
    part.raw = in->raw;
    return tmail_rec_body_part_put_in(w, key, &part, &version, err);
}

STATUS static enum status be_no_body(struct error *err) {
    error_set(err, "a body is given to be put");
    return status_failed;
}

enum status tmail_rec_put_body_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                  const struct tmail_rec_put_body_ask *in, struct tmail_rec_put_body_answer *out,
                                  struct error *err) {
    (void)out;
    if (in->body == nullptr) {
        return be_no_body(err);
    }
    struct tmail_rec_body old;
    uint64_t version = 0;
    if (tmail_rec_body_get_on(node, a, in->key, &old, &version, err) != status_ok ||
        tmail_rec_body_put_in(w, in->key, in->body, &version, err) != status_ok) {
        return status_failed;
    }
    // Parts past these, a bigger message's before, go.
    for (uint32_t n = in->body->parts; n < old.parts; n++) {
        str key = be_part_key(a, in->key, n);
        struct tmail_rec_body_part part;
        if (tmail_rec_body_part_get_on(node, a, key, &part, &version, err) != status_ok ||
            (version != 0 && tmail_rec_body_part_remove_in(w, key, version, err) != status_ok)) {
            return status_failed;
        }
    }
    return status_ok;
}

// What an archived message's parse adds to its headers, as a message synced has it: To and Cc apart, which the
// session's row held as one list, what it answers, its attachments and its preview.
STATUS static enum status be_archived_header(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                             const struct tmail_rec_archived *in, struct error *err) {
    struct tmail_rec_message m;
    uint64_t version = 0;
    if (tmail_rec_message_get_on(node, a, in->key, &m, &version, err) != status_ok) {
        return status_failed;
    }
    if (version == 0) {
        return status_ok;
    }
    m.in_reply_to = in->in_reply_to;
    m.refs = in->refs;
    m.to_list = in->to_list;
    m.cc_list = in->cc_list;
    m.attachments = in->attachments;
    m.preview = in->preview;
    return tmail_rec_message_put_in(w, in->key, &m, &version, err);
}

STATUS static enum status be_archived(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                      const struct tmail_rec_archived *in, bool *put, struct error *err) {
    if (in->body == nullptr) {
        return be_no_body(err);
    }
    struct tmail_rec_body body;
    uint64_t version = 0;
    if (tmail_rec_body_get_on(node, a, in->key, &body, &version, err) != status_ok) {
        return status_failed;
    }
    *put = version == 0;
    if (!*put) {
        return status_ok;
    }
    // The body last: cut into pieces, one that is there has its words.
    for (size_t i = 0; i < in->words.len; i++) {
        str key = be_words_at(a, in->key, (uint32_t)i);
        struct tmail_rec_words words;
        if (tmail_rec_words_get_on(node, a, key, &words, &version, err) != status_ok) {
            return status_failed;
        }
        words = (struct tmail_rec_words){.text = in->words.items[i], .piece = (uint32_t)i};
        if (tmail_rec_words_put_in(w, key, &words, &version, err) != status_ok) {
            return status_failed;
        }
    }
    if (in->parsed && be_archived_header(node, w, a, in, err) != status_ok) {
        return status_failed;
    }
    version = 0;
    return tmail_rec_body_put_in(w, in->key, in->body, &version, err);
}

enum status tmail_rec_put_archived_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                      const struct tmail_rec_put_archived_ask *in,
                                      struct tmail_rec_put_archived_answer *out, struct error *err) {
    for (size_t i = 0; i < in->messages.len; i++) {
        bool put = false;
        if (be_archived(node, w, a, &in->messages.items[i], &put, err) != status_ok) {
            return status_failed;
        }
        out->put += put ? 1 : 0;
    }
    return status_ok;
}

// ---- folders kept here

static bool be_last_uid(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    *(uint64_t *)ctx = r->uid;
    return false;
}

enum status tmail_rec_next_uid_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                  const struct tmail_rec_next_uid_ask *in, struct tmail_rec_next_uid_answer *out,
                                  struct error *err) {
    // Past every UID the folder has given, not only those it has now: a freed UID given to the next message would make
    // what held it (a change to undo, an agent's id, a question asked) act on that one.
    struct buf key = be_text(a);
    tmail_key_local(&key, in->account, &in->folder);
    struct tmail_rec_counter counter;
    uint64_t version = 0, last = 0;
    const struct tmail_rec_records_keys keys = {
        .prefix = be_key(a, in->account, &in->folder, nullptr), .descending = true, .limit = 1};
    if (tmail_rec_counter_get_on(node, a, buf_str(&key), &counter, &version, err) != status_ok ||
        tmail_rec_message_list_keys_on(node, a, &keys, be_last_uid, &last, err) != status_ok) {
        return status_failed;
    }
    counter.last = counter.last > last ? counter.last : last;
    if (counter.last >= UINT32_MAX) {
        error_set(err, "the folder has given every UID");
        return status_failed;
    }
    out->uid = (uint32_t)++counter.last;
    return tmail_rec_counter_put_in(w, buf_str(&key), &counter, &version, err);
}

// ---- deletes for good on their way

enum status tmail_rec_set_deletes_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_set_deletes_ask *in,
                                     struct tmail_rec_set_deletes_answer *out, struct error *err) {
    (void)out;
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < in->uids.len; i++) {
        str key = be_key(a, in->account, &in->folder, &in->uids.items[i]);
        struct tmail_rec_pending_delete r;
        uint64_t version = 0;
        st = tmail_rec_pending_delete_get_on(node, a, key, &r, &version, err);
        if (st != status_ok || (in->done && version == 0)) {
            continue;
        }
        r = (struct tmail_rec_pending_delete){.account = in->account,
                                              .folder = in->folder,
                                              .uidvalidity = in->uidvalidity,
                                              .uid = in->uids.items[i]};
        st = in->done ? tmail_rec_pending_delete_remove_in(w, key, version, err)
                      : tmail_rec_pending_delete_put_in(w, key, &r, &version, err);
    }
    return st;
}

struct be_deletes {
    struct allocator *a;
    str prefix;
    struct tmail_rec_deletes_answer *out;
};

static bool be_delete(void *ctx, str key, uint64_t version, const struct tmail_rec_pending_delete *r) {
    (void)version;
    struct be_deletes *d = ctx;
    if (!str_starts_with(key, d->prefix)) {
        return false;
    }
    const struct tmail_rec_pending_delete *kept = lang_copy(d->a, &tmail_rec_pending_delete_desc, r);
    *(struct tmail_rec_pending_delete *)lang_list_push(d->a, &tmail_rec_pending_delete_desc, &d->out->deletes) = *kept;
    return true;
}

static int be_delete_order(const void *a, const void *b) {
    const struct tmail_rec_pending_delete *x = a, *y = b;
    int c = str_compare(x->folder, y->folder);
    if (c != 0) {
        return c;
    }
    if (x->uidvalidity != y->uidvalidity) {
        return x->uidvalidity < y->uidvalidity ? -1 : 1;
    }
    return x->uid < y->uid ? -1 : x->uid > y->uid ? 1 : 0;
}

enum status tmail_rec_deletes_on(struct house_node *node, struct allocator *a, const struct tmail_rec_deletes_ask *in,
                                 struct tmail_rec_deletes_answer *out, struct error *err) {
    struct be_deletes d = {.a = a, .prefix = be_key(a, in->account, nullptr, nullptr), .out = out};
    enum status st = tmail_rec_pending_delete_list_on(node, a, d.prefix, be_delete, &d, err);
    if (st == status_ok && out->deletes.len > 1) {
        qsort(out->deletes.items, out->deletes.len, sizeof out->deletes.items[0], be_delete_order);
    }
    return st;
}

// ---- addresses

enum status tmail_rec_remember_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                  const struct tmail_rec_remember_ask *in, struct tmail_rec_remember_answer *out,
                                  struct error *err) {
    (void)out;
    for (size_t i = 0; i < in->addresses.len; i++) {
        const struct tmail_rec_address *x = &in->addresses.items[i];
        struct tmail_rec_address r;
        uint64_t version = 0;
        if (tmail_rec_address_get_on(node, a, x->addr, &r, &version, err) != status_ok) {
            return status_failed;
        }
        r.addr = x->addr;
        // A name seen never replaces one known, nor does a name sent to an address already written to.
        if (version == 0 || (x->name.len > 0 && (r.name.len == 0 || (in->used && r.used == 0)))) {
            r.name = x->name;
        }
        r.used += in->used ? 1 : 0;
        r.last = version == 0 || r.last < in->now ? in->now : r.last;
        if (tmail_rec_address_put_in(w, x->addr, &r, &version, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

struct be_completing {
    struct allocator *a;
    str begins;
    str word; // " " and it: a word of the name that begins with it
    size_t most;
    struct tmail_rec_complete_answer *out; // the most written to first, then the last
};

static bool be_completes(void *ctx, str key, uint64_t version, const struct tmail_rec_address *r) {
    (void)key;
    (void)version;
    struct be_completing *c = ctx;
    if (!tmail_begins_like(r->addr, c->begins) && !tmail_begins_like(r->name, c->begins) &&
        !tmail_holds_like(r->name, c->word)) {
        return true;
    }
    size_t at = c->out->addresses.len;
    while (at > 0) {
        const struct tmail_rec_address *x = &c->out->addresses.items[at - 1];
        if (r->used < x->used || (r->used == x->used && r->last <= x->last)) {
            break;
        }
        at--;
    }
    if (at == c->most) {
        return true;
    }
    if (c->out->addresses.len < c->most) {
        (void)lang_list_push(c->a, &tmail_rec_address_desc, &c->out->addresses);
    }
    struct tmail_rec_address *items = c->out->addresses.items;
    memmove(&items[at + 1], &items[at], (c->out->addresses.len - 1 - at) * sizeof items[0]);
    const struct tmail_rec_address *kept = lang_copy(c->a, &tmail_rec_address_desc, r);
    items[at] = *kept;
    return true;
}

enum status tmail_rec_complete_on(struct house_node *node, struct allocator *a, const struct tmail_rec_complete_ask *in,
                                  struct tmail_rec_complete_answer *out, struct error *err) {
    if (in->most == 0 || in->begins.len == 0) {
        return status_ok;
    }
    struct buf word = be_text(a);
    buf_put_byte(&word, ' ');
    buf_put(&word, in->begins);
    // All of them, which are short: any may be the one.
    struct be_completing c = {.a = a, .begins = in->begins, .word = buf_str(&word), .most = in->most, .out = out};
    return tmail_rec_address_list_on(node, alloc_heap(), STR(""), be_completes, &c, err);
}

// ---- the archive

struct be_archive {
    struct allocator *a;
    struct lang_strs keys; // the messages', best first, each once
};

static bool be_archive_has(const struct lang_strs *keys, str key) {
    for (size_t i = 0; i < keys->len; i++) {
        if (str_eq(keys->items[i], key)) {
            return true;
        }
    }
    return false;
}

// The message a piece of words is of, taken: its key is the piece's less "w" and five digits.
static void be_archive_take(struct be_archive *f, str words_key) {
    str key = str_slice(words_key, 0, words_key.len > 6 ? words_key.len - 6 : 0);
    if (!be_archive_has(&f->keys, key)) {
        lang_strs_push(f->a, &f->keys, lang_str_copy(f->a, key));
    }
}

static bool be_archive_found(void *ctx, str key, uint64_t version, const struct tmail_rec_words *r, double score) {
    (void)version;
    (void)r;
    (void)score;
    be_archive_take(ctx, key);
    return true;
}

static bool be_archive_later(void *ctx, str key, uint64_t version, const struct tmail_rec_words *r) {
    (void)version;
    (void)r;
    be_archive_take(ctx, key);
    return true;
}

// Whether the pieces of key's words have every word of words between them.
STATUS static enum status be_archive_across(struct house_node *node, struct allocator *a, str key, str words, bool *all,
                                            struct error *err) {
    uint64_t has = 0, every = 0, version = 1;
    for (uint32_t n = 0; version != 0; n++) {
        struct tmail_rec_words piece;
        if (tmail_rec_words_get_on(node, alloc_heap(), be_words_at(a, key, n), &piece, &version, err) != status_ok) {
            return status_failed;
        }
        size_t at = 0, i = 0;
        for (str word; version != 0 && i < 64 && tmail_next_word(words, &at, &word); i++) {
            word = str_slice(word, 0, word.len < 60 ? word.len : 60); // a long one is kept cut
            every |= 1ULL << i;
            has |= tmail_holds_like(piece.text, word) ? 1ULL << i : 0;
        }
        tmail_rec_words_clear(alloc_heap(), &piece);
    }
    *all = every != 0 && has == every;
    return status_ok;
}

enum status tmail_rec_search_archive_on(struct house_node *node, struct allocator *a,
                                        const struct tmail_rec_search_archive_ask *in,
                                        struct tmail_rec_search_archive_answer *out, struct error *err) {
    struct be_archive f = {.a = a}, later = {.a = a};
    const uint32_t second = 1;
    if (in->most == 0) {
        return status_ok;
    }
    if (tmail_rec_words_search_words_on(node, alloc_heap(), in->words, true, 0, in->most, be_archive_found, &f, nullptr,
                                        err) != status_ok ||
        tmail_rec_words_list_by_piece_on(node, alloc_heap(), &second, nullptr, nullptr, be_archive_later, &later,
                                         err) != status_ok) {
        return status_failed;
    }
    // Those whose words are in more than one piece, together having every word: the search found a piece that has all.
    for (size_t i = 0; i < later.keys.len; i++) {
        bool all = false;
        if (be_archive_has(&f.keys, later.keys.items[i])) {
            continue;
        }
        if (be_archive_across(node, a, later.keys.items[i], in->words, &all, err) != status_ok) {
            return status_failed;
        }
        if (all) {
            lang_strs_push(a, &f.keys, later.keys.items[i]);
        }
    }
    size_t bytes = 0;
    for (size_t i = 0; i < f.keys.len && out->messages.len < in->most && bytes < BE_GIVES; i++) {
        struct tmail_rec_message m;
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, f.keys.items[i], &m, &version, err) != status_ok) {
            return status_failed;
        }
        if (version != 0) {
            *(struct tmail_rec_message *)lang_list_push(a, &tmail_rec_message_desc, &out->messages) = m;
            bytes += be_message_bytes(&m);
        }
    }
    return status_ok;
}

// ---- records from outside

struct be_bringing {
    struct house_node *node;
    struct lang_writing *w;
    struct allocator *a;
};

struct be_brought {
    const char *type;
    enum status (*there)(const struct be_bringing *b, str key, bool *there, struct error *err);
    enum status (*put)(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put, struct error *err);
};
STATUS static enum status be_there_folder(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_message(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_body(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_body_part(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_pending_delete(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_address(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_change(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_there_counter(const struct be_bringing *b, str key, bool *there, struct error *err);
STATUS static enum status be_put_folder(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_message(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_body(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_body_part(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_pending_delete(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_address(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
STATUS static enum status be_put_change(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                    struct error *err);
#define BE_THERE(type)                                                                                             \
    static enum status be_there_##type(const struct be_bringing *b, str key, bool *there,                          \
                                              struct error *err) {                                                 \
        struct tmail_rec_##type r;                                                                                 \
        uint64_t version = 0;                                                                                      \
        if (tmail_rec_##type##_get_on(b->node, alloc_heap(), key, &r, &version, err) != status_ok) {               \
            return status_failed;                                                                                  \
        }                                                                                                          \
        tmail_rec_##type##_clear(alloc_heap(), &r);                                                                \
        *there = version != 0;                                                                                     \
        return status_ok;                                                                                          \
    }
#define BE_BROUGHT(type)                                                                                           \
    BE_THERE(type)                                                                                                 \
    static enum status be_put_##type(const struct be_bringing *b, const struct tmail_rec_keyed *k,                 \
                                            bool *put, struct error *err) {                                        \
        struct tmail_rec_##type r = {};                                                                            \
        uint64_t version = 0;                                                                                      \
        bool there = false;                                                                                        \
        if (be_there_##type(b, k->key, &there, err) != status_ok ||                                                \
            (!there && lang_decode(b->a, &tmail_rec_##type##_desc, k->bytes, &r, err) != status_ok)) {             \
            return status_failed;                                                                                  \
        }                                                                                                          \
        *put = !there;                                                                                             \
        return there ? status_ok : tmail_rec_##type##_put_in(b->w, k->key, &r, &version, err);                     \
    }
BE_BROUGHT(folder)
BE_BROUGHT(message)
BE_BROUGHT(body)
BE_BROUGHT(body_part)
BE_BROUGHT(pending_delete)
BE_BROUGHT(address)
BE_BROUGHT(change)

BE_THERE(counter)

// A counter there is raised to the higher: what either gave is never given again.
STATUS static enum status be_put_counter(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                         struct error *err) {
    struct tmail_rec_counter r, now;
    uint64_t version = 0;
    if (lang_decode(b->a, &tmail_rec_counter_desc, k->bytes, &r, err) != status_ok ||
        tmail_rec_counter_get_on(b->node, b->a, k->key, &now, &version, err) != status_ok) {
        return status_failed;
    }
    *put = version == 0 || r.last > now.last;
    return *put ? tmail_rec_counter_put_in(b->w, k->key, &r, &version, err) : status_ok;
}

static const struct be_brought *be_brought_type(str type, struct error *err) {
    static const struct be_brought types[] = {
        {"tuimail.folder", be_there_folder, be_put_folder},
        {"tuimail.message", be_there_message, be_put_message},
        {"tuimail.body", be_there_body, be_put_body},
        {"tuimail.body-part", be_there_body_part, be_put_body_part},
        {"tuimail.pending-delete", be_there_pending_delete, be_put_pending_delete},
        {"tuimail.counter", be_there_counter, be_put_counter},
        {"tuimail.address", be_there_address, be_put_address},
        {"tuimail.change", be_there_change, be_put_change},
    };
    for (size_t t = 0; t < sizeof types / sizeof types[0]; t++) {
        if (str_eq(type, str_from(types[t].type))) {
            return &types[t];
        }
    }
    error_set(err, "tuimail takes in no records of the type %.*s", BE_S(type));
    return nullptr;
}

enum status tmail_rec_missing_on(struct house_node *node, struct allocator *a, const struct tmail_rec_missing_ask *in,
                                 struct tmail_rec_missing_answer *out, struct error *err) {
    const struct be_brought *t = be_brought_type(in->type, err);
    const struct be_bringing b = {.node = node, .a = a};
    for (size_t i = 0; t != nullptr && i < in->keys.len; i++) {
        bool there = false;
        if (t->there(&b, in->keys.items[i], &there, err) != status_ok) {
            return status_failed;
        }
        if (!there) {
            BE_ROOM(a, out->at.items, out->at.len);
            out->at.items[out->at.len++] = (uint32_t)i;
        }
    }
    return t != nullptr ? status_ok : status_failed;
}

enum status tmail_rec_bring_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                               const struct tmail_rec_bring_ask *in, struct tmail_rec_bring_answer *out,
                               struct error *err) {
    const struct be_brought *t = be_brought_type(in->type, err);
    const struct be_bringing b = {.node = node, .w = w, .a = a};
    for (size_t i = 0; t != nullptr && i < in->records.len; i++) {
        bool put = false;
        if (t->put(&b, &in->records.items[i], &put, err) != status_ok) {
            return status_failed;
        }
        out->put += put ? 1 : 0;
    }
    return t != nullptr ? status_ok : status_failed;
}

