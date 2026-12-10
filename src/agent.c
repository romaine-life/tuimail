// AI agents' way to the user's mail (agent.rs). `tuimail mcp` (mcp.c), the MCP server an agent
// starts, asks the open tuimail over a socket in the data folder, and tuimail answers through the
// app's sink: it reads from its cache, and changes mail as the user's own keys do, asking first
// unless the settings say not to. Nothing is ever deleted for good: there's no call for it.
//
// tuimail listens only while the "AI agents" setting is on. The socket is in the data folder (only
// the user's), and a connection is answered only if it comes from a program of the same user;
// `tuimail mcp` asks only a listener of the same user. A request is one line of JSON, at most 64
// KB; its answer one line, at most 4 MB.
//
// Not as the Rust (ORD-362): on Windows the socket is ix/platform's AF_UNIX socket, as elsewhere,
// where the Rust made a named pipe named by the path with an access list for the user; both ends
// are checked to be this user's by platform_unix_peer_is_me. A socket file is told from a stale
// one by whether something of this user's answers there, not by its device, inode and owner.
#include "tmail.h"

#include <stdatomic.h>
#include <string.h>

#include "platform/core.h"
#include "platform/file.h"
#include "platform/ipc.h"
#include "platform/thread.h"

#include <yyjson.h>

DECL_DESCRIBE(tmail_agent_folder_args, TMAIL_AGENT_FOLDER_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_search_args, TMAIL_AGENT_SEARCH_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_read_args, TMAIL_AGENT_READ_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_save_args, TMAIL_AGENT_SAVE_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_read_flag_args, TMAIL_AGENT_READ_FLAG_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_star_args, TMAIL_AGENT_STAR_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_tag_args, TMAIL_AGENT_TAG_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_move_args, TMAIL_AGENT_MOVE_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_spam_args, TMAIL_AGENT_SPAM_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_ids_args, TMAIL_AGENT_IDS_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_archive_search_args, TMAIL_AGENT_ARCHIVE_SEARCH_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_changes_args, TMAIL_AGENT_CHANGES_ARGS, .deny_unknown = true);
DECL_DESCRIBE(tmail_agent_undo_args, TMAIL_AGENT_UNDO_ARGS, .deny_unknown = true);

// A connection's request is read within this, and its answer written within the other.
#define READ_REQUEST_MS 10'000u
#define WRITE_ANSWER_MS 30'000u
// How long a connection waits for the app's answer: a little longer than a change waits.
#define WAIT_ANSWER_MS (TMAIL_AGENT_ASK_FOR_MS + 15'000u)
// A few connections at a time: one agent's calls come one by one.
#define SLOTS 8u
// Socket paths are short: 104 bytes on macOS, 108 on Linux and Windows.
#define MAX_SOCKET_PATH 100u
// The longest id or place read.
#define MAX_ID 2000u

// --- The calls ------------------------------------------------------------------------------------------

static const str tool_names[TMAIL_AGENT_TOOL_COUNT] = {
#define TOOL_NAME_(name, kind) STR(#name),
    TMAIL_AGENT_TOOLS(TOOL_NAME_)
#undef TOOL_NAME_
};

str tmail_agent_tool_name(enum tmail_agent_tool tool) {
    return tool_names[tool];
}

bool tmail_agent_tool_of(str name, enum tmail_agent_tool *out) {
    for (size_t i = 0; i < TMAIL_AGENT_TOOL_COUNT; i++) {
        if (str_eq(name, tool_names[i])) {
            *out = (enum tmail_agent_tool)i;
            return true;
        }
    }
    return false;
}

// The calls that change mail: asked about first, unless the settings say not to.
static const bool changing[TMAIL_AGENT_TOOL_COUNT] = {
    [tmail_agent_mark_read] = true,     [tmail_agent_star] = true,          [tmail_agent_set_tag] = true,
    [tmail_agent_move_messages] = true, [tmail_agent_mark_spam] = true,     [tmail_agent_move_to_trash] = true,
    [tmail_agent_undo_change] = true,   [tmail_agent_unsubscribe] = true,
};

bool tmail_agent_changes(enum tmail_agent_tool tool) {
    return changing[tool];
}

// Each kind of arguments' type, for decl.
static const struct decl_type *const args_types[TMAIL_AGENT_TAKES_COUNT] = {
    [tmail_agent_takes_folder] = &tmail_agent_folder_args_decl,
    [tmail_agent_takes_search] = &tmail_agent_search_args_decl,
    [tmail_agent_takes_read] = &tmail_agent_read_args_decl,
    [tmail_agent_takes_read_flag] = &tmail_agent_read_flag_args_decl,
    [tmail_agent_takes_star] = &tmail_agent_star_args_decl,
    [tmail_agent_takes_tag] = &tmail_agent_tag_args_decl,
    [tmail_agent_takes_move] = &tmail_agent_move_args_decl,
    [tmail_agent_takes_spam] = &tmail_agent_spam_args_decl,
    [tmail_agent_takes_ids] = &tmail_agent_ids_args_decl,
    [tmail_agent_takes_changes] = &tmail_agent_changes_args_decl,
    [tmail_agent_takes_undo] = &tmail_agent_undo_args_decl,
    [tmail_agent_takes_archive_search] = &tmail_agent_archive_search_args_decl,
    [tmail_agent_takes_save] = &tmail_agent_save_args_decl,
};

void tmail_agent_wrong_args(enum tmail_agent_tool tool, enum tmail_agent_takes asked) {
    str name = tmail_agent_tool_name(tool);
    fault("%.*s's arguments read as another kind (%u)", (int)name.len, name.ptr, (unsigned)asked);
}

// A call's arguments' type and where they are (nullptr, nullptr for none).
static const struct decl_type *args_of(struct tmail_agent_call *c, void **value) {
    *value = tmail_agent_args_place(c);
    return args_types[tmail_agent_takes_of(c->tool)];
}

void tmail_agent_call_init(struct tmail_agent_call *c, enum tmail_agent_tool tool) {
    memset(c, 0, sizeof *c);
    c->tool = tool;
}

void tmail_agent_call_drop(struct tmail_agent_call *c) {
    void *value = nullptr;
    const struct decl_type *type = args_of(c, &value);
    if (type != nullptr) {
        decl_drop(type, value);
    }
    tmail_agent_call_init(c, c->tool);
}

void tmail_agent_request_drop(struct tmail_agent_request *r) {
    buf_drop(&r->client);
    tmail_agent_call_drop(&r->call);
}

// Writes v through w, keys in their order, leaving out the top object's key skip: false past
// serde_json's 128 levels of nesting, which it refuses to read.
static bool json_put(struct decl_json_writer *w, yyjson_val *v, str skip, unsigned depth) {
    if (depth > 128) {
        return false;
    }
    switch (yyjson_get_type(v)) {
    case YYJSON_TYPE_NULL:
        decl_json_null(w);
        return true;
    case YYJSON_TYPE_BOOL:
        decl_json_bool(w, yyjson_get_bool(v));
        return true;
    case YYJSON_TYPE_NUM:
        if (yyjson_is_uint(v)) {
            decl_json_u64(w, yyjson_get_uint(v));
        } else if (yyjson_is_sint(v)) {
            decl_json_i64(w, yyjson_get_sint(v));
        } else {
            decl_json_f64(w, yyjson_get_real(v));
        }
        return true;
    case YYJSON_TYPE_STR:
        decl_json_string(w, (str){.ptr = yyjson_get_str(v), .len = yyjson_get_len(v)});
        return true;
    case YYJSON_TYPE_ARR: {
        decl_json_array_begin(w);
        size_t i = 0;
        size_t most = 0;
        yyjson_val *item = nullptr;
        yyjson_arr_foreach(v, i, most, item) {
            if (!json_put(w, item, (str){0}, depth + 1)) {
                return false;
            }
        }
        decl_json_array_end(w);
        return true;
    }
    case YYJSON_TYPE_OBJ: {
        decl_json_object_begin(w);
        size_t i = 0;
        size_t most = 0;
        yyjson_val *key = nullptr;
        yyjson_val *item = nullptr;
        yyjson_obj_foreach(v, i, most, key, item) {
            str name = {.ptr = yyjson_get_str(key), .len = yyjson_get_len(key)};
            if (skip.ptr != nullptr && str_eq(name, skip)) {
                continue;
            }
            decl_json_key(w, name);
            if (!json_put(w, item, (str){0}, depth + 1)) {
                return false;
            }
        }
        decl_json_object_end(w);
        return true;
    }
    default:
        return false;
    }
}

static bool json_write(yyjson_val *v, str skip, enum decl_json_style style, struct buf *out) {
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, style);
    return json_put(&w, v, skip, 1);
}

bool tmail_json_put(struct decl_json_writer *w, struct yyjson_val *v) {
    return json_put(w, v, (str){0}, 1);
}

bool tmail_json_rewrite(str json, enum decl_json_style style, struct buf *out) {
    yyjson_doc *doc = yyjson_read(json.ptr, json.len, 0);
    if (doc == nullptr) {
        return false;
    }
    bool ok = json_write(yyjson_doc_get_root(doc), (str){0}, style, out);
    yyjson_doc_free(doc);
    return ok;
}

// serde's words for what a JSON value is, as an "invalid type" error names it.
static void json_unexpected(yyjson_val *v, struct buf *out) {
    switch (yyjson_get_type(v)) {
    case YYJSON_TYPE_NULL:
        buf_put(out, STR("null"));
        break;
    case YYJSON_TYPE_BOOL:
        buf_format(out, "boolean `%s`", yyjson_get_bool(v) ? "true" : "false");
        break;
    case YYJSON_TYPE_NUM:
        buf_put(out, STR("a number"));
        break;
    case YYJSON_TYPE_STR:
        buf_format(out, "string \"%.*s\"", (int)yyjson_get_len(v), yyjson_get_str(v));
        break;
    case YYJSON_TYPE_ARR:
        buf_put(out, STR("a sequence"));
        break;
    default:
        buf_put(out, STR("a map"));
        break;
    }
}

enum status tmail_agent_args_read(enum tmail_agent_tool tool, str json, struct tmail_agent_call *out,
                                  struct allocator *a, struct error *err) {
    tmail_agent_call_init(out, tool);
    void *value = nullptr;
    const struct decl_type *type = args_of(out, &value);
    if (type != nullptr) {
        return decl_json_read(type, json, value, a, err);
    }
    // NoArgs: an object with nothing in it (serde's struct with no fields, unknown ones denied).
    yyjson_doc *doc = yyjson_read(json.ptr, json.len, 0);
    if (doc == nullptr) {
        error_set(err, "expected value at line 1 column 1");
        return status_failed;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    enum status s = status_ok;
    if (!yyjson_is_obj(root)) {
        struct buf what;
        buf_init(&what, alloc_heap());
        json_unexpected(root, &what);
        error_set(err, "invalid type: %.*s, expected struct NoArgs", (int)what.len, what.ptr);
        buf_drop(&what);
        s = status_failed;
    } else if (yyjson_obj_size(root) > 0) {
        yyjson_obj_iter it = yyjson_obj_iter_with(root);
        yyjson_val *key = yyjson_obj_iter_next(&it);
        error_set(err, "unknown field `%.*s`, there are no fields", (int)yyjson_get_len(key), yyjson_get_str(key));
        s = status_failed;
    }
    yyjson_doc_free(doc);
    return s;
}

// A call's JSON, read as serde reads an internally tagged enum: "tool" names the call, and the
// rest of the object is its arguments.
STATUS static enum status call_read(yyjson_val *call, struct tmail_agent_call *out, struct allocator *a,
                                    struct error *err) {
    if (!yyjson_is_obj(call)) {
        error_set(err, "invalid type: expected internally tagged enum Call");
        return status_failed;
    }
    yyjson_val *tool = yyjson_obj_get(call, "tool");
    enum tmail_agent_tool t = tmail_agent_list_accounts;
    if (tool == nullptr) {
        error_set(err, "missing field `tool`");
        return status_failed;
    }
    if (!yyjson_is_str(tool) ||
        !tmail_agent_tool_of((str){.ptr = yyjson_get_str(tool), .len = yyjson_get_len(tool)}, &t)) {
        error_set(err, "unknown variant");
        return status_failed;
    }
    // The arguments: the object without its tag.
    struct buf rest;
    buf_init(&rest, alloc_heap());
    enum status s = status_failed;
    if (!json_write(call, STR("tool"), decl_json_compact, &rest)) {
        error_set(err, "recursion limit exceeded");
    } else {
        s = tmail_agent_args_read(t, buf_str(&rest), out, a, err);
    }
    buf_drop(&rest);
    return s;
}

enum status tmail_agent_request_read(str json, struct tmail_agent_request *out, struct allocator *a,
                                     struct error *err) {
    memset(out, 0, sizeof *out);
    buf_init(&out->client, a);
    yyjson_doc *doc = yyjson_read(json.ptr, json.len, 0);
    if (doc == nullptr) {
        error_set(err, "not JSON");
        return status_failed;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    enum status s = status_failed;
    yyjson_val *client = yyjson_obj_get(root, "client");
    yyjson_val *call = yyjson_obj_get(root, "call");
    if (!yyjson_is_obj(root) || yyjson_obj_size(root) != 2 || !yyjson_is_str(client) || call == nullptr) {
        error_set(err, "a request is its client and its call, and nothing else");
    } else {
        buf_put(&out->client, (str){.ptr = yyjson_get_str(client), .len = yyjson_get_len(client)});
        s = call_read(call, &out->call, a, err);
    }
    yyjson_doc_free(doc);
    if (s != status_ok) {
        tmail_agent_request_drop(out);
    }
    return s;
}

void tmail_agent_request_write(const struct tmail_agent_request *r, struct buf *out) {
    struct tmail_agent_call call = r->call;
    void *value = nullptr;
    const struct decl_type *type = args_of(&call, &value);
    struct buf args;
    buf_init(&args, alloc_heap());
    if (type != nullptr) {
        decl_json_write(type, value, decl_json_compact, &args);
    } else {
        buf_put(&args, STR("{}"));
    }
    struct buf text;
    buf_init(&text, alloc_heap());
    str name = tmail_agent_tool_name(r->call.tool);
    buf_format(&text, "{\"tool\":\"%.*s\"", (int)name.len, name.ptr);
    // What follows the arguments' own brace: their fields after the tag.
    str fields = str_slice(buf_str(&args), 1, args.len - 1);
    if (fields.len > 1) {
        buf_put(&text, STR(","));
    }
    buf_put(&text, fields);
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("client"));
    decl_json_string(&w, buf_str(&r->client));
    decl_json_key(&w, STR("call"));
    decl_json_raw(&w, buf_str(&text));
    decl_json_object_end(&w);
    buf_drop(&text);
    buf_drop(&args);
}

// --- Names and ids --------------------------------------------------------------------------------------

void tmail_agent_shown_client(str client, struct buf *out) {
    size_t before = out->len;
    tmail_one_line(client, 40, out);
    if (out->len == before) {
        buf_put(out, STR("An AI agent"));
    }
}

// Rust's str::parse for an unsigned number: an optional +, then digits, none too many.
static bool parse_u64(str s, uint64_t most, uint64_t *out) {
    size_t i = 0;
    if (s.len > 0 && s.ptr[0] == '+') {
        i = 1;
    }
    if (i == s.len) {
        return false;
    }
    uint64_t n = 0;
    for (; i < s.len; i++) {
        char c = s.ptr[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t d = (uint64_t)(c - '0');
        if (n > (most - d) / 10) {
            return false;
        }
        n = n * 10 + d;
    }
    *out = n;
    return true;
}

static bool parse_u32(str s, uint32_t *out) {
    uint64_t n = 0;
    if (!parse_u64(s, UINT32_MAX, &n)) {
        return false;
    }
    *out = (uint32_t)n;
    return true;
}

// Rust's str::parse::<i64>: an optional sign, then digits.
static bool parse_i64(str s, int64_t *out) {
    bool negative = s.len > 0 && s.ptr[0] == '-';
    if (negative) {
        uint64_t n = 0;
        if (s.len < 2 || s.ptr[1] == '+' || !parse_u64(str_slice(s, 1, s.len - 1), (uint64_t)INT64_MAX + 1, &n)) {
            return false;
        }
        *out = n == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)n;
        return true;
    }
    uint64_t n = 0;
    if (!parse_u64(s, INT64_MAX, &n)) {
        return false;
    }
    *out = (int64_t)n;
    return true;
}

// The four lines of a handle or a place: id trimmed, base64url decoded, UTF-8, split at each \n.
static bool four_lines(str id, struct buf *text, str parts[4]) {
    if (id.len > MAX_ID) {
        return false;
    }
    if (!tmail_base64_decode(tmail_base64_url, tmail_trim(id), text)) {
        return false;
    }
    struct buf lossy;
    buf_init(&lossy, alloc_heap());
    tmail_utf8_lossy(buf_str(text), &lossy);
    bool utf8 = str_eq(buf_str(&lossy), buf_str(text));
    buf_drop(&lossy);
    if (!utf8) {
        return false;
    }
    str rest = buf_str(text);
    for (size_t i = 0; i < 4; i++) {
        size_t at = str_find(rest, STR("\n"));
        if (i < 3) {
            if (at >= rest.len) {
                return false;
            }
            parts[i] = str_slice(rest, 0, at);
            rest = str_slice(rest, at + 1, rest.len - at - 1);
        } else {
            if (at < rest.len) {
                return false;
            }
            parts[i] = rest;
        }
    }
    return true;
}

void tmail_agent_handle(str account, str folder, uint32_t uidvalidity, uint32_t uid, struct buf *out) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_format(&text, "%.*s\n%.*s\n%u\n%u", (int)account.len, account.ptr, (int)folder.len, folder.ptr, uidvalidity,
               uid);
    tmail_base64_encode(tmail_base64_url, buf_str(&text), out);
    buf_drop(&text);
}

bool tmail_agent_unhandle(str id, struct buf *account, struct buf *folder, uint32_t *uidvalidity, uint32_t *uid) {
    struct buf text;
    buf_init(&text, alloc_heap());
    str parts[4];
    bool ok = four_lines(id, &text, parts) && parts[0].len > 0 && parts[1].len > 0 &&
              parse_u32(parts[2], uidvalidity) && parse_u32(parts[3], uid);
    if (ok) {
        buf_put(account, parts[0]);
        buf_put(folder, parts[1]);
    }
    buf_drop(&text);
    return ok;
}

void tmail_agent_place(int64_t date, str account, str folder, uint32_t uid, struct buf *out) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_format(&text, "%lld\n%.*s\n%.*s\n%u", (long long)date, (int)account.len, account.ptr, (int)folder.len,
               folder.ptr, uid);
    tmail_base64_encode(tmail_base64_url, buf_str(&text), out);
    buf_drop(&text);
}

bool tmail_agent_unplace(str next, int64_t *date, struct buf *account, struct buf *folder, uint32_t *uid) {
    struct buf text;
    buf_init(&text, alloc_heap());
    str parts[4];
    bool ok = four_lines(next, &text, parts) && parse_i64(parts[0], date) && parts[1].len > 0 && parts[2].len > 0 &&
              parse_u32(parts[3], uid);
    if (ok) {
        buf_put(account, parts[1]);
        buf_put(folder, parts[2]);
    }
    buf_drop(&text);
    return ok;
}

void tmail_agent_archive_id(int64_t n, struct buf *out) {
    buf_format(out, "archive:%lld", (long long)n);
}

bool tmail_agent_archived_number(str id, int64_t *n) {
    str prefix = STR("archive:");
    if (id.len < prefix.len || !str_eq(str_slice(id, 0, prefix.len), prefix)) {
        return false;
    }
    int64_t got = 0;
    if (!parse_i64(str_slice(id, prefix.len, id.len - prefix.len), &got) || got <= 0) {
        return false;
    }
    *n = got;
    return true;
}

void tmail_agent_socket(str data_dir, bool demo, struct buf *out) {
    platform_path_join(out, data_dir, demo ? STR(TMAIL_AGENT_DEMO_SOCKET) : STR(TMAIL_AGENT_SOCKET));
}

// --- The answer -----------------------------------------------------------------------------------------

struct tmail_agent_reply {
    struct platform_mutex lock;
    struct platform_cond changed;
    atomic_size_t refs;
    bool answered;
    bool ok;
    bool gone;
    struct buf text; // the value's JSON, or why not
};

static struct tmail_agent_reply *reply_new(void) {
    struct tmail_agent_reply *r = ALLOC_ZEROED(alloc_heap(), struct tmail_agent_reply, 1);
    platform_mutex_init(&r->lock);
    platform_cond_init(&r->changed);
    atomic_init(&r->refs, 2);
    buf_init(&r->text, alloc_heap());
    return r;
}

static void reply_answer(struct tmail_agent_reply *r, bool ok, str text) {
    platform_mutex_lock(&r->lock);
    if (!r->answered && !r->gone) {
        r->answered = true;
        r->ok = ok;
        buf_put(&r->text, text);
        platform_cond_broadcast(&r->changed);
    }
    platform_mutex_unlock(&r->lock);
}

struct tmail_agent_reply *tmail_agent_reply_new(void) {
    return reply_new();
}

bool tmail_agent_reply_answered(struct tmail_agent_reply *r, bool *ok, struct buf *out) {
    platform_mutex_lock(&r->lock);
    bool answered = r->answered;
    if (answered) {
        *ok = r->ok;
        buf_put(out, buf_str(&r->text));
    }
    platform_mutex_unlock(&r->lock);
    return answered;
}

void tmail_agent_answer_ok(struct tmail_agent_reply *r, str value) {
    reply_answer(r, true, value);
}

void tmail_agent_answer_error(struct tmail_agent_reply *r, str why) {
    reply_answer(r, false, why);
}

bool tmail_agent_reply_gone(struct tmail_agent_reply *r) {
    platform_mutex_lock(&r->lock);
    bool gone = r->gone;
    platform_mutex_unlock(&r->lock);
    return gone;
}

static void reply_leave(struct tmail_agent_reply *r) {
    platform_mutex_lock(&r->lock);
    if (!r->answered) {
        r->gone = true;
    }
    platform_cond_broadcast(&r->changed);
    platform_mutex_unlock(&r->lock);
}

void tmail_agent_reply_unref(struct tmail_agent_reply *r) {
    if (atomic_fetch_sub(&r->refs, 1) != 1) {
        return;
    }
    buf_drop(&r->text);
    platform_cond_finish(&r->changed);
    platform_mutex_finish(&r->lock);
    ALLOC_DROP(alloc_heap(), r, 1);
}

// --- Listening --------------------------------------------------------------------------------------------

struct connection {
    struct tmail_agent_listener *l;
    struct platform_stream stream;
    struct platform_thread *thread;
    struct tmail_agent_reply *reply; // while one is awaited
    bool done;                       // its thread has ended: joined by the next to come, or by stop
};

struct tmail_agent_listener {
    struct buf path;
    struct tmail_agent_sink sink;
    struct platform_unix_listener socket;
    struct platform_thread *accept;
    struct platform_mutex lock;
    struct platform_cond stopped;
    bool stopping;
    struct connection *slots[SLOTS];
};

// Reads one line (up to cap bytes, its newline kept if it came) within ms: false on a failure or
// when the time runs out. A line cut short by cap, or by the end, is what came. Each connection
// carries one line each way, so what follows a newline is dropped.
static bool read_line(struct platform_stream s, size_t cap, uint64_t ms, struct buf *out) {
    uint64_t until = platform_timer_ms() + ms;
    char chunk[4096];
    while (out->len < cap) {
        uint64_t now = platform_timer_ms();
        if (now >= until) {
            return false;
        }
        size_t want = cap - out->len < sizeof chunk ? cap - out->len : sizeof chunk;
        size_t got = 0;
        enum platform_stream_failure why;
        struct error err;
        if (platform_stream_read_within(s, chunk, want, until - now, &got, &why, &err) != status_ok) {
            return false;
        }
        if (got == 0) {
            return true;
        }
        str piece = {.ptr = chunk, .len = got};
        size_t at = str_find(piece, STR("\n"));
        if (at < got) {
            buf_put(out, str_slice(piece, 0, at + 1));
            return true;
        }
        buf_put(out, piece);
    }
    return true;
}

// Watches the connection while the app decides: any byte from the agent, or its end, means it has
// stopped waiting, as the Rust's select on a read does.
struct watch {
    struct platform_stream stream;
    struct tmail_agent_reply *reply;
};

static void watch_run(void *arg) {
    struct watch *w = arg;
    char byte = 0;
    size_t got = 0;
    enum platform_stream_failure why;
    struct error err;
    (void)platform_stream_read_within(w->stream, &byte, 1, 0, &got, &why, &err);
    reply_leave(w->reply);
}

static void answer_line(bool ok, str text, struct buf *out) {
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    if (ok) {
        decl_json_key(&w, STR("ok"));
        decl_json_raw(&w, text);
    } else {
        decl_json_key(&w, STR("error"));
        decl_json_string(&w, text);
    }
    decl_json_object_end(&w);
    // As the Rust: cut at the most an answer may be, whatever that leaves.
    if (out->len > TMAIL_AGENT_MAX_ANSWER) {
        out->len = TMAIL_AGENT_MAX_ANSWER;
    }
    buf_put(out, STR("\n"));
}

// Answers one request on a connection already checked to be this user's.
static void serve(struct connection *c) {
    struct buf line;
    buf_init(&line, alloc_heap());
    bool read = read_line(c->stream, TMAIL_AGENT_MAX_REQUEST, READ_REQUEST_MS, &line);
    struct tmail_agent_request request;
    struct error err;
    bool ok = false;
    struct buf text;
    buf_init(&text, alloc_heap());
    bool answer = read;
    if (read && tmail_agent_request_read(buf_str(&line), &request, alloc_heap(), &err) == status_ok) {
        struct tmail_agent_reply *reply = reply_new();
        struct watch w = {.stream = c->stream, .reply = reply};
        struct platform_thread *watcher = nullptr;
        if (platform_thread_start(watch_run, &w, 64u << 10, "tuimail agent watch", &watcher, &err) != status_ok) {
            watcher = nullptr;
        }
        struct tmail_agent_listener *l = c->l;
        l->sink.ask(l->sink.self, &request, reply);
        uint64_t until = platform_timer_ms() + WAIT_ANSWER_MS;
        platform_mutex_lock(&reply->lock);
        while (!reply->answered && !reply->gone) {
            uint64_t now = platform_timer_ms();
            if (now >= until) {
                break;
            }
            (void)platform_cond_wait_ms(&reply->changed, &reply->lock, until - now);
        }
        if (reply->answered) {
            ok = reply->ok;
            buf_put(&text, buf_str(&reply->text));
        } else if (reply->gone) {
            // The agent left: nothing to say, and its question comes off the screen.
            answer = false;
        } else {
            reply->gone = true;
            buf_put(&text, STR("tuimail didn't answer in time"));
        }
        platform_mutex_unlock(&reply->lock);
        if (answer) {
            struct buf out;
            buf_init(&out, alloc_heap());
            answer_line(ok, buf_str(&text), &out);
            size_t sent = 0;
            enum platform_stream_failure why;
            // One that never reads doesn't hold its slot for good.
            (void)platform_stream_write_within(c->stream, buf_str(&out), WRITE_ANSWER_MS, &sent, &why, &err);
            buf_drop(&out);
        }
        // Ends the watch's read (the answer already on its way).
        platform_stream_shutdown(c->stream);
        if (watcher != nullptr) {
            platform_thread_join(watcher);
        }
        tmail_agent_reply_unref(reply);
    } else if (read) {
        answer_line(false, STR("that isn't a request tuimail understands"), &text);
        size_t sent = 0;
        enum platform_stream_failure why;
        (void)platform_stream_write_within(c->stream, buf_str(&text), WRITE_ANSWER_MS, &sent, &why, &err);
    }
    buf_drop(&text);
    buf_drop(&line);
}

static void connection_run(void *arg) {
    struct connection *c = arg;
    serve(c);
    // The agent sees the end now; the stream is closed when its slot is next taken, or at stop.
    platform_stream_shutdown(c->stream);
    platform_mutex_lock(&c->l->lock);
    c->done = true;
    platform_mutex_unlock(&c->l->lock);
}

// Joins and frees the connections that have ended. Called with the lock held.
static void reap(struct tmail_agent_listener *l) {
    for (size_t i = 0; i < SLOTS; i++) {
        struct connection *c = l->slots[i];
        if (c != nullptr && c->done) {
            platform_thread_join(c->thread);
            platform_stream_close(&c->stream);
            ALLOC_DROP(alloc_heap(), c, 1);
            l->slots[i] = nullptr;
        }
    }
}

static void accept_run(void *arg) {
    struct tmail_agent_listener *l = arg;
    for (;;) {
        struct platform_stream s;
        struct error err;
        if (platform_unix_accept(&l->socket, &s, &err) != status_ok) {
            // Out of files, say: not again at once.
            platform_mutex_lock(&l->lock);
            if (!l->stopping) {
                (void)platform_cond_wait_ms(&l->stopped, &l->lock, 100);
            }
            bool stopping = l->stopping;
            platform_mutex_unlock(&l->lock);
            if (stopping) {
                return;
            }
            continue;
        }
        if (!platform_unix_peer_is_me(s)) {
            platform_stream_close(&s);
            continue;
        }
        platform_mutex_lock(&l->lock);
        reap(l);
        size_t free_slot = SLOTS;
        for (size_t i = 0; i < SLOTS && free_slot == SLOTS; i++) {
            if (l->slots[i] == nullptr) {
                free_slot = i;
            }
        }
        if (l->stopping || free_slot == SLOTS) {
            platform_mutex_unlock(&l->lock);
            platform_stream_close(&s);
            continue;
        }
        struct connection *c = ALLOC_ZEROED(alloc_heap(), struct connection, 1);
        c->l = l;
        c->stream = s;
        if (platform_thread_start(connection_run, c, 0, "tuimail agent", &c->thread, &err) != status_ok) {
            platform_mutex_unlock(&l->lock);
            platform_stream_close(&c->stream);
            ALLOC_DROP(alloc_heap(), c, 1);
            continue;
        }
        l->slots[free_slot] = c;
        platform_mutex_unlock(&l->lock);
    }
}

// Whether something of this user's answers at path: a tuimail listening there.
static bool answers(str path) {
    struct platform_stream s;
    struct error err;
    if (platform_unix_connect(path, &s, &err) != status_ok) {
        return false;
    }
    bool mine = platform_unix_peer_is_me(s);
    platform_stream_close(&s);
    return mine;
}

// A listener at path, not yet listening.
static struct tmail_agent_listener *agent_listener_new(str path, struct tmail_agent_sink sink) {
    struct tmail_agent_listener *l = ALLOC_ZEROED(alloc_heap(), struct tmail_agent_listener, 1);
    buf_init(&l->path, alloc_heap());
    buf_put(&l->path, path);
    l->sink = sink;
    atomic_init(&l->socket.socket, -1);
    platform_mutex_init(&l->lock);
    platform_cond_init(&l->stopped);
    return l;
}

static void agent_listener_free(struct tmail_agent_listener *l) {
    platform_cond_finish(&l->stopped);
    platform_mutex_finish(&l->lock);
    buf_drop(&l->path);
    ALLOC_DROP(alloc_heap(), l, 1);
}

// Accepts on l's socket from a thread of its own; on a failure the socket is closed and l freed.
STATUS static enum status agent_accepting(struct tmail_agent_listener *l, struct tmail_err *err) {
    struct error e;
    if (platform_thread_start(accept_run, l, 0, "tuimail agents", &l->accept, &e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(other), &e);
        platform_unix_listener_close(&l->socket);
        agent_listener_free(l);
        return status_failed;
    }
    return status_ok;
}

enum status tmail_agent_listen(str path, struct tmail_agent_sink sink, struct tmail_agent_listener **out,
                               bool *held, struct tmail_err *err) {
    *out = nullptr;
    *held = false;
    // A socket left by a tuimail that's gone is removed; one another tuimail answers on is left to
    // it. Anything else there goes.
    if (platform_file_exists(path)) {
        if (answers(path)) {
            *held = true;
            tmail_fail(err, TMAIL_CLASS(other), "another tuimail is answering agents");
            return status_failed;
        }
        struct error e;
        if (platform_file_remove(path, &e) != status_ok) {
            tmail_fail_from(err, TMAIL_CLASS(other), &e);
            tmail_err_context(err, STR("cannot remove the old agent socket"));
            return status_failed;
        }
    }
    if (path.len >= MAX_SOCKET_PATH) {
        tmail_fail(err, TMAIL_CLASS(other), "the data folder's path is too long for agents to reach tuimail through it");
        return status_failed;
    }
    struct tmail_agent_listener *l = agent_listener_new(path, sink);
    struct error e;
    if (platform_unix_listen(path, &l->socket, &e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(other), &e);
        tmail_err_context(err, STR("cannot listen for agents"));
        agent_listener_free(l);
        return status_failed;
    }
#ifndef _WIN32
    (void)platform_file_chmod(path, 0600, &e);
#endif
    if (agent_accepting(l, err) != status_ok) {
        (void)platform_file_remove(path, &e);
        return status_failed;
    }
    *out = l;
    return status_ok;
}

enum status tmail_agent_adopt(str path, struct tmail_agent_sink sink, intptr_t socket,
                              struct tmail_agent_listener **out, struct tmail_err *err) {
    *out = nullptr;
    struct tmail_agent_listener *l = agent_listener_new(path, sink);
    atomic_store(&l->socket.socket, socket);
    if (agent_accepting(l, err) != status_ok) {
        return status_failed;
    }
    *out = l;
    return status_ok;
}

intptr_t tmail_agent_listener_socket(struct tmail_agent_listener *l) {
    return atomic_load(&l->socket.socket);
}

void tmail_agent_listener_stop(struct tmail_agent_listener *l) {
    if (l == nullptr) {
        return;
    }
    platform_mutex_lock(&l->lock);
    l->stopping = true;
    platform_cond_broadcast(&l->stopped);
    platform_mutex_unlock(&l->lock);
    platform_unix_listener_stop(&l->socket);
    platform_thread_join(l->accept);
    platform_unix_listener_close(&l->socket);
    // The connections end with it: each one's stream ended under it.
    platform_mutex_lock(&l->lock);
    for (size_t i = 0; i < SLOTS; i++) {
        if (l->slots[i] != nullptr && !l->slots[i]->done) {
            platform_stream_shutdown(l->slots[i]->stream);
        }
    }
    platform_mutex_unlock(&l->lock);
    for (size_t i = 0; i < SLOTS; i++) {
        struct connection *c = l->slots[i];
        if (c != nullptr) {
            platform_thread_join(c->thread);
            platform_stream_close(&c->stream);
            ALLOC_DROP(alloc_heap(), c, 1);
        }
    }
    // Unless another tuimail has put its own there since.
    if (!answers(buf_str(&l->path))) {
        struct error e;
        (void)platform_file_remove(buf_str(&l->path), &e);
    }
    agent_listener_free(l);
}

// --- Asking -----------------------------------------------------------------------------------------------

#define MAX_ASKS 64u

struct tmail_agent_asks {
    struct platform_mutex lock;
    bool stopped;
    struct platform_stream *streams[MAX_ASKS];
};

struct tmail_agent_asks *tmail_agent_asks_new(void) {
    struct tmail_agent_asks *a = ALLOC_ZEROED(alloc_heap(), struct tmail_agent_asks, 1);
    platform_mutex_init(&a->lock);
    return a;
}

void tmail_agent_asks_stop(struct tmail_agent_asks *a) {
    platform_mutex_lock(&a->lock);
    a->stopped = true;
    for (size_t i = 0; i < MAX_ASKS; i++) {
        if (a->streams[i] != nullptr) {
            platform_stream_shutdown(*a->streams[i]);
        }
    }
    platform_mutex_unlock(&a->lock);
}

void tmail_agent_asks_free(struct tmail_agent_asks *a) {
    if (a == nullptr) {
        return;
    }
    platform_mutex_finish(&a->lock);
    ALLOC_DROP(alloc_heap(), a, 1);
}

// Puts s among the asks under way: false when they've been stopped (or there's no room).
static bool asks_add(struct tmail_agent_asks *a, struct platform_stream *s) {
    if (a == nullptr) {
        return true;
    }
    platform_mutex_lock(&a->lock);
    bool added = false;
    for (size_t i = 0; i < MAX_ASKS && !a->stopped && !added; i++) {
        if (a->streams[i] == nullptr) {
            a->streams[i] = s;
            added = true;
        }
    }
    platform_mutex_unlock(&a->lock);
    return added;
}

static void asks_remove(struct tmail_agent_asks *a, struct platform_stream *s) {
    if (a == nullptr) {
        return;
    }
    platform_mutex_lock(&a->lock);
    for (size_t i = 0; i < MAX_ASKS; i++) {
        if (a->streams[i] == s) {
            a->streams[i] = nullptr;
        }
    }
    platform_mutex_unlock(&a->lock);
}

static void not_listening(struct tmail_err *err) {
    tmail_fail(err, tmail_class_word(tmail_class_agent, STR("not-listening")), TMAIL_AGENT_NOT_LISTENING);
}

// The answer's line, as the Rust's Wire: {"ok": value} or {"error": why}, and nothing else.
STATUS static enum status read_wire(str line, bool *ok, struct buf *answer) {
    yyjson_doc *doc = yyjson_read(line.ptr, line.len, 0);
    if (doc == nullptr) {
        return status_failed;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    enum status s = status_failed;
    if (yyjson_is_obj(root) && yyjson_obj_size(root) == 1) {
        yyjson_val *value = yyjson_obj_get(root, "ok");
        yyjson_val *error = yyjson_obj_get(root, "error");
        if (value != nullptr) {
            if (json_write(value, (str){0}, decl_json_compact, answer)) {
                *ok = true;
                s = status_ok;
            }
        } else if (yyjson_is_str(error)) {
            buf_put(answer, (str){.ptr = yyjson_get_str(error), .len = yyjson_get_len(error)});
            *ok = false;
            s = status_ok;
        }
    }
    yyjson_doc_free(doc);
    return s;
}

enum status tmail_agent_ask(str path, const struct tmail_agent_request *request, uint64_t within_ms,
                            struct tmail_agent_asks *asks, bool *ok, struct buf *answer, struct tmail_err *err) {
    *ok = false;
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_agent_request_write(request, &out);
    if (out.len >= TMAIL_AGENT_MAX_REQUEST) {
        buf_drop(&out);
        tmail_fail(err, tmail_class_word(tmail_class_agent, STR("too-long")), "the request is too long");
        return status_failed;
    }
    buf_put(&out, STR("\n"));
    if (!platform_file_exists(path)) {
        buf_drop(&out);
        not_listening(err);
        return status_failed;
    }
    struct platform_stream s;
    struct error e;
    if (platform_unix_connect(path, &s, &e) != status_ok) {
        buf_drop(&out);
        tmail_fail(err, tmail_class_word(tmail_class_io, STR("Other")), TMAIL_AGENT_NOT_LISTENING);
        return status_failed;
    }
    if (!platform_unix_peer_is_me(s)) {
        platform_stream_close(&s);
        buf_drop(&out);
        tmail_fail(err, tmail_class_word(tmail_class_agent, STR("not-yours")),
                   "what answers at tuimail's socket isn't yours: not asked");
        return status_failed;
    }
    if (!asks_add(asks, &s)) {
        platform_stream_close(&s);
        buf_drop(&out);
        not_listening(err);
        return status_failed;
    }
    enum status st = status_failed;
    size_t sent = 0;
    enum platform_stream_failure why;
    struct buf line;
    buf_init(&line, alloc_heap());
    uint64_t started = platform_timer_ms();
    if (platform_stream_write_within(s, buf_str(&out), within_ms, &sent, &why, &e) != status_ok) {
        tmail_fail(err, tmail_class_word(tmail_class_io, why == platform_stream_dropped ? STR("ConnectionReset") : STR("Other")),
                   TMAIL_AGENT_NOT_LISTENING);
    } else {
        uint64_t spent = platform_timer_ms() - started;
        uint64_t left = spent < within_ms ? within_ms - spent : 1;
        if (!read_line(s, (size_t)TMAIL_AGENT_MAX_ANSWER + 2, left, &line)) {
            if (platform_timer_ms() - started >= within_ms) {
                tmail_fail(err, TMAIL_CLASS(timeout), "tuimail didn't answer in time");
            } else {
                tmail_fail(err, TMAIL_CLASS(connection_lost), "tuimail didn't answer in time");
            }
        } else if (line.len == 0) {
            // Taken and closed without a word: a tuimail that stopped listening as the agent came.
            not_listening(err);
        } else if (read_wire(buf_str(&line), ok, answer) != status_ok) {
            tmail_fail(err, TMAIL_CLASS(protocol), "tuimail's answer didn't read");
        } else {
            st = status_ok;
        }
    }
    asks_remove(asks, &s);
    platform_stream_close(&s);
    buf_drop(&line);
    buf_drop(&out);
    return st;
}
