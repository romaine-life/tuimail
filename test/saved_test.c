// tuimail's save (saved.c, ORD-707): where the person was, a message half written above all, read back into another
// app over the same mail. The rest is the night's (saved_night_test.c). On the demo's account, connecting nowhere.
#include "../src/app.h"
#include "../src/store.h"

#include <platform/test_waited.h>
#include <save/kit.h>
#include <stdio.h>
#include <string.h>

#include "alone.h"

#include "tuimail/calls.h"

#include <language/line.h>
#include <retry.h>
#include <stdatomic.h>
#include "check.h"
#include "platform/core.h"
#include "platform/file.h"
#include "save/save.h"

#ifndef SAVED_NIGHT
#define SAVED_NIGHT false
#endif

// --- The kit --------------------------------------------------------------------------------------

static void the_kit(void) {
    static struct tmail_saved_message selected = {.account = STR("a1"), .folder = STR("INBOX"), .uidvalidity = 7, .uid = 3};
    static struct tmail_saved_message marked[] = {{.account = STR("a1"), .folder = STR("INBOX"), .uidvalidity = 7, .uid = 4}};
    static struct tmail_saved_message read = {.account = STR("a1"), .folder = STR("INBOX"), .uidvalidity = 7, .uid = 5};
    static struct tmail_saved_message replying = {.account = STR("a1"), .folder = STR("INBOX"), .uidvalidity = 7, .uid = 6};
    static struct tmail_saved_message draft_of = {.account = STR("a2"), .folder = STR("Drafts"), .uidvalidity = 9, .uid = 1};
    static struct tmail_saved_place folder = {.account = STR("a1"), .folder = STR("INBOX")};
    static struct tmail_saved_place everything = {.all_inboxes = true};
    static struct tmail_saved_row row = {.kind = tmail_saved_row_folder, .account = STR("a1"), .folder = STR("Sent")};
    static str collapsed[] = {STR("a2")};
    static struct tmail_saved_reader reader = {.message = &read, .scroll = 12, .chosen = true, .plain = true};
    static struct tmail_saved_file files[] = {{.on_disk = true,
                                         .path = STR("/home/sam/notes.txt"),
                                         .name = STR("notes.txt"),
                                         .mime = STR("text/plain"),
                                         .bytes = STR("the notes\n")}};
    static struct tmail_saved_composer composer = {.account = STR("a1"),
                                             .kind = tmail_saved_compose_reply,
                                             .to = STR("Ann <ann@example.com>"),
                                             .cc = STR("bob@example.com"),
                                             .bcc = STR("me@example.com"),
                                             .subject = STR("Re: lunch"),
                                             .body = STR("Yes.\n\n> Lunch?"),
                                             .field = tmail_saved_field_files,
                                             .body_row = 2,
                                             .body_col = 1,
                                             .files = {.items = files, .len = 1},
                                             .attachment = 1,
                                             .in_reply_to = STR("<1@example.com>"),
                                             .references = STR("<0@example.com> <1@example.com>"),
                                             .replying = &replying,
                                             .draft_of = &draft_of,
                                             .start = 0x1234,
                                             .sending = true};
    static struct tmail_saved_save_handle agents = {.token = 5, .kind = 2};
    static struct tmail_saved_save_handle listeners[] = {{.token = 6, .kind = 2}, {.token = 7, .kind = 2}};
    static struct tmail_saved_sign_in sign_in = {.account = STR("a1"),
                                                 .state = STR("st8"),
                                                 .verifier = STR("ver"),
                                                 .redirect = STR("http://localhost:4242/"),
                                                 .port = 4242,
                                                 .until_ms = 1'700'000'000'000,
                                                 .listeners = {.items = listeners, .len = 2}};
    static struct tmail_saved_settings settings = {.theme = STR("dracula"), .has_theme = true,
                                                   .icons = tmail_saved_icons_nerd, .has_icons = true,
                                                   .notifications = tmail_saved_notifications_off, .has_notifications = true,
                                                   .preview = false, .has_preview = true,
                                                   .prefer_plain = true, .has_prefer_plain = true,
                                                   .mark_read = false, .has_mark_read = true,
                                                   .threads = false, .has_threads = true,
                                                   .confirm_delete = true, .has_confirm_delete = true,
                                                   .confirm_send = false, .has_confirm_send = true,
                                                   .sidebar_width = 30, .has_sidebar_width = true,
                                                   .downloads = STR("/home/sam/mail"), .has_downloads = true,
                                                   .agents = false, .has_agents = true,
                                                   .confirm_agents = false, .has_confirm_agents = true,
                                                   .agent_changes_per_hour = 50, .has_agent_changes_per_hour = true};
    static struct tmail_saved_letter letters[] = {
        {.account = STR("a1"), .key = STR("0123456789abcdef0123456789abcdef"), .version = 3, .over = true,
         .takes = STR("fedcba9876543210fedcba9876543210"), .elsewhere = true}};
    struct tmail_saved_save one = {.place = &folder,
                             .agents = &agents,
                             .sign_in = &sign_in,
                             .focus = tmail_saved_focus_reader,
                             .selected = &selected,
                             .list_scroll = 2,
                             .sidebar = &row,
                             .collapsed = {.items = collapsed, .len = 1},
                             .searching = true,
                             .search = STR("from:ann"),
                             .marked = {.items = marked, .len = 1},
                             .reader = &reader,
                             .composer = &composer,
                             .settings = &settings,
                             .letters = {.items = letters, .len = 1}};
    struct tmail_saved_save two = {.place = &everything};
    struct tmail_saved_save none = {0};
    const void *samples[] = {&one, &two, &none};
    struct save_kit kit = {&tmail_saved_save_desc, tmail_saved_save_declaration, samples, 3, nullptr, nullptr};
    struct error err;
    if (save_kit_check(&kit, &err) != status_ok) {
        fprintf(stderr, "the kit: %s\n", err.text);
        CHECK(false);
    }
}

// --- An app over the demo's mail ------------------------------------------------------------------

// The one store every app here reads: an inbox of made-up mail, in a database of its own, filled once (main).
static struct tmail_store mail;

static void mail_fill(str account) {
    struct tmail_err err;
    struct tmail_folder inbox = {.has_delimiter = true, .role = tmail_folder_inbox, .selectable = true};
    buf_init(&inbox.name, alloc_heap());
    buf_init(&inbox.shown, alloc_heap());
    buf_init(&inbox.delimiter, alloc_heap());
    buf_put(&inbox.name, STR("INBOX"));
    buf_put(&inbox.shown, STR("INBOX"));
    buf_put(&inbox.delimiter, STR("/"));
    CHECK(tmail_store_set_folders(&mail, account, &inbox, 1, &err) == status_ok);
    tmail_folder_drop(&inbox);
    enum { messages = 4 };
    struct tmail_header headers[messages];
    struct buf raws[messages];
    for (uint32_t i = 0; i < messages; i++) {
        buf_init(&raws[i], alloc_heap());
        buf_format(&raws[i],
                   "From: Ann <ann@example.com>\r\nTo: me@example.com\r\nSubject: Lunch %u\r\nMessage-ID: <%u@example.com>\r\n"
                   "Date: Mon, 14 Dec 2026 12:0%u:00 +0000\r\n\r\nLunch?\r\n", i, i, i);
        headers[i] = (struct tmail_header){.flags = {.seen = true}, .uid = i + 1, .size = (uint32_t)raws[i].len};
        tmail_summarize(buf_str(&raws[i]), &headers[i].summary, alloc_heap());
    }
    CHECK(tmail_store_add_headers(&mail, account, STR("INBOX"), headers, messages, &err) == status_ok);
    for (uint32_t i = 0; i < messages; i++) {
        CHECK(tmail_store_keep_body(&mail, account, STR("INBOX"), i + 1, buf_str(&raws[i]), &err) == status_ok);
        tmail_summary_drop(&headers[i].summary);
        buf_drop(&raws[i]);
    }
}

// The demo's account over its mail, its folders read back, the default settings.
static void app_new(struct tmail_app *app) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    struct tmail_store store = {.line = mail.line}; // main's to close
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 1, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    struct tmail_app_account *acc = &app->accounts.items[0];
    struct tmail_folders folders = {0};
    struct tmail_err err;
    CHECK(tmail_store_folders(&app->store, buf_str(&acc->id), &folders, app->a, &err) == status_ok);
    tmail_folders_drop(&acc->folders);
    acc->folders = folders;
    tmail_app_reload(app);
}

static void open_folder(struct tmail_app *app, const char *folder) {
    struct tmail_app_place place = {.account = 0};
    buf_init(&place.folder, app->a);
    buf_put(&place.folder, str_from(folder));
    tmail_app_open_place(app, &place);
}

// The app's save, encoded.
static void encoded(struct tmail_app *app, struct buf *out) {
    struct tmail_saved_save s;
    tmail_saved_fill(app, app->a, &s);
    buf_init(out, app->a);
    lang_encode(&tmail_saved_save_desc, &s, out);
    lang_clear(app->a, &tmail_saved_save_desc, &s);
}

// Restores into to what from would save.
static void carried(struct tmail_app *from, struct tmail_app *to) {
    struct tmail_saved_save s;
    tmail_saved_fill(from, from->a, &s);
    tmail_saved_restore(to, &s);
    lang_clear(from->a, &tmail_saved_save_desc, &s);
}

// An app with something of everything: a folder, the cursor down the list, a mark, the reader on
// HTML, the sidebar on its account, and a reply half written with a file.
static void somewhere(struct tmail_app *app) {
    open_folder(app, "INBOX");
    CHECK(app->items.len >= 3);
    tmail_app_select(app, 2);
    app->list_scroll = 1;
    const struct tmail_item *marked = &app->items.items[1];
    tmail_keys_add(&app->marked, marked->account, buf_str(&marked->message.folder), marked->message.uid, app->a);
    tmail_app_open_selected(app, false);
    CHECK(app->reader != nullptr);
    app->reader->has_plain = true;
    app->reader->plain = false;
    app->reader->scroll = 4;
    app->focus = tmail_focus_reader;
    app->sidebar_selected = 1;

    struct tmail_draft d;
    tmail_draft_init(&d, app->a);
    buf_put(&d.to, STR("ann@example.com"));
    buf_put(&d.subject, STR("Re: lunch"));
    buf_put(&d.body, STR("Yes.\nAt one?"));
    buf_put(&d.in_reply_to, STR("<1@example.com>"));
    struct tmail_draft_file *f = DECL_PUSH(d.files, app->a);
    tmail_draft_file_init(f, app->a);
    buf_put(&f->name, STR("notes.txt"));
    buf_put(&f->mime, STR("text/plain"));
    buf_put(&f->bytes, STR("the notes\n"));
    tmail_app_compose(app, 0, tmail_compose_reply, &d);
    tmail_draft_drop(&d);
    const struct tmail_item *it = &app->items.items[2];
    tmail_kept_set(&app->composer->replying, 0, buf_str(&it->message.folder), 0, it->message.uid, app->a);
    app->composer->field = tmail_field_files;
    app->composer->start = 42;
    tui_textarea_move_cursor(&app->composer->body, TUI_JUMP(1, 3));
}

static void where_you_were_comes_back(void) {
    struct tmail_app before;
    app_new(&before);
    somewhere(&before);
    const struct tmail_key open = {
        .account = 0, .folder = before.items.items[2].message.folder, .uid = before.items.items[2].message.uid};
    CHECK(tmail_app_set_flag(&before, &open, 1, tmail_flag_seen, false));
    struct tmail_app after;
    app_new(&after);
    carried(&before, &after);
    // Left unread, it stays so for however long it is shown: a start isn't he.
    CHECK(after.reader != nullptr && !after.reader->message.flags.seen && after.reader->marked_read);

    CHECK(!after.place.all_inboxes && str_eq(buf_str(&after.place.folder), STR("INBOX")));
    CHECK(after.selected == 2);
    CHECK(after.list_scroll == 1);
    CHECK(after.marked.len == 1 && after.marked.items[0].uid == before.items.items[1].message.uid);
    CHECK(after.reader != nullptr && after.reader->uid == before.items.items[2].message.uid);
    CHECK(after.reader != nullptr && after.reader->has_plain && !after.reader->plain && after.reader->scroll == 4);
    CHECK(after.focus == tmail_focus_reader);
    CHECK(after.sidebar_selected == 1);
    CHECK(after.composer != nullptr && after.composer->kind == tmail_compose_reply);
    CHECK(after.composer != nullptr && after.composer->field == tmail_field_files);
    CHECK(after.composer != nullptr && after.composer->files.len == 1);
    CHECK(after.composer != nullptr && after.composer->replying.has);
    CHECK(after.composer != nullptr && after.composer->start == 42 && tmail_composer_changed(after.composer));
    CHECK(after.composer != nullptr && after.composer->body.cursor.row == 1 && after.composer->body.cursor.col == 3);

    // Saved again, it's the same save.
    struct buf a, b;
    encoded(&before, &a);
    encoded(&after, &b);
    CHECK(a.len == b.len && memcmp(a.ptr, b.ptr, a.len) == 0);
    buf_drop(&a);
    buf_drop(&b);
    tmail_app_drop(&after);
    tmail_app_drop(&before);
}

// --- What a restore falls back to ------------------------------------------------------------------

static void what_is_gone_falls_back(void) {
    struct tmail_app app;
    app_new(&app);
    str id = buf_str(&app.accounts.items[0].id);

    // An account that is gone: all inboxes, the top, no reader, the reader's focus the list's; its
    // composer is written from the first account.
    struct tmail_saved_place gone_place = {.account = STR("gone"), .folder = STR("INBOX")};
    struct tmail_saved_message gone = {.account = STR("gone"), .folder = STR("INBOX"), .uid = 1};
    struct tmail_saved_reader reader = {.message = &gone};
    struct tmail_saved_composer composer = {.account = STR("gone"), .to = STR("ann@example.com"), .replying = &gone};
    struct tmail_saved_save s = {.place = &gone_place,
                           .selected = &gone,
                           .list_scroll = 9,
                           .marked = {.items = &gone, .len = 1},
                           .reader = &reader,
                           .focus = tmail_saved_focus_reader,
                           .composer = &composer};
    tmail_saved_restore(&app, &s);
    CHECK(app.place.all_inboxes);
    CHECK(app.selected == 0 && app.list_scroll == 0);
    CHECK(app.marked.len == 0);
    CHECK(app.reader == nullptr);
    CHECK(app.focus == tmail_focus_list);
    CHECK(app.composer != nullptr && app.composer->account == 0 && !app.composer->replying.has);
    tmail_app_composer_close(&app);
    app.focus = tmail_focus_list; // a narrow window draws one pane, the one with the focus

    // A folder that is gone: all inboxes.
    struct tmail_saved_place no_folder = {.account = id, .folder = STR("Gone")};
    tmail_saved_restore(&app, &(struct tmail_saved_save){.place = &no_folder});
    CHECK(app.place.all_inboxes);

    // A folder made again on the server (another UIDVALIDITY) holds other messages: none is taken.
    open_folder(&app, "INBOX");
    struct tmail_app_account *acc = &app.accounts.items[0];
    CHECK(acc->folders.len > 0);
    uint32_t now = tmail_app_uidvalidity(&app, 0, STR("INBOX"));
    struct tmail_saved_message other = {
        .account = id, .folder = STR("INBOX"), .uidvalidity = now + 1, .uid = app.items.items[1].message.uid};
    struct tmail_saved_place inbox = {.account = id, .folder = STR("INBOX")};
    struct tmail_saved_save remade = {.place = &inbox, .selected = &other};
    tmail_saved_restore(&app, &remade);
    CHECK(now == 0 || app.selected == 0);

    // A field the composer hasn't (Files with no files) is where a new one starts (To, with no
    // one to send to); a file past the end is the first.
    struct tmail_saved_composer fieldless = {.account = id, .field = tmail_saved_field_files, .attachment = 5};
    tmail_saved_restore(&app, &(struct tmail_saved_save){.composer = &fieldless});
    CHECK(app.composer != nullptr && app.composer->field == tmail_field_to && app.composer->attachment == 0);
    tmail_app_drop(&app);
}

// --- The checkpoint ----------------------------------------------------------------------------------

static void save_path(struct buf *path) {
    buf_init(path, alloc_heap());
    platform_temp_dir(path);
    buf_format(path, "%ctuimail-saved-%u.save", platform_path_separator(), (unsigned)platform_process_id());
    struct error err;
    if (platform_file_exists(buf_str(path))) (void)platform_file_remove(buf_str(path), &err);
}

static struct buf late_save;

static void late_back(struct tmail_app *app) {
    struct error err;
    CHECK(tmail_saved_open(app, buf_str(&late_save), &err) == status_ok);
}

static void late_accounts(struct tmail_app *app) {
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, app->a);
    (void)tmail_app_add_account(app, &accounts.items[0]);
    tmail_accounts_drop(&accounts);
}

// A start whose accounts aren't here yet, as a PC's first is: what was saved, a message half written above all, isn't
// written over meanwhile, and is there once they come.
static void a_message_half_written_waits_for_accounts_that_come_late(void) {
    save_path(&late_save);
    struct tmail_app app;
    app_new(&app);
    late_back(&app);
    somewhere(&app);
    tmail_saved_checkpoint(&app);
    struct buf was;
    encoded(&app, &was);
    struct allocator *a = app.a;
    tmail_app_drop(&app);

    struct tmail_store store = {.line = mail.line};
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(&app, a, &store, &settings, nullptr, 0, false, nullptr, true);
    app.home_accounts = late_accounts;
    app.home_back = late_back;
    tmail_saved_checkpoint(&app); // as the run does at every turn
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_accounts);
    tmail_app_on_event(&app, e);
    tmail_saved_checkpoint(&app);
    CHECK(app.accounts.len == 1 && app.composer != nullptr);
    struct buf is;
    encoded(&app, &is);
    CHECK(str_eq(buf_str(&was), buf_str(&is)));
    buf_drop(&was);
    buf_drop(&is);
    tmail_app_drop(&app);
    struct error err;
    (void)platform_file_remove(buf_str(&late_save), &err);
    buf_drop(&late_save);
}

// The settings: the declared defaults until one is changed on the settings tab, which the save keeps
// (only that one) and the next start reads back.
static void a_setting_changed_is_kept(void) {
    struct tmail_settings defaults;
    tmail_settings_init(&defaults, alloc_heap());
    CHECK(defaults.agents && defaults.threads && defaults.confirm_send && !defaults.confirm_delete);
    CHECK(defaults.sidebar_width == 28);
    CHECK(str_eq(buf_str(&defaults.theme), STR(TMAIL_THEME_DEFAULT)));
    CHECK(!defaults.downloads.some && defaults.notifications == tmail_notifications_off);
    decl_drop(&tmail_settings_decl, &defaults);

    struct buf path;
    save_path(&path);
    struct error err;
    struct tmail_app app;
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    app.settings.threads = false;
    tmail_saved_set_bool(&app, STR("threads"), false);
    tmail_saved_set_text(&app, STR("theme"), STR("dracula"));
    tmail_saved_set_notifications(&app, tmail_notifications_auto);
    tmail_app_drop(&app);

    app_new(&app);
    CHECK(app.settings.threads && app.settings.notifications == tmail_notifications_off);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(!app.settings.threads && app.settings.notifications == tmail_notifications_auto);
    CHECK(str_eq(buf_str(&app.settings.theme), STR("dracula")) && str_eq(buf_str(&app.colors.name), STR("Dracula")));
    CHECK(app.settings.agents && app.settings.confirm_send); // the rest as declared
    CHECK(app.settings_kept != nullptr && app.settings_kept->has_threads && !app.settings_kept->has_agents);
    tmail_app_drop(&app);

    (void)platform_file_remove(buf_str(&path), &err);
    buf_drop(&path);
}

// What the window shows, as text.
static bool shows(struct tmail_app *app, const char *text) {
    app->settings.preview = false; // the list has the width: no phrase is broken over two lines
    struct tui_buffer cells;
    tui_buffer_init(&cells, alloc_heap(), tui_rect(0, 0, 160, 24));
    tmail_ui_draw(app, &cells);
    struct buf drawn;
    buf_init(&drawn, alloc_heap());
    tui_buffer_lines(&cells, &drawn);
    bool is = str_find(buf_str(&drawn), str_from(text)) < drawn.len;
    buf_drop(&drawn);
    tui_buffer_drop(&cells);
    return is;
}

// The mail asked for again, its time come, and what that brings.
static void home_asked_again(struct tmail_app *app) {
    app->list_tried -= 10'000;
    tmail_app_on_tick(app);
    CHECK(app->home_asked != nullptr);
    for (uint64_t until = platform_timer_ms() + 10'000; app->home_asked != nullptr && platform_timer_ms() < until;) {
        (void)tmail_app_wait_event(app, 100);
    }
    CHECK(app->home_asked == nullptr);
}

static struct tmail_saved_save *came_back_to;

static void came_back(struct tmail_app *app) {
    tmail_saved_restore(app, came_back_to);
}

// The database not to be asked: what is listed stays, a folder not listed says why it's empty, and both come by
// themselves. A window opened then waits, and is where he was once it can be.
static void the_mail_away_is_said_and_comes_back(void) {
    struct tmail_app app;
    app_new(&app);
    somewhere(&app);
    struct tmail_saved_save was;
    tmail_saved_fill(&app, app.a, &was);
    size_t listed = app.items.len;
    CHECK(listed > 0);
    app.store = (struct tmail_store){.line = tmail_line()}; // none is set: each ask fails, with why
    tmail_app_reload(&app);
    CHECK(app.list_failed && app.items.len == listed);
    tmail_app_composer_close(&app);
    app.focus = tmail_focus_list; // a narrow window draws one pane, the one with the focus
    CHECK(shows(&app, "can't reach the mail"));
    open_folder(&app, "Elsewhere");
    CHECK(app.items.len == 0 && shows(&app, "can't be read now") && shows(&app, "this ix has no line"));
    open_folder(&app, "INBOX");
    CHECK(app.items.len == 0);
    app.store = (struct tmail_store){.line = mail.line};
    home_asked_again(&app);
    CHECK(!app.list_failed && app.items.len > 0);

    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, alloc_heap());
    struct tmail_settings settings;
    tmail_settings_init(&settings, alloc_heap());
    struct tmail_store store = {0};
    struct tmail_err err;
    CHECK(tmail_store_open(&store, &err) != status_ok);
    struct tmail_app late;
    tmail_app_init(&late, alloc_heap(), &store, &settings, accounts.items, 1, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    came_back_to = &was;
    late.home_back = came_back;
    CHECK(shows(&late, "can't be read now"));
    struct tui_event c = {.kind = tui_event_key, .key = tui_key_new(tui_char('c'), 0)};
    tmail_app_on_terminal_events(&late, &c, 1);
    CHECK(late.composer == nullptr && !late.quit);
    home_asked_again(&late);
    CHECK(late.away);
    tmail_line_set(mail.line);
    late.store.line = mail.line;
    home_asked_again(&late);
    CHECK(!late.away);
    CHECK(late.composer != nullptr && late.items.len == listed);
    tmail_line_set((struct lang_line){0});
    tmail_app_drop(&late);
    lang_clear(app.a, &tmail_saved_save_desc, &was);
    tmail_app_drop(&app);
}

// What the app asked of the servers, by kind.
struct asked_of {
    unsigned moves, others;
};

static void on_asked(void *self, size_t account, const struct tmail_rec_asked *r) {
    (void)account;
    struct asked_of *of = self;
    bool move = str_eq(r->kind, STR("move"));
    of->moves += move ? 1 : 0;
    of->others += move ? 0 : 1;
}

static void press(struct tmail_app *app, char key) {
    tmail_app_on_key(app, tui_key_new(tui_char((unsigned char)key), 0));
}

static bool says(const struct tmail_app *app, const char *text) {
    str said = buf_str(&app->status.text);
    return app->has_status && str_find(said, str_from(text)) < said.len;
}

// The mail not to be asked: no delete is offered for ever as Trash isn't known, nothing is moved or changed that z
// couldn't take back, and z then takes back what was last done.
static void with_the_mail_away_nothing_is_done_that_cant_be_undone(void) {
    struct tmail_app app;
    app_new(&app);
    struct asked_of of = {0};
    app.sent = (struct tmail_app_sent){.self = &of, .sent = on_asked};
    app.demo = false; // the server is asked
    open_folder(&app, "INBOX");
    app.focus = tmail_focus_list;
    size_t listed = app.items.len;
    CHECK(listed >= 3);
    bool starred = app.items.items[0].message.flags.flagged;
    press(&app, 's');
    CHECK(of.others == 1 && app.items.items[0].message.flags.flagged == !starred);

    app.store = (struct tmail_store){.line = tmail_line()}; // none is set: each ask fails
    press(&app, 'd');
    CHECK(app.confirm == nullptr && says(&app, "Not deleted: the mail can't be reached"));
    press(&app, 'e');
    CHECK(app.items.len == listed && of.moves == 0);
    press(&app, 's');
    CHECK(of.others == 1 && says(&app, "can't be reached"));
    press(&app, 'z');
    CHECK(of.others == 1 && says(&app, "Not undone: the mail can't be reached"));
    press(&app, 'Z');
    CHECK(app.picker == nullptr && !says(&app, "No changes"));
    tmail_folders_drop(&app.accounts.items[0].folders);
    app.accounts.items[0].folders = (struct tmail_folders){0};
    press(&app, 'd');
    CHECK(app.confirm == nullptr && says(&app, "Not deleted: the mail can't be reached"));

    app.store = (struct tmail_store){.line = mail.line};
    press(&app, 'z');
    CHECK(of.others == 2 && app.items.items[0].message.flags.flagged == starred && app.items.len == listed);
    struct tmail_folder *inbox = DECL_PUSH(app.accounts.items[0].folders, app.a); // known to have no Trash
    tmail_folder_init(inbox, app.a);
    buf_put(&inbox->name, STR("INBOX"));
    inbox->role = tmail_folder_inbox;
    press(&app, 'd');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_delete_forever);
    uint32_t uid = app.items.items[0].message.uid;
    CHECK(tmail_app_delete_forever(&app, 0, STR("INBOX"), 77, &uid, 1));
    struct tmail_pending_deletes pending = {0};
    struct tmail_err err;
    CHECK(tmail_store_pending_deletes(&app.store, buf_str(&app.accounts.items[0].id), &pending, app.a, &err) ==
              status_ok &&
          pending.len == 1 && pending.items[0].uidvalidity == 77);
    tmail_pending_deletes_drop(&pending);
    tmail_app_drop(&app);
}

static bool late_never; // nor is that call made

// The mail's PC makes what is asked and its answer to one call never comes.
STATUS static enum status late_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer, struct error *err) {
    (void)stop;
    const struct lang_call *const *lost = ctx;
    struct lang_line_asked asked;
    struct buf why;
    buf_init(&why, alloc_heap());
    CHECK(lang_line_asked_of(ask, alloc_heap(), &asked, err) == status_ok);
    bool late = *lost != nullptr && str_eq(asked.call, (*lost)->name);
    lang_line_asked_drop(alloc_heap(), &asked);
    CHECK((late && late_never) || lang_answer(alone.host, ask, answer, &why) == lang_answer_given);
    buf_drop(&why);
    if (!late) {
        return status_ok;
    }
    buf_clear(answer);
    error_set(err, "nobody answered");
    return status_failed;
}

static size_t deletes_kept(struct tmail_app *app) {
    struct tmail_pending_deletes kept = {0};
    struct tmail_err err;
    CHECK(tmail_store_pending_deletes(&app->store, buf_str(&app->accounts.items[0].id), &kept, app->a, &err) ==
          status_ok);
    size_t n = 0;
    for (size_t k = 0; k < kept.len; k++) {
        n += kept.items[k].uids.len;
    }
    tmail_pending_deletes_drop(&kept);
    return n;
}

// Those an earlier test asked for are done.
static void deletes_done(struct tmail_app *app) {
    struct tmail_pending_deletes kept = {0};
    struct tmail_err err;
    str id = buf_str(&app->accounts.items[0].id);
    CHECK(tmail_store_pending_deletes(&app->store, id, &kept, app->a, &err) == status_ok);
    for (size_t k = 0; k < kept.len; k++) {
        const struct tmail_pending_delete *p = &kept.items[k];
        CHECK(tmail_store_done_deletes(&app->store, id, buf_str(&p->folder), p->uids.items, p->uids.len, &err) ==
              status_ok);
    }
    tmail_pending_deletes_drop(&kept);
}

// Said as not done and made all the same: z undoes that very change, never the one before it. A delete for ever and the
// message off the list are one change, so what is listed isn't deleted.
static void what_was_made_though_nobody_answered_is_found_so(void) {
    const struct lang_call *lost = nullptr;
    struct tmail_app app;
    app_new(&app);
    struct asked_of of = {0};
    app.sent = (struct tmail_app_sent){.self = &of, .sent = on_asked};
    app.demo = false;
    app.store = (struct tmail_store){
        .line = lang_line_to((struct lang_carrier){.carry = late_carry, .ctx = &lost})};
    open_folder(&app, "INBOX");
    app.focus = tmail_focus_list;
    CHECK(app.items.len >= 3);
    const bool first = app.items.items[0].message.flags.flagged, second = app.items.items[1].message.flags.flagged;
    app.selected = 0;
    press(&app, 's');
    app.selected = 1;
    press(&app, 's');
    CHECK(app.items.items[0].message.flags.flagged != first && app.items.items[1].message.flags.flagged != second);
    lost = &tmail_rec_edit_changes_call;
    press(&app, 'z');
    CHECK(says(&app, "Not undone") && app.items.items[1].message.flags.flagged != second);
    lost = nullptr;
    press(&app, 'z');
    CHECK(app.items.items[1].message.flags.flagged == second && app.items.items[0].message.flags.flagged != first);
    lost = &tmail_rec_add_change_call;
    press(&app, 's');
    CHECK(says(&app, "z may not undo it") && app.items.items[1].message.flags.flagged != second);
    lost = nullptr;
    press(&app, 'z');
    CHECK(app.items.items[1].message.flags.flagged == second && app.items.items[0].message.flags.flagged != first);

    struct tmail_u32s noted = {0};
    const uint32_t kept = app.items.items[0].message.uid, goes = app.items.items[1].message.uid;
    deletes_done(&app);
    // Made, its answer lost: the list says it went.
    lost = &tmail_rec_set_deletes_call;
    CHECK(tmail_app_delete_forever(&app, 0, STR("INBOX"), 77, &goes, 1));
    CHECK(says(&app, "deleted") && deletes_kept(&app) == 1);
    // Not made as far as anyone can say: he is told to look, and what he moves away or a fetch clears after that isn't
    // deleted by a write that comes late.
    late_never = true;
    CHECK(!tmail_app_delete_forever(&app, 0, STR("INBOX"), 77, &kept, 1));
    CHECK(says(&app, "any still listed isn't deleted") && deletes_kept(&app) == 1);
    late_never = false;
    lost = nullptr;
    open_folder(&app, "INBOX");
    CHECK(app.items.len > 1 && app.items.items[0].message.uid == kept);
    const uint32_t cleared = app.items.items[1].message.uid;
    // He says y here after another window moved it: it isn't deleted, and what is still here is.
    uint32_t both[2] = {};
    struct tmail_err gone;
    for (size_t i = 0; i < 2; i++) {
        CHECK(tmail_store_add_local(&app.store, buf_str(&app.accounts.items[0].id), STR("INBOX"),
                                    STR("Subject: Here\r\n\r\nHere\r\n"), &(struct tmail_flags){}, &both[i], &gone) ==
              status_ok);
    }
    const uint32_t moved = both[0], here = both[1];
    CHECK(tmail_store_remove(&app.store, buf_str(&app.accounts.items[0].id), STR("INBOX"), &moved, 1, &gone) ==
          status_ok);
    CHECK(tmail_app_delete_forever(&app, 0, STR("INBOX"), 77, &moved, 1));
    CHECK(says(&app, "Not deleted: 1 message") && deletes_kept(&app) == 1);
    CHECK(tmail_app_delete_forever(&app, 0, STR("INBOX"), 77, both, 2));
    CHECK(says(&app, "1 deleted. Not deleted: 1 message") && deletes_kept(&app) == 2);
    CHECK(tmail_store_done_deletes(&app.store, buf_str(&app.accounts.items[0].id), STR("INBOX"), &here, 1, &gone) ==
          status_ok);
    CHECK(tmail_app_move_messages(&app, 0, STR("INBOX"), &kept, 1, STR("Archive")));
    struct tmail_err err;
    str id = buf_str(&app.accounts.items[0].id);
    CHECK(tmail_store_add_pending_deletes(&app.store, id, STR("INBOX"), 77, &kept, 1, &noted, app.a, &err) ==
          status_ok);
    CHECK(deletes_kept(&app) == 1);
    CHECK(tmail_store_remove(&app.store, id, STR("INBOX"), &cleared, 1, &err) == status_ok);
    CHECK(tmail_store_add_pending_deletes(&app.store, id, STR("INBOX"), 77, &cleared, 1, &noted, app.a, &err) ==
          status_ok);
    CHECK(noted.len == 0 && deletes_kept(&app) == 1); // the one he was told is deleted
    // That one listed again, and moved away: it isn't deleted either.
    CHECK(tmail_app_move_messages(&app, 0, STR("INBOX"), &goes, 1, STR("Archive")) && deletes_kept(&app) == 0);
    tmail_app_drop(&app);
}

// Puts a made-up message, a draft or one to send, asked for before as each of tried; its id, and in ok whether it was put.
static uint32_t puts_message(struct tmail_app *app, bool draft, const struct tmail_tries *tried, bool *ok) {
    struct tmail_app_putting *p = tmail_app_putting_new(app, draft ? tmail_app_put_draft : tmail_app_put_send, 0);
    buf_put(&p->raw, STR("Subject: made up\r\n\r\nHello\r\n"));
    buf_put(&p->folder, draft ? STR("Drafts") : STR("Sent"));
    buf_put(&p->message_id, STR("made-up@example.org"));
    for (size_t i = 0; i < tried->len; i++) {
        tmail_tries_add(&p->tried, tried->items[i], alloc_heap());
    }
    CHECK(tmail_app_put_start(app, p));
    struct tmail_app_event *e = nullptr;
    CHECK(platform_queue_recv_ms(app->events, (void *)&e, 30'000) == platform_recv_got);
    CHECK(e != nullptr && e->kind == tmail_app_put);
    *ok = e->ok;
    uint32_t id = e->put->id;
    tmail_app_on_event(app, e);
    return id;
}

static size_t still_asked(struct tmail_app *app) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_asks_answer got = {};
    struct error err;
    CHECK(tmail_line_ask(&app->store.line, &tmail_rec_asks_call, &arena.allocator,
                         &(struct tmail_rec_asks_ask){.account = buf_str(&app->accounts.items[0].id)}, &got,
                         &err) == status_ok);
    size_t n = got.asked.len;
    alloc_arena_finish(&arena);
    return n;
}

// What home is told of one asked for, as the PC that asks the servers tells it.
static void home_told(struct tmail_app *app, struct tmail_rec_set_asked_ask ask) {
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct error err;
    ask.account = buf_str(&app->accounts.items[0].id);
    ask.at = 1;
    CHECK(tmail_line_ask(&app->store.line, &tmail_rec_set_asked_call, &arena.allocator, &ask,
                         &(struct tmail_rec_set_asked_answer){}, &err) == status_ok);
    alloc_arena_finish(&arena);
}

// Asked for once more, and again: refused both times, for the same reason, and each is one more try.
static bool refuses(struct tmail_app *app, bool draft, struct tmail_tries *tried, const char *why) {
    bool same = true;
    for (int i = 0; i < 2; i++) {
        bool ok = false;
        const uint32_t id = puts_message(app, draft, tried, &ok);
        same = same && !ok && id != 0 && says(app, why) && !says(app, "Not known");
        tmail_tries_add(tried, (struct tmail_try){.id = id, .draft = draft}, app->a);
    }
    return same;
}

// A message whose asking had no answer, asked for again: one is made, however far the first came.
static void a_message_asked_for_twice_goes_once(void) {
    const struct lang_call *lost = nullptr;
    struct tmail_app app;
    app_new(&app);
    app.demo = false;
    app.store = (struct tmail_store){
        .line = lang_line_to((struct lang_carrier){.carry = late_carry, .ctx = &lost})};
    const struct tmail_tries none = {};
    for (int draft = 0; draft < 2; draft++) {
        bool ok = true;
        const size_t before = still_asked(&app);
        struct tmail_tries tried = {};
        // It came, twice, and nobody said so; then not at all: each takes the place of the one before.
        lost = &tmail_rec_ask_call;
        for (int i = 0; i < 3; i++) {
            late_never = i == 2;
            const uint32_t id = puts_message(&app, draft == 1, &tried, &ok);
            CHECK(!ok && id != 0 && still_asked(&app) == before + 1 && says(&app, "Not known whether it was s"));
            tmail_tries_add(&tried, (struct tmail_try){.id = id, .draft = draft == 1}, app.a);
        }
        late_never = false;
        // Home goes silent before it is asked for: the next time is as this one was.
        lost = &tmail_rec_next_uid_call;
        CHECK(puts_message(&app, draft == 1, &tried, &ok) == 0 && !ok && still_asked(&app) == before + 1);
        lost = nullptr;
        const uint32_t there = puts_message(&app, draft == 1, &tried, &ok);
        CHECK(ok && there != 0 && still_asked(&app) == before + 1);
        tmail_tries_add(&tried, (struct tmail_try){.id = there, .draft = draft == 1}, app.a);
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = there, .state = STR("begun")});
        CHECK(refuses(&app, draft == 1, &tried, "on its way"));
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = there});
        if (draft == 0) {
            // Sent: what is there under its id is the copy for Sent.
            CHECK(refuses(&app, false, &tried, "it went the first time"));
            CHECK(still_asked(&app) == before + 1);
            home_told(&app, (struct tmail_rec_set_asked_ask){.id = there});
        }
        CHECK(refuses(&app, draft == 1, &tried, "done the first time"));
        CHECK(still_asked(&app) == before);
        if (draft == 1) {
            // Saved, and now to be sent: that isn't done yet.
            const uint32_t sent = puts_message(&app, false, &tried, &ok);
            CHECK(ok && still_asked(&app) == before + 1);
            home_told(&app, (struct tmail_rec_set_asked_ask){.id = sent, .given_up = true});
        }
        tmail_tries_drop(&tried);
    }
    // Sent, and nobody said so; saved in Drafts after, which never came: it isn't sent again, however often he asks. One
    // that is being sent is refused so too, and goes again once the server didn't take it.
    for (int done = 0; done < 2; done++) {
        bool ok = false;
        const size_t before = still_asked(&app);
        struct tmail_tries tried = {};
        const uint32_t first = puts_message(&app, false, &none, &ok);
        CHECK(ok);
        tmail_tries_add(&tried, (struct tmail_try){.id = first}, app.a);
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = first, .state = STR("begun")});
        lost = &tmail_rec_ask_call;
        late_never = true;
        const uint32_t never = puts_message(&app, done == 1, &tried, &ok);
        tmail_tries_add(&tried, (struct tmail_try){.id = never, .draft = done == 1}, app.a);
        late_never = false;
        lost = nullptr;
        CHECK(refuses(&app, false, &tried, "on its way"));
        if (done == 1) {
            home_told(&app, (struct tmail_rec_set_asked_ask){.id = first, .copied = true});
            CHECK(refuses(&app, false, &tried, "done the first time") && still_asked(&app) == before);
        } else {
            home_told(&app, (struct tmail_rec_set_asked_ask){.id = first, .state = STR("failed")});
            const uint32_t again = puts_message(&app, false, &tried, &ok);
            CHECK(ok && still_asked(&app) == before + 1);
            home_told(&app, (struct tmail_rec_set_asked_ask){.id = again, .given_up = true});
        }
        tmail_tries_drop(&tried);
    }
    // One that may have gone isn't sent again without a word; one a server refused is.
    for (int unsure = 0; unsure < 2; unsure++) {
        bool ok = false;
        struct tmail_tries tried = {};
        const uint32_t id = puts_message(&app, false, &none, &ok);
        CHECK(ok);
        tmail_tries_add(&tried, (struct tmail_try){.id = id}, app.a);
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = id, .state = STR("begun")});
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = id, .state = STR("failed"), .unsure = unsure == 1});
        const uint32_t again = puts_message(&app, false, &tried, &ok);
        CHECK(ok == (unsure == 0) && (ok || says(&app, "it may have gone")));
        home_told(&app, (struct tmail_rec_set_asked_ask){.id = ok ? again : id, .given_up = true});
        tmail_tries_drop(&tried);
    }
    tmail_app_drop(&app);
}

// A PC that is connected and answers nothing: an ask lasts until it is stopped, as long as one of ix's does at most.
struct silent {
    struct retry_stop *never;
    atomic_uint asks;
};

STATUS static enum status silent_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer,
                                       struct error *err) {
    (void)ask;
    (void)answer;
    struct silent *s = ctx;
    atomic_fetch_add(&s->asks, 1);
    (void)retry_pause(stop != nullptr ? stop : s->never, 20'000);
    error_set(err, "nobody answered");
    return status_failed;
}

// The mail's PC connected and silent: the window is held a moment once, then not at all, whatever is asked; it is asked
// for again on a job, one ask at a time, and q ends the window at once with that ask under way.
static void a_silent_home_holds_up_no_key(void) {
    struct silent silent = {.never = retry_stop_new()};
    struct lang_told told = LANG_TOLD_INIT;
    struct tmail_app app;
    app_new(&app);
    somewhere(&app);
    tmail_app_composer_close(&app);
    app.focus = tmail_focus_list;
    size_t listed = app.items.len;
    struct tmail_limit *limit = tmail_limit_new();
    app.store = (struct tmail_store){
        .line = lang_line_to((struct lang_carrier){.carry = silent_carry, .ctx = &silent, .told = &told}),
        .limit = limit};
    uint64_t began = platform_timer_ms();
    tmail_app_reload(&app);
    CHECK(platform_timer_ms() - began < 10'000);
    CHECK(app.list_failed && app.items.len == listed && tmail_limit_silent(limit));
    CHECK(shows(&app, "can't reach the mail"));

    began = platform_timer_ms();
    app.list_tried -= 10'000;
    unsigned asks = atomic_load(&silent.asks);
    for (int i = 0; i < 20; i++) {
        tmail_app_on_tick(&app);
        app.list_tried -= 10'000;
    }
    open_folder(&app, "Elsewhere");
    CHECK(app.home_asked != nullptr && app.list_failed);
    struct tui_event q = {.kind = tui_event_key, .key = tui_key_new(tui_char('q'), 0)};
    tmail_app_on_terminal_events(&app, &q, 1);
    CHECK(app.quit);
    tmail_app_drop(&app);
    CHECK(platform_timer_ms() - began < 2'500);
    CHECK(atomic_load(&silent.asks) <= asks + 1);

    // It answers again: the list is there, and what he does is asked for.
    app_new(&app);
    size_t all = app.items.len;
    app.store = (struct tmail_store){
        .line = lang_line_to((struct lang_carrier){.carry = silent_carry, .ctx = &silent, .told = &told}),
        .limit = limit};
    tmail_limit_answers(limit);
    open_folder(&app, "INBOX");
    CHECK(tmail_limit_silent(limit));
    app.store.line = mail.line;
    home_asked_again(&app);
    CHECK(!tmail_limit_silent(limit) && !app.list_failed && app.items.len > 0 && all > 0);
    tmail_app_drop(&app);
    tmail_limit_free(limit);
    retry_stop_free(silent.never);
}

int main(void) {
    size_t before = alloc_live();
    alone_store(&mail);
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, alloc_heap());
    struct buf account;
    buf_init(&account, alloc_heap());
    tmail_account_id(&accounts.items[0], &account);
    mail_fill(buf_str(&account));
    buf_drop(&account);
    tmail_accounts_drop(&accounts);
    where_you_were_comes_back();
    a_message_half_written_waits_for_accounts_that_come_late();
    the_kit(); // by day too: a change of the save is held before it lands
    if (SAVED_NIGHT) {
        what_is_gone_falls_back();
        a_setting_changed_is_kept();
        the_mail_away_is_said_and_comes_back();
        a_silent_home_holds_up_no_key();
        with_the_mail_away_nothing_is_done_that_cant_be_undone();
        what_was_made_though_nobody_answered_is_found_so();
        a_message_asked_for_twice_goes_once();
    }
    alone_end();
    CHECK(alloc_live() == before);
    return check_end("saved_test");
}
