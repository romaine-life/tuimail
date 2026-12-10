// app.rs's tests of writing mail carried over: replies, the send question, drafts, mailto links and
// attaching, on the demo's first account and mail, in memory, connecting nowhere.
#include "../src/app.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "sqlite_world.h"

// What the app last sent a worker.
static enum tmail_request_kind last_kind;

static void on_sent(void *self, size_t account, const struct tmail_request *r) {
    (void)self;
    (void)account;
    last_kind = r->kind;
}

// The demo's first account, an empty store, the default settings.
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

// The demo's mail, its folders read back.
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

static void ctrl(struct tmail_app *app, uint32_t ch) {
    tmail_app_on_key(app, tui_key_new(tui_char(ch), TUI_KEY_CONTROL));
}

static void press_key(struct tmail_app *app, enum tui_key k) {
    tmail_app_on_key(app, tui_key_new(tui_key_code(k), 0));
}

static void type(struct tmail_app *app, const char *text) {
    for (size_t i = 0; text[i] != 0; i++) {
        press(app, (unsigned char)text[i]);
    }
}

static bool status_is(const struct tmail_app *app, const char *want) {
    return app->has_status && str_eq(buf_str(&app->status.text), str_from(want));
}

static bool status_has(const struct tmail_app *app, const char *want) {
    str s = buf_str(&app->status.text);
    return app->has_status && str_find(s, str_from(want)) < s.len;
}

static void past_grace(struct tmail_app *app) {
    uint64_t now = platform_timer_ms();
    app->confirm_at = now > TMAIL_AGENT_GRACE ? now - TMAIL_AGENT_GRACE : 0;
}

static void open_folder(struct tmail_app *app, const char *folder) {
    struct tmail_app_place place = {.account = 0};
    buf_init(&place.folder, app->a);
    buf_put(&place.folder, str_from(folder));
    tmail_app_open_place(app, &place);
}

static size_t in_folder(struct tmail_app *app, const char *folder) {
    open_folder(app, folder);
    return app->items.len;
}

// Handles events until a composer is open, for up to 10 s.
static bool wait_for_composer(struct tmail_app *app) {
    uint64_t until = platform_timer_ms() + 10'000;
    while (app->composer == nullptr && platform_timer_ms() < until) {
        (void)tmail_app_wait_event(app, 100);
    }
    return app->composer != nullptr;
}

// Handles events until the composer has gone, for up to 10 s.
static bool wait_for_close(struct tmail_app *app) {
    uint64_t until = platform_timer_ms() + 10'000;
    while (app->composer != nullptr && platform_timer_ms() < until) {
        (void)tmail_app_wait_event(app, 100);
    }
    return app->composer == nullptr;
}

static bool draft_says(struct tmail_app *app, const char *to, const char *subject) {
    struct tmail_draft d;
    tmail_composer_draft(app->composer, &d);
    bool same = str_eq(buf_str(&d.to), str_from(to)) && str_eq(buf_str(&d.subject), str_from(subject));
    tmail_draft_drop(&d);
    return same;
}

static bool body_has(struct tmail_app *app, const char *text) {
    struct tmail_draft d;
    tmail_composer_draft(app->composer, &d);
    bool has = str_find(buf_str(&d.body), str_from(text)) < d.body.len;
    tmail_draft_drop(&d);
    return has;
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

// Two accounts, work and home, both with the demo's mail (app.rs's two_accounts, whose home is a
// POP3 account, which the C hasn't: here it is IMAP too).
static void app_two(struct tmail_app *app) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    tmail_demo_accounts(&accounts, a);
    buf_clear(&accounts.items[1].name);
    buf_put(&accounts.items[1].name, STR("home"));
    buf_clear(&accounts.items[1].email);
    buf_put(&accounts.items[1].email, STR("sam@home.example"));
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 2, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    app->icons = tmail_icons_plain;
    app->has_status = false;
    buf_clear(&app->status.text);
    app->sent = (struct tmail_app_sent){.self = nullptr, .sent = on_sent};
    tmail_demo_fill(&app->store, &app->accounts.items[1].account);
    with_mail(app);
}

// The subjects in an account's Drafts, a line each.
static void drafts(struct tmail_app *app, size_t account, struct buf *out) {
    buf_init(out, alloc_heap());
    struct tmail_messages list = {0};
    struct tmail_err err;
    CHECK(tmail_store_messages(&app->store, buf_str(&app->accounts.items[account].id), STR("Drafts"), 20, &list,
                               alloc_heap(), &err) == status_ok);
    for (size_t i = 0; i < list.len; i++) {
        buf_put(out, buf_str(&list.items[i].summary.subject));
        buf_put_byte(out, '\n');
    }
    tmail_messages_drop(&list);
}

static size_t lines(const struct buf *b) {
    size_t n = 0;
    for (size_t i = 0; i < b->len; i++) {
        n += b->ptr[i] == '\n';
    }
    return n;
}

// Opens work's saved draft in the composer.
static bool edit_works_draft(struct tmail_app *app) {
    open_folder(app, "Drafts");
    app->focus = tmail_focus_list;
    app->selected = 0;
    tmail_app_open_selected(app, true);
    return wait_for_composer(app);
}

static void set_known(struct tmail_app *app, uint32_t uidvalidity) {
    struct tmail_err err;
    CHECK(tmail_store_set_known(&app->store, buf_str(&app->accounts.items[0].id), STR("Drafts"),
                                (struct tmail_known){.uidvalidity = uidvalidity, .low = 1, .high = 10},
                                &err) == status_ok);
}

static void a_draft_sent_from_another_account_leaves_that_accounts_mail_alone(void) {
    struct tmail_app app;
    app_two(&app);
    struct buf home;
    drafts(&app, 1, &home);
    CHECK(lines(&home) >= 1);
    CHECK(edit_works_draft(&app));
    struct buf work;
    drafts(&app, 0, &work);
    // From switched to home, then sent.
    app.composer->field = tmail_field_from;
    press_key(&app, tui_key_right);
    CHECK(app.composer->account == 1);
    app.settings.confirm_send = false;
    ctrl(&app, 's');
    CHECK(wait_for_close(&app));
    struct buf after;
    drafts(&app, 1, &after);
    CHECK(str_eq(buf_str(&after), buf_str(&home))); // home's drafts stay
    buf_drop(&after);
    drafts(&app, 0, &after);
    CHECK(lines(&after) < lines(&work)); // work's draft goes
    buf_drop(&after);
    buf_drop(&work);
    buf_drop(&home);
    tmail_app_drop(&app);
}

static void a_folder_made_again_on_the_server_keeps_its_new_messages_safe(void) {
    struct tmail_app app;
    app_two(&app);
    set_known(&app, 1);
    CHECK(edit_works_draft(&app));
    struct buf before;
    drafts(&app, 0, &before);
    // The server makes Drafts again: UID 1 is another message now.
    set_known(&app, 999);
    app.settings.confirm_send = false;
    ctrl(&app, 's');
    CHECK(wait_for_close(&app));
    struct buf after;
    drafts(&app, 0, &after);
    CHECK(str_eq(buf_str(&after), buf_str(&before))); // nothing deleted under a new UIDVALIDITY
    buf_drop(&after);

    // A question asked before the change does nothing after it.
    set_known(&app, 1);
    struct tmail_messages list = {0};
    struct tmail_err err;
    CHECK(tmail_store_messages(&app.store, buf_str(&app.accounts.items[0].id), STR("Drafts"), 1, &list, app.a,
                               &err) == status_ok &&
          list.len == 1);
    struct tmail_confirm c = {.kind = tmail_confirm_delete_forever, .account = 0, .uidvalidity = 1};
    buf_init(&c.folder, app.a);
    buf_put(&c.folder, STR("Drafts"));
    if (list.len == 1) {
        tmail_u32s_push(&c.uids, list.items[0].uid, app.a);
    }
    tmail_messages_drop(&list);
    tmail_app_ask(&app, &c);
    set_known(&app, 999);
    past_grace(&app);
    press(&app, 'y');
    drafts(&app, 0, &after);
    CHECK(str_eq(buf_str(&after), buf_str(&before)));
    buf_drop(&after);
    buf_drop(&before);
    tmail_app_drop(&app);
}

static void a_reply_is_written_and_sent_in_the_demo(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.settings.confirm_send = false;
    size_t sent_before = in_folder(&app, "Sent");
    open_folder(&app, "INBOX");
    app.focus = tmail_focus_list;
    app.selected = 0;
    uint32_t uid = app.items.items[0].message.uid;
    press(&app, 'r');
    CHECK(wait_for_composer(&app));
    if (app.composer == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.composer->kind == tmail_compose_reply && app.composer->replying.has);
    CHECK(draft_says(&app, "Alice Rivera <alice@example.com>", "Re: Lunch tomorrow?"));
    CHECK(body_has(&app, "> Are we still on for noon?"));
    ctrl(&app, 's');
    CHECK(wait_for_close(&app));
    CHECK(status_is(&app, "Sent to 1 recipient"));
    CHECK(in_folder(&app, "Sent") == sent_before + 1);
    struct tmail_message m;
    bool found = false;
    struct tmail_err err;
    CHECK(tmail_store_message(&app.store, buf_str(&app.accounts.items[0].id), STR("INBOX"), uid, &m, &found, app.a,
                              &err) == status_ok &&
          found);
    CHECK(found && m.flags.answered);
    if (found) {
        tmail_message_drop(&m);
    }
    tmail_app_drop(&app);
}

static void a_yes_sends_only_the_message_it_was_asked_about(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    size_t sent_before = in_folder(&app, "Sent");
    open_folder(&app, "INBOX");
    press(&app, 'c');
    if (app.composer == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.composer->kind == tmail_compose_new && app.composer->field == tmail_field_to);
    type(&app, "bob@example.org");
    app.composer->field = tmail_field_subject;
    type(&app, "Plans");
    ctrl(&app, 's');
    if (app.confirm == nullptr || app.composer == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.confirm->kind == tmail_confirm_send);
    CHECK(app.confirm->recipients.len == 1 && str_eq(buf_str(&app.confirm->subject), STR("Plans")));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "Send?") && shows(&shown, "bob@example.org"));
    // The message changes under the question (a paste): y asks about this one instead.
    tmail_composer_paste(app.composer, STR(" again"));
    past_grace(&app);
    press(&app, 'y');
    CHECK(app.composer != nullptr && !app.composer->sending);
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_send);
    CHECK(status_is(&app, "The message changed: check it again"));
    past_grace(&app);
    press(&app, 'y');
    CHECK(wait_for_close(&app));
    CHECK(status_is(&app, "Sent to 1 recipient"));
    CHECK(in_folder(&app, "Sent") == sent_before + 1);
    // Without a subject it asks, even with confirm_send off.
    app.settings.confirm_send = false;
    press(&app, 'c');
    type(&app, "bob@example.org");
    ctrl(&app, 's');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_send);
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "It has no subject."));
    // Any other key keeps writing.
    past_grace(&app);
    press(&app, 'n');
    CHECK(app.confirm == nullptr && app.composer != nullptr);
    // Nobody to send to.
    tmail_app_composer_close(&app);
    press(&app, 'c');
    ctrl(&app, 's');
    CHECK(status_is(&app, "Who is it to? Write an address in To") && app.composer != nullptr);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_reply_made_ready_late_does_not_take_over_a_send_question(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    open_folder(&app, "INBOX");
    app.focus = tmail_focus_list;
    app.selected = 0;
    press(&app, 'r');
    // A new message is written before the reply is ready.
    struct tmail_draft draft;
    tmail_draft_init(&draft, app.a);
    buf_put(&draft.to, STR("bob@example.org"));
    tmail_app_compose(&app, 0, tmail_compose_new, &draft);
    tmail_draft_drop(&draft);
    ctrl(&app, 's');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_send);
    uint64_t until = platform_timer_ms() + 10'000;
    while (!status_has(&app, "A message is open") && platform_timer_ms() < until) {
        (void)tmail_app_wait_event(&app, 100);
    }
    CHECK(status_is(&app, "A message is open: finish it, then start the reply again"));
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_send);
    CHECK(app.composer != nullptr && app.composer->kind == tmail_compose_new);
    tmail_app_drop(&app);
}

static void closing_a_written_message_asks_to_keep_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    // Nothing written: Esc just closes.
    press(&app, 'c');
    press_key(&app, tui_key_esc);
    CHECK(app.composer == nullptr && app.confirm == nullptr);
    // Written, then thrown away.
    press(&app, 'c');
    type(&app, "bob@example.org");
    press_key(&app, tui_key_esc);
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_close_composer);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "Close the message?"));
    past_grace(&app);
    press(&app, 'n');
    CHECK(app.composer == nullptr && status_is(&app, "Discarded"));
    // Ctrl-c closes it as Esc does, asking: kept in Drafts.
    size_t drafts = in_folder(&app, "Drafts");
    press(&app, 'c');
    if (app.composer == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    type(&app, "bob@example.org");
    app.composer->field = tmail_field_subject;
    type(&app, "Later");
    ctrl(&app, 'c');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_close_composer);
    past_grace(&app);
    press(&app, 'y');
    CHECK(app.composer == nullptr && status_is(&app, "Saved in Drafts"));
    CHECK(in_folder(&app, "Drafts") == drafts + 1);
    // A draft opens in the composer, and once sent it's gone from Drafts.
    app.focus = tmail_focus_list;
    app.selected = 0;
    while (app.selected < app.items.len &&
           !str_eq(buf_str(&app.items.items[app.selected].message.summary.subject), STR("Later"))) {
        app.selected++;
    }
    CHECK(app.selected < app.items.len);
    press_key(&app, tui_key_enter);
    CHECK(wait_for_composer(&app));
    if (app.composer == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.composer->kind == tmail_compose_draft && app.composer->draft_of.has);
    CHECK(draft_says(&app, "bob@example.org", "Later"));
    app.settings.confirm_send = false;
    ctrl(&app, 's');
    CHECK(wait_for_close(&app));
    CHECK(status_is(&app, "Sent to 1 recipient"));
    CHECK(in_folder(&app, "Drafts") == drafts);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_mailto_link_is_written_in_tuimail(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    tmail_app_open_selected(&app, true);
    CHECK(app.reader != nullptr);
    tmail_app_open_link(&app, STR("mailto:help@example.org?subject=Question&body=x"));
    CHECK(app.composer != nullptr);
    if (app.composer == nullptr || app.reader == nullptr) {
        tmail_app_drop(&app);
        return;
    }
    CHECK(app.composer->kind == tmail_compose_new);
    CHECK(app.composer->account == app.reader->account);
    CHECK(draft_says(&app, "help@example.org", "Question"));
    struct tmail_draft d;
    tmail_composer_draft(app.composer, &d);
    CHECK(d.body.len == 0);
    tmail_draft_drop(&d);
    tmail_app_drop(&app);
}

static void a_download_that_failed_drops_the_reply_waiting_for_it(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.demo = false;
    // A message whose text isn't here.
    tmail_app_start_from(&app, 0, STR("INBOX"), 9999, tmail_pending_reply);
    CHECK(status_is(&app, "Downloading the message…") && last_kind == tmail_request_body);
    CHECK(app.pending.has && app.pending.uid == 9999);
    struct tmail_event *e = ALLOC(app.a, struct tmail_event, 1);
    tmail_event_init(e, tmail_event_body, app.a);
    buf_put(&e->folder, STR("INBOX"));
    e->uid = 9999;
    e->answer = tmail_answer_failed;
    buf_put(&e->bytes, STR("The account is offline"));
    tmail_app_on_worker(&app, 0, e);
    ALLOC_DROP(app.a, e, 1);
    CHECK(!app.pending.has && app.composer == nullptr);
    CHECK(app.has_status && app.status.error && status_has(&app, "offline"));
    CHECK(str_starts_with(buf_str(&app.status.text), STR("Not opened in the composer: ")));
    tmail_app_drop(&app);
}

static void files_are_attached_by_their_full_path(void) {
    struct tmail_app app;
    app_new(&app);
    struct error err;
    struct buf dir;
    buf_init(&dir, alloc_heap());
    platform_temp_dir(&dir);
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_format(&name, "tuimail-app-attach-%u", (unsigned)platform_process_id());
    struct buf folder;
    buf_init(&folder, alloc_heap());
    platform_path_join(&folder, buf_str(&dir), buf_str(&name));
    CHECK(platform_dir_create_all(buf_str(&folder), &err) == status_ok);
    struct buf report;
    buf_init(&report, alloc_heap());
    platform_path_join(&report, buf_str(&folder), STR("report one.pdf"));
    CHECK(platform_file_write(buf_str(&report), STR("REPORT"), &err) == status_ok);
    press(&app, 'c');
    CHECK(app.composer != nullptr);
    ctrl(&app, 'o');
    CHECK(app.prompt != nullptr && app.prompt->kind == tmail_prompt_attach);
    if (app.composer == nullptr) {
        CHECK(platform_dir_remove_all(buf_str(&folder), &err) == status_ok);
        buf_drop(&report);
        buf_drop(&folder);
        buf_drop(&name);
        buf_drop(&dir);
        tmail_app_drop(&app);
        return;
    }
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "Attach a file"));
    tmail_app_prompt_close(&app);
    // Not a full path.
    tmail_app_attach(&app, STR("report.pdf"));
    CHECK(status_is(&app, "Give the file's full path (or drop it on the window)"));
    CHECK(app.composer->files.len == 0);
    // Quoted, as a drop gives it.
    struct buf quoted;
    buf_init(&quoted, alloc_heap());
    buf_format(&quoted, "'%.*s'", (int)report.len, report.ptr);
    tmail_app_attach(&app, buf_str(&quoted));
    CHECK(app.composer->files.len == 1);
    // A path pasted outside the text attaches it too.
    tmail_app_composer_paste(&app, buf_str(&report));
    CHECK(app.composer->files.len == 2);
    struct tmail_draft d;
    tmail_composer_draft(app.composer, &d);
    CHECK(d.to.len == 0);
    tmail_draft_drop(&d);
    // In the text it's text.
    app.composer->field = tmail_field_body;
    tmail_app_composer_paste(&app, buf_str(&report));
    CHECK(app.composer->files.len == 2 && body_has(&app, "report one.pdf"));
    app.composer->field = tmail_field_files;
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "report one.pdf (") && shows(&shown, "x takes one off"));
    CHECK(platform_dir_remove_all(buf_str(&folder), &err) == status_ok);
    buf_drop(&quoted);
    buf_drop(&shown);
    buf_drop(&report);
    buf_drop(&folder);
    buf_drop(&name);
    buf_drop(&dir);
    tmail_app_drop(&app);
}

static void the_composer_is_drawn_in_place_of_the_panes(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    press(&app, 'c');
    CHECK(app.composer != nullptr);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "New message"));
    CHECK(shows(&shown, "From     Sam Taylor <me@example.org>"));
    CHECK(shows(&shown, "Subject"));
    CHECK(shows(&shown, "Ctrl-s send"));
    // Addresses offered under the field.
    struct tmail_addr bob;
    buf_init(&bob.name, alloc_heap());
    buf_init(&bob.addr, alloc_heap());
    buf_put(&bob.name, STR("Bob Stone"));
    buf_put(&bob.addr, STR("bob@example.org"));
    struct tmail_err err;
    CHECK(tmail_store_remember(&app.store, &bob, 1, true, 1, &err) == status_ok);
    buf_drop(&bob.name);
    buf_drop(&bob.addr);
    type(&app, "bob");
    screen(&app, 100, 30, &shown);
    CHECK(shows(&shown, "Bob Stone <bob@example.org>"));
    // Small windows draw without a fault.
    screen(&app, 10, 8, &shown);
    screen(&app, 40, 8, &shown);
    screen(&app, 80, 8, &shown);
    screen(&app, 1, 1, &shown);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

// app.rs's an_archived_message_is_read_and_answered_but_never_changed: the archive's copy opens in
// the reader as its own; what changes mail says it can't, and a reply marks nothing answered.
static bool same_flags(const struct tmail_app *app, const bool *seen, const bool *flagged, size_t n) {
    for (size_t i = 0; i < n && i < app->items.len; i++) {
        if (app->items.items[i].message.flags.seen != seen[i] || app->items.items[i].message.flags.flagged != flagged[i]) {
            return false;
        }
    }
    return app->items.len == n;
}

static void an_archived_message_is_read_and_answered_but_never_changed(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_archived_read);
    e->ok = true;
    e->archived = 7;
    buf_put(&e->raw, STR("From: Ann Lee <ann@example.com>\r\nTo: demo@example.com\r\nSubject: Boat insurance\r\n"
                         "Message-ID: <boat@example.com>\r\nDate: Thu, 3 Jan 2019 10:00:00 +0000\r\n\r\n"
                         "The renewal is attached.\r\n"));
    tmail_app_on_archived_read(&app, e);
    tmail_app_event_free(e);
    CHECK(app.reader != nullptr && app.reader->has_archived && app.reader->archived == 7);
    CHECK(app.focus == tmail_focus_reader);
    enum : size_t { MAX_ITEMS = 64 };
    bool seen[MAX_ITEMS];
    bool flagged[MAX_ITEMS];
    size_t n = app.items.len < MAX_ITEMS ? app.items.len : MAX_ITEMS;
    for (size_t i = 0; i < n; i++) {
        seen[i] = app.items.items[i].message.flags.seen;
        flagged[i] = app.items.items[i].message.flags.flagged;
    }
    const char *keys = "sdetm";
    for (size_t k = 0; keys[k] != 0; k++) {
        press(&app, (unsigned char)keys[k]);
        CHECK(app.confirm == nullptr && app.picker == nullptr); // it asked nothing
    }
    CHECK(app.has_status && str_find(buf_str(&app.status.text), STR("archive's copy")) < app.status.text.len);
    CHECK(same_flags(&app, seen, flagged, n));
    // A reply is written from it, and marks nothing answered when sent.
    press(&app, 'r');
    CHECK(wait_for_composer(&app));
    if (app.composer != nullptr) {
        CHECK(draft_says(&app, "Ann Lee <ann@example.com>", "Re: Boat insurance"));
        CHECK(!app.composer->replying.has);
    }
    tmail_app_drop(&app);
}

int main(void) {
    size_t before = alloc_live();
    a_reply_is_written_and_sent_in_the_demo();
    a_draft_sent_from_another_account_leaves_that_accounts_mail_alone();
    a_folder_made_again_on_the_server_keeps_its_new_messages_safe();
    a_yes_sends_only_the_message_it_was_asked_about();
    a_reply_made_ready_late_does_not_take_over_a_send_question();
    closing_a_written_message_asks_to_keep_it();
    a_mailto_link_is_written_in_tuimail();
    a_download_that_failed_drops_the_reply_waiting_for_it();
    files_are_attached_by_their_full_path();
    the_composer_is_drawn_in_place_of_the_panes();
    an_archived_message_is_read_and_answered_but_never_changed();
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("app_compose_test");
}
