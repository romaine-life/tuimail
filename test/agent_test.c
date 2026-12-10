// agent.rs's tests carried over, and the socket's: a real listener and agents asking it, on the
// platform's Unix socket (AF_UNIX on Windows too), in a folder of the test's own.
#include "../src/tmail.h"

#include <string.h>

#include "platform.h"

#include "check.h"
#include "folder.h"

// Answers as the app would, as told: the value, a refusal, or nothing yet (the reply kept).
enum stand_in_mode : uint8_t {
    answer_ok,
    answer_no,
    keep,
};

struct stand_in {
    struct platform_mutex lock;
    struct platform_cond asked;
    enum stand_in_mode mode;
    size_t asks;
    struct buf client;
    enum tmail_agent_tool tool;
    struct tmail_agent_reply *kept;
};

static void stand_in_ask(void *self, struct tmail_agent_request *request, struct tmail_agent_reply *reply) {
    struct stand_in *s = self;
    platform_mutex_lock(&s->lock);
    s->asks++;
    buf_clear(&s->client);
    buf_put(&s->client, buf_str(&request->client));
    s->tool = request->call.tool;
    switch (s->mode) {
    case answer_ok:
        tmail_agent_answer_ok(reply, STR("[1,2]"));
        tmail_agent_reply_unref(reply);
        break;
    case answer_no:
        tmail_agent_answer_error(reply, STR("no"));
        tmail_agent_reply_unref(reply);
        break;
    case keep:
        s->kept = reply;
        break;
    }
    platform_cond_broadcast(&s->asked);
    platform_mutex_unlock(&s->lock);
    tmail_agent_request_drop(request);
}

static void stand_in_init(struct stand_in *s) {
    memset(s, 0, sizeof *s);
    platform_mutex_init(&s->lock);
    platform_cond_init(&s->asked);
    buf_init(&s->client, alloc_heap());
}

static void stand_in_drop(struct stand_in *s) {
    buf_drop(&s->client);
    platform_cond_finish(&s->asked);
    platform_mutex_finish(&s->lock);
}

static void a_handle_names_one_message_and_nothing_else_reads_as_one(void) {
    struct buf id;
    buf_init(&id, alloc_heap());
    tmail_agent_handle(STR("me@example.org"), STR("Archive/2026"), 7, 42, &id);
    struct buf account;
    struct buf folder;
    buf_init(&account, alloc_heap());
    buf_init(&folder, alloc_heap());
    uint32_t uidvalidity = 0;
    uint32_t uid = 0;
    CHECK(tmail_agent_unhandle(buf_str(&id), &account, &folder, &uidvalidity, &uid));
    CHECK(str_eq(buf_str(&account), STR("me@example.org")) && str_eq(buf_str(&folder), STR("Archive/2026")));
    CHECK(uidvalidity == 7 && uid == 42);
    struct buf long_one;
    buf_init(&long_one, alloc_heap());
    for (size_t i = 0; i < 3000; i++) {
        buf_put(&long_one, STR("A"));
    }
    // The last: an account, a folder and a UIDVALIDITY, but no UID.
    str bad[] = {STR(""), STR("x"), buf_str(&long_one), STR("bWVAZXhhbXBsZS5vcmcKSU5CT1gKNw")};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        buf_clear(&account);
        buf_clear(&folder);
        CHECK(!tmail_agent_unhandle(bad[i], &account, &folder, &uidvalidity, &uid));
    }
    buf_drop(&long_one);
    buf_drop(&folder);
    buf_drop(&account);
    buf_drop(&id);
}

static void a_place_and_an_archive_id_read_back(void) {
    struct buf next;
    buf_init(&next, alloc_heap());
    tmail_agent_place(-5, STR("me@example.org"), STR("INBOX"), 9, &next);
    struct buf account;
    struct buf folder;
    buf_init(&account, alloc_heap());
    buf_init(&folder, alloc_heap());
    int64_t date = 0;
    uint32_t uid = 0;
    CHECK(tmail_agent_unplace(buf_str(&next), &date, &account, &folder, &uid));
    CHECK(date == -5 && uid == 9 && str_eq(buf_str(&folder), STR("INBOX")));
    buf_clear(&account);
    buf_clear(&folder);
    CHECK(!tmail_agent_unplace(STR("eA"), &date, &account, &folder, &uid));
    buf_drop(&folder);
    buf_drop(&account);
    buf_clear(&next);
    tmail_agent_archive_id(12, &next);
    CHECK(str_eq(buf_str(&next), STR("archive:12")));
    int64_t n = 0;
    CHECK(tmail_agent_archived_number(buf_str(&next), &n) && n == 12);
    CHECK(tmail_agent_archived_number(STR("archive:+3"), &n) && n == 3);
    str bad[] = {STR("archive:0"), STR("archive:-1"), STR("archive:x"), STR("archive:"), STR("12")};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!tmail_agent_archived_number(bad[i], &n));
    }
    buf_drop(&next);
}

// Whether a request with this call reads.
static bool reads(const char *call) {
    struct buf json;
    buf_init(&json, alloc_heap());
    buf_format(&json, "{\"client\":\"x\",\"call\":%s}", call);
    struct tmail_agent_request r;
    struct error err;
    bool ok = tmail_agent_request_read(buf_str(&json), &r, alloc_heap(), &err) == status_ok;
    if (ok) {
        tmail_agent_request_drop(&r);
    }
    buf_drop(&json);
    return ok;
}

static void a_call_takes_only_its_own_arguments(void) {
    CHECK(reads("{\"tool\":\"list_accounts\"}"));
    CHECK(!reads("{\"tool\":\"list_accounts\",\"delete\":true}"));
    CHECK(reads("{\"tool\":\"release_ready\"}"));
    CHECK(!reads("{\"tool\":\"release_ready\",\"now\":true}"));
    CHECK(!reads("{\"tool\":\"move_to_trash\",\"ids\":[],\"forever\":true}"));
    CHECK(reads("{\"tool\":\"unsubscribe\",\"ids\":[\"a\"]}"));
    CHECK(!reads("{\"tool\":\"unsubscribe\",\"ids\":[\"a\"],\"url\":\"https://x.example\"}"));
    struct tmail_agent_call call;
    struct error err;
    CHECK(tmail_agent_args_read(tmail_agent_list_accounts, STR("{\"x\":1}"), &call, alloc_heap(), &err) ==
          status_failed);
    CHECK(str_eq(error_text(&err), STR("unknown field `x`, there are no fields")));
}

// A request read and written again is what was read.
static void round_trip(const char *json) {
    struct tmail_agent_request r;
    struct error err;
    CHECK(tmail_agent_request_read(str_from(json), &r, alloc_heap(), &err) == status_ok);
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_agent_request_write(&r, &out);
    CHECK(str_eq(buf_str(&out), str_from(json)));
    buf_drop(&out);
    tmail_agent_request_drop(&r);
}

static void calls_read_as_json_and_nothing_unknown_does(void) {
    struct tmail_agent_request r;
    struct error err;
    CHECK(tmail_agent_request_read(STR("{\"client\":\"Claude Code\",\"call\":{\"tool\":\"move_to_trash\",\"ids\":[\"a\"]}}"),
                                   &r, alloc_heap(), &err) == status_ok);
    CHECK(r.call.tool == tmail_agent_move_to_trash && tmail_agent_ids_of(&r.call)->ids.len == 1);
    CHECK(str_eq(buf_str(&tmail_agent_ids_of(&r.call)->ids.items[0]), STR("a")));
    CHECK(tmail_agent_changes(r.call.tool));
    CHECK(!tmail_agent_changes(tmail_agent_search_messages));
    tmail_agent_request_drop(&r);
    CHECK(!reads("{\"tool\":\"delete\",\"ids\":[\"a\"]}"));
    CHECK(!reads("{\"tool\":\"move_to_trash\",\"ids\":[\"a\"],\"forever\":true}"));
    CHECK(tmail_agent_request_read(STR("{\"client\":\"x\",\"call\":{\"tool\":\"list_accounts\"},\"admin\":true}"), &r,
                                   alloc_heap(), &err) == status_failed);
    round_trip("{\"client\":\"Claude Code\",\"call\":{\"tool\":\"move_to_trash\",\"ids\":[\"a\"]}}");
    round_trip("{\"client\":\"x\",\"call\":{\"tool\":\"list_accounts\"}}");
    round_trip("{\"client\":\"x\",\"call\":{\"tool\":\"search_messages\",\"query\":\"from:a\",\"unread_only\":false,"
               "\"starred_only\":true,\"limit\":5}}");
}

static void a_nameless_agent_is_still_named(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_agent_shown_client(STR(""), &out);
    CHECK(str_eq(buf_str(&out), STR("An AI agent")));
    buf_clear(&out);
    // An escape byte, which the name loses.
    char named[] = "Claude?[31m Code";
    named[6] = 27;
    tmail_agent_shown_client((str){named, sizeof named - 1}, &out);
    CHECK(str_eq(buf_str(&out), STR("Claude[31m Code")));
    buf_drop(&out);
}

static void request_of(struct tmail_agent_request *r, const char *client) {
    buf_init(&r->client, alloc_heap());
    buf_put(&r->client, str_from(client));
    tmail_agent_call_init(&r->call, tmail_agent_list_folders);
    struct tmail_agent_folder_args *args = tmail_agent_folder_of(&r->call);
    buf_init(&args->account, alloc_heap());
    buf_put(&args->account, STR("me@example.org"));
}

static void asking_where_nothing_listens_says_so(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "ag");
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    struct tmail_agent_request r;
    request_of(&r, "Claude Code");
    bool ok = true;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    struct tmail_err err;
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 1'000, nullptr, &ok, &answer, &err) == status_failed);
    CHECK(tmail_class_eq(err.class, tmail_class_word(tmail_class_agent, STR("not-listening"))));
    CHECK(str_eq(tmail_err_text(&err), STR(TMAIL_AGENT_NOT_LISTENING)));
    // Too long to send: said before anything is tried.
    buf_clear(&r.client);
    for (size_t i = 0; i < TMAIL_AGENT_MAX_REQUEST; i++) {
        buf_put(&r.client, STR("x"));
    }
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 1'000, nullptr, &ok, &answer, &err) == status_failed);
    CHECK(tmail_class_eq(err.class, tmail_class_word(tmail_class_agent, STR("too-long"))));
    CHECK(str_eq(tmail_err_text(&err), STR("the request is too long")));
    tmail_agent_request_drop(&r);
    buf_drop(&answer);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void an_agent_is_answered_only_while_tuimail_listens(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "ag");
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    struct stand_in s;
    stand_in_init(&s);
    struct tmail_agent_listener *l = nullptr;
    bool held = true;
    struct tmail_err err;
    CHECK(tmail_agent_listen(buf_str(&socket), (struct tmail_agent_sink){.self = &s, .ask = stand_in_ask}, &l, &held,
                             &err) == status_ok);
    CHECK(!held);
    // Another tuimail finds it taken.
    struct tmail_agent_listener *second = nullptr;
    CHECK(tmail_agent_listen(buf_str(&socket), (struct tmail_agent_sink){.self = &s, .ask = stand_in_ask}, &second,
                             &held, &err) == status_failed);
    CHECK(held && second == nullptr);
    CHECK(str_eq(tmail_err_text(&err), STR("another tuimail is answering agents")));

    struct tmail_agent_request r;
    request_of(&r, "Claude Code");
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 10'000, nullptr, &ok, &answer, &err) == status_ok);
    CHECK(ok && str_eq(buf_str(&answer), STR("[1,2]")));
    platform_mutex_lock(&s.lock);
    CHECK(s.asks == 1 && s.tool == tmail_agent_list_folders && str_eq(buf_str(&s.client), STR("Claude Code")));
    s.mode = answer_no;
    platform_mutex_unlock(&s.lock);
    buf_clear(&answer);
    // A refusal is an answer.
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 10'000, nullptr, &ok, &answer, &err) == status_ok);
    CHECK(!ok && str_eq(buf_str(&answer), STR("no")));

    // An agent that stops waiting: its question is gone, and an answer then goes nowhere.
    platform_mutex_lock(&s.lock);
    s.mode = keep;
    platform_mutex_unlock(&s.lock);
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 300, nullptr, &ok, &answer, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("tuimail didn't answer in time")));
    platform_mutex_lock(&s.lock);
    uint64_t until = platform_timer_ms() + 10'000;
    while ((s.kept == nullptr || !tmail_agent_reply_gone(s.kept)) && platform_timer_ms() < until) {
        (void)platform_cond_wait_ms(&s.asked, &s.lock, 20);
    }
    struct tmail_agent_reply *kept = s.kept;
    s.kept = nullptr;
    platform_mutex_unlock(&s.lock);
    CHECK(kept != nullptr && tmail_agent_reply_gone(kept));
    if (kept != nullptr) {
        tmail_agent_answer_ok(kept, STR("[]"));
        tmail_agent_reply_unref(kept);
    }

    // What isn't a request is told so.
    struct platform_stream raw;
    struct error e;
    CHECK(platform_unix_connect(buf_str(&socket), &raw, &e) == status_ok);
    size_t sent = 0;
    enum platform_stream_failure why;
    CHECK(platform_stream_write_within(raw, STR("nonsense\n"), 5'000, &sent, &why, &e) == status_ok);
    struct buf said;
    buf_init(&said, alloc_heap());
    char chunk[256];
    uint64_t end = platform_timer_ms() + 10'000;
    for (;;) {
        size_t got = 0;
        uint64_t now = platform_timer_ms();
        if (now >= end || platform_stream_read_within(raw, chunk, sizeof chunk, end - now, &got, &why, &e) != status_ok ||
            got == 0) {
            break;
        }
        buf_put(&said, (str){chunk, got});
    }
    CHECK(str_eq(buf_str(&said), STR("{\"error\":\"that isn't a request tuimail understands\"}\n")));
    buf_drop(&said);
    platform_stream_close(&raw);

    // Stopped: the socket goes, and agents are told tuimail isn't listening.
    tmail_agent_listener_stop(l);
    CHECK(!platform_file_exists(buf_str(&socket)));
    CHECK(tmail_agent_ask(buf_str(&socket), &r, 1'000, nullptr, &ok, &answer, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR(TMAIL_AGENT_NOT_LISTENING)));
    tmail_agent_request_drop(&r);
    buf_drop(&answer);
    stand_in_drop(&s);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

// A listener a release handed across (ORD-728): adopted at its socket, it answers agents as one
// listened on here would, and is the socket it was given.
static void a_listener_handed_across_answers_agents(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "ad");
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    struct platform_unix_listener raw;
    struct error e;
    CHECK(platform_unix_listen(buf_str(&socket), &raw, &e) == status_ok);
    intptr_t given = atomic_load(&raw.socket);
    struct stand_in s;
    stand_in_init(&s);
    struct tmail_agent_listener *l = nullptr;
    struct tmail_err err;
    CHECK(tmail_agent_adopt(buf_str(&socket), (struct tmail_agent_sink){.self = &s, .ask = stand_in_ask}, given, &l,
                            &err) == status_ok);
    struct tmail_agent_request r;
    request_of(&r, "Claude Code");
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    if (l != nullptr) {
        CHECK(tmail_agent_listener_socket(l) == given);
        CHECK(tmail_agent_ask(buf_str(&socket), &r, 10'000, nullptr, &ok, &answer, &err) == status_ok);
        CHECK(ok && str_eq(buf_str(&answer), STR("[1,2]")));
        tmail_agent_listener_stop(l);
    }
    tmail_agent_request_drop(&r);
    buf_drop(&answer);
    stand_in_drop(&s);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void a_socket_path_too_long_is_said_so(void) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_temp_dir(&path);
    while (path.len < 120) {
        buf_put(&path, STR("x"));
    }
    struct tmail_agent_listener *l = nullptr;
    bool held = false;
    struct tmail_err err;
    CHECK(tmail_agent_listen(buf_str(&path), (struct tmail_agent_sink){0}, &l, &held, &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("the data folder's path is too long for agents to reach tuimail through it")));
    buf_drop(&path);
}

static void release_ready_tells_the_open_tuimail(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "rr");
    CHECK(str_starts_with(tmail_release_tell(buf_str(&dir)), STR("tuimail isn't open")));
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    struct stand_in s;
    stand_in_init(&s);
    struct tmail_agent_listener *l = nullptr;
    bool held = false;
    struct tmail_err err;
    CHECK(tmail_agent_listen(buf_str(&socket), (struct tmail_agent_sink){.self = &s, .ask = stand_in_ask}, &l, &held,
                             &err) == status_ok);
    CHECK(str_starts_with(tmail_release_tell(buf_str(&dir)), STR("tuimail will restart")));
    platform_mutex_lock(&s.lock);
    CHECK(s.tool == tmail_agent_release_ready && str_eq(buf_str(&s.client), STR("tuimail release-ready")));
    s.mode = answer_no;
    platform_mutex_unlock(&s.lock);
    CHECK(str_starts_with(tmail_release_tell(buf_str(&dir)), STR("the open tuimail doesn't know release-ready")));
    tmail_agent_listener_stop(l);
    stand_in_drop(&s);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void only_out_of_sight_with_nothing_open_is_safe(void) {
    struct tmail_moment away = {0};
    CHECK(tmail_release_safe(away));
    struct tmail_moment busy[] = {{.shown = true}, {.writing = true}, {.asked = true}, {.unfinished = true}};
    for (size_t i = 0; i < sizeof busy / sizeof busy[0]; i++) {
        CHECK(!tmail_release_safe(busy[i]));
    }
    struct tmail_release r;
    tmail_release_init(&r);
    CHECK(!r.ready && r.moving.len == 0 && r.shown && r.attached);
    tmail_release_drop(&r);
}

int main(void) {
    size_t before = alloc_live();
    a_handle_names_one_message_and_nothing_else_reads_as_one();
    a_place_and_an_archive_id_read_back();
    a_call_takes_only_its_own_arguments();
    calls_read_as_json_and_nothing_unknown_does();
    a_nameless_agent_is_still_named();
    asking_where_nothing_listens_says_so();
    an_agent_is_answered_only_while_tuimail_listens();
    a_listener_handed_across_answers_agents();
    a_socket_path_too_long_is_said_so();
    release_ready_tells_the_open_tuimail();
    only_out_of_sight_with_nothing_open_is_safe();
    CHECK(alloc_live() == before);
    return check_end("agent_test");
}
