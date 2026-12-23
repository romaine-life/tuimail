// tuimail's MCP server (mcp.rs; Model Context Protocol), which an AI agent reaches on ix's port to
// read and sort the user's mail: each message a POST, answered by a call (tuimail.h's
// tmail_mcp_message), so no process is started for an agent. It holds nothing and decides nothing:
// each tool is a request to the open tuimail (agent.c), which checks it, asks the user unless told
// not to, makes it as the user's keys would, and answers.
//
// The answers are what the Rust's rmcp gave, as far as an agent sees them: initialize answered with
// the client's protocol version when it's one rmcp knows, tools/list with the tools as rmcp listed
// them (mcp/tools.json), tools/call with what tuimail said, ping. Not as the Rust (ORD-362): a
// request before initialize is answered, where rmcp refuses it.
#include "tmail.h"

#include <string.h>

#include "platform/thread.h"

#include <yyjson.h>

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

static str val_str(yyjson_val *v) {
    return (str){.ptr = yyjson_get_str(v), .len = yyjson_get_len(v)};
}

// The answer to request id (its JSON), appended: value is its result's JSON, or its error's.
static void answer_put(struct buf *out, str id, bool error, str value) {
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("jsonrpc"));
    decl_json_string(&w, STR("2.0"));
    decl_json_key(&w, STR("id"));
    decl_json_raw(&w, id);
    decl_json_key(&w, error ? STR("error") : STR("result"));
    decl_json_raw(&w, value);
    decl_json_object_end(&w);
}

static void error_put(struct buf *out, str id, int64_t code, str message) {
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
    answer_put(out, id, true, buf_str(&error));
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

// One tool call: asks the open tuimail, and answers the agent with what it said.
static void call(struct tmail_mcp *m, str id, enum tmail_agent_tool tool, yyjson_val *given, str client,
                 struct buf *out) {
    struct buf args;
    buf_init(&args, alloc_heap());
    // list_accounts takes no arguments, and minds none it's given.
    if (tool == tmail_agent_list_accounts || given == nullptr || yyjson_is_null(given)) {
        buf_put(&args, STR("{}"));
    } else {
        struct decl_json_writer w;
        decl_json_writer_init(&w, &args, decl_json_compact);
        (void)tmail_json_put(&w, given);
    }
    struct tmail_agent_request request;
    buf_init(&request.client, alloc_heap());
    buf_put(&request.client, client);
    struct buf text;
    buf_init(&text, alloc_heap());
    bool failed = true;
    struct error e;
    if (tmail_agent_args_read(tool, buf_str(&args), &request.call, alloc_heap(), &e) != status_ok) {
        str why = without_place(error_text(&e));
        buf_format(&text, "failed to deserialize parameters: %.*s", (int)why.len, why.ptr);
    } else {
        bool ok = false;
        struct buf got;
        buf_init(&got, alloc_heap());
        struct tmail_err err;
        enum status s = tmail_agent_ask(m->socket, &request, TMAIL_AGENT_ANSWER_WITHIN_MS, &ok, &got, &err);
        platform_mutex_lock(&m->lock);
        if (s != status_ok) {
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
            buf_put(&text, STR("tuimail's answer didn't read"));
        }
        buf_drop(&got);
    }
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
    answer_put(out, id, false, buf_str(&result));
    buf_drop(&result);
    buf_drop(&text);
    tmail_agent_request_drop(&request);
    buf_drop(&args);
}

static void initialize(str id, yyjson_val *params, struct buf *out) {
    yyjson_val *asked = yyjson_obj_get(params, "protocolVersion");
    str version = STR(LATEST_PROTOCOL);
    for (size_t i = 0; i < sizeof known_protocols / sizeof known_protocols[0]; i++) {
        if (yyjson_is_str(asked) && str_eq(val_str(asked), known_protocols[i])) {
            version = known_protocols[i];
        }
    }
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
    answer_put(out, id, false, buf_str(&result));
    buf_drop(&result);
}

void tmail_mcp_init(struct tmail_mcp *m, str socket) {
    *m = (struct tmail_mcp){.socket = socket, .link = tmail_link_new(TMAIL_NO_ACCOUNT)};
    platform_mutex_init(&m->lock);
}

void tmail_mcp_finish(struct tmail_mcp *m) {
    platform_mutex_finish(&m->lock);
}

enum tmail_mcp_answer tmail_mcp_message_on(struct tmail_mcp *m, str body, str client, struct buf *out) {
    yyjson_doc *doc = yyjson_read(body.ptr, body.len, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return tmail_mcp_unreadable;
    }
    yyjson_val *method = yyjson_obj_get(root, "method");
    yyjson_val *id = yyjson_obj_get(root, "id");
    // Notifications (no id) and answers (no method) need nothing back.
    if (!yyjson_is_str(method) || !(yyjson_is_str(id) || yyjson_is_num(id))) {
        yyjson_doc_free(doc);
        return tmail_mcp_accepted;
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
        initialize(ids, params, out);
    } else if (str_eq(name, STR("ping"))) {
        answer_put(out, ids, false, STR("{}"));
    } else if (str_eq(name, STR("tools/list"))) {
        answer_put(out, ids, false, tmail_mcp_tools());
    } else if (str_eq(name, STR("tools/call"))) {
        yyjson_val *tool_name = yyjson_obj_get(params, "name");
        enum tmail_agent_tool tool = tmail_agent_list_accounts;
        // release-ready is tuimail's own, never an agent's.
        if (!yyjson_is_str(tool_name) || !tmail_agent_tool_of(val_str(tool_name), &tool) ||
            tool == tmail_agent_release_ready) {
            struct buf why;
            buf_init(&why, alloc_heap());
            str asked = yyjson_is_str(tool_name) ? val_str(tool_name) : STR("by no name");
            buf_format(&why, "tuimail has no tool %.*s: what isn't among its tools can't be done with the mail from here",
                       (int)asked.len, asked.ptr);
            error_put(out, ids, -32602, buf_str(&why));
            buf_drop(&why);
        } else {
            call(m, ids, tool, yyjson_obj_get(params, "arguments"), client, out);
        }
    } else {
        error_put(out, ids, -32601, name);
    }
    buf_drop(&id_json);
    yyjson_doc_free(doc);
    return tmail_mcp_replied;
}

// The one server of this process: the person's own tuimail's socket, found at the first message.
static struct {
    struct platform_mutex lock;
    bool made;
    struct tmail_mcp m;
} mcp_own = {.lock = PLATFORM_MUTEX_INIT};

enum tmail_mcp_answer tmail_mcp_message(str body, str client, struct buf *out) {
    platform_mutex_lock(&mcp_own.lock);
    if (!mcp_own.made) {
        struct buf dir, socket;
        buf_init(&dir, alloc_heap());
        buf_init(&socket, alloc_heap());
        struct error err;
        if (tmail_data_dir(&dir, &err) == status_ok) {
            tmail_agent_socket(buf_str(&dir), false, &socket);
            // The process's, as this server is.
            char *kept = ALLOC(alloc_process(), char, socket.len + 1);
            memcpy(kept, socket.ptr, socket.len);
            tmail_mcp_init(&mcp_own.m, (str){kept, socket.len});
            mcp_own.made = true;
        }
        buf_drop(&socket);
        buf_drop(&dir);
    }
    bool made = mcp_own.made;
    platform_mutex_unlock(&mcp_own.lock);
    // With no data folder there is no tuimail to ask; what asks nothing of it is still answered.
    struct tmail_mcp none;
    if (!made) {
        tmail_mcp_init(&none, STR(""));
    }
    enum tmail_mcp_answer answer = tmail_mcp_message_on(made ? &mcp_own.m : &none, body, client, out);
    if (!made) {
        tmail_mcp_finish(&none);
    }
    return answer;
}
