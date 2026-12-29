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
    BE_ASKED = 500,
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
        r.looked = 0; // a window's count: the next look's stands
    } else {
        if (r.uidvalidity != in->uidvalidity) {
            r.looked = 0; // other messages
            r.whole_at = 0;
        }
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

enum status tmail_rec_set_looked_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                    const struct tmail_rec_set_looked_ask *in, struct tmail_rec_set_looked_answer *out,
                                    struct error *err) {
    (void)out;
    str key = be_key(a, in->account, &in->folder, nullptr);
    struct tmail_rec_folder r;
    uint64_t version = 0;
    if (tmail_rec_folder_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    if (version == 0 || r.uidvalidity != in->uidvalidity) {
        return status_ok;
    }
    r.unread = in->unread;
    r.total = in->total;
    r.looked = in->looked;
    r.looked_exists = in->looked_exists;
    r.looked_next = in->looked_next;
    r.whole_at = in->whole_at;
    return tmail_rec_folder_put_in(w, key, &r, &version, err);
}

// Whether what is asked is shown before it is made.
static bool be_shown_before(str kind) {
    static const char *const kinds[] = {"seen", "flagged", "answered", "tag", "move", "delete"};
    bool is = false;
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        is = is || str_eq(kind, str_from(kinds[i]));
    }
    return is;
}

// The job looks at folder again, whatever the server says of it, on whichever PC it is by then: at its newest, or at all
// of it.
STATUS static enum status be_look_again(struct house_node *node, struct lang_writing *w, struct allocator *a, str account,
                                        str folder, bool whole, struct error *err) {
    str key = be_key(a, account, &folder, nullptr);
    struct tmail_rec_folder f;
    uint64_t version = 0;
    if (tmail_rec_folder_get_on(node, a, key, &f, &version, err) != status_ok) {
        return status_failed;
    }
    if (version == 0 || (f.looked == 0 && (!whole || f.whole_at == 0))) {
        return status_ok;
    }
    f.looked = 0;
    f.whole_at = whole ? 0 : f.whole_at;
    return tmail_rec_folder_put_in(w, key, &f, &version, err);
}

// What was shown of r isn't so, as it failed: its folder is compared whole.
STATUS static enum status be_not_so(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                    const struct tmail_rec_asked *r, struct error *err) {
    return be_shown_before(r->kind) ? be_look_again(node, w, a, r->account, r->folder, true, err) : status_ok;
}

// r is made at the server, which may not have done all it said yes to: what it changed is looked at again.
STATUS static enum status be_made(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                  const struct tmail_rec_asked *r, struct error *err) {
    if (!be_shown_before(r->kind)) {
        return status_ok;
    }
    const enum status st = be_look_again(node, w, a, r->account, r->folder, false, err);
    return st != status_ok || r->to.len == 0 ? st : be_look_again(node, w, a, r->account, r->to, false, err);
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
STATUS static enum status be_asked_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
                                      struct error *err);
STATUS static enum status be_account_remove(struct house_node *node, struct lang_writing *w, str prefix, struct be_keys *k,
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
BE_REMOVE(asked, 300)
BE_REMOVE(account, 100)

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
        put.looked = r.looked;
        put.looked_exists = r.looked_exists;
        put.looked_next = r.looked_next;
        put.whole_at = r.whole_at;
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

// An archived message gone from where it was on the server.
STATUS static enum status be_place_gone(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                        const struct tmail_rec_message *m, int64_t at, struct error *err) {
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    str key = be_key(a, m->account, &folder, &m->kept_as);
    struct tmail_rec_message r;
    uint64_t version = 0;
    bool gone = false;
    if (tmail_rec_message_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    for (size_t i = 0; version != 0 && i < r.archived.len; i++) {
        struct tmail_rec_archived_place *p = &r.archived.items[i];
        if (p->gone_at == 0 && p->uid == m->uid && str_eq(p->folder, m->folder)) {
            p->gone_at = at;
            gone = true;
        }
    }
    return gone ? tmail_rec_message_put_in(w, key, &r, &version, err) : status_ok;
}

enum status tmail_rec_remove_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                const struct tmail_rec_remove_ask *in, struct tmail_rec_remove_answer *out,
                                struct error *err) {
    struct be_keys k = be_keys_page(a);
    enum status st = status_ok;
    bool went = false;
    for (; st == status_ok && out->done < in->uids.len && out->done < k.most && k.bytes < k.most_bytes; out->done++) {
        str key = be_key(a, in->account, &in->folder, &in->uids.items[out->done]);
        struct tmail_rec_message r;
        uint64_t version = 0;
        st = tmail_rec_message_get_on(node, a, key, &r, &version, err);
        if (st == status_ok && version != 0) {
            went = true;
            st = tmail_rec_message_remove_in(w, key, version, err);
            st = st == status_ok && in->at != 0 && r.kept_as != 0 ? be_place_gone(node, w, a, &r, in->at, err) : st;
        }
        st = st == status_ok ? be_body_gone(node, w, a, key, &k, err) : st;
    }
    // What the server said of the folder was said of these too. The look that takes them off says so of the rest at its end.
    return st == status_ok && went ? be_look_again(node, w, a, in->account, in->folder, true, err) : st;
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

enum status tmail_rec_draft_on(struct house_node *node, struct allocator *a, const struct tmail_rec_draft_ask *in,
                               struct tmail_rec_draft_answer *out, struct error *err) {
    (void)node, (void)a, (void)in, (void)out;
    error_set(err, "a letter being written is kept at the cluster's tuimail alone");
    return status_failed;
}

enum status tmail_rec_search_text_on(struct house_node *node, struct allocator *a, const struct tmail_rec_search_text_ask *in,
                                     struct tmail_rec_search_text_answer *out, struct error *err) {
    (void)node, (void)a, (void)in, (void)out;
    error_set(err, "a folder's whole texts are searched at the cluster's tuimail alone");
    return status_failed;
}

enum status tmail_rec_put_draft_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                   const struct tmail_rec_put_draft_ask *in, struct tmail_rec_put_draft_answer *out,
                                   struct error *err) {
    (void)node, (void)w, (void)a, (void)in, (void)out;
    error_set(err, "a letter being written is kept at the cluster's tuimail alone");
    return status_failed;
}

enum status tmail_rec_send_on(struct house_node *node, struct lang_writing *w, struct allocator *a, const struct tmail_rec_send_ask *in,
                              struct tmail_rec_ask_answer *out, struct error *err) {
    (void)node, (void)w, (void)a, (void)in, (void)out;
    error_set(err, "a letter with its text is given to the cluster's tuimail alone");
    return status_failed;
}

enum status tmail_rec_end_draft_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                   const struct tmail_rec_end_draft_ask *in, struct tmail_rec_end_draft_answer *out,
                                   struct error *err) {
    (void)node, (void)w, (void)a, (void)in, (void)out;
    error_set(err, "a letter being written is kept at the cluster's tuimail alone");
    return status_failed;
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
        st = st == status_ok ? be_asked_remove(node, w, prefix, &k, err) : st;
        st = st == status_ok ? be_account_remove(node, w, prefix, &k, err) : st;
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

// These alone. A full answer ends early: next says so, and its last message where.
STATUS static enum status be_find_uids(struct house_node *node, struct allocator *a, const struct tmail_rec_find_ask *in,
                                       struct tmail_rec_find_answer *out, struct error *err) {
    size_t bytes = 0;
    for (size_t i = 0; i < in->uids.len; i++) {
        struct tmail_rec_message m = {};
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, be_key(a, in->account, &in->folder, &in->uids.items[i]), &m, &version,
                                     err) != status_ok) {
            return status_failed;
        }
        if (version == 0) {
            continue;
        }
        *(struct tmail_rec_message *)lang_list_push(a, &tmail_rec_message_desc, &out->messages) = m;
        bytes += be_message_bytes(&m);
        if (bytes >= BE_GIVES && i + 1 < in->uids.len) {
            out->next = STR("more");
            break;
        }
    }
    return status_ok;
}

enum status tmail_rec_find_on(struct house_node *node, struct allocator *a, const struct tmail_rec_find_ask *in,
                              struct tmail_rec_find_answer *out, struct error *err) {
    if (in->uids.len > 0) {
        return be_find_uids(node, a, in, out, err);
    }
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

// The headers put, but those of the UIDs in but.
STATUS static enum status be_headers(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_put_headers_ask *in, const struct lang_u32s *but,
                                     struct error *err) {
    for (size_t i = 0; i < in->messages.len; i++) {
        const struct tmail_rec_message *m = &in->messages.items[i];
        if (be_has_uid(but, m->uid)) {
            continue;
        }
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

enum status tmail_rec_put_headers_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_put_headers_ask *in,
                                     struct tmail_rec_put_headers_answer *out, struct error *err) {
    (void)out;
    return be_headers(node, w, a, in, &(const struct lang_u32s){}, err);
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
    // what held it (a change to undo, an agent's id, a question asked) act on that one. The archive's numbers are every
    // account's (a message in two has one), from TMAIL_ARCHIVE_FIRST on: those below are its session's.
    bool archive = str_eq(in->folder, STR(TMAIL_ARCHIVE_FOLDER));
    struct buf key = be_text(a);
    tmail_key_local(&key, archive ? STR("") : in->account, &in->folder);
    struct tmail_rec_counter counter;
    uint64_t version = 0, last = 0;
    const struct tmail_rec_records_keys keys = {
        .prefix = be_key(a, in->account, &in->folder, nullptr), .descending = true, .limit = 1};
    if (tmail_rec_counter_get_on(node, a, buf_str(&key), &counter, &version, err) != status_ok ||
        tmail_rec_message_list_keys_on(node, a, &keys, be_last_uid, &last, err) != status_ok) {
        return status_failed;
    }
    last = archive && last < TMAIL_ARCHIVE_FIRST ? TMAIL_ARCHIVE_FIRST - 1 : last;
    counter.last = counter.last > last ? counter.last : last;
    if (counter.last >= UINT32_MAX) {
        error_set(err, "the folder has given every UID");
        return status_failed;
    }
    out->uid = (uint32_t)++counter.last;
    return tmail_rec_counter_put_in(w, buf_str(&key), &counter, &version, err);
}

// ---- deletes for good on their way

STATUS static enum status be_delete_noted(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                          const struct tmail_rec_set_deletes_ask *in, uint32_t uid,
                                          struct error *err) {
    str key = be_key(a, in->account, &in->folder, &uid);
    struct tmail_rec_pending_delete r;
    uint64_t version = 0;
    if (tmail_rec_pending_delete_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    r = (struct tmail_rec_pending_delete){
        .account = in->account, .folder = in->folder, .uidvalidity = in->uidvalidity, .uid = uid};
    return tmail_rec_pending_delete_put_in(w, key, &r, &version, err);
}

struct be_off_why {
    struct allocator *a;
    str why;
};

static bool be_off_one(void *ctx, str key, uint64_t version, const struct tmail_rec_account *r) {
    (void)key;
    (void)version;
    struct be_off_why *w = ctx;
    if (str_eq(r->state, STR(TMAIL_ACCOUNT_OFF))) {
        w->why = lang_str_copy(w->a, r->why);
    }
    return w->why.len == 0;
}

// Why nothing may be asked of account's servers: the version of ix that runs fetches no mail. Empty: something may. One the
// job never met is off when another is.
STATUS static enum status be_off(struct house_node *node, struct allocator *a, str account, str *why, struct error *err) {
    struct tmail_rec_account r;
    uint64_t version = 0;
    if (tmail_rec_account_get_on(node, a, be_key(a, account, nullptr, nullptr), &r, &version, err) != status_ok) {
        return status_failed;
    }
    struct be_off_why off = {.a = a};
    if (version != 0) {
        (void)be_off_one(&off, STR(""), version, &r);
    } else if (tmail_rec_account_list_on(node, a, STR(""), be_off_one, &off, err) != status_ok) {
        return status_failed;
    }
    *why = off.why;
    return status_ok;
}

enum status tmail_rec_set_deletes_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_set_deletes_ask *in,
                                     struct tmail_rec_set_deletes_answer *out, struct error *err) {
    str off = STR("");
    enum status st = in->done ? status_ok : be_off(node, a, in->account, &off, err);
    if (off.len > 0) {
        error_set(err, "%.*s", BE_S(off));
        return status_failed;
    }
    for (size_t i = 0; st == status_ok && i < in->uids.len; i++) {
        str key = be_key(a, in->account, &in->folder, &in->uids.items[i]);
        struct tmail_rec_message listed;
        struct tmail_rec_pending_delete r;
        uint64_t version = 0;
        if (in->done) {
            st = tmail_rec_pending_delete_get_on(node, a, key, &r, &version, err);
            st = st == status_ok && version != 0 ? tmail_rec_pending_delete_remove_in(w, key, version, err) : st;
            continue;
        }
        // Off the list and to be deleted in one change: what is to go for good is never still to be seen, and asked
        // too late, of a message moved since, it does nothing.
        st = tmail_rec_message_get_on(node, a, key, &listed, &version, err);
        if (st == status_ok && version != 0) {
            st = tmail_rec_message_remove_in(w, key, version, err);
            st = st == status_ok ? be_delete_noted(node, w, a, in, in->uids.items[i], err) : st;
        } else if (st == status_ok) {
            // Asked again, its first answer lost: noted already.
            st = tmail_rec_pending_delete_get_on(node, a, key, &r, &version, err);
            version = st == status_ok && version != 0 && r.uidvalidity == in->uidvalidity ? version : 0;
        }
        if (st == status_ok && version != 0) {
            BE_ROOM(a, out->uids.items, out->uids.len);
            out->uids.items[out->uids.len++] = in->uids.items[i];
        }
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
    int c = str_compare(x->account, y->account);
    c = c != 0 ? c : str_compare(x->folder, y->folder);
    if (c != 0) {
        return c;
    }
    if (x->uidvalidity != y->uidvalidity) {
        return x->uidvalidity < y->uidvalidity ? -1 : 1;
    }
    return x->uid < y->uid ? -1 : x->uid > y->uid ? 1 : 0;
}

// An account's, or, with none named, every one's.
STATUS static enum status be_deletes_of(struct house_node *node, struct allocator *a, str account,
                                        struct tmail_rec_deletes_answer *out, struct error *err) {
    struct be_deletes d = {
        .a = a, .prefix = account.len > 0 ? be_key(a, account, nullptr, nullptr) : STR(""), .out = out};
    enum status st = tmail_rec_pending_delete_list_on(node, a, d.prefix, be_delete, &d, err);
    if (st == status_ok && out->deletes.len > 1) {
        qsort(out->deletes.items, out->deletes.len, sizeof out->deletes.items[0], be_delete_order);
    }
    return st;
}

enum status tmail_rec_deletes_on(struct house_node *node, struct allocator *a, const struct tmail_rec_deletes_ask *in,
                                 struct tmail_rec_deletes_answer *out, struct error *err) {
    return in->account.len > 0 ? be_deletes_of(node, a, in->account, out, err) : status_ok;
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

// Whether text has word, or its other name as a word of its own, which the words index takes for the same
// (lang_word_other).
static bool be_has_word(str text, str word) {
    if (tmail_holds_like(text, word)) {
        return true;
    }
    char folded[LANG_WORD_MAX];
    size_t at = 0, len = 0;
    const str other = lang_word_next(word, &at, folded, &len) ? lang_word_other((str){folded, len}) : (str){0};
    at = 0;
    for (str w; other.len > 0 && tmail_next_word(text, &at, &w);) {
        if (w.len == other.len && tmail_begins_like(w, other)) {
            return true;
        }
    }
    return false;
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
            has |= be_has_word(piece.text, word) ? 1ULL << i : 0;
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

// ---- what the mail servers are still to be asked (src/fetch.h)

#define BE_WAITING STR("waiting")
#define BE_FAILED STR("failed")
#define BE_FOUND STR("found")

struct be_askeds {
    struct allocator *a;
    str prefix;
    bool to_make;
    struct tmail_rec_asks_answer *out;
    size_t bytes;
};

static bool be_asked(void *ctx, str key, uint64_t version, const struct tmail_rec_asked *r) {
    (void)version;
    struct be_askeds *l = ctx;
    if (!str_starts_with(key, l->prefix)) {
        return false;
    }
    if (l->to_make && (str_eq(r->state, BE_FAILED) || str_eq(r->state, BE_FOUND))) {
        return true;
    }
    if (l->out->asked.len == BE_ASKED || l->bytes >= BE_GIVES) {
        l->out->more = true;
        return false;
    }
    const struct tmail_rec_asked *kept = lang_copy(l->a, &tmail_rec_asked_desc, r);
    *(struct tmail_rec_asked *)lang_list_push(l->a, &tmail_rec_asked_desc, &l->out->asked) = *kept;
    l->bytes += 300 + r->link.len + (r->uids.len * 10) + (r->moved.len * 80) + (r->recipients.len * 40);
    return true;
}

STATUS static enum status be_asked_of(struct house_node *node, struct allocator *a, str account, bool to_make,
                                      struct tmail_rec_asks_answer *out, struct error *err) {
    struct be_askeds l = {.a = a,
                          .prefix = account.len > 0 ? be_key(a, account, nullptr, nullptr) : STR(""),
                          .to_make = to_make,
                          .out = out};
    return tmail_rec_asked_list_on(node, a, l.prefix, be_asked, &l, err);
}

enum status tmail_rec_asks_on(struct house_node *node, struct allocator *a, const struct tmail_rec_asks_ask *in,
                               struct tmail_rec_asks_answer *out, struct error *err) {
    struct tmail_rec_deletes_answer deletes = {};
    if (be_asked_of(node, a, in->account, in->to_make, out, err) != status_ok ||
        be_deletes_of(node, a, in->account, &deletes, err) != status_ok) {
        return status_failed;
    }
    out->deletes = deletes.deletes;
    return status_ok;
}

struct be_accounts {
    struct allocator *a;
    struct tmail_rec_accounts_answer *out;
};

static bool be_account(void *ctx, str key, uint64_t version, const struct tmail_rec_account *r) {
    (void)key;
    (void)version;
    struct be_accounts *l = ctx;
    const struct tmail_rec_account *kept = lang_copy(l->a, &tmail_rec_account_desc, r);
    *(struct tmail_rec_account *)lang_list_push(l->a, &tmail_rec_account_desc, &l->out->accounts) = *kept;
    return true;
}

enum status tmail_rec_accounts_on(struct house_node *node, struct allocator *a,
                                  const struct tmail_rec_accounts_ask *in, struct tmail_rec_accounts_answer *out,
                                  struct error *err) {
    (void)in;
    struct be_accounts l = {.a = a, .out = out};
    return tmail_rec_account_list_on(node, a, STR(""), be_account, &l, err);
}

enum status tmail_rec_set_account_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_set_account_ask *in,
                                     struct tmail_rec_set_account_answer *out, struct error *err) {
    (void)out;
    if (in->account == nullptr || in->account->account.len == 0) {
        error_set(err, "an account is given to be set");
        return status_failed;
    }
    str key = be_key(a, in->account->account, nullptr, nullptr);
    struct tmail_rec_account r;
    uint64_t version = 0;
    if (tmail_rec_account_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    if (version != 0 && str_eq(r.state, in->account->state) && str_eq(r.why, in->account->why) &&
        str_eq(r.pc, in->account->pc)) {
        return status_ok; // as it was, since then
    }
    return tmail_rec_account_put_in(w, key, in->account, &version, err);
}

// tags with tag among them, or without: in order, each once, a space between.
static str be_tags_with(struct allocator *a, str tags, str tag, bool on) {
    struct buf out = be_text(a);
    bool put = !on;
    for (size_t at = 0; at <= tags.len;) {
        size_t end = at;
        while (end < tags.len && tags.ptr[end] != ' ') {
            end++;
        }
        str one = str_slice(tags, at, end - at);
        at = end + 1;
        if (one.len == 0 || str_eq(one, tag)) {
            continue;
        }
        if (!put && str_compare(tag, one) < 0) {
            buf_format(&out, "%s%.*s", out.len > 0 ? " " : "", BE_S(tag));
            put = true;
        }
        buf_format(&out, "%s%.*s", out.len > 0 ? " " : "", BE_S(one));
    }
    if (!put) {
        buf_format(&out, "%s%.*s", out.len > 0 ? " " : "", BE_S(tag));
    }
    return buf_str(&out);
}

// What r changes of the messages it names, shown on them now; nothing for one that changes no flag.
STATUS static enum status be_asked_shown(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                         const struct tmail_rec_asked *r, struct error *err) {
    bool seen = str_eq(r->kind, STR("seen")), flagged = str_eq(r->kind, STR("flagged"));
    bool answered = str_eq(r->kind, STR("answered")), tag = str_eq(r->kind, STR("tag"));
    bool moves = str_eq(r->kind, STR("move"));
    if (!seen && !flagged && !answered && !tag && !moves) {
        return status_ok;
    }
    for (size_t i = 0; i < r->uids.len; i++) {
        str key = be_key(a, r->account, &r->folder, &r->uids.items[i]);
        struct tmail_rec_message m;
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, key, &m, &version, err) != status_ok) {
            return status_failed;
        }
        if (version == 0) {
            continue;
        }
        if (moves) {
            // Off its folder's list as it is asked, never after, and gone from there for the archive too: refused, it comes
            // back to both as the folder is compared whole.
            if ((m.kept_as != 0 && be_place_gone(node, w, a, &m, r->at, err) != status_ok) ||
                tmail_rec_message_remove_in(w, key, version, err) != status_ok) {
                return status_failed;
            }
            continue;
        }
        m.seen = seen ? r->on : m.seen;
        m.flagged = flagged ? r->on : m.flagged;
        m.answered = answered ? r->on : m.answered;
        m.tags = tag ? be_tags_with(a, m.tags, r->tag, r->on) : m.tags;
        if (tmail_rec_message_put_in(w, key, &m, &version, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

// A list is asked once to unsubscribe him at a link: *id is the one that asks it already, 0 for none. While one that
// failed is still listed it isn't asked again: it may have been told.
STATUS static enum status be_unsubscribing(struct house_node *node, struct allocator *a, const struct tmail_rec_asked *in,
                                           uint32_t *id, struct error *err) {
    struct tmail_rec_asks_answer all = {};
    if (in->link.len == 0) {
        error_set(err, "the list's link is given");
        return status_failed;
    }
    if (be_asked_of(node, a, in->account, false, &all, err) != status_ok) {
        return status_failed;
    }
    for (size_t i = 0; i < all.asked.len; i++) {
        const struct tmail_rec_asked *r = &all.asked.items[i];
        if (!str_eq(r->kind, in->kind) || !str_eq(r->link, in->link)) {
            continue;
        }
        if (str_eq(r->state, BE_FAILED)) {
            error_set(err, "it was asked before, and may have been done: E lists it, and it can be taken off there first");
            return status_failed;
        }
        *id = r->id;
    }
    return status_ok;
}

// Whether what was asked for before may be asked for again, by in. *refused: why not, and then nothing is changed, so the
// next one is judged as this one was. From the last one back, as each took the place of those before it: one there is
// nothing of but its text never came, and one there is nothing of at all is done.
STATUS static enum status be_asked_before(struct house_node *node, struct allocator *a,
                                          const struct tmail_rec_ask_ask *in, str *refused, struct error *err) {
    str folder = STR(TMAIL_ASKED_FOLDER);
    bool sends = str_eq(in->asked->kind, STR("send"));
    for (size_t i = in->before.len; i > 0; i--) {
        const struct tmail_rec_asked_before *before = &in->before.items[i - 1];
        str key = be_key(a, before->account, &folder, &before->id);
        struct tmail_rec_asked r;
        struct tmail_rec_body text;
        uint64_t version = 0, has_text = 0;
        if (tmail_rec_asked_get_on(node, a, key, &r, &version, err) != status_ok ||
            tmail_rec_body_get_on(node, a, key, &text, &has_text, err) != status_ok) {
            return status_failed;
        }
        bool waits = version != 0 && str_eq(r.state, BE_WAITING), failed = version != 0 && str_eq(r.state, BE_FAILED);
        if (version != 0 && str_eq(r.kind, STR("append")) && !r.draft) {
            *refused = STR("it went the first time you asked, and isn't sent twice"); // its copy is what is there
        } else if (failed && r.begun != 0) {
            *refused = STR("it may have gone the first time you asked. Look in Sent: if it isn't there, E lists it, to "
                           "send it from there");
        } else if (version != 0 && !waits && !failed) {
            *refused = STR("the first time you asked is on its way: E lists it");
        } else if (version == 0 && has_text == 0) {
            if (sends && before->draft) {
                return status_ok; // the draft was saved: that isn't sent
            }
            *refused = STR("it was done the first time you asked, and isn't done twice");
        }
        if (refused->len > 0 || version != 0) {
            return status_ok;
        }
    }
    return status_ok;
}

// What was asked for before goes, its text with it, as in is put in its place: one that comes yet does nothing, its text
// gone.
STATUS static enum status be_asked_displaced(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                             const struct tmail_rec_ask_ask *in, struct error *err) {
    str folder = STR(TMAIL_ASKED_FOLDER);
    for (size_t i = 0; i < in->before.len; i++) {
        str key = be_key(a, in->before.items[i].account, &folder, &in->before.items[i].id);
        struct tmail_rec_asked r;
        uint64_t version = 0;
        struct be_keys k = be_keys_page(a);
        if (tmail_rec_asked_get_on(node, a, key, &r, &version, err) != status_ok ||
            (version != 0 && tmail_rec_asked_remove_in(w, key, version, err) != status_ok) ||
            be_body_gone(node, w, a, key, &k, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

enum status tmail_rec_ask_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                             const struct tmail_rec_ask_ask *in, struct tmail_rec_ask_answer *out, struct error *err) {
    if (in->asked == nullptr || in->asked->account.len == 0 || in->asked->kind.len == 0) {
        error_set(err, "what is asked, and of which account, is given");
        return status_failed;
    }
    if (in->asked->uids.len > BE_REMOVES) {
        error_set(err, "one ask is of %u messages at most", (unsigned)BE_REMOVES);
        return status_failed;
    }
    struct tmail_rec_asked r = *in->asked;
    str folder = STR(TMAIL_ASKED_FOLDER);
    // One that failed asks nothing: it says so.
    if (!str_eq(r.state, BE_FAILED) && be_off(node, a, r.account, &out->refused, err) != status_ok) {
        return status_failed;
    }
    if (out->refused.len > 0) {
        return status_ok;
    }
    if (str_eq(r.kind, STR("unsubscribe"))) {
        if (be_unsubscribing(node, a, &r, &out->id, err) != status_ok) {
            return status_failed;
        }
        if (out->id != 0) {
            return status_ok;
        }
    }
    if (be_asked_before(node, a, in, &out->refused, err) != status_ok) {
        return status_failed;
    }
    if (out->refused.len > 0) {
        return status_ok;
    }
    if (r.id == 0) {
        struct tmail_rec_next_uid_answer got = {};
        if (tmail_rec_next_uid_on(node, w, a, &(struct tmail_rec_next_uid_ask){.account = r.account, .folder = folder},
                                  &got, err) != status_ok) {
            return status_failed;
        }
        r.id = got.uid;
    }
    r.state = r.state.len > 0 ? r.state : BE_WAITING;
    str key = be_key(a, r.account, &folder, &r.id);
    struct tmail_rec_asked old;
    uint64_t version = 0;
    if (tmail_rec_asked_get_on(node, a, key, &old, &version, err) != status_ok) {
        return status_failed;
    }
    if (version != 0) {
        error_set(err, "something is asked under that id already");
        return status_failed;
    }
    if (be_asked_displaced(node, w, a, in, err) != status_ok) {
        return status_failed;
    }
    out->id = r.id;
    if (tmail_rec_asked_put_in(w, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    return str_eq(r.state, BE_FAILED) ? be_not_so(node, w, a, &r, err) : be_asked_shown(node, w, a, &r, err);
}

// What follows from r made: the message it answers is marked so, and the draft it stands for goes.
STATUS static enum status be_asked_follows(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                           const struct tmail_rec_asked *r, int64_t at, struct error *err) {
    enum status st = status_ok;
    if (str_eq(r->kind, STR("send")) && r->folder.len > 0 && r->uids.len > 0) {
        struct tmail_rec_asked answered = {.account = r->account,
                                           .at = at,
                                           .pc = r->pc,
                                           .who = r->who,
                                           .kind = STR("answered"),
                                           .folder = r->folder,
                                           .uidvalidity = r->uidvalidity,
                                           .uids = r->uids,
                                           .on = true};
        st = tmail_rec_ask_on(node, w, a, &(struct tmail_rec_ask_ask){.asked = &answered},
                              &(struct tmail_rec_ask_answer){}, err);
    }
    if (st == status_ok && r->draft_uid != 0) {
        uint32_t uid = r->draft_uid;
        const struct tmail_rec_set_deletes_ask gone = {.account = r->account,
                                                       .folder = r->draft_folder,
                                                       .uidvalidity = r->draft_uidvalidity};
        const struct tmail_rec_remove_ask here = {
            .account = r->account, .folder = r->draft_folder, .uids = {&uid, 1}, .at = at};
        st = be_delete_noted(node, w, a, &gone, uid, err);
        st = st == status_ok ? tmail_rec_remove_on(node, w, a, &here, &(struct tmail_rec_remove_answer){}, err) : st;
    }
    return st;
}

enum status tmail_rec_set_asked_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                   const struct tmail_rec_set_asked_ask *in, struct tmail_rec_set_asked_answer *out,
                                   struct error *err) {
    str folder = STR(TMAIL_ASKED_FOLDER);
    str key = be_key(a, in->account, &folder, &in->id);
    struct tmail_rec_asked r;
    uint64_t version = 0;
    if (tmail_rec_asked_get_on(node, a, key, &r, &version, err) != status_ok) {
        return status_failed;
    }
    bool failed = version != 0 && str_eq(r.state, BE_FAILED);
    if (in->taken_back) {
        const bool copy = version != 0 && str_eq(r.kind, STR("append")) && !r.draft;
        if (version == 0 || failed || copy || !str_eq(r.state, BE_WAITING)) {
            error_set(err, version == 0 ? "it is done, or was taken off the list, already"
                           : copy       ? "it is sent: what waits is its copy for Sent"
                           : failed     ? "it was taken back, or refused, already"
                                        : "a server is being given it now");
            return status_failed;
        }
        r.state = BE_FAILED;
        r.why = in->why;
        return tmail_rec_asked_put_in(w, key, &r, &version, err) == status_ok ? be_not_so(node, w, a, &r, err)
                                                                              : status_failed;
    }
    // A message is begun once: whoever finds it begun looks for it, and never sends it.
    const bool begins = str_eq(in->state, STR("begun"));
    const bool sending = begins && str_eq(r.kind, STR("send")) && !str_eq(r.state, BE_WAITING);
    if (in->state.len > 0 && (version == 0 || failed || sending)) {
        out->gone = true;
        return status_ok;
    }
    if (version == 0) {
        return status_ok;
    }
    if (in->state.len > 0) {
        r.state = in->state;
        r.why = in->why;
        const int64_t since = r.begun != 0 ? r.begun : in->at;
        r.begun = begins ? in->at : in->unsure ? since : 0;
        if (str_eq(r.state, BE_FOUND)) {
            r.uids = in->uids;
            r.uidvalidity = in->uidvalidity;
        }
        if (str_eq(r.state, BE_FAILED) && be_not_so(node, w, a, &r, err) != status_ok) {
            return status_failed;
        }
        return tmail_rec_asked_put_in(w, key, &r, &version, err);
    }
    if (!in->given_up && (be_asked_follows(node, w, a, &r, in->at, err) != status_ok ||
                          be_made(node, w, a, &r, err) != status_ok)) {
        return status_failed;
    }
    if (!in->given_up && !in->copied && str_eq(r.kind, STR("send")) && r.to.len > 0) {
        // Sent: its copy is still to be put there.
        const struct tmail_rec_asked copy = {.account = r.account,
                                             .id = r.id,
                                             .at = r.at,
                                             .pc = r.pc,
                                             .who = r.who,
                                             .kind = STR("append"),
                                             .folder = r.to,
                                             .message_id = r.message_id,
                                             .state = BE_WAITING};
        return tmail_rec_asked_put_in(w, key, &copy, &version, err);
    }
    struct be_keys k = be_keys_page(a);
    return tmail_rec_asked_remove_in(w, key, version, err) == status_ok ? be_body_gone(node, w, a, key, &k, err)
                                                                        : status_failed;
}

// ---- what a check found

struct be_checking {
    const struct tmail_rec_checked_ask *in;
    struct allocator *a;
    struct tmail_rec_checked_answer *out;
    size_t bytes;
    uint32_t seen;
};

static bool be_checked(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)key;
    (void)version;
    struct be_checking *c = ctx;
    bool archiving = c->in->to_archive_below != 0;
    if (!archiving) {
        *(struct tmail_rec_checked_flags *)lang_list_push(c->a, &tmail_rec_checked_flags_desc, &c->out->flags) =
            (struct tmail_rec_checked_flags){.uid = r->uid,
                                             .seen = r->seen,
                                             .flagged = r->flagged,
                                             .answered = r->answered,
                                             .draft = r->draft,
                                             .tags = lang_str_copy(c->a, r->tags)};
    } else if (r->kept_as == 0 && (r->passed == 0 || (r->passed == TMAIL_PASSED_BULK && c->in->bulk_too))) {
        const struct tmail_rec_message *kept = lang_copy(c->a, &tmail_rec_message_desc, r);
        *(struct tmail_rec_message *)lang_list_push(c->a, &tmail_rec_message_desc, &c->out->messages) = *kept;
        c->bytes += be_message_bytes(r);
    }
    if (++c->seen < BE_SCAN && c->bytes < BE_GIVES && (!archiving || c->out->messages.len < c->in->most)) {
        return true;
    }
    c->out->next = archiving ? r->uid : r->uid + 1; // 0 past the last there can be
    return false;
}

enum status tmail_rec_checked_on(struct house_node *node, struct allocator *a, const struct tmail_rec_checked_ask *in,
                                 struct tmail_rec_checked_answer *out, struct error *err) {
    bool archiving = in->to_archive_below != 0;
    uint32_t past = archiving ? in->to_archive_below : in->low - 1;
    const struct tmail_rec_records_keys keys = {
        .prefix = be_key(a, in->account, &in->folder, nullptr),
        .after = archiving || in->low > 0 ? be_key(a, in->account, &in->folder, &past) : STR(""),
        .descending = archiving};
    struct be_checking c = {.in = in, .a = a, .out = out};
    return tmail_rec_message_list_keys_on(node, alloc_heap(), &keys, be_checked, &c, err);
}

// The UIDs of folder that something still asked names, or a delete for good: what was fetched of them is of before it.
STATUS static enum status be_named(struct house_node *node, struct allocator *a, str account, str folder,
                                   struct lang_u32s *out, struct error *err) {
    struct tmail_rec_asks_answer asked = {};
    struct tmail_rec_deletes_answer deletes = {};
    if (be_asked_of(node, a, account, true, &asked, err) != status_ok ||
        be_deletes_of(node, a, account, &deletes, err) != status_ok) {
        return status_failed;
    }
    for (size_t i = 0; i < asked.asked.len; i++) {
        const struct tmail_rec_asked *r = &asked.asked.items[i];
        const bool names = be_shown_before(r->kind) && str_eq(r->folder, folder);
        for (size_t u = 0; names && u < r->uids.len; u++) {
            BE_ROOM(a, out->items, out->len);
            out->items[out->len++] = r->uids.items[u];
        }
    }
    for (size_t i = 0; i < deletes.deletes.len; i++) {
        if (str_eq(deletes.deletes.items[i].folder, folder)) {
            BE_ROOM(a, out->items, out->len);
            out->items[out->len++] = deletes.deletes.items[i].uid;
        }
    }
    return status_ok;
}

enum status tmail_rec_put_fetched_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                     const struct tmail_rec_put_fetched_ask *in,
                                     struct tmail_rec_put_fetched_answer *out, struct error *err) {
    (void)out;
    struct lang_u32s named = {};
    const struct tmail_rec_put_headers_ask put = {
        .account = in->account, .folder = in->folder, .messages = in->messages, .flags_alone = in->flags_alone};
    if (be_named(node, a, in->account, in->folder, &named, err) != status_ok ||
        be_headers(node, w, a, &put, &named, err) != status_ok) {
        return status_failed;
    }
    return !in->reaches ? status_ok
                        : be_folder_set(node, w, a,
                                        &(struct tmail_rec_set_folder_ask){.account = in->account,
                                                                           .folder = in->folder,
                                                                           .uidvalidity = in->uidvalidity,
                                                                           .low = in->low,
                                                                           .high = in->high},
                                        err);
}

// ---- the archive added to

struct be_likeness {
    struct allocator *a;
    str account;
    uint32_t size;
    struct tmail_rec_archive *out;
    str *keys; // those of another size, and their numbers
    uint32_t *numbers;
    size_t len;
};

static bool be_alike(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct be_likeness *l = ctx;
    if (!str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER)) || !str_eq(r->account, l->account)) {
        return true;
    }
    if (r->size == l->size) {
        *l->out = (struct tmail_rec_archive){.here = true, .number = r->uid};
        return false;
    }
    BE_ROOM(l->a, l->keys, l->len);
    BE_ROOM(l->a, l->numbers, l->len);
    l->keys[l->len] = lang_str_copy(l->a, key);
    l->numbers[l->len++] = r->uid;
    return true;
}

// Whether the account's archive has a message of this Message-ID and size, and its number there. The job's records have
// the size their server told, and some only estimate it; the old session's have their bytes' length: so a body's counts
// as well.
STATUS static enum status be_archive_like(struct house_node *node, struct allocator *a, str account, str message_id,
                                          uint32_t size, struct tmail_rec_archive *out, struct error *err) {
    struct be_likeness l = {.a = a, .account = account, .size = size, .out = out};
    enum status st = message_id.len == 0 ? status_ok
                                         : tmail_rec_message_list_by_message_id_on(node, alloc_heap(), &message_id,
                                                                                   &message_id, nullptr, be_alike, &l, err);
    for (size_t i = 0; st == status_ok && !out->here && i < l.len; i++) {
        struct tmail_rec_body body = {};
        uint64_t version = 0;
        st = tmail_rec_body_get_on(node, alloc_heap(), l.keys[i], &body, &version, err);
        if (st == status_ok && version != 0 && body.size == size) {
            *out = (struct tmail_rec_archive){.here = true, .number = l.numbers[i]};
        }
        tmail_rec_body_clear(alloc_heap(), &body);
    }
    return st;
}

// The archive's letters without a Message-ID, of one second or from a number on.
struct be_unnamed {
    struct allocator *a;
    str account;
    int64_t since, till; // kept from since on and before till; both 0 for any
    uint32_t left;       // the rows still read
    str *keys;
    struct tmail_rec_message *records; // their account, folder, number and date
    size_t len;
};

static bool be_unnamed_one(void *ctx, str key, uint64_t version, const struct tmail_rec_message *r) {
    (void)version;
    struct be_unnamed *u = ctx;
    if (r->message_id.len == 0 && str_eq(r->folder, STR(TMAIL_ARCHIVE_FOLDER)) && str_eq(r->account, u->account) &&
        (u->till == 0 || (r->kept_at >= u->since && r->kept_at < u->till))) {
        BE_ROOM(u->a, u->keys, u->len);
        BE_ROOM(u->a, u->records, u->len);
        u->keys[u->len] = lang_str_copy(u->a, key);
        u->records[u->len++] = (struct tmail_rec_message){.uid = r->uid, .date = r->date};
    }
    return --u->left > 0;
}

// Whether the letter kept at key has the very bytes of body, whose parts, if it is in any, lie at mine.
STATUS static enum status be_same_bytes(struct house_node *node, struct allocator *a, str key, str mine,
                                        const struct tmail_rec_body *body, bool *same, struct error *err) {
    struct tmail_rec_body r = {};
    uint64_t version = 0;
    enum status st = tmail_rec_body_get_on(node, alloc_heap(), key, &r, &version, err);
    *same = st == status_ok && version != 0 && r.size == body->size && r.parts == body->parts && r.hash == body->hash &&
            str_eq(r.raw, body->raw);
    tmail_rec_body_clear(alloc_heap(), &r);
    for (uint32_t i = 0; st == status_ok && *same && i < body->parts; i++) {
        struct tmail_rec_body_part x = {}, y = {};
        uint64_t one = 0, other = 0;
        st = tmail_rec_body_part_get_on(node, alloc_heap(), be_part_key(a, key, i), &x, &one, err);
        st = st == status_ok ? tmail_rec_body_part_get_on(node, alloc_heap(), be_part_key(a, mine, i), &y, &other, err) : st;
        *same = one != 0 && other != 0 && str_eq(x.raw, y.raw);
        tmail_rec_body_part_clear(alloc_heap(), &x);
        tmail_rec_body_part_clear(alloc_heap(), &y);
    }
    return st;
}

// Whether the account's archive has a letter without a Message-ID of that date and body's bytes, whose parts lie at mine:
// the first of them, and its number.
STATUS static enum status be_archive_same(struct house_node *node, struct allocator *a, str account, int64_t date,
                                          str mine, const struct tmail_rec_body *body, struct tmail_rec_archive *out,
                                          struct error *err) {
    struct buf first = be_text(a), last = be_text(a), order = be_text(a);
    tmail_orders(account, STR(TMAIL_ARCHIVE_FOLDER), date, 0, &first, &order);
    tmail_orders(account, STR(TMAIL_ARCHIVE_FOLDER), date, UINT32_MAX, &last, &order);
    str from = buf_str(&first), to = buf_str(&last);
    struct be_unnamed u = {.a = a, .account = account, .left = BE_SCAN};
    enum status st = tmail_rec_message_list_by_place_on(node, alloc_heap(), &from, &to, nullptr, be_unnamed_one, &u, err);
    for (size_t i = 0; st == status_ok && !out->here && i < u.len; i++) {
        bool same = false;
        st = be_same_bytes(node, a, u.keys[i], mine, body, &same, err);
        *out = same ? (struct tmail_rec_archive){.here = true, .number = u.records[i].uid} : *out;
    }
    return st;
}

enum status tmail_rec_in_archive_on(struct house_node *node, struct allocator *a,
                                    const struct tmail_rec_in_archive_ask *in, struct tmail_rec_in_archive_answer *out,
                                    struct error *err) {
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < in->messages.len; i++) {
        const struct tmail_rec_likeness *one = &in->messages.items[i];
        st = be_archive_like(node, a, in->account, one->message_id, one->size,
                             lang_list_push(a, &tmail_rec_archive_desc, &out->found), err);
    }
    return st;
}

// Where it was seen, among the places in r; those of the folder from before it was made again are gone. False when r says
// it is there already.
static bool be_placed(struct allocator *a, struct tmail_rec_message *r, const struct tmail_rec_archived_place *seen) {
    for (size_t i = 0; i < r->archived.len; i++) {
        struct tmail_rec_archived_place *p = &r->archived.items[i];
        if (!str_eq(p->folder, seen->folder)) {
            continue;
        }
        if (p->uidvalidity == seen->uidvalidity && p->uid == seen->uid) {
            const bool back = p->gone_at != 0;
            p->gone_at = 0;
            return back;
        }
        p->gone_at = p->uidvalidity != seen->uidvalidity && p->gone_at == 0 ? seen->seen_at : p->gone_at;
    }
    *(struct tmail_rec_archived_place *)lang_list_push(a, &tmail_rec_archived_place_desc, &r->archived) = *seen;
    return true;
}

// The archive's record kept, at key and read as version, put with where it was seen, unless it has that; and its number
// with its headers there, if they are here still.
STATUS static enum status be_place(struct house_node *node, struct lang_writing *w, struct allocator *a, str key,
                                   struct tmail_rec_message *kept, uint64_t version,
                                   const struct tmail_rec_archived_place *seen, struct error *err) {
    str live_key = be_key(a, kept->account, &seen->folder, &seen->uid);
    struct tmail_rec_message live;
    uint64_t was = 0;
    if (tmail_rec_message_get_on(node, a, live_key, &live, &was, err) != status_ok ||
        (be_placed(a, kept, seen) && tmail_rec_message_put_in(w, key, kept, &version, err) != status_ok)) {
        return status_failed;
    }
    if (was == 0) {
        return status_ok;
    }
    live.kept_as = kept->uid;
    live.passed = 0;
    live.preview = live.preview.len > 0 ? live.preview : kept->preview;
    return tmail_rec_message_put_in(w, live_key, &live, &was, err);
}

// The archive's record of m, which has none, with its body and words.
STATUS static enum status be_archive_new(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                         const struct tmail_rec_keep_archived_ask *in, str key,
                                         struct tmail_rec_message *kept, struct error *err) {
    const struct tmail_rec_message *m = in->message;
    struct buf place = be_text(a), order = be_text(a);
    tmail_orders(in->account, STR(TMAIL_ARCHIVE_FOLDER), m->date, in->number, &place, &order);
    *kept = (struct tmail_rec_message){.account = in->account,
                                       .folder = STR(TMAIL_ARCHIVE_FOLDER),
                                       .uid = in->number,
                                       .message_id = m->message_id,
                                       .in_reply_to = m->in_reply_to,
                                       .refs = m->refs,
                                       .date = m->date,
                                       .from_name = m->from_name,
                                       .from_addr = m->from_addr,
                                       .to_list = m->to_list,
                                       .cc_list = m->cc_list,
                                       .subject = m->subject,
                                       .attachments = in->archived->parsed ? in->archived->attachments : m->attachments,
                                       .size = m->size,
                                       .preview = in->archived->preview,
                                       .place = buf_str(&place),
                                       .account_order = buf_str(&order),
                                       .kept_at = in->at};
    struct tmail_rec_archived body = *in->archived;
    body.key = key;
    body.parsed = false; // its header is made here, whole
    bool put = false;
    return be_archived(node, w, a, &body, &put, err);
}

// The archive's record r, and old, what tuimail's session kept of the same message: its places, first seen first, then
// ix's own, those that are the same once.
static void be_session_kept(struct allocator *a, struct tmail_rec_message *r, const struct tmail_rec_message *old) {
    const struct tmail_rec_message was = *r;
    r->archived = (struct tmail_rec_archived_place_list){};
    for (size_t i = 0; i < old->archived.len + was.archived.len; i++) {
        const struct tmail_rec_archived_place *p =
            i < old->archived.len ? &old->archived.items[i] : &was.archived.items[i - old->archived.len];
        struct tmail_rec_archived_place *same = nullptr;
        for (size_t k = 0; k < r->archived.len; k++) {
            struct tmail_rec_archived_place *q = &r->archived.items[k];
            same = q->uid == p->uid && q->uidvalidity == p->uidvalidity && str_eq(q->folder, p->folder) ? q : same;
        }
        if (same == nullptr) {
            *(struct tmail_rec_archived_place *)lang_list_push(a, &tmail_rec_archived_place_desc, &r->archived) = *p;
        } else {
            same->gone_at = p->gone_at; // ix's, which looked last
        }
    }
    r->kept_at = old->kept_at != 0 && old->kept_at < r->kept_at ? old->kept_at : r->kept_at;
}

enum status tmail_rec_keep_archived_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                       const struct tmail_rec_keep_archived_ask *in,
                                       struct tmail_rec_keep_archived_answer *out, struct error *err) {
    (void)out;
    const struct tmail_rec_message *m = in->message;
    if (m == nullptr || in->number == 0 || in->archived == nullptr || in->archived->body == nullptr) {
        error_set(err, "a message is given to be archived, whole, and its number");
        return status_failed;
    }
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    uint32_t number = in->number;
    str key = be_key(a, in->account, &folder, &number);
    struct tmail_rec_message kept;
    uint64_t version = 0;
    // A new one, but it came with the old session's archive while it was downloaded, or only its bytes' length says that it
    // was there: that one is the archive's.
    struct tmail_rec_archive like = {};
    const struct tmail_rec_body *body = in->archived->body;
    // One without a Message-ID is known by its bytes, which are here now.
    if ((m->message_id.len > 0 ? be_archive_like(node, a, in->account, m->message_id, (uint32_t)body->size, &like, err)
                               : be_archive_same(node, a, in->account, m->date, key, body, &like, err)) != status_ok) {
        return status_failed;
    }
    if (like.here && like.number != number) {
        struct be_keys k = be_keys_page(a);
        if (be_body_gone(node, w, a, key, &k, err) != status_ok) { // its parts, which were put first
            return status_failed;
        }
        number = like.number;
        key = be_key(a, in->account, &folder, &number);
    }
    if (tmail_rec_message_get_on(node, a, key, &kept, &version, err) != status_ok ||
        (version == 0 && be_archive_new(node, w, a, in, key, &kept, err) != status_ok)) {
        return status_failed;
    }
    return be_place(node, w, a, key, &kept, version,
                    &(struct tmail_rec_archived_place){
                        .folder = m->folder, .uidvalidity = in->uidvalidity, .uid = m->uid, .seen_at = in->at},
                    err);
}

enum status tmail_rec_place_archived_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                        const struct tmail_rec_place_archived_ask *in,
                                        struct tmail_rec_place_archived_answer *out, struct error *err) {
    (void)out;
    if (in->numbers.len != in->uids.len) {
        error_set(err, "each message placed is given its number in the archive");
        return status_failed;
    }
    str archive = STR(TMAIL_ARCHIVE_FOLDER);
    for (size_t i = 0; i < in->uids.len; i++) {
        str key = be_key(a, in->account, &archive, &in->numbers.items[i]);
        struct tmail_rec_message kept;
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, key, &kept, &version, err) != status_ok) {
            return status_failed;
        }
        const struct tmail_rec_archived_place seen = {
            .folder = in->folder, .uidvalidity = in->uidvalidity, .uid = in->uids.items[i], .seen_at = in->at};
        // One the archive lacks has no number yet: looked for again another time.
        if (version != 0 && be_place(node, w, a, key, &kept, version, &seen, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

// 2026-12-25 on Nelson's PCs, whose mail was fetched for the first time that day, in Unix seconds.
enum : int64_t { BE_TWICE_SINCE = 1'798'185'600, BE_TWICE_TILL = BE_TWICE_SINCE + 86'400 };

enum status tmail_rec_fold_archive_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                      const struct tmail_rec_fold_archive_ask *in,
                                      struct tmail_rec_fold_archive_answer *out, struct error *err) {
    str archive = STR(TMAIL_ARCHIVE_FOLDER);
    const uint32_t before = TMAIL_ARCHIVE_FIRST - 1;
    const struct tmail_rec_records_keys keys = {.prefix = be_key(a, in->account, &archive, nullptr),
                                                .after = be_key(a, in->account, &archive, &before)};
    // They were the first ix kept itself.
    struct be_unnamed u = {
        .a = a, .account = in->account, .since = BE_TWICE_SINCE, .till = BE_TWICE_TILL, .left = BE_REMOVES};
    enum status st = tmail_rec_message_list_keys_on(node, alloc_heap(), &keys, be_unnamed_one, &u, err);
    for (size_t i = 0; st == status_ok && i < u.len; i++) {
        struct tmail_rec_message twice;
        struct tmail_rec_body body;
        struct tmail_rec_archive like = {};
        uint64_t version = 0, whole = 0;
        st = tmail_rec_message_get_on(node, a, u.keys[i], &twice, &version, err);
        st = st == status_ok ? tmail_rec_body_get_on(node, a, u.keys[i], &body, &whole, err) : st;
        if (st == status_ok && version != 0 && whole != 0) {
            st = be_archive_same(node, a, in->account, twice.date, u.keys[i], &body, &like, err);
        }
        if (st != status_ok || !like.here || like.number >= TMAIL_ARCHIVE_FIRST) {
            continue; // the archive hadn't it before
        }
        // Where it is, and was, on the server goes to that one; and the folders' rows say its number.
        str key = be_key(a, in->account, &archive, &like.number);
        struct tmail_rec_message kept, both = twice;
        uint64_t was = 0;
        st = tmail_rec_message_get_on(node, a, key, &kept, &was, err);
        if (st == status_ok) {
            be_session_kept(a, &both, &kept);
            kept.archived = both.archived;
            st = tmail_rec_message_put_in(w, key, &kept, &was, err);
        }
        for (size_t p = 0; st == status_ok && p < twice.archived.len; p++) {
            const struct tmail_rec_archived_place *seen = &twice.archived.items[p];
            st = seen->gone_at == 0 ? be_place(node, w, a, key, &kept, was, seen, err) : st;
        }
        struct be_keys k = be_keys_page(a);
        st = st == status_ok ? tmail_rec_message_remove_in(w, u.keys[i], version, err) : st;
        st = st == status_ok ? be_body_gone(node, w, a, u.keys[i], &k, err) : st;
        out->folded += st == status_ok ? 1 : 0;
    }
    return st;
}

enum status tmail_rec_pass_archive_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                                      const struct tmail_rec_pass_archive_ask *in,
                                      struct tmail_rec_pass_archive_answer *out, struct error *err) {
    (void)out;
    for (size_t i = 0; i < in->uids.len; i++) {
        str key = be_key(a, in->account, &in->folder, &in->uids.items[i]);
        struct tmail_rec_message r;
        uint64_t version = 0;
        if (tmail_rec_message_get_on(node, a, key, &r, &version, err) != status_ok) {
            return status_failed;
        }
        if (version == 0 || r.kept_as != 0 || r.passed == in->passed) {
            continue;
        }
        r.passed = in->passed;
        if (tmail_rec_message_put_in(w, key, &r, &version, err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

enum status tmail_rec_spend_on(struct house_node *node, struct lang_writing *w, struct allocator *a,
                               const struct tmail_rec_spend_ask *in, struct tmail_rec_spend_answer *out,
                               struct error *err) {
    // The counter's number: the day, and under it the bytes, 40 bits.
    const uint64_t most = (1ULL << 40U) - 1;
    struct buf key = be_text(a);
    buf_put(&key, STR("fetched:"));
    buf_put(&key, be_key(a, in->account, nullptr, nullptr));
    struct tmail_rec_counter r;
    uint64_t version = 0;
    if (tmail_rec_counter_get_on(node, a, buf_str(&key), &r, &version, err) != status_ok) {
        return status_failed;
    }
    uint64_t spent = r.last >> 40U == in->day ? r.last & most : 0;
    out->spent = in->bytes > most - spent ? most : spent + in->bytes;
    r.last = ((uint64_t)in->day << 40U) | out->spent;
    return in->bytes == 0 ? status_ok : tmail_rec_counter_put_in(w, buf_str(&key), &r, &version, err);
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
BE_THERE(message)
BE_BROUGHT(body)
BE_BROUGHT(body_part)
BE_BROUGHT(pending_delete)
BE_BROUGHT(address)
BE_BROUGHT(change)

// One of the old session's archive that ix has archived itself, under a number of its own, isn't put a second time: ix's
// is told where the session saw it, and when. Its body, whose key then has no message, isn't taken either (born.c).
STATUS static enum status be_put_message(const struct be_bringing *b, const struct tmail_rec_keyed *k, bool *put,
                                         struct error *err) {
    struct tmail_rec_message r = {}, own = {};
    struct tmail_rec_archive like = {};
    uint64_t version = 0;
    bool there = false;
    if (be_there_message(b, k->key, &there, err) != status_ok ||
        (!there && lang_decode(b->a, &tmail_rec_message_desc, k->bytes, &r, err) != status_ok)) {
        return status_failed;
    }
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    if (!there && str_eq(r.folder, folder) && r.uid < TMAIL_ARCHIVE_FIRST &&
        be_archive_like(b->node, b->a, r.account, r.message_id, r.size, &like, err) != status_ok) {
        return status_failed;
    }
    *put = !there && !(like.here && like.number >= TMAIL_ARCHIVE_FIRST);
    if (there || *put) {
        return there ? status_ok : tmail_rec_message_put_in(b->w, k->key, &r, &version, err);
    }
    str key = be_key(b->a, r.account, &folder, &like.number);
    if (tmail_rec_message_get_on(b->node, b->a, key, &own, &version, err) != status_ok) {
        return status_failed;
    }
    be_session_kept(b->a, &own, &r);
    return tmail_rec_message_put_in(b->w, key, &own, &version, err);
}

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

