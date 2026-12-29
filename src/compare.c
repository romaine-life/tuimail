// The mail as ix's own database has it, held against what the cluster's tuimail answers to the same calls (nelsong6/home-cluster, leaving-ix-mail.md):
// each hour, also over a restart of ix, on the PC that fetches the mail alone. It only reads, on both sides.
//
// Counts go into ix.log, and nothing of a mail: no address, folder, subject or number of one. The cluster looks at the mail servers every quarter of
// an hour, and ix is told at once, so a message read or moved just now differs for a while: what differed an hour before too is what is said.
//
// For the days in which both have the mail: it goes when ix's window asks the cluster.
#include <base/codec.h>
#include <retry.h>
#include <stdlib.h>
#include <string.h>

#include "bring.h"
#include "keys.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/system.h"
#include "platform/thread.h"
#include "store.h"
#include "tuimail.h"
#include "tuimail/calls.h"

enum : uint64_t { compare_first_ms = 120'000, compare_every_ms = 3'600'000, compare_soon_ms = 600'000 };
enum : uint32_t {
    compare_newest = 100,   // of each folder, held against each other whole
    compare_others = 100,   // and so many of its others, other ones each hour
    compare_page = 100,
    compare_bodies = 5,     // of the archive's, a folder
};

// What differs of a message; one is told by the bits of its place's hash.
enum compare_kind : uint8_t {
    compare_not_there, compare_not_here, compare_flags, compare_header, compare_body, compare_search,
    compare_preview, // counted and never warned of: the two make text of HTML each in its own way, so 1 in 130 reads otherwise
    compare_kinds
};
static const char *const compare_names[compare_kinds] = {"not_at_the_cluster", "not_in_ix", "flags", "headers", "bodies", "searches", "previews"};

struct compare_marks {
    uint64_t *items; // sorted once a look is over
    size_t len, cap;
};

struct compare {
    struct lang_line here, there;
    struct retry_stop *stop;
    struct compare_marks last, now;
    size_t differ[compare_kinds], stays[compare_kinds];
    size_t messages, headers, bodies, searches;
    uint32_t round;
    str account, folder; // looked at now
};

static int compare_order(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void compare_differs(struct compare *c, enum compare_kind kind, uint32_t uid) {
    struct buf key;
    buf_init(&key, alloc_heap());
    tmail_key(&key, c->account, &c->folder, &uid);
    buf_put_byte(&key, (uint8_t)('a' + kind));
    const uint64_t mark = tmail_hash(TMAIL_HASH_START, buf_str(&key));
    buf_drop(&key);
    struct compare_marks *m = &c->now;
    if (m->len == m->cap) {
        const size_t cap = m->cap == 0 ? 256 : m->cap * 2;
        m->items = m->cap == 0 ? ALLOC(alloc_heap(), uint64_t, cap) : ALLOC_RESIZE(alloc_heap(), m->items, m->cap, cap);
        m->cap = cap;
    }
    m->items[m->len++] = mark;
    c->differ[kind]++;
    if (c->last.len > 0 && bsearch(&mark, c->last.items, c->last.len, sizeof mark, compare_order) != nullptr) {
        c->stays[kind]++;
    }
}

#define COMPARE_ASK(c, line, call, a, in, out, err) tmail_line_ask_until(&(c)->line, (c)->stop, &(call), a, in, out, err)

static bool compare_same_flags(const struct tmail_rec_checked_flags *x, const struct tmail_rec_checked_flags *y) {
    return x->seen == y->seen && x->flagged == y->flagged && x->answered == y->answered && x->draft == y->draft && str_eq(x->tags, y->tags);
}

// One side's messages of the folder, a page of its answers at a time.
struct compare_side {
    struct alloc_arena arena;
    struct tmail_rec_checked_answer page;
    size_t at;
    uint32_t next;
    bool ended;
};

STATUS static enum status compare_fill(struct compare *c, const struct lang_line *line, struct compare_side *s, struct error *err) {
    while (!s->ended && s->at == s->page.flags.len) {
        alloc_arena_finish(&s->arena);
        alloc_arena_init(&s->arena, alloc_heap());
        s->page = (struct tmail_rec_checked_answer){};
        const struct tmail_rec_checked_ask ask = {.account = c->account, .folder = c->folder, .low = s->next};
        if (tmail_line_ask_until(line, c->stop, &tmail_rec_checked_call, &s->arena.allocator, &ask, &s->page, err) != status_ok) {
            return status_failed;
        }
        s->at = 0;
        s->next = s->page.next;
        s->ended = s->page.next == 0 && s->page.flags.len == 0;
        if (s->page.next == 0 && s->page.flags.len > 0) {
            s->next = s->page.flags.items[s->page.flags.len - 1].uid + 1; // its next answer is empty, which ends it
        }
    }
    return status_ok;
}

// The folder's messages and their flags on both sides, and the UIDs that both have.
STATUS static enum status compare_folder(struct compare *c, struct allocator *a, struct lang_u32s *both, struct error *err) {
    struct compare_side x = {}, y = {};
    alloc_arena_init(&x.arena, alloc_heap());
    alloc_arena_init(&y.arena, alloc_heap());
    size_t cap = 0;
    enum status st = status_ok;
    for (;;) {
        if (compare_fill(c, &c->here, &x, err) != status_ok || compare_fill(c, &c->there, &y, err) != status_ok) {
            st = status_failed;
            break;
        }
        if (x.ended && y.ended) {
            break;
        }
        const struct tmail_rec_checked_flags *h = x.ended ? nullptr : &x.page.flags.items[x.at];
        const struct tmail_rec_checked_flags *t = y.ended ? nullptr : &y.page.flags.items[y.at];
        if (t == nullptr || (h != nullptr && h->uid < t->uid)) {
            compare_differs(c, compare_not_there, h->uid);
            x.at++;
        } else if (h == nullptr || t->uid < h->uid) {
            compare_differs(c, compare_not_here, t->uid);
            y.at++;
        } else {
            if (!compare_same_flags(h, t)) {
                compare_differs(c, compare_flags, h->uid);
            }
            if (both->len == cap) {
                const size_t more = cap == 0 ? 1024 : cap * 2;
                uint32_t *grown = ALLOC(a, uint32_t, more);
                if (cap > 0) {
                    memcpy(grown, both->items, both->len * sizeof *grown);
                }
                both->items = grown;
                cap = more;
            }
            both->items[both->len++] = h->uid;
            x.at++;
            y.at++;
        }
    }
    c->messages += both->len;
    alloc_arena_finish(&x.arena);
    alloc_arena_finish(&y.arena);
    return st;
}

static bool compare_same_header(const struct tmail_rec_message *x, const struct tmail_rec_message *y) {
    return str_eq(x->message_id, y->message_id) && str_eq(x->in_reply_to, y->in_reply_to) && str_eq(x->refs, y->refs) && x->date == y->date &&
           str_eq(x->from_name, y->from_name) && str_eq(x->from_addr, y->from_addr) && str_eq(x->to_list, y->to_list) &&
           str_eq(x->cc_list, y->cc_list) && str_eq(x->subject, y->subject) && x->attachments == y->attachments && x->size == y->size;
}

// The archive's copy of one message on both sides, by its number there, which is the same for what the cluster kept first.
STATUS static enum status compare_kept(struct compare *c, uint32_t uid, uint32_t number, struct error *err) {
    const str archive = STR(TMAIL_ARCHIVE_FOLDER);
    struct buf key, here, there;
    buf_init(&key, alloc_heap());
    buf_init(&here, alloc_heap());
    buf_init(&there, alloc_heap());
    tmail_key(&key, c->account, &archive, &number);
    bool x = false, y = false;
    enum status st = tmail_line_body(&c->here, buf_str(&key), &here, &x, err);
    st = st == status_ok ? tmail_line_body(&c->there, buf_str(&key), &there, &y, err) : st;
    if (st == status_ok) {
        c->bodies++;
        if (!x || !y || !str_eq(buf_str(&here), buf_str(&there))) {
            compare_differs(c, compare_body, uid);
        }
    }
    buf_drop(&there);
    buf_drop(&here);
    buf_drop(&key);
    return st;
}

// What ix's archive finds by the longest word of a subject, the cluster's finds too, where neither has more than was asked for.
STATUS static enum status compare_found(struct compare *c, struct allocator *a, uint32_t uid, str subject, struct error *err) {
    str word = {}, longest = {};
    for (size_t at = 0; tmail_next_word(subject, &at, &word);) {
        longest = word.len > longest.len ? word : longest;
    }
    if (longest.len < 6) {
        return status_ok;
    }
    enum : uint32_t { most = 200 };
    const struct tmail_rec_search_archive_ask ask = {.words = longest, .most = most};
    struct tmail_rec_search_archive_answer here = {}, there = {};
    if (COMPARE_ASK(c, here, tmail_rec_search_archive_call, a, &ask, &here, err) != status_ok ||
        COMPARE_ASK(c, there, tmail_rec_search_archive_call, a, &ask, &there, err) != status_ok) {
        return status_failed;
    }
    if (there.messages.len >= most / 2 || here.messages.len >= most / 2) {
        return status_ok; // a page's bytes may have cut it
    }
    c->searches++;
    for (size_t i = 0; i < here.messages.len; i++) {
        const struct tmail_rec_message *m = &here.messages.items[i];
        bool has = false;
        for (size_t k = 0; k < there.messages.len && !has; k++) {
            const struct tmail_rec_message *o = &there.messages.items[k];
            has = o->size == m->size && str_eq(o->message_id, m->message_id);
        }
        if (!has) {
            compare_differs(c, compare_search, uid);
            break;
        }
    }
    return status_ok;
}

STATUS static enum status compare_whole(struct compare *c, const uint32_t *uids, size_t len, uint32_t *bodies, struct error *err) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct allocator *a = &arena.allocator;
    const struct tmail_rec_find_ask ask = {
        .account = c->account, .in_folder = true, .folder = c->folder, .most = compare_page, .uids = {(uint32_t *)uids, len}};
    struct tmail_rec_find_answer here = {}, there = {};
    enum status st = COMPARE_ASK(c, here, tmail_rec_find_call, a, &ask, &here, err);
    st = st == status_ok ? COMPARE_ASK(c, there, tmail_rec_find_call, a, &ask, &there, err) : st;
    size_t k = 0;
    for (size_t i = 0; st == status_ok && i < here.messages.len && k < there.messages.len; i++) {
        const struct tmail_rec_message *m = &here.messages.items[i];
        size_t at = k;
        while (at < there.messages.len && there.messages.items[at].uid != m->uid) {
            at++;
        }
        if (at == there.messages.len) {
            continue; // gone since, or past the page's end
        }
        k = at + 1;
        c->headers++;
        if (!compare_same_header(m, &there.messages.items[at])) {
            compare_differs(c, compare_header, m->uid);
        }
        if (m->preview.len > 0 && !str_eq(m->preview, there.messages.items[at].preview)) { // ix has it of those that were opened or archived
            compare_differs(c, compare_preview, m->uid);
        }
        if (*bodies < compare_bodies && m->kept_as != 0 && m->kept_as < TMAIL_ARCHIVE_FIRST && !retry_stopped(c->stop)) {
            ++*bodies;
            st = compare_kept(c, m->uid, m->kept_as, err);
            st = st == status_ok && *bodies == 1 ? compare_found(c, a, m->uid, m->subject, err) : st;
        }
    }
    alloc_arena_finish(&arena);
    return st;
}

STATUS static enum status compare_look(struct compare *c, struct error *err) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct allocator *a = &arena.allocator;
    struct tmail_rec_accounts_answer accounts = {};
    enum status st = COMPARE_ASK(c, here, tmail_rec_accounts_call, a, &(struct tmail_rec_accounts_ask){}, &accounts, err);
    for (size_t i = 0; st == status_ok && i < accounts.accounts.len; i++) {
        c->account = accounts.accounts.items[i].account;
        struct tmail_rec_folders_answer folders = {};
        st = COMPARE_ASK(c, here, tmail_rec_folders_call, a, &(struct tmail_rec_folders_ask){.account = c->account}, &folders, err);
        for (size_t k = 0; st == status_ok && k < folders.folders.len && !retry_stopped(c->stop); k++) {
            if (!folders.folders.items[k].selectable) {
                continue;
            }
            c->folder = folders.folders.items[k].name;
            struct alloc_arena uids;
            alloc_arena_init(&uids, alloc_heap());
            struct lang_u32s both = {};
            uint32_t bodies = 0;
            st = compare_folder(c, &uids.allocator, &both, err);
            const size_t newest = both.len < compare_newest ? both.len : compare_newest;
            st = st == status_ok && newest > 0 ? compare_whole(c, &both.items[both.len - newest], newest, &bodies, err) : st;
            const size_t others = both.len - newest;
            if (st == status_ok && others > 0) {
                const size_t from = (size_t)c->round * compare_others % others;
                bodies = 0;
                st = compare_whole(c, &both.items[from], others - from < compare_others ? others - from : compare_others, &bodies, err);
            }
            alloc_arena_finish(&uids);
        }
    }
    alloc_arena_finish(&arena);
    return st;
}

// Whether this PC fetches the mail for the house: each account's record says which one does.
static bool compare_fetches(struct compare *c) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct allocator *a = &arena.allocator;
    struct buf pc;
    buf_init(&pc, a);
    platform_hostname(&pc);
    struct error err;
    struct tmail_rec_accounts_answer got = {};
    const bool is = COMPARE_ASK(c, here, tmail_rec_accounts_call, a, &(struct tmail_rec_accounts_ask){}, &got, &err) == status_ok &&
                    got.accounts.len > 0 && str_eq(got.accounts.items[0].pc, buf_str(&pc));
    alloc_arena_finish(&arena);
    return is;
}

static void compare_say(const struct compare *c) {
    struct buf now, stays, held;
    buf_init(&now, alloc_heap());
    buf_init(&stays, alloc_heap());
    buf_init(&held, alloc_heap());
    size_t stay = 0;
    for (size_t i = 0; i < compare_kinds; i++) {
        buf_format(&now, "%s%s %zu", i > 0 ? ", " : "", compare_names[i], c->differ[i]);
        buf_format(&stays, "%s%s %zu", i > 0 ? ", " : "", compare_names[i], c->stays[i]);
        stay += i == compare_preview ? 0 : c->stays[i];
    }
    buf_format(&held, "%zu messages, %zu of them whole, %zu bodies, %zu searches", c->messages, c->headers, c->bodies, c->searches);
    const struct platform_log_field fields[] = {{STR("held"), buf_str(&held), true},
                                                {STR("differ_now"), buf_str(&now), true},
                                                {STR("differ_since_an_hour"), buf_str(&stays), true}};
    platform_log_fields(stay > 0 ? logline_level_warn : logline_level_info,
                        stay > 0 ? STR("tuimail: the mail at the cluster isn't as ix has it") : STR("tuimail: the mail at the cluster was held against ix's"),
                        fields, 3);
    buf_drop(&held);
    buf_drop(&stays);
    buf_drop(&now);
}

// The last look, kept over a restart of ix in tuimail's own folder: compare_file, when it was (Unix ms), its round, and what differed then, a hash each.
// Eight bytes a number, as this PC has them. A file that isn't so is as none.
enum : uint64_t { compare_file = 0x3130'6572'6170'6d63 }; // "cmpare01"

STATUS static enum status compare_path(struct buf *out, struct error *err) {
    if (tmail_data_dir(out, err) != status_ok) {
        return status_failed;
    }
    buf_put(out, STR("/compare.last"));
    return status_ok;
}

static void compare_keep(const struct compare *c) {
    struct buf path, bytes;
    buf_init(&path, alloc_heap());
    buf_init(&bytes, alloc_heap());
    const uint64_t head[] = {compare_file, (uint64_t)platform_unix_ms(), c->round};
    buf_put(&bytes, (str){(const char *)head, sizeof head});
    if (c->last.len > 0) {
        buf_put(&bytes, (str){(const char *)c->last.items, c->last.len * sizeof *c->last.items});
    }
    struct error err;
    if (compare_path(&path, &err) != status_ok || platform_file_replace_unsynced(buf_str(&path), buf_str(&bytes), &err) != status_ok) {
        platform_log_fields(logline_level_info, STR("tuimail: what differed at the cluster is forgotten when ix ends"),
                            &(struct platform_log_field){STR("why"), error_text(&err), true}, 1);
    }
    buf_drop(&bytes);
    buf_drop(&path);
}

// How long until the next look is due.
static uint64_t compare_recall(struct compare *c) {
    struct buf path, bytes;
    buf_init(&path, alloc_heap());
    buf_init(&bytes, alloc_heap());
    uint64_t wait = compare_first_ms, head[3];
    struct error err;
    if (compare_path(&path, &err) == status_ok && platform_file_read(buf_str(&path), &bytes, &err) == status_ok && bytes.len >= sizeof head &&
        bytes.len % sizeof *c->last.items == 0) {
        const str all = buf_str(&bytes);
        memcpy(head, all.ptr, sizeof head);
        const size_t marks = (all.len - sizeof head) / sizeof *c->last.items;
        if (head[0] == compare_file) {
            c->round = (uint32_t)head[2];
            if (marks > 0) {
                c->last = (struct compare_marks){.items = ALLOC(alloc_heap(), uint64_t, marks), .len = marks, .cap = marks};
                memcpy(c->last.items, str_slice(all, sizeof head, all.len - sizeof head).ptr, marks * sizeof *c->last.items);
                qsort(c->last.items, marks, sizeof *c->last.items, compare_order);
            }
            const int64_t since = platform_unix_ms() - (int64_t)head[1];
            if (since >= 0 && (uint64_t)since + compare_first_ms < compare_every_ms) {
                wait = compare_every_ms - (uint64_t)since;
            }
        }
    }
    buf_drop(&bytes);
    buf_drop(&path);
    return wait;
}

static void compare_run(void *arg) {
    struct compare *c = arg;
    // Soon again where there was no look: as ix moves, another PC has the mail's job for a moment.
    for (uint64_t wait = compare_recall(c); retry_pause(c->stop, wait);) {
        wait = compare_soon_ms;
        c->here = tmail_line();
        if (!compare_fetches(c)) {
            continue;
        }
        c->now.len = 0;
        memset(c->differ, 0, sizeof c->differ);
        memset(c->stays, 0, sizeof c->stays);
        c->messages = c->headers = c->bodies = c->searches = 0;
        struct error err;
        if (compare_look(c, &err) != status_ok) {
            if (!retry_stopped(c->stop)) {
                platform_log_fields(logline_level_info, STR("tuimail: the mail at the cluster wasn't held against ix's"),
                                    &(struct platform_log_field){STR("why"), error_text(&err), true}, 1);
            }
            continue;
        }
        wait = compare_every_ms;
        compare_say(c);
        c->round++;
        if (c->now.len > 0) {
            qsort(c->now.items, c->now.len, sizeof *c->now.items, compare_order);
        }
        const struct compare_marks before = c->last;
        c->last = c->now;
        c->now = before;
        compare_keep(c);
    }
}

void tmail_compare_start(struct lang_line cluster) {
    struct compare *c = ALLOC_ZEROED(alloc_process(), struct compare, 1); // the process's: never let go
    c->there = cluster;
    c->stop = retry_stop_new();
    struct platform_thread *t = nullptr;
    struct error err;
    if (platform_thread_start(compare_run, c, 0, "tuimail compares", &t, &err) == status_ok) {
        platform_thread_detach(t);
    }
}
