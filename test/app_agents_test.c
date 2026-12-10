// app.rs's tests of agents' reads carried over (chunk 11a): an app on the demo's first account and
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
};
static struct asked asked;

static void on_sent(void *self, size_t account, const struct tmail_request *r) {
    (void)self;
    (void)account;
    if (r->kind == tmail_request_older) {
        asked.older++;
        asked.older_below = r->below;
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
    tmail_app_on_agent(app, &r, reply);
    bool ok = false;
    buf_clear(out);
    CHECK(tmail_agent_reply_answered(reply, &ok, out)); // answered at once
    tmail_agent_reply_unref(reply);
    tmail_agent_reply_unref(reply);
    tmail_agent_request_drop(&r);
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
    // Another tuimail (or a hand edit) turns them off.
    write_settings(buf_str(&settings), "agents = false\n");
    ask_through(&app, &k);
    CHECK(!k.ok && str_eq(buf_str(&k.answer), STR("The user turned AI agents off")));
    tmail_app_on_tick(&app);
    CHECK(app.agents == nullptr && !app.settings.agents); // and stops listening
    tmail_agent_request_drop(&k.request);
    buf_drop(&k.answer);
    buf_drop(&k.socket);
    tmail_app_drop(&app);
    buf_drop(&settings);
    test_remove_folder(d);
    buf_drop(&dir);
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
    agents_turned_off_elsewhere_are_off_here();
    CHECK(alloc_live() == before);
    return check_end("app_agents");
}
