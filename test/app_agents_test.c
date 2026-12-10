// app.rs's tests of agents' reads (chunk 11a), changes (11b), reading messages (11c) and unsubscribing (11d) carried over: an app on the demo's first account and
// mail, in memory, connecting nowhere, asked as `tuimail mcp` would ask it.
#include "../src/app.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <yyjson.h>

#include "check.h"
#include "folder.h"
#include "platform.h"
#include "sqlite_world.h"

// What the app asked of workers: how many older and sync requests, and for what.
struct asked {
    size_t older;
    uint32_t older_below;
    size_t syncs;
    char sync_folder[64];
    size_t bodies;
};
static struct asked asked;

static void on_sent(void *self, size_t account, const struct tmail_request *r) {
    (void)self;
    (void)account;
    if (r->kind == tmail_request_older) {
        asked.older++;
        asked.older_below = r->below;
    } else if (r->kind == tmail_request_body) {
        asked.bodies++;
    } else if (r->kind == tmail_request_sync) {
        asked.syncs++;
        size_t n = r->folder.len < sizeof asked.sync_folder - 1 ? r->folder.len : sizeof asked.sync_folder - 1;
        if (n > 0) {
            memcpy(asked.sync_folder, r->folder.ptr, n);
        }
        asked.sync_folder[n] = 0;
    }
}

static void app_new_at(struct tmail_app *app, const str *data_dir) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 1, false, data_dir, true);
    tmail_accounts_drop(&accounts);
    asked = (struct asked){0};
    app->sent = (struct tmail_app_sent){.self = &asked, .sent = on_sent};
}

// The demo's mail, its folders read back.
static void with_mail(struct tmail_app *app) {
    tmail_demo_fill(&app->store, &app->accounts.items[0].account);
    struct tmail_app_account *acc = &app->accounts.items[0];
    struct tmail_folders folders = {0};
    struct tmail_err err;
    CHECK(tmail_store_folders(&app->store, buf_str(&acc->id), &folders, app->a, &err) == status_ok);
    tmail_folders_drop(&acc->folders);
    acc->folders = folders;
    tmail_app_reload(app);
}

// What the app answered at once to a request written as `tuimail mcp` writes one: its JSON (or
// why not) in out, and whether it was what was asked for.
static bool agent_now(struct tmail_app *app, const char *request, struct buf *out) {
    struct tmail_agent_request r;
    struct error err;
    CHECK(tmail_agent_request_read(str_from(request), &r, alloc_heap(), &err) == status_ok);
    struct tmail_agent_reply *reply = tmail_agent_reply_new();
    tmail_app_on_agent(app, &r, reply); // takes r and one reference
    bool ok = false;
    buf_clear(out);
    CHECK(tmail_agent_reply_answered(reply, &ok, out)); // answered at once
    tmail_agent_reply_unref(reply);
    return ok;
}

static yyjson_doc *parsed(const struct buf *json) {
    yyjson_doc *doc = yyjson_read(json->ptr, json->len, 0);
    CHECK(doc != nullptr);
    return doc;
}

static bool string_is(yyjson_val *v, const char *want) {
    return yyjson_is_str(v) && strcmp(yyjson_get_str(v), want) == 0;
}

// The ids a search's answer lists, appended (one per line), and its next (empty for none).
static size_t ids_of(const struct buf *answer, struct buf *ids, struct buf *next, bool *more) {
    yyjson_doc *doc = parsed(answer);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *messages = yyjson_obj_get(root, "messages");
    size_t n = yyjson_arr_size(messages);
    for (size_t i = 0; i < n; i++) {
        yyjson_val *id = yyjson_obj_get(yyjson_arr_get(messages, i), "id");
        CHECK(yyjson_is_str(id));
        buf_put(ids, (str){yyjson_get_str(id), yyjson_get_len(id)});
        buf_put_byte(ids, '\n');
    }
    buf_clear(next);
    yyjson_val *nx = yyjson_obj_get(root, "next");
    if (yyjson_is_str(nx)) {
        buf_put(next, (str){yyjson_get_str(nx), yyjson_get_len(nx)});
    } else {
        CHECK(yyjson_is_null(nx));
    }
    *more = yyjson_get_bool(yyjson_obj_get(root, "more"));
    yyjson_doc_free(doc);
    return n;
}

// --- Changes (chunk 11b) -------------------------------------------------------------------------------

// The first message a plain search finds: its id, into out.
static void first_id(struct tmail_app *app, struct buf *out) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\"}}", &answer));
    struct buf next;
    buf_init(&next, alloc_heap());
    struct buf ids;
    buf_init(&ids, alloc_heap());
    bool more = false;
    CHECK(ids_of(&answer, &ids, &next, &more) > 0);
    buf_clear(out);
    buf_put(out, str_slice(buf_str(&ids), 0, str_find(buf_str(&ids), STR("\n"))));
    buf_drop(&ids);
    buf_drop(&next);
    buf_drop(&answer);
}

// A request from client for tool, with "ids":[id] and the rest of the arguments (JSON, or "").
static void with_id(struct buf *out, const char *client, const char *tool, const struct buf *id, const char *rest) {
    buf_clear(out);
    buf_format(out, "{\"client\":\"%s\",\"call\":{\"tool\":\"%s\",\"ids\":[\"%.*s\"]%s}}", client, tool, (int)id->len,
               id->ptr, rest);
    buf_put_byte(out, 0);
}

// Asks, and gives back the asker's reference to the reply: answered at once, or once the user says.
static struct tmail_agent_reply *agent_call(struct tmail_app *app, const char *request) {
    struct tmail_agent_request r;
    struct error err;
    CHECK(tmail_agent_request_read(str_from(request), &r, alloc_heap(), &err) == status_ok);
    struct tmail_agent_reply *reply = tmail_agent_reply_new();
    tmail_app_on_agent(app, &r, reply);
    return reply;
}

static bool listed(const struct tmail_app *app, const char *subject) {
    for (size_t k = 0; k < app->items.len; k++) {
        if (str_eq(buf_str(&app->items.items[k].message.summary.subject), str_from(subject))) {
            return true;
        }
    }
    return false;
}

static bool status_is(const struct tmail_app *app, const char *text) {
    return app->has_status && str_eq(buf_str(&app->status.text), str_from(text));
}

// Each row's symbols, a line each (ui_test's screen).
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

// A question's grace gone by: a key answers it.
static void after_grace(struct tmail_app *app) {
    app->confirm_at = platform_timer_ms() - TMAIL_AGENT_GRACE;
}

static void press(struct tmail_app *app, uint32_t c) {
    tmail_app_on_key(app, tui_key_new(tui_char(c), 0));
}

static void an_agents_change_waits_for_y_and_z_undoes_it(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    bool ok = false;
    CHECK(!tmail_agent_reply_answered(reply, &ok, &answer)); // it waits
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_agent);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 160, 30, &shown);
    CHECK(shows(&shown, "An AI agent asks"));
    CHECK(shows(&shown, "Claude Code"));
    CHECK(shows(&shown, "wants to move 1"));
    CHECK(shows(&shown, "Lunch tomorrow? · Inbox"));
    after_grace(&app);
    press(&app, 'y');
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && ok);
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *root = yyjson_doc_get_root(doc);
    CHECK(string_is(yyjson_obj_get(root, "done"), "1 message moved to Trash"));
    int64_t change_id = yyjson_get_sint(yyjson_obj_get(root, "change"));
    yyjson_doc_free(doc);
    CHECK(!listed(&app, "Lunch tomorrow?"));
    struct tmail_changes changes = {0};
    struct tmail_err err;
    CHECK(tmail_store_changes(&app.store, 1, &changes, app.a, &err) == status_ok && changes.len == 1);
    if (changes.len == 1) {
        CHECK(str_eq(buf_str(&changes.items[0].who), STR("Claude Code")));
        CHECK(changes.items[0].id == change_id);
    }
    tmail_changes_drop(&changes);
    CHECK(status_is(&app, "Claude Code: 1 message moved to Trash · z undoes"));
    press(&app, 'z');
    CHECK(listed(&app, "Lunch tomorrow?"));
    tmail_agent_reply_unref(reply);
    buf_drop(&shown);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static bool first_flagged(const struct tmail_app *app) {
    return app->items.len > 0 && app->items.items[0].message.flags.flagged;
}

static void no_means_no(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "star", &id, ",\"starred\":true");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    after_grace(&app);
    press(&app, 'n');
    struct buf answer;
    buf_init(&answer, alloc_heap());
    bool ok = true;
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && !ok);
    CHECK(str_find(buf_str(&answer), STR("said no")) < answer.len);
    CHECK(!first_flagged(&app));
    CHECK(app.confirm == nullptr);
    tmail_agent_reply_unref(reply);
    // A key pressed as the question comes up answers nothing: it stays, for a key pressed once it
    // can be read.
    first_id(&app, &id);
    with_id(&request, "Claude Code", "star", &id, ",\"starred\":true");
    reply = agent_call(&app, request.ptr);
    press(&app, 'y');
    buf_clear(&answer);
    CHECK(!tmail_agent_reply_answered(reply, &ok, &answer)); // too soon to be an answer
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_agent);
    CHECK(!first_flagged(&app));
    after_grace(&app);
    press(&app, 'j');
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && !ok); // any other key is a no
    CHECK(!first_flagged(&app));
    tmail_agent_reply_unref(reply);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static void an_agent_is_told_when_its_undo_isnt_made(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.confirm_agents = false;
    // On a server: a move is undone once the server says where it went.
    app.demo = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, request.ptr, &answer));
    yyjson_doc *doc = parsed(&answer);
    int64_t change = yyjson_get_sint(yyjson_obj_get(yyjson_doc_get_root(doc), "change"));
    yyjson_doc_free(doc);
    CHECK(change > 0);
    buf_clear(&request);
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"undo_change\",\"change\":%lld}}",
               (long long)change);
    buf_put_byte(&request, 0);
    CHECK(!agent_now(&app, request.ptr, &answer));
    CHECK(str_find(buf_str(&answer), STR("hasn't reached the server")) < answer.len);
    struct tmail_change kept;
    bool found = false;
    struct tmail_err err;
    CHECK(tmail_store_change(&app.store, change, &kept, &found, app.a, &err) == status_ok && found);
    if (found) {
        CHECK(!kept.undone);
        tmail_change_drop(&kept);
    }
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    app.demo = true;
    tmail_app_drop(&app);
}

// --- Notifications (chunk 11) ----------------------------------------------------------------------

// A terminal over the test backend, which keeps the notifications it's told.
struct told {
    struct tui_test_backend backend;
    struct tui_terminal terminal;
};

static void told_init(struct told *t, struct tmail_app *app) {
    tui_test_backend_init(&t->backend, alloc_heap(), 80, 24);
    struct error err;
    CHECK(tui_terminal_init(&t->terminal, alloc_heap(), &t->backend.base,
                            (struct tui_viewport){.kind = tui_viewport_fullscreen}, &err) == status_ok);
    app->terminal = &t->terminal;
}

static void told_drop(struct told *t, struct tmail_app *app) {
    app->terminal = nullptr;
    tui_terminal_drop(&t->terminal);
    tui_test_backend_drop(&t->backend);
}

// Whether the tick told the terminal title and body, last.
static bool told_on_tick(struct tmail_app *app, struct told *t, const char *title, const char *body) {
    size_t was = t->backend.notified;
    tmail_app_on_tick(app);
    return t->backend.notified == was + 1 && str_eq(buf_str(&t->backend.notified_title), str_from(title)) &&
           str_eq(buf_str(&t->backend.notified_body), str_from(body));
}

// New unread mail in an inbox checked before is told about; with more than one account, with its
// account's name (here one).
static void new_mail_in_the_inbox_is_told_about(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct told t;
    told_init(&t, &app);
    str id = buf_str(&app.accounts.items[0].id);
    // Checked before: its cache runs to 500.
    struct tmail_known known = {.uidvalidity = 7, .low = 1, .high = 500};
    struct tmail_err err;
    CHECK(tmail_store_set_known(&app.store, id, STR("INBOX"), known, &err) == status_ok);
    str raw = STR("From: Zoe <zoe@b.c>\r\nSubject: Tickets\r\nMessage-ID: <t@b.c>\r\n\r\nhi\r\n");
    struct tmail_synced synced = {.uidvalidity = known.uidvalidity,
                                  .low = known.low,
                                  .high = known.high + 1,
                                  .unread = 3,
                                  .total = 30,
                                  .new_headers = {.a = alloc_heap()},
                                  .flags = {0}};
    buf_init(&synced.folder, alloc_heap());
    buf_put(&synced.folder, STR("INBOX"));
    struct tmail_header *h = DECL_PUSH(synced.new_headers, alloc_heap());
    tmail_header_init(h, alloc_heap());
    tmail_summarize(raw, &h->summary, alloc_heap());
    h->uid = known.high + 1;
    h->size = (uint32_t)raw.len;
    tmail_app_on_synced(&app, 0, &synced);
    CHECK(told_on_tick(&app, &t, "Zoe", "Tickets"));
    tmail_summary_drop(&h->summary);
    ALLOC_DROP(synced.new_headers.a, synced.new_headers.items, synced.new_headers.cap);
    buf_drop(&synced.folder);
    told_drop(&t, &app);
    tmail_app_drop(&app);
}

// An agent's question is told about as the agent's, never as a sender's mail; a change made
// without asking says what it did.
static void what_agents_do_and_ask_is_told_about(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct told t;
    told_init(&t, &app);
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    CHECK(told_on_tick(&app, &t, "AI agent Claude Code", "asks to move 1 message to Trash: answer in tuimail"));
    tmail_agent_reply_unref(reply);
    // Spaced out: the next waits its gap.
    app.settings.confirm_agents = false;
    with_id(&request, "Claude Code", "set_tag", &id, ",\"tag\":\"Receipts\",\"on\":true");
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, request.ptr, &answer));
    size_t was = t.backend.notified;
    tmail_app_on_tick(&app);
    CHECK(t.backend.notified == was);
    app.notifier.last_sent -= TMAIL_NOTIFY_GAP_MS;
    CHECK(told_on_tick(&app, &t, "Claude Code", "1 message tagged receipts"));
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    told_drop(&t, &app);
    tmail_app_drop(&app);
}

// With notifications off nothing is told, though a native pane's backend (which this test backend
// stands for) takes no notification code: tuimail itself holds it back.
static void notifications_off_tell_nothing(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.notifications = tmail_notifications_off;
    struct told t;
    told_init(&t, &app);
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    size_t was = t.backend.notified;
    tmail_app_on_tick(&app);
    CHECK(t.backend.notified == was);
    tmail_agent_reply_unref(reply);
    buf_drop(&request);
    buf_drop(&id);
    told_drop(&t, &app);
    tmail_app_drop(&app);
}

// The window's title says the inboxes' unread, and is set again only when that changes.
static void the_title_counts_the_inboxes_unread(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct told t;
    told_init(&t, &app);
    tmail_app_on_tick(&app);
    uint32_t unread = tmail_app_unread_inboxes(&app);
    struct buf want;
    buf_init(&want, alloc_heap());
    if (unread > 0) {
        buf_format(&want, "(%u) ", unread);
    }
    buf_put(&want, STR("tuimail"));
    CHECK(t.backend.titled == 1 && str_eq(buf_str(&t.backend.title), buf_str(&want)));
    tmail_app_on_tick(&app);
    CHECK(t.backend.titled == 1);
    struct tmail_folders *fs = &app.accounts.items[0].folders;
    for (size_t k = 0; k < fs->len; k++) {
        fs->items[k].unread = 0;
    }
    tmail_app_on_tick(&app);
    CHECK(t.backend.titled == 2 && str_eq(buf_str(&t.backend.title), STR("tuimail")));
    buf_drop(&want);
    told_drop(&t, &app);
    tmail_app_drop(&app);
}

// --- A new release (chunk 11, release.rs) --------------------------------------------------------

// `tuimail release-ready`, as it reaches the app from the socket: answered at once.
static bool release_ready(struct tmail_app *app) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_agent);
    struct error err;
    CHECK(tmail_agent_request_read(STR("{\"client\":\"tuimail release-ready\",\"call\":{\"tool\":\"release_ready\"}}"),
                                   &e->request, alloc_heap(), &err) == status_ok);
    struct tmail_agent_reply *reply = tmail_agent_reply_new();
    e->reply = reply; // the answerer's reference
    tmail_app_on_event(app, e);
    bool ok = false;
    struct buf out;
    buf_init(&out, alloc_heap());
    CHECK(tmail_agent_reply_answered(reply, &ok, &out));
    buf_drop(&out);
    tmail_agent_reply_unref(reply);
    return ok;
}

static void focus(struct tmail_app *app, bool gained) {
    struct tui_event e = {.kind = gained ? tui_event_focus_gained : tui_event_focus_lost};
    tmail_app_on_terminal_events(app, &e, 1);
}

// What world.c's thread posts: whether a client is attached, and the world's move.
static void attached(struct tmail_app *app, bool yes) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_attached);
    e->ok = yes;
    tmail_app_on_event(app, e);
}

static void moving(struct tmail_app *app, str exe) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_moving);
    buf_put(&e->raw, exe);
    tmail_app_on_event(app, e);
}

static void a_ready_release_waits_until_the_window_is_out_of_sight(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    app.demo = false;
    // Nothing is ready: out of sight changes nothing.
    focus(&app, false);
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart && !app.quit);
    focus(&app, true);
    // The word needs no AI agents setting: it isn't an agent's.
    CHECK(!app.settings.agents);
    CHECK(release_ready(&app));
    tmail_app_restart_if_due(&app);
    CHECK(app.release.ready);
    CHECK(!app.restart && !app.quit); // he's looking at it
    focus(&app, false);
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit);
    tmail_app_drop(&app);
}

// A tuimail whose session no client is attached to is out of sight, whatever focus its terminal last
// reported (TUI-20).
static void a_ready_release_restarts_when_no_client_is_attached(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    app.demo = false;
    focus(&app, true);
    CHECK(release_ready(&app));
    tmail_app_restart_if_due(&app);
    attached(&app, true);
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart && !app.quit); // a client shows it, focused
    attached(&app, false);
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit); // no client is attached
    tmail_app_drop(&app);
}

static void a_ready_release_restarts_at_once_when_already_out_of_sight(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    app.demo = false;
    focus(&app, false);
    CHECK(release_ready(&app));
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit);
    tmail_app_drop(&app);
}

static void a_ready_release_waits_for_questions_and_what_is_on_its_way(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    focus(&app, false);
    // A question waits: an agent's.
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    CHECK(release_ready(&app));
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart); // a question waits
    tmail_app_drop(&app);
    tmail_agent_reply_unref(reply);
    app_new_at(&app, nullptr);
    app.demo = false;
    focus(&app, false);
    CHECK(release_ready(&app));
    app.accounts.items[0].waiting = 1;
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart); // a change hasn't reached the server
    app.accounts.items[0].waiting = 0;
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static void a_ready_release_never_takes_a_message_being_written(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    press(&app, 'c');
    uint64_t until = platform_timer_ms() + 10'000;
    while (app.composer == nullptr && platform_timer_ms() < until) {
        (void)tmail_app_wait_event(&app, 100);
    }
    CHECK(app.composer != nullptr);
    CHECK(release_ready(&app));
    focus(&app, false);
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart && !app.quit); // a message is being written
    CHECK(app.composer != nullptr);
    // Still out of sight once the message is done with: now it goes.
    tmail_app_composer_close(&app);
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit);
    tmail_app_drop(&app);
}

// The world's move is a release too, restarted onto the build it names at the same safe moment.
static void the_worlds_move_restarts_onto_its_build_once_out_of_sight(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    app.demo = false;
    focus(&app, true);
    moving(&app, STR("C:/at/builds/42/ix.exe"));
    CHECK(app.release.ready && str_eq(buf_str(&app.release.moving), STR("C:/at/builds/42/ix.exe")));
    tmail_app_restart_if_due(&app);
    CHECK(!app.restart); // he's looking at it
    attached(&app, false);
    tmail_app_restart_if_due(&app);
    CHECK(app.restart && app.quit);
    tmail_app_drop(&app);
    // The demo isn't moved.
    app_new_at(&app, nullptr);
    moving(&app, STR("C:/at/builds/42/ix.exe"));
    CHECK(!app.release.ready && app.release.moving.len == 0);
    tmail_app_drop(&app);
}

static void the_demo_restarts_for_no_release(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    focus(&app, false);
    CHECK(release_ready(&app));
    tmail_app_restart_if_due(&app);
    CHECK(!app.release.ready && !app.restart && !app.quit);
    tmail_app_drop(&app);
}

// What the terminal said reaches the app through its queue, as the run's reader posts it.
static void the_terminals_events_come_through_the_queue(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_terminal);
    e->terminal.a = alloc_heap();
    struct tui_event *ev = DECL_PUSH(e->terminal, alloc_heap());
    *ev = (struct tui_event){.kind = tui_event_focus_lost};
    tmail_app_post(app.events, e);
    CHECK(tmail_app_wait_event(&app, 1000));
    CHECK(!app.release.shown);
    tmail_app_drop(&app);
}

static void without_asking_a_change_is_made_at_once_and_said(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.confirm_agents = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "set_tag", &id, ",\"tag\":\"Receipts\",\"on\":true");
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, request.ptr, &answer));
    yyjson_doc *doc = parsed(&answer);
    CHECK(string_is(yyjson_obj_get(yyjson_doc_get_root(doc), "done"), "1 message tagged receipts"));
    yyjson_doc_free(doc);
    // Keys sorted, as serde_json writes a json! object.
    CHECK(str_starts_with(buf_str(&answer), STR("{\"change\":")));
    const struct tmail_bufs *tags = &app.items.items[0].message.flags.tags;
    CHECK(tags->len == 1 && str_eq(buf_str(&tags->items[0]), STR("receipts")));
    CHECK(status_is(&app, "Claude Code: 1 message tagged receipts · z undoes"));
    CHECK(app.confirm == nullptr);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

// Refused, saying says.
static void refused(struct tmail_app *app, const char *request, const char *says) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(!agent_now(app, request, &answer));
    if (str_find(buf_str(&answer), str_from(says)) == answer.len) {
        (void)fprintf(stderr, "wanted %s, got %.*s\n", says, (int)answer.len, answer.ptr);
        CHECK(false);
    }
    buf_drop(&answer);
}

static void agents_never_delete_and_keep_to_the_rules(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.confirm_agents = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    struct buf answer;
    buf_init(&answer, alloc_heap());
    with_id(&request, "Claude Code", "move_to_trash", &id, "");
    CHECK(agent_now(&app, request.ptr, &answer));
    // From Trash, a move to Trash is a delete for good: never.
    CHECK(agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"folder\":\"trash\"}}",
                    &answer));
    struct buf in_trash;
    buf_init(&in_trash, alloc_heap());
    struct buf next;
    buf_init(&next, alloc_heap());
    bool more = false;
    CHECK(ids_of(&answer, &in_trash, &next, &more) > 0);
    struct buf trashed;
    buf_init(&trashed, alloc_heap());
    buf_put(&trashed, str_slice(buf_str(&in_trash), 0, str_find(buf_str(&in_trash), STR("\n"))));
    with_id(&request, "Claude Code", "move_to_trash", &trashed, "");
    refused(&app, request.ptr, "only the user deletes mail for good");
    first_id(&app, &id);
    with_id(&request, "Claude Code", "move_messages", &id, ",\"folder\":\"Trash\"");
    refused(&app, request.ptr, "Use move_to_trash");
    buf_clear(&request);
    buf_put(&request, STR("{\"client\":\"Claude Code\",\"call\":{\"tool\":\"move_to_trash\",\"ids\":["));
    for (int k = 0; k < 51; k++) {
        buf_format(&request, "%s\"%.*s\"", k > 0 ? "," : "", (int)id.len, id.ptr);
    }
    buf_put(&request, STR("]}}"));
    buf_put_byte(&request, 0);
    refused(&app, request.ptr, "At most 50");
    refused(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"star\",\"ids\":[\"bm9wZQ\"],\"starred\":true}}",
            "isn't a message tuimail has");
    // The user's own changes are theirs to undo.
    app.focus = tmail_focus_list;
    press(&app, 's');
    struct tmail_changes changes = {0};
    struct tmail_err err;
    CHECK(tmail_store_changes(&app.store, 1, &changes, app.a, &err) == status_ok && changes.len == 1);
    int64_t mine = changes.len == 1 ? changes.items[0].id : 0;
    tmail_changes_drop(&changes);
    buf_clear(&request);
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"undo_change\",\"change\":%lld}}",
               (long long)mine);
    buf_put_byte(&request, 0);
    refused(&app, request.ptr, "the user's");
    // An hour's worth of changes is the most.
    *DECL_PUSH(app.agent_spent, app.a) =
        (struct tmail_agent_spent){.at = platform_timer_ms(), .count = TMAIL_CHANGES_PER_HOUR, .trash = 0};
    with_id(&request, "Claude Code", "star", &id, ",\"starred\":true");
    refused(&app, request.ptr, "in the last hour");
    // The user can allow more.
    app.settings.agent_changes_per_hour = 100'000;
    CHECK(agent_now(&app, request.ptr, &answer));
    buf_drop(&trashed);
    buf_drop(&next);
    buf_drop(&in_trash);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static void an_agents_name_never_hides_its_question(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    // Halfwidth sound marks: no columns to unicode-width, one each as drawn.
    struct buf client;
    buf_init(&client, alloc_heap());
    for (int k = 0; k < 40; k++) {
        buf_put(&client, STR("\xEF\xBE\x9E"));
    }
    buf_put_byte(&client, 0);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, client.ptr, "move_to_trash", &id, "");
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 160, 30, &shown);
    CHECK(shows(&shown, "(an AI agent, as it calls"));
    CHECK(shows(&shown, "itself) wants to move 1 message to Trash:"));
    tmail_agent_reply_unref(reply);
    buf_drop(&shown);
    buf_drop(&request);
    buf_drop(&client);
    buf_drop(&id);
    tmail_app_drop(&app);
}

// --- Reading (chunk 11c) -------------------------------------------------------------------------------

// The answer to reply, waited for (handling the app's events meanwhile) up to 5 s.
static bool answer_of(struct tmail_app *app, struct tmail_agent_reply *reply, bool *ok, struct buf *out) {
    buf_clear(out);
    for (int waited = 0; waited < 200; waited++) {
        if (tmail_agent_reply_answered(reply, ok, out)) {
            return true;
        }
        (void)tmail_app_wait_event(app, 25);
    }
    return tmail_agent_reply_answered(reply, ok, out);
}

static void agents_read_the_cache_and_a_message_with_links_in_full(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"unread_only\":true}}",
                    &answer));
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *messages = yyjson_obj_get(yyjson_doc_get_root(doc), "messages");
    CHECK(yyjson_arr_size(messages) == 2);
    yyjson_val *first = yyjson_arr_get(messages, 0);
    CHECK(string_is(yyjson_obj_get(first, "subject"), "Lunch tomorrow?"));
    // Previews show links in full too: the demo's lunch mail has one in its first lines.
    CHECK(strstr(yyjson_get_str(yyjson_obj_get(first, "preview")), "https://ramen.example.com/menu") != nullptr);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_message\",\"id\":\"%s\"}}",
               yyjson_get_str(yyjson_obj_get(first, "id")));
    buf_put_byte(&request, 0);
    yyjson_doc_free(doc);
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    bool ok = false;
    CHECK(answer_of(&app, reply, &ok, &answer) && ok);
    doc = parsed(&answer);
    yyjson_val *root = yyjson_doc_get_root(doc);
    CHECK(strstr(yyjson_get_str(yyjson_obj_get(root, "text")), "https://ramen.example.com/menu") != nullptr);
    CHECK(string_is(yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root, "attachments"), 0), "name"), "menu.pdf"));
    CHECK(yyjson_get_bool(yyjson_obj_get(root, "unread")));
    CHECK(!yyjson_get_bool(yyjson_obj_get(root, "cut")));
    yyjson_doc_free(doc);
    // Keys sorted, as serde_json writes a json! object.
    CHECK(str_starts_with(buf_str(&answer), STR("{\"account\":")));
    CHECK(!app.items.items[0].message.flags.seen); // not marked read
    tmail_agent_reply_unref(reply);
    buf_drop(&request);
    buf_drop(&answer);
    tmail_app_drop(&app);
}

static void agents_reads_download_a_message_once_and_within_limits(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    str id = buf_str(&app.accounts.items[0].id);
    str raw = STR("From: a@b.c\r\nSubject: Not here yet\r\nMessage-ID: <n@b.c>\r\n\r\nhi\r\n");
    struct tmail_header header;
    tmail_header_init(&header, alloc_heap());
    tmail_summarize(raw, &header.summary, alloc_heap());
    header.uid = 77001;
    header.size = 4000;
    struct tmail_err err;
    CHECK(tmail_store_add_headers(&app.store, id, STR("INBOX"), &header, 1, &err) == status_ok);
    tmail_summary_drop(&header.summary);
    struct buf handle;
    buf_init(&handle, alloc_heap());
    tmail_app_agent_id(&app, 0, STR("INBOX"), 77001, &handle);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_message\",\"id\":\"%.*s\"}}",
               (int)handle.len, handle.ptr);
    buf_put_byte(&request, 0);
    struct tmail_agent_reply *waiting[8];
    for (size_t k = 0; k < 8; k++) {
        waiting[k] = agent_call(&app, request.ptr);
    }
    CHECK(asked.bodies == 1); // one download for every read
    // Over the hour's bytes: refused, not downloaded.
    *DECL_PUSH(app.agent_fetched, app.a) =
        (struct tmail_agent_spent){.at = platform_timer_ms(), .count = TMAIL_AGENT_DOWNLOAD_BYTES_PER_HOUR};
    tmail_keys_at_drop(&app.agent_downloads);
    app.agent_downloads = (struct tmail_keys_at){.a = app.a};
    struct buf answer;
    buf_init(&answer, alloc_heap());
    bool ok = true;
    struct tmail_agent_reply *refused_now = agent_call(&app, request.ptr);
    CHECK(tmail_agent_reply_answered(refused_now, &ok, &answer) && !ok);
    tmail_agent_reply_unref(refused_now);
    CHECK(asked.bodies == 1);
    // Downloaded: every read waiting for it is answered with it.
    tmail_app_agent_downloaded(&app, 0, STR("INBOX"), 77001, tmail_answer_found, raw);
    for (size_t k = 0; k < 8; k++) {
        CHECK(answer_of(&app, waiting[k], &ok, &answer) && ok);
        CHECK(str_find(buf_str(&answer), STR("\"subject\":\"Not here yet\"")) < answer.len);
        tmail_agent_reply_unref(waiting[k]);
    }
    CHECK(app.agent_reads.len == 0);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&handle);
    app.demo = true;
    tmail_app_drop(&app);
}

static void an_agents_read_waits_a_minute_at_most(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    str id = buf_str(&app.accounts.items[0].id);
    struct tmail_header header;
    tmail_header_init(&header, alloc_heap());
    tmail_summarize(STR("From: a@b.c\r\nSubject: Later\r\n\r\n"), &header.summary, alloc_heap());
    header.uid = 77002;
    struct tmail_err err;
    CHECK(tmail_store_add_headers(&app.store, id, STR("INBOX"), &header, 1, &err) == status_ok);
    tmail_summary_drop(&header.summary);
    struct buf handle;
    buf_init(&handle, alloc_heap());
    tmail_app_agent_id(&app, 0, STR("INBOX"), 77002, &handle);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_message\",\"id\":\"%.*s\"}}",
               (int)handle.len, handle.ptr);
    buf_put_byte(&request, 0);
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    CHECK(app.agent_reads.len == 1);
    app.agent_reads.items[0].at = platform_timer_ms() - TMAIL_AGENT_READ_WAIT_MS;
    tmail_app_on_tick(&app);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    bool ok = true;
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && !ok);
    CHECK(str_eq(buf_str(&answer), STR("The message didn't download in time: tuimail may be offline")));
    tmail_agent_reply_unref(reply);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&handle);
    app.demo = true;
    tmail_app_drop(&app);
}

static void the_archive_is_the_sessions(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    const char *no_archive =
        "The archive is the session's, and this tuimail doesn't go through it (the session setting)";
    CHECK(!agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_archive\",\"query\":\"x\"}}",
                     &answer));
    CHECK(str_eq(buf_str(&answer), str_from(no_archive)));
    struct buf archived;
    buf_init(&archived, alloc_heap());
    tmail_agent_archive_id(5, &archived);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_archived\",\"id\":\"%.*s\"}}",
               (int)archived.len, archived.ptr);
    buf_put_byte(&request, 0);
    CHECK(!agent_now(&app, request.ptr, &answer));
    CHECK(str_eq(buf_str(&answer), str_from(no_archive)));
    CHECK(!agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_archived\",\"id\":\"nope\"}}",
                     &answer));
    CHECK(str_eq(buf_str(&answer), STR("That isn't an archived message's id: search_archive gives them")));
    buf_drop(&request);
    buf_drop(&archived);
    buf_drop(&answer);
    tmail_app_drop(&app);
}

// --- Unsubscribing (chunk 11d) -----------------------------------------------------------------------

// A list's message in the first account's inbox, its text kept here or not; its id for agents in id.
static void list_mail(struct tmail_app *app, uint32_t uid, const char *headers, bool cached, struct buf *id) {
    str account = buf_str(&app->accounts.items[0].id);
    struct buf raw;
    buf_init(&raw, alloc_heap());
    buf_format(&raw,
               "From: news@shop.example\r\nSubject: Sale %u\r\nMessage-ID: <%u@shop.example>\r\n%s\r\nBuy now\r\n", uid,
               uid, headers);
    struct tmail_header header;
    tmail_header_init(&header, alloc_heap());
    tmail_summarize(buf_str(&raw), &header.summary, alloc_heap());
    header.uid = uid;
    header.size = (uint32_t)raw.len;
    struct tmail_err err;
    CHECK(tmail_store_add_headers(&app->store, account, STR("INBOX"), &header, 1, &err) == status_ok);
    tmail_summary_drop(&header.summary);
    if (cached) {
        CHECK(tmail_store_save_body(&app->store, account, STR("INBOX"), uid, buf_str(&raw), &err) == status_ok);
    }
    buf_clear(id);
    tmail_app_agent_id(app, 0, STR("INBOX"), uid, id);
    buf_drop(&raw);
}

static const char *const by_mail =
    "List-Unsubscribe: <mailto:leave@lists.example?subject=Stop%20it>, <https://lists.example/u?id=1>\r\n";

// The unsubscribe call for these ids, written as `tuimail mcp` writes it.
static void unsubscribe_call(struct buf *out, const struct buf *ids, size_t n) {
    buf_clear(out);
    buf_put(out, STR("{\"client\":\"Claude Code\",\"call\":{\"tool\":\"unsubscribe\",\"ids\":["));
    for (size_t k = 0; k < n; k++) {
        buf_format(out, "%s\"%.*s\"", k > 0 ? "," : "", (int)ids[k].len, ids[k].ptr);
    }
    buf_put(out, STR("]}}"));
    buf_put_byte(out, 0);
}

static void u_shows_where_a_web_page_goes_first(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.focus = tmail_focus_list;
    app.selected = 0;
    tmail_app_open_selected(&app, true);
    for (int waited = 0; waited < 100 && (app.reader == nullptr || !app.reader->has_parsed); waited++) {
        (void)tmail_app_wait_event(&app, 100);
    }
    CHECK(app.reader != nullptr && app.reader->has_parsed);
    struct tmail_parsed *p = &app.reader->parsed;
    buf_clear(&p->unsubscribe);
    buf_put(&p->unsubscribe, STR("https://lists.example.org/u?id=42"));
    p->has_unsubscribe = true;
    app.focus = tmail_focus_reader;
    press(&app, 'U');
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_open_link && !app.confirm->asked);
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 120, 40, &shown);
    CHECK(shows(&shown, "lists.example.org/u?id=42"));
    CHECK(shows(&shown, "Unsubscribe?"));
    // Anything but y opens nothing.
    app.has_status = false;
    after_grace(&app);
    press(&app, 'n');
    CHECK(app.confirm == nullptr && !app.has_status);
    // y: the demo says what it would open.
    press(&app, 'U');
    after_grace(&app);
    press(&app, 'y');
    CHECK(status_is(&app, "Would open https://lists.example.org/u?id=42"));
    // An address gets mail to write, from the account the message came to.
    buf_clear(&p->unsubscribe);
    buf_put(&p->unsubscribe, STR("mailto:leave@lists.example"));
    press(&app, 'U');
    CHECK(app.confirm == nullptr && app.composer != nullptr && app.composer->kind == tmail_compose_new);
    CHECK(app.composer->account == app.reader->account);
    struct tmail_draft draft;
    tmail_composer_draft(app.composer, &draft);
    CHECK(str_eq(buf_str(&draft.to), STR("leave@lists.example")));
    CHECK(str_eq(buf_str(&draft.subject), STR("unsubscribe")));
    CHECK(str_eq(buf_str(&draft.body), STR("unsubscribe\n")));
    tmail_draft_drop(&draft);
    tmail_app_composer_close(&app);
    p->has_unsubscribe = false;
    press(&app, 'U');
    CHECK(status_is(&app, "This message doesn't say how to unsubscribe"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void an_agents_unsubscribe_waits_for_y_then_mails_the_lists_one_address_only(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf id;
    buf_init(&id, alloc_heap());
    list_mail(&app, 78001, by_mail, true, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    unsubscribe_call(&request, &id, 1);
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(!tmail_agent_reply_answered(reply, &ok, &answer)); // it waits
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 160, 30, &shown);
    CHECK(shows(&shown, "wants to unsubscribe"));
    CHECK(shows(&shown, "you from the mailing lists of 1 message:"));
    CHECK(shows(&shown, "news@shop.example · Sale 78001"));
    CHECK(shows(&shown, "This can't be undone"));
    after_grace(&app);
    press(&app, 'y');
    // The message as it's sent: to the list's address and no one else.
    struct tmail_app_event *e = nullptr;
    CHECK(platform_queue_try_recv(app.events, (void *)&e));
    CHECK(e->kind == tmail_app_unsubscribed && e->mailed && e->ok);
    struct tmail_parsed mail;
    CHECK(tmail_parse(buf_str(&e->raw), &mail, alloc_heap()));
    CHECK(mail.to.len == 1 && str_eq(buf_str(&mail.to.items[0].addr), STR("leave@lists.example")));
    CHECK(mail.cc.len == 0);
    CHECK(str_eq(buf_str(&mail.summary.subject), STR("Stop it")));
    struct buf text;
    buf_init(&text, alloc_heap());
    tmail_plain_text(&mail, &text);
    CHECK(str_eq(tmail_trim(buf_str(&text)), STR("unsubscribe")));
    buf_drop(&text);
    tmail_parsed_drop(&mail);
    tmail_app_on_event(&app, e);
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && ok);
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *result = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "results"), 0);
    CHECK(string_is(yyjson_obj_get(result, "way"), "email"));
    CHECK(string_is(yyjson_obj_get(result, "site"), "lists.example"));
    CHECK(yyjson_get_bool(yyjson_obj_get(result, "done")));
    yyjson_doc_free(doc);
    CHECK(!shows(&answer, "leave@"));
    // Keys sorted, as serde_json writes a map.
    CHECK(str_starts_with(buf_str(&answer), STR("{\"results\":[{\"done\":true,\"id\":")));
    // A copy in Sent; nothing kept as a change to undo.
    const struct tmail_folder *sent = tmail_app_folder_for(&app.accounts.items[0], tmail_folder_sent);
    CHECK(sent != nullptr);
    struct tmail_messages kept = {0};
    struct tmail_err err;
    CHECK(tmail_store_messages(&app.store, buf_str(&app.accounts.items[0].id), buf_str(&sent->name), 100, &kept,
                               alloc_heap(), &err) == status_ok);
    bool copied = false;
    for (size_t k = 0; k < kept.len; k++) {
        copied |= str_eq(buf_str(&kept.items[k].summary.subject), STR("Stop it"));
    }
    CHECK(copied);
    tmail_messages_drop(&kept);
    struct tmail_changes changes = {0};
    CHECK(tmail_store_changes(&app.store, 10, &changes, alloc_heap(), &err) == status_ok);
    for (size_t k = 0; k < changes.len; k++) {
        CHECK(changes.items[k].who.len == 0);
    }
    tmail_changes_drop(&changes);
    CHECK(status_is(&app, "Claude Code: unsubscribed from the lists of 1 of 1 message"));
    tmail_agent_reply_unref(reply);
    buf_drop(&shown);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static void an_agents_unsubscribe_answers_each_message_its_way(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.confirm_agents = false;
    const char *one_click =
        "List-Unsubscribe: <https://lists.example/u?id=1>\r\nList-Unsubscribe-Post: List-Unsubscribe=One-Click\r\n";
    const char *page = "List-Unsubscribe: <https://shop.example/prefs?u=9>\r\n";
    struct buf ids[4];
    for (size_t k = 0; k < 4; k++) {
        buf_init(&ids[k], alloc_heap());
    }
    list_mail(&app, 78011, one_click, true, &ids[0]);
    list_mail(&app, 78012, page, true, &ids[1]);
    list_mail(&app, 78013, "", true, &ids[2]);
    list_mail(&app, 78014, page, false, &ids[3]);
    struct buf request;
    buf_init(&request, alloc_heap());
    unsubscribe_call(&request, ids, 4);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, request.ptr, &answer));
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *results = yyjson_obj_get(yyjson_doc_get_root(doc), "results");
    const char *ways[] = {"one-click", "needs the user", "none", nullptr};
    for (size_t k = 0; k < 4; k++) {
        yyjson_val *r = yyjson_arr_get(results, k);
        yyjson_val *way = yyjson_obj_get(r, "way");
        CHECK(ways[k] == nullptr ? way == nullptr : string_is(way, ways[k]));
        CHECK(yyjson_is_str(yyjson_obj_get(r, "outcome")));
    }
    CHECK(string_is(yyjson_obj_get(yyjson_arr_get(results, 0), "site"), "lists.example"));
    // The demo connects nowhere.
    CHECK(!yyjson_get_bool(yyjson_obj_get(yyjson_arr_get(results, 0), "done")));
    CHECK(string_is(yyjson_obj_get(yyjson_arr_get(results, 1), "site"), "shop.example"));
    CHECK(yyjson_is_null(yyjson_obj_get(yyjson_arr_get(results, 2), "site")));
    yyjson_doc_free(doc);
    CHECK(!shows(&answer, "https://"));
    // The page is the user's, asked as U asks, saying who asked.
    CHECK(app.confirm != nullptr && app.confirm->kind == tmail_confirm_open_link && app.confirm->asked);
    CHECK(str_eq(buf_str(&app.confirm->url), STR("https://shop.example/prefs?u=9")));
    CHECK(str_eq(buf_str(&app.confirm->asked_by), STR("Claude Code")));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    screen(&app, 160, 30, &shown);
    CHECK(shows(&shown, "asked to unsubscribe"));
    // A key in its grace answers nothing: it came up on its own.
    press(&app, 'y');
    CHECK(app.confirm != nullptr);
    // Another, with that question up: only said.
    list_mail(&app, 78015, page, true, &ids[0]);
    unsubscribe_call(&request, ids, 1);
    CHECK(agent_now(&app, request.ptr, &answer));
    CHECK(shows(&answer, "only the user opens"));
    buf_drop(&shown);
    buf_drop(&answer);
    buf_drop(&request);
    for (size_t k = 0; k < 4; k++) {
        buf_drop(&ids[k]);
    }
    tmail_app_drop(&app);
}

static void an_agents_unsubscribe_downloads_its_message_once_then_goes_on(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    app.settings.confirm_agents = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    list_mail(&app, 78021, by_mail, false, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    unsubscribe_call(&request, &id, 1);
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    bool ok = true;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(!tmail_agent_reply_answered(reply, &ok, &answer)); // it waits for the message
    CHECK(asked.bodies == 1);
    struct buf body;
    buf_init(&body, alloc_heap());
    buf_format(&body, "From: news@shop.example\r\nSubject: Sale\r\n%s\r\nBuy now\r\n", by_mail);
    tmail_app_agent_downloaded(&app, 0, STR("INBOX"), 78021, tmail_answer_found, buf_str(&body));
    // No worker here to send it with: said, and nothing else tried.
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && ok);
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *result = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "results"), 0);
    CHECK(string_is(yyjson_obj_get(result, "way"), "email"));
    CHECK(!yyjson_get_bool(yyjson_obj_get(result, "done")));
    CHECK(strstr(yyjson_get_str(yyjson_obj_get(result, "outcome")), "can't send") != nullptr);
    yyjson_doc_free(doc);
    CHECK(app.agent_unsubscribes.len == 0);
    tmail_agent_reply_unref(reply);
    buf_drop(&body);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    app.demo = true;
    tmail_app_drop(&app);
}

static void an_agents_unsubscribe_isnt_waited_on_for_ever(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    app.settings.confirm_agents = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    list_mail(&app, 78041, by_mail, false, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    unsubscribe_call(&request, &id, 1);
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    CHECK(app.agent_unsubscribes.len == 1);
    app.agent_unsubscribes.items[0].at = platform_timer_ms() - TMAIL_AGENT_READ_WAIT_MS;
    tmail_app_on_tick(&app);
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(tmail_agent_reply_answered(reply, &ok, &answer) && ok);
    CHECK(shows(&answer, "The message didn't download in time: tuimail may be offline"));
    CHECK(app.agent_unsubscribes.len == 0);
    tmail_agent_reply_unref(reply);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    app.demo = true;
    tmail_app_drop(&app);
}

static void agents_unsubscribe_within_their_limits(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.settings.confirm_agents = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    list_mail(&app, 78031, by_mail, true, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    unsubscribe_call(&request, &id, 0);
    refused(&app, request.ptr, "No message ids");
    struct buf many[TMAIL_AGENT_MAX_IDS + 1];
    for (size_t k = 0; k <= TMAIL_AGENT_MAX_IDS; k++) {
        many[k] = id;
    }
    unsubscribe_call(&request, many, TMAIL_AGENT_MAX_IDS + 1);
    refused(&app, request.ptr, "At most");
    refused(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"unsubscribe\",\"ids\":[\"bm9wZQ\"]}}",
            "isn't a message tuimail has");
    // An hour's worth is the most.
    for (size_t k = 0; k < TMAIL_AGENT_UNSUBSCRIBES_PER_HOUR; k++) {
        *DECL_PUSH(app.agent_unsubscribed, app.a) = (struct tmail_agent_spent){.at = platform_timer_ms(), .count = 1};
    }
    unsubscribe_call(&request, &id, 1);
    refused(&app, request.ptr, "in the last hour");
    // Older than an hour: counts no more. Not counted as changes.
    app.agent_unsubscribed.len = 0;
    *DECL_PUSH(app.agent_spent, app.a) = (struct tmail_agent_spent){
        .at = platform_timer_ms(), .count = tmail_settings_agent_changes_per_hour(&app.settings)};
    struct tmail_agent_reply *reply = agent_call(&app, request.ptr);
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(answer_of(&app, reply, &ok, &answer) && ok);
    CHECK(app.agent_unsubscribed.len == 1);
    tmail_agent_reply_unref(reply);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    tmail_app_drop(&app);
}

static void agents_page_through_a_search_with_next(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    struct buf all;
    buf_init(&all, alloc_heap());
    struct buf paged;
    buf_init(&paged, alloc_heap());
    struct buf next;
    buf_init(&next, alloc_heap());
    struct buf request;
    buf_init(&request, alloc_heap());
    for (int unread_only = 0; unread_only < 2; unread_only++) {
        const char *unread = unread_only ? "true" : "false";
        buf_clear(&request);
        buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"unread_only\":%s,"
                             "\"limit\":50}}",
                   unread);
        buf_put_byte(&request, 0);
        CHECK(agent_now(&app, request.ptr, &answer));
        buf_clear(&all);
        bool more = false;
        CHECK(ids_of(&answer, &all, &next, &more) > 1);
        buf_clear(&paged);
        buf_clear(&next);
        for (int pages = 0; pages < 100; pages++) {
            buf_clear(&request);
            buf_format(&request,
                       "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"unread_only\":%s,"
                       "\"limit\":1",
                       unread);
            if (next.len > 0) {
                buf_format(&request, ",\"next\":\"%.*s\"", (int)next.len, next.ptr);
            }
            buf_put(&request, STR("}}"));
            buf_put_byte(&request, 0);
            CHECK(agent_now(&app, request.ptr, &answer));
            (void)ids_of(&answer, &paged, &next, &more);
            CHECK((next.len > 0) == more);
            if (next.len == 0) {
                break;
            }
        }
        CHECK(str_eq(buf_str(&paged), buf_str(&all)));
    }
    CHECK(!agent_now(&app,
                     "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"limit\":3,"
                     "\"next\":\"not a place\"}}",
                     &answer));
    CHECK(str_eq(buf_str(&answer), STR("That `next` isn't one search_messages gave: search again without it.")));
    buf_drop(&request);
    buf_drop(&next);
    buf_drop(&paged);
    buf_drop(&all);
    buf_drop(&answer);
    tmail_app_drop(&app);
}

static void an_agents_search_past_the_cache_fetches_older_mail_once(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    const struct tmail_app_account *acc = &app.accounts.items[0];
    str id = buf_str(&acc->id);
    str inbox = tmail_app_inbox(acc);
    struct tmail_known known = {0};
    struct tmail_err err;
    CHECK(tmail_store_known(&app.store, id, inbox, &known, &err) == status_ok);
    known.low = 40;
    known.high = known.high > 100 ? known.high : 100;
    CHECK(tmail_store_set_known(&app.store, id, inbox, known, &err) == status_ok);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"account\":\"%.*s\","
                         "\"limit\":50}}",
               (int)id.len, id.ptr);
    buf_put_byte(&request, 0);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    for (int round = 0; round < 2; round++) {
        CHECK(agent_now(&app, request.ptr, &answer));
        yyjson_doc *doc = parsed(&answer);
        CHECK(yyjson_is_str(yyjson_obj_get(yyjson_doc_get_root(doc), "older")));
        yyjson_doc_free(doc);
        CHECK(asked.older == 1 && asked.older_below == 40); // asked once until the server answers
    }
    // Nothing older on the server: nothing to fetch.
    known.low = 1;
    CHECK(tmail_store_set_known(&app.store, id, inbox, known, &err) == status_ok);
    CHECK(agent_now(&app, request.ptr, &answer));
    yyjson_doc *doc = parsed(&answer);
    CHECK(yyjson_is_null(yyjson_obj_get(yyjson_doc_get_root(doc), "older")));
    yyjson_doc_free(doc);
    buf_drop(&answer);
    buf_drop(&request);
    tmail_app_drop(&app);
}

static void an_agents_search_of_a_folder_never_opened_fetches_it_once(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    const struct tmail_app_account *acc = &app.accounts.items[0];
    str id = buf_str(&acc->id);
    const struct tmail_folder *archive = tmail_app_folder_for(acc, tmail_folder_archive);
    CHECK(archive != nullptr);
    str archive_name = buf_str(&archive->name);
    struct tmail_err err;
    CHECK(tmail_store_set_known(&app.store, id, archive_name, (struct tmail_known){0}, &err) == status_ok);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"account\":\"%.*s\","
                         "\"folder\":\"archive\",\"query\":\"anything\"}}",
               (int)id.len, id.ptr);
    buf_put_byte(&request, 0);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    for (int round = 0; round < 2; round++) {
        CHECK(agent_now(&app, request.ptr, &answer));
        yyjson_doc *doc = parsed(&answer);
        CHECK(yyjson_is_str(yyjson_obj_get(yyjson_doc_get_root(doc), "older")));
        yyjson_doc_free(doc);
        CHECK(asked.syncs == 1); // asked once until the server answers
        CHECK(str_eq(str_from(asked.sync_folder), archive_name));
    }
    buf_drop(&answer);
    buf_drop(&request);
    app.demo = true;
    tmail_app_drop(&app);
}

static void agents_keep_to_the_users_own_folders(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    // Another user's folder the server lists, with a name like one of the user's own.
    struct tmail_app_account *acc = &app.accounts.items[0];
    struct tmail_folder *bob = DECL_PUSH(acc->folders, app.a);
    tmail_folder_init(bob, app.a);
    buf_put(&bob->name, STR("shared/bob/Invoices"));
    buf_put(&bob->shown, STR("shared/bob/Invoices"));
    buf_put(&bob->delimiter, STR("/"));
    bob->has_delimiter = true;
    bob->role = tmail_folder_none;
    bob->selectable = true;
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_account_shown_name(&acc->account, &shown);
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"list_folders\",\"account\":\"%.*s\"}}",
               (int)shown.len, shown.ptr);
    buf_put_byte(&request, 0);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, request.ptr, &answer));
    CHECK(str_find(buf_str(&answer), STR("bob")) == answer.len);
    CHECK(str_find(buf_str(&answer), STR("\"role\":\"inbox\"")) < answer.len);
    // Nor searched, by its name.
    buf_clear(&request);
    buf_format(&request,
               "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"search_messages\",\"account\":\"%.*s\","
               "\"folder\":\"shared/bob/Invoices\"}}",
               (int)shown.len, shown.ptr);
    buf_put_byte(&request, 0);
    CHECK(!agent_now(&app, request.ptr, &answer));
    CHECK(str_ends_with(buf_str(&answer), STR(" has no folder \"shared/bob/Invoices\": see list_folders")));
    // Nor moved to, nor to the user's own writing.
    struct buf id;
    buf_init(&id, alloc_heap());
    static const char *const places[] = {"shared/bob/Invoices", "drafts", "sent"};
    for (size_t k = 0; k < sizeof places / sizeof places[0]; k++) {
        first_id(&app, &id);
        struct buf rest;
        buf_init(&rest, alloc_heap());
        buf_format(&rest, ",\"folder\":\"%s\"", places[k]);
        buf_put_byte(&rest, 0);
        with_id(&request, "Claude Code", "move_messages", &id, rest.ptr);
        CHECK(!agent_now(&app, request.ptr, &answer));
        buf_drop(&rest);
    }
    buf_drop(&id);
    // An account that isn't there.
    CHECK(!agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"list_folders\",\"account\":\" nobody\\n\"}}",
                     &answer));
    CHECK(str_eq(buf_str(&answer), STR("There's no account \"nobody\": see list_accounts")));
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void agents_list_accounts_and_changes(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"list_accounts\"}}", &answer));
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *first = yyjson_arr_get(yyjson_doc_get_root(doc), 0);
    CHECK(string_is(yyjson_obj_get(first, "kind"), "imap"));
    CHECK(string_is(yyjson_obj_get(first, "address"), "me@example.org"));
    CHECK(yyjson_is_bool(yyjson_obj_get(first, "online")));
    yyjson_doc_free(doc);
    // Keys sorted, as serde_json writes a json! object.
    CHECK(str_starts_with(buf_str(&answer), STR("[{\"account\":")));
    CHECK(str_find(buf_str(&answer), STR("\"address\"")) < str_find(buf_str(&answer), STR("\"kind\"")));

    // A change made with a key is the user's.
    tmail_app_on_key(&app, tui_key_new(tui_char('s'), 0)); // star
    CHECK(agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"list_changes\",\"limit\":5}}", &answer));
    doc = parsed(&answer);
    yyjson_val *root = yyjson_doc_get_root(doc);
    CHECK(yyjson_arr_size(root) == 1);
    if (yyjson_arr_size(root) > 0) {
        yyjson_val *c = yyjson_arr_get(root, 0);
        CHECK(string_is(yyjson_obj_get(c, "who"), "the user"));
        CHECK(!yyjson_get_bool(yyjson_obj_get(c, "by_agent")));
        yyjson_val *at = yyjson_obj_get(c, "at");
        // 2026-12-09T18:30:00-08:00: the local time with its offset, no fraction.
        CHECK(yyjson_is_str(at) && yyjson_get_len(at) == 25 && yyjson_get_str(at)[10] == 'T');
    }
    yyjson_doc_free(doc);
    // Not yet this tuimail's.
    CHECK(!agent_now(&app, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_message\",\"id\":\"x\"}}", &answer));
    buf_drop(&answer);
    tmail_app_drop(&app);
}

// An agent asking through the socket, on its own thread, as `tuimail mcp` does.
struct asker {
    struct buf socket;
    struct tmail_agent_request request;
    bool ok;
    enum status st;
    struct buf answer;
    atomic_bool done;
};

static void ask_run(void *arg) {
    struct asker *k = arg;
    struct tmail_err err;
    k->st = tmail_agent_ask(buf_str(&k->socket), &k->request, 10'000, nullptr, &k->ok, &k->answer, &err);
    atomic_store(&k->done, true);
}

static void ask_through(struct tmail_app *app, struct asker *k) {
    buf_clear(&k->answer);
    atomic_store(&k->done, false);
    struct platform_thread *t = nullptr;
    struct error err;
    CHECK(platform_thread_start(ask_run, k, 0, "asker", &t, &err) == status_ok);
    for (int waited = 0; waited < 400 && !atomic_load(&k->done); waited++) {
        (void)tmail_app_wait_event(app, 25);
    }
    platform_thread_join(t);
    CHECK(k->st == status_ok);
}

static void write_settings(str path, const char *text) {
    struct buf p;
    buf_init(&p, alloc_heap());
    buf_put(&p, path);
    buf_put_byte(&p, 0);
    FILE *f = fopen(p.ptr, "wb");
    CHECK(f != nullptr);
    if (f != nullptr) {
        (void)fputs(text, f);
        (void)fclose(f);
    }
    buf_drop(&p);
}

static void agents_turned_off_elsewhere_are_off_here(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "agents-off");
    str d = buf_str(&dir);
    struct buf settings;
    buf_init(&settings, alloc_heap());
    tmail_settings_path(d, &settings);
    write_settings(buf_str(&settings), "agents = true\n");
    struct tmail_app app;
    app_new_at(&app, &d);
    with_mail(&app);
    app.settings.agents = true;
    tmail_app_listen_for_agents(&app);
    CHECK(app.agents != nullptr);
    struct asker k = {0};
    buf_init(&k.socket, alloc_heap());
    tmail_agent_socket(d, true, &k.socket);
    buf_init(&k.answer, alloc_heap());
    struct error err;
    CHECK(tmail_agent_request_read(STR("{\"client\":\"Claude Code\",\"call\":{\"tool\":\"list_accounts\"}}"), &k.request,
                                   alloc_heap(), &err) == status_ok);
    ask_through(&app, &k);
    CHECK(k.ok);
    // A change waiting for y.
    struct buf id;
    buf_init(&id, alloc_heap());
    first_id(&app, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    with_id(&request, "Claude Code", "star", &id, ",\"starred\":true");
    struct tmail_agent_reply *waiting = agent_call(&app, request.ptr);
    CHECK(app.agent_asks.len == 1 && app.confirm != nullptr);
    // Another tuimail (or a hand edit) turns them off.
    write_settings(buf_str(&settings), "agents = false\n");
    ask_through(&app, &k);
    CHECK(!k.ok && str_eq(buf_str(&k.answer), STR("The user turned AI agents off")));
    tmail_app_on_tick(&app);
    CHECK(app.agents == nullptr && !app.settings.agents); // and stops listening
    // What waited is refused too, and its question gone.
    bool ok = true;
    buf_clear(&k.answer);
    CHECK(tmail_agent_reply_answered(waiting, &ok, &k.answer) && !ok);
    CHECK(str_eq(buf_str(&k.answer), STR("The user turned AI agents off")));
    CHECK(app.agent_asks.len == 0 && app.confirm == nullptr);
    tmail_agent_reply_unref(waiting);
    buf_drop(&request);
    buf_drop(&id);
    tmail_agent_request_drop(&k.request);
    buf_drop(&k.answer);
    buf_drop(&k.socket);
    tmail_app_drop(&app);
    buf_drop(&settings);
    test_remove_folder(d);
    buf_drop(&dir);
}

// --- The settings tab (app.rs's change_setting and save_setting) -------------------------------------

// O opens the settings; Enter turns the row's setting over and saves it in settings.toml at once,
// keeping what the file said, and the settings read back are the app's.
static void the_settings_tab_saves_a_change_at_once(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "settings-tab");
    str d = buf_str(&dir);
    struct buf path;
    buf_init(&path, alloc_heap());
    tmail_settings_path(d, &path);
    write_settings(buf_str(&path), "check_minutes = 7\n");
    struct tmail_app app;
    app_new_at(&app, &d);
    CHECK(app.settings.confirm_send);
    tmail_app_on_key(&app, tui_key_new(tui_char('O'), 0));
    CHECK(app.has_help && app.help.tab == tmail_help_settings);
    CHECK(!tmail_app_nothing_open(&app));
    for (size_t i = 0; i < TMAIL_HELP_CONFIRM_SEND; i++) {
        tmail_app_on_key(&app, tui_key_new(tui_char('j'), 0));
    }
    tmail_app_on_key(&app, tui_key_new(tui_key_code(tui_key_enter), 0));
    CHECK(!app.settings.confirm_send && app.settings.check_minutes == 7);
    struct buf text;
    buf_init(&text, alloc_heap());
    bool missing = false;
    struct error err;
    CHECK(tmail_read_small(buf_str(&path), &text, &missing, &err) == status_ok);
    CHECK(str_find(buf_str(&text), STR("confirm_send = false")) < text.len);
    CHECK(str_find(buf_str(&text), STR("check_minutes = 7")) < text.len);
    // The last theme, put on with Enter.
    tmail_app_on_key(&app, tui_key_new(tui_char('G'), 0));
    tmail_app_on_key(&app, tui_key_new(tui_key_code(tui_key_enter), 0));
    str last = tmail_theme_id(TMAIL_THEME_COUNT - 1);
    CHECK(str_eq(buf_str(&app.settings.theme), last));
    buf_clear(&text);
    CHECK(tmail_read_small(buf_str(&path), &text, &missing, &err) == status_ok);
    CHECK(str_find(buf_str(&text), STR("theme = \"")) < text.len);
    CHECK(str_find(buf_str(&text), last) < text.len);
    // q closes it.
    tmail_app_on_key(&app, tui_key_new(tui_char('q'), 0));
    CHECK(!app.has_help && tmail_app_nothing_open(&app));
    buf_drop(&text);
    tmail_app_drop(&app);
    buf_drop(&path);
    test_remove_folder(d);
    buf_drop(&dir);
}

// --- Saving attachments (chunk 11) -------------------------------------------------------------------

static const char *const package =
    "From: a@b.c\r\nSubject: The package\r\nMessage-ID: <p@b.c>\r\n"
    "MIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"b\"\r\n\r\n"
    "--b\r\nContent-Type: text/plain\r\n\r\nHere it is\r\n"
    "--b\r\nContent-Type: application/zip\r\n"
    "Content-Disposition: attachment; filename=\"pkg.zip\"\r\n"
    "Content-Transfer-Encoding: base64\r\n\r\nUEsFBgAAAAAAAAAAAAAAAAAAAAAAAA==\r\n--b--\r\n";

// The package in the first account's inbox as uid, its text kept here or not, and its id.
static void package_at(struct tmail_app *app, uint32_t uid, bool cached, struct buf *id) {
    str account = buf_str(&app->accounts.items[0].id);
    str raw = str_from(package);
    struct tmail_header header;
    tmail_header_init(&header, alloc_heap());
    tmail_summarize(raw, &header.summary, alloc_heap());
    header.uid = uid;
    header.size = (uint32_t)raw.len;
    struct tmail_err err;
    CHECK(tmail_store_add_headers(&app->store, account, STR("INBOX"), &header, 1, &err) == status_ok);
    tmail_summary_drop(&header.summary);
    if (cached) {
        CHECK(tmail_store_save_body(&app->store, account, STR("INBOX"), uid, raw, &err) == status_ok);
    }
    buf_clear(id);
    tmail_app_agent_id(app, 0, STR("INBOX"), uid, id);
}

static void save_call(struct buf *out, const struct buf *id, size_t index) {
    buf_clear(out);
    buf_format(out, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"save_attachment\",\"id\":\"%.*s\",\"index\":%zu}}",
               (int)id->len, id->ptr, index);
    buf_put_byte(out, 0);
}

// A private folder of the test's own under the temp folder, its path in out.
static void save_dir(const char *name, struct buf *out) {
    struct buf tmp;
    buf_init(&tmp, alloc_heap());
    platform_temp_dir(&tmp);
    struct buf leaf;
    buf_init(&leaf, alloc_heap());
    buf_format(&leaf, "%s-%u", name, (unsigned)platform_process_id());
    buf_clear(out);
    platform_path_join(out, buf_str(&tmp), buf_str(&leaf));
    buf_drop(&leaf);
    buf_drop(&tmp);
}

// An agent saves an attachment by the index read_message lists it under: into the downloads folder,
// never over a file there, said on the screen; a wrong index or the demo saves nothing.
static void agents_save_an_attachment_read_message_lists(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    struct buf id;
    buf_init(&id, alloc_heap());
    package_at(&app, 77002, true, &id);
    struct buf request;
    buf_init(&request, alloc_heap());
    struct buf answer;
    buf_init(&answer, alloc_heap());
    save_call(&request, &id, 0);
    CHECK(!agent_now(&app, request.ptr, &answer) && str_find(buf_str(&answer), STR("demo")) < answer.len);

    app.demo = false;
    struct buf dir;
    buf_init(&dir, alloc_heap());
    save_dir("tuimail-agent-save", &dir);
    app.settings.downloads.some = true;
    buf_init(&app.settings.downloads.value, app.a); // unset, it owned nothing
    buf_put(&app.settings.downloads.value, buf_str(&dir));
    buf_clear(&request);
    buf_format(&request, "{\"client\":\"Claude Code\",\"call\":{\"tool\":\"read_message\",\"id\":\"%.*s\"}}",
               (int)id.len, id.ptr);
    buf_put_byte(&request, 0);
    struct tmail_agent_reply *read = agent_call(&app, request.ptr);
    bool ok = false;
    CHECK(answer_of(&app, read, &ok, &answer) && ok);
    tmail_agent_reply_unref(read);
    yyjson_doc *doc = parsed(&answer);
    yyjson_val *first = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "attachments"), 0);
    CHECK(yyjson_get_uint(yyjson_obj_get(first, "index")) == 0 && string_is(yyjson_obj_get(first, "name"), "pkg.zip"));
    yyjson_doc_free(doc);

    const char *const expected[] = {"pkg.zip", "pkg (1).zip"};
    struct buf want;
    buf_init(&want, alloc_heap());
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    struct error err;
    save_call(&request, &id, 0);
    for (size_t k = 0; k < 2; k++) {
        app.has_status = false;
        struct tmail_agent_reply *saved = agent_call(&app, request.ptr);
        CHECK(answer_of(&app, saved, &ok, &answer) && ok);
        tmail_agent_reply_unref(saved);
        CHECK(str_starts_with(buf_str(&answer), STR("{\"name\":\"pkg.zip\",\"saved\":")));
        doc = parsed(&answer);
        yyjson_val *path = yyjson_obj_get(yyjson_doc_get_root(doc), "saved");
        buf_clear(&want);
        platform_path_join(&want, buf_str(&dir), str_from(expected[k]));
        CHECK(yyjson_is_str(path) && str_eq((str){yyjson_get_str(path), yyjson_get_len(path)}, buf_str(&want)));
        yyjson_doc_free(doc);
        buf_clear(&bytes);
        CHECK(platform_file_read(buf_str(&want), &bytes, &err) == status_ok && bytes.len == 22);
        CHECK(app.has_status && str_find(buf_str(&app.status.text), STR("Claude Code saved ")) < app.status.text.len);
        CHECK(app.notifier.pending.len == 1 &&
              str_eq(buf_str(&app.notifier.pending.items[0].from), STR("AI agent Claude Code")) &&
              str_starts_with(buf_str(&app.notifier.pending.items[0].subject), STR("saved ")));
        tmail_notifier_drop(&app.notifier);
        tmail_notifier_init(&app.notifier, app.a);
    }
    save_call(&request, &id, 1);
    struct tmail_agent_reply *wrong = agent_call(&app, request.ptr);
    CHECK(answer_of(&app, wrong, &ok, &answer) && !ok);
    CHECK(str_find(buf_str(&answer), STR("1 attachments")) < answer.len);
    tmail_agent_reply_unref(wrong);
    buf_clear(&want);
    platform_path_join(&want, buf_str(&dir), STR("pkg (2).zip"));
    CHECK(!platform_file_exists(buf_str(&want)));
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    buf_drop(&bytes);
    buf_drop(&want);
    buf_drop(&dir);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&id);
    app.demo = true;
    tmail_app_drop(&app);
}

// A message not here is downloaded first, as reads are; saves are limited by the hour.
static void an_agents_save_downloads_its_message_first_and_keeps_to_the_hour(void) {
    struct tmail_app app;
    app_new_at(&app, nullptr);
    with_mail(&app);
    app.demo = false;
    struct buf id;
    buf_init(&id, alloc_heap());
    package_at(&app, 77003, false, &id);
    struct buf dir;
    buf_init(&dir, alloc_heap());
    save_dir("tuimail-agent-download", &dir);
    app.settings.downloads.some = true;
    buf_init(&app.settings.downloads.value, app.a); // unset, it owned nothing
    buf_put(&app.settings.downloads.value, buf_str(&dir));
    struct buf request;
    buf_init(&request, alloc_heap());
    save_call(&request, &id, 0);
    struct tmail_agent_reply *saved = agent_call(&app, request.ptr);
    CHECK(asked.bodies == 1 && app.agent_reads.len == 1);
    tmail_app_agent_downloaded(&app, 0, STR("INBOX"), 77003, tmail_answer_found, str_from(package));
    CHECK(app.agent_reads.len == 0);
    struct buf answer;
    buf_init(&answer, alloc_heap());
    bool ok = false;
    CHECK(answer_of(&app, saved, &ok, &answer) && ok);
    tmail_agent_reply_unref(saved);
    // The hour's saves spent: refused at once.
    while (app.agent_saves.len < TMAIL_AGENT_SAVES_PER_HOUR) {
        *DECL_PUSH(app.agent_saves, app.a) = (struct tmail_agent_spent){.at = platform_timer_ms(), .count = 1};
    }
    CHECK(!agent_now(&app, request.ptr, &answer));
    CHECK(str_eq(buf_str(&answer), STR("Agents have saved as many attachments as they may this hour")));
    struct error err;
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    buf_drop(&answer);
    buf_drop(&request);
    buf_drop(&dir);
    buf_drop(&id);
    app.demo = true;
    tmail_app_drop(&app);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    sqlite_world_memory();
    size_t before = alloc_live();
    agents_page_through_a_search_with_next();
    an_agents_search_past_the_cache_fetches_older_mail_once();
    an_agents_search_of_a_folder_never_opened_fetches_it_once();
    agents_keep_to_the_users_own_folders();
    agents_list_accounts_and_changes();
    an_agents_change_waits_for_y_and_z_undoes_it();
    no_means_no();
    an_agent_is_told_when_its_undo_isnt_made();
    without_asking_a_change_is_made_at_once_and_said();
    agents_never_delete_and_keep_to_the_rules();
    an_agents_name_never_hides_its_question();
    agents_read_the_cache_and_a_message_with_links_in_full();
    agents_reads_download_a_message_once_and_within_limits();
    an_agents_read_waits_a_minute_at_most();
    the_archive_is_the_sessions();
    u_shows_where_a_web_page_goes_first();
    an_agents_unsubscribe_waits_for_y_then_mails_the_lists_one_address_only();
    an_agents_unsubscribe_answers_each_message_its_way();
    an_agents_unsubscribe_downloads_its_message_once_then_goes_on();
    an_agents_unsubscribe_isnt_waited_on_for_ever();
    agents_unsubscribe_within_their_limits();
    agents_turned_off_elsewhere_are_off_here();
    the_settings_tab_saves_a_change_at_once();
    agents_save_an_attachment_read_message_lists();
    new_mail_in_the_inbox_is_told_about();
    what_agents_do_and_ask_is_told_about();
    notifications_off_tell_nothing();
    the_title_counts_the_inboxes_unread();
    a_ready_release_waits_until_the_window_is_out_of_sight();
    a_ready_release_restarts_when_no_client_is_attached();
    a_ready_release_restarts_at_once_when_already_out_of_sight();
    a_ready_release_waits_for_questions_and_what_is_on_its_way();
    a_ready_release_never_takes_a_message_being_written();
    the_worlds_move_restarts_onto_its_build_once_out_of_sight();
    the_demo_restarts_for_no_release();
    the_terminals_events_come_through_the_queue();
    an_agents_save_downloads_its_message_first_and_keeps_to_the_hour();
    CHECK(alloc_live() == before);
    return check_end("app_agents");
}
