// mcp.rs's tests carried over, and the protocol as the Rust's rmcp spoke it (captured from
// `tuimail mcp --demo`): an agent's lines in, the answers out, through a stand-in for stdio.
#include "../src/tmail.h"

#include <string.h>

#include "platform.h"
#include <yyjson.h>

#include "check.h"
#include "folder.h"
#include "log.h"

#define MAX_OUT 32u

// The agent's side: its lines, given one read at a time (with sequential, each only once the one
// before it has been answered), then the end once expect answers have come (or 20 s have passed).
struct agent_io {
    const char *const *lines;
    size_t count;
    size_t next;
    bool sequential;
    size_t expect;
    struct platform_mutex lock;
    struct platform_cond wrote;
    struct buf out[MAX_OUT];
    size_t outs;
};

STATUS static enum status agent_read(void *self, void *buffer, size_t cap, size_t *got, struct error *err) {
    (void)err;
    struct agent_io *a = self;
    platform_mutex_lock(&a->lock);
    uint64_t until = platform_timer_ms() + 20'000;
    *got = 0;
    if (a->next < a->count) {
        while (a->sequential && a->outs < a->next && platform_timer_ms() < until) {
            (void)platform_cond_wait_ms(&a->wrote, &a->lock, 50);
        }
        str line = str_from(a->lines[a->next++]);
        CHECK(line.len + 1 <= cap);
        memcpy(buffer, line.ptr, line.len);
        ((char *)buffer)[line.len] = '\n';
        *got = line.len + 1;
    } else {
        while (a->outs < a->expect && platform_timer_ms() < until) {
            (void)platform_cond_wait_ms(&a->wrote, &a->lock, 50);
        }
    }
    platform_mutex_unlock(&a->lock);
    return status_ok;
}

static void agent_write(void *self, str line) {
    struct agent_io *a = self;
    platform_mutex_lock(&a->lock);
    CHECK(line.len > 0 && line.ptr[line.len - 1] == '\n');
    if (a->outs < MAX_OUT) {
        buf_init(&a->out[a->outs], alloc_heap());
        buf_put(&a->out[a->outs], str_slice(line, 0, line.len - 1));
        a->outs++;
    }
    platform_cond_broadcast(&a->wrote);
    platform_mutex_unlock(&a->lock);
}

static void agent_init(struct agent_io *a, const char *const *lines, size_t count, size_t expect) {
    memset(a, 0, sizeof *a);
    a->lines = lines;
    a->count = count;
    a->expect = expect;
    platform_mutex_init(&a->lock);
    platform_cond_init(&a->wrote);
}

static void agent_drop(struct agent_io *a) {
    for (size_t i = 0; i < a->outs; i++) {
        buf_drop(&a->out[i]);
    }
    platform_cond_finish(&a->wrote);
    platform_mutex_finish(&a->lock);
}

static struct tmail_mcp_io io_of(struct agent_io *a) {
    return (struct tmail_mcp_io){.self = a, .read = agent_read, .write = agent_write};
}

// The answer to request id (its JSON), or an empty str.
static str answer_to(struct agent_io *a, const char *id) {
    struct buf key;
    buf_init(&key, alloc_heap());
    buf_format(&key, "\"id\":%s,", id);
    str found = {0};
    for (size_t i = 0; i < a->outs; i++) {
        if (str_find(buf_str(&a->out[i]), buf_str(&key)) < a->out[i].len) {
            found = buf_str(&a->out[i]);
        }
    }
    buf_drop(&key);
    return found;
}

static bool answered(struct agent_io *a, const char *id, const char *json) {
    return str_eq(answer_to(a, id), str_from(json));
}

static void the_protocol_is_answered_as_rmcp_answered_it(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "mcp");
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    static const char *const lines[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\","
        "\"capabilities\":{},\"clientInfo\":{\"name\":\"claude-code\",\"title\":\"Claude Code\",\"version\":\"2\"}}}",
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
        "not JSON at all",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\",\"params\":{}}",
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"delete_everything\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"resources/list\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"list_folders\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"list_folders\","
        "\"arguments\":{\"account\":\"a\",\"x\":1}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{\"name\":\"release_ready\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":\"nine\",\"method\":\"tools/call\",\"params\":{\"name\":\"list_accounts\","
        "\"arguments\":{\"ignored\":true}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"1999-01-01\","
        "\"clientInfo\":{\"name\":\"x\"}}}",
    };
    struct agent_io a;
    agent_init(&a, lines, sizeof lines / sizeof lines[0], 10);
    struct tmail_err err;
    CHECK(tmail_mcp_serve(buf_str(&socket), io_of(&a), &err) == status_ok);
    CHECK(a.outs == 10);

    struct buf want;
    buf_init(&want, alloc_heap());
    buf_put(&want, STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":"
                       "{\"tools\":{}},\"serverInfo\":{\"name\":\"tuimail\",\"version\":\""));
    buf_put(&want, tmail_version());
    buf_put(&want, STR("\"},\"instructions\":\"tuimail is the user's own email, open on their computer."));
    CHECK(str_starts_with(answer_to(&a, "1"), buf_str(&want)));
    CHECK(str_find(answer_to(&a, "10"), STR("\"protocolVersion\":\"2025-11-25\"")) < answer_to(&a, "10").len);
    CHECK(answered(&a, "2", "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}"));
    buf_clear(&want);
    buf_put(&want, STR("{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":"));
    buf_put(&want, tmail_mcp_tools());
    buf_put(&want, STR("}"));
    CHECK(str_eq(answer_to(&a, "3"), buf_str(&want)));
    CHECK(answered(&a, "4", "{\"jsonrpc\":\"2.0\",\"id\":4,\"error\":{\"code\":-32602,\"message\":\"tool not found\"}}"));
    CHECK(answered(&a, "5", "{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{\"code\":-32601,\"message\":\"resources/list\"}}"));
    CHECK(answered(&a, "6",
                   "{\"jsonrpc\":\"2.0\",\"id\":6,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"failed to "
                   "deserialize parameters: missing field `account`\"}],\"isError\":true}}"));
    CHECK(answered(&a, "7",
                   "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"failed to "
                   "deserialize parameters: unknown field `x`, expected `account`\"}],\"isError\":true}}"));
    CHECK(answered(&a, "8", "{\"jsonrpc\":\"2.0\",\"id\":8,\"error\":{\"code\":-32602,\"message\":\"tool not found\"}}"));
    buf_clear(&want);
    buf_put(&want, STR("{\"jsonrpc\":\"2.0\",\"id\":\"nine\",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\""));
    buf_put(&want, STR(TMAIL_AGENT_NOT_LISTENING));
    buf_put(&want, STR("\"}],\"isError\":true}}"));
    CHECK(str_eq(answer_to(&a, "\"nine\""), buf_str(&want)));
    buf_drop(&want);
    agent_drop(&a);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

// A stand-in tuimail that answers each connection with the next of its answers.
struct answers {
    struct platform_unix_listener listener;
    const char *const *lines;
    size_t count;
};

static void answers_run(void *arg) {
    struct answers *s = arg;
    for (size_t i = 0; i < s->count; i++) {
        struct platform_stream stream;
        struct error err;
        if (platform_unix_accept(&s->listener, &stream, &err) != status_ok) {
            return;
        }
        char chunk[4096];
        size_t got = 0;
        enum platform_stream_failure why;
        bool line = false;
        while (!line && platform_stream_read_within(stream, chunk, sizeof chunk, 10'000, &got, &why, &err) == status_ok &&
               got > 0) {
            line = memchr(chunk, '\n', got) != nullptr;
        }
        size_t sent = 0;
        (void)platform_stream_write_within(stream, str_from(s->lines[i]), 10'000, &sent, &why, &err);
        platform_stream_shutdown(stream);
        platform_stream_close(&stream);
    }
}

static const char *const three_calls[] = {
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"list_folders\","
    "\"arguments\":{\"account\":\"private.person@example.org\"}}}",
    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"list_folders\","
    "\"arguments\":{\"account\":\"private.person@example.org\"}}}",
    "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"list_folders\","
    "\"arguments\":{\"account\":\"private.person@example.org\"}}}",
};

static void a_call_nothing_answers_is_logged_once_with_nothing_of_it(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "mcp");
    struct error e;
    CHECK(tmail_log_join(buf_str(&dir), &e) == status_ok);
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    struct agent_io a;
    agent_init(&a, three_calls, 3, 3);
    struct tmail_err err;
    // Never initialized: the end then is a failure, as rmcp's, but the calls are answered first.
    CHECK(tmail_mcp_serve(buf_str(&socket), io_of(&a), &err) == status_failed);
    CHECK(a.outs == 3);
    for (size_t i = 0; i < a.outs; i++) {
        CHECK(str_ends_with(buf_str(&a.out[i]), STR("\"isError\":true}}")));
    }
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4] = {0};
    CHECK(events_of(buf_str(&log), events, 4) == 1);
    CHECK(str_eq(events[0], STR("error failed op=\"asking tuimail\" class=agent kind=not-listening")));
    CHECK(!test_has(buf_str(&log), "private.person"));
    buf_drop(&log);
    agent_drop(&a);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void an_answer_that_doesnt_read_is_logged_until_one_does(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "mcp");
    struct error e;
    CHECK(tmail_log_join(buf_str(&dir), &e) == status_ok);
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(buf_str(&dir), false, &socket);
    static const char *const replies[] = {"what?\n", "{\"error\":\"no\"}\n", "{\"ok\":[]}\n"};
    struct answers s = {.lines = replies, .count = 3};
    CHECK(platform_unix_listen(buf_str(&socket), &s.listener, &e) == status_ok);
    struct platform_thread *t = nullptr;
    CHECK(platform_thread_start(answers_run, &s, 0, "answers", &t, &e) == status_ok);
    struct agent_io a;
    agent_init(&a, three_calls, 3, 3);
    a.sequential = true;
    struct tmail_err err;
    (void)tmail_mcp_serve(buf_str(&socket), io_of(&a), &err);
    CHECK(a.outs == 3);
    if (a.outs == 3) {
        CHECK(str_ends_with(buf_str(&a.out[0]), STR("\"isError\":true}}")));
        CHECK(test_has(buf_str(&a.out[0]), "tuimail's answer didn't read"));
        CHECK(str_ends_with(buf_str(&a.out[1]), STR("\"text\":\"no\"}],\"isError\":true}}")));
        CHECK(str_ends_with(buf_str(&a.out[2]), STR("\"text\":\"[]\"}],\"isError\":false}}")));
    }
    platform_thread_join(t);
    platform_unix_listener_close(&s.listener);
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4] = {0};
    CHECK(events_of(buf_str(&log), events, 4) == 2);
    CHECK(str_eq(events[0], STR("error failed op=\"asking tuimail\" class=protocol")));
    CHECK(str_eq(events[1], STR("info recovered")));
    buf_drop(&log);
    agent_drop(&a);
    buf_drop(&socket);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void an_answer_is_shown_as_serde_json_pretty_prints_it(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    CHECK(tmail_json_rewrite(STR("{\"b\":[1,{\"c\":null}],\"a\":\"x\",\"e\":[],\"f\":{}}"), decl_json_pretty, &out));
    CHECK(str_eq(buf_str(&out), STR("{\n  \"b\": [\n    1,\n    {\n      \"c\": null\n    }\n  ],\n  \"a\": \"x\",\n"
                                    "  \"e\": [],\n  \"f\": {}\n}")));
    buf_clear(&out);
    CHECK(!tmail_json_rewrite(STR("what?"), decl_json_pretty, &out));
    buf_drop(&out);
}

static void an_agent_gone_before_it_starts_is_logged(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "mcp");
    struct error e;
    CHECK(tmail_log_join(buf_str(&dir), &e) == status_ok);
    struct agent_io a;
    agent_init(&a, nullptr, 0, 0);
    struct tmail_err err;
    CHECK(tmail_mcp_serve(STR("nowhere"), io_of(&a), &err) == status_failed);
    tmail_log_failed(STR("serving an agent"), TMAIL_NO_ACCOUNT, err.class);
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4] = {0};
    CHECK(events_of(buf_str(&log), events, 4) == 1);
    CHECK(str_eq(events[0], STR("error failed op=\"serving an agent\" class=connection-lost")));
    buf_drop(&log);
    agent_drop(&a);
    test_remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void the_instructions_fit_what_agents_read(void) {
    CHECK(tmail_mcp_instructions().len <= 2048);
    CHECK(str_starts_with(tmail_mcp_instructions(), STR("tuimail is the user's own email")));
}

static bool hint(yyjson_val *tool, const char *name) {
    return yyjson_get_bool(yyjson_obj_get(yyjson_obj_get(tool, "annotations"), name));
}

static void every_tool_is_listed_with_hints_and_none_deletes_or_sends(void) {
    str tools = tmail_mcp_tools();
    yyjson_doc *doc = yyjson_read(tools.ptr, tools.len, 0);
    CHECK(doc != nullptr);
    if (doc == nullptr) {
        return;
    }
    yyjson_val *list = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    CHECK(yyjson_arr_size(list) == 16);
    bool seen[TMAIL_AGENT_TOOL_COUNT] = {0};
    size_t i = 0;
    size_t most = 0;
    yyjson_val *tool = nullptr;
    yyjson_arr_foreach(list, i, most, tool) {
        str name = str_from(yyjson_get_str(yyjson_obj_get(tool, "name")));
        static const char *const words[] = {"delete", "send", "reply", "forward", "expunge", "empty", "link"};
        for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
            CHECK(!test_has(name, words[w]));
        }
        // Every tool is a call tuimail knows, and none is release_ready.
        enum tmail_agent_tool t = tmail_agent_release_ready;
        CHECK(tmail_agent_tool_of(name, &t) && t != tmail_agent_release_ready);
        seen[t] = true;
        // Only unsubscribing reaches past the user's mail: a list's own link or address.
        CHECK(hint(tool, "openWorldHint") == str_eq(name, STR("unsubscribe")));
        bool a_read = str_eq(name, STR("list_accounts")) || str_eq(name, STR("list_folders")) ||
                      str_eq(name, STR("search_messages")) || str_eq(name, STR("read_message")) ||
                      str_eq(name, STR("list_changes")) || str_eq(name, STR("search_archive")) ||
                      str_eq(name, STR("read_archived"));
        CHECK(hint(tool, "readOnlyHint") == a_read);
    }
    for (size_t t = 0; t < TMAIL_AGENT_TOOL_COUNT; t++) {
        CHECK(seen[t] == (t != tmail_agent_release_ready));
    }
    yyjson_doc_free(doc);
}

int main(void) {
    size_t before = alloc_live();
    the_instructions_fit_what_agents_read();
    every_tool_is_listed_with_hints_and_none_deletes_or_sends();
    an_answer_is_shown_as_serde_json_pretty_prints_it();
    the_protocol_is_answered_as_rmcp_answered_it();
    a_call_nothing_answers_is_logged_once_with_nothing_of_it();
    an_answer_that_doesnt_read_is_logged_until_one_does();
    an_agent_gone_before_it_starts_is_logged();
    CHECK(alloc_live() == before);
    return check_end("mcp_test");
}
