// `tuimail mcp` (mcp.rs): an MCP server (Model Context Protocol, over stdin and stdout) that an AI
// agent starts to read and sort the user's mail. It holds nothing and decides nothing: each tool is
// a request to the running tuimail (agent.c), which checks it, asks the user unless told not to,
// makes it as the user's keys would, and answers. Nothing but MCP goes to stdout. What fails goes
// to tuimail.log, as tuimail's does, with no start line: an agent starts one of these for each
// session.
//
// The protocol is what the Rust's rmcp speaks, as far as an agent sees it: newline-delimited
// JSON-RPC; initialize answered with the client's protocol version when it's one rmcp knows,
// tools/list with the tools as rmcp listed them (mcp_tools.h), tools/call answered as each call
// ends, several at once; ping; notifications, answers and lines that aren't JSON left alone.
// Not as the Rust (ORD-362): a request before initialize is answered, where rmcp refuses it.
#include "tmail.h"

#include <string.h>

#include "platform/thread.h"
#include "platform/tty.h"

#include <yyjson.h>

// The longest line read from the agent: anything longer is dropped to its end.
#define MAX_LINE (8u << 20)
// Calls answered at once; more wait for one to end.
#define CALLS 16u
// The protocol version rmcp answers a client whose own it doesn't know.
#define LATEST_PROTOCOL "2025-11-25"

static const str known_protocols[] = {STR("2024-11-05"), STR("2025-03-26"), STR("2025-06-18"), STR("2025-11-25")};

// tools/list's result, as tuimail's rmcp server (0.2.18, mcp.rs's #[tool_router]) answers it:
// captured from the Rust's `tuimail mcp --demo`, its tools by name, each one's keys in rmcp's
// order. It goes as it is; mcp_test.c checks what it says.
static const char mcp_tools_json[] = {
#embed "mcp/tools.json"
};

// What every agent is told about this server (mcp.rs's INSTRUCTIONS; Claude Code reads up to 2,048
// characters of it). The rules are tuimail's, kept by it whatever an agent does with them.
static const char mcp_instructions[] = {
#embed "mcp/instructions.txt"
};

str tmail_mcp_instructions(void) {
    return (str){.ptr = mcp_instructions, .len = sizeof mcp_instructions};
}

str tmail_mcp_tools(void) {
    return (str){.ptr = mcp_tools_json, .len = sizeof mcp_tools_json};
}

struct mcp;

struct call {
    struct mcp *m;
    struct platform_thread *thread;
    struct buf id;   // the request's id, as JSON
    struct buf args; // the call's arguments, as JSON
    enum tmail_agent_tool tool;
    bool done;
};

struct mcp {
    str socket;
    struct tmail_mcp_io io;
    struct tmail_agent_asks *asks;
    struct platform_mutex out; // one line at a time to the agent
    struct platform_mutex lock;
    struct platform_cond ended; // a call ended
    struct tmail_link link;     // whether tuimail last answered
    struct buf client;          // the agent's name, as it gave it
    bool initialized;
    bool closing; // the agent has gone: calls still under way answer nothing
    struct call *calls[CALLS];
};

static str val_str(yyjson_val *v) {
    return (str){.ptr = yyjson_get_str(v), .len = yyjson_get_len(v)};
}

static void send_line(struct mcp *m, str id, bool error, str value) {
    struct buf out;
    buf_init(&out, alloc_heap());
    struct decl_json_writer w;
    decl_json_writer_init(&w, &out, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("jsonrpc"));
    decl_json_string(&w, STR("2.0"));
    decl_json_key(&w, STR("id"));
    decl_json_raw(&w, id);
    decl_json_key(&w, error ? STR("error") : STR("result"));
    decl_json_raw(&w, value);
    decl_json_object_end(&w);
    buf_put(&out, STR("\n"));
    platform_mutex_lock(&m->out);
    m->io.write(m->io.self, buf_str(&out));
    platform_mutex_unlock(&m->out);
    buf_drop(&out);
}

static void send_error(struct mcp *m, str id, int64_t code, str message) {
    struct buf error;
    buf_init(&error, alloc_heap());
    struct decl_json_writer w;
    decl_json_writer_init(&w, &error, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("code"));
    decl_json_i64(&w, code);
    decl_json_key(&w, STR("message"));
    decl_json_string(&w, message);
    decl_json_object_end(&w);
    send_line(m, id, true, buf_str(&error));
    buf_drop(&error);
}

// serde_json's error for a value read from text names where; rmcp reads the arguments from a
// value already parsed, whose errors don't.
static str without_place(str text) {
    size_t at = text.len;
    for (size_t i = 0; i + 9 <= text.len; i++) {
        if (str_eq(str_slice(text, i, 9), STR(" at line "))) {
            at = i;
        }
    }
    if (at == text.len) {
        return text;
    }
    str rest = str_slice(text, at + 9, text.len - at - 9);
    size_t i = 0;
    while (i < rest.len && rest.ptr[i] >= '0' && rest.ptr[i] <= '9') {
        i++;
    }
    str column = STR(" column ");
    if (i == 0 || rest.len - i <= column.len || !str_eq(str_slice(rest, i, column.len), column)) {
        return text;
    }
    for (size_t j = i + column.len; j < rest.len; j++) {
        if (rest.ptr[j] < '0' || rest.ptr[j] > '9') {
            return text;
        }
    }
    return str_slice(text, 0, at);
}

// One tool call, on its own thread: asks the open tuimail and answers the agent.
static void call_run(void *arg) {
    struct call *c = arg;
    struct mcp *m = c->m;
    struct tmail_agent_request request;
    buf_init(&request.client, alloc_heap());
    platform_mutex_lock(&m->lock);
    buf_put(&request.client, buf_str(&m->client));
    platform_mutex_unlock(&m->lock);
    struct buf text;
    buf_init(&text, alloc_heap());
    bool failed = true;
    bool answer = true;
    struct error e;
    if (tmail_agent_args_read(c->tool, buf_str(&c->args), &request.call, alloc_heap(), &e) != status_ok) {
        str why = without_place(error_text(&e));
        buf_format(&text, "failed to deserialize parameters: %.*s", (int)why.len, why.ptr);
    } else {
        bool ok = false;
        struct buf got;
        buf_init(&got, alloc_heap());
        struct tmail_err err;
        enum status s = tmail_agent_ask(m->socket, &request, TMAIL_AGENT_ANSWER_WITHIN_MS, m->asks, &ok, &got, &err);
        platform_mutex_lock(&m->lock);
        if (m->closing) {
            // The agent has gone, and its call with it.
            answer = false;
        } else if (s != status_ok) {
            tmail_link_failed(&m->link, STR("asking tuimail"), err.class);
        } else {
            tmail_link_back(&m->link);
        }
        platform_mutex_unlock(&m->lock);
        if (s != status_ok) {
            buf_put(&text, tmail_err_text(&err));
        } else if (!ok) {
            buf_put(&text, buf_str(&got));
        } else if (tmail_json_rewrite(buf_str(&got), decl_json_pretty, &text)) {
            failed = false;
        } else {
            buf_clear(&text);
            failed = false;
        }
        buf_drop(&got);
    }
    if (answer) {
        struct buf result;
        buf_init(&result, alloc_heap());
        struct decl_json_writer w;
        decl_json_writer_init(&w, &result, decl_json_compact);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("content"));
        decl_json_array_begin(&w);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("type"));
        decl_json_string(&w, STR("text"));
        decl_json_key(&w, STR("text"));
        decl_json_string(&w, buf_str(&text));
        decl_json_object_end(&w);
        decl_json_array_end(&w);
        decl_json_key(&w, STR("isError"));
        decl_json_bool(&w, failed);
        decl_json_object_end(&w);
        send_line(m, buf_str(&c->id), false, buf_str(&result));
        buf_drop(&result);
    }
    buf_drop(&text);
    tmail_agent_request_drop(&request);
    platform_mutex_lock(&m->lock);
    c->done = true;
    platform_cond_broadcast(&m->ended);
    platform_mutex_unlock(&m->lock);
}

static void call_free(struct call *c) {
    platform_thread_join(c->thread);
    buf_drop(&c->id);
    buf_drop(&c->args);
    ALLOC_DROP(alloc_heap(), c, 1);
}

// Starts a call once one of the CALLS is free, joining those that have ended.
static void call_start(struct mcp *m, str id, enum tmail_agent_tool tool, yyjson_val *args) {
    struct call *c = ALLOC_ZEROED(alloc_heap(), struct call, 1);
    c->m = m;
    c->tool = tool;
    buf_init(&c->id, alloc_heap());
    buf_put(&c->id, id);
    buf_init(&c->args, alloc_heap());
    // list_accounts takes no arguments, and minds none it's given.
    if (tool == tmail_agent_list_accounts || args == nullptr || yyjson_is_null(args)) {
        buf_put(&c->args, STR("{}"));
    } else {
        struct decl_json_writer w;
        decl_json_writer_init(&w, &c->args, decl_json_compact);
        (void)tmail_json_put(&w, args);
    }
    platform_mutex_lock(&m->lock);
    size_t slot = CALLS;
    for (;;) {
        for (size_t i = 0; i < CALLS; i++) {
            if (m->calls[i] != nullptr && m->calls[i]->done) {
                call_free(m->calls[i]);
                m->calls[i] = nullptr;
            }
            if (m->calls[i] == nullptr && slot == CALLS) {
                slot = i;
            }
        }
        if (slot < CALLS) {
            break;
        }
        platform_cond_wait(&m->ended, &m->lock);
    }
    struct error e;
    if (platform_thread_start(call_run, c, 0, "tuimail mcp call", &c->thread, &e) != status_ok) {
        platform_mutex_unlock(&m->lock);
        send_error(m, id, -32603, error_text(&e));
        buf_drop(&c->id);
        buf_drop(&c->args);
        ALLOC_DROP(alloc_heap(), c, 1);
        return;
    }
    m->calls[slot] = c;
    platform_mutex_unlock(&m->lock);
}

static void initialize(struct mcp *m, str id, yyjson_val *params) {
    yyjson_val *asked = yyjson_obj_get(params, "protocolVersion");
    str version = STR(LATEST_PROTOCOL);
    for (size_t i = 0; i < sizeof known_protocols / sizeof known_protocols[0]; i++) {
        if (yyjson_is_str(asked) && str_eq(val_str(asked), known_protocols[i])) {
            version = known_protocols[i];
        }
    }
    // What the agent calls itself: its title, else its name.
    yyjson_val *info = yyjson_obj_get(params, "clientInfo");
    yyjson_val *title = yyjson_obj_get(info, "title");
    yyjson_val *name = yyjson_obj_get(info, "name");
    platform_mutex_lock(&m->lock);
    buf_clear(&m->client);
    if (yyjson_is_str(title)) {
        buf_put(&m->client, val_str(title));
    } else if (yyjson_is_str(name)) {
        buf_put(&m->client, val_str(name));
    }
    m->initialized = true;
    platform_mutex_unlock(&m->lock);
    struct buf result;
    buf_init(&result, alloc_heap());
    struct decl_json_writer w;
    decl_json_writer_init(&w, &result, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("protocolVersion"));
    decl_json_string(&w, version);
    decl_json_key(&w, STR("capabilities"));
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("tools"));
    decl_json_object_begin(&w);
    decl_json_object_end(&w);
    decl_json_object_end(&w);
    decl_json_key(&w, STR("serverInfo"));
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("name"));
    decl_json_string(&w, STR("tuimail"));
    decl_json_key(&w, STR("version"));
    decl_json_string(&w, tmail_version());
    decl_json_object_end(&w);
    decl_json_key(&w, STR("instructions"));
    decl_json_string(&w, tmail_mcp_instructions());
    decl_json_object_end(&w);
    send_line(m, id, false, buf_str(&result));
    buf_drop(&result);
}

static void handle_line(struct mcp *m, str line) {
    yyjson_doc *doc = yyjson_read(line.ptr, line.len, 0);
    if (doc == nullptr) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *method = yyjson_obj_get(root, "method");
    yyjson_val *id = yyjson_obj_get(root, "id");
    // Notifications (no id) and answers (no method) need nothing back.
    if (!yyjson_is_obj(root) || !yyjson_is_str(method) || !(yyjson_is_str(id) || yyjson_is_num(id))) {
        yyjson_doc_free(doc);
        return;
    }
    struct buf id_json;
    buf_init(&id_json, alloc_heap());
    struct decl_json_writer w;
    decl_json_writer_init(&w, &id_json, decl_json_compact);
    (void)tmail_json_put(&w, id);
    str ids = buf_str(&id_json);
    yyjson_val *params = yyjson_obj_get(root, "params");
    str name = val_str(method);
    if (str_eq(name, STR("initialize"))) {
        initialize(m, ids, params);
    } else if (str_eq(name, STR("ping"))) {
        send_line(m, ids, false, STR("{}"));
    } else if (str_eq(name, STR("tools/list"))) {
        send_line(m, ids, false, tmail_mcp_tools());
    } else if (str_eq(name, STR("tools/call"))) {
        yyjson_val *tool_name = yyjson_obj_get(params, "name");
        enum tmail_agent_tool tool = tmail_agent_list_accounts;
        // release-ready is tuimail's own, never an agent's.
        if (!yyjson_is_str(tool_name) || !tmail_agent_tool_of(val_str(tool_name), &tool) ||
            tool == tmail_agent_release_ready) {
            send_error(m, ids, -32602, STR("tool not found"));
        } else {
            call_start(m, ids, tool, yyjson_obj_get(params, "arguments"));
        }
    } else {
        send_error(m, ids, -32601, name);
    }
    buf_drop(&id_json);
    yyjson_doc_free(doc);
}

enum status tmail_mcp_serve(str socket, struct tmail_mcp_io io, struct tmail_err *err) {
    struct mcp *m = ALLOC_ZEROED(alloc_heap(), struct mcp, 1);
    m->socket = socket;
    m->io = io;
    m->asks = tmail_agent_asks_new();
    platform_mutex_init(&m->out);
    platform_mutex_init(&m->lock);
    platform_cond_init(&m->ended);
    m->link = tmail_link_new(TMAIL_NO_ACCOUNT);
    buf_init(&m->client, alloc_heap());
    struct buf line;
    buf_init(&line, alloc_heap());
    bool skipping = false; // a line past MAX_LINE, dropped to its end
    enum status s = status_ok;
    char *chunk = ALLOC(alloc_heap(), char, 64u << 10);
    for (;;) {
        size_t got = 0;
        struct error e;
        if (io.read(io.self, chunk, 64u << 10, &got, &e) != status_ok) {
            tmail_fail_from(err, tmail_class_word(tmail_class_io, STR("Other")), &e);
            s = status_failed;
            break;
        }
        if (got == 0) {
            break;
        }
        str rest = {.ptr = chunk, .len = got};
        while (rest.len > 0) {
            size_t at = str_find(rest, STR("\n"));
            str piece = str_slice(rest, 0, at);
            if (!skipping) {
                if (line.len + piece.len > MAX_LINE) {
                    skipping = true;
                    buf_clear(&line);
                } else {
                    buf_put(&line, piece);
                }
            }
            if (at == rest.len) {
                break;
            }
            if (!skipping) {
                handle_line(m, buf_str(&line));
            }
            buf_clear(&line);
            skipping = false;
            rest = str_slice(rest, at + 1, rest.len - at - 1);
        }
    }
    ALLOC_DROP(alloc_heap(), chunk, 64u << 10);
    // The agent has gone: what it asked ends with it.
    platform_mutex_lock(&m->lock);
    m->closing = true;
    bool initialized = m->initialized;
    platform_mutex_unlock(&m->lock);
    tmail_agent_asks_stop(m->asks);
    for (size_t i = 0; i < CALLS; i++) {
        if (m->calls[i] != nullptr) {
            call_free(m->calls[i]);
        }
    }
    if (s == status_ok && !initialized) {
        tmail_fail(err, TMAIL_CLASS(connection_lost), "connection closed: initialize request");
        s = status_failed;
    }
    buf_drop(&line);
    buf_drop(&m->client);
    platform_cond_finish(&m->ended);
    platform_mutex_finish(&m->lock);
    platform_mutex_finish(&m->out);
    tmail_agent_asks_free(m->asks);
    ALLOC_DROP(alloc_heap(), m, 1);
    return s;
}

STATUS static enum status stdin_read(void *self, void *buffer, size_t cap, size_t *got, struct error *err) {
    (void)self;
    return platform_tty_read_stdin(buffer, cap, got, err);
}

// self is the streams the command was handed (nullptr: the process's own). A call answers on its
// own thread, which starts with none, so it is handed the command's first; the calls end before
// the command does (call_free joins them), so the streams outlive them.
static void stdout_write(void *self, str line) {
    const struct platform_stdio *handed = self;
    if (platform_stdio_current() != handed) {
        platform_stdio_set_current(handed);
    }
    struct error e;
    (void)platform_stdout_write(line, &e);
}

enum status tmail_mcp_run(str data_dir, bool demo, struct tmail_err *err) {
    // The log, but for the agents of tuimail --demo, which writes none.
    if (!demo) {
        struct error e;
        if (tmail_log_join(data_dir, &e) != status_ok) {
            struct buf say;
            buf_init(&say, alloc_heap());
            str why = error_text(&e);
            buf_format(&say, "tuimail.log: %.*s\n", (int)why.len, why.ptr);
            (void)platform_stderr_write(buf_str(&say), &e);
            buf_drop(&say);
        }
    }
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(data_dir, demo, &socket);
    // The streams the command was handed, for the calls' threads (none: the process's own).
    const struct platform_stdio *now = platform_stdio_current();
    struct platform_stdio handed = now != nullptr ? *now : (struct platform_stdio){0};
    struct tmail_mcp_io io = {.self = now != nullptr ? &handed : nullptr, .read = stdin_read, .write = stdout_write};
    enum status s = tmail_mcp_serve(buf_str(&socket), io, err);
    if (s != status_ok) {
        tmail_log_failed(STR("serving an agent"), TMAIL_NO_ACCOUNT, err->class);
    }
    buf_drop(&socket);
    return s;
}
