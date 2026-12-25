// app.rs's tests of the list, the reader, flags, tags and undo carried over: an app on the demo's
// first account and mail, in memory, connecting nowhere.
#include "../src/app.h"
#include "../src/keys.h"

#include <platform/test_waited.h>
#include <retry.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "archived.h"
#include "alone.h"
#include "check.h"
#include "platform/core.h"
#include "platform/file.h"

// What the app last asked of a server (the Rust's test_sent's last).
struct sent {
    bool any;
    size_t account;
    char kind[16];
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

static void copy_text(char *dst, size_t cap, str src) {
    size_t n = src.len < cap - 1 ? src.len : cap - 1;
    if (n > 0) { // an empty one may have nothing
        memcpy(dst, src.ptr, n);
    }
    dst[n] = 0;
}

static void on_sent(void *self, size_t account, const struct tmail_rec_asked *r) {
    struct sent *s = self;
    *s = (struct sent){.any = true, .account = account, .on = r->on};
    copy_text(s->kind, sizeof s->kind, r->kind);
    copy_text(s->folder, sizeof s->folder, r->folder);
    copy_text(s->to, sizeof s->to, r->to);
    copy_text(s->tag, sizeof s->tag, r->tag);
    s->uidvalidity = r->uidvalidity;
    s->floor = r->floor;
    for (size_t i = 0; i < r->uids.len && i < 8; i++) {
        s->uids[s->n_uids++] = r->uids.items[i];
    }
    s->n_moved = r->moved.len;
    if (r->moved.len > 0) {
        copy_text(s->moved_id, sizeof s->moved_id, r->moved.items[0].message_id);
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

static void press(struct tmail_app *app, uint32_t ch) {
    tmail_app_on_key(app, key_char(ch));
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

static void deleting_from_several_folders_asks_about_each_that_needs_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    uint32_t a = app.items.items[0].message.uid;
    uint32_t b = app.items.items[1].message.uid;
    char b_subject[128];
    copy_text(b_subject, sizeof b_subject, buf_str(&app.items.items[1].message.summary.subject));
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
    CHECK(tmail_store_done_deletes(&app.store, id, STR("INBOX"), &uid, 1, &err) == status_ok); // the job's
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

static struct tui_event key_event(enum tui_key key) {
    return (struct tui_event){.kind = tui_event_key, .key = tui_key_new(tui_key_code(key), 0)};
}

static struct tui_event char_event(char ch, bool ctrl) {
    return (struct tui_event){.kind = tui_event_key,
                              .key = tui_key_new(tui_char((unsigned char)ch), ctrl ? TUI_KEY_CONTROL : 0)};
}

// Whether the letter being written says body.
static bool letter_says(const struct tmail_app *app, str body) {
    struct tmail_draft draft;
    tmail_composer_draft(app->composer, &draft);
    str is = tmail_trim(buf_str(&draft.body));
    bool same = str_eq(is, body);
    if (!same) {
        fprintf(stderr, "the letter says \"%.*s\"\n", (int)is.len, is.ptr);
    }
    tmail_draft_drop(&draft);
    return same;
}

static void write_to(struct tmail_app *app) {
    struct tmail_draft draft;
    CHECK(tmail_mailto_draft(STR("mailto:b@c.example?subject=s"), &draft, app->a));
    tmail_app_compose(app, 0, tmail_compose_new, &draft);
    tmail_draft_drop(&draft);
    app->composer->field = tmail_field_body;
}

// Keys typed while tuimail is a moment behind are read together: none is lost, and none but the last commands.
static void keys_read_together_in_a_letter_are_all_done(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    write_to(&app);
    struct tui_event mended[] = {char_event('a', false), char_event('x', false), key_event(tui_key_backspace),
                                 char_event('c', false), key_event(tui_key_left), char_event('b', false)};
    tmail_app_on_terminal_events(&app, mended, 6);
    CHECK(letter_says(&app, STR("abc")));
    // In the middle it may be a paste's: dropped.
    struct tui_event middle[] = {key_event(tui_key_end), char_event('s', true), char_event('d', false)};
    tmail_app_on_terminal_events(&app, middle, 3);
    CHECK(app.confirm == nullptr && letter_says(&app, STR("abcd")));
    app.settings.confirm_send = false; // asked even so
    struct tui_event send[] = {char_event('e', false), char_event('s', true)};
    tmail_app_on_terminal_events(&app, send, 2);
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_send);
    CHECK(app.composer != nullptr && !app.composer->sending && letter_says(&app, STR("abcde")));
    past_grace(&app);
    press(&app, 'n');
    struct tui_event shut[] = {char_event('f', false), key_event(tui_key_esc)};
    tmail_app_on_terminal_events(&app, shut, 2);
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_close_composer);
    CHECK(app.composer != nullptr && letter_says(&app, STR("abcdef")));
    past_grace(&app);
    press(&app, 'n');
    // A reply opened and sent by one batch is asked about too.
    size_t before = app.items.len;
    app.focus = tmail_focus_list;
    struct tui_event reply[] = {char_event('r', false), char_event('s', true)};
    tmail_app_on_terminal_events(&app, reply, 2);
    CHECK(app.composer == nullptr || !app.composer->sending);
    CHECK(app.items.len == before && !app.ask_send);
    tmail_app_drop(&app);
}

// An address whose first letter is typed and the rest so fast that it is read together: Tab, among them too, goes on, and
// doesn't put the one offered for that letter in its place, which would send the letter to somebody else.
static void an_address_typed_fast_is_not_taken_for_another(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app); // written to before: Leo Park <leo@example.com>
    struct tmail_draft draft;
    CHECK(tmail_mailto_draft(STR("mailto:?subject=s"), &draft, app.a));
    tmail_app_compose(&app, 0, tmail_compose_new, &draft);
    tmail_draft_drop(&draft);
    app.composer->field = tmail_field_to;
    press(&app, 'l');
    CHECK(app.composer->suggestions.len > 0);
    const char *rest = "ena@c.example";
    struct tui_event events[15];
    for (size_t i = 0; i < 13; i++) {
        events[i] = char_event(rest[i], false);
    }
    events[13] = key_event(tui_key_tab);
    events[14] = char_event('x', false);
    tmail_app_on_terminal_events(&app, events, 15);
    tmail_composer_draft(app.composer, &draft);
    CHECK(str_eq(tmail_trim(buf_str(&draft.to)), STR("lena@c.example")) && str_eq(buf_str(&draft.cc), STR("x")));
    CHECK(app.composer->field == tmail_field_cc);
    tmail_draft_drop(&draft);
    // Nor is one offered for what is pasted, with keys read after it either.
    tmail_app_on_key(&app, tui_key_new(tui_key_code(tui_key_tab), 0));
    CHECK(app.composer->field == tmail_field_bcc);
    struct tui_event pasted[] = {{.kind = tui_event_paste}, key_event(tui_key_tab), char_event('y', false)};
    buf_init(&pasted[0].paste, app.a);
    buf_put(&pasted[0].paste, STR("leo"));
    tmail_app_on_terminal_events(&app, pasted, 3);
    tui_event_drop(&pasted[0]);
    tmail_composer_draft(app.composer, &draft);
    CHECK(str_eq(buf_str(&draft.bcc), STR("leo")) && app.composer->field == tmail_field_subject);
    tmail_draft_drop(&draft);
    tmail_app_drop(&app);
}

// Gmail's page is asked about first, only for an account there; and an id, which the sender writes, leads to no other.
static void a_message_opens_in_gmail_once_asked_and_its_id_leads_nowhere_else(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    press(&app, 'B');
    CHECK(app.confirm == nullptr); // the account is at example.com
    struct tmail_account *account = &app.accounts.items[0].account;
    buf_clear(&account->host);
    buf_put(&account->host, STR("imap.gmail.com"));
    struct buf *id = &app.items.items[app.selected].message.summary.message_id;
    buf_clear(id);
    buf_put(id, STR("a+b@x.example&authuser=c#inbox/\"%41 d"));
    press(&app, 'B');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_open_gmail);
    struct buf page;
    buf_init(&page, app.a);
    buf_put(&page, STR("https://mail.google.com/mail/u/?authuser="));
    tmail_oauth_encode(tmail_account_username(account), &page);
    buf_put(&page, STR("#search/in%3Aanywhere+rfc822msgid%3Aa%2Bb%40x.example%26authuser%3Dc%23inbox%2F%22%2541%20d"));
    CHECK(str_eq(buf_str(&app.confirm->url), buf_str(&page)));
    buf_drop(&page);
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

static void on_the_server_a_move_is_undone_by_where_it_put_the_mail(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.demo = false;
    app.focus = tmail_focus_list;
    app.selected = 0;
    char message_id[128];
    copy_text(message_id, sizeof message_id, buf_str(&app.items.items[0].message.summary.message_id));
    uint32_t size = app.items.items[0].message.size;
    CHECK(message_id[0] != 0);
    press(&app, 'e');
    CHECK(last.any && strcmp(last.kind, "move") == 0 && strcmp(last.to, "Archive") == 0);
    struct sent move = last;
    // Before the server has made it, where it went isn't known.
    press(&app, 'z');
    CHECK(app.has_status && app.status.error);
    CHECK(strcmp(last.kind, "move") == 0);
    // The job has made it: it says where they are.
    struct tmail_err err;
    CHECK(tmail_store_set_moved(&app.store, buf_str(&app.accounts.items[0].id), str_from(move.folder), move.uidvalidity,
                                move.uids, move.n_uids, str_from(move.to), 77, 501, &err) == status_ok);
    press(&app, 'z');
    CHECK(strcmp(last.kind, "move back") == 0 && strcmp(last.folder, "Archive") == 0 && last.uidvalidity == 77 &&
          last.floor == 501 && strcmp(last.to, "INBOX") == 0 && last.n_moved == 1 &&
          strcmp(last.moved_id, message_id) == 0 && last.moved_size == size);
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

// The way from home: each ask takes slow_ms, or ends as its stop is used.
static uint32_t slow_ms;
static atomic_uint slow_asks;

STATUS static enum status slow_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer,
                                     struct error *err) {
    (void)ctx;
    atomic_fetch_add(&slow_asks, 1);
    const uint64_t there = platform_timer_ms() + slow_ms;
    while (platform_timer_ms() < there) {
        if (stop != nullptr && retry_stopped(stop)) {
            error_set(err, "it was stopped");
            return status_failed;
        }
        platform_retry_pause_ms(2);
    }
    struct buf why;
    buf_init(&why, alloc_heap());
    const enum lang_answer_end end = lang_answer(alone.host, ask, answer, &why);
    buf_drop(&why);
    if (end != lang_answer_given) {
        error_set(err, "no answer");
        return status_failed;
    }
    return status_ok;
}

// A message with files over a slow way from home, whose parts take longer than the window may stand still: the window goes
// on, the message opens once it is there, one he left for another isn't read on, and the app ends at once in the middle.
static void a_big_message_is_read_beside_the_window(void) {
    enum : size_t { PARTS = 8, SIZE = PARTS * TMAIL_BODY_PART };
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(app.items.len > 2);
    struct buf raw;
    buf_init(&raw, app.a);
    buf_put(&raw, STR("From: ann@example.org\r\nSubject: big\r\n\r\n"));
    while (raw.len < SIZE) {
        buf_put(&raw, STR("A line of the big message, and there are many of them in it.\r\n"));
    }
    raw.len = SIZE;
    for (size_t i = 0; i < 2; i++) {
        const struct tmail_message *m = &app.items.items[i].message;
        struct tmail_err err;
        CHECK(tmail_store_keep_body(&app.store, buf_str(&app.accounts.items[0].id), buf_str(&m->folder), m->uid,
                                    buf_str(&raw), &err) == status_ok);
    }
    app.store.line = lang_line_to((struct lang_carrier){.carry = slow_carry});
    slow_ms = 60; // eight parts: longer than the window reads a message itself
    app.selected = 0;
    tmail_app_open_selected(&app, false);
    CHECK(app.reader != nullptr && !app.reader->has_raw && !app.reader->has_error && app.readings.len == 1);
    wait_for_layout(&app);
    CHECK(app.reader->has_raw && str_eq(buf_str(&app.reader->raw), buf_str(&raw)) && app.readings.len == 0);

    app.selected = 1;
    tmail_app_open_selected(&app, false);
    CHECK(!app.reader->has_raw && app.readings.len == 1);
    const uint32_t uid = app.items.items[2].message.uid;
    app.selected = 2;
    tmail_app_open_selected(&app, false);
    const unsigned asked = atomic_load(&slow_asks);
    wait_for_layout(&app);
    for (int i = 0; i < 100 && app.readings.len > 0; i++) {
        (void)tmail_app_wait_event(&app, 20);
    }
    CHECK(app.readings.len == 0 && app.reader->uid == uid && app.reader->has_raw && app.reader->raw.len < SIZE);
    CHECK(atomic_load(&slow_asks) - asked < PARTS / 2);

    app.selected = 1;
    tmail_app_open_selected(&app, false);
    CHECK(app.readings.len == 1);
    buf_drop(&raw);
    tmail_app_drop(&app);
}

int main(void) {
    delete_moves_to_trash_and_from_trash_asks_first();
    deleting_from_several_folders_asks_about_each_that_needs_it();
    a_delete_for_good_is_kept_until_the_server_has_made_it();
    pasted_keys_are_not_run_as_commands();
    keys_read_together_in_a_letter_are_all_done();
    an_address_typed_fast_is_not_taken_for_another();
    a_message_opens_in_gmail_once_asked_and_its_id_leads_nowhere_else();
    z_undoes_the_last_change_and_only_what_it_changed();
    undoing_a_move_brings_back_only_what_it_moved();
    on_the_server_a_move_is_undone_by_where_it_put_the_mail();
    an_app_that_ends_gives_a_waiting_sign_in_up();
    a_messages_files_are_saved_together();
    a_big_message_is_read_beside_the_window();
    alone_end();
    return check_end("app_test");
}
