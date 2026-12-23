// app.rs's tests of the list, the reader, flags, tags and undo carried over: an app on the demo's
// first account and mail, in memory, connecting nowhere.
#include "../src/app.h"

#include <platform/test_waited.h>
#include <stdio.h>
#include <string.h>

#include "archived.h"
#include "alone.h"
#include "check.h"
#include "platform/core.h"
#include "platform/file.h"

// What the app last sent a worker (the Rust's test_sent's last).
struct sent {
    bool any;
    size_t account;
    enum tmail_request_kind kind;
    char folder[64];
    char to[64];
    char tag[64];
    bool on;
    uint32_t uidvalidity;
    uint32_t floor;
    uint32_t uids[8];
    size_t n_uids;
    char moved_id[128];
    uint32_t moved_size;
    size_t n_moved;
};

static void copy_text(char *dst, size_t cap, const struct buf *src) {
    size_t n = src->len < cap - 1 ? src->len : cap - 1;
    if (n > 0) { // an empty buf may own nothing
        memcpy(dst, src->ptr, n);
    }
    dst[n] = 0;
}

static void on_sent(void *self, size_t account, const struct tmail_request *r) {
    struct sent *s = self;
    *s = (struct sent){.any = true, .account = account, .kind = r->kind, .on = r->on};
    copy_text(s->folder, sizeof s->folder, &r->folder);
    copy_text(s->to, sizeof s->to, &r->to);
    copy_text(s->tag, sizeof s->tag, &r->tag);
    s->uidvalidity = r->uidvalidity;
    s->floor = r->floor;
    for (size_t i = 0; i < r->uids.len && i < 8; i++) {
        s->uids[s->n_uids++] = r->uids.items[i];
    }
    s->n_moved = r->moved.len;
    if (r->moved.len > 0) {
        copy_text(s->moved_id, sizeof s->moved_id, &r->moved.items[0].id);
        s->moved_size = r->moved.items[0].size;
    }
}

static struct sent last;

// app(): the demo's first account, an empty store, the default settings.
static void app_new(struct tmail_app *app) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    struct tmail_store store;
    alone_store(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 1, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    app->icons = tmail_icons_plain;
    app->has_status = false;
    buf_clear(&app->status.text);
    last = (struct sent){0};
    app->sent = (struct tmail_app_sent){.self = &last, .sent = on_sent};
}

// with_mail(): the demo's mail, its folders read back.
static void with_mail(struct tmail_app *app) {
    tmail_demo_fill(&app->store, &app->accounts.items[0].account);
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        struct tmail_folders folders = {0};
        struct tmail_err err;
        CHECK(tmail_store_folders(&app->store, buf_str(&acc->id), &folders, app->a, &err) == status_ok);
        tmail_folders_drop(&acc->folders);
        acc->folders = folders;
    }
    tmail_app_reload(app);
}

static struct tui_key_event key_char(uint32_t ch) {
    return tui_key_new(tui_char(ch), 0);
}

static struct tui_key_event key_of(enum tui_key k) {
    return tui_key_new(tui_key_code(k), 0);
}

static void press(struct tmail_app *app, uint32_t ch) {
    tmail_app_on_key(app, key_char(ch));
}

static void type(struct tmail_app *app, const char *text) {
    for (size_t i = 0; text[i] != 0; i++) {
        press(app, (unsigned char)text[i]);
    }
}

static bool subject_is(const struct tmail_app *app, size_t i, const char *want) {
    return i < app->items.len && str_eq(buf_str(&app->items.items[i].message.summary.subject), str_from(want));
}

static bool listed(const struct tmail_app *app, const char *subject) {
    for (size_t i = 0; i < app->items.len; i++) {
        if (subject_is(app, i, subject)) {
            return true;
        }
    }
    return false;
}

static size_t position(const struct tmail_app *app, const char *subject) {
    for (size_t i = 0; i < app->items.len; i++) {
        if (subject_is(app, i, subject)) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool status_is(const struct tmail_app *app, const char *want) {
    return app->has_status && str_eq(buf_str(&app->status.text), str_from(want));
}

static bool status_starts(const struct tmail_app *app, const char *want) {
    return app->has_status && str_starts_with(buf_str(&app->status.text), str_from(want));
}

static void open_folder(struct tmail_app *app, const char *folder) {
    struct tmail_app_place place = {.account = 0};
    buf_init(&place.folder, app->a);
    buf_put(&place.folder, str_from(folder));
    tmail_app_open_place(app, &place);
}

static const struct tmail_folder *folder_of(const struct tmail_app *app, enum tmail_folder_role role) {
    return tmail_app_folder_for(&app->accounts.items[0], role);
}

// Past the time a question ignores keys in.
static void past_grace(struct tmail_app *app) {
    uint64_t now = platform_timer_ms();
    app->confirm_at = now > TMAIL_AGENT_GRACE ? now - TMAIL_AGENT_GRACE : 0;
}

// The message as the cache has it.
static bool stored(struct tmail_app *app, str folder, uint32_t uid, struct tmail_message *out) {
    bool found = false;
    struct tmail_err err;
    return tmail_store_message(&app->store, buf_str(&app->accounts.items[0].id), folder, uid, out, &found, app->a,
                               &err) == status_ok &&
           found;
}

static bool only_tag(const struct tmail_flags *flags, const char *tag) {
    return flags->tags.len == 1 && str_eq(buf_str(&flags->tags.items[0]), str_from(tag));
}

static size_t in_folder(struct tmail_app *app, const char *folder) {
    open_folder(app, folder);
    return app->items.len;
}

static void wait_for_layout(struct tmail_app *app) {
    uint64_t until = platform_timer_ms() + 10'000;
    while (platform_timer_ms() < until) {
        const struct tmail_app_reader *r = app->reader;
        if (r != nullptr && !r->has_pending && (r->has_body || r->has_error)) {
            return;
        }
        (void)tmail_app_wait_event(app, 100);
    }
}

static void the_inbox_opens_first_with_its_mail(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(!app.place.all_inboxes && app.place.account == 0 && str_eq(buf_str(&app.place.folder), STR("INBOX")));
    CHECK(subject_is(&app, 0, "Lunch tomorrow?"));
    CHECK(app.items.len == 20);
    tmail_app_drop(&app);
}

static void reading_marks_read_and_keys_change_flags(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 2);
    app.focus = tmail_focus_list;
    app.selected = 0;
    tmail_app_open_selected(&app, true);
    wait_for_layout(&app);
    CHECK(app.reader != nullptr && app.reader->has_body);
    CHECK(app.items.items[0].message.flags.seen);
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 1);
    press(&app, 'u');
    CHECK(!app.items.items[0].message.flags.seen);
    press(&app, 's');
    CHECK(app.items.items[0].message.flags.flagged);
    struct tmail_message m;
    CHECK(stored(&app, STR("INBOX"), app.items.items[0].message.uid, &m));
    CHECK(m.flags.flagged && !m.flags.seen);
    tmail_message_drop(&m);
    tmail_app_drop(&app);
}

static void delete_moves_to_trash_and_from_trash_asks_first(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    size_t before = app.items.len;
    press(&app, 'd');
    CHECK(app.items.len == before - 1);
    CHECK(!listed(&app, "Lunch tomorrow?"));
    open_folder(&app, "Trash");
    CHECK(app.items.len == 1 && subject_is(&app, 0, "Lunch tomorrow?"));
    press(&app, 'd');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_delete_forever);
    past_grace(&app);
    press(&app, 'y');
    CHECK(app.items.len == 0);
    tmail_app_drop(&app);
}

static void quitting_with_changes_on_their_way_asks_first(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.accounts.items[0].waiting = 2;
    press(&app, 'q');
    CHECK(!app.quit);
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_quit && app.confirm->waiting == 2);
    past_grace(&app);
    press(&app, 'n');
    CHECK(!app.quit); // stays
    app.accounts.items[0].waiting = 0;
    press(&app, 'q');
    CHECK(app.quit); // nothing waiting: quits at once
    tmail_app_drop(&app);
}

static void deleting_from_several_folders_asks_about_each_that_needs_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    uint32_t a = app.items.items[0].message.uid;
    uint32_t b = app.items.items[1].message.uid;
    char b_subject[128];
    copy_text(b_subject, sizeof b_subject, &app.items.items[1].message.summary.subject);
    tmail_app_move_messages(&app, 0, STR("INBOX"), &a, 1, STR("Trash"));
    tmail_app_move_messages(&app, 0, STR("INBOX"), &b, 1, STR("Website"));
    struct tmail_keys marked = {0};
    static const char *const folders[] = {"Website", "Trash"};
    for (size_t f = 0; f < 2; f++) {
        open_folder(&app, folders[f]);
        for (size_t i = 0; i < app.items.len; i++) {
            const struct tmail_item *it = &app.items.items[i];
            tmail_keys_add(&marked, it->account, buf_str(&it->message.folder), it->message.uid, app.a);
        }
    }
    CHECK(marked.len == 2);
    tmail_keys_drop(&app.marked);
    app.marked = marked;
    app.focus = tmail_focus_list;
    press(&app, 'd');
    // Trash's asks; Website's, which comes after it, isn't left behind.
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_delete_forever &&
          str_eq(buf_str(&app.confirm->folder), STR("Trash")));
    CHECK(in_folder(&app, "Website") == 0);
    past_grace(&app);
    press(&app, 'y');
    open_folder(&app, "Trash");
    CHECK(app.items.len == 1 && subject_is(&app, 0, b_subject));
    tmail_app_drop(&app);
}

static void marking_read_counts_only_those_that_were_unread(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 2);
    struct tmail_key keys[2] = {0};
    size_t found = 0;
    for (bool want_seen = false; found < 2; want_seen = true) {
        for (size_t i = 0; i < app.items.len; i++) {
            const struct tmail_item *it = &app.items.items[i];
            if (it->message.flags.seen == want_seen) {
                keys[found] = (struct tmail_key){.account = 0, .folder = it->message.folder, .uid = it->message.uid};
                found++;
                break;
            }
        }
    }
    tmail_app_set_flag(&app, keys, 2, tmail_flag_seen, true);
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 1);
    tmail_app_set_flag(&app, keys, 2, tmail_flag_seen, false);
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 3);
    tmail_app_drop(&app);
}

static struct tmail_event *need_password(void) {
    static struct tmail_event e;
    tmail_event_init(&e, tmail_event_state, alloc_heap());
    e.state.kind = tmail_state_need_password;
    e.state.refused = true;
    return &e;
}

// Was a_password_prompt_put_off_isnt_opened_again_on_its_own; passwords are dropped (ORD-362): an
// account the server refused says to sign in, and no prompt takes the keys.
static void an_account_refused_says_to_sign_in(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    tmail_app_on_worker(&app, 0, need_password());
    CHECK(app.prompt == nullptr);
    CHECK(app.status.error && status_starts(&app, "work needs you to sign in"));
    tmail_app_drop(&app);
}

static void marked_messages_move_together(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    size_t before = app.items.len;
    press(&app, ' ');
    press(&app, ' ');
    CHECK(app.marked.len == 2);
    press(&app, 'e');
    CHECK(app.items.len == before - 2);
    CHECK(app.marked.len == 0);
    open_folder(&app, "Archive");
    CHECK(app.items.len == 2);
    press(&app, 'm');
    CHECK(app.picker != nullptr);
    if (app.picker != nullptr) {
        bool website = false;
        bool archive = false;
        for (size_t i = 0; i < app.picker->items.len; i++) {
            str item = buf_str(&app.picker->items.items[i]);
            website = website || str_eq(item, STR("Website"));
            archive = archive || str_eq(item, STR("Archive"));
        }
        CHECK(website && !archive);
    }
    tmail_app_drop(&app);
}

static void search_finds_by_sender_and_esc_ends_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    size_t before = app.items.len;
    tmail_app_run_command(&app, STR("search"));
    CHECK(app.prompt != nullptr);
    type(&app, "bob q3");
    tmail_app_on_key(&app, key_of(tui_key_enter));
    CHECK(app.has_search && str_eq(buf_str(&app.search), STR("bob q3")));
    CHECK(app.items.len == 1 && subject_is(&app, 0, "Quarterly numbers"));
    tmail_app_on_key(&app, key_of(tui_key_esc));
    CHECK(!app.has_search);
    CHECK(app.items.len == before);
    tmail_app_drop(&app);
}

static void a_delete_for_good_is_kept_until_the_server_has_made_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    str id = buf_str(&app.accounts.items[0].id);
    struct tmail_messages newest = {0};
    struct tmail_err err;
    CHECK(tmail_store_messages(&app.store, id, STR("INBOX"), 1, &newest, app.a, &err) == status_ok);
    uint32_t uid = newest.len > 0 ? newest.items[0].uid : 0;
    tmail_messages_drop(&newest);
    CHECK(tmail_app_delete_forever(&app, 0, STR("INBOX"), 0, &uid, 1));
    struct tmail_pending_deletes pending = {0};
    CHECK(tmail_store_pending_deletes(&app.store, id, &pending, app.a, &err) == status_ok);
    CHECK(pending.len == 1 && str_eq(buf_str(&pending.items[0].folder), STR("INBOX")) &&
          pending.items[0].uidvalidity == 0 && pending.items[0].uids.len == 1 && pending.items[0].uids.items[0] == uid);
    tmail_pending_deletes_drop(&pending);
    struct tmail_event *e = ALLOC(app.a, struct tmail_event, 1);
    tmail_event_init(e, tmail_event_deleted, app.a);
    buf_put(&e->folder, STR("INBOX"));
    tmail_u32s_push(&e->uids, uid, app.a);
    e->all = true;
    tmail_app_on_worker(&app, 0, e);
    ALLOC_DROP(app.a, e, 1);
    CHECK(tmail_store_pending_deletes(&app.store, id, &pending, app.a, &err) == status_ok);
    CHECK(pending.len == 0);
    tmail_pending_deletes_drop(&pending);
    tmail_app_drop(&app);
}

static void pasted_keys_are_not_run_as_commands(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    size_t before = app.items.len;
    struct tui_event events[7];
    const char *keys = "ddddxyz";
    for (size_t i = 0; i < 7; i++) {
        events[i] = (struct tui_event){.kind = tui_event_key, .key = key_char((unsigned char)keys[i])};
    }
    tmail_app_on_terminal_events(&app, events, 7);
    CHECK(app.items.len == before); // nothing deleted
    tmail_app_drop(&app);
}

static void folders_nest_under_their_parents_and_gmail_parents_hide(void) {
    struct allocator *a = alloc_heap();
    static const struct {
        const char *name;
        enum tmail_folder_role role;
        bool selectable;
    } list[] = {
        {"INBOX", tmail_folder_inbox, true},     {"[Gmail]", tmail_folder_none, false},
        {"[Gmail]/Sent Mail", tmail_folder_sent, true}, {"Work", tmail_folder_none, true},
        {"Work/2026", tmail_folder_none, true},
    };
    struct tmail_folders folders = {0};
    for (size_t i = 0; i < 5; i++) {
        struct tmail_folder *f = DECL_PUSH(folders, a);
        buf_init(&f->name, a);
        buf_put(&f->name, str_from(list[i].name));
        buf_init(&f->shown, a);
        buf_put(&f->shown, str_from(list[i].name));
        buf_init(&f->delimiter, a);
        buf_put(&f->delimiter, STR("/"));
        f->has_delimiter = true;
        f->role = list[i].role;
        f->selectable = list[i].selectable;
    }
    struct tmail_folder_rows rows = {0};
    tmail_folder_rows(folders.items, folders.len, &rows, a);
    static const struct tmail_folder_row want[] = {{0, 0}, {2, 0}, {3, 0}, {4, 1}};
    CHECK(rows.len == 4);
    for (size_t i = 0; i < rows.len && i < 4; i++) {
        CHECK(rows.items[i].index == want[i].index && rows.items[i].depth == want[i].depth);
    }
    tmail_folder_rows_drop(&rows);
    struct buf label;
    buf_init(&label, a);
    tmail_folder_label(&folders.items[2], &label);
    CHECK(str_eq(buf_str(&label), STR("Sent Mail")));
    buf_clear(&label);
    tmail_folder_label(&folders.items[0], &label);
    CHECK(str_eq(buf_str(&label), STR("Inbox")));
    buf_drop(&label);
    tmail_folders_drop(&folders);
}

// pick_tag(): t, then the tag (or, with nullptr, a new one).
static void pick_tag(struct tmail_app *app, const char *tag) {
    press(app, 't');
    struct tmail_picker *p = app->picker;
    CHECK(p != nullptr && p->kind == tmail_picker_tag);
    if (p == nullptr) {
        return;
    }
    CHECK(p->items.len == p->tags.len + 1);
    size_t n = p->tags.len;
    for (size_t i = 0; tag != nullptr && i < p->tags.len; i++) {
        if (str_eq(buf_str(&p->tags.items[i]), str_from(tag))) {
            n = i;
        }
    }
    CHECK(tag == nullptr || n < p->tags.len);
    p->selected = n;
    tmail_app_on_key(app, key_of(tui_key_enter));
}

static bool sent_tag(const char *tag, bool on, uint32_t uid) {
    return last.any && last.account == 0 && last.kind == tmail_request_tag && strcmp(last.folder, "INBOX") == 0 &&
           last.n_uids == 1 && last.uids[0] == uid && strcmp(last.tag, tag) == 0 && last.on == on;
}

// The tag picker's line for tag, the picker closed again.
static bool picker_mark(struct tmail_app *app, const char *want) {
    press(app, 't');
    bool found = false;
    for (size_t i = 0; app->picker != nullptr && i < app->picker->items.len; i++) {
        found = found || str_eq(buf_str(&app->picker->items.items[i]), str_from(want));
    }
    tmail_app_on_key(app, key_of(tui_key_esc));
    return found;
}

static void t_puts_a_tag_on_and_takes_it_off_here_and_on_the_server(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    uint32_t uid = app.items.items[0].message.uid;
    CHECK(app.items.items[0].message.flags.tags.len == 0);
    pick_tag(&app, "work");
    CHECK(only_tag(&app.items.items[0].message.flags, "work"));
    struct tmail_message m;
    CHECK(stored(&app, STR("INBOX"), uid, &m) && only_tag(&m.flags, "work")); // kept
    tmail_message_drop(&m);
    CHECK(sent_tag("work", true, uid));
    // On every one picked: it comes off.
    CHECK(picker_mark(&app, "✓ work"));
    pick_tag(&app, "work");
    CHECK(app.items.items[0].message.flags.tags.len == 0);
    CHECK(sent_tag("work", false, uid));
    CHECK(picker_mark(&app, "  work"));
    tmail_app_drop(&app);
}

static void a_new_tag_is_typed_and_one_that_cant_be_is_refused(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    uint32_t uid = app.items.items[0].message.uid;
    pick_tag(&app, nullptr);
    CHECK(app.prompt != nullptr && app.prompt->kind == tmail_prompt_tag);
    type(&app, "To Read");
    tmail_app_on_key(&app, key_of(tui_key_enter));
    struct tmail_message m;
    CHECK(stored(&app, STR("INBOX"), uid, &m) && only_tag(&m.flags, "to-read"));
    tmail_message_drop(&m);
    CHECK(status_is(&app, "1 message tagged to-read"));
    pick_tag(&app, nullptr);
    type(&app, "a(b");
    tmail_app_on_key(&app, key_of(tui_key_enter));
    CHECK(app.status.error && status_starts(&app, "A tag is"));
    CHECK(stored(&app, STR("INBOX"), uid, &m) && only_tag(&m.flags, "to-read"));
    tmail_message_drop(&m);
    tmail_app_drop(&app);
}

static bool search_gives(struct tmail_app *app, const char *query, const char *only) {
    tmail_app_run_search(app, str_from(query));
    return only == nullptr ? app->items.len == 0 : app->items.len == 1 && subject_is(app, 0, only);
}

static void a_tag_word_finds_tagged_mail_in_the_cache(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(search_gives(&app, "tag:work", "Quarterly numbers"));
    CHECK(search_gives(&app, "tag:work numbers", "Quarterly numbers"));
    CHECK(search_gives(&app, "tag:work lunch", nullptr));
    CHECK(search_gives(&app, "tag:nothing", nullptr));
    tmail_app_drop(&app);
}

static bool seen_are(const struct tmail_app *app, bool a, bool b, bool c) {
    return app->items.len >= 3 && app->items.items[0].message.flags.seen == a &&
           app->items.items[1].message.flags.seen == b && app->items.items[2].message.flags.seen == c;
}

static void z_undoes_the_last_change_and_only_what_it_changed(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    CHECK(seen_are(&app, false, false, true));
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 2);
    for (size_t i = 0; i < 3; i++) {
        const struct tmail_item *it = &app.items.items[i];
        tmail_keys_add(&app.marked, it->account, buf_str(&it->message.folder), it->message.uid, app.a);
    }
    press(&app, 'u');
    CHECK(seen_are(&app, true, true, true));
    press(&app, 'z');
    CHECK(seen_are(&app, false, false, true));
    CHECK(folder_of(&app, tmail_folder_inbox)->unread == 2);
    CHECK(status_is(&app, "Undone: 3 messages marked read"));
    press(&app, 'z');
    CHECK(status_is(&app, "Nothing to undo"));
    tmail_app_drop(&app);
}

// What's asked of each account's server.
struct sends {
    size_t tags[2];
    size_t other;
};

static void count_sends(void *self, size_t account, const struct tmail_request *r) {
    struct sends *s = self;
    if (r->kind == tmail_request_tag && account < 2) {
        s->tags[account]++;
    } else {
        s->other++;
    }
}

// app.rs's marked_messages_are_tagged_together_and_pop3_tags_stay_here, with two IMAP accounts:
// the Rust's second is POP3, whose tags stay in the store, and the C has no POP3, so both servers
// are told here.
static void marked_messages_are_tagged_together(void) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    tmail_demo_accounts(&accounts, a);
    buf_clear(&accounts.items[1].name);
    buf_put(&accounts.items[1].name, STR("home"));
    buf_clear(&accounts.items[1].email);
    buf_put(&accounts.items[1].email, STR("sam@home.example"));
    struct tmail_store store;
    alone_store(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    struct tmail_app app;
    tmail_app_init(&app, a, &store, &settings, accounts.items, 2, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    app.icons = tmail_icons_plain;
    tmail_demo_fill(&app.store, &app.accounts.items[1].account);
    with_mail(&app);
    struct tmail_app_place place = {.all_inboxes = true};
    buf_init(&place.folder, app.a);
    tmail_app_open_place(&app, &place);
    app.focus = tmail_focus_list;
    size_t picked[2] = {0};
    for (size_t i = 0; i < app.items.len; i++) {
        const struct tmail_item *it = &app.items.items[i];
        if (it->account < 2 && picked[it->account] < 2 - it->account) {
            picked[it->account]++;
            tmail_keys_add(&app.marked, it->account, buf_str(&it->message.folder), it->message.uid, app.a);
        }
    }
    CHECK(app.marked.len == 3 && picked[1] == 1); // one of home's among them
    struct tmail_keys marked = {0};
    for (size_t i = 0; i < app.marked.len; i++) {
        tmail_keys_add(&marked, app.marked.items[i].account, buf_str(&app.marked.items[i].folder),
                       app.marked.items[i].uid, app.a);
    }
    struct sends sends = {0};
    app.sent = (struct tmail_app_sent){.self = &sends, .sent = count_sends};
    pick_tag(&app, "work");
    for (size_t i = 0; i < marked.len; i++) {
        const struct tmail_key *k = &marked.items[i];
        struct tmail_message m;
        bool found = false;
        struct tmail_err err;
        CHECK(tmail_store_message(&app.store, buf_str(&app.accounts.items[k->account].id), buf_str(&k->folder), k->uid,
                                  &m, &found, app.a, &err) == status_ok &&
              found);
        if (found) {
            CHECK(only_tag(&m.flags, "work"));
            tmail_message_drop(&m);
        }
    }
    CHECK(app.marked.len == 0);
    CHECK(sends.tags[0] >= 1 && sends.tags[1] >= 1 && sends.other == 0); // each server told, of tags alone
    tmail_keys_drop(&marked);
    last = (struct sent){0};
    tmail_app_drop(&app);
}

static void changes_are_undone_newest_first(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    uint32_t uid = app.items.items[0].message.uid;
    pick_tag(&app, "work");
    press(&app, 's');
    CHECK(app.items.items[0].message.flags.flagged);
    press(&app, 'z');
    CHECK(!app.items.items[0].message.flags.flagged);
    CHECK(only_tag(&app.items.items[0].message.flags, "work"));
    press(&app, 'z');
    CHECK(app.items.items[0].message.flags.tags.len == 0);
    struct tmail_message m;
    CHECK(stored(&app, STR("INBOX"), uid, &m) && m.flags.tags.len == 0);
    tmail_message_drop(&m);
    CHECK(sent_tag("work", false, uid));
    tmail_app_drop(&app);
}

static void undoing_a_move_brings_back_only_what_it_moved(void) {
    // Two messages with one Message-ID (the sender writes it): the first put in Trash, then the
    // second; undoing the second's move leaves the first there.
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    str id = buf_str(&app.accounts.items[0].id);
    static const char *const subjects[] = {"P: sign in again", "B: weekly newsletter"};
    struct buf raw;
    buf_init(&raw, app.a);
    for (size_t i = 0; i < 2; i++) {
        buf_clear(&raw);
        buf_format(&raw,
                   "From: Mallory <m@evil.example>\r\nSubject: %s\r\nDate: Mon, 1 Jan 2035 00:00:00 +0000\r\n"
                   "Message-ID: <dup@evil.example>\r\n\r\nhi\r\n",
                   subjects[i]);
        struct tmail_flags flags = {0};
        uint32_t uid = 0;
        struct tmail_err err;
        CHECK(tmail_store_add_local(&app.store, id, STR("INBOX"), buf_str(&raw), &flags, &uid, &err) ==
              status_ok);
    }
    buf_drop(&raw);
    tmail_app_reload(&app);
    app.focus = tmail_focus_list;
    for (size_t i = 0; i < 2; i++) {
        app.selected = position(&app, subjects[i]);
        CHECK(app.selected != SIZE_MAX);
        press(&app, 'd');
    }
    press(&app, 'z');
    CHECK(listed(&app, "B: weekly newsletter"));
    CHECK(!listed(&app, "P: sign in again"));
    struct tmail_messages kept = {0};
    struct tmail_err err;
    CHECK(tmail_store_messages(&app.store, id, buf_str(&folder_of(&app, tmail_folder_trash)->name), 100, &kept, app.a,
                               &err) == status_ok);
    CHECK(kept.len == 1 && str_eq(buf_str(&kept.items[0].summary.subject), STR("P: sign in again")));
    tmail_messages_drop(&kept);
    tmail_app_drop(&app);
}

static void a_message_moved_to_trash_comes_back_with_z(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    uint32_t total = folder_of(&app, tmail_folder_inbox)->total;
    press(&app, 'd');
    CHECK(folder_of(&app, tmail_folder_inbox)->total == total - 1);
    press(&app, 'z');
    CHECK(status_is(&app, "Undone: 1 message moved to Trash"));
    CHECK(folder_of(&app, tmail_folder_inbox)->total == total);
    CHECK(subject_is(&app, 0, "Lunch tomorrow?"));
    CHECK(in_folder(&app, "Trash") == 0);
    tmail_app_drop(&app);
}

static void on_the_server_a_move_is_undone_by_where_it_put_the_mail(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.demo = false;
    app.focus = tmail_focus_list;
    app.selected = 0;
    char message_id[128];
    copy_text(message_id, sizeof message_id, &app.items.items[0].message.summary.message_id);
    uint32_t size = app.items.items[0].message.size;
    CHECK(message_id[0] != 0);
    press(&app, 'e');
    CHECK(last.any && last.kind == tmail_request_move && strcmp(last.to, "Archive") == 0);
    struct sent move = last;
    // Before the server has made it, where it went isn't known.
    press(&app, 'z');
    CHECK(app.has_status && app.status.error);
    CHECK(last.kind == tmail_request_move);
    struct tmail_event *e = ALLOC(app.a, struct tmail_event, 1);
    tmail_event_init(e, tmail_event_moved, app.a);
    buf_put(&e->folder, str_from(move.folder));
    e->uidvalidity = move.uidvalidity;
    for (size_t i = 0; i < move.n_uids; i++) {
        tmail_u32s_push(&e->uids, move.uids[i], app.a);
    }
    buf_put(&e->to, str_from(move.to));
    e->to_uidvalidity = 77;
    e->floor = 501;
    tmail_app_on_worker(&app, 0, e);
    press(&app, 'z');
    CHECK(last.kind == tmail_request_move_back && strcmp(last.folder, "Archive") == 0 && last.uidvalidity == 77 &&
          last.floor == 501 && strcmp(last.to, "INBOX") == 0 && last.n_moved == 1 &&
          strcmp(last.moved_id, message_id) == 0 && last.moved_size == size);
    // The server didn't find it there any more.
    tmail_event_init(e, tmail_event_moved_back, app.a);
    buf_put(&e->folder, STR("Archive"));
    buf_put(&e->to, STR("INBOX"));
    e->count = 1;
    tmail_app_on_worker(&app, 0, e);
    ALLOC_DROP(app.a, e, 1);
    CHECK(app.has_status && app.status.error && status_starts(&app, "1 of them"));
    tmail_app_drop(&app);
}

static void the_changes_list_undoes_the_one_picked(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    press(&app, 's');
    app.selected = 1;
    press(&app, 's');
    press(&app, 'Z');
    CHECK(app.picker != nullptr && app.picker->items.len == 2);
    if (app.picker != nullptr && app.picker->items.len == 2) {
        CHECK(str_ends_with(buf_str(&app.picker->items.items[0]), STR("you: 1 message starred")));
        app.picker->selected = 1;
    }
    tmail_app_on_key(&app, key_of(tui_key_enter));
    CHECK(!app.items.items[0].message.flags.flagged);
    CHECK(app.items.items[1].message.flags.flagged);
    press(&app, 'Z');
    CHECK(app.picker != nullptr && app.picker->items.len == 2 &&
          str_ends_with(buf_str(&app.picker->items.items[1]), STR("(undone)")));
    tmail_app_drop(&app);
}

// What a sign-in's thread posts when the browser is done: tokens, or why not.
static void signed_in(struct tmail_app *app, const char *error) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_signed_in);
    buf_put(&e->account, buf_str(&app->accounts.items[0].id));
    e->ok = error == nullptr;
    if (e->ok) {
        tmail_tokens_init(&e->tokens);
        e->has_tokens = true;
        buf_put(&e->tokens.access, STR("at"));
        buf_put(&e->tokens.refresh, STR("rt"));
    } else {
        buf_put(&e->error, str_from(error));
    }
    tmail_app_on_event(app, e);
}

static void p_signs_an_account_in_and_a_finished_sign_in_logs_in(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct tmail_account *acc = &app.accounts.items[0].account;
    buf_clear(&acc->host);
    buf_put(&acc->host, STR("outlook.office365.com"));
    acc->auth = tmail_auth_oauth2;
    // The demo's account has none: its buf is as decl left it.
    buf_drop(&acc->oauth_client_id);
    buf_init(&acc->oauth_client_id, alloc_heap());
    app.focus = tmail_focus_sidebar;
    app.sidebar_selected = 1;
    press(&app, 'P');
    // No app built in to sign in as (TMAIL_MICROSOFT_CLIENT_ID is empty).
    CHECK(app.has_status && app.status.error &&
          str_find(buf_str(&app.status.text), STR("can't sign in")) < app.status.text.len);
    CHECK(app.prompt == nullptr); // no password to type
    // With an app to sign in as, the browser's sign-in starts; not in the demo, whose accounts are
    // made up.
    buf_put(&acc->oauth_client_id, STR("my-app"));
    press(&app, 'P');
    CHECK(status_is(&app, "The demo doesn't sign in"));
    CHECK(app.signing_in == nullptr);
    struct buf want;
    buf_init(&want, alloc_heap());
    tmail_app_account_name(&app, 0, &want);
    buf_put(&want, STR(": signed in"));
    signed_in(&app, nullptr);
    CHECK(app.signing_in == nullptr);
    CHECK(app.has_status && !app.status.error && str_eq(buf_str(&app.status.text), buf_str(&want)));
    CHECK(app.accounts.items[0].state.kind == tmail_state_connecting);
    signed_in(&app, "the sign-in was refused: no");
    CHECK(app.status.error && str_find(buf_str(&app.status.text), STR(": the sign-in was refused: no")) <
                                  app.status.text.len);
    buf_drop(&want);
    tmail_app_drop(&app);
}

// An app that ends while a sign-in waits in the browser gives it up: its thread is joined at once,
// not after the sign-in's time runs out.
static void an_app_that_ends_gives_a_waiting_sign_in_up(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.demo = false;
    struct tmail_account *acc = &app.accounts.items[0].account;
    buf_clear(&acc->host);
    buf_put(&acc->host, STR("outlook.office365.com"));
    acc->auth = tmail_auth_oauth2;
    buf_drop(&acc->oauth_client_id);
    buf_init(&acc->oauth_client_id, alloc_heap());
    buf_put(&acc->oauth_client_id, STR("my-app"));
    app.focus = tmail_focus_sidebar;
    app.sidebar_selected = 1;
    press(&app, 'P');
    CHECK(app.signing_in != nullptr);
    press(&app, 'P');
    CHECK(status_is(&app, "A sign-in is waiting in your browser"));
    struct platform_waited w;
    platform_waited_begin(&w);
    tmail_app_drop(&app);
    CHECK(platform_waited_end(&w) < 10'000);
}

// --- The command palette (palette.rs's tests) ---------------------------------------------------------

static void every_command_has_its_own_name_and_says_what_it_does(void) {
    for (size_t i = 0; i < tmail_commands_len; i++) {
        const struct tmail_command *command = &tmail_commands[i];
        for (size_t j = 0; j < i; j++) {
            CHECK(!str_eq(tmail_commands[j].name, command->name));
        }
        CHECK(command->what.len > 0);
        // Only the palette's own have no key.
        bool own = command->run == tmail_command_search || command->run == tmail_command_search_archive ||
                   command->run == tmail_command_info;
        CHECK((command->keys.len == 0) == own);
        CHECK(command->run != tmail_command_keys || (command->n > 0 && command->n <= 2));
    }
}

static size_t count_of(str text, str part) {
    size_t n = 0;
    for (size_t at = str_find(text, part); at < text.len; n++) {
        size_t next = str_find(str_slice(text, at + 1, text.len - at - 1), part);
        at = next < text.len - at - 1 ? at + 1 + next : text.len;
    }
    return n;
}

static void the_menu_has_every_command_and_says_why_one_cant_run(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_sidebar;
    struct buf menu;
    buf_init(&menu, alloc_heap());
    tmail_palette_menu(&app, &menu);
    size_t all = 0;
    for (size_t i = 0; i < tmail_commands_len; i++) {
        enum tmail_command_run run = tmail_commands[i].run;
        all += run != tmail_command_palette && run != tmail_command_info ? 1 : 0;
    }
    CHECK(count_of(buf_str(&menu), STR("\"action\":")) == all);
    CHECK(str_find(buf_str(&menu), STR("{\"name\":\"reply\",\"description\":\"r  ·  reply to the sender (not now: go "
                                        "to the messages first)\",\"action\":\"reply\"}")) < menu.len);
    // In each group what can run comes first.
    CHECK(str_starts_with(buf_str(&menu),
                          STR("[{\"name\":\"mail\",\"description\":\"\",\"children\":[{\"name\":\"search\",")));
    buf_drop(&menu);
    tmail_app_drop(&app);
}

static void a_command_does_what_its_key_does(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    bool before = app.items.items[0].message.flags.flagged;
    tmail_app_run_command(&app, STR("star"));
    CHECK(app.items.items[0].message.flags.flagged == !before);
    press(&app, 's');
    CHECK(app.items.items[0].message.flags.flagged == before);
    // gg: two presses.
    app.selected = 3;
    tmail_app_run_command(&app, STR("first"));
    CHECK(app.selected == 0);
    tmail_app_run_command(&app, STR("write a message"));
    CHECK(app.composer != nullptr);
    tmail_app_run_command(&app, STR("reply"));
    CHECK(app.status.error);
    CHECK(status_is(&app, "“reply” can't run now: close the message you're writing first"));
    tmail_app_drop(&app);
}

static void the_palette_opens_from_slash_and_from_ctrl_p_while_writing(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    press(&app, '/');
    CHECK(app.palette != nullptr && app.palette->kind == tmail_palette_open);
    tmail_app_on_key(&app, key_of(tui_key_esc));
    CHECK(app.palette == nullptr); // Esc closes it
    press(&app, '/');
    press(&app, 'j');
    // j didn't close it: it's typed into the search.
    CHECK(app.palette != nullptr && str_eq(fzt_str(&app.palette->frame.prompt.query), STR("j")));
    tmail_app_palette_close(&app);
    tmail_app_run_command(&app, STR("write a message"));
    CHECK(app.composer != nullptr);
    press(&app, '/');
    CHECK(app.palette == nullptr); // / is text while writing
    tmail_app_on_key(&app, tui_key_new(tui_char('p'), TUI_KEY_CONTROL));
    CHECK(app.palette != nullptr && app.palette->kind == tmail_palette_open);
    tmail_app_on_key(&app, key_of(tui_key_esc));
    CHECK(app.palette == nullptr);
    CHECK(app.composer != nullptr); // Esc closed the palette, not the composer
    tmail_app_run_command(&app, STR("info"));
    CHECK(app.palette != nullptr && app.palette->kind == tmail_palette_info);
    press(&app, 'x'); // any key closes it
    CHECK(app.palette == nullptr && app.composer != nullptr);
    tmail_app_drop(&app);
}

static void the_palette_finds_a_command_by_name_and_runs_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    press(&app, '/');
    type(&app, "write a message");
    tmail_app_on_key(&app, key_of(tui_key_enter));
    CHECK(app.palette == nullptr); // picking closes it
    CHECK(app.composer != nullptr);
    tmail_app_on_key(&app, key_of(tui_key_esc)); // nothing written: it closes
    CHECK(app.composer == nullptr);
    // Info is in fzt's `:` folder, found by its name.
    press(&app, '/');
    type(&app, "info");
    tmail_app_on_key(&app, key_of(tui_key_enter));
    CHECK(app.palette != nullptr && app.palette->kind == tmail_palette_info);
    tmail_app_palette_close(&app);
    // A new size lays it out again.
    press(&app, '/');
    app.palette_width = 80;
    app.palette_height = 4;
    tmail_app_after_draw(&app);
    CHECK(app.palette != nullptr && app.palette->width == 80 && app.palette->height == 4 &&
          app.palette->frame.rows.len > 0);
    tmail_app_drop(&app);
}

static bool fzt_said(struct tui_key_event key, const char *name, const char *ch) {
    struct fzt_key_event k;
    if (!tmail_fzt_key(key, &k)) {
        return false;
    }
    bool same = str_eq(fzt_str(&k.key), str_from(name)) && str_eq(fzt_str(&k.ch), str_from(ch));
    tmail_fzt_key_drop(&k);
    return same;
}

static void keys_reach_fzt_as_it_names_them(void) {
    CHECK(fzt_said(key_char('r'), "char", "r"));
    CHECK(fzt_said(tui_key_new(tui_char('R'), TUI_KEY_SHIFT), "char", "R"));
    CHECK(fzt_said(key_of(tui_key_enter), "enter", ""));
    CHECK(fzt_said(tui_key_new(tui_char('c'), TUI_KEY_CONTROL), "esc", ""));
    struct fzt_key_event k;
    CHECK(!tmail_fzt_key(tui_key_new(tui_char('d'), TUI_KEY_CONTROL), &k));
    CHECK(!tmail_fzt_key(tui_key_new(tui_fkey(1), 0), &k));
}

// The archive is tuimail's own records (TMAIL_ARCHIVE_FOLDER), as a wad seeds them: its words are made as it comes in,
// so a word of its text alone finds it, as the session's index did; it comes as a picker, each row
// its date, sender, subject and the first place it was, "deleted there" when it left it; and the one picked opens in
// the reader as the archive's copy. Nothing found is said.
static void the_archive_is_searched_and_read_from_its_records(void) {
    struct tmail_app app;
    app_new(&app);
    str account = buf_str(&app.accounts.items[0].id);
    str raw = STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nSubject: Boat insurance\r\n"
                  "Date: Thu, 03 Jan 2019 10:00:00 +0000\r\nMessage-ID: <boat@example.org>\r\n\r\n"
                  "The boat is moored at the harbour.\r\n");
    struct tmail_rec_archived_place places[] = {
        {.folder = STR("[Gmail]/All Mail"), .uidvalidity = 7, .uid = 30, .seen_at = 1546509800},
        {.folder = STR("INBOX"), .uidvalidity = 1, .uid = 12, .seen_at = 1546509700, .gone_at = 1550000000},
    };
    struct tmail_rec_message m = {
        .account = account,
        .uid = 42,
        .message_id = STR("boat@example.org"),
        .date = 1546509600,
        .from_name = STR("Ann Lee"),
        .from_addr = STR("ann@example.org"),
        .to_list = STR("you@example.org"),
        .subject = STR("Boat insurance"),
        .archived = {places, 2},
    };
    CHECK(archived_bring(&app.store, m, raw));
    // A long one, answering it: its last word past 512 KiB of its text.
    struct buf big;
    buf_init(&big, alloc_heap());
    buf_put(&big, STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nSubject: Re: Boat insurance\r\n"
                      "In-Reply-To: <boat@example.org>\r\n\r\n"));
    for (uint32_t i = 0; big.len < (size_t)700 << 10; i++) {
        buf_format(&big, "%08u made-up lines of a long letter about the boat and its insurance\r\n", i);
    }
    buf_put(&big, STR("zanzibarquokka\r\n"));
    m.uid = 43;
    m.subject = STR("Re: Boat insurance");
    CHECK(archived_bring(&app.store, m, buf_str(&big)));
    buf_drop(&big);
    const struct tmail_command *command = tmail_command_find(STR("search the archive"));
    CHECK(command != nullptr && tmail_command_unavailable(&app, command).len == 0);
    // The long one's last word finds it; its record answers the first, as mail synced does.
    tmail_app_search_archive(&app, STR("zanzibarquokka"));
    CHECK(app.picker != nullptr && app.picker->ids.len == 1 && app.picker->ids.items[0] == 43);
    struct tmail_message answer;
    struct tmail_err err;
    bool found = false;
    CHECK(tmail_store_message(&app.store, account, STR(TMAIL_ARCHIVE_FOLDER), 43, &answer, &found, alloc_heap(), &err) ==
              status_ok &&
          found);
    if (found) {
        CHECK(str_eq(buf_str(&answer.summary.in_reply_to), STR("boat@example.org")) && answer.preview.len > 0);
        tmail_message_drop(&answer);
    }
    tmail_app_search_archive(&app, STR("ann harbour"));
    CHECK(app.picker != nullptr && app.picker->kind == tmail_picker_archive);
    if (app.picker != nullptr) {
        CHECK(app.picker->ids.len == 1 && app.picker->ids.items[0] == 42 && app.picker->targets.len == 1);
        str row = buf_str(&app.picker->items.items[0]);
        CHECK(str_starts_with(row, STR("2019-01-0")));
        CHECK(str_find(row, STR("  Ann Lee <ann@example.org>  Boat insurance  (")) < row.len);
        CHECK(str_ends_with(row, STR(" \xC2\xB7 INBOX, deleted there)")));
        CHECK(str_eq(buf_str(&app.picker->title), STR(" The archive: ann harbour ")));
        tmail_app_read_archived(&app, buf_str(&app.picker->targets.items[0]), app.picker->ids.items[0]);
    }
    CHECK(app.reader != nullptr && app.reader->has_archived && str_eq(buf_str(&app.reader->raw), raw));
    CHECK(tmail_app_reading_archive(&app));
    tmail_app_search_archive(&app, STR("kayak"));
    CHECK(status_is(&app, "The archive has nothing for kayak"));
    tmail_app_drop(&app);
}

// Every file of a message saved at once: two of one name and one more, none over another, and it says how many.
static void a_messages_files_are_saved_together(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    tmail_app_open_selected(&app, true);
    wait_for_layout(&app);
    struct tmail_app_reader *r = app.reader;
    CHECK(r != nullptr);
    const str raw = STR("From: ann@example.org\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n"
                        "--b\r\nContent-Type: text/plain\r\n\r\nThree files.\r\n"
                        "--b\r\nContent-Disposition: attachment; filename=pier.txt\r\n\r\none\r\n"
                        "--b\r\nContent-Disposition: attachment; filename=pier.txt\r\n\r\ntwo\r\n"
                        "--b\r\nContent-Disposition: attachment; filename=boat.txt\r\n\r\nthree\r\n--b--\r\n");
    buf_clear(&r->raw);
    buf_put(&r->raw, raw);
    r->has_raw = true;
    tmail_parsed_drop(&r->parsed);
    CHECK(tmail_parse(raw, &r->parsed, app.a) && r->parsed.attachments.len == 3);
    r->has_parsed = true;
    struct buf dir;
    buf_init(&dir, app.a);
    struct buf temp;
    buf_init(&temp, app.a);
    platform_temp_dir(&temp);
    char leaf[40];
    (void)snprintf(leaf, sizeof leaf, "tuimail-files-%u", (unsigned)platform_process_id());
    platform_path_join(&dir, buf_str(&temp), str_from(leaf));
    buf_drop(&temp);
    struct error err;
    (void)platform_dir_remove_all(buf_str(&dir), &err);
    app.settings.downloads.some = true;
    if (app.settings.downloads.value.a == nullptr) {
        buf_init(&app.settings.downloads.value, app.a);
    }
    buf_put(&app.settings.downloads.value, buf_str(&dir));
    app.demo = false;
    tmail_app_pick_attachment(&app);
    CHECK(app.picker != nullptr && app.picker->items.len == 3);
    press(&app, 'S');
    for (int i = 0; i < 100 && !status_starts(&app, "Saved "); i++) {
        (void)tmail_app_wait_event(&app, 100);
    }
    CHECK(status_starts(&app, "Saved 3 files in ") && !app.status.error);
    static const char *const files[][2] = {{"pier.txt", "one"}, {"pier (1).txt", "two"}, {"boat.txt", "three"}};
    for (size_t i = 0; i < 3; i++) {
        struct buf path;
        struct buf got;
        buf_init(&path, app.a);
        buf_init(&got, app.a);
        platform_path_join(&path, buf_str(&dir), str_from(files[i][0]));
        CHECK(platform_file_read(buf_str(&path), &got, &err) == status_ok && str_eq(buf_str(&got), str_from(files[i][1])));
        buf_drop(&got);
        buf_drop(&path);
    }
    app.demo = true;
    (void)platform_dir_remove_all(buf_str(&dir), &err);
    buf_drop(&dir);
    tmail_app_drop(&app);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    // mbedTLS's PSA is set up once and kept, before what's counted: a sign-in's PKCE draws on it.
    struct error crypto;
    CHECK(netclient_crypto_start(&crypto) == status_ok);
    size_t before = alloc_live();
    the_inbox_opens_first_with_its_mail();
    reading_marks_read_and_keys_change_flags();
    delete_moves_to_trash_and_from_trash_asks_first();
    quitting_with_changes_on_their_way_asks_first();
    marked_messages_are_tagged_together();
    deleting_from_several_folders_asks_about_each_that_needs_it();
    marking_read_counts_only_those_that_were_unread();
    an_account_refused_says_to_sign_in();
    marked_messages_move_together();
    search_finds_by_sender_and_esc_ends_it();
    a_delete_for_good_is_kept_until_the_server_has_made_it();
    pasted_keys_are_not_run_as_commands();
    folders_nest_under_their_parents_and_gmail_parents_hide();
    t_puts_a_tag_on_and_takes_it_off_here_and_on_the_server();
    a_new_tag_is_typed_and_one_that_cant_be_is_refused();
    a_tag_word_finds_tagged_mail_in_the_cache();
    z_undoes_the_last_change_and_only_what_it_changed();
    changes_are_undone_newest_first();
    undoing_a_move_brings_back_only_what_it_moved();
    a_message_moved_to_trash_comes_back_with_z();
    on_the_server_a_move_is_undone_by_where_it_put_the_mail();
    the_changes_list_undoes_the_one_picked();
    p_signs_an_account_in_and_a_finished_sign_in_logs_in();
    an_app_that_ends_gives_a_waiting_sign_in_up();
    every_command_has_its_own_name_and_says_what_it_does();
    the_menu_has_every_command_and_says_why_one_cant_run();
    a_command_does_what_its_key_does();
    the_palette_opens_from_slash_and_from_ctrl_p_while_writing();
    the_palette_finds_a_command_by_name_and_runs_it();
    keys_reach_fzt_as_it_names_them();
    the_archive_is_searched_and_read_from_its_records();
    a_messages_files_are_saved_together();
    alone_end();
    CHECK(alloc_live() == before);
    return check_end("app_test");
}
