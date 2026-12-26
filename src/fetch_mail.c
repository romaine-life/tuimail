// The mail, from the servers into tuimail's database (fetch.h): the folders, what is new in each, what has changed or
// gone, the older headers, and every message whole into the archive.
#include "fetch_in.h"

#include <stdlib.h>

#include "tuimail/calls.h"
#include "platform/core.h"

// What one ask of a server or of the database carries at most.
#define MAIL_PAGE ((size_t)200)
#define MAIL_PAGE_BYTES ((size_t)256 << 10U)
// The older headers fetched before what was asked is looked at again.
#define MAIL_OLDER ((size_t)1000)
// How far below its newest UID a folder is compared with the server's between the whole looks.
#define MAIL_NEWEST 2000U
// The messages of one step for the archive, the bytes it downloads, about, and those it has already placed in one change.
#define MAIL_ARCHIVE_STEP 200U
#define MAIL_ARCHIVE_BYTES ((uint64_t)8 << 20U)
#define MAIL_PLACED 50U
// The messages of a page the server may refuse, one by one, before it is taken for a server in trouble.
#define MAIL_REFUSED 5U

struct mail_asking {
    struct alloc_arena arena;
    struct allocator *a;
};

static void mail_begin(struct mail_asking *q) {
    alloc_arena_init(&q->arena, alloc_heap());
    q->a = &q->arena.allocator;
}

static void mail_end(struct mail_asking *q) { alloc_arena_finish(&q->arena); }

// Whether something waits that goes before what comes by itself.
static bool mail_called(struct tmail_fetch_account *a) {
    platform_mutex_lock(&a->lock);
    bool called = a->ended || a->asked || a->changed;
    platform_mutex_unlock(&a->lock);
    return called;
}

void tmail_fetch_folders_drop(struct tmail_fetch_folders *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].name);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_fetch_folders){0};
}

// ---- put

// The headers, or the flags of those kept, put; and with reach, how far what is kept of the folder goes with them.
STATUS static enum status mail_put(struct tmail_fetch_account *a, str folder, const struct tmail_header *headers,
                                   const struct tmail_uid_flags *flags, size_t n, const struct tmail_known *reach) {
    enum status st = status_ok;
    size_t i = 0;
    do {
        struct mail_asking q;
        mail_begin(&q);
        struct tmail_rec_put_fetched_ask ask = {
            .account = buf_str(&a->id), .folder = folder, .flags_alone = flags != nullptr};
        for (size_t bytes = 0; i < n && ask.messages.len < MAIL_PAGE && bytes < MAIL_PAGE_BYTES; i++) {
            struct tmail_rec_message *r = lang_list_push(q.a, &tmail_rec_message_desc, &ask.messages);
            if (flags != nullptr) {
                tmail_message_record(flags[i].uid, nullptr, &flags[i].flags, q.a, r);
            } else {
                tmail_message_record(headers[i].uid, &headers[i], &headers[i].flags, q.a, r);
            }
            bytes += r->refs.len + r->to_list.len + r->cc_list.len + r->subject.len;
        }
        if (reach != nullptr && i == n) {
            ask.reaches = true;
            ask.uidvalidity = reach->uidvalidity;
            ask.low = reach->low;
            ask.high = reach->high;
        }
        st = tmail_fetch_ask(a, &tmail_rec_put_fetched_call, q.a, &ask, &(struct tmail_rec_put_fetched_answer){});
        mail_end(&q);
    } while (st == status_ok && i < n);
    return st;
}

enum status tmail_fetch_put(struct tmail_fetch_account *a, str folder, const struct tmail_header *headers, size_t n) {
    return mail_put(a, folder, headers, nullptr, n, nullptr);
}

enum status tmail_fetch_gone(struct tmail_fetch_account *a, str folder, const uint32_t *uids, size_t n) {
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < n;) {
        size_t some = n - i < MAIL_PAGE ? n - i : MAIL_PAGE;
        const struct tmail_rec_remove_ask ask = {.account = buf_str(&a->id),
                                                 .folder = folder,
                                                 .uids = {(uint32_t *)&uids[i], some}, // only read
                                                 .at = tmail_fetch_now()};
        struct tmail_rec_remove_answer got = {};
        st = tmail_fetch_ask(a, &tmail_rec_remove_call, alloc_heap(), &ask, &got);
        i += got.done > 0 ? got.done : some;
    }
    return st;
}

// Every message kept of folder: the server has none of them any more.
STATUS static enum status mail_all_gone(struct tmail_fetch_account *a, str folder) {
    struct tmail_u32s uids = {0};
    struct tmail_err err;
    enum status st = tmail_store_uids(&a->store, buf_str(&a->id), folder, 0, UINT32_MAX, &uids, alloc_heap(), &err);
    st = st == status_ok ? tmail_fetch_gone(a, folder, uids.items, uids.len) : st;
    tmail_u32s_drop(&uids);
    return st;
}

// ---- folders

// When a folder compared whole at that time (Unix seconds) is due again, whichever PC did it: at once when it never was, or
// a clock put that in the future.
static uint64_t mail_whole_due(const struct tmail_fetch_account *a, int64_t at) {
    const uint64_t full_ms = tmail_fetch_paces_of(a)->full_ms;
    const int64_t since = tmail_fetch_now() - at;
    const bool due = at == 0 || since < 0 || (uint64_t)since >= full_ms / 1000;
    return due ? 0 : platform_timer_ms() + full_ms - (uint64_t)since * 1000;
}

// a->folders as the database has them now, each going on where it was here; one new here, where the last job left it.
STATUS static enum status mail_folders_read(struct tmail_fetch_account *a, const struct tmail_folders *there) {
    struct mail_asking q;
    mail_begin(&q);
    struct tmail_rec_folders_answer got = {};
    enum status st = tmail_fetch_ask(a, &tmail_rec_folders_call, q.a,
                                     &(struct tmail_rec_folders_ask){.account = buf_str(&a->id)}, &got);
    struct tmail_fetch_folders now = {0};
    for (size_t i = 0; st == status_ok && i < there->len; i++) {
        const struct tmail_folder *f = &there->items[i];
        if (!f->selectable) {
            continue;
        }
        const struct tmail_fetch_folder *was = tmail_fetch_folder(a, buf_str(&f->name));
        struct tmail_fetch_folder *to = DECL_PUSH(now, alloc_heap());
        *to = was != nullptr ? *was : (struct tmail_fetch_folder){0};
        buf_init(&to->name, alloc_heap());
        buf_put(&to->name, buf_str(&f->name));
        to->role = f->role;
        for (size_t k = 0; k < got.folders.len; k++) {
            const struct tmail_rec_folder *r = &got.folders.items[k];
            if (str_eq(r->name, buf_str(&f->name))) {
                to->known = (struct tmail_known){r->uidvalidity, r->low, r->high};
                if (was == nullptr) {
                    to->looked = r->looked;
                    to->looked_exists = r->looked_exists;
                    to->looked_next = r->looked_next;
                    to->whole_at = r->whole_at;
                    to->full_at = mail_whole_due(a, r->whole_at);
                }
                to->full_at = r->whole_at == 0 ? 0 : to->full_at; // what was shown of it wasn't so
            }
        }
    }
    mail_end(&q);
    if (st == status_ok) {
        tmail_fetch_folders_drop(&a->folders);
        a->folders = now;
    }
    return st;
}

enum tmail_fetch_end tmail_fetch_folders(struct tmail_fetch_account *a) {
    struct tmail_folders there = {0}, kept = {0};
    struct tmail_err err;
    // Every account has an inbox: none at all is a server in trouble, not mail deleted.
    if (tmail_imap_folders(&a->im, &a->account, &there, &err) != status_ok || there.len == 0) {
        tmail_folders_drop(&there);
        return tmail_fetch_lost;
    }
    tmail_sort_folders(there.items, there.len);
    enum status st = tmail_store_folders(&a->store, buf_str(&a->id), &kept, alloc_heap(), &err);
    // One gone takes its messages with it, and the archive says when they went.
    for (size_t i = 0; st == status_ok && i < kept.len; i++) {
        bool gone = true;
        for (size_t k = 0; k < there.len; k++) {
            gone = gone && !str_eq(buf_str(&there.items[k].name), buf_str(&kept.items[i].name));
        }
        st = gone ? mail_all_gone(a, buf_str(&kept.items[i].name)) : st;
    }
    st = st == status_ok ? tmail_store_set_folders(&a->store, buf_str(&a->id), there.items, there.len, &err) : st;
    st = st == status_ok ? mail_folders_read(a, &there) : st;
    tmail_folders_drop(&kept);
    tmail_folders_drop(&there);
    return st == status_ok ? tmail_fetch_more : tmail_fetch_home;
}

// ---- a folder looked at

// What comes of asking for one message of a page alone, after the server said no to the page: refused too, it is passed
// over, but for a server that refuses more than a few.
static enum tmail_fetch_end mail_alone(struct tmail_fetch_account *a, enum status st, const struct tmail_err *err,
                                       size_t *refused) {
    if (tmail_fetch_ended(a)) {
        return tmail_fetch_lost; // the rest of the page isn't here
    }
    if (st == status_ok) {
        return tmail_fetch_more;
    }
    return ++*refused > MAIL_REFUSED ? tmail_fetch_lost : tmail_fetch_failed(err);
}

// A page of headers. A server that can't give one of them says no to all: each is asked for alone then, and got lacks the
// one, so the folder is looked at again.
static enum tmail_fetch_end mail_page(struct tmail_fetch_account *a, const uint32_t *uids, size_t n,
                                      struct tmail_headers *got) {
    struct tmail_err err;
    if (tmail_imap_headers(&a->im, uids, n, got, &err) == status_ok) {
        return tmail_fetch_more;
    }
    enum tmail_fetch_end end = tmail_fetch_failed(&err);
    tmail_headers_drop(got);
    size_t refused = 0;
    for (size_t i = 0; end == tmail_fetch_more && i < n; i++) {
        end = mail_alone(a, tmail_imap_headers(&a->im, &uids[i], 1, got, &err), &err, &refused);
    }
    return end;
}

// The headers of uids, sorted, fetched and put, the newest page first when they are older than what is kept: known goes
// on with each page. Those who wrote them are remembered, to be offered when he writes.
static enum tmail_fetch_end mail_headers(struct tmail_fetch_account *a, struct tmail_fetch_folder *f,
                                         const uint32_t *uids, size_t n, bool older, bool reaches) {
    for (size_t at = 0; at < n && !tmail_fetch_ended(a);) {
        size_t some = n - at < MAIL_PAGE ? n - at : MAIL_PAGE;
        const uint32_t *page = older ? &uids[n - at - some] : &uids[at];
        struct tmail_headers got = {0};
        struct tmail_err err;
        if (mail_page(a, page, some, &got) == tmail_fetch_lost) {
            tmail_headers_drop(&got);
            return tmail_fetch_lost;
        }
        f->left_out = f->left_out || got.told < some;
        struct tmail_known reach = f->known;
        reach.low = older || reach.low == 0 ? page[0] : reach.low;
        reach.high = older ? reach.high : page[some - 1];
        enum status st = mail_put(a, buf_str(&f->name), got.items, nullptr, got.len, reaches ? &reach : nullptr);
        struct tmail_addr senders[MAIL_PAGE];
        for (size_t i = 0; st == status_ok && !older && i < got.len; i += 100) {
            size_t many = 0;
            while (many < 100 && i + many < got.len) {
                senders[many] = got.items[i + many].summary.from;
                many++;
            }
            st = tmail_store_remember(&a->store, senders, many, false, tmail_fetch_now(), &err);
        }
        tmail_headers_drop(&got);
        if (st != status_ok) {
            return tmail_fetch_home;
        }
        f->known = reaches ? reach : f->known;
        at += some;
        if (older && mail_called(a)) {
            break;
        }
    }
    return tmail_fetch_more;
}

static void mail_archive_again(struct tmail_fetch_folder *f, bool all) {
    f->archived = false;
    f->archive_below = 0;
    f->archive_done = all ? 0 : f->archive_done;
}

// What came after the newest kept; or, of a folder never looked at, its newest.
static enum tmail_fetch_end mail_new(struct tmail_fetch_account *a, struct tmail_fetch_folder *f, uint32_t exists) {
    struct tmail_u32s uids = {0};
    struct tmail_err err;
    enum status s = status_ok;
    uint32_t first = tmail_fetch_paces_of(a)->first;
    if (exists > 0 && f->known.high == 0) {
        s = tmail_imap_uids_at(&a->im, exists > first ? exists - first + 1 : 1, exists, &uids, &err);
    } else if (exists > 0 && f->known.high < UINT32_MAX) {
        struct buf criteria;
        buf_init(&criteria, alloc_heap());
        buf_format(&criteria, "UID %u:*", (unsigned)(f->known.high + 1));
        s = tmail_imap_search(&a->im, buf_str(&criteria), &uids, &err);
        buf_drop(&criteria);
    }
    // "n:*" gives the newest too when it is older than n.
    size_t kept = 0;
    for (size_t i = 0; i < uids.len; i++) {
        if (uids.items[i] > f->known.high) {
            uids.items[kept++] = uids.items[i];
        }
    }
    uids.len = kept;
    enum tmail_fetch_end end = s != status_ok ? tmail_fetch_lost : tmail_fetch_more;
    if (end == tmail_fetch_more && uids.len > 0) {
        end = mail_headers(a, f, uids.items, uids.len, false, true);
        mail_archive_again(f, false);
    }
    tmail_u32s_drop(&uids);
    return end;
}

static int mail_by_uid(const void *x, const void *y) {
    uint32_t a = ((const struct tmail_uid_flags *)x)->uid, b = ((const struct tmail_uid_flags *)y)->uid;
    return (a > b) - (a < b);
}

static bool mail_same_flags(const struct tmail_rec_checked_flags *r, const struct tmail_flags *f) {
    struct buf tags;
    buf_init(&tags, alloc_heap());
    tmail_tags_to_stored(&f->tags, &tags);
    bool same = r->seen == f->seen && r->flagged == f->flagged && r->answered == f->answered && r->draft == f->draft &&
                str_eq(r->tags, buf_str(&tags));
    buf_drop(&tags);
    return same;
}

// The messages kept, rows, beside the server's of the same UIDs, there: the flags that differ put, those gone removed,
// and those the database lacks fetched.
static enum tmail_fetch_end mail_compared(struct tmail_fetch_account *a, struct tmail_fetch_folder *f,
                                          const struct tmail_rec_checked_flags_list *rows,
                                          struct tmail_uid_flags_list *there) {
    struct tmail_u32s gone = {0}, lacking = {0};
    if (there->len > 0) {
        qsort(there->items, there->len, sizeof there->items[0], mail_by_uid);
    }
    size_t differ = 0; // those of there that do, moved to its start
    size_t i = 0, k = 0;
    while (i < rows->len || k < there->len) {
        if (k == there->len || (i < rows->len && rows->items[i].uid < there->items[k].uid)) {
            *DECL_PUSH(gone, alloc_heap()) = rows->items[i++].uid;
        } else if (i == rows->len || there->items[k].uid < rows->items[i].uid) {
            *DECL_PUSH(lacking, alloc_heap()) = there->items[k++].uid;
        } else {
            if (!mail_same_flags(&rows->items[i], &there->items[k].flags)) {
                struct tmail_uid_flags one = there->items[k];
                there->items[k] = there->items[differ];
                there->items[differ++] = one;
            }
            i++;
            k++;
        }
    }
    enum status st = differ > 0 ? mail_put(a, buf_str(&f->name), nullptr, there->items, differ, nullptr) : status_ok;
    st = st == status_ok ? tmail_fetch_gone(a, buf_str(&f->name), gone.items, gone.len) : st;
    enum tmail_fetch_end end = st == status_ok ? tmail_fetch_more : tmail_fetch_home;
    if (end == tmail_fetch_more && lacking.len > 0) {
        end = mail_headers(a, f, lacking.items, lacking.len, false, false);
        mail_archive_again(f, true);
    }
    tmail_u32s_drop(&gone);
    tmail_u32s_drop(&lacking);
    return end;
}

static enum tmail_fetch_end mail_changed(struct tmail_fetch_account *a, struct tmail_fetch_folder *f, uint32_t low,
                                         uint32_t high) {
    enum tmail_fetch_end end = tmail_fetch_more;
    while (end == tmail_fetch_more && low != 0 && low <= high && !tmail_fetch_ended(a)) {
        struct mail_asking q;
        mail_begin(&q);
        struct tmail_rec_checked_answer got = {};
        const struct tmail_rec_checked_ask ask = {.account = buf_str(&a->id), .folder = buf_str(&f->name), .low = low};
        struct tmail_uid_flags_list there = {0};
        struct tmail_err err;
        if (tmail_fetch_ask(a, &tmail_rec_checked_call, q.a, &ask, &got) != status_ok) {
            end = tmail_fetch_home;
        } else {
            uint32_t to = got.next != 0 && got.next <= high ? got.next - 1 : high;
            // What came while this looks is above high: the next look's.
            while (got.flags.len > 0 && got.flags.items[got.flags.len - 1].uid > to) {
                got.flags.len--;
            }
            end = tmail_imap_flags(&a->im, low, to, &there, &err) == status_ok
                      ? mail_compared(a, f, &got.flags, &there)
                      : tmail_fetch_lost;
            low = got.next;
        }
        tmail_uid_flags_list_drop(&there);
        mail_end(&q);
    }
    return end;
}

// The folder opened, under the UIDVALIDITY it is known by; else what is kept of it goes: its UIDs mean other messages. at
// has the numbers the server gave with it.
static enum tmail_fetch_end mail_open(struct tmail_fetch_account *a, struct tmail_fetch_folder *f,
                                      struct tmail_imap_selected *at) {
    struct tmail_err err;
    if (tmail_imap_select(&a->im, buf_str(&f->name), at, &err) != status_ok) {
        *at = (struct tmail_imap_selected){0};
        return tmail_fetch_failed(&err) == tmail_fetch_lost ? tmail_fetch_lost : tmail_fetch_idle;
    }
    tmail_imap_selected_drop(at); // its keywords, not its numbers
    if (f->known.uidvalidity == at->uidvalidity) {
        return tmail_fetch_more;
    }
    const struct tmail_known none = {.uidvalidity = at->uidvalidity};
    if ((f->known.uidvalidity != 0 && mail_all_gone(a, buf_str(&f->name)) != status_ok) ||
        mail_put(a, buf_str(&f->name), nullptr, nullptr, 0, &none) != status_ok) {
        return tmail_fetch_home;
    }
    f->known = none;
    f->looked = 0;
    mail_archive_again(f, true);
    return tmail_fetch_more;
}

enum tmail_fetch_end tmail_fetch_check(struct tmail_fetch_account *a, struct tmail_fetch_folder *f, bool all) {
    struct tmail_imap_selected at;
    enum tmail_fetch_end end = mail_open(a, f, &at);
    if (end != tmail_fetch_more) {
        return end == tmail_fetch_idle ? tmail_fetch_more
                                       : end; // the server doesn't open it: looked at again at its time
    }
    // The whole look trusts no such number: were one wrong, what it hid is found within the hour.
    if (!all && f->looked != 0 && f->looked == at.modseq && f->looked_exists == at.exists && f->looked_next == at.uidnext) {
        return tmail_fetch_more;
    }
    f->looked = 0;
    f->left_out = false;
    const int64_t began = tmail_fetch_now();
    const uint32_t exists = at.exists, low = f->known.low, high = f->known.high;
    end = mail_new(a, f, exists);
    if (end == tmail_fetch_more && high > 0) {
        end = mail_changed(a, f, all || high - low < MAIL_NEWEST ? low : high - MAIL_NEWEST, high);
    }
    struct tmail_u32s unseen = {0};
    struct tmail_err err;
    if (end == tmail_fetch_more && tmail_imap_search(&a->im, STR("UNSEEN"), &unseen, &err) != status_ok) {
        end = tmail_fetch_failed(&err);
    }
    // A look cut short by the account's end has seen nothing.
    if (end == tmail_fetch_more && !tmail_fetch_ended(a)) {
        const uint64_t looked = f->left_out ? 0 : at.modseq; // the next look finds the one left out
        f->whole_at = all ? began : f->whole_at;
        const struct tmail_rec_set_looked_ask saw = {.account = buf_str(&a->id),
                                                     .folder = buf_str(&f->name),
                                                     .uidvalidity = f->known.uidvalidity,
                                                     .unread = (uint32_t)unseen.len,
                                                     .total = exists,
                                                     .looked = looked,
                                                     .looked_exists = at.exists,
                                                     .looked_next = at.uidnext,
                                                     .whole_at = f->whole_at};
        end = tmail_fetch_ask(a, &tmail_rec_set_looked_call, alloc_heap(), &saw,
                              &(struct tmail_rec_set_looked_answer){}) == status_ok
                  ? tmail_fetch_more
                  : tmail_fetch_home;
        f->looked = end == tmail_fetch_more ? looked : 0;
        f->looked_exists = at.exists;
        f->looked_next = at.uidnext;
    }
    tmail_u32s_drop(&unseen);
    return end;
}

// ---- the older ones

enum tmail_fetch_end tmail_fetch_older(struct tmail_fetch_account *a) {
    struct tmail_fetch_folder *f = nullptr;
    for (size_t i = 0; i < a->folders.len && f == nullptr; i++) {
        f = a->folders.items[i].known.low > 1 ? &a->folders.items[i] : nullptr;
    }
    if (f == nullptr) {
        return tmail_fetch_idle;
    }
    struct tmail_imap_selected at;
    enum tmail_fetch_end end = mail_open(a, f, &at);
    if (end != tmail_fetch_more || f->known.low <= 1) {
        f->known.low =
            end == tmail_fetch_idle ? 1 : f->known.low; // the server doesn't open it now: asked again another time
        return end == tmail_fetch_idle ? tmail_fetch_more : end;
    }
    struct tmail_u32s uids = {0};
    struct tmail_err err;
    struct buf criteria;
    buf_init(&criteria, alloc_heap());
    buf_format(&criteria, "UID 1:%u", (unsigned)(f->known.low - 1));
    enum status s = tmail_imap_search(&a->im, buf_str(&criteria), &uids, &err);
    buf_drop(&criteria);
    while (uids.len > 0 && uids.items[uids.len - 1] >= f->known.low) {
        uids.len--;
    }
    end = s == status_ok ? tmail_fetch_more : tmail_fetch_lost;
    if (end == tmail_fetch_more && uids.len > 0) {
        size_t skip = uids.len > MAIL_OLDER ? uids.len - MAIL_OLDER : 0;
        end = mail_headers(a, f, &uids.items[skip], uids.len - skip, true, true);
        mail_archive_again(f, true);
    }
    if (end == tmail_fetch_more && (uids.len == 0 || f->known.low == uids.items[0]) && f->known.low > 1) {
        struct tmail_known reach = f->known;
        reach.low = 1;
        end = mail_put(a, buf_str(&f->name), nullptr, nullptr, 0, &reach) == status_ok ? tmail_fetch_more
                                                                                       : tmail_fetch_home;
        f->known = end == tmail_fetch_more ? reach : f->known;
    }
    tmail_u32s_drop(&uids);
    return end;
}

// ---- the archive

// m, whose body is raw, kept in the archive under number (0: a new one).
STATUS static enum status mail_keep(struct tmail_fetch_account *a, struct tmail_rec_message *m, uint32_t uidvalidity,
                                    str raw, uint32_t number) {
    str account = buf_str(&a->id), archive = STR(TMAIL_ARCHIVE_FOLDER);
    struct mail_asking q;
    mail_begin(&q);
    struct tmail_rec_next_uid_answer next = {.uid = number};
    enum status st = number != 0 ? status_ok
                                 : tmail_fetch_ask(a, &tmail_rec_next_uid_call, q.a,
                                                   &(struct tmail_rec_next_uid_ask){account, archive}, &next);
    struct tmail_rec_archived made_of = {};
    struct tmail_rec_body body = {};
    if (st == status_ok) {
        struct buf key;
        struct tmail_err err;
        buf_init(&key, q.a);
        tmail_key(&key, account, &archive, &next.uid);
        st = tmail_store_parts(&a->store, buf_str(&key), raw, &body, &err);
        struct tmail_archive_made made;
        tmail_archive_made_init(&made, alloc_heap());
        tmail_archive_make(raw, &made);
        tmail_archived_of(&made, q.a, &made_of);
        tmail_archive_made_drop(&made);
        made_of.body = &body;
    }
    const struct tmail_rec_keep_archived_ask ask = {.account = account,
                                                    .number = next.uid,
                                                    .message = m,
                                                    .uidvalidity = uidvalidity,
                                                    .at = tmail_fetch_now(),
                                                    .archived = &made_of};
    st = st == status_ok
             ? tmail_fetch_ask(a, &tmail_rec_keep_archived_call, q.a, &ask, &(struct tmail_rec_keep_archived_answer){})
             : st;
    mail_end(&q);
    return st;
}

// The messages of f under uids, which the archive has under numbers, placed there, in one change.
STATUS static enum status mail_place(struct tmail_fetch_account *a, const struct tmail_fetch_folder *f,
                                     struct lang_u32s uids, struct lang_u32s numbers) {
    const struct tmail_rec_place_archived_ask ask = {.account = buf_str(&a->id),
                                                     .folder = buf_str(&f->name),
                                                     .uidvalidity = f->known.uidvalidity,
                                                     .at = tmail_fetch_now(),
                                                     .uids = uids,
                                                     .numbers = numbers};
    return tmail_fetch_ask(a, &tmail_rec_place_archived_call, alloc_heap(), &ask,
                           &(struct tmail_rec_place_archived_answer){});
}

STATUS static enum status mail_pass(struct tmail_fetch_account *a, str folder, const struct tmail_u32s *uids,
                                    uint32_t why) {
    const struct tmail_rec_pass_archive_ask ask = {
        .account = buf_str(&a->id), .folder = folder, .uids = {uids->items, uids->len}, .passed = why};
    return uids->len == 0 ? status_ok
                          : tmail_fetch_ask(a, &tmail_rec_pass_archive_call, alloc_heap(), &ask,
                                            &(struct tmail_rec_pass_archive_answer){});
}

STATUS static enum status mail_known(struct tmail_fetch_account *a, struct allocator *arena,
                                     const struct tmail_rec_message *m, size_t n,
                                     struct tmail_rec_in_archive_answer *out) {
    struct tmail_rec_in_archive_ask ask = {.account = buf_str(&a->id)};
    for (size_t i = 0; i < n; i++) {
        *(struct tmail_rec_likeness *)lang_list_push(arena, &tmail_rec_likeness_desc, &ask.messages) =
            (struct tmail_rec_likeness){.message_id = m[i].message_id, .size = m[i].size};
    }
    return tmail_fetch_ask(a, &tmail_rec_in_archive_call, arena, &ask, out);
}

// Bytes about to be downloaded counted before the first comes, so not even a message that ends ix each time it does is
// fetched for ever; or, when they are more than may come today, the archive waits for tomorrow.
static enum tmail_fetch_end mail_spend(struct tmail_fetch_account *a, uint64_t bytes) {
    if (tmail_fetch_counted(a) + bytes > tmail_fetch_paces_of(a)->day_bytes) {
        a->archive_at = tmail_fetch_day_over();
        return tmail_fetch_idle;
    }
    return tmail_fetch_count(a, bytes);
}

// One message downloaded whole into the archive.
static enum tmail_fetch_end mail_download(struct tmail_fetch_account *a, struct tmail_fetch_folder *f,
                                          struct tmail_rec_message *m, uint32_t number) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    bool found = false;
    struct tmail_err err;
    enum tmail_fetch_end end = tmail_fetch_more;
    if (tmail_imap_body(&a->im, m->uid, &raw, &found, &err) != status_ok) {
        end = tmail_fetch_failed(&err);
        uint32_t uid = m->uid;
        const struct tmail_u32s one = {.items = &uid, .len = 1};
        if (end == tmail_fetch_more && mail_pass(a, buf_str(&f->name), &one, TMAIL_PASSED_REFUSED) != status_ok) {
            end = tmail_fetch_home;
        }
    } else if (found) {
        end = mail_keep(a, m, f->known.uidvalidity, buf_str(&raw), number) == status_ok ? tmail_fetch_more
                                                                                        : tmail_fetch_home;
    }
    buf_drop(&raw);
    return end;
}

// Which of uids are bulk mail, asked for as a page of headers is: one the server refuses isn't among them, and its
// download is refused as well.
static enum tmail_fetch_end mail_bulk(struct tmail_fetch_account *a, const struct tmail_u32s *uids,
                                      struct tmail_u32s *bulk) {
    struct tmail_err err;
    if (tmail_imap_bulk(&a->im, uids->items, uids->len, bulk, &err) == status_ok) {
        return tmail_fetch_more;
    }
    enum tmail_fetch_end end = tmail_fetch_failed(&err);
    size_t refused = 0;
    struct tmail_u32s one = {0};
    bulk->len = 0;
    for (size_t i = 0; end == tmail_fetch_more && i < uids->len; i++) {
        end = mail_alone(a, tmail_imap_bulk(&a->im, &uids->items[i], 1, &one, &err), &err, &refused);
        if (end == tmail_fetch_more && one.len > 0) {
            *DECL_PUSH(*bulk, alloc_heap()) = uids->items[i];
        }
    }
    tmail_u32s_drop(&one);
    return end;
}

// Of the messages in got, those the archive knows are placed, the bulk ones left out, and the others downloaded, as far
// as one step goes; *through says how far it came.
static enum tmail_fetch_end mail_archive_some(struct tmail_fetch_account *a, struct tmail_fetch_folder *f,
                                              struct allocator *arena, struct tmail_rec_message_list *got,
                                              uint32_t *through) {
    struct tmail_rec_in_archive_answer known = {};
    if (mail_known(a, arena, got->items, got->len, &known) != status_ok || known.found.len != got->len) {
        return tmail_fetch_home;
    }
    struct tmail_imap_selected at;
    enum tmail_fetch_end end = mail_open(a, f, &at);
    if (end == tmail_fetch_idle) {
        f->archive_below = 0;
        f->archived = true; // the server doesn't open it now: another time
        return tmail_fetch_more;
    }
    if (end != tmail_fetch_more || f->known.high == 0) {
        return end; // made again on the server: it begins anew
    }
    struct tmail_u32s ask = {.a = arena}, bulk = {0};
    for (size_t i = 0; i < got->len; i++) {
        if (!known.found.items[i].here) {
            *DECL_PUSH(ask, arena) = got->items[i].uid;
        }
    }
    // Sorted from the oldest, as a set of UIDs is written.
    for (size_t i = 0; i < ask.len / 2; i++) {
        uint32_t one = ask.items[i];
        ask.items[i] = ask.items[ask.len - 1 - i];
        ask.items[ask.len - 1 - i] = one;
    }
    if (!TMAIL_ARCHIVE_BULK && ask.len > 0 && mail_bulk(a, &ask, &bulk) == tmail_fetch_lost) {
        tmail_u32s_drop(&bulk);
        return tmail_fetch_lost;
    }
    end = mail_pass(a, buf_str(&f->name), &bulk, TMAIL_PASSED_BULK) == status_ok ? tmail_fetch_more : tmail_fetch_home;
    // The step's downloads, paid for before the first.
    uint64_t bytes = 0;
    size_t take = 0;
    for (; take < got->len && bytes < MAIL_ARCHIVE_BYTES; take++) {
        bool down = !known.found.items[take].here && !tmail_u32s_has(&bulk, got->items[take].uid);
        bytes += down ? got->items[take].size : 0;
    }
    end = end == tmail_fetch_more && bytes > 0 ? mail_spend(a, bytes) : end;
    bytes = end == tmail_fetch_more ? bytes : 0; // from here on: paid for, and not begun
    struct lang_u32s uids = {.items = ALLOC(arena, uint32_t, MAIL_PLACED)};
    struct lang_u32s numbers = {.items = ALLOC(arena, uint32_t, MAIL_PLACED)};
    for (size_t i = 0; end == tmail_fetch_more && i < take && !tmail_fetch_ended(a);) {
        // Those the archive has, up to the next it lacks; or that one.
        for (uids.len = 0; i < take && uids.len < MAIL_PLACED; i++) {
            const struct tmail_rec_archive *in = &known.found.items[i];
            if (in->here) {
                uids.items[uids.len++] = got->items[i].uid;
                numbers.items[uids.len - 1] = in->number;
            } else if (!tmail_u32s_has(&bulk, got->items[i].uid)) {
                break;
            }
        }
        numbers.len = uids.len;
        if (uids.len > 0) {
            end = mail_place(a, f, uids, numbers) == status_ok ? tmail_fetch_more : tmail_fetch_home;
        } else if (i < take) {
            bytes -= got->items[i].size;
            end = mail_download(a, f, &got->items[i], known.found.items[i].number);
            i++;
        }
        *through = end == tmail_fetch_more ? got->items[i - 1].uid : *through;
        // THROW-AWAY, never to land: the inbox's wait says a change just after the step's first letter.
        if (uids.len == 0 && !a->proof_called) {
            a->proof_called = true;
            platform_mutex_lock(&a->lock);
            a->changed = true;
            platform_mutex_unlock(&a->lock);
        }
        if (mail_called(a)) {
            break;
        }
    }
    // Called away, it gives back what it didn't come to, or that would be paid for again. Not after a failure: a message
    // that ends the connection each time is tried until the day's bytes are paid, not for ever.
    if (end == tmail_fetch_more) {
        tmail_fetch_count_left(a, bytes);
    }
    tmail_u32s_drop(&bulk);
    return end;
}

// What the archive has twice since 2026-12-25, once again (calls.proto's FoldArchive): once a run, all else being done.
static void mail_fold(struct tmail_fetch_account *a) {
    struct tmail_rec_fold_archive_answer got = {};
    a->folded = true;
    if (tmail_fetch_ask(a, &tmail_rec_fold_archive_call, alloc_heap(),
                        &(struct tmail_rec_fold_archive_ask){.account = buf_str(&a->id)}, &got) == status_ok &&
        got.folded > 0) {
        struct buf n;
        buf_init(&n, alloc_heap());
        buf_format(&n, "%u", (unsigned)got.folded);
        platform_log_fields(logline_level_info, STR("letters the archive had twice are in it once again"),
                            &(struct platform_log_field){STR("letters"), buf_str(&n), true}, 1);
        buf_drop(&n);
    }
}

enum tmail_fetch_end tmail_fetch_archive(struct tmail_fetch_account *a) {
    struct tmail_fetch_folder *f = nullptr;
    for (size_t i = 0; i < a->folders.len && f == nullptr; i++) {
        f = a->folders.items[i].archived || a->folders.items[i].known.high == 0 ? nullptr : &a->folders.items[i];
    }
    if (f == nullptr) {
        if (!a->folded) {
            mail_fold(a);
        }
        return tmail_fetch_idle;
    }
    if (f->archive_below == 0) {
        f->archive_top = f->known.high;
        f->archive_below = UINT32_MAX;
    }
    struct mail_asking q;
    mail_begin(&q);
    const struct tmail_rec_checked_ask ask = {.account = buf_str(&a->id),
                                              .folder = buf_str(&f->name),
                                              .to_archive_below = f->archive_below,
                                              .most = MAIL_ARCHIVE_STEP,
                                              .bulk_too = TMAIL_ARCHIVE_BULK};
    struct tmail_rec_checked_answer got = {};
    enum tmail_fetch_end end =
        tmail_fetch_ask(a, &tmail_rec_checked_call, q.a, &ask, &got) == status_ok ? tmail_fetch_more : tmail_fetch_home;
    // An earlier way has been through what is older.
    bool last = got.next <= f->archive_done + 1;
    while (got.messages.len > 0 && got.messages.items[got.messages.len - 1].uid <= f->archive_done) {
        got.messages.len--;
    }
    uint32_t next = got.next;
    if (end == tmail_fetch_more && got.messages.len > 0) {
        uint32_t through = f->archive_below;
        uint32_t end_uid = got.messages.items[got.messages.len - 1].uid;
        end = mail_archive_some(a, f, q.a, &got.messages, &through);
        last = last && through == end_uid;
        next = through == end_uid ? next : through;
    }
    if (end == tmail_fetch_more && f->archive_below != 0) {
        f->archived = last;
        f->archive_done = last ? f->archive_top : f->archive_done;
        f->archive_below = last ? 0 : next;
    }
    mail_end(&q);
    return end;
}

// ---- one opened before it is here

enum tmail_fetch_end tmail_fetch_body(struct tmail_fetch_account *a, str folder, uint32_t uidvalidity, uint32_t uid,
                                      struct buf *why) {
    struct tmail_fetch_folder *f = tmail_fetch_folder(a, folder);
    str account = buf_str(&a->id);
    struct mail_asking q;
    mail_begin(&q);
    struct tmail_rec_header_answer got = {};
    struct tmail_rec_in_archive_answer known = {};
    struct buf raw;
    buf_init(&raw, alloc_heap());
    struct tmail_err err;
    struct tmail_imap_selected at;
    bool found = false;
    enum tmail_fetch_end end = tmail_fetch_more;
    if (tmail_fetch_ask(a, &tmail_rec_header_call, q.a,
                        &(struct tmail_rec_header_ask){.account = account, .folder = folder, .uid = uid},
                        &got) != status_ok) {
        end = tmail_fetch_home;
    } else if (f == nullptr || !got.found || got.message == nullptr || got.message->kept_as != 0) {
        // It has gone since, or come.
    } else if ((end = mail_open(a, f, &at)) != tmail_fetch_more) {
        end = end == tmail_fetch_idle ? tmail_fetch_more : end;
        buf_put(why, end == tmail_fetch_more ? STR("the server doesn't open its folder") : STR(""));
    } else if (uidvalidity != 0 && uidvalidity != f->known.uidvalidity) {
        // Its row went with the folder's.
    } else if (tmail_imap_body(&a->im, uid, &raw, &found, &err) != status_ok) {
        end = tmail_fetch_failed(&err);
        if (end == tmail_fetch_more) {
            tmail_one_line(tmail_err_text(&err), 300, why);
        }
    } else if (!found) {
        f->looked = 0;
        end = tmail_fetch_gone(a, folder, &uid, 1) == status_ok ? tmail_fetch_more : tmail_fetch_home;
    } else if (TMAIL_ARCHIVE_BULK || !tmail_bulk(buf_str(&raw))) {
        enum status st = mail_known(a, q.a, got.message, 1, &known);
        st = known.found.len == 1 ? st : status_failed;
        if (st == status_ok && known.found.items[0].here) {
            st = mail_place(a, f, (struct lang_u32s){&uid, 1}, (struct lang_u32s){&known.found.items[0].number, 1});
        } else if (st == status_ok) {
            st = mail_keep(a, got.message, f->known.uidvalidity, buf_str(&raw), known.found.items[0].number);
        }
        end = st == status_ok ? tmail_fetch_more : tmail_fetch_home;
    } else {
        struct buf preview;
        buf_init(&preview, alloc_heap());
        tmail_preview_of(buf_str(&raw), &preview);
        end = tmail_store_keep_body(&a->store, account, folder, uid, buf_str(&raw), &err) == status_ok &&
                      tmail_store_set_preview(&a->store, account, folder, uid, buf_str(&preview), &err) == status_ok
                  ? tmail_fetch_more
                  : tmail_fetch_home;
        buf_drop(&preview);
    }
    buf_drop(&raw);
    mail_end(&q);
    return end;
}
