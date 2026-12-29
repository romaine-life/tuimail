// The list and the reader, and changing mail (app.rs: reload, open_place, open_selected, render,
// set_flag, tags, the changes kept and undone, moves and deletes).
#include "app.h"
#include "split.h"

#include <stdlib.h>

#include "platform/core.h"

#include "tuimail/calls.h"

static void list_put(struct buf *dst, const struct buf *src) {
    buf_put(dst, buf_str(src));
}

static int64_t unix_now(void) {
    return platform_unix_ms() / 1000;
}

// --- Names --------------------------------------------------------------------------------------

void tmail_app_account_name(const struct tmail_app *app, size_t i, struct buf *out) {
    if (i >= app->accounts.len) {
        return;
    }
    struct buf name;
    buf_init(&name, app->a);
    tmail_account_shown_name(&app->accounts.items[i].account, &name);
    bool shared = false;
    struct buf other;
    buf_init(&other, app->a);
    for (size_t j = 0; j < app->accounts.len && !shared; j++) {
        if (j == i) {
            continue;
        }
        buf_clear(&other);
        tmail_account_shown_name(&app->accounts.items[j].account, &other);
        shared = str_eq(buf_str(&other), buf_str(&name));
    }
    if (shared) {
        tmail_one_line(buf_str(&app->accounts.items[i].account.email), 60, out);
    } else {
        list_put(out, &name);
    }
    buf_drop(&other);
    buf_drop(&name);
}

void tmail_app_account_tag(const struct tmail_app *app, size_t i, struct buf *out) {
    if (i >= app->accounts.len) {
        return;
    }
    struct buf name;
    buf_init(&name, app->a);
    tmail_account_short_name(&app->accounts.items[i].account, &name);
    bool shared = false;
    struct buf other;
    buf_init(&other, app->a);
    for (size_t j = 0; j < app->accounts.len && !shared; j++) {
        if (j == i) {
            continue;
        }
        buf_clear(&other);
        tmail_account_short_name(&app->accounts.items[j].account, &other);
        shared = str_eq(buf_str(&other), buf_str(&name));
    }
    if (shared) {
        tmail_app_account_name(app, i, out);
    } else {
        list_put(out, &name);
    }
    buf_drop(&other);
    buf_drop(&name);
}

static const struct tmail_folder *folder_named(const struct tmail_app *app, size_t i, str folder) {
    if (i >= app->accounts.len) {
        return nullptr;
    }
    const struct tmail_folders *folders = &app->accounts.items[i].folders;
    for (size_t k = 0; k < folders->len; k++) {
        if (str_eq(buf_str(&folders->items[k].name), folder)) {
            return &folders->items[k];
        }
    }
    return nullptr;
}

void tmail_app_folder_name(const struct tmail_app *app, size_t i, str folder, struct buf *out) {
    const struct tmail_folder *f = folder_named(app, i, folder);
    if (f != nullptr) {
        tmail_folder_label(f, out);
        return;
    }
    struct buf decoded;
    buf_init(&decoded, app->a);
    if (!tmail_utf7_decode(folder, &decoded)) {
        buf_clear(&decoded);
        buf_put(&decoded, folder);
    }
    tmail_one_line(buf_str(&decoded), 60, out);
    buf_drop(&decoded);
}

// --- The list -------------------------------------------------------------------------------------

static bool item_is(const struct tmail_item *it, const struct tmail_key *k) {
    return it->account == k->account && it->message.uid == k->uid &&
           str_eq(buf_str(&it->message.folder), buf_str(&k->folder));
}

static int newest_first(const void *x, const void *y) {
    int64_t a = ((const struct tmail_item *)x)->message.summary.date;
    int64_t b = ((const struct tmail_item *)y)->message.summary.date;
    return (a < b) - (a > b);
}

enum status tmail_app_list_read(struct tmail_store *store, str id, const str *folder, const str *search, size_t most,
                                struct tmail_messages *found, struct allocator *a, struct tmail_err *err) {
    if (search != nullptr) {
        return tmail_store_search(store, id, folder, *search, most, found, a, err);
    }
    return folder == nullptr ? status_ok : tmail_store_messages(store, id, *folder, most, found, a, err);
}

// found's messages, moved to the list.
static void list_add(struct tmail_app *app, size_t i, struct tmail_messages *found) {
    for (size_t k = 0; k < found->len; k++) {
        struct tmail_item *it = DECL_PUSH(app->items, app->a);
        it->account = i;
        it->message = found->items[k]; // moved
        buf_init(&it->tree, app->a);
    }
    found->len = 0;
}

// The rows of a long folder that are read before it is shown.
#define LIST_FIRST ((size_t)500)

// Those of account i that before had past last, moved to the list. before keeps the others.
static void list_older(struct tmail_app *app, size_t i, const struct tmail_message *last, struct tmail_items *before) {
    size_t kept = 0;
    for (size_t k = 0; k < before->len; k++) {
        struct tmail_item *it = &before->items[k];
        const int64_t date = it->message.summary.date;
        const bool older = it->account == i && (date < last->summary.date || (date == last->summary.date && it->message.uid < last->uid));
        *(older ? DECL_PUSH(app->items, app->a) : &before->items[kept++]) = *it;
    }
    before->len = kept;
}

static void list_not_read(struct tmail_app *app, const struct tmail_err *err) {
    app->list_failed = true;
    buf_clear(&app->list_why);
    tmail_one_line(tmail_err_text(err), 300, &app->list_why);
}

// Adds what one account's search or folder holds to the list, as given has it or as it is asked for now; why it couldn't
// be asked, in list_why. With before, the first rows alone are read: the older ones are those before had, until the rest comes.
static void reload_from(struct tmail_app *app, size_t i, const str *folder, struct tmail_home_ask *given, struct tmail_items *before) {
    struct tmail_messages asked = {0};
    struct tmail_messages *found = given != nullptr ? tmail_home_found(given, i) : &asked;
    struct tmail_err err;
    str search = buf_str(&app->search);
    if (given != nullptr || tmail_app_list_read(&app->store, buf_str(&app->accounts.items[i].id), folder,
                                                app->has_search ? &search : nullptr, before != nullptr ? LIST_FIRST : TMAIL_MAX_LISTED,
                                                found, app->a, &err) == status_ok) {
        if (before != nullptr && found->len == LIST_FIRST) {
            app->list_part = true;
            list_older(app, i, &found->items[found->len - 1], before);
        }
        list_add(app, i, found);
    } else {
        list_not_read(app, &err);
    }
    tmail_messages_drop(&asked);
}

// Those the servers found that aren't listed: the words are further on in their text.
static void reload_searched(struct tmail_app *app) {
    size_t listed = app->items.len;
    for (size_t i = 0; i < app->accounts.len && !app->list_failed; i++) {
        const struct tmail_app_searching *s = &app->accounts.items[i].searching;
        if (s->state != tmail_searching_found || s->uids.len == 0) {
            continue;
        }
        size_t many = 0;
        uint32_t *uids = ALLOC(app->a, uint32_t, s->uids.len);
        for (size_t k = 0; k < s->uids.len; k++) {
            const struct tmail_key key = {.account = i, .folder = s->folder, .uid = s->uids.items[k]};
            bool there = false;
            for (size_t j = 0; j < listed && !there; j++) {
                there = item_is(&app->items.items[j], &key);
            }
            if (!there) {
                uids[many++] = key.uid;
            }
        }
        struct tmail_messages found = {0};
        struct tmail_err err;
        if (many > 0 && tmail_store_messages_of(&app->store, buf_str(&app->accounts.items[i].id), buf_str(&s->folder),
                                                uids, many, &found, app->a, &err) != status_ok) {
            list_not_read(app, &err);
        }
        list_add(app, i, &found);
        tmail_messages_drop(&found);
        ALLOC_DROP(app->a, uids, s->uids.len);
    }
    if (app->items.len > listed) {
        qsort(app->items.items, app->items.len, sizeof app->items.items[0], newest_first);
    }
}

// In conversations (tmail_threads_arrange), each message numbered by its account and folder.
static void thread_items(struct tmail_app *app) {
    size_t n = app->items.len;
    struct tmail_thread_in *in = ALLOC(app->a, struct tmail_thread_in, n + 1);
    struct tmail_arrived *arrived = ALLOC(app->a, struct tmail_arrived, n + 1);
    size_t places = 0;
    for (size_t k = 0; k < n; k++) {
        const struct tmail_item *it = &app->items.items[k];
        const struct tmail_summary *s = &it->message.summary;
        in[k] = (struct tmail_thread_in){
            .message_id = buf_str(&s->message_id),
            .in_reply_to = buf_str(&s->in_reply_to),
            .references = buf_str(&s->references),
            .date = s->date,
            .subject = buf_str(&s->subject),
        };
        size_t place = places;
        for (size_t p = 0; p < k; p++) {
            const struct tmail_item *before = &app->items.items[p];
            if (before->account == it->account &&
                str_eq(buf_str(&before->message.folder), buf_str(&it->message.folder))) {
                place = arrived[p].place;
                break;
            }
        }
        if (place == places) {
            places++;
        }
        arrived[k] = (struct tmail_arrived){.place = place, .uid = it->message.uid};
    }
    struct tmail_placed_list order = {0};
    tmail_threads_arrange(in, n, arrived, n, &order);
    ALLOC_DROP(app->a, in, n + 1);
    ALLOC_DROP(app->a, arrived, n + 1);
    struct tmail_items items = {0};
    bool *taken = ALLOC_ZEROED(app->a, bool, n + 1);
    for (size_t k = 0; k < order.len; k++) {
        struct tmail_placed *placed = &order.items[k];
        if (placed->index >= n || taken[placed->index]) {
            continue;
        }
        taken[placed->index] = true;
        struct tmail_item *it = DECL_PUSH(items, app->a);
        *it = app->items.items[placed->index];
        buf_clear(&it->tree);
        list_put(&it->tree, &placed->tree);
        it->same_subject = placed->same_subject;
    }
    for (size_t k = 0; k < n; k++) {
        if (!taken[k]) {
            tmail_item_drop(&app->items.items[k]);
        }
    }
    ALLOC_DROP(app->a, taken, n + 1);
    app->items.len = 0;
    tmail_items_drop(&app->items);
    app->items = items;
    tmail_placed_list_drop(&order);
}

void tmail_app_list_name(const struct tmail_app *app, struct buf *out) {
    if (app->has_search) {
        buf_put(out, STR("search "));
        list_put(out, &app->search);
        buf_put_byte(out, '\n');
    }
    if (app->place.all_inboxes) {
        buf_put(out, STR("all"));
    } else {
        buf_format(out, "%zu ", app->place.account);
        list_put(out, &app->place.folder);
    }
}

void tmail_app_reload(struct tmail_app *app) {
    if (!app->away) {
        tmail_app_list_show(app, nullptr);
    }
}

void tmail_app_list_show(struct tmail_app *app, struct tmail_home_ask *given) {
    // The cursor stays on its message, except at the top with nothing open: it stays at the top,
    // on the newest mail.
    struct tmail_key current = {0};
    bool has_current = !(app->selected == 0 && app->reader == nullptr) && app->selected < app->items.len;
    if (has_current) {
        const struct tmail_item *it = &app->items.items[app->selected];
        current.account = it->account;
        current.uid = it->message.uid;
        buf_init(&current.folder, app->a);
        list_put(&current.folder, &it->message.folder);
    }
    struct tmail_items before = app->items;
    app->items = (struct tmail_items){0};
    app->list_failed = false;
    app->list_part = false;
    app->list_part_failed = false;
    app->list_turn++;
    struct buf name;
    buf_init(&name, app->a);
    tmail_app_list_name(app, &name);
    const bool same = str_eq(buf_str(&name), buf_str(&app->listed));
    // In a folder that has more than its first rows, the older ones listed already stay until the rest is read.
    struct tmail_items none = {0};
    struct tmail_items *const older = given != nullptr || app->has_search || !tmail_store_at_service(&app->store) ? nullptr : same ? &before : &none;
    app->older_came = false;
    if (app->place.all_inboxes) {
        for (size_t i = 0; i < app->accounts.len; i++) {
            str inbox = tmail_app_inbox(&app->accounts.items[i]);
            reload_from(app, i, &inbox, given, older);
        }
        // With no account the list is empty and has no array: qsort's isn't to be null.
        if (app->items.len > 1) {
            qsort(app->items.items, app->items.len, sizeof app->items.items[0], newest_first);
        }
    } else if (app->place.account < app->accounts.len) {
        str folder = buf_str(&app->place.folder);
        reload_from(app, app->place.account, app->has_search ? nullptr : &folder, given, older);
        if (app->list_part && app->items.len > 1) {
            qsort(app->items.items, app->items.len, sizeof app->items.items[0], newest_first);
        }
    }
    if (app->has_search && !app->list_failed) {
        reload_searched(app);
    }
    app->list_tried = platform_timer_ms();
    // The database couldn't be asked: what is listed of this place stays, rather than an empty list.
    const bool stays = app->list_failed && same;
    if (stays) {
        tmail_items_drop(&app->items);
        app->items = before;
    } else {
        tmail_items_drop(&before);
        buf_clear(&app->listed);
        if (!app->list_failed) {
            list_put(&app->listed, &name);
        }
    }
    buf_drop(&name);
    // In conversations; what a search finds stays newest first.
    if (!stays && app->settings.threads && !app->has_search && app->items.len > 0) {
        thread_items(app);
    }
    if (has_current) {
        for (size_t k = 0; k < app->items.len; k++) {
            if (item_is(&app->items.items[k], &current)) {
                app->selected = k;
                break;
            }
        }
        buf_drop(&current.folder);
    }
    if (app->selected >= app->items.len) {
        app->selected = app->items.len > 0 ? app->items.len - 1 : 0;
    }
    for (size_t k = app->marked.len; k-- > 0;) {
        const struct tmail_key *m = &app->marked.items[k];
        bool listed = false;
        for (size_t j = 0; j < app->items.len && !listed; j++) {
            listed = item_is(&app->items.items[j], m);
        }
        if (!listed) {
            (void)tmail_keys_take(&app->marked, m->account, buf_str(&m->folder), m->uid);
        }
    }
}

void tmail_app_open_place(struct tmail_app *app, struct tmail_app_place *place) {
    bool same = place->all_inboxes == app->place.all_inboxes &&
                (place->all_inboxes || (place->account == app->place.account &&
                                        str_eq(buf_str(&place->folder), buf_str(&app->place.folder))));
    tmail_app_place_set(app, place->all_inboxes, place->account, buf_str(&place->folder));
    buf_drop(&place->folder);
    tmail_app_search_end(app);
    if (!same) {
        app->selected = 0;
        app->list_scroll = 0;
        tmail_keys_clear(&app->marked);
    }
    tmail_app_reload(app);
    // The inbox is told of at once; another folder is looked at every few minutes, and now.
    if (!app->place.all_inboxes && app->place.account < app->accounts.len &&
        !str_eq(buf_str(&app->place.folder), tmail_app_inbox(&app->accounts.items[app->place.account]))) {
        tmail_app_check(app, app->place.account, buf_str(&app->place.folder));
    }
    tmail_app_follow_place(app);
}

const struct tmail_item *tmail_app_selected_item(const struct tmail_app *app) {
    return app->selected < app->items.len ? &app->items.items[app->selected] : nullptr;
}

void tmail_app_older_shown(struct tmail_app *app) {
    if (app->older_came && !app->has_search && app->selected + TMAIL_NEAR_END >= app->items.len &&
        app->items.len < TMAIL_MAX_LISTED) {
        tmail_app_reload(app);
    }
}

void tmail_app_select(struct tmail_app *app, size_t i) {
    size_t last = app->items.len > 0 ? app->items.len - 1 : 0;
    if (i > last) {
        i = last;
    }
    if (i != app->selected) {
        app->selected = i;
        app->moved_at = platform_timer_ms();
        app->has_moved_at = true;
    }
    tmail_app_older_shown(app);
}

bool tmail_app_preview_shown(const struct tmail_app *app) {
    return app->settings.preview && app->wide;
}

bool tmail_app_role_of(const struct tmail_app *app, size_t account, str folder, enum tmail_folder_role *role) {
    const struct tmail_folder *f = folder_named(app, account, folder);
    if (f == nullptr || f->role == tmail_folder_none) {
        return false;
    }
    *role = f->role;
    return true;
}

void tmail_app_open_selected(struct tmail_app *app, bool enter) {
    const struct tmail_item *item = tmail_app_selected_item(app);
    if (item == nullptr) {
        return;
    }
    // A draft opens in the composer.
    enum tmail_folder_role role = tmail_folder_none;
    if (enter && tmail_app_role_of(app, item->account, buf_str(&item->message.folder), &role) &&
        role == tmail_folder_drafts) {
        tmail_app_start_from(app, item->account, buf_str(&item->message.folder), item->message.uid,
                             tmail_pending_edit_draft);
        return;
    }
    struct tmail_app_reader *r = app->reader;
    // Open already; Enter downloads again one that failed.
    if (r != nullptr && r->account == item->account && r->uid == item->message.uid &&
        str_eq(buf_str(&r->folder), buf_str(&item->message.folder)) && !(enter && !r->has_raw && r->has_error)) {
        if (enter) {
            app->focus = tmail_focus_reader;
            tmail_app_mark_reader_read(app);
        }
        return;
    }
    tmail_app_reader_close(app);
    r = ALLOC_ZEROED(app->a, struct tmail_app_reader, 1);
    r->account = item->account;
    buf_init(&r->folder, app->a);
    list_put(&r->folder, &item->message.folder);
    r->uid = item->message.uid;
    tmail_app_message_copy(&r->message, &item->message, app->a);
    buf_init(&r->raw, app->a);
    buf_init(&r->error, app->a);
    uint64_t now = platform_timer_ms();
    r->opened_at = enter && now > TMAIL_PREVIEW_READ_AFTER ? now - TMAIL_PREVIEW_READ_AFTER : now;
    r->marked_read = item->message.flags.seen;
    app->reader = r;
    size_t account = item->account;
    struct tmail_err err;
    const enum tmail_body_at at = tmail_app_body(app, account, buf_str(&r->folder), r->uid, true, &r->raw, &err);
    r->has_raw = at == tmail_body_here;
    if (enter) {
        app->focus = tmail_focus_reader;
        tmail_app_mark_reader_read(app);
    }
    r = app->reader;
    if (r->has_raw) {
        tmail_app_render(app);
    } else if (at == tmail_body_unread) {
        buf_put(&r->error, STR(TMAIL_UNREAD_NOW));
        tmail_one_line(tmail_err_text(&err), 300, &r->error);
        r->has_error = true;
    } else if (at == tmail_body_coming) {
        return; // tmail_app_body_came
    } else if (app->demo) {
        buf_put(&r->error, STR("This message's text isn't on this computer"));
        r->has_error = true;
    } else if (!tmail_app_want_body(app, account, buf_str(&r->folder), r->uid)) {
        buf_put(&r->error, STR("This message's text isn't here, and couldn't be asked for"));
        r->has_error = true;
    }
}

void tmail_app_render(struct tmail_app *app) {
    uint16_t width = app->reader_width < 20 ? 20 : app->reader_width;
    app->renders++;
    uint64_t generation = app->renders;
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr || !r->has_raw) {
        return;
    }
    r->pending = generation;
    r->has_pending = true;
    bool plain = r->has_plain ? r->plain : app->settings.prefer_plain;
    // The C parses again from the bytes each time, on the job's thread: the Rust kept the parse
    // (ORD-362).
    tmail_app_start_render(app, generation, width, plain, buf_str(&r->raw));
}

void tmail_app_mark_reader_read(struct tmail_app *app) {
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr) {
        return;
    }
    r->marked_read = true;
    if (!app->settings.mark_read || r->message.flags.seen) {
        return;
    }
    struct tmail_key key = {.account = r->account, .uid = r->uid};
    buf_init(&key.folder, app->a);
    list_put(&key.folder, &r->folder);
    tmail_app_set_flag(app, &key, 1, tmail_flag_seen, true);
    buf_drop(&key.folder);
}

static int key_order(const void *x, const void *y) {
    const struct tmail_key *a = x;
    const struct tmail_key *b = y;
    if (a->account != b->account) {
        return a->account < b->account ? -1 : 1;
    }
    int c = str_compare(buf_str(&a->folder), buf_str(&b->folder));
    if (c != 0) {
        return c;
    }
    return (a->uid > b->uid) - (a->uid < b->uid);
}

void tmail_app_targets(const struct tmail_app *app, struct tmail_keys *out) {
    if (app->focus == tmail_focus_reader && app->reader != nullptr) {
        const struct tmail_app_reader *r = app->reader;
        tmail_keys_add(out, r->account, buf_str(&r->folder), r->uid, app->a);
        return;
    }
    if (app->marked.len > 0) {
        for (size_t k = 0; k < app->marked.len; k++) {
            const struct tmail_key *m = &app->marked.items[k];
            tmail_keys_add(out, m->account, buf_str(&m->folder), m->uid, app->a);
        }
        qsort(out->items, out->len, sizeof out->items[0], key_order);
        return;
    }
    const struct tmail_item *it = tmail_app_selected_item(app);
    if (it != nullptr) {
        tmail_keys_add(out, it->account, buf_str(&it->message.folder), it->message.uid, app->a);
    }
}

void tmail_app_grouped(const struct tmail_key *keys, size_t n, struct tmail_groups *out, struct allocator *a) {
    for (size_t k = 0; k < n; k++) {
        struct tmail_group *g = nullptr;
        for (size_t j = 0; j < out->len && g == nullptr; j++) {
            if (out->items[j].account == keys[k].account &&
                str_eq(buf_str(&out->items[j].folder), buf_str(&keys[k].folder))) {
                g = &out->items[j];
            }
        }
        if (g == nullptr) {
            g = DECL_PUSH(*out, a);
            g->account = keys[k].account;
            buf_init(&g->folder, a);
            list_put(&g->folder, &keys[k].folder);
        }
        tmail_u32s_push(&g->uids, keys[k].uid, a);
    }
}

// --- Changing mail --------------------------------------------------------------------------------

// What change_here does to each message's flags.
struct flag_change {
    enum tmail_what what;
    enum tmail_flag_kind flag; // tmail_what_seen and _flagged
    bool on;
    str tag;
};

static void apply_change(struct tmail_flags *flags, const struct flag_change *c, struct allocator *a) {
    if (c->what == tmail_what_tag) {
        if (c->on) {
            if (!tmail_bufs_has(&flags->tags, c->tag)) {
                tmail_bufs_push(&flags->tags, c->tag, a);
            }
            tmail_tags_tidy(&flags->tags);
        } else {
            tmail_bufs_take(&flags->tags, c->tag);
        }
        return;
    }
    switch (c->flag) {
    case tmail_flag_seen:
        flags->seen = c->on;
        break;
    case tmail_flag_flagged:
        flags->flagged = c->on;
        break;
    case tmail_flag_answered:
        flags->answered = c->on;
        break;
    }
}

// Shows messages' flags changed (list and reader; in the demo the store too); how many were changed. The change is
// asked for before, by the caller, and the database has it from then.
static size_t change_here(struct tmail_app *app, size_t account, str folder, const uint32_t *uids, size_t n,
                          const struct flag_change *c) {
    str id = buf_str(&app->accounts.items[account].id);
    struct tmail_uid_flags_list changed = {0};
    struct tmail_err err;
    for (size_t k = 0; k < n; k++) {
        struct tmail_message m;
        bool found = false;
        if (tmail_store_message(&app->store, id, folder, uids[k], &m, &found, app->a, &err) != status_ok || !found) {
            continue;
        }
        apply_change(&m.flags, c, app->a);
        for (size_t j = 0; j < app->items.len; j++) {
            struct tmail_item *it = &app->items.items[j];
            if (it->account == account && it->message.uid == uids[k] && str_eq(buf_str(&it->message.folder), folder)) {
                tmail_flags_drop(&it->message.flags);
                tmail_app_flags_copy(&it->message.flags, &m.flags, app->a);
                break;
            }
        }
        struct tmail_app_reader *r = app->reader;
        if (r != nullptr && r->account == account && r->uid == uids[k] && str_eq(buf_str(&r->folder), folder)) {
            tmail_flags_drop(&r->message.flags);
            tmail_app_flags_copy(&r->message.flags, &m.flags, app->a);
        }
        struct tmail_uid_flags *f = DECL_PUSH(changed, app->a);
        f->uid = uids[k];
        f->flags = m.flags; // moved
        m.flags = (struct tmail_flags){0};
        tmail_message_drop(&m);
    }
    if (app->demo) {
        tmail_app_stored(STR("set_flags"),
                         tmail_store_set_flags(&app->store, id, folder, changed.items, changed.len, &err), &err);
    }
    size_t count = changed.len;
    tmail_uid_flags_list_drop(&changed);
    return count;
}

bool tmail_app_set_flag(struct tmail_app *app, const struct tmail_key *keys, size_t n, enum tmail_flag_kind flag,
                        bool on) {
    bool any = false;
    struct tmail_groups groups = {0};
    tmail_app_grouped(keys, n, &groups, app->a);
    for (size_t g = 0; g < groups.len; g++) {
        struct tmail_group *group = &groups.items[g];
        size_t account = group->account;
        str folder = buf_str(&group->folder);
        uint32_t uidvalidity = 0;
        if (!tmail_app_uidvalidity_read(app, account, folder, &uidvalidity)) {
            tmail_app_unreached(app, "Not marked");
            continue;
        }
        // The count moves by those whose flag changes, not all of them.
        uint32_t unread =
            flag == tmail_flag_seen ? tmail_app_unread_among(app, account, folder, group->uids.items, group->uids.len)
                                    : 0;
        struct tmail_rec_asked r = {.kind = flag == tmail_flag_seen      ? STR("seen")
                                            : flag == tmail_flag_flagged ? STR("flagged")
                                                                         : STR("answered"),
                                    .folder = folder,
                                    .uidvalidity = uidvalidity,
                                    .uids = {group->uids.items, group->uids.len},
                                    .on = on};
        size_t asked = tmail_app_send(app, account, &r);
        any = any || asked > 0;
        if (asked < group->uids.len) { // said why; the rest stay as they were
            group->uids.len = asked;
            unread = flag == tmail_flag_seen ? unread < asked ? unread : (uint32_t)asked : 0;
        }
        struct flag_change c = {.what = tmail_what_seen, .flag = flag, .on = on};
        size_t found = change_here(app, account, folder, group->uids.items, group->uids.len, &c);
        struct tmail_app_account *acc = &app->accounts.items[account];
        if (flag == tmail_flag_seen) {
            int64_t delta = on ? (int64_t)unread : (int64_t)found - (int64_t)unread;
            for (size_t k = 0; k < acc->folders.len; k++) {
                struct tmail_folder *f = &acc->folders.items[k];
                if (!str_eq(buf_str(&f->name), folder)) {
                    continue;
                }
                if (on) {
                    int64_t v = (int64_t)f->unread - delta;
                    f->unread = v < 0 ? 0 : (uint32_t)v;
                } else {
                    int64_t cap = f->total > f->unread ? f->total : f->unread;
                    int64_t v = (int64_t)f->unread + delta;
                    f->unread = (uint32_t)(v < cap ? v : cap);
                }
                struct tmail_err err;
                tmail_app_stored(STR("set_counts"),
                                 tmail_store_set_counts(&app->store, buf_str(&acc->id), folder, f->unread, f->total,
                                                        &err),
                                 &err);
                break;
            }
        }
    }
    tmail_groups_drop(&groups);
    return any;
}

// What the cache says of a message: it has it, it hasn't, or it can't be asked, which isn't the same.
enum cached {
    cached_here,
    cached_none,
    cached_unread,
};

static enum cached message_of(struct tmail_app *app, const struct tmail_key *key, struct tmail_message *out) {
    if (key->account >= app->accounts.len) {
        return cached_none;
    }
    bool found = false;
    struct tmail_err err;
    if (tmail_store_message(&app->store, buf_str(&app->accounts.items[key->account].id), buf_str(&key->folder),
                            key->uid, out, &found, app->a, &err) != status_ok) {
        return cached_unread;
    }
    return found ? cached_here : cached_none;
}

// A message's flags as the cache has them.
static enum cached flags_of(struct tmail_app *app, const struct tmail_key *key, struct tmail_flags *out) {
    struct tmail_message m;
    enum cached is = message_of(app, key, &m);
    if (is == cached_here) {
        *out = m.flags;
        m.flags = (struct tmail_flags){0};
        tmail_message_drop(&m);
    }
    return is;
}

// Adds what a change keeps of a message (its account by id, and what its UID means now) to list, with whether it has
// what's changed (has: nullptr for a move, what then being where to). False when it can't be read: z would undo the
// change before it instead, so it isn't made. One that isn't cached is left out.
static bool change_keeps(struct tmail_app *app, const struct tmail_key *key,
                         bool (*has)(const struct tmail_flags *flags, str what), str what,
                         struct tmail_changed_list *list) {
    struct tmail_message m;
    enum cached is = message_of(app, key, &m);
    if (is != cached_here) {
        return is == cached_none;
    }
    uint32_t uidvalidity = 0;
    bool read = tmail_app_uidvalidity_read(app, key->account, buf_str(&key->folder), &uidvalidity);
    if (read) {
        struct tmail_changed *c = DECL_PUSH(*list, app->a);
        tmail_changed_init(c, app->a);
        list_put(&c->account, &app->accounts.items[key->account].id);
        list_put(&c->folder, &key->folder);
        c->uidvalidity = uidvalidity;
        c->uid = key->uid;
        list_put(&c->message_id, &m.summary.message_id);
        c->size = m.size;
        if (has != nullptr) {
            c->had = has(&m.flags, what);
        } else {
            buf_put(&c->moved_to, what);
        }
    }
    tmail_message_drop(&m);
    return read;
}

static bool had_seen(const struct tmail_flags *flags, str what) {
    (void)what;
    return flags->seen;
}

static bool had_flagged(const struct tmail_flags *flags, str what) {
    (void)what;
    return flags->flagged;
}

static bool had_tag(const struct tmail_flags *flags, str what) {
    return tmail_bufs_has(&flags->tags, what);
}

static void changed_list_drop(struct tmail_changed_list *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_changed_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_changed_list){0};
}

bool tmail_app_keep_change(struct tmail_app *app, int64_t *id) {
    if (!app->has_change) {
        return false;
    }
    app->has_change = false;
    struct tmail_err err;
    bool kept = tmail_store_add_change(&app->store, &app->change, unix_now(), id, &err) == status_ok;
    app->change_unkept = !kept;
    if (!kept) {
        tmail_app_error(app, STR("Done, but z may not undo it: the mail stopped answering as it was to be kept"));
        struct tmail_change before = app->unkept;
        app->unkept = app->change; // moved
        app->change = before;
    }
    tmail_change_drop(&app->change);
    tmail_change_init(&app->change, app->a);
    return kept;
}

// Adds to the change being made, or starts another (the one before kept): kept once the key that
// makes it is done (tmail_app_on_key). messages is taken.
static void note_change(struct tmail_app *app, enum tmail_what what, bool on, str tag,
                        struct tmail_changed_list *messages) {
    if (messages->len == 0) {
        changed_list_drop(messages);
        return;
    }
    struct tmail_change *c = &app->change;
    if (app->has_change && c->what == what && c->on == on && str_eq(buf_str(&c->tag), tag)) {
        for (size_t i = 0; i < messages->len; i++) {
            *DECL_PUSH(c->messages, app->a) = messages->items[i]; // moved
        }
        messages->len = 0;
        changed_list_drop(messages);
        return;
    }
    int64_t id = 0;
    (void)tmail_app_keep_change(app, &id);
    c->at = unix_now();
    c->what = what;
    c->on = on;
    buf_clear(&c->tag);
    buf_put(&c->tag, tag);
    changed_list_drop(&c->messages);
    c->messages = *messages; // moved
    *messages = (struct tmail_changed_list){0};
    app->has_change = true;
}

bool tmail_app_change_flag(struct tmail_app *app, const struct tmail_key *keys, size_t n, enum tmail_flag_kind flag,
                           bool on) {
    if (flag == tmail_flag_answered) {
        return true;
    }
    struct tmail_changed_list changed = {0};
    for (size_t k = 0; k < n; k++) {
        if (!change_keeps(app, &keys[k], flag == tmail_flag_seen ? had_seen : had_flagged, STR(""), &changed)) {
            changed_list_drop(&changed);
            tmail_app_unreached(app, "Not changed");
            return false;
        }
    }
    if (!tmail_app_set_flag(app, keys, n, flag, on)) {
        changed_list_drop(&changed);
        return false;
    }
    note_change(app, flag == tmail_flag_seen ? tmail_what_seen : tmail_what_flagged, on, STR(""), &changed);
    return true;
}

void tmail_app_toggle_flag(struct tmail_app *app, enum tmail_flag_kind flag) {
    if (tmail_app_reading_archive(app)) {
        return;
    }
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    struct tmail_flags flags;
    enum cached is = targets.len == 0 ? cached_none : flags_of(app, &targets.items[0], &flags);
    if (is != cached_here) {
        if (is == cached_unread) {
            tmail_app_unreached(app, "Not changed");
        } else if (targets.len > 0) {
            tmail_app_error(app, STR("Not changed: that message isn't here any more"));
        }
        tmail_keys_drop(&targets);
        return;
    }
    bool on = flag == tmail_flag_seen ? !flags.seen : flag == tmail_flag_flagged ? !flags.flagged : !flags.answered;
    tmail_flags_drop(&flags);
    if (!tmail_app_change_flag(app, targets.items, targets.len, flag, on)) {
        tmail_keys_drop(&targets);
        return;
    }
    if (flag == tmail_flag_seen && app->reader != nullptr) {
        // Marked unread by hand: the reader doesn't mark it read again.
        app->reader->marked_read = true;
    }
    tmail_keys_clear(&app->marked);
    tmail_keys_drop(&targets);
}

// --- Tags -----------------------------------------------------------------------------------------

// Each tag on these messages (tags), and on how many (counts, as long as tags); false when they can't be read.
static bool tags_of(struct tmail_app *app, const struct tmail_key *keys, size_t n, struct tmail_bufs *tags,
                    struct tmail_u32s *counts) {
    for (size_t k = 0; k < n; k++) {
        struct tmail_flags flags;
        enum cached is = flags_of(app, &keys[k], &flags);
        if (is == cached_unread) {
            return false;
        }
        if (is == cached_none) {
            continue;
        }
        for (size_t t = 0; t < flags.tags.len; t++) {
            str tag = buf_str(&flags.tags.items[t]);
            size_t at = tags->len;
            for (size_t j = 0; j < tags->len; j++) {
                if (str_eq(buf_str(&tags->items[j]), tag)) {
                    at = j;
                    break;
                }
            }
            if (at == tags->len) {
                tmail_bufs_push(tags, tag, app->a);
                tmail_u32s_push(counts, 0, app->a);
            }
            counts->items[at]++;
        }
        tmail_flags_drop(&flags);
    }
    return true;
}

static int buf_order(const void *x, const void *y) {
    return str_compare(buf_str((const struct buf *)x), buf_str((const struct buf *)y));
}

static int list_u32_order(const void *x, const void *y) {
    uint32_t a = *(const uint32_t *)x;
    uint32_t b = *(const uint32_t *)y;
    return (a > b) - (a < b);
}

void tmail_app_pick_tag(struct tmail_app *app) {
    if (tmail_app_reading_archive(app)) {
        return;
    }
    struct allocator *a = app->a;
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    if (targets.len == 0) {
        tmail_keys_drop(&targets);
        return;
    }
    struct tmail_groups groups = {0};
    tmail_app_grouped(targets.items, targets.len, &groups, a);
    str *accounts = ALLOC(a, str, groups.len + 1);
    size_t n_accounts = 0;
    bool read = true;
    for (size_t g = 0; g < groups.len && read; g++) {
        struct tmail_group *group = &groups.items[g];
        read = tmail_app_uidvalidity_read(app, group->account, buf_str(&group->folder), &group->uidvalidity);
        str id = buf_str(&app->accounts.items[group->account].id);
        if (n_accounts == 0 || !str_eq(accounts[n_accounts - 1], id)) {
            accounts[n_accounts++] = id;
        }
    }
    struct tmail_bufs on = {0};
    struct tmail_u32s counts = {0};
    struct tmail_bufs known = {0};
    struct tmail_err err;
    read = read && tags_of(app, targets.items, targets.len, &on, &counts) &&
           tmail_store_all_tags(&app->store, accounts, n_accounts, &known, a, &err) == status_ok;
    ALLOC_DROP(a, accounts, groups.len + 1);
    if (!read) {
        tmail_app_unreached(app, "Not tagged");
        tmail_groups_drop(&groups);
        tmail_u32s_drop(&counts);
        tmail_bufs_drop(&on);
        tmail_bufs_drop(&known);
        tmail_keys_drop(&targets);
        return;
    }
    for (size_t t = 0; t < on.len; t++) {
        if (!tmail_bufs_has(&known, buf_str(&on.items[t]))) {
            tmail_bufs_push(&known, buf_str(&on.items[t]), a);
        }
    }
    if (known.len > 0) {
        qsort(known.items, known.len, sizeof known.items[0], buf_order);
    }
    if (known.len == 0) {
        tmail_groups_drop(&app->tagging);
        app->tagging = groups;
        groups = (struct tmail_groups){0};
        tmail_app_prompt_close(app);
        app->prompt = tmail_app_prompt_new(app, tmail_prompt_tag, 0, STR(""));
    } else {
        struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
        p->kind = tmail_picker_tag;
        buf_init(&p->folder, a);
        buf_init(&p->title, a);
        struct buf item;
        buf_init(&item, a);
        for (size_t t = 0; t < known.len; t++) {
            str tag = buf_str(&known.items[t]);
            const char *mark = " ";
            for (size_t j = 0; j < on.len; j++) {
                if (str_eq(buf_str(&on.items[j]), tag)) {
                    mark = counts.items[j] == targets.len ? "✓" : "~";
                }
            }
            buf_clear(&item);
            buf_format(&item, "%s %.*s", mark, (int)tag.len, tag.ptr);
            tmail_bufs_push(&p->items, buf_str(&item), a);
        }
        buf_drop(&item);
        tmail_bufs_push(&p->items, STR("+ New tag…"), a);
        p->groups = groups;
        groups = (struct tmail_groups){0};
        p->tags = known;
        known = (struct tmail_bufs){0};
        struct buf said;
        buf_init(&said, a);
        tmail_plural(targets.len, STR("message"), &said);
        buf_format(&p->title, " Tag %.*s ", (int)said.len, said.ptr);
        buf_drop(&said);
        tmail_app_picker_close(app);
        app->picker = p;
    }
    tmail_groups_drop(&groups);
    tmail_u32s_drop(&counts);
    tmail_bufs_drop(&on);
    tmail_bufs_drop(&known);
    tmail_keys_drop(&targets);
}

// Puts tag on the groups' messages or takes it off, here and on the server; how many it changed.
static size_t apply_tag(struct tmail_app *app, const struct tmail_groups *groups, str tag, bool on) {
    size_t count = 0;
    for (size_t g = 0; g < groups->len; g++) {
        const struct tmail_group *group = &groups->items[g];
        str folder = buf_str(&group->folder);
        if (group->account >= app->accounts.len ||
            !tmail_app_still_means(app, group->account, folder, group->uidvalidity)) {
            continue;
        }
        struct tmail_rec_asked r = {.kind = STR("tag"),
                                    .folder = folder,
                                    .uidvalidity = group->uidvalidity,
                                    .uids = {group->uids.items, group->uids.len},
                                    .tag = tag,
                                    .on = on};
        size_t asked = tmail_app_send(app, group->account, &r);
        struct flag_change c = {.what = tmail_what_tag, .on = on, .tag = tag};
        count += change_here(app, group->account, folder, group->uids.items, asked, &c);
    }
    return count;
}

bool tmail_app_change_tag(struct tmail_app *app, const struct tmail_groups *groups, str tag, bool on, size_t *count) {
    *count = 0;
    struct tmail_changed_list changed = {0};
    bool read = true;
    for (size_t g = 0; g < groups->len && read; g++) {
        const struct tmail_group *group = &groups->items[g];
        uint32_t now = 0;
        read = tmail_app_uidvalidity_read(app, group->account, buf_str(&group->folder), &now);
        if (now != group->uidvalidity && group->uidvalidity != 0) {
            continue;
        }
        for (size_t u = 0; u < group->uids.len && read; u++) {
            struct tmail_key key = {.account = group->account, .folder = group->folder, .uid = group->uids.items[u]};
            read = change_keeps(app, &key, had_tag, tag, &changed);
        }
    }
    if (!read) {
        changed_list_drop(&changed);
        tmail_app_unreached(app, on ? "Not tagged" : "The tag stays");
        return false;
    }
    *count = apply_tag(app, groups, tag, on);
    if (*count > 0) {
        note_change(app, tmail_what_tag, on, tag, &changed);
    } else {
        changed_list_drop(&changed);
    }
    return true;
}

void tmail_app_tag(struct tmail_app *app, const struct tmail_groups *groups, str tag, bool on) {
    size_t count = 0;
    if (!tmail_app_change_tag(app, groups, tag, on, &count)) {
        return;
    }
    if (count > 0) {
        struct buf said;
        buf_init(&said, app->a);
        tmail_plural(count, STR("message"), &said);
        if (on) {
            tmail_app_infof(app, "%.*s tagged %.*s", (int)said.len, said.ptr, (int)tag.len, tag.ptr);
        } else {
            tmail_app_infof(app, "%.*s taken off %.*s", (int)tag.len, tag.ptr, (int)said.len, said.ptr);
        }
        buf_drop(&said);
    }
    tmail_keys_clear(&app->marked);
}

// --- Undoing --------------------------------------------------------------------------------------

void tmail_app_describe(const struct tmail_app *app, const struct tmail_change *change, struct buf *out) {
    struct buf n;
    buf_init(&n, app->a);
    tmail_plural(change->messages.len, STR("message"), &n);
    str tag = buf_str(&change->tag);
    switch (change->what) {
    case tmail_what_seen:
        buf_format(out, "%.*s marked %s", (int)n.len, n.ptr, change->on ? "read" : "unread");
        break;
    case tmail_what_flagged:
        buf_format(out, "%.*s %s", (int)n.len, n.ptr, change->on ? "starred" : "unstarred");
        break;
    case tmail_what_tag:
        if (change->on) {
            buf_format(out, "%.*s tagged %.*s", (int)n.len, n.ptr, (int)tag.len, tag.ptr);
        } else {
            buf_format(out, "%.*s taken off %.*s", (int)tag.len, tag.ptr, (int)n.len, n.ptr);
        }
        break;
    case tmail_what_move: {
        struct buf to;
        buf_init(&to, app->a);
        size_t i = 0;
        if (change->messages.len > 0 &&
            tmail_app_account_index(app, buf_str(&change->messages.items[0].account), &i)) {
            tmail_app_folder_name(app, i, buf_str(&change->messages.items[0].moved_to), &to);
        }
        buf_format(out, "%.*s moved to %.*s", (int)n.len, n.ptr, (int)to.len, to.ptr);
        buf_drop(&to);
        break;
    }
    }
    buf_drop(&n);
}

void tmail_app_take_off_list(struct tmail_app *app, const struct tmail_key *keys, size_t n) {
    size_t kept = 0;
    bool selected_gone = false;
    for (size_t k = 0; k < app->items.len; k++) {
        struct tmail_item *it = &app->items.items[k];
        bool gone = false;
        for (size_t j = 0; j < n && !gone; j++) {
            gone = item_is(it, &keys[j]);
        }
        selected_gone = selected_gone || (gone && k == app->selected);
        if (gone) {
            tmail_item_drop(it);
        } else {
            app->items.items[kept++] = *it;
        }
    }
    app->items.len = kept;
    for (size_t j = 0; j < n; j++) {
        (void)tmail_keys_take(&app->marked, keys[j].account, buf_str(&keys[j].folder), keys[j].uid);
    }
    for (size_t j = 0; j < n && app->reader != nullptr; j++) {
        const struct tmail_app_reader *r = app->reader;
        if (r->account == keys[j].account && r->uid == keys[j].uid &&
            str_eq(buf_str(&r->folder), buf_str(&keys[j].folder))) {
            tmail_app_reader_close(app);
            if (app->focus == tmail_focus_reader) {
                app->focus = tmail_focus_list;
            }
        }
    }
    size_t last = app->items.len > 0 ? app->items.len - 1 : 0;
    if (app->selected > last) {
        app->selected = last;
    }
    if (selected_gone) {
        app->moved_at = platform_timer_ms();
        app->has_moved_at = true;
    }
}

static void keys_of(size_t account, str folder, const uint32_t *uids, size_t n, struct tmail_keys *out,
                    struct allocator *a) {
    for (size_t k = 0; k < n; k++) {
        tmail_keys_add(out, account, folder, uids[k], a);
    }
}

// Moves messages back from where a change moved them (from) to to: exactly those it moved, never
// another message with the same Message-ID (which the sender writes). In folders kept here, by the
// UID the move gave them, if the message there is still that one; on the server, by where the move
// put them (moved_floor).
static void move_back(struct tmail_app *app, size_t account, str from, str to, const struct tmail_changed *messages,
                      size_t n) {
    struct allocator *a = app->a;
    struct buf idb;
    buf_init(&idb, a);
    list_put(&idb, &app->accounts.items[account].id);
    str id = buf_str(&idb);
    bool local = app->demo;
    struct tmail_err err;
    if (local) {
        struct tmail_u32s uids = {0};
        for (size_t k = 0; k < n; k++) {
            const struct tmail_changed *m = &messages[k];
            if (m->new_uid == 0 || tmail_u32s_has(&uids, m->new_uid)) {
                continue;
            }
            struct tmail_message there;
            bool found = false;
            if (tmail_store_message(&app->store, id, from, m->new_uid, &there, &found, a, &err) != status_ok ||
                !found) {
                continue;
            }
            if (str_eq(buf_str(&there.summary.message_id), buf_str(&m->message_id))) {
                tmail_u32s_push(&uids, m->new_uid, a);
            }
            tmail_message_drop(&there);
        }
        if (uids.len > 0) {
            qsort(uids.items, uids.len, sizeof uids.items[0], list_u32_order);
        }
        struct tmail_keys keys = {0};
        keys_of(account, from, uids.items, uids.len, &keys, a);
        struct tmail_moves moved = {0};
        tmail_app_stored(STR("move_local"),
                         tmail_store_move_local(&app->store, id, from, uids.items, uids.len, to, &moved, a, &err),
                         &err);
        tmail_moves_drop(&moved);
        tmail_app_refresh_counts(app, account, from);
        tmail_app_refresh_counts(app, account, to);
        size_t missing = n > uids.len ? n - uids.len : 0;
        if (missing > 0) {
            struct buf name;
            buf_init(&name, a);
            tmail_app_folder_name(app, account, from, &name);
            tmail_app_errorf(app, "%zu of them weren't in %.*s any more, so stay where they are", missing,
                             (int)name.len, name.ptr);
            buf_drop(&name);
        }
        tmail_app_take_off_list(app, keys.items, keys.len);
        tmail_keys_drop(&keys);
        tmail_u32s_drop(&uids);
    } else {
        // One ask per move (each has its own place there); off the list when the server has moved them.
        size_t nameless = 0;
        bool *done = ALLOC_ZEROED(a, bool, n + 1);
        struct tmail_rec_asked_moved *moved = ALLOC(a, struct tmail_rec_asked_moved, n + 1);
        for (size_t k = 0; k < n; k++) {
            if (done[k]) {
                continue;
            }
            if (messages[k].message_id.len == 0) {
                nameless++;
                continue;
            }
            size_t len = 0;
            for (size_t j = k; j < n; j++) {
                const struct tmail_changed *m = &messages[j];
                if (m->message_id.len > 0 && m->moved_uidvalidity == messages[k].moved_uidvalidity &&
                    m->moved_floor == messages[k].moved_floor) {
                    done[j] = true;
                    moved[len++] =
                        (struct tmail_rec_asked_moved){.message_id = buf_str(&m->message_id), .size = m->size};
                }
            }
            struct tmail_rec_asked r = {.kind = STR("move back"),
                                        .folder = from,
                                        .uidvalidity = messages[k].moved_uidvalidity,
                                        .to = to,
                                        .moved = {moved, len},
                                        .floor = messages[k].moved_floor};
            (void)tmail_app_send(app, account, &r);
        }
        ALLOC_DROP(a, moved, n + 1);
        ALLOC_DROP(a, done, n + 1);
        if (nameless > 0) {
            struct buf said;
            buf_init(&said, a);
            tmail_plural(nameless, STR("message"), &said);
            struct buf name;
            buf_init(&name, a);
            tmail_app_folder_name(app, account, from, &name);
            tmail_app_errorf(app, "%.*s without a Message-ID can't be found again: look in %.*s", (int)said.len,
                             said.ptr, (int)name.len, name.ptr);
            buf_drop(&name);
            buf_drop(&said);
        }
    }
    if (tmail_app_shows(app, account, to)) {
        tmail_app_reload(app);
    }
    buf_drop(&idb);
}

// The messages of a change, by account, folder, UIDVALIDITY and (moves) where they went.
struct undo_group {
    size_t account;
    str folder;
    uint32_t uidvalidity;
    str moved_to;
    struct tmail_changed_list messages; // shallow copies, sharing the change's strings
};

// Whether change was being undone as the mail stopped answering: its mark then says nothing.
static bool undo_unsure(const struct tmail_app *app, const struct tmail_change *change) {
    for (size_t k = 0; k < app->undoing.len; k++) {
        if (app->undoing.items[k] == change->id) {
            return true;
        }
    }
    return false;
}

static void undo_known(struct tmail_app *app, int64_t id) {
    for (size_t k = 0; k < app->undoing.len; k++) {
        if (app->undoing.items[k] == id) {
            app->undoing.items[k] = app->undoing.items[--app->undoing.len];
            return;
        }
    }
}

bool tmail_app_undo(struct tmail_app *app, const struct tmail_change *change) {
    struct allocator *a = app->a;
    const bool unsure = undo_unsure(app, change);
    if (change->undone && !unsure) {
        tmail_app_info(app, STR("That was undone already"));
        return false;
    }
    struct buf what;
    buf_init(&what, a);
    tmail_app_describe(app, change, &what);
    struct undo_group *groups = ALLOC_ZEROED(a, struct undo_group, change->messages.len + 1);
    size_t n_groups = 0;
    for (size_t k = 0; k < change->messages.len; k++) {
        const struct tmail_changed *m = &change->messages.items[k];
        size_t account = 0;
        if (!tmail_app_account_index(app, buf_str(&m->account), &account)) {
            continue;
        }
        struct undo_group *g = nullptr;
        for (size_t j = 0; j < n_groups && g == nullptr; j++) {
            if (groups[j].account == account && str_eq(groups[j].folder, buf_str(&m->folder)) &&
                groups[j].uidvalidity == m->uidvalidity && str_eq(groups[j].moved_to, buf_str(&m->moved_to))) {
                g = &groups[j];
            }
        }
        if (g == nullptr) {
            g = &groups[n_groups++];
            *g = (struct undo_group){.account = account,
                                     .folder = buf_str(&m->folder),
                                     .uidvalidity = m->uidvalidity,
                                     .moved_to = buf_str(&m->moved_to)};
        }
        *DECL_PUSH(g->messages, a) = *m;
    }
    // A move on the server is undone by where it put the mail: known once the server has made it.
    bool unplaced = false;
    for (size_t j = 0; j < n_groups && change->what == tmail_what_move; j++) {
        bool local = app->demo;
        for (size_t k = 0; k < groups[j].messages.len && !local; k++) {
            const struct tmail_changed *m = &groups[j].messages.items[k];
            unplaced = unplaced || m->moved_floor == 0 || m->moved_uidvalidity == 0;
        }
    }
    bool read = true;
    for (size_t j = 0; j < n_groups && read; j++) {
        uint32_t now = 0;
        read = tmail_app_uidvalidity_read(app, groups[j].account, groups[j].folder, &now);
    }
    struct tmail_err err;
    bool ok = false;
    if (unplaced) {
        tmail_app_error(app, STR("That move hasn't reached the server yet, or where it put the mail isn't known: "
                                 "undo it once it has, or move them back by hand"));
    } else if (!read) {
        tmail_app_unreached(app, "Not undone");
    } else if (tmail_store_set_undone(&app->store, change->id, &err) != status_ok) {
        // It may be marked undone all the same, and isn't.
        if (!unsure) {
            *DECL_PUSH(app->undoing, a) = change->id;
        }
        tmail_app_unreached(app, "Not undone");
    } else {
        ok = true;
        undo_known(app, change->id);
        tmail_app_infof(app, "Undone: %.*s", (int)what.len, what.ptr);
        for (size_t j = 0; j < n_groups; j++) {
            struct undo_group *g = &groups[j];
            const struct tmail_changed *ms = g->messages.items;
            size_t n = g->messages.len;
            switch (change->what) {
            case tmail_what_seen:
            case tmail_what_flagged: {
                if (!tmail_app_still_means(app, g->account, g->folder, g->uidvalidity)) {
                    break;
                }
                struct tmail_keys keys = {0};
                for (size_t k = 0; k < n; k++) {
                    if (ms[k].had != change->on) {
                        tmail_keys_add(&keys, g->account, g->folder, ms[k].uid, a);
                    }
                }
                enum tmail_flag_kind flag = change->what == tmail_what_seen ? tmail_flag_seen : tmail_flag_flagged;
                tmail_app_set_flag(app, keys.items, keys.len, flag, !change->on);
                tmail_keys_drop(&keys);
                break;
            }
            case tmail_what_tag: {
                struct tmail_groups one = {0};
                struct tmail_group *group = DECL_PUSH(one, a);
                group->account = g->account;
                buf_init(&group->folder, a);
                buf_put(&group->folder, g->folder);
                group->uidvalidity = g->uidvalidity;
                for (size_t k = 0; k < n; k++) {
                    if (ms[k].had != change->on) {
                        tmail_u32s_push(&group->uids, ms[k].uid, a);
                    }
                }
                (void)apply_tag(app, &one, buf_str(&change->tag), !change->on);
                tmail_groups_drop(&one);
                break;
            }
            case tmail_what_move:
                move_back(app, g->account, g->moved_to, g->folder, ms, n);
                break;
            }
        }
    }
    for (size_t j = 0; j < n_groups; j++) {
        if (groups[j].messages.a != nullptr) {
            ALLOC_DROP(groups[j].messages.a, groups[j].messages.items, groups[j].messages.cap);
        }
    }
    ALLOC_DROP(a, groups, change->messages.len + 1);
    buf_drop(&what);
    return ok;
}

// The changes kept, the last key's too; false when they can't be read.
static bool load_changes(struct tmail_app *app, size_t limit, struct tmail_changes *out) {
    int64_t id = 0;
    (void)tmail_app_keep_change(app, &id);
    struct tmail_err err;
    if (tmail_store_changes(&app->store, limit, out, app->a, &err) != status_ok) {
        tmail_changes_drop(out);
        *out = (struct tmail_changes){0};
        return false;
    }
    return true;
}

// Whether x is y, but its id.
static bool same_change(const struct tmail_change *x, const struct tmail_change *y) {
    bool same = x->at == y->at && x->what == y->what && (x->what == tmail_what_move || x->on == y->on) &&
                str_eq(buf_str(&x->who), buf_str(&y->who)) && x->messages.len == y->messages.len &&
                (x->what != tmail_what_tag || str_eq(buf_str(&x->tag), buf_str(&y->tag)));
    for (size_t k = 0; k < x->messages.len && same; k++) {
        const struct tmail_changed *m = &x->messages.items[k];
        const struct tmail_changed *n = &y->messages.items[k];
        same = m->uid == n->uid && str_eq(buf_str(&m->folder), buf_str(&n->folder)) &&
               str_eq(buf_str(&m->account), buf_str(&n->account));
    }
    return same;
}

void tmail_app_undo_last(struct tmail_app *app) {
    struct tmail_changes changes = {0};
    if (!load_changes(app, 50, &changes)) {
        tmail_app_unreached(app, "Not undone");
        return;
    }
    if (app->change_unkept) {
        app->change_unkept = false; // said once: z again undoes the one before
        bool kept = false;
        for (size_t k = 0; k < changes.len && !kept; k++) {
            kept = same_change(&changes.items[k], &app->unkept);
        }
        if (!kept) {
            tmail_app_error(app, STR("The last change can't be undone: the mail couldn't be reached to keep it. z "
                                     "again undoes the one before it"));
            tmail_changes_drop(&changes);
            return;
        }
    }
    const struct tmail_change *last = nullptr;
    for (size_t k = 0; k < changes.len && last == nullptr; k++) {
        if (!changes.items[k].undone || undo_unsure(app, &changes.items[k])) {
            last = &changes.items[k];
        }
    }
    if (last != nullptr) {
        (void)tmail_app_undo(app, last);
    } else {
        tmail_app_info(app, STR("Nothing to undo"));
    }
    tmail_changes_drop(&changes);
}

static size_t chars_in(str s) {
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        n += ((unsigned char)s.ptr[i] & 0xC0) != 0x80;
    }
    return n;
}

void tmail_app_pick_change(struct tmail_app *app) {
    struct allocator *a = app->a;
    struct tmail_changes changes = {0};
    if (!load_changes(app, 100, &changes)) {
        tmail_app_unreached(app, "The changes can't be shown");
        return;
    }
    if (changes.len == 0) {
        tmail_app_info(app, STR("No changes yet"));
        tmail_changes_drop(&changes);
        return;
    }
    int64_t now = unix_now();
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_changes;
    buf_init(&p->folder, a);
    buf_init(&p->title, a);
    buf_put(&p->title, STR(" Changes "));
    struct buf item;
    buf_init(&item, a);
    struct buf date;
    buf_init(&date, a);
    for (size_t k = 0; k < changes.len; k++) {
        const struct tmail_change *c = &changes.items[k];
        buf_clear(&item);
        buf_clear(&date);
        tmail_short_date(c->at, now, &date);
        for (size_t s = chars_in(buf_str(&date)); s < 9; s++) { // {:>9}
            buf_put_byte(&item, ' ');
        }
        list_put(&item, &date);
        buf_put(&item, STR("  "));
        if (c->who.len == 0) {
            buf_put(&item, STR("you"));
        } else {
            buf_put(&item, STR("AI agent "));
            list_put(&item, &c->who);
        }
        buf_put(&item, STR(": "));
        tmail_app_describe(app, c, &item);
        if (c->undone) {
            buf_put(&item, STR(" (undone)"));
        }
        tmail_bufs_push(&p->items, buf_str(&item), a);
        *DECL_PUSH(p->ids, a) = c->id;
    }
    buf_drop(&date);
    buf_drop(&item);
    tmail_changes_drop(&changes);
    tmail_app_picker_close(app);
    app->picker = p;
}

// --- Moving and deleting --------------------------------------------------------------------------

uint32_t tmail_app_unread_among(struct tmail_app *app, size_t account, str folder, const uint32_t *uids, size_t n) {
    uint32_t count = 0;
    struct tmail_key key = {.account = account};
    buf_init(&key.folder, app->a);
    buf_put(&key.folder, folder);
    for (size_t k = 0; k < n; k++) {
        key.uid = uids[k];
        struct tmail_flags flags;
        if (flags_of(app, &key, &flags) == cached_here) {
            count += flags.seen ? 0 : 1;
            tmail_flags_drop(&flags);
        }
    }
    buf_drop(&key.folder);
    return count;
}

void tmail_app_note_removed(struct tmail_app *app, size_t account, str folder, size_t n, uint32_t unread) {
    struct tmail_app_account *acc = &app->accounts.items[account];
    if (app->demo) {
        tmail_app_refresh_counts(app, account, folder);
        return;
    }
    for (size_t k = 0; k < acc->folders.len; k++) {
        struct tmail_folder *f = &acc->folders.items[k];
        if (!str_eq(buf_str(&f->name), folder)) {
            continue;
        }
        f->total = f->total > n ? f->total - (uint32_t)n : 0;
        f->unread = f->unread > unread ? f->unread - unread : 0;
        struct tmail_err err;
        tmail_app_stored(STR("set_counts"),
                         tmail_store_set_counts(&app->store, buf_str(&acc->id), folder, f->unread, f->total, &err),
                         &err);
        break;
    }
}

// Keeps of list only what is among the first n of uids.
static void changed_only(struct tmail_changed_list *list, const uint32_t *uids, size_t n) {
    size_t kept = 0;
    for (size_t i = 0; i < list->len; i++) {
        bool in = false;
        for (size_t k = 0; k < n && !in; k++) {
            in = uids[k] == list->items[i].uid;
        }
        if (in) {
            list->items[kept++] = list->items[i];
        } else {
            tmail_changed_drop(&list->items[i]);
        }
    }
    list->len = kept;
}

bool tmail_app_move_messages(struct tmail_app *app, size_t account, str folder, const uint32_t *uids, size_t n,
                             str to) {
    struct allocator *a = app->a;
    struct tmail_keys keys = {0};
    keys_of(account, folder, uids, n, &keys, a);
    struct tmail_changed_list changed = {0};
    uint32_t uidvalidity = 0;
    bool read = tmail_app_uidvalidity_read(app, account, folder, &uidvalidity);
    struct tmail_err err;
    // One moved is not to be deleted for ever: a delete still on its way there goes first.
    read = read && (app->demo || tmail_store_done_deletes(&app->store, buf_str(&app->accounts.items[account].id), folder,
                                                         uids, n, &err) == status_ok);
    for (size_t k = 0; k < keys.len && read; k++) {
        read = change_keeps(app, &keys.items[k], nullptr, to, &changed);
    }
    if (!read) {
        changed_list_drop(&changed);
        tmail_keys_drop(&keys);
        tmail_app_unreached(app, "Not moved");
        return false;
    }
    struct buf idb;
    buf_init(&idb, a);
    list_put(&idb, &app->accounts.items[account].id);
    str id = buf_str(&idb);
    // The unread among the first of them, and so on: read now, as what asks takes them off the list.
    const size_t all = n;
    uint32_t *unread_to = ALLOC_ZEROED(a, uint32_t, all + 1);
    for (size_t k = 0; k < all; k++) {
        unread_to[k + 1] = unread_to[k] + tmail_app_unread_among(app, account, folder, &uids[k], 1);
    }
    if (!app->demo) {
        struct tmail_rec_asked r = {.kind = STR("move"),
                                    .folder = folder,
                                    .uidvalidity = uidvalidity,
                                    .uids = {(uint32_t *)uids, n}, // only read
                                    .to = to};
        size_t asked = tmail_app_send(app, account, &r); // fewer: said why, and the rest stay
        if (asked < n) {
            changed_only(&changed, uids, asked);
            tmail_keys_drop(&keys);
            keys = (struct tmail_keys){0};
            keys_of(account, folder, uids, asked, &keys, a);
            n = asked;
        }
        if (n == 0) {
            ALLOC_DROP(a, unread_to, all + 1);
            changed_list_drop(&changed);
            tmail_keys_drop(&keys);
            buf_drop(&idb);
            return false;
        }
    }
    const uint32_t unread = unread_to[n];
    ALLOC_DROP(a, unread_to, all + 1);
    if (app->demo) {
        struct tmail_rec_asked r = {.kind = STR("move"), .folder = folder, .uids = {(uint32_t *)uids, n}, .to = to};
        (void)tmail_app_send(app, account, &r);
        struct tmail_moves moved = {0};
        if (tmail_store_move_local(&app->store, id, folder, uids, n, to, &moved, a, &err) != status_ok) {
            tmail_moves_drop(&moved);
        }
        for (size_t k = 0; k < changed.len; k++) {
            struct tmail_changed *c = &changed.items[k];
            for (size_t m = 0; m < moved.len; m++) {
                if (moved.items[m].from == c->uid) {
                    c->new_uid = moved.items[m].to;
                    break;
                }
            }
        }
        tmail_moves_drop(&moved);
        tmail_app_refresh_counts(app, account, to);
    } else {
        // Their rows went with the ask; what is here of their texts goes now.
        tmail_app_stored(STR("remove"), tmail_store_remove(&app->store, id, folder, uids, n, &err), &err);
    }
    tmail_app_note_removed(app, account, folder, n, unread);
    tmail_app_take_off_list(app, keys.items, keys.len);
    note_change(app, tmail_what_move, false, STR(""), &changed);
    tmail_keys_drop(&keys);
    buf_drop(&idb);
    return true;
}

void tmail_app_ask(struct tmail_app *app, struct tmail_confirm *c) {
    tmail_app_confirm_close(app);
    app->confirm = ALLOC(app->a, struct tmail_confirm, 1);
    *app->confirm = *c; // moved
    *c = (struct tmail_confirm){0};
    app->confirm_at = platform_timer_ms();
}

void tmail_app_ask_next_delete(struct tmail_app *app) {
    if (app->confirm != nullptr || app->deletes_waiting.len == 0) {
        return;
    }
    struct tmail_confirm next = app->deletes_waiting.items[0];
    for (size_t k = 1; k < app->deletes_waiting.len; k++) {
        app->deletes_waiting.items[k - 1] = app->deletes_waiting.items[k];
    }
    app->deletes_waiting.len--;
    tmail_app_ask(app, &next);
}

void tmail_app_delete(struct tmail_app *app) {
    if (tmail_app_reading_archive(app)) {
        return;
    }
    struct allocator *a = app->a;
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    for (size_t k = 0; k < app->deletes_waiting.len; k++) {
        tmail_confirm_drop(&app->deletes_waiting.items[k]);
    }
    app->deletes_waiting.len = 0;
    struct tmail_groups groups = {0};
    tmail_app_grouped(targets.items, targets.len, &groups, a);
    for (size_t g = 0; g < groups.len; g++) {
        struct tmail_group *group = &groups.items[g];
        size_t account = group->account;
        str folder = buf_str(&group->folder);
        const struct tmail_folder *trash = tmail_app_folder_for(&app->accounts.items[account], tmail_folder_trash);
        uint32_t uidvalidity = 0;
        // For ever only from Trash, or when there is known to be none.
        if (!tmail_app_folders_known(&app->accounts.items[account]) ||
            !tmail_app_uidvalidity_read(app, account, folder, &uidvalidity)) {
            tmail_app_unreached(app, "Not deleted");
            continue;
        }
        bool forever = trash == nullptr || str_eq(buf_str(&trash->name), folder);
        if (forever || app->settings.confirm_delete) {
            struct tmail_confirm *c = DECL_PUSH(app->deletes_waiting, a);
            c->kind = forever ? tmail_confirm_delete_forever : tmail_confirm_delete;
            c->account = account;
            buf_init(&c->folder, a);
            buf_put(&c->folder, folder);
            c->uidvalidity = uidvalidity;
            c->uids = group->uids; // moved
            group->uids = (struct tmail_u32s){0};
            continue;
        }
        struct buf to;
        buf_init(&to, a);
        list_put(&to, &trash->name);
        bool moved = tmail_app_move_messages(app, account, folder, group->uids.items, group->uids.len, buf_str(&to));
        buf_drop(&to);
        if (!moved) {
            continue;
        }
        struct buf said;
        buf_init(&said, a);
        tmail_plural(group->uids.len, STR("message"), &said);
        tmail_app_infof(app, "%.*s moved to Trash", (int)said.len, said.ptr);
        buf_drop(&said);
    }
    tmail_groups_drop(&groups);
    tmail_keys_drop(&targets);
    tmail_app_ask_next_delete(app);
}

// The deletes noted in folder, those not on noted yet onto it.
STATUS static enum status deletes_noted(struct tmail_app *app, str id, str folder, uint32_t uidvalidity,
                                        struct tmail_u32s *noted, struct tmail_err *err) {
    struct tmail_pending_deletes pending = {0};
    enum status st = tmail_store_pending_deletes(&app->store, id, &pending, app->a, err);
    for (size_t k = 0; st == status_ok && k < pending.len; k++) {
        const struct tmail_pending_delete *p = &pending.items[k];
        bool here = str_eq(buf_str(&p->folder), folder) && p->uidvalidity == uidvalidity;
        for (size_t u = 0; here && u < p->uids.len; u++) {
            if (!tmail_u32s_has(noted, p->uids.items[u])) {
                tmail_u32s_push(noted, p->uids.items[u], app->a);
            }
        }
    }
    tmail_pending_deletes_drop(&pending);
    return st;
}

// Some of n weren't deleted: moved or gone since he was asked, or, unanswered, nobody can say.
static void say_not_deleted(struct tmail_app *app, size_t deleted, size_t n, bool answered) {
    struct buf said;
    buf_init(&said, app->a);
    tmail_plural(n - deleted, STR("message"), &said);
    if (!answered) {
        tmail_app_errorf(app, "The mail stopped answering as %.*s went: look again in a moment, any still listed isn't "
                              "deleted", (int)said.len, said.ptr);
    } else if (deleted == 0) {
        tmail_app_errorf(app, "Not deleted: %.*s moved or went elsewhere meanwhile", (int)said.len, said.ptr);
    } else {
        tmail_app_errorf(app, "%zu deleted. Not deleted: %.*s moved or went elsewhere meanwhile", deleted,
                         (int)said.len, said.ptr);
    }
    buf_drop(&said);
}

bool tmail_app_delete_forever(struct tmail_app *app, size_t account, str folder, uint32_t uidvalidity,
                              const uint32_t *uids, size_t n) {
    struct allocator *a = app->a;
    struct buf idb;
    buf_init(&idb, a);
    list_put(&idb, &app->accounts.items[account].id);
    str id = buf_str(&idb);
    struct tmail_err err;
    struct tmail_u32s unread = {0};
    for (size_t k = 0; k < n; k++) {
        if (tmail_app_unread_among(app, account, folder, &uids[k], 1) > 0) {
            tmail_u32s_push(&unread, uids[k], a);
        }
    }
    // Noted and off the list by one change, which leaves out what is no longer listed: moved since he was asked. Only
    // what was noted is deleted: the server is asked for it until it is made there, though this window or this PC is gone.
    struct tmail_u32s noted = {0};
    bool answered = tmail_store_add_pending_deletes(&app->store, id, folder, uidvalidity, uids, n, &noted, a, &err) ==
                    status_ok;
    if (!answered) {
        (void)deletes_noted(app, id, folder, uidvalidity, &noted, &err);
    }
    struct tmail_u32s gone = {0};
    uint32_t gone_unread = 0;
    for (size_t k = 0; k < n; k++) {
        if (tmail_u32s_has(&noted, uids[k])) {
            tmail_u32s_push(&gone, uids[k], a);
            gone_unread += tmail_u32s_has(&unread, uids[k]) ? 1 : 0;
        }
    }
    if (gone.len > 0) {
        struct tmail_keys keys = {0};
        keys_of(account, folder, gone.items, gone.len, &keys, a);
        // Gone for good: the changes kept about them keep nothing of them.
        tmail_app_stored(STR("forget_changed"),
                         tmail_store_forget_changed(&app->store, id, folder, gone.items, gone.len, &err), &err);
        tmail_app_stored(STR("remove"), tmail_store_remove(&app->store, id, folder, gone.items, gone.len, &err), &err);
        tmail_app_note_removed(app, account, folder, gone.len, gone_unread);
        tmail_app_take_off_list(app, keys.items, keys.len);
        struct buf said;
        buf_init(&said, a);
        tmail_plural(gone.len, STR("message"), &said);
        tmail_app_infof(app, "%.*s deleted", (int)said.len, said.ptr);
        buf_drop(&said);
        tmail_keys_drop(&keys);
    }
    if (gone.len < n) {
        tmail_app_reload(app);
        say_not_deleted(app, gone.len, n, answered);
    }
    bool known = answered || gone.len == n;
    tmail_u32s_drop(&gone);
    tmail_u32s_drop(&noted);
    tmail_u32s_drop(&unread);
    buf_drop(&idb);
    return known;
}

void tmail_app_move_to_role(struct tmail_app *app, enum tmail_folder_role role) {
    if (tmail_app_reading_archive(app)) {
        return;
    }
    struct allocator *a = app->a;
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    struct tmail_groups groups = {0};
    tmail_app_grouped(targets.items, targets.len, &groups, a);
    for (size_t g = 0; g < groups.len; g++) {
        struct tmail_group *group = &groups.items[g];
        size_t account = group->account;
        const struct tmail_app_account *acc = &app->accounts.items[account];
        const struct tmail_folder *target = tmail_app_folder_for(acc, role);
        if (target == nullptr && role == tmail_folder_archive) { // Gmail archives to All Mail.
            target = tmail_app_folder_for(acc, tmail_folder_all);
        }
        if (!tmail_app_folders_known(acc)) {
            tmail_app_unreached(app, "Not moved");
            break;
        }
        if (target == nullptr) {
            const char *what = role == tmail_folder_junk ? "junk" : "archive";
            struct buf name;
            buf_init(&name, a);
            tmail_app_account_name(app, account, &name);
            tmail_app_errorf(app, "%.*s has no %s folder: %s_folder in ix's secret home/tuimail/accounts names it", (int)name.len, name.ptr,
                             what, what);
            buf_drop(&name);
            break;
        }
        if (str_eq(buf_str(&target->name), buf_str(&group->folder))) {
            continue;
        }
        struct buf to;
        buf_init(&to, a);
        list_put(&to, &target->name);
        bool moved = tmail_app_move_messages(app, account, buf_str(&group->folder), group->uids.items,
                                             group->uids.len, buf_str(&to));
        buf_drop(&to);
        if (!moved) {
            break;
        }
        struct buf said;
        buf_init(&said, a);
        tmail_plural(group->uids.len, STR("message"), &said);
        tmail_app_infof(app, "%.*s %s", (int)said.len, said.ptr,
                        role == tmail_folder_junk ? "marked as junk" : "archived");
        buf_drop(&said);
    }
    tmail_groups_drop(&groups);
    tmail_keys_drop(&targets);
}

void tmail_app_pick_folder(struct tmail_app *app) {
    if (tmail_app_reading_archive(app)) {
        return;
    }
    struct allocator *a = app->a;
    struct tmail_keys targets = {0};
    tmail_app_targets(app, &targets);
    struct tmail_groups groups = {0};
    tmail_app_grouped(targets.items, targets.len, &groups, a);
    tmail_keys_drop(&targets);
    if (groups.len != 1) {
        if (groups.len > 1) {
            tmail_app_error(app, STR("Move messages of one account and folder at a time"));
        }
        tmail_groups_drop(&groups);
        return;
    }
    struct tmail_group *group = &groups.items[0];
    uint32_t uidvalidity = 0;
    if (!tmail_app_folders_known(&app->accounts.items[group->account]) ||
        !tmail_app_uidvalidity_read(app, group->account, buf_str(&group->folder), &uidvalidity)) {
        tmail_app_unreached(app, "Not moved");
        tmail_groups_drop(&groups);
        return;
    }
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_move_to;
    p->account = group->account;
    buf_init(&p->folder, a);
    list_put(&p->folder, &group->folder);
    p->uids = group->uids; // moved
    group->uids = (struct tmail_u32s){0};
    p->uidvalidity = uidvalidity;
    const struct tmail_folders *folders = &app->accounts.items[p->account].folders;
    struct buf label;
    buf_init(&label, a);
    for (size_t k = 0; k < folders->len; k++) {
        const struct tmail_folder *f = &folders->items[k];
        if (!f->selectable || str_eq(buf_str(&f->name), buf_str(&p->folder))) {
            continue;
        }
        tmail_bufs_push(&p->targets, buf_str(&f->name), a);
        buf_clear(&label);
        tmail_folder_label(f, &label);
        tmail_bufs_push(&p->items, buf_str(&label), a);
    }
    buf_drop(&label);
    buf_init(&p->title, a);
    struct buf said;
    buf_init(&said, a);
    tmail_plural(p->uids.len, STR("message"), &said);
    buf_format(&p->title, " Move %.*s to ", (int)said.len, said.ptr);
    buf_drop(&said);
    tmail_groups_drop(&groups);
    tmail_app_picker_close(app);
    app->picker = p;
}
