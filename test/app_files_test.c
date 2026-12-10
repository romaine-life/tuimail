// app.rs's tests of the reader's links and attachments carried over: o's list, A's and w's, saving
// and the question before a risky file opens, on the demo's first account and mail, in memory.
// Nothing here opens a program or touches the clipboard: y and opening a file aren't pressed.
#include "../src/app.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "sqlite_world.h"

static void on_sent(void *self, size_t account, const struct tmail_request *r) {
    (void)self;
    (void)account;
    (void)r;
}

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
    app->icons = tmail_icons_plain;
    app->has_status = false;
    buf_clear(&app->status.text);
    app->sent = (struct tmail_app_sent){.self = nullptr, .sent = on_sent};
}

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

static void press(struct tmail_app *app, uint32_t ch) {
    tmail_app_on_key(app, tui_key_new(tui_char(ch), 0));
}

static void press_key(struct tmail_app *app, enum tui_key k) {
    tmail_app_on_key(app, tui_key_new(tui_key_code(k), 0));
}

static bool status_is(const struct tmail_app *app, const char *want) {
    return app->has_status && str_eq(buf_str(&app->status.text), str_from(want));
}

static bool status_starts(const struct tmail_app *app, const char *want) {
    return app->has_status && str_starts_with(buf_str(&app->status.text), str_from(want));
}

static void past_grace(struct tmail_app *app) {
    uint64_t now = platform_timer_ms();
    app->confirm_at = now > TMAIL_AGENT_GRACE ? now - TMAIL_AGENT_GRACE : 0;
}

static void screen(struct tmail_app *app, uint16_t width, uint16_t height, struct buf *out) {
    struct tui_buffer b;
    tui_buffer_init(&b, alloc_heap(), tui_rect(0, 0, width, height));
    tmail_ui_draw(app, &b);
    buf_clear(out);
    for (uint16_t y = 0; y < height; y++) {
        for (uint16_t x = 0; x < width; x++) {
            buf_put(out, tui_cell_symbol(tui_buffer_cell(&b, x, y)));
        }
        buf_put_byte(out, '\n');
    }
    tui_buffer_drop(&b);
}

static bool shows(const struct buf *shown, const char *text) {
    return str_find(buf_str(shown), str_from(text)) < shown->len;
}

// The row of shown that holds text, appended to out.
static void row_of(const struct buf *shown, const char *text, struct buf *out) {
    str s = buf_str(shown);
    size_t at = str_find(s, str_from(text));
    if (at >= s.len) {
        return;
    }
    size_t start = at;
    while (start > 0 && s.ptr[start - 1] != '\n') {
        start--;
    }
    size_t end = at;
    while (end < s.len && s.ptr[end] != '\n') {
        end++;
    }
    buf_put(out, str_slice(s, start, end - start));
}

// Opens the inbox's message with this subject in the reader, laid out.
static bool read_message(struct tmail_app *app, const char *subject) {
    app->focus = tmail_focus_list;
    app->selected = 0;
    while (app->selected < app->items.len &&
           !str_eq(buf_str(&app->items.items[app->selected].message.summary.subject), str_from(subject))) {
        app->selected++;
    }
    if (app->selected == app->items.len) {
        return false;
    }
    tmail_app_open_selected(app, true);
    uint64_t until = platform_timer_ms() + 10'000;
    while (platform_timer_ms() < until) {
        const struct tmail_app_reader *r = app->reader;
        if (r != nullptr && !r->has_pending && (r->has_body || r->has_error)) {
            break;
        }
        (void)tmail_app_wait_event(app, 100);
    }
    app->focus = tmail_focus_reader;
    return app->reader != nullptr && app->reader->has_body && app->reader->has_parsed;
}

// Handles events until the status line says something, for up to 10 s.
static void wait_for_status(struct tmail_app *app) {
    app->has_status = false;
    uint64_t until = platform_timer_ms() + 10'000;
    while (!app->has_status && platform_timer_ms() < until) {
        (void)tmail_app_wait_event(app, 100);
    }
}

static void o_lists_the_messages_links_by_site(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(read_message(&app, "Coffee next week?"));
    press(&app, 'o');
    CHECK(app.picker == nullptr && status_is(&app, "No links in this message"));
    CHECK(read_message(&app, "Lunch tomorrow?"));
    press(&app, 'o');
    CHECK(app.picker != nullptr);
    if (app.picker == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.picker->kind == tmail_picker_links && app.picker->items.len >= 1);
    size_t n = 0;
    while (n < app.picker->items.len &&
           !str_eq(buf_str(&app.picker->items.items[n]), STR("https://ramen.example.com/menu"))) {
        n++;
    }
    CHECK(n < app.picker->items.len && str_eq(buf_str(&app.picker->hosts.items[n]), STR("ramen.example.com")));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 120, 30, &shown);
    CHECK(shows(&shown, "Open a link") && shows(&shown, "Enter open") && shows(&shown, "y copy"));
    // Enter opens it: in the demo, says what it would open.
    app.picker->selected = n;
    press_key(&app, tui_key_enter);
    CHECK(app.picker == nullptr && status_is(&app, "Would open https://ramen.example.com/menu"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void the_link_list_says_what_each_link_says_beside_its_real_site(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct allocator *a = app.a;
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_links;
    buf_init(&p->folder, a);
    buf_init(&p->title, a);
    buf_put(&p->title, STR(" Open a link "));
    const char *const links[][3] = {
        {"https://r.example.com/a?id=1", "r.example.com", "Aerial view"},
        {"https://r.example.com/b?id=2", "r.example.com", "Try it"},
        {"https://evil.example/x", "evil.example", ""},
    };
    for (size_t k = 0; k < 3; k++) {
        tmail_bufs_push(&p->items, str_from(links[k][0]), a);
        tmail_bufs_push(&p->hosts, str_from(links[k][1]), a);
        tmail_bufs_push(&p->saids, str_from(links[k][2]), a);
    }
    app.picker = p;
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 160, 30, &shown);
    struct buf row;
    buf_init(&row, alloc_heap());
    row_of(&shown, "Aerial view", &row);
    CHECK(shows(&row, "r.example.com") && shows(&row, "id=1"));
    buf_clear(&row);
    row_of(&shown, "Try it", &row);
    CHECK(shows(&row, "id=2"));
    buf_clear(&row);
    row_of(&shown, "evil.example/x", &row);
    CHECK(shows(&row, "evil.example  "));
    buf_drop(&row);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void attachments_are_listed_and_saved_without_overwriting(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(read_message(&app, "Coffee next week?"));
    press(&app, 'w');
    CHECK(app.picker == nullptr && status_is(&app, "No attachments in this message"));
    CHECK(read_message(&app, "Lunch tomorrow?"));
    press(&app, 'A');
    CHECK(app.picker != nullptr);
    if (app.picker == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.picker->kind == tmail_picker_attachments && app.picker->items.len == 1);
    CHECK(str_starts_with(buf_str(&app.picker->items.items[0]), STR("menu.pdf  (application/pdf, ")));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 120, 30, &shown);
    CHECK(shows(&shown, "Attachments") && shows(&shown, "s save to Downloads"));
    // The demo's files are made up.
    press(&app, 's');
    CHECK(app.picker == nullptr && status_is(&app, "The demo's files are made up: nothing is saved"));
    // Saved to the downloads folder, never over a file.
    app.demo = false;
    struct error err;
    struct buf tmp;
    buf_init(&tmp, alloc_heap());
    platform_temp_dir(&tmp);
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_format(&name, "tuimail-app-files-%u", (unsigned)platform_process_id());
    struct buf dir;
    buf_init(&dir, alloc_heap());
    platform_path_join(&dir, buf_str(&tmp), buf_str(&name));
    app.settings.downloads.some = true;
    buf_init(&app.settings.downloads.value, app.a); // unset, it owns nothing
    buf_put(&app.settings.downloads.value, buf_str(&dir));
    struct buf first;
    buf_init(&first, alloc_heap());
    platform_path_join(&first, buf_str(&dir), STR("menu.pdf"));
    struct buf second;
    buf_init(&second, alloc_heap());
    platform_path_join(&second, buf_str(&dir), STR("menu (1).pdf"));
    for (size_t k = 0; k < 2; k++) {
        press(&app, 'A');
        press(&app, 's');
        wait_for_status(&app);
        CHECK(status_starts(&app, "Saved ") && !app.status.error);
    }
    CHECK(platform_is_file(buf_str(&first)) && platform_is_file(buf_str(&second)));
    // The message changed since its files were listed: nothing is saved.
    tmail_app_extract(&app, 0, STR("other.pdf"), false, false);
    wait_for_status(&app);
    CHECK(status_is(&app, "The message changed since its files were listed: open it again"));
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    buf_drop(&second);
    buf_drop(&first);
    buf_drop(&dir);
    buf_drop(&name);
    buf_drop(&tmp);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_risky_file_asks_before_it_opens(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct tmail_app_place place = {.account = 0};
    buf_init(&place.folder, app.a);
    buf_put(&place.folder, STR("INBOX"));
    tmail_app_open_place(&app, &place);
    CHECK(read_message(&app, "Invitation: Sprint planning, Mon 10:00"));
    press(&app, 'A');
    press_key(&app, tui_key_enter);
    CHECK(app.picker == nullptr && app.confirm != nullptr);
    if (app.confirm == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.confirm->kind == tmail_confirm_open_attachment && str_eq(buf_str(&app.confirm->name), STR("invite.ics")));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 120, 30, &shown);
    CHECK(shows(&shown, "Open this file?") && shows(&shown, "invite.ics"));
    // Any other key cancels.
    past_grace(&app);
    app.has_status = false;
    press(&app, 'n');
    CHECK(app.confirm == nullptr && !app.has_status);
    // What's opened without a yes is checked again, by the name it was saved under.
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_extracted);
    e->ok = true;
    e->open = true;
    buf_put(&e->raw, STR("invite.ics"));
    tmail_app_on_extracted(&app, e);
    CHECK(status_is(&app, "Not opened: invite.ics is a kind of file that asks first") && app.status.error);
    tmail_app_event_free(e);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_file_is_opened_only_as_the_one_it_was_listed_as(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    CHECK(read_message(&app, "Lunch tomorrow?"));
    struct buf tmp;
    buf_init(&tmp, alloc_heap());
    platform_temp_dir(&tmp);
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_format(&name, "tuimail-open-%u", (unsigned)platform_process_id());
    struct buf dir;
    buf_init(&dir, alloc_heap());
    platform_path_join(&dir, buf_str(&tmp), buf_str(&name));
    buf_clear(&app.data_dir);
    buf_put(&app.data_dir, buf_str(&dir));
    app.has_data_dir = true;
    app.demo = false;
    // The server sends the message again with other files in it.
    if (app.reader != nullptr) {
        buf_clear(&app.reader->raw);
        buf_put(&app.reader->raw, STR("From: a@b.c\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n"
                                      "--b\r\nContent-Type: text/plain\r\n\r\nx\r\n"
                                      "--b\r\nContent-Type: application/octet-stream; name=\"run.desktop\"\r\n\r\n"
                                      "x\r\n--b--\r\n"));
        app.reader->has_raw = true;
    }
    tmail_app_extract(&app, 0, STR("photo.jpg"), true, false);
    wait_for_status(&app);
    CHECK(app.has_status && app.status.error && str_find(buf_str(&app.status.text), STR("changed")) < app.status.text.len);
    struct buf opened;
    buf_init(&opened, alloc_heap());
    platform_path_join(&opened, buf_str(&dir), STR("opened"));
    struct buf file;
    buf_init(&file, alloc_heap());
    platform_path_join(&file, buf_str(&opened), STR("run.desktop"));
    CHECK(!platform_is_file(buf_str(&file)));
    struct error err;
    if (platform_is_dir(buf_str(&dir))) {
        CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    }
    buf_drop(&file);
    buf_drop(&opened);
    buf_drop(&dir);
    buf_drop(&name);
    buf_drop(&tmp);
    tmail_app_drop(&app);
}

int main(void) {
    size_t before = alloc_live();
    o_lists_the_messages_links_by_site();
    the_link_list_says_what_each_link_says_beside_its_real_site();
    attachments_are_listed_and_saved_without_overwriting();
    a_risky_file_asks_before_it_opens();
    a_file_is_opened_only_as_the_one_it_was_listed_as();
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("app_files_test");
}
