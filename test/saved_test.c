// tuimail's save (saved.c, ORD-707): ix/save's kit on it (every field, save → restore → save the
// same bytes, every kept save restored); where the person was, read back into another app over the
// same mail; what a restore falls back to when an account, a folder or a message is gone; and the
// checkpoint: written, read back by the next start, refused to a second tuimail. On the demo's
// accounts and mail, in memory, connecting nowhere.
#include "../src/app.h"

#include <save/kit.h>
#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "platform/hand.h"
#include "save/save.h"
#include "sqlite_world.h"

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
    static str carried[] = {STR("a1")};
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
                                                   .check_minutes = 15, .has_check_minutes = true,
                                                   .fetch_count = 100, .has_fetch_count = true,
                                                   .sidebar_width = 30, .has_sidebar_width = true,
                                                   .downloads = STR("/home/sam/mail"), .has_downloads = true,
                                                   .agents = false, .has_agents = true,
                                                   .confirm_agents = false, .has_confirm_agents = true,
                                                   .agent_changes_per_hour = 50, .has_agent_changes_per_hour = true,
                                                   .session = STR(""), .has_session = true};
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
                             .keychain_carried = {.items = carried, .len = 1}};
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

// The demo's account and mail, its folders read back, the default settings.
static void app_new(struct tmail_app *app) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 1, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    tmail_demo_fill(&app->store, &app->accounts.items[0].account);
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
    struct tmail_app after;
    app_new(&after);
    carried(&before, &after);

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

static void a_search_and_a_collapsed_account_come_back(void) {
    struct tmail_app before;
    app_new(&before);
    open_folder(&before, "INBOX");
    before.has_search = true;
    buf_put(&before.search, STR("lunch"));
    tmail_app_reload(&before);
    before.accounts.items[0].expanded = false;
    before.focus = tmail_focus_sidebar;
    struct tmail_app after;
    app_new(&after);
    carried(&before, &after);
    CHECK(after.has_search && str_eq(buf_str(&after.search), STR("lunch")));
    CHECK(after.items.len == before.items.len);
    CHECK(!after.accounts.items[0].expanded);
    CHECK(after.focus == tmail_focus_sidebar);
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

static void the_checkpoint(void) {
    struct buf path;
    save_path(&path);
    struct error err;

    // None yet: the app opens as it starts.
    struct tmail_app app;
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(app.saving != nullptr);
    CHECK(app.composer == nullptr);
    somewhere(&app);
    tmail_saved_checkpoint(&app);
    tmail_saved_checkpoint(&app); // nothing changed: nothing written
    tmail_saved_close(&app);
    tmail_saved_close(&app); // closing a closed one does nothing
    tmail_app_drop(&app);

    // A release or a crash: the next start is where it was.
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(!app.place.all_inboxes && app.selected == 2);
    CHECK(app.composer != nullptr && app.composer->files.len == 1);

    // A second tuimail can't open the save the first holds: it keeps none.
    struct tmail_app other;
    app_new(&other);
    CHECK(tmail_saved_open(&other, buf_str(&path), &err) == status_failed);
    CHECK(other.saving == nullptr);
    tmail_saved_checkpoint(&other);
    tmail_app_drop(&other);

    // The message written is sent or closed: the save holds none.
    tmail_app_composer_close(&app);
    tmail_saved_checkpoint(&app);
    tmail_app_drop(&app);
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(app.composer == nullptr && app.selected == 2);
    tmail_app_drop(&app);

    (void)platform_file_remove(buf_str(&path), &err);
    buf_drop(&path);
}

// The handles (ORD-728). The agent listener, kept while tuimail listens and listed by the save, goes
// across a release to the next tuimail (this process here), which takes it to listen on, once.
// After a crash nothing came across: nothing is taken, and a sign-in the save lists as waiting in
// the browser is given up and said so.
static void the_agent_listener_goes_across_a_release(void) {
    struct buf path;
    save_path(&path);
    struct buf sock;
    buf_init(&sock, alloc_heap());
    platform_temp_dir(&sock);
    buf_format(&sock, "%ctuimail-saved-%u.sock", platform_path_separator(), (unsigned)platform_process_id());
    struct error err;
    if (platform_file_exists(buf_str(&sock))) (void)platform_file_remove(buf_str(&sock), &err);

    // A first tuimail: it listens for agents, and its checkpoint keeps the listener.
    struct tmail_app app;
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(tmail_saved_agents_taken(&app) == -1);
    struct tmail_agent_listener *l = nullptr;
    bool held = false;
    struct tmail_err terr;
    CHECK(tmail_agent_listen(buf_str(&sock), (struct tmail_agent_sink){0}, &l, &held, &terr) == status_ok);
    if (l == nullptr) {
        tmail_app_drop(&app);
        buf_drop(&sock);
        buf_drop(&path);
        return;
    }
    intptr_t first = tmail_agent_listener_socket(l);
    app.agents = l;
    tmail_saved_checkpoint(&app);

    // The release: what the save lists is handed to the next build.
    struct save_handing handing;
    CHECK(save_handing_start(5000, &handing, &err) == status_ok);
    CHECK(handing.os.len == 1);
    struct platform_process self = {0};
    CHECK(platform_process_open(platform_process_id(), &self, &err) == status_ok);
    struct buf table, left_out;
    buf_init(&table, alloc_heap());
    buf_init(&left_out, alloc_heap());
    save_handing_give(&handing, &self, &table, &left_out);
    CHECK(left_out.len == 0);
    save_handing_end(&handing);
    platform_process_close(&self);
    app.agents = nullptr; // still listening, as the old world's is till it ends
    tmail_app_drop(&app);
    CHECK(save_handles_collect(buf_str(&table), &err) == status_ok);

    // The next tuimail takes it, once.
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    intptr_t taken = tmail_saved_agents_taken(&app);
    CHECK(taken != -1);
    CHECK(tmail_saved_agents_taken(&app) == -1);
    CHECK(save_handles_release() == 0);
    tmail_app_drop(&app);
    // On Windows the copy is its own socket; on Unix it is the one descriptor.
    if (taken != -1 && taken != first) {
        platform_handle_close((struct platform_handle){platform_handle_socket, taken});
    }
    tmail_agent_listener_stop(l);

    // A crash, with a sign-in waiting in the browser: nothing came across.
    struct tmail_saved_save_handle listener = {.token = 99, .kind = platform_handle_socket};
    struct tmail_saved_sign_in in = {.account = STR("demo"),
                                     .state = STR("st8"),
                                     .verifier = STR("ver"),
                                     .redirect = STR("http://localhost:4242/"),
                                     .port = 4242,
                                     .until_ms = platform_unix_ms() + 60'000,
                                     .listeners = {.items = &listener, .len = 1}};
    struct tmail_saved_save crashed = {.sign_in = &in};
    struct save_file f;
    CHECK(save_open_at(buf_str(&path), tmail_saved_save_declaration, &f, &held, &err) == status_ok);
    CHECK(save_write(&f, &tmail_saved_save_desc, &crashed, &err) == status_ok);
    CHECK(save_flush(&f, &err) == status_ok);
    save_close(&f);
    app_new(&app);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(tmail_saved_agents_taken(&app) == -1);
    CHECK(app.signing_in == nullptr);
    CHECK(app.has_status && app.status.error);
    CHECK(str_eq(buf_str(&app.status.text), STR("A sign-in waiting in your browser was lost: sign in again")));
    tmail_app_drop(&app);

    (void)platform_file_remove(buf_str(&path), &err);
    if (platform_file_exists(buf_str(&sock))) (void)platform_file_remove(buf_str(&sock), &err);
    buf_drop(&table);
    buf_drop(&left_out);
    buf_drop(&sock);
    buf_drop(&path);
}

// The settings: the declared defaults until one is changed on the settings tab, which the save keeps
// (only that one) and the next start reads back.
static void a_setting_changed_is_kept(void) {
    struct tmail_settings defaults;
    tmail_settings_init(&defaults, alloc_heap());
    CHECK(defaults.agents && defaults.threads && defaults.confirm_send && !defaults.confirm_delete);
    CHECK(defaults.check_minutes == 5 && defaults.fetch_count == 300 && defaults.sidebar_width == 28);
    CHECK(str_eq(buf_str(&defaults.theme), STR(TMAIL_THEME_DEFAULT)));
    CHECK(str_eq(buf_str(&defaults.session), STR("https://tuimail.home.romaine.life")));
    CHECK(!defaults.downloads.some && defaults.notifications == tmail_notifications_auto);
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
    tmail_saved_set_notifications(&app, tmail_notifications_off);
    tmail_app_drop(&app);

    app_new(&app);
    CHECK(app.settings.threads && app.settings.notifications == tmail_notifications_auto);
    CHECK(tmail_saved_open(&app, buf_str(&path), &err) == status_ok);
    CHECK(!app.settings.threads && app.settings.notifications == tmail_notifications_off);
    CHECK(str_eq(buf_str(&app.settings.theme), STR("dracula")) && str_eq(buf_str(&app.colors.name), STR("Dracula")));
    CHECK(app.settings.agents && app.settings.confirm_send); // the rest as declared
    CHECK(app.settings_kept != nullptr && app.settings_kept->has_threads && !app.settings_kept->has_agents);
    tmail_app_drop(&app);

    (void)platform_file_remove(buf_str(&path), &err);
    buf_drop(&path);
}

int main(void) {
    size_t before = alloc_live();
    the_kit();
    where_you_were_comes_back();
    a_search_and_a_collapsed_account_come_back();
    what_is_gone_falls_back();
    the_checkpoint();
    a_setting_changed_is_kept();
    the_agent_listener_goes_across_a_release();
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("saved_test");
}
