// What the app answers AI agents (app.rs's App: listen_for_agents, agents_allowed, on_agent and the
// reads: agent_accounts, agent_folders, agent_search, agent_changes, fetch_older_for_agent).
// Answers are JSON as serde_json writes the Rust's json! values: an object's keys sorted (no
// preserve_order), nulls kept.
//
// Chunk 11a (ORD-456): the reads; 11b (ORD-460): the changes (agent_plan, agent_apply, the
// questions); 11c (ORD-469): reading a message (agent_read, agent_download) and the session's
// archive; 11d (ORD-477): unsubscribing (agent_unsubscribe). Saving an attachment comes with the
// attachments picker's saving, and until then is refused as tuimail not doing it yet.
#include "app.h"

#include <platform/core.h>
#include <platform/system.h>
#include <stdio.h>
#include <stdlib.h>

// --- Small things ----------------------------------------------------------------------------------

// A string as Rust's {:?} writes it: quoted, with \\, \", \t, \r, \n, \0 and other control
// characters escaped. Appended.
static void agents_debug_quoted(str s, struct buf *out) {
    buf_put_byte(out, '"');
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        switch (c) {
        case '"':
            buf_put(out, STR("\\\""));
            break;
        case '\\':
            buf_put(out, STR("\\\\"));
            break;
        case '\t':
            buf_put(out, STR("\\t"));
            break;
        case '\r':
            buf_put(out, STR("\\r"));
            break;
        case '\n':
            buf_put(out, STR("\\n"));
            break;
        case 0:
            buf_put(out, STR("\\0"));
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                buf_format(out, "\\u{%x}", (unsigned)c);
            } else {
                buf_put(out, str_slice(s, i, 1));
            }
            break;
        }
    }
    buf_put_byte(out, '"');
}

static bool agents_ascii_eq_ignore_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        unsigned char x = (unsigned char)a.ptr[i];
        unsigned char y = (unsigned char)b.ptr[i];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x - 'A' + 'a');
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y - 'A' + 'a');
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

// The date an agent is told: Unix seconds as the local time with its offset, as chrono's
// to_rfc3339 writes it ("2026-11-26T10:30:43-08:00"); null for none (0 or before).
static void agents_date(struct decl_json_writer *w, int64_t t) {
    if (t <= 0) {
        decl_json_null(w);
        return;
    }
    int32_t offset = platform_utc_offset(t);
    int64_t local = t + offset;
    int64_t days = local / 86400;
    int64_t secs = local - days * 86400;
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int day = (int)(doy - (153 * mp + 2) / 5 + 1);
    int month = (int)(mp < 10 ? mp + 3 : mp - 9);
    int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    int32_t off = offset < 0 ? -offset : offset;
    char text[48];
    int n = snprintf(text, sizeof text, "%04lld-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", (long long)year, month, day,
                     (int)(secs / 3600), (int)(secs % 3600 / 60), (int)(secs % 60), offset < 0 ? '-' : '+',
                     (int)(off / 3600), (int)(off % 3600 / 60));
    decl_json_string(w, (str){text, n > 0 ? (size_t)n : 0});
}

static void agents_answer(struct tmail_agent_reply *reply, bool ok, const struct buf *text) {
    if (ok) {
        tmail_agent_answer_ok(reply, buf_str(text));
    } else {
        tmail_agent_answer_error(reply, buf_str(text));
    }
}

// A notification from agent who, "AI agent {who}" so it can't pass for a sender's mail: what it did
// or asks, said then text.
static void agents_note(struct tmail_app *app, str who, str said, str text) {
    struct buf from;
    buf_init(&from, app->a);
    buf_put(&from, STR("AI agent "));
    buf_put(&from, who);
    struct buf subject;
    buf_init(&subject, app->a);
    buf_put(&subject, said);
    buf_put(&subject, text);
    tmail_notifier_add(&app->notifier, STR(""), buf_str(&from), buf_str(&subject));
    buf_drop(&subject);
    buf_drop(&from);
}

// --- Listening ---------------------------------------------------------------------------------------

static void agents_sink(void *self, struct tmail_agent_request *request, struct tmail_agent_reply *reply) {
    struct platform_queue *q = self;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_agent);
    e->request = *request;
    *request = (struct tmail_agent_request){0};
    e->reply = reply;
    tmail_app_post(q, e);
}

void tmail_app_listen_for_agents(struct tmail_app *app) {
    bool wanted = app->settings.agents && app->has_data_dir;
    // The one the tuimail before a release listened on, handed across (saved.c, ORD-728).
    intptr_t taken = tmail_saved_agents_taken(app);
    if (taken != -1 && !(wanted && app->agents == nullptr)) {
        platform_handle_close((struct platform_handle){platform_handle_socket, taken});
        taken = -1;
    }
    if (wanted && app->agents == nullptr) {
        struct buf socket;
        buf_init(&socket, app->a);
        tmail_agent_socket(buf_str(&app->data_dir), app->demo, &socket);
        bool held = false;
        struct tmail_err err;
        struct tmail_agent_listener *l = nullptr;
        struct tmail_agent_sink sink = {.self = app->events, .ask = agents_sink};
        enum status listening = taken != -1 ? tmail_agent_adopt(buf_str(&socket), sink, taken, &l, &err)
                                            : tmail_agent_listen(buf_str(&socket), sink, &l, &held, &err);
        if (listening == status_ok) {
            app->agents = l;
            app->agents_failed = false;
        } else {
            // Said once, until it works. Not as the Rust (ORD-362): one held by another tuimail
            // isn't waited for (agent::holder_ended); it's tried again when the setting is
            // turned on again, as anything else is.
            if (!app->agents_failed) {
                tmail_log_failed(STR("listening for agents"), TMAIL_NO_ACCOUNT, err.class);
                str why = tmail_err_text(&err);
                tmail_app_errorf(app, "AI agents: %.*s", (int)why.len, why.ptr);
            }
            app->agents_failed = true;
        }
        buf_drop(&socket);
    } else if (!wanted && app->agents == nullptr) {
        app->agents_failed = false;
    } else if (!wanted) {
        tmail_agent_listener_stop(app->agents);
        app->agents = nullptr;
        // What agents wait for is refused, as calls are.
        str off = STR("The user turned AI agents off");
        for (size_t k = 0; k < app->agent_asks.len; k++) {
            tmail_agent_answer_error(app->agent_asks.items[k].reply, off);
            tmail_app_question_drop(&app->agent_asks.items[k]);
        }
        app->agent_asks.len = 0;
        for (size_t k = 0; k < app->agent_reads.len; k++) {
            tmail_agent_answer_error(app->agent_reads.items[k].reply, off);
            tmail_agent_reply_unref(app->agent_reads.items[k].reply);
            buf_drop(&app->agent_reads.items[k].key.folder);
        }
        app->agent_reads.len = 0;
        // What's on its way still happens; the agent isn't told.
        for (size_t k = 0; k < app->agent_unsubscribes.len; k++) {
            tmail_agent_answer_error(app->agent_unsubscribes.items[k].reply, off);
            tmail_app_unsubscribe_drop(&app->agent_unsubscribes.items[k]);
        }
        app->agent_unsubscribes.len = 0;
        if (app->confirm != nullptr && app->confirm->kind == tmail_confirm_agent) {
            tmail_app_confirm_close(app);
        }
    }
}

bool tmail_app_agents_allowed(struct tmail_app *app) {
    if (app->has_data_dir) {
        struct buf path;
        buf_init(&path, app->a);
        tmail_settings_path(buf_str(&app->data_dir), &path);
        struct tmail_settings on_disk;
        struct tmail_bufs unknown = {0};
        struct error e;
        if (tmail_settings_load_checked(buf_str(&path), &on_disk, &unknown, app->a, &e) == status_ok) {
            if (!on_disk.agents) {
                app->settings.agents = false;
            }
            decl_drop(&tmail_settings_decl, &on_disk);
            tmail_bufs_drop(&unknown);
        }
        buf_drop(&path);
    }
    return app->settings.agents && app->agents != nullptr;
}

// --- Naming what agents name --------------------------------------------------------------------------

bool tmail_app_foreign(const struct tmail_app *app, size_t i, str folder) {
    if (i >= app->accounts.len) {
        return false;
    }
    const struct tmail_folders *folders = &app->accounts.items[i].folders;
    for (size_t k = 0; k < folders->len; k++) {
        const struct tmail_folder *f = &folders->items[k];
        if (str_eq(buf_str(&f->name), folder)) {
            str delimiter = buf_str(&f->delimiter);
            return tmail_imap_foreign(buf_str(&f->shown), f->has_delimiter ? &delimiter : nullptr);
        }
    }
    return false;
}

static const struct tmail_folder *agents_folder_named(const struct tmail_app_account *acc, str name) {
    for (size_t k = 0; k < acc->folders.len; k++) {
        if (str_eq(buf_str(&acc->folders.items[k].name), name)) {
            return &acc->folders.items[k];
        }
    }
    return nullptr;
}

bool tmail_app_agent_key(struct tmail_app *app, str id, struct tmail_key *out) {
    struct buf account;
    struct buf folder;
    buf_init(&account, app->a);
    buf_init(&folder, app->a);
    uint32_t uidvalidity = 0;
    uint32_t uid = 0;
    size_t i = 0;
    bool ok = tmail_agent_unhandle(id, &account, &folder, &uidvalidity, &uid) &&
              tmail_app_account_index(app, buf_str(&account), &i) &&
              agents_folder_named(&app->accounts.items[i], buf_str(&folder)) != nullptr &&
              tmail_app_uidvalidity(app, i, buf_str(&folder)) == uidvalidity &&
              !tmail_app_foreign(app, i, buf_str(&folder));
    if (ok) {
        struct tmail_message m;
        bool found = false;
        struct tmail_err err;
        ok = tmail_store_message(&app->store, buf_str(&account), buf_str(&folder), uid, &m, &found, app->a, &err) ==
                 status_ok &&
             found;
        if (found) {
            tmail_message_drop(&m);
        }
    }
    if (ok) {
        out->account = i;
        buf_init(&out->folder, app->a);
        buf_put(&out->folder, buf_str(&folder));
        out->uid = uid;
    }
    buf_drop(&account);
    buf_drop(&folder);
    return ok;
}

void tmail_app_agent_id(struct tmail_app *app, size_t i, str folder, uint32_t uid, struct buf *out) {
    tmail_agent_handle(buf_str(&app->accounts.items[i].id), folder, tmail_app_uidvalidity(app, i, folder), uid, out);
}

bool tmail_app_agent_account(const struct tmail_app *app, str name, size_t *out, struct buf *why) {
    name = tmail_trim(name);
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        struct buf shown;
        buf_init(&shown, app->a);
        tmail_account_shown_name(&acc->account, &shown);
        bool is = agents_ascii_eq_ignore_case(buf_str(&acc->id), name) ||
                  agents_ascii_eq_ignore_case(buf_str(&shown), name);
        buf_drop(&shown);
        if (is) {
            *out = i;
            return true;
        }
    }
    buf_put(why, STR("There's no account "));
    agents_debug_quoted(name, why);
    buf_put(why, STR(": see list_accounts"));
    return false;
}

bool tmail_app_agent_folder(const struct tmail_app *app, size_t i, str name, struct buf *out, struct buf *why) {
    const struct tmail_app_account *acc = &app->accounts.items[i];
    name = tmail_trim(name);
    enum tmail_folder_role role = tmail_folder_none;
    if (agents_ascii_eq_ignore_case(name, STR("junk")) || agents_ascii_eq_ignore_case(name, STR("spam"))) {
        role = tmail_folder_junk;
    } else {
        static const enum tmail_folder_role named[] = {tmail_folder_inbox,  tmail_folder_archive, tmail_folder_sent,
                                                       tmail_folder_drafts, tmail_folder_trash};
        for (size_t k = 0; k < sizeof named / sizeof named[0]; k++) {
            if (agents_ascii_eq_ignore_case(name, tmail_folder_role_name(named[k]))) {
                role = named[k];
            }
        }
    }
    const struct tmail_folder *f = nullptr;
    if (role != tmail_folder_none) {
        f = tmail_app_folder_for(acc, role);
        // Gmail archives to All Mail.
        if (f == nullptr && role == tmail_folder_archive) {
            f = tmail_app_folder_for(acc, tmail_folder_all);
        }
    }
    if (f == nullptr) {
        f = agents_folder_named(acc, name);
    }
    for (size_t k = 0; f == nullptr && k < acc->folders.len; k++) {
        // As Rust's eq_ignore_ascii_case: ASCII letters only.
        if (agents_ascii_eq_ignore_case(buf_str(&acc->folders.items[k].shown), name)) {
            f = &acc->folders.items[k];
        }
    }
    // The user's own: not another user's, a shared or a public one.
    if (f != nullptr) {
        str delimiter = buf_str(&f->delimiter);
        if (!f->selectable || tmail_imap_foreign(buf_str(&f->shown), f->has_delimiter ? &delimiter : nullptr)) {
            f = nullptr;
        }
    }
    if (f == nullptr) {
        tmail_account_shown_name(&acc->account, why);
        buf_put(why, STR(" has no folder "));
        agents_debug_quoted(name, why);
        buf_put(why, STR(": see list_folders"));
        return false;
    }
    buf_put(out, buf_str(&f->name));
    return true;
}

// --- The reads --------------------------------------------------------------------------------------

static void agents_accounts(struct tmail_app *app, struct buf *out) {
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_array_begin(&w);
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        struct buf shown;
        buf_init(&shown, app->a);
        tmail_account_shown_name(&acc->account, &shown);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("account"));
        decl_json_string(&w, buf_str(&shown));
        decl_json_key(&w, STR("address"));
        decl_json_string(&w, buf_str(&acc->id));
        decl_json_key(&w, STR("kind"));
        decl_json_string(&w, STR("imap"));
        decl_json_key(&w, STR("online"));
        decl_json_bool(&w, acc->state.kind == tmail_state_online);
        decl_json_object_end(&w);
        buf_drop(&shown);
    }
    decl_json_array_end(&w);
}

static bool agents_folders(struct tmail_app *app, str account, struct buf *out) {
    size_t i = 0;
    if (!tmail_app_agent_account(app, account, &i, out)) {
        return false;
    }
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_array_begin(&w);
    const struct tmail_folders *folders = &app->accounts.items[i].folders;
    for (size_t k = 0; k < folders->len; k++) {
        const struct tmail_folder *f = &folders->items[k];
        str delimiter = buf_str(&f->delimiter);
        if (!f->selectable || tmail_imap_foreign(buf_str(&f->shown), f->has_delimiter ? &delimiter : nullptr)) {
            continue;
        }
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("folder"));
        decl_json_string(&w, buf_str(&f->name));
        decl_json_key(&w, STR("name"));
        decl_json_string(&w, buf_str(&f->shown));
        decl_json_key(&w, STR("role"));
        if (f->role == tmail_folder_none) {
            decl_json_null(&w);
        } else {
            decl_json_string(&w, tmail_folder_role_name(f->role));
        }
        decl_json_key(&w, STR("total"));
        decl_json_u64(&w, f->total);
        decl_json_key(&w, STR("unread"));
        decl_json_u64(&w, f->unread);
        decl_json_object_end(&w);
    }
    decl_json_array_end(&w);
    return true;
}

// A message found, with where it sorts.
struct agents_found {
    size_t account;
    struct tmail_message m;
};

// The order answers are in, and so where one ended: newest first, then by account, folder and UID
// (the highest first), so no two messages tie.
static int agents_place_cmp(int64_t date_a, str account_a, str folder_a, uint32_t uid_a, int64_t date_b,
                            str account_b, str folder_b, uint32_t uid_b) {
    if (date_a != date_b) {
        return date_a > date_b ? -1 : 1;
    }
    int c = str_compare(account_a, account_b);
    if (c != 0) {
        return c < 0 ? -1 : 1;
    }
    c = str_compare(folder_a, folder_b);
    if (c != 0) {
        return c < 0 ? -1 : 1;
    }
    if (uid_a != uid_b) {
        return uid_a > uid_b ? -1 : 1;
    }
    return 0;
}

static struct tmail_app *agents_sorting;

static int agents_found_cmp(const void *x, const void *y) {
    const struct agents_found *a = x;
    const struct agents_found *b = y;
    struct tmail_app *app = agents_sorting;
    return agents_place_cmp(a->m.summary.date, buf_str(&app->accounts.items[a->account].id), buf_str(&a->m.folder),
                            a->m.uid, b->m.summary.date, buf_str(&app->accounts.items[b->account].id),
                            buf_str(&b->m.folder), b->m.uid);
}

bool tmail_app_fetch_older_for_agent(struct tmail_app *app, const struct tmail_keys *folders) {
    bool older = false;
    for (size_t n = 0; n < folders->len; n++) {
        size_t i = folders->items[n].account;
        str folder = buf_str(&folders->items[n].folder);
        struct tmail_app_account *acc = &app->accounts.items[i];
        struct tmail_known known = {0};
        struct tmail_err err;
        if (tmail_store_known(&app->store, buf_str(&acc->id), folder, &known, &err) != status_ok) {
            known = (struct tmail_known){0};
        }
        // Never opened here: its mail comes as it would when opened.
        if (known.high == 0 && !app->demo) {
            older = true;
            if (!tmail_bufs_has(&acc->syncing, folder)) {
                tmail_app_sync_folder(app, i, folder);
            }
            continue;
        }
        if (known.high == 0 || known.low <= 1) {
            continue;
        }
        older = true;
        if (!tmail_bufs_has(&acc->older_asked, folder)) {
            tmail_bufs_push(&acc->older_asked, folder, app->a);
            struct tmail_request r;
            tmail_request_init(&r, tmail_request_older, app->a);
            buf_put(&r.folder, folder);
            r.below = known.low;
            r.count = tmail_settings_fetch_count(&app->settings);
            tmail_app_send(app, i, &r);
        }
    }
    return older;
}

static void agents_message(struct tmail_app *app, struct decl_json_writer *w, const struct agents_found *f) {
    const struct tmail_message *m = &f->m;
    str folder = buf_str(&m->folder);
    struct buf text;
    buf_init(&text, app->a);
    decl_json_object_begin(w);
    decl_json_key(w, STR("account"));
    tmail_account_shown_name(&app->accounts.items[f->account].account, &text);
    decl_json_string(w, buf_str(&text));
    decl_json_key(w, STR("attachments"));
    decl_json_bool(w, m->summary.attachments);
    decl_json_key(w, STR("date"));
    agents_date(w, m->summary.date);
    decl_json_key(w, STR("folder"));
    buf_clear(&text);
    tmail_app_folder_name(app, f->account, folder, &text);
    decl_json_string(w, buf_str(&text));
    // Written by senders.
    decl_json_key(w, STR("from"));
    buf_clear(&text);
    tmail_addr_display(&m->summary.from, &text);
    decl_json_string(w, buf_str(&text));
    decl_json_key(w, STR("id"));
    buf_clear(&text);
    tmail_app_agent_id(app, f->account, folder, m->uid, &text);
    decl_json_string(w, buf_str(&text));
    decl_json_key(w, STR("preview"));
    decl_json_string(w, buf_str(&m->preview));
    decl_json_key(w, STR("starred"));
    decl_json_bool(w, m->flags.flagged);
    decl_json_key(w, STR("subject"));
    decl_json_string(w, buf_str(&m->summary.subject));
    decl_json_key(w, STR("tags"));
    decl_json_array_begin(w);
    for (size_t t = 0; t < m->flags.tags.len; t++) {
        decl_json_string(w, buf_str(&m->flags.tags.items[t]));
    }
    decl_json_array_end(w);
    decl_json_key(w, STR("unread"));
    decl_json_bool(w, !m->flags.seen);
    decl_json_object_end(w);
    buf_drop(&text);
}

static bool agents_search(struct tmail_app *app, const struct tmail_agent_search_args *args, struct buf *out) {
    size_t limit = args->limit.some ? args->limit.value : 20;
    limit = limit < 1 ? 1 : limit > TMAIL_AGENT_MAX_RESULTS ? TMAIL_AGENT_MAX_RESULTS : limit;
    size_t only = 0;
    if (args->account.some && !tmail_app_agent_account(app, buf_str(&args->account.value), &only, out)) {
        return false;
    }
    str query = args->query.some ? tmail_trim(buf_str(&args->query.value)) : STR("");
    bool has_query = query.len > 0;
    bool has_after = false;
    int64_t after_date = 0;
    struct buf after_account;
    struct buf after_folder;
    buf_init(&after_account, app->a);
    buf_init(&after_folder, app->a);
    uint32_t after_uid = 0;
    if (args->next.some) {
        if (!tmail_agent_unplace(buf_str(&args->next.value), &after_date, &after_account, &after_folder,
                                 &after_uid)) {
            buf_drop(&after_account);
            buf_drop(&after_folder);
            buf_put(out, STR("That `next` isn't one search_messages gave: search again without it."));
            return false;
        }
        has_after = true;
    }
    struct tmail_narrow narrow = {
        .until = after_date,
        .has_until = has_after,
        .unread_only = args->unread_only,
        .starred_only = args->starred_only,
    };
    struct agents_found *found = nullptr;
    size_t n_found = 0;
    size_t cap_found = 0;
    // The folders searched one by one, which can go further back.
    struct tmail_keys scoped = {.a = app->a};
    bool ok = true;
    size_t first = args->account.some ? only : 0;
    size_t end = args->account.some ? only + 1 : app->accounts.len;
    for (size_t i = first; i < end && ok; i++) {
        struct buf folder;
        buf_init(&folder, app->a);
        bool has_folder = false;
        if (args->folder.some) {
            struct buf why;
            buf_init(&why, app->a);
            if (tmail_app_agent_folder(app, i, buf_str(&args->folder.value), &folder, &why)) {
                has_folder = true;
            } else if (!args->account.some) {
                // Every account was asked: one without it has none.
                buf_drop(&why);
                buf_drop(&folder);
                continue;
            } else {
                buf_put(out, buf_str(&why));
                buf_drop(&why);
                buf_drop(&folder);
                ok = false;
                break;
            }
            buf_drop(&why);
        }
        const struct tmail_app_account *acc = &app->accounts.items[i];
        if (!has_query && !has_folder) {
            buf_put(&folder, tmail_app_inbox(acc));
            has_folder = true;
        }
        if (has_folder) {
            struct tmail_key *k = DECL_PUSH(scoped, app->a);
            k->account = i;
            buf_init(&k->folder, app->a);
            buf_put(&k->folder, buf_str(&folder));
            k->uid = 0;
        }
        str in = buf_str(&folder);
        struct tmail_messages messages = {0};
        struct tmail_err err;
        if (tmail_store_find(&app->store, buf_str(&acc->id), has_folder ? &in : nullptr, has_query ? &query : nullptr,
                             narrow, 500, &messages, app->a, &err) == status_ok) {
            for (size_t k = 0; k < messages.len; k++) {
                struct tmail_message *m = &messages.items[k];
                bool keep = !tmail_app_foreign(app, i, buf_str(&m->folder)) &&
                            (!has_after ||
                             agents_place_cmp(m->summary.date, buf_str(&acc->id), buf_str(&m->folder), m->uid,
                                              after_date, buf_str(&after_account), buf_str(&after_folder),
                                              after_uid) > 0);
                if (!keep) {
                    tmail_message_drop(m);
                    continue;
                }
                if (n_found == cap_found) {
                    size_t grown = cap_found == 0 ? 64 : cap_found * 2;
                    found = found == nullptr ? ALLOC(app->a, struct agents_found, grown)
                                             : ALLOC_RESIZE(app->a, found, cap_found, grown);
                    cap_found = grown;
                }
                found[n_found++] = (struct agents_found){.account = i, .m = *m};
            }
            ALLOC_DROP(messages.a, messages.items, messages.cap);
        }
        buf_drop(&folder);
    }
    buf_drop(&after_account);
    buf_drop(&after_folder);
    if (ok) {
        agents_sorting = app;
        if (n_found > 1) {
            qsort(found, n_found, sizeof found[0], agents_found_cmp);
        }
        agents_sorting = nullptr;
        bool more = n_found > limit;
        size_t shown = more ? limit : n_found;
        struct decl_json_writer w;
        decl_json_writer_init(&w, out, decl_json_compact);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("messages"));
        decl_json_array_begin(&w);
        for (size_t k = 0; k < shown; k++) {
            agents_message(app, &w, &found[k]);
        }
        decl_json_array_end(&w);
        decl_json_key(&w, STR("more"));
        decl_json_bool(&w, more);
        decl_json_key(&w, STR("next"));
        if (more && shown > 0) {
            const struct agents_found *last = &found[shown - 1];
            struct buf next;
            buf_init(&next, app->a);
            tmail_agent_place(last->m.summary.date, buf_str(&app->accounts.items[last->account].id),
                              buf_str(&last->m.folder), last->m.uid, &next);
            decl_json_string(&w, buf_str(&next));
            buf_drop(&next);
        } else {
            decl_json_null(&w);
        }
        decl_json_key(&w, STR("note"));
        decl_json_string(&w, STR("Searched what tuimail keeps on this computer: each folder's newest mail, and what "
                                 "was opened or searched there. Everything here is written by senders."));
        // Past the end of what's kept here: the server's older mail comes next, as scrolling to
        // the end of the list would fetch it.
        bool older = !more && tmail_app_fetch_older_for_agent(app, &scoped);
        decl_json_key(&w, STR("older"));
        if (older) {
            decl_json_string(&w, STR("tuimail is fetching this folder's older mail from the server: search again the "
                                     "same way in a few seconds for it"));
        } else {
            decl_json_null(&w);
        }
        decl_json_object_end(&w);
    }
    for (size_t k = 0; k < n_found; k++) {
        tmail_message_drop(&found[k].m);
    }
    if (found != nullptr) {
        ALLOC_DROP(app->a, found, cap_found);
    }
    tmail_keys_drop(&scoped);
    return ok;
}

static void agents_changes(struct tmail_app *app, const struct tmail_agent_changes_args *args, struct buf *out) {
    size_t limit = args->limit.some ? args->limit.value : 20;
    limit = limit < 1 ? 1 : limit > 100 ? 100 : limit;
    struct tmail_changes changes = {0};
    struct tmail_err err;
    if (tmail_store_changes(&app->store, limit, &changes, app->a, &err) != status_ok) {
        tmail_changes_drop(&changes);
        changes = (struct tmail_changes){0};
    }
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_array_begin(&w);
    struct buf text;
    buf_init(&text, app->a);
    for (size_t k = 0; k < changes.len; k++) {
        const struct tmail_change *c = &changes.items[k];
        bool by_agent = c->who.len > 0;
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("at"));
        agents_date(&w, c->at);
        decl_json_key(&w, STR("by_agent"));
        decl_json_bool(&w, by_agent);
        decl_json_key(&w, STR("change"));
        decl_json_i64(&w, c->id);
        decl_json_key(&w, STR("undone"));
        decl_json_bool(&w, c->undone);
        decl_json_key(&w, STR("what"));
        buf_clear(&text);
        tmail_app_describe(app, c, &text);
        decl_json_string(&w, buf_str(&text));
        decl_json_key(&w, STR("who"));
        buf_clear(&text);
        if (by_agent) {
            buf_put(&text, STR("AI agent "));
            buf_put(&text, buf_str(&c->who));
        } else {
            buf_put(&text, STR("the user"));
        }
        decl_json_string(&w, buf_str(&text));
        decl_json_object_end(&w);
    }
    decl_json_array_end(&w);
    buf_drop(&text);
    tmail_changes_drop(&changes);
}

// --- Reading a message, and the archive --------------------------------------------------------------

// Said where there's no archive to search: tuimail here doesn't go through its session. (The Rust's
// has a run of spaces in the middle, from a wrapped line: one here, ORD-362.)
#define AGENTS_NO_ARCHIVE "The archive is the session's, and this tuimail doesn't go through it (the session setting)"

static size_t agents_chars(str text) {
    size_t n = 0;
    for (size_t k = 0; k < text.len; k++) {
        n += ((unsigned char)text.ptr[k] & 0xC0) != 0x80;
    }
    return n;
}

static size_t agents_max_chars(const struct tmail_agent_read_args *args) {
    size_t max = args->max_chars.some ? args->max_chars.value : TMAIL_AGENT_TEXT_CHARS;
    return max < 200 ? 200 : max > TMAIL_AGENT_MAX_TEXT_CHARS ? TMAIL_AGENT_MAX_TEXT_CHARS : max;
}

static void agents_addresses(struct decl_json_writer *w, const struct tmail_addrs *list, struct buf *scratch) {
    decl_json_array_begin(w);
    for (size_t k = 0; k < list->len; k++) {
        buf_clear(scratch);
        tmail_addr_display(&list->items[k], scratch);
        decl_json_string(w, buf_str(scratch));
    }
    decl_json_array_end(w);
}

// A message read for an agent, made on a thread of its own from a copy of the bytes (mail.rs's
// in_background: laying out HTML), which answers the reply itself.
struct agents_read_job {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_agent_reply *reply;
    size_t max;
    struct buf raw;
    // To save attachment index into dir (save_for_agent) rather than lay the message out, for who.
    size_t index;
    struct buf dir;
    struct buf who;
    // The archive's: read through the link first (link, number, a reference of the job's: the app
    // lets go of its own when it ends, maybe before the job does), dated by its own head.
    struct tmail_session_link *link;
    int64_t number;
    // What the app knows of it (here: account and the rest; the archive's: id alone).
    struct buf id;
    bool archived;
    bool save;
    struct buf account;
    struct buf folder;
    bool has_message; // the cache has its summary: date, tags, unread, starred
    int64_t date;
    struct tmail_bufs tags;
    bool unread;
    bool starred;
};

static struct agents_read_job *agents_read_job_new(struct tmail_app *app, struct tmail_agent_reply *reply,
                                                   size_t max) {
    struct allocator *a = alloc_heap();
    struct agents_read_job *j = ALLOC_ZEROED(a, struct agents_read_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->reply = reply;
    j->max = max;
    buf_init(&j->raw, a);
    buf_init(&j->dir, a);
    buf_init(&j->who, a);
    buf_init(&j->id, a);
    buf_init(&j->account, a);
    buf_init(&j->folder, a);
    j->tags = (struct tmail_bufs){.a = a};
    return j;
}

static void agents_read_job_free(struct agents_read_job *j) {
    platform_queue_unref(j->q);
    if (j->link != nullptr) {
        tmail_session_link_unref(j->link);
    }
    if (j->reply != nullptr) {
        tmail_agent_reply_unref(j->reply);
    }
    buf_drop(&j->raw);
    buf_drop(&j->dir);
    buf_drop(&j->who);
    buf_drop(&j->id);
    buf_drop(&j->account);
    buf_drop(&j->folder);
    tmail_bufs_drop(&j->tags);
    ALLOC_DROP(alloc_heap(), j, 1);
}

// agent_text: the message's header with who it's from and to, its subject, attachments and text,
// links in full; keys sorted, as serde_json writes them. False (out: why) when it can't be read.
static bool agents_text(const struct agents_read_job *j, struct buf *out) {
    struct allocator *a = alloc_heap();
    struct tmail_parsed parsed;
    if (!tmail_parse(buf_str(&j->raw), &parsed, a)) {
        tmail_parsed_drop(&parsed);
        buf_put(out, STR("This message couldn't be read"));
        return false;
    }
    struct buf text;
    buf_init(&text, a);
    tmail_plain_text(&parsed, &text);
    bool cut = agents_chars(buf_str(&text)) > j->max;
    int64_t date = j->date;
    bool has_date = !j->archived && j->has_message;
    if (j->archived) {
        struct tmail_summary summary;
        tmail_summarize(buf_str(&j->raw), &summary, a);
        date = summary.date;
        has_date = true;
        tmail_summary_drop(&summary);
    }
    struct buf scratch;
    buf_init(&scratch, a);
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    if (!j->archived) {
        decl_json_key(&w, STR("account"));
        decl_json_string(&w, buf_str(&j->account));
    }
    decl_json_key(&w, STR("attachments"));
    decl_json_array_begin(&w);
    for (size_t k = 0; k < parsed.attachments.len; k++) {
        const struct tmail_attachment *at = &parsed.attachments.items[k];
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("index"));
        decl_json_u64(&w, k);
        decl_json_key(&w, STR("name"));
        decl_json_string(&w, buf_str(&at->name));
        decl_json_key(&w, STR("size"));
        buf_clear(&scratch);
        tmail_size_said(at->size, &scratch);
        decl_json_string(&w, buf_str(&scratch));
        decl_json_object_end(&w);
    }
    decl_json_array_end(&w);
    // Everything the sender wrote.
    decl_json_key(&w, STR("cc"));
    agents_addresses(&w, &parsed.cc, &scratch);
    decl_json_key(&w, STR("cut"));
    decl_json_bool(&w, cut);
    decl_json_key(&w, STR("date"));
    if (has_date) {
        agents_date(&w, date);
    } else {
        decl_json_null(&w);
    }
    if (!j->archived) {
        decl_json_key(&w, STR("folder"));
        decl_json_string(&w, buf_str(&j->folder));
    }
    decl_json_key(&w, STR("from"));
    agents_addresses(&w, &parsed.from, &scratch);
    decl_json_key(&w, STR("id"));
    decl_json_string(&w, buf_str(&j->id));
    decl_json_key(&w, STR("reply_to"));
    agents_addresses(&w, &parsed.reply_to, &scratch);
    if (!j->archived) {
        decl_json_key(&w, STR("starred"));
        if (j->has_message) {
            decl_json_bool(&w, j->starred);
        } else {
            decl_json_null(&w);
        }
    }
    decl_json_key(&w, STR("subject"));
    decl_json_string(&w, buf_str(&parsed.summary.subject));
    if (!j->archived) {
        decl_json_key(&w, STR("tags"));
        if (j->has_message) {
            decl_json_array_begin(&w);
            for (size_t k = 0; k < j->tags.len; k++) {
                decl_json_string(&w, buf_str(&j->tags.items[k]));
            }
            decl_json_array_end(&w);
        } else {
            decl_json_null(&w);
        }
    }
    decl_json_key(&w, STR("text"));
    decl_json_string(&w, tmail_first_chars(buf_str(&text), j->max));
    decl_json_key(&w, STR("to"));
    agents_addresses(&w, &parsed.to, &scratch);
    if (!j->archived) {
        decl_json_key(&w, STR("unread"));
        if (j->has_message) {
            decl_json_bool(&w, j->unread);
        } else {
            decl_json_null(&w);
        }
    }
    decl_json_object_end(&w);
    buf_drop(&scratch);
    buf_drop(&text);
    tmail_parsed_drop(&parsed);
    return true;
}

// save_for_agent: attachment index of j's message, as agent_text lists them, saved into j's
// folder under a name not taken yet, the name checked to still be the one listed; the app is told,
// with the reply, and answers.
static void agents_save_run(struct agents_read_job *j) {
    struct allocator *a = alloc_heap();
    struct tmail_app_event *e = ALLOC_ZEROED(a, struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_agent_saved);
    buf_put(&e->who, buf_str(&j->who));
    str raw = buf_str(&j->raw);
    struct tmail_parsed parsed;
    struct buf bytes;
    buf_init(&bytes, a);
    if (!tmail_parse(raw, &parsed, a)) {
        buf_put(&e->error, STR("This message couldn't be read"));
    } else if (j->index >= parsed.attachments.len) {
        buf_format(&e->error, "This message has %zu attachments: index is one of read_message's `attachments`",
                   parsed.attachments.len);
    } else {
        const struct tmail_attachment *listed = &parsed.attachments.items[j->index];
        if (!tmail_attachment(raw, listed->index, &e->name, &bytes) ||
            !str_eq(buf_str(&e->name), buf_str(&listed->name))) {
            buf_put(&e->error, STR("That attachment can't be read"));
        } else {
            struct error err;
            e->ok = tmail_save_new(buf_str(&j->dir), buf_str(&e->name), buf_str(&bytes), &e->raw, &err) == status_ok;
            if (!e->ok) {
                buf_put(&e->error, error_text(&err));
            }
            e->n = bytes.len;
        }
    }
    tmail_parsed_drop(&parsed);
    buf_drop(&bytes);
    e->reply = j->reply;
    j->reply = nullptr;
    tmail_app_post(j->q, e);
}

static void agents_read_run(void *arg) {
    struct agents_read_job *j = arg;
    struct buf out;
    buf_init(&out, alloc_heap());
    bool ok = true;
    if (j->link != nullptr) {
        enum tmail_answer answer = tmail_answer_failed;
        tmail_session_link_read_archived(j->link, j->number, &answer, &j->raw);
        if (answer == tmail_answer_gone) {
            buf_put(&out, STR("The archive has no such message"));
            ok = false;
        } else if (answer == tmail_answer_failed) {
            buf_put(&out, buf_str(&j->raw));
            ok = false;
        }
    }
    if (ok && j->save) {
        agents_save_run(j);
    } else {
        if (ok) {
            ok = agents_text(j, &out);
        }
        agents_answer(j->reply, ok, &out);
    }
    buf_drop(&out);
    uint64_t id = j->job;
    struct platform_queue *q = platform_queue_ref(j->q);
    agents_read_job_free(j);
    tmail_app_job_done_post(q, id);
    platform_queue_unref(q);
}

// Starts j, or answers that it couldn't be (j freed either way).
static void agents_read_start(struct tmail_app *app, struct agents_read_job *j) {
    if (!tmail_app_job_start(app, j->job, agents_read_run, j)) {
        tmail_agent_answer_error(j->reply, STR("This message couldn't be read"));
        agents_read_job_free(j);
    }
}

// agent_render: a message here, its bytes raw, laid out for an agent on a thread of its own.
static void agents_render(struct tmail_app *app, const struct tmail_key *key, str raw, size_t max,
                          struct tmail_agent_reply *reply) {
    struct agents_read_job *j = agents_read_job_new(app, reply, max);
    buf_put(&j->raw, raw);
    str folder = buf_str(&key->folder);
    tmail_app_agent_id(app, key->account, folder, key->uid, &j->id);
    tmail_account_shown_name(&app->accounts.items[key->account].account, &j->account);
    tmail_app_folder_name(app, key->account, folder, &j->folder);
    struct tmail_message m;
    bool found = false;
    struct tmail_err err;
    if (tmail_store_message(&app->store, buf_str(&app->accounts.items[key->account].id), folder, key->uid, &m, &found,
                            app->a, &err) == status_ok &&
        found) {
        j->has_message = true;
        j->date = m.summary.date;
        for (size_t k = 0; k < m.flags.tags.len; k++) {
            tmail_bufs_push(&j->tags, buf_str(&m.flags.tags.items[k]), alloc_heap());
        }
        j->unread = !m.flags.seen;
        j->starred = m.flags.flagged;
        tmail_message_drop(&m);
    }
    agents_read_start(app, j);
}

static void agents_since(struct tmail_agent_spents *list, uint64_t within) {
    uint64_t now = platform_timer_ms();
    size_t kept = 0;
    for (size_t k = 0; k < list->len; k++) {
        if (now - list->items[k].at < within) {
            list->items[kept++] = list->items[k];
        }
    }
    list->len = kept;
}

// Downloads a message for agents: once, joined by every read waiting for it (a retry after an
// answer in time ran out too), within the hourly limits.
static bool agents_download(struct tmail_app *app, const struct tmail_key *key, struct buf *why) {
    uint64_t now = platform_timer_ms();
    size_t kept = 0;
    struct tmail_keys_at *downloads = &app->agent_downloads;
    for (size_t k = 0; k < downloads->len; k++) {
        if (now - downloads->items[k].at < (uint64_t)TMAIL_AGENT_DOWNLOAD_FOR_MS) {
            downloads->items[kept++] = downloads->items[k];
        } else {
            buf_drop(&downloads->items[k].key.folder);
        }
    }
    downloads->len = kept;
    str folder = buf_str(&key->folder);
    uint64_t since = 0;
    if (tmail_keys_at_find(downloads, key->account, folder, key->uid, &since)) {
        return true;
    }
    agents_since(&app->agent_fetched, 3'600'000u);
    size_t size = 0;
    struct tmail_message m;
    bool found = false;
    struct tmail_err err;
    if (tmail_store_message(&app->store, buf_str(&app->accounts.items[key->account].id), folder, key->uid, &m, &found,
                            app->a, &err) == status_ok &&
        found) {
        size = m.size;
        tmail_message_drop(&m);
    }
    uint64_t bytes = 0;
    for (size_t k = 0; k < app->agent_fetched.len; k++) {
        bytes += app->agent_fetched.items[k].count;
    }
    if (app->agent_fetched.len >= TMAIL_AGENT_DOWNLOADS_PER_HOUR || bytes + size > TMAIL_AGENT_DOWNLOAD_BYTES_PER_HOUR) {
        buf_put(why, STR("Agents have downloaded as much mail as they may this hour: wait, or ask the user to open it"));
        return false;
    }
    *DECL_PUSH(app->agent_fetched, app->a) = (struct tmail_agent_spent){.at = now, .count = size};
    tmail_keys_at_put(downloads, key->account, folder, key->uid, now, app->a);
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_body, app->a);
    buf_put(&r.folder, folder);
    r.uid = key->uid;
    r.uidvalidity = tmail_app_uidvalidity(app, key->account, folder);
    tmail_app_send(app, key->account, &r);
    return true;
}

// read_message (agent_read): from the cache, or downloaded first.
static void agents_read(struct tmail_app *app, const struct tmail_agent_read_args *args,
                        struct tmail_agent_reply *reply) {
    struct tmail_key key;
    if (!tmail_app_agent_key(app, buf_str(&args->id), &key)) {
        tmail_agent_answer_error(
            reply, STR("That isn't a message tuimail has now (it moved, or its folder changed): search again"));
        tmail_agent_reply_unref(reply);
        return;
    }
    size_t max = agents_max_chars(args);
    struct buf raw;
    buf_init(&raw, app->a);
    bool found = false;
    struct tmail_err err;
    struct buf why;
    buf_init(&why, app->a);
    if (tmail_store_body(&app->store, buf_str(&app->accounts.items[key.account].id), buf_str(&key.folder), key.uid,
                         &raw, &found, &err) == status_ok &&
        found) {
        agents_render(app, &key, buf_str(&raw), max, reply);
        buf_drop(&key.folder);
    } else if (app->demo) {
        tmail_agent_answer_error(reply, STR("This message's text isn't on this computer"));
        tmail_agent_reply_unref(reply);
        buf_drop(&key.folder);
    } else if (!agents_download(app, &key, &why)) {
        tmail_agent_answer_error(reply, buf_str(&why));
        tmail_agent_reply_unref(reply);
        buf_drop(&key.folder);
    } else {
        *DECL_PUSH(app->agent_reads, app->a) =
            (struct tmail_app_agent_read){.key = key, .max = max, .reply = reply, .at = platform_timer_ms()};
    }
    buf_drop(&why);
    buf_drop(&raw);
}

static void agents_unsubscribe_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid,
                                          enum tmail_answer answer, str bytes);
static void agents_save_raw(struct tmail_app *app, str raw, size_t index, str who, struct tmail_agent_reply *reply);

void tmail_app_agent_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid, enum tmail_answer answer,
                                str bytes) {
    struct tmail_keys_at *downloads = &app->agent_downloads;
    for (size_t k = 0; k < downloads->len; k++) {
        const struct tmail_key *d = &downloads->items[k].key;
        if (d->account == i && d->uid == uid && str_eq(buf_str(&d->folder), folder)) {
            buf_drop(&downloads->items[k].key.folder);
            downloads->items[k] = downloads->items[--downloads->len];
            break;
        }
    }
    size_t kept = 0;
    for (size_t k = 0; k < app->agent_reads.len; k++) {
        struct tmail_app_agent_read *read = &app->agent_reads.items[k];
        if (read->key.account != i || read->key.uid != uid || !str_eq(buf_str(&read->key.folder), folder)) {
            app->agent_reads.items[kept++] = *read;
            continue;
        }
        switch (answer) {
        case tmail_answer_found:
            if (read->save) {
                agents_save_raw(app, bytes, read->index, buf_str(&read->who), read->reply);
            } else {
                agents_render(app, &read->key, bytes, read->max, read->reply);
            }
            break;
        case tmail_answer_gone:
            tmail_agent_answer_error(read->reply, STR("This message is gone from the server"));
            tmail_agent_reply_unref(read->reply);
            break;
        case tmail_answer_failed:
            tmail_agent_answer_error(read->reply, bytes);
            tmail_agent_reply_unref(read->reply);
            break;
        }
        buf_drop(&read->key.folder);
        buf_drop(&read->who);
    }
    app->agent_reads.len = kept;
    agents_unsubscribe_downloaded(app, i, folder, uid, answer, bytes);
}

// Reads nobody waits for any more, or whose message didn't download in time: answered.
static void agents_reads_late(struct tmail_app *app) {
    uint64_t now = platform_timer_ms();
    size_t kept = 0;
    for (size_t k = 0; k < app->agent_reads.len; k++) {
        struct tmail_app_agent_read *read = &app->agent_reads.items[k];
        if (now - read->at < TMAIL_AGENT_READ_WAIT_MS && !tmail_agent_reply_gone(read->reply)) {
            app->agent_reads.items[kept++] = *read;
            continue;
        }
        tmail_agent_answer_error(read->reply, STR("The message didn't download in time: tuimail may be offline"));
        tmail_agent_reply_unref(read->reply);
        buf_drop(&read->key.folder);
        buf_drop(&read->who);
    }
    app->agent_reads.len = kept;
}

// read_archived (agent_read_archived): within the hourly limit, read through the session.
static void agents_read_archived(struct tmail_app *app, const struct tmail_agent_read_args *args,
                                 struct tmail_agent_reply *reply) {
    int64_t n = 0;
    if (!tmail_agent_archived_number(buf_str(&args->id), &n)) {
        tmail_agent_answer_error(reply, STR("That isn't an archived message's id: search_archive gives them"));
        tmail_agent_reply_unref(reply);
        return;
    }
    if (app->link == nullptr) {
        tmail_agent_answer_error(reply, STR(AGENTS_NO_ARCHIVE));
        tmail_agent_reply_unref(reply);
        return;
    }
    agents_since(&app->archive_reads, 3'600'000u);
    if (app->archive_reads.len >= TMAIL_AGENT_ARCHIVE_READS_PER_HOUR) {
        tmail_agent_answer_error(reply, STR("Agents have read as many archived messages as they may this hour"));
        tmail_agent_reply_unref(reply);
        return;
    }
    *DECL_PUSH(app->archive_reads, app->a) = (struct tmail_agent_spent){.at = platform_timer_ms(), .count = 1};
    struct agents_read_job *j = agents_read_job_new(app, reply, agents_max_chars(args));
    j->archived = true;
    j->link = tmail_session_link_ref(app->link);
    j->number = n;
    buf_put(&j->id, buf_str(&args->id));
    agents_read_start(app, j);
}

// agent_save_raw: attachment index of a message here, its bytes raw, saved for who on a thread of
// its own, into the downloads folder.
static void agents_save_raw(struct tmail_app *app, str raw, size_t index, str who, struct tmail_agent_reply *reply) {
    struct buf dir;
    buf_init(&dir, app->a);
    if (!tmail_settings_downloads(&app->settings, &dir)) {
        tmail_agent_answer_error(reply, STR("tuimail has no downloads folder to save in"));
        tmail_agent_reply_unref(reply);
        buf_drop(&dir);
        return;
    }
    struct agents_read_job *j = agents_read_job_new(app, reply, 0);
    j->save = true;
    j->index = index;
    buf_put(&j->raw, raw);
    buf_put(&j->dir, buf_str(&dir));
    buf_put(&j->who, who);
    buf_drop(&dir);
    agents_read_start(app, j);
}

// save_attachment (agent_save): an attachment saved into the downloads folder as s saves one, from a
// message here (downloaded first if it isn't) or from the archive. Not a change to mail, so not
// asked about; said on the status line once it's saved.
static void agents_save(struct tmail_app *app, const struct tmail_agent_save_args *args, str who,
                        struct tmail_agent_reply *reply) {
    const char *refused = nullptr;
    struct buf dir;
    buf_init(&dir, app->a);
    int64_t n = 0;
    bool archived = tmail_agent_archived_number(buf_str(&args->id), &n);
    struct tmail_key key = {0};
    if (app->demo) {
        refused = "The demo's files are made up: nothing is saved";
    } else if (!tmail_settings_downloads(&app->settings, &dir)) {
        refused = "tuimail has no downloads folder to save in";
    } else {
        agents_since(&app->agent_saves, 3'600'000u);
        if (app->agent_saves.len >= TMAIL_AGENT_SAVES_PER_HOUR) {
            refused = "Agents have saved as many attachments as they may this hour";
        } else if (archived && app->link == nullptr) {
            refused = AGENTS_NO_ARCHIVE;
        } else if (!archived && !tmail_app_agent_key(app, buf_str(&args->id), &key)) {
            refused = "That isn't a message tuimail has now (it moved, or its folder changed): search again";
        }
    }
    if (refused != nullptr) {
        tmail_agent_answer_error(reply, str_from(refused));
        tmail_agent_reply_unref(reply);
        buf_drop(&dir);
        return;
    }
    *DECL_PUSH(app->agent_saves, app->a) = (struct tmail_agent_spent){.at = platform_timer_ms(), .count = 1};
    if (archived) {
        struct agents_read_job *j = agents_read_job_new(app, reply, 0);
        j->save = true;
        j->index = args->index;
        buf_put(&j->dir, buf_str(&dir));
        buf_put(&j->who, who);
        j->archived = true;
        j->link = tmail_session_link_ref(app->link);
        j->number = n;
        buf_put(&j->id, buf_str(&args->id));
        buf_drop(&dir);
        agents_read_start(app, j);
        return;
    }
    buf_drop(&dir);
    struct buf raw;
    buf_init(&raw, app->a);
    bool found = false;
    struct tmail_err err;
    struct buf why;
    buf_init(&why, app->a);
    if (tmail_store_body(&app->store, buf_str(&app->accounts.items[key.account].id), buf_str(&key.folder), key.uid,
                         &raw, &found, &err) == status_ok &&
        found) {
        agents_save_raw(app, buf_str(&raw), args->index, who, reply);
        buf_drop(&key.folder);
    } else if (!agents_download(app, &key, &why)) {
        tmail_agent_answer_error(reply, buf_str(&why));
        tmail_agent_reply_unref(reply);
        buf_drop(&key.folder);
    } else {
        struct tmail_app_agent_read *read = DECL_PUSH(app->agent_reads, app->a);
        *read = (struct tmail_app_agent_read){
            .key = key, .reply = reply, .at = platform_timer_ms(), .index = args->index, .save = true};
        buf_init(&read->who, app->a);
        buf_put(&read->who, who);
    }
    buf_drop(&why);
    buf_drop(&raw);
}

void tmail_app_on_agent_saved(struct tmail_app *app, const struct tmail_app_event *e) {
    if (!e->ok) {
        tmail_agent_answer_error(e->reply, buf_str(&e->error));
        return;
    }
    struct buf shown;
    buf_init(&shown, app->a);
    tmail_shown(buf_str(&e->raw), &shown);
    agents_note(app, buf_str(&e->who), STR("saved "), buf_str(&shown));
    tmail_app_infof(app, "%.*s saved %.*s", (int)e->who.len, e->who.ptr, (int)shown.len, shown.ptr);
    struct buf size;
    buf_init(&size, app->a);
    tmail_size_said(e->n, &size);
    struct buf out;
    buf_init(&out, app->a);
    struct decl_json_writer w;
    decl_json_writer_init(&w, &out, decl_json_compact);
    // Keys sorted, as serde_json writes a json! object.
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("name"));
    decl_json_string(&w, buf_str(&e->name));
    decl_json_key(&w, STR("saved"));
    decl_json_string(&w, buf_str(&e->raw));
    decl_json_key(&w, STR("size"));
    decl_json_string(&w, buf_str(&size));
    decl_json_object_end(&w);
    tmail_agent_answer_ok(e->reply, buf_str(&out));
    buf_drop(&out);
    buf_drop(&size);
    buf_drop(&shown);
}

// search_archive (agent_search_archive): the session's archive, searched on a thread of its own.
struct agents_archive_search {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_agent_reply *reply;
    struct tmail_session_link *link; // the job's reference
    struct buf query;
    size_t limit;
    struct tmail_bufs ids;   // the accounts' ids,
    struct tmail_bufs names; // and their names
};

// A folder's name as shown, from its name on the server, without its account's folder list.
static void agents_shown_folder(str folder, struct buf *out) {
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    if (!tmail_utf7_decode(folder, &decoded)) {
        buf_clear(&decoded);
        buf_put(&decoded, folder);
    }
    tmail_one_line(buf_str(&decoded), 60, out);
    buf_drop(&decoded);
}

static void agents_archive_search_run(void *arg) {
    struct agents_archive_search *s = arg;
    struct allocator *a = alloc_heap();
    struct tmail_founds found = {.a = a};
    bool failed = false;
    struct buf out;
    buf_init(&out, a);
    tmail_session_link_search_archive(s->link, buf_str(&s->query), &found, &failed, &out);
    if (!failed) {
        struct buf text;
        buf_init(&text, a);
        struct decl_json_writer w;
        decl_json_writer_init(&w, &out, decl_json_compact);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("messages"));
        decl_json_array_begin(&w);
        for (size_t k = 0; k < found.len && k < s->limit; k++) {
            const struct tmail_found *f = &found.items[k];
            decl_json_object_begin(&w);
            decl_json_key(&w, STR("date"));
            agents_date(&w, f->date);
            decl_json_key(&w, STR("from"));
            decl_json_string(&w, buf_str(&f->sender));
            decl_json_key(&w, STR("id"));
            buf_clear(&text);
            tmail_agent_archive_id(f->id, &text);
            decl_json_string(&w, buf_str(&text));
            decl_json_key(&w, STR("places"));
            decl_json_array_begin(&w);
            for (size_t p = 0; p < f->places.len; p++) {
                const struct tmail_place *place = &f->places.items[p];
                str account = buf_str(&place->account);
                for (size_t n = 0; n < s->ids.len; n++) {
                    if (str_eq(buf_str(&s->ids.items[n]), account)) {
                        account = buf_str(&s->names.items[n]);
                        break;
                    }
                }
                decl_json_object_begin(&w);
                decl_json_key(&w, STR("account"));
                decl_json_string(&w, account);
                decl_json_key(&w, STR("folder"));
                buf_clear(&text);
                agents_shown_folder(buf_str(&place->folder), &text);
                decl_json_string(&w, buf_str(&text));
                decl_json_key(&w, STR("still_there"));
                decl_json_bool(&w, place->still);
                decl_json_object_end(&w);
            }
            decl_json_array_end(&w);
            decl_json_key(&w, STR("subject"));
            decl_json_string(&w, buf_str(&f->subject));
            decl_json_object_end(&w);
        }
        decl_json_array_end(&w);
        decl_json_object_end(&w);
        buf_drop(&text);
    }
    agents_answer(s->reply, !failed, &out);
    buf_drop(&out);
    tmail_founds_drop(&found);
    tmail_agent_reply_unref(s->reply);
    tmail_session_link_unref(s->link);
    buf_drop(&s->query);
    tmail_bufs_drop(&s->ids);
    tmail_bufs_drop(&s->names);
    uint64_t id = s->job;
    struct platform_queue *q = s->q;
    ALLOC_DROP(a, s, 1);
    tmail_app_job_done_post(q, id);
    platform_queue_unref(q);
}

static void agents_search_archive(struct tmail_app *app, const struct tmail_agent_archive_search_args *args,
                                  struct tmail_agent_reply *reply) {
    if (app->link == nullptr) {
        tmail_agent_answer_error(reply, STR(AGENTS_NO_ARCHIVE));
        tmail_agent_reply_unref(reply);
        return;
    }
    struct allocator *a = alloc_heap();
    struct agents_archive_search *s = ALLOC_ZEROED(a, struct agents_archive_search, 1);
    s->q = platform_queue_ref(app->events);
    s->job = tmail_app_job_id(app);
    s->reply = reply;
    s->link = tmail_session_link_ref(app->link);
    buf_init(&s->query, a);
    buf_put(&s->query, buf_str(&args->query));
    size_t limit = args->limit.some ? args->limit.value : 20;
    s->limit = limit < 1 ? 1 : limit > TMAIL_AGENT_MAX_RESULTS ? TMAIL_AGENT_MAX_RESULTS : limit;
    s->ids = (struct tmail_bufs){.a = a};
    s->names = (struct tmail_bufs){.a = a};
    struct buf name;
    buf_init(&name, a);
    for (size_t i = 0; i < app->accounts.len; i++) {
        buf_clear(&name);
        tmail_account_shown_name(&app->accounts.items[i].account, &name);
        tmail_bufs_push(&s->ids, buf_str(&app->accounts.items[i].id), a);
        tmail_bufs_push(&s->names, buf_str(&name), a);
    }
    buf_drop(&name);
    if (!tmail_app_job_start(app, s->job, agents_archive_search_run, s)) {
        tmail_agent_answer_error(reply, STR("The archive couldn't be searched"));
        tmail_agent_reply_unref(reply);
        tmail_session_link_unref(s->link);
        platform_queue_unref(s->q);
        buf_drop(&s->query);
        tmail_bufs_drop(&s->ids);
        tmail_bufs_drop(&s->names);
        ALLOC_DROP(a, s, 1);
    }
}

// --- Unsubscribing (agent_unsubscribe) ------------------------------------------------------------------

static struct tmail_app_unsubscribe *agents_batch(struct tmail_app *app, uint64_t batch) {
    for (size_t k = 0; k < app->agent_unsubscribes.len; k++) {
        if (app->agent_unsubscribes.items[k].batch == batch) {
            return &app->agent_unsubscribes.items[k];
        }
    }
    return nullptr;
}

void tmail_app_unsubscribe_drop(struct tmail_app_unsubscribe *u) {
    buf_drop(&u->who);
    if (u->reply != nullptr) {
        tmail_agent_reply_unref(u->reply);
    }
    for (size_t n = 0; n < u->results.len; n++) {
        struct tmail_app_unsub_result *r = &u->results.items[n];
        buf_drop(&r->id);
        buf_drop(&r->site);
        buf_drop(&r->outcome);
        buf_drop(&r->key.folder);
    }
    if (u->results.a != nullptr) {
        ALLOC_DROP(u->results.a, u->results.items, u->results.cap);
    }
}

// Takes batch k off the list.
static void agents_batch_remove(struct tmail_app *app, size_t k) {
    tmail_app_unsubscribe_drop(&app->agent_unsubscribes.items[k]);
    app->agent_unsubscribes.items[k] = app->agent_unsubscribes.items[--app->agent_unsubscribes.len];
}

// One message of an agent's unsubscribe is done, or isn't: once every one is, the agent is
// answered and the user told.
static void agents_unsubscribe_done(struct tmail_app *app, uint64_t batch, size_t n, bool done, str outcome) {
    size_t at = 0;
    while (at < app->agent_unsubscribes.len && app->agent_unsubscribes.items[at].batch != batch) {
        at++;
    }
    if (at == app->agent_unsubscribes.len) {
        return;
    }
    struct tmail_app_unsubscribe *u = &app->agent_unsubscribes.items[at];
    if (n >= u->results.len || u->results.items[n].has_outcome) {
        return;
    }
    struct tmail_app_unsub_result *result = &u->results.items[n];
    result->done = done;
    result->has_outcome = true;
    result->downloading = false;
    buf_put(&result->outcome, outcome);
    if (--u->left > 0) {
        return;
    }
    size_t total = u->results.len;
    size_t made = 0;
    struct buf out;
    buf_init(&out, app->a);
    struct decl_json_writer w;
    decl_json_writer_init(&w, &out, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("results"));
    decl_json_array_begin(&w);
    // Each as serde_json's map writes it: keys sorted, and way and site only once its message
    // was read.
    for (size_t k = 0; k < total; k++) {
        const struct tmail_app_unsub_result *r = &u->results.items[k];
        made += r->done;
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("done"));
        decl_json_bool(&w, r->done);
        decl_json_key(&w, STR("id"));
        decl_json_string(&w, buf_str(&r->id));
        decl_json_key(&w, STR("outcome"));
        decl_json_string(&w, buf_str(&r->outcome));
        if (r->way != nullptr) {
            decl_json_key(&w, STR("site"));
            if (r->has_site) {
                decl_json_string(&w, buf_str(&r->site));
            } else {
                decl_json_null(&w);
            }
            decl_json_key(&w, STR("way"));
            decl_json_string(&w, str_from(r->way));
        }
        decl_json_object_end(&w);
    }
    decl_json_array_end(&w);
    decl_json_object_end(&w);
    struct buf said;
    buf_init(&said, app->a);
    buf_format(&said, "unsubscribed from the lists of %zu of ", made);
    tmail_plural(total, STR("message"), &said);
    tmail_notifier_add(&app->notifier, STR(""), buf_str(&u->who), buf_str(&said));
    tmail_app_infof(app, "%.*s: %.*s", (int)u->who.len, u->who.ptr, (int)said.len, said.ptr);
    tmail_agent_answer_ok(u->reply, buf_str(&out));
    buf_drop(&said);
    buf_drop(&out);
    agents_batch_remove(app, at);
}

// A one-click POST or a message to a list, sent on a thread of its own (blocking, each with its own
// time limits), said by a tmail_app_unsubscribed event.
struct agents_unsub_job {
    struct platform_queue *q;
    uint64_t job;
    uint64_t batch;
    size_t n;
    struct buf account; // its id
    size_t number;      // its place in accounts.toml, for the log
    bool mailed;
    struct tmail_unsub_target target; // a one click's
    struct tmail_worker *worker;      // a message's: the job's reference
    struct buf from;
    struct tmail_bufs rcpts;
    struct buf raw;
};

static struct agents_unsub_job *agents_unsub_job_new(struct tmail_app *app, uint64_t batch, size_t n, size_t i) {
    struct allocator *a = alloc_heap();
    struct agents_unsub_job *j = ALLOC_ZEROED(a, struct agents_unsub_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->batch = batch;
    j->n = n;
    j->number = i + 1;
    buf_init(&j->account, a);
    buf_put(&j->account, buf_str(&app->accounts.items[i].id));
    buf_init(&j->target.host, a);
    buf_init(&j->target.path, a);
    buf_init(&j->from, a);
    j->rcpts = (struct tmail_bufs){.a = a};
    buf_init(&j->raw, a);
    return j;
}

static void agents_unsub_job_free(struct agents_unsub_job *j) {
    platform_queue_unref(j->q);
    if (j->worker != nullptr) {
        tmail_worker_unref(j->worker);
    }
    buf_drop(&j->account);
    tmail_unsub_target_drop(&j->target);
    buf_drop(&j->from);
    tmail_bufs_drop(&j->rcpts);
    buf_drop(&j->raw);
    ALLOC_DROP(alloc_heap(), j, 1);
}

// What a job did, for the app: e->ok, else why in e->error; a message's bytes in e->raw.
static void agents_unsubscribed_post(struct agents_unsub_job *j, bool ok, const struct tmail_err *err) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_unsubscribed);
    e->job = j->job;
    e->batch = j->batch;
    e->n = j->n;
    e->ok = ok;
    e->mailed = j->mailed;
    buf_put(&e->account, buf_str(&j->account));
    if (!ok) {
        tmail_one_line(tmail_err_text(err), 300, &e->error);
    }
    if (j->mailed) {
        buf_put(&e->raw, buf_str(&j->raw));
    }
    tmail_app_post(j->q, e);
}

static void agents_unsub_run(void *arg) {
    struct agents_unsub_job *j = arg;
    struct tmail_err err;
    bool ok = false;
    if (j->mailed) {
        struct allocator *a = alloc_heap();
        str *to = ALLOC(a, str, j->rcpts.len);
        for (size_t k = 0; k < j->rcpts.len; k++) {
            to[k] = buf_str(&j->rcpts.items[k]);
        }
        ok = tmail_worker_send(j->worker, buf_str(&j->from), to, j->rcpts.len, buf_str(&j->raw), &err) == status_ok;
        ALLOC_DROP(a, to, j->rcpts.len);
    } else {
        ok = tmail_one_click(&j->target, &err) == status_ok;
        if (!ok) {
            tmail_log_failed(STR("unsubscribing"), j->number, err.class);
        }
    }
    agents_unsubscribed_post(j, ok, &err);
    agents_unsub_job_free(j);
}

static void agents_unsub_start(struct tmail_app *app, struct agents_unsub_job *j) {
    uint64_t batch = j->batch;
    size_t n = j->n;
    if (!tmail_app_job_start(app, j->job, agents_unsub_run, j)) {
        agents_unsub_job_free(j);
        agents_unsubscribe_done(app, batch, n, false, STR("Not sent: tuimail couldn't start a thread for it"));
    }
}

// Sends the unsubscribe message a list's mailto: asks for, from the account it came to, to that
// one address and nobody else; a copy goes to Sent once it's sent.
static void agents_unsubscribe_by_mail(struct tmail_app *app, uint64_t batch, size_t n, size_t i,
                                       const struct tmail_draft *draft) {
    struct allocator *a = app->a;
    const struct tmail_account *account = &app->accounts.items[i].account;
    struct buf message_id;
    buf_init(&message_id, a);
    struct buf why;
    buf_init(&why, a);
    struct error e;
    struct tmail_built built = {0};
    bool has_built = false;
    enum status s = tmail_new_message_id(buf_str(&account->email), &message_id, &e);
    if (s == status_ok) {
        s = tmail_build(draft, account, buf_str(&message_id), platform_unix_ms() / 1000, false, &built, a, &e);
    }
    if (s != status_ok) {
        buf_put(&why, error_text(&e));
    } else {
        has_built = true;
        // To the link's one address, and nobody else.
        if (built.rcpts.len != 1 || !str_eq(buf_str(&built.rcpts.items[0]), buf_str(&draft->to))) {
            buf_put(&why, STR("it wasn't to one address"));
        }
    }
    if (why.len > 0) {
        struct buf outcome;
        buf_init(&outcome, a);
        buf_format(&outcome, "Not sent: %.*s", (int)why.len, why.ptr);
        agents_unsubscribe_done(app, batch, n, false, buf_str(&outcome));
        buf_drop(&outcome);
    } else if (app->demo) {
        // The demo sends nothing: said sent, as it says of the user's.
        struct agents_unsub_job *j = agents_unsub_job_new(app, batch, n, i);
        j->mailed = true;
        j->job = 0;
        buf_put(&j->raw, buf_str(&built.raw));
        agents_unsubscribed_post(j, true, nullptr);
        agents_unsub_job_free(j);
    } else if (app->accounts.items[i].worker == nullptr) {
        agents_unsubscribe_done(app, batch, n, false, STR("Not sent: this account can't send"));
    } else {
        struct agents_unsub_job *j = agents_unsub_job_new(app, batch, n, i);
        j->mailed = true;
        j->worker = tmail_worker_ref(app->accounts.items[i].worker);
        buf_put(&j->from, buf_str(&built.from));
        for (size_t k = 0; k < built.rcpts.len; k++) {
            tmail_bufs_push(&j->rcpts, buf_str(&built.rcpts.items[k]), alloc_heap());
        }
        buf_put(&j->raw, buf_str(&built.raw));
        agents_unsub_start(app, j);
    }
    if (has_built) {
        tmail_built_drop(&built);
    }
    buf_drop(&why);
    buf_drop(&message_id);
}

// Unsubscribes from the list of one message of an agent's batch (its nth), with the message: one
// click, or mail to the list's address, on their way; a web page is the user's.
static void agents_unsubscribe_one(struct tmail_app *app, uint64_t batch, size_t n, size_t i, str raw) {
    struct tmail_app_unsubscribe *u = agents_batch(app, batch);
    if (u == nullptr) {
        return;
    }
    struct tmail_app_unsub_result *result = &u->results.items[n];
    struct tmail_unsub_way way;
    tmail_unsub_way_of(raw, &way, app->a);
    buf_clear(&result->site);
    result->has_site = true;
    switch (way.kind) {
    case tmail_unsub_one_click:
        result->way = "one-click";
        buf_put(&result->site, buf_str(&way.target.host));
        break;
    case tmail_unsub_email:
        result->way = "email";
        tmail_unsubscribe_domain(buf_str(&way.address), &result->site);
        break;
    case tmail_unsub_needs_user:
        result->way = "needs the user";
        tmail_link_host(buf_str(&way.url), &result->site);
        break;
    case tmail_unsub_refused:
        result->way = "needs the user";
        result->has_site = false;
        break;
    case tmail_unsub_unsaid:
        result->way = "none";
        result->has_site = false;
        break;
    }
    struct buf outcome;
    buf_init(&outcome, app->a);
    switch (way.kind) {
    case tmail_unsub_one_click:
        if (app->demo) {
            agents_unsubscribe_done(app, batch, n, false, STR("The demo connects nowhere: nothing was sent"));
        } else {
            struct agents_unsub_job *j = agents_unsub_job_new(app, batch, n, i);
            buf_put(&j->target.host, buf_str(&way.target.host));
            buf_put(&j->target.path, buf_str(&way.target.path));
            agents_unsub_start(app, j);
        }
        break;
    case tmail_unsub_email:
        agents_unsubscribe_by_mail(app, batch, n, i, &way.draft);
        break;
    case tmail_unsub_needs_user:
        // Asked as U asks, if nothing else is: the user decides.
        if (tmail_app_nothing_open(app)) {
            struct tmail_confirm c = {.kind = tmail_confirm_open_link, .asked = true};
            buf_init(&c.folder, app->a);
            buf_init(&c.url, app->a);
            buf_init(&c.asked_by, app->a);
            buf_put(&c.url, buf_str(&way.url));
            buf_put(&c.asked_by, buf_str(&u->who));
            tmail_app_ask(app, &c);
            buf_put(&outcome, STR("Its list unsubscribes on a web page: the user is asked on their screen whether "
                                  "to open it"));
        } else {
            buf_put(&outcome,
                    STR("Its list unsubscribes on a web page, which only the user opens (U on the message)"));
        }
        agents_unsubscribe_done(app, batch, n, false, buf_str(&outcome));
        break;
    case tmail_unsub_refused:
        buf_format(&outcome, "Not unsubscribed: %s. The user can, with U", way.why);
        agents_unsubscribe_done(app, batch, n, false, buf_str(&outcome));
        break;
    case tmail_unsub_unsaid:
        agents_unsubscribe_done(app, batch, n, false, STR("This message doesn't say how to unsubscribe"));
        break;
    }
    buf_drop(&outcome);
    tmail_unsub_way_drop(&way);
}

// Unsubscribes, for an agent, from the lists of the messages keys says, each as its message says
// (tmail_unsub_way_of), and answers once every one is done. Takes reply.
static void agents_unsubscribe(struct tmail_app *app, str who, const struct tmail_keys *keys,
                               struct tmail_agent_reply *reply) {
    uint64_t now = platform_timer_ms();
    agents_since(&app->agent_unsubscribed, 3'600'000u);
    for (size_t k = 0; k < keys->len; k++) {
        *DECL_PUSH(app->agent_unsubscribed, app->a) = (struct tmail_agent_spent){.at = now, .count = 1};
    }
    uint64_t batch = ++app->next_unsubscribe;
    struct tmail_app_unsubscribe *u = DECL_PUSH(app->agent_unsubscribes, app->a);
    *u = (struct tmail_app_unsubscribe){
        .batch = batch, .reply = reply, .results = {.a = app->a}, .left = keys->len, .at = now};
    buf_init(&u->who, app->a);
    buf_put(&u->who, who);
    for (size_t k = 0; k < keys->len; k++) {
        const struct tmail_key *key = &keys->items[k];
        struct tmail_app_unsub_result *r = DECL_PUSH(u->results, app->a);
        *r = (struct tmail_app_unsub_result){.key = {.account = key->account, .uid = key->uid}};
        buf_init(&r->id, app->a);
        buf_init(&r->site, app->a);
        buf_init(&r->outcome, app->a);
        buf_init(&r->key.folder, app->a);
        buf_put(&r->key.folder, buf_str(&key->folder));
        tmail_app_agent_id(app, key->account, buf_str(&key->folder), key->uid, &r->id);
    }
    struct buf raw;
    buf_init(&raw, app->a);
    struct buf why;
    buf_init(&why, app->a);
    for (size_t n = 0; n < keys->len; n++) {
        const struct tmail_key *key = &keys->items[n];
        str folder = buf_str(&key->folder);
        bool found = false;
        struct tmail_err err;
        buf_clear(&raw);
        buf_clear(&why);
        if (tmail_store_body(&app->store, buf_str(&app->accounts.items[key->account].id), folder, key->uid, &raw,
                             &found, &err) == status_ok &&
            found) {
            agents_unsubscribe_one(app, batch, n, key->account, buf_str(&raw));
        } else if (app->demo) {
            agents_unsubscribe_done(app, batch, n, false, STR("This message's text isn't on this computer"));
        } else if (agents_download(app, key, &why)) {
            u = agents_batch(app, batch);
            if (u != nullptr) {
                u->results.items[n].downloading = true;
            }
        } else {
            agents_unsubscribe_done(app, batch, n, false, buf_str(&why));
        }
    }
    buf_drop(&why);
    buf_drop(&raw);
}

// The unsubscribes waiting for a message to download (account i's folder and uid): on with it, or
// told why not.
static void agents_unsubscribe_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid,
                                          enum tmail_answer answer, str bytes) {
    struct agents_waiting {
        uint64_t batch;
        size_t n;
    };
    size_t count = 0;
    for (size_t k = 0; k < app->agent_unsubscribes.len; k++) {
        const struct tmail_app_unsubscribe *u = &app->agent_unsubscribes.items[k];
        for (size_t n = 0; n < u->results.len; n++) {
            count += u->results.items[n].downloading;
        }
    }
    if (count == 0) {
        return;
    }
    struct agents_waiting *waiting = ALLOC(app->a, struct agents_waiting, count);
    size_t len = 0;
    for (size_t k = 0; k < app->agent_unsubscribes.len; k++) {
        struct tmail_app_unsubscribe *u = &app->agent_unsubscribes.items[k];
        for (size_t n = 0; n < u->results.len; n++) {
            struct tmail_app_unsub_result *r = &u->results.items[n];
            if (r->downloading && r->key.account == i && r->key.uid == uid && str_eq(buf_str(&r->key.folder), folder)) {
                r->downloading = false;
                waiting[len++] = (struct agents_waiting){.batch = u->batch, .n = n};
            }
        }
    }
    for (size_t k = 0; k < len; k++) {
        switch (answer) {
        case tmail_answer_found:
            agents_unsubscribe_one(app, waiting[k].batch, waiting[k].n, i, bytes);
            break;
        case tmail_answer_gone:
            agents_unsubscribe_done(app, waiting[k].batch, waiting[k].n, false,
                                    STR("This message is gone from the server"));
            break;
        case tmail_answer_failed:
            agents_unsubscribe_done(app, waiting[k].batch, waiting[k].n, false, bytes);
            break;
        }
    }
    ALLOC_DROP(app->a, waiting, count);
}

// Unsubscribes nobody waits for are dropped (what's on its way still happens); messages that
// didn't download, and what isn't done by the time a question would have run out, are answered.
static void agents_unsubscribes_late(struct tmail_app *app) {
    size_t k = 0;
    size_t count = 0;
    while (k < app->agent_unsubscribes.len) {
        if (tmail_agent_reply_gone(app->agent_unsubscribes.items[k].reply)) {
            agents_batch_remove(app, k);
        } else {
            count += app->agent_unsubscribes.items[k].results.len;
            k++;
        }
    }
    if (count == 0) {
        return;
    }
    struct agents_late {
        uint64_t batch;
        size_t n;
        bool downloading;
    };
    struct agents_late *late = ALLOC(app->a, struct agents_late, count);
    size_t len = 0;
    uint64_t now = platform_timer_ms();
    for (k = 0; k < app->agent_unsubscribes.len; k++) {
        const struct tmail_app_unsubscribe *u = &app->agent_unsubscribes.items[k];
        uint64_t age = now - u->at;
        for (size_t n = 0; n < u->results.len; n++) {
            bool downloading = u->results.items[n].downloading && age >= TMAIL_AGENT_READ_WAIT_MS;
            if (downloading || age >= (uint64_t)TMAIL_AGENT_ASK_FOR_MS) {
                late[len++] = (struct agents_late){.batch = u->batch, .n = n, .downloading = downloading};
            }
        }
    }
    for (size_t pass = 0; pass < 2; pass++) {
        for (k = 0; k < len; k++) {
            if (pass == 0 && late[k].downloading) {
                agents_unsubscribe_done(app, late[k].batch, late[k].n, false,
                                        STR("The message didn't download in time: tuimail may be offline"));
            } else if (pass == 1) {
                agents_unsubscribe_done(app, late[k].batch, late[k].n, false, STR("It didn't finish in time"));
            }
        }
    }
    ALLOC_DROP(app->a, late, count);
}

void tmail_app_on_unsubscribed(struct tmail_app *app, struct tmail_app_event *e) {
    if (!e->mailed) {
        if (e->ok) {
            agents_unsubscribe_done(app, e->batch, e->n, true, STR("Unsubscribed with one click"));
        } else {
            struct buf outcome;
            buf_init(&outcome, app->a);
            buf_format(&outcome, "Not unsubscribed: %.*s", (int)e->error.len, e->error.ptr);
            agents_unsubscribe_done(app, e->batch, e->n, false, buf_str(&outcome));
            buf_drop(&outcome);
        }
        return;
    }
    if (!e->ok) {
        struct buf outcome;
        buf_init(&outcome, app->a);
        buf_format(&outcome, "Not sent: %.*s", (int)e->error.len, e->error.ptr);
        agents_unsubscribe_done(app, e->batch, e->n, false, buf_str(&outcome));
        buf_drop(&outcome);
        return;
    }
    size_t i = 0;
    if (tmail_app_account_index(app, buf_str(&e->account), &i)) {
        tmail_app_keep_sent_copy(app, i, buf_str(&e->raw));
    }
    agents_unsubscribe_done(app, e->batch, e->n, true, STR("Sent the list's unsubscribe message"));
}

// --- Changes ----------------------------------------------------------------------------------------

// What an agent's change does (app.rs's Action; unsubscribing is chunk 11d's).
enum agents_action : uint8_t {
    agents_seen,
    agents_flagged,
    agents_tag,
    agents_move,
    agents_undo,
    agents_unsubscribing, // not a change: agents_unsubscribe makes it, and answers later
};

// An agent's change, checked: what it does to which messages.
struct agents_plan {
    enum agents_action action;
    bool on;
    struct buf tag;
    struct tmail_groups groups;
    struct tmail_bufs targets; // moves: where each group goes
    struct buf what;           // what it does: "move 3 messages to Trash"
    size_t trash;              // how many it moves to Trash (or Junk)
    struct tmail_change undo;  // agents_undo's, when has_undo
    bool has_undo;
    struct tmail_keys keys; // agents_unsubscribe's, in the call's order
};

static void agents_plan_init(struct agents_plan *p, struct allocator *a) {
    *p = (struct agents_plan){.groups = {.a = a}, .targets = {.a = a}, .keys = {.a = a}};
    buf_init(&p->tag, a);
    buf_init(&p->what, a);
}

static void agents_plan_drop(struct agents_plan *p) {
    buf_drop(&p->tag);
    tmail_groups_drop(&p->groups);
    tmail_bufs_drop(&p->targets);
    buf_drop(&p->what);
    tmail_keys_drop(&p->keys);
    if (p->has_undo) {
        tmail_change_drop(&p->undo);
    }
}

// How many messages it changes. Unsubscribing changes none: it has its own hourly limit.
static size_t agents_plan_count(const struct agents_plan *p) {
    if (p->action == agents_undo) {
        return p->undo.messages.len;
    }
    if (p->action == agents_unsubscribing) {
        return 0;
    }
    size_t n = 0;
    for (size_t g = 0; g < p->groups.len; g++) {
        n += p->groups.items[g].uids.len;
    }
    return n;
}

static void agents_spent_recent(struct tmail_app *app) {
    uint64_t now = platform_timer_ms();
    size_t kept = 0;
    for (size_t k = 0; k < app->agent_spent.len; k++) {
        if (now - app->agent_spent.items[k].at < 3'600'000u) {
            app->agent_spent.items[kept++] = app->agent_spent.items[k];
        }
    }
    app->agent_spent.len = kept;
}

static void agents_spend(struct tmail_app *app, size_t count, size_t trash) {
    *DECL_PUSH(app->agent_spent, app->a) =
        (struct tmail_agent_spent){.at = platform_timer_ms(), .count = count, .trash = trash};
}

// The messages agents' ids name, each still the message it was.
static bool agents_groups(struct tmail_app *app, const struct buf *ids, size_t n, struct tmail_groups *out,
                          struct buf *why) {
    if (n == 0) {
        buf_put(why, STR("No message ids were given"));
        return false;
    }
    if (n > TMAIL_AGENT_MAX_IDS) {
        buf_format(why, "At most %u messages a call", TMAIL_AGENT_MAX_IDS);
        return false;
    }
    struct tmail_keys keys = {.a = app->a};
    for (size_t k = 0; k < n; k++) {
        struct tmail_key key;
        if (!tmail_app_agent_key(app, buf_str(&ids[k]), &key)) {
            buf_format(why, "Id %zu isn't a message tuimail has now (it moved, or its folder changed): search again",
                       k + 1);
            tmail_keys_drop(&keys);
            return false;
        }
        bool seen = false;
        for (size_t j = 0; j < keys.len && !seen; j++) {
            seen = keys.items[j].account == key.account && keys.items[j].uid == key.uid &&
                   str_eq(buf_str(&keys.items[j].folder), buf_str(&key.folder));
        }
        if (seen) {
            buf_drop(&key.folder);
        } else {
            *DECL_PUSH(keys, app->a) = key;
        }
    }
    tmail_app_grouped(keys.items, keys.len, out, app->a);
    for (size_t g = 0; g < out->len; g++) {
        out->items[g].uidvalidity = tmail_app_uidvalidity(app, out->items[g].account, buf_str(&out->items[g].folder));
    }
    tmail_keys_drop(&keys);
    return true;
}

static void agents_messages(const struct agents_plan *p, struct buf *out) {
    tmail_plural(agents_plan_count(p), STR("message"), out);
}

static str agents_folder_of_role(const struct tmail_app_account *acc, enum tmail_folder_role role) {
    const struct tmail_folder *f = tmail_app_folder_for(acc, role);
    return f == nullptr ? (str){0} : buf_str(&f->name);
}

static bool agents_plan_moves(struct tmail_app *app, str folder, struct agents_plan *p, struct buf *why) {
    for (size_t g = 0; g < p->groups.len; g++) {
        const struct tmail_group *group = &p->groups.items[g];
        struct buf to;
        buf_init(&to, app->a);
        if (!tmail_app_agent_folder(app, group->account, folder, &to, why)) {
            buf_drop(&to);
            return false;
        }
        enum tmail_folder_role role = tmail_folder_none;
        (void)tmail_app_role_of(app, group->account, buf_str(&to), &role);
        const char *refused = nullptr;
        if (role == tmail_folder_trash) {
            refused = "Use move_to_trash for Trash";
        } else if (role == tmail_folder_junk) {
            refused = "Use mark_spam for Junk";
        } else if (role == tmail_folder_drafts || role == tmail_folder_sent) {
            // What's there is the user's own writing: a message there opens as their draft (and
            // saving it deletes it), or shows as sent by them.
            refused = "Drafts and Sent hold what the user wrote: agents don't move mail there";
        }
        if (refused != nullptr) {
            buf_put(why, str_from(refused));
            buf_drop(&to);
            return false;
        }
        if (str_eq(buf_str(&to), buf_str(&group->folder))) {
            buf_put(why, STR("They're in "));
            tmail_app_folder_name(app, group->account, buf_str(&to), why);
            buf_put(why, STR(" already"));
            buf_drop(&to);
            return false;
        }
        tmail_bufs_push(&p->targets, buf_str(&to), app->a);
        buf_drop(&to);
    }
    // Every place it goes, by its whole name: whose folder it is shows.
    struct tmail_bufs places = {.a = app->a};
    struct buf name;
    buf_init(&name, app->a);
    for (size_t g = 0; g < p->groups.len; g++) {
        buf_clear(&name);
        tmail_app_folder_path(app, p->groups.items[g].account, buf_str(&p->targets.items[g]), &name);
        if (!tmail_bufs_has(&places, buf_str(&name))) {
            tmail_bufs_push(&places, buf_str(&name), app->a);
        }
    }
    buf_drop(&name);
    buf_put(&p->what, STR("move "));
    agents_messages(p, &p->what);
    buf_put(&p->what, STR(" to "));
    for (size_t k = 0; k < places.len; k++) {
        if (k > 0) {
            buf_put(&p->what, STR(" and "));
        }
        buf_put(&p->what, buf_str(&places.items[k]));
    }
    tmail_bufs_drop(&places);
    p->action = agents_move;
    return true;
}

static bool agents_plan_spam(struct tmail_app *app, bool spam, struct agents_plan *p, struct buf *why) {
    for (size_t g = 0; g < p->groups.len; g++) {
        const struct tmail_group *group = &p->groups.items[g];
        const struct tmail_app_account *acc = &app->accounts.items[group->account];
        str junk = agents_folder_of_role(acc, tmail_folder_junk);
        if (junk.ptr == nullptr) {
            tmail_account_shown_name(&acc->account, why);
            buf_put(why, STR(" has no Junk folder"));
            return false;
        }
        bool in_junk = str_eq(buf_str(&group->folder), junk);
        if (spam && in_junk) {
            buf_put(why, STR("They're in Junk already"));
            return false;
        }
        if (!spam && !in_junk) {
            buf_put(why, STR("Only mail in Junk can be marked not spam"));
            return false;
        }
        tmail_bufs_push(&p->targets, spam ? junk : tmail_app_inbox(acc), app->a);
    }
    buf_put(&p->what, STR("mark "));
    agents_messages(p, &p->what);
    buf_put(&p->what, spam ? STR(" as spam (to Junk)") : STR(" as not spam (back to the inbox)"));
    p->action = agents_move;
    return true;
}

static bool agents_plan_trash(struct tmail_app *app, struct agents_plan *p, struct buf *why) {
    for (size_t g = 0; g < p->groups.len; g++) {
        const struct tmail_group *group = &p->groups.items[g];
        const struct tmail_app_account *acc = &app->accounts.items[group->account];
        // Without a Trash, d deletes for good: never for agents.
        str trash = agents_folder_of_role(acc, tmail_folder_trash);
        if (trash.ptr == nullptr) {
            tmail_account_shown_name(&acc->account, why);
            buf_put(why, STR(" has no Trash folder, so nothing can be moved there"));
            return false;
        }
        // From Trash, d deletes for good: only the user does.
        if (str_eq(buf_str(&group->folder), trash)) {
            tmail_plural(group->uids.len, STR("message"), why);
            buf_put(why, STR(" in Trash already: only the user deletes mail for good"));
            return false;
        }
        tmail_bufs_push(&p->targets, trash, app->a);
    }
    buf_put(&p->what, STR("move "));
    agents_messages(p, &p->what);
    buf_put(&p->what, STR(" to Trash"));
    p->action = agents_move;
    p->trash = agents_plan_count(p);
    return true;
}

static bool agents_plan_undo(struct tmail_app *app, int64_t id, struct agents_plan *p, struct buf *why) {
    bool found = false;
    struct tmail_err err;
    if (tmail_store_change(&app->store, id, &p->undo, &found, app->a, &err) != status_ok || !found) {
        buf_put(why, STR("No change has that id (they're kept 30 days)"));
        return false;
    }
    p->has_undo = true;
    if (p->undo.undone) {
        buf_put(why, STR("That change was undone already"));
        return false;
    }
    if (p->undo.who.len == 0) {
        buf_put(why, STR("That change is the user's: only they undo it"));
        return false;
    }
    buf_put(&p->what, STR("undo this: "));
    tmail_app_describe(app, &p->undo, &p->what);
    // Undoing a move out of Trash or Junk puts mail back there.
    if (p->undo.what == tmail_what_move) {
        for (size_t k = 0; k < p->undo.messages.len; k++) {
            const struct tmail_changed *m = &p->undo.messages.items[k];
            size_t i = 0;
            enum tmail_folder_role role = tmail_folder_none;
            if (tmail_app_account_index(app, buf_str(&m->account), &i) &&
                tmail_app_role_of(app, i, buf_str(&m->folder), &role) &&
                (role == tmail_folder_trash || role == tmail_folder_junk)) {
                p->trash++;
            }
        }
    }
    p->action = agents_undo;
    return true;
}

// An agent's change, checked against the rules: which messages (ids still meaning them), where to,
// never deleting, within the limits. p is initialized by the caller and dropped by it.
static bool agents_plan(struct tmail_app *app, struct tmail_agent_call *call, struct agents_plan *p,
                        struct buf *why) {
    bool ok = false;
    switch (call->tool) {
    case tmail_agent_mark_read: {
        const struct tmail_agent_read_flag_args *args = tmail_agent_read_flag_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why);
        if (ok) {
            p->action = agents_seen;
            p->on = args->read;
            buf_put(&p->what, STR("mark "));
            agents_messages(p, &p->what);
            buf_put(&p->what, args->read ? STR(" read") : STR(" unread"));
        }
        break;
    }
    case tmail_agent_star: {
        const struct tmail_agent_star_args *args = tmail_agent_star_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why);
        if (ok) {
            p->action = agents_flagged;
            p->on = args->starred;
            buf_put(&p->what, args->starred ? STR("star ") : STR("take the star off "));
            agents_messages(p, &p->what);
        }
        break;
    }
    case tmail_agent_set_tag: {
        const struct tmail_agent_tag_args *args = tmail_agent_tag_of(call);
        if (!tmail_tag_normalize(buf_str(&args->tag), &p->tag)) {
            buf_format(why, "A tag is one word of letters, digits, - _ or . (at most %d characters)", TMAIL_MAX_TAG);
            break;
        }
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why);
        if (ok) {
            p->action = agents_tag;
            p->on = args->on;
            if (args->on) {
                buf_put(&p->what, STR("tag "));
                agents_messages(p, &p->what);
                buf_put_byte(&p->what, ' ');
                buf_put(&p->what, buf_str(&p->tag));
            } else {
                buf_put(&p->what, STR("take "));
                buf_put(&p->what, buf_str(&p->tag));
                buf_put(&p->what, STR(" off "));
                agents_messages(p, &p->what);
            }
        }
        break;
    }
    case tmail_agent_move_messages: {
        const struct tmail_agent_move_args *args = tmail_agent_move_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why) &&
             agents_plan_moves(app, buf_str(&args->folder), p, why);
        break;
    }
    case tmail_agent_mark_spam: {
        const struct tmail_agent_spam_args *args = tmail_agent_spam_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why) &&
             agents_plan_spam(app, args->spam, p, why);
        break;
    }
    case tmail_agent_move_to_trash: {
        const struct tmail_agent_ids_args *args = tmail_agent_ids_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why) && agents_plan_trash(app, p, why);
        break;
    }
    case tmail_agent_undo_change:
        ok = agents_plan_undo(app, tmail_agent_undo_of(call)->change, p, why);
        break;
    case tmail_agent_list_accounts:
    case tmail_agent_list_folders:
    case tmail_agent_search_messages:
    case tmail_agent_read_message:
    case tmail_agent_unsubscribe: {
        const struct tmail_agent_ids_args *args = tmail_agent_ids_of(call);
        ok = agents_groups(app, args->ids.items, args->ids.len, &p->groups, why);
        if (!ok) {
            break;
        }
        for (size_t k = 0; k < args->ids.len; k++) {
            struct tmail_key key;
            if (tmail_app_agent_key(app, buf_str(&args->ids.items[k]), &key)) {
                tmail_keys_add(&p->keys, key.account, buf_str(&key.folder), key.uid, app->a);
                buf_drop(&key.folder);
            }
        }
        agents_since(&app->agent_unsubscribed, 3'600'000u);
        size_t done = app->agent_unsubscribed.len;
        if (done + p->keys.len > TMAIL_AGENT_UNSUBSCRIBES_PER_HOUR) {
            buf_format(why,
                       "Agents have unsubscribed from %zu messages' lists in the last hour, and %u is the most: "
                       "wait, or ask the user to do it",
                       done, TMAIL_AGENT_UNSUBSCRIBES_PER_HOUR);
            ok = false;
            break;
        }
        p->action = agents_unsubscribing;
        size_t n = 0;
        for (size_t g = 0; g < p->groups.len; g++) {
            n += p->groups.items[g].uids.len;
        }
        buf_put(&p->what, STR("unsubscribe you from the mailing lists of "));
        tmail_plural(n, STR("message"), &p->what);
        break;
    }
    case tmail_agent_list_changes:
    case tmail_agent_search_archive:
    case tmail_agent_read_archived:
    case tmail_agent_save_attachment:
    case tmail_agent_release_ready:
        buf_put(why, STR("That doesn't change mail"));
        break;
    }
    if (!ok) {
        return false;
    }
    // Moves to Trash by way of another tool count as Trash too, and so do moves to Junk (which
    // servers empty on their own).
    if (p->trash == 0 && p->action == agents_move) {
        for (size_t g = 0; g < p->groups.len; g++) {
            enum tmail_folder_role role = tmail_folder_none;
            if (tmail_app_role_of(app, p->groups.items[g].account, buf_str(&p->targets.items[g]), &role) &&
                (role == tmail_folder_trash || role == tmail_folder_junk)) {
                p->trash += p->groups.items[g].uids.len;
            }
        }
    }
    size_t spent = 0;
    size_t trashed = 0;
    for (size_t k = 0; k < app->agent_spent.len; k++) {
        spent += app->agent_spent.items[k].count;
        trashed += app->agent_spent.items[k].trash;
    }
    size_t most = tmail_settings_agent_changes_per_hour(&app->settings);
    if (spent + agents_plan_count(p) > most) {
        buf_format(why,
                   "Agents have changed %zu messages in the last hour, and %zu is the most (the "
                   "agent_changes_per_hour setting): wait, or ask the user to do it",
                   spent, most);
        return false;
    }
    if (trashed + p->trash > TMAIL_AGENT_TRASH_PER_HOUR) {
        buf_format(why,
                   "Agents have moved %zu messages to Trash in the last hour, and %u is the most: wait, or ask the "
                   "user to do it",
                   trashed, TMAIL_AGENT_TRASH_PER_HOUR);
        return false;
    }
    return true;
}

// The messages a change is for, as the question shows them: who from and the subject, a few.
static void agents_plan_lines(struct tmail_app *app, const struct agents_plan *p, struct tmail_bufs *out) {
    struct tmail_keys keys = {.a = app->a};
    for (size_t g = 0; g < p->groups.len; g++) {
        const struct tmail_group *group = &p->groups.items[g];
        for (size_t k = 0; k < group->uids.len; k++) {
            tmail_keys_add(&keys, group->account, buf_str(&group->folder), group->uids.items[k], app->a);
        }
    }
    // An undo: the messages its change changed, where they are now.
    for (size_t k = 0; p->action == agents_undo && k < p->undo.messages.len; k++) {
        const struct tmail_changed *m = &p->undo.messages.items[k];
        size_t i = 0;
        if (!tmail_app_account_index(app, buf_str(&m->account), &i)) {
            continue;
        }
        if (p->undo.what != tmail_what_move) {
            tmail_keys_add(&keys, i, buf_str(&m->folder), m->uid, app->a);
        } else if (app->demo) {
            tmail_keys_add(&keys, i, buf_str(&m->moved_to), m->new_uid, app->a);
        } else {
            struct tmail_message found;
            bool has = false;
            struct tmail_err err;
            if (tmail_store_message_with_id(&app->store, buf_str(&m->account), buf_str(&m->moved_to),
                                            buf_str(&m->message_id), &found, &has, app->a, &err) == status_ok &&
                has) {
                tmail_keys_add(&keys, i, buf_str(&m->moved_to), found.uid, app->a);
                tmail_message_drop(&found);
            }
        }
    }
    struct buf line;
    buf_init(&line, app->a);
    for (size_t k = 0; k < keys.len && k < 5; k++) {
        const struct tmail_key *key = &keys.items[k];
        struct tmail_message m;
        bool found = false;
        struct tmail_err err;
        if (tmail_store_message(&app->store, buf_str(&app->accounts.items[key->account].id), buf_str(&key->folder),
                                key->uid, &m, &found, app->a, &err) != status_ok ||
            !found) {
            continue;
        }
        // The address, not a name the sender chose: anyone can call themselves anything.
        buf_clear(&line);
        buf_put(&line, buf_str(&m.summary.from.addr));
        buf_put(&line, STR(" · "));
        buf_put(&line, m.summary.subject.len == 0 ? STR("(no subject)") : buf_str(&m.summary.subject));
        buf_put(&line, STR(" · "));
        tmail_app_folder_path(app, key->account, buf_str(&key->folder), &line);
        tmail_bufs_push(out, buf_str(&line), app->a);
        tmail_message_drop(&m);
    }
    size_t count = p->action == agents_undo ? p->undo.messages.len : keys.len;
    if (count > 5) {
        buf_clear(&line);
        buf_format(&line, "and %zu more", count - 5);
        tmail_bufs_push(out, buf_str(&line), app->a);
    }
    buf_drop(&line);
    tmail_keys_drop(&keys);
}

// Makes an agent's change, as the user's keys would: kept as a change that's the agent's, which z
// undoes. out: the answer's JSON, or why not.
// Makes p's change as one change by who, said on the status line; its answer in out, and what was
// done appended to done (unless nullptr).
static bool agents_apply(struct tmail_app *app, str who, struct agents_plan *p, struct buf *out, struct buf *done_out) {
    int64_t before = 0;
    (void)tmail_app_keep_change(app, &before);
    size_t count = agents_plan_count(p);
    struct decl_json_writer w;
    switch (p->action) {
    case agents_undo: {
        struct buf what;
        buf_init(&what, app->a);
        tmail_app_describe(app, &p->undo, &what);
        if (!tmail_app_undo(app, &p->undo)) {
            // Said why on the status line.
            buf_put(out, app->has_status ? buf_str(&app->status.text) : STR("That change can't be undone"));
            buf_drop(&what);
            return false;
        }
        agents_spend(app, count, 0);
        tmail_app_infof(app, "%.*s undid this: %.*s", (int)who.len, who.ptr, (int)what.len, what.ptr);
        decl_json_writer_init(&w, out, decl_json_compact);
        decl_json_object_begin(&w);
        decl_json_key(&w, STR("done"));
        struct buf done;
        buf_init(&done, app->a);
        buf_put(&done, STR("undid this: "));
        buf_put(&done, buf_str(&what));
        decl_json_string(&w, buf_str(&done));
        decl_json_object_end(&w);
        if (done_out != nullptr) {
            buf_put(done_out, buf_str(&done));
        }
        buf_drop(&done);
        buf_drop(&what);
        return true;
    }
    case agents_seen:
    case agents_flagged: {
        struct tmail_keys keys = {.a = app->a};
        for (size_t g = 0; g < p->groups.len; g++) {
            const struct tmail_group *group = &p->groups.items[g];
            for (size_t k = 0; k < group->uids.len; k++) {
                tmail_keys_add(&keys, group->account, buf_str(&group->folder), group->uids.items[k], app->a);
            }
        }
        tmail_app_change_flag(app, keys.items, keys.len,
                              p->action == agents_seen ? tmail_flag_seen : tmail_flag_flagged, p->on);
        tmail_keys_drop(&keys);
        break;
    }
    case agents_tag:
        (void)tmail_app_change_tag(app, &p->groups, buf_str(&p->tag), p->on);
        break;
    case agents_move:
        for (size_t g = 0; g < p->groups.len; g++) {
            const struct tmail_group *group = &p->groups.items[g];
            tmail_app_move_messages(app, group->account, buf_str(&group->folder), group->uids.items, group->uids.len,
                                    buf_str(&p->targets.items[g]));
        }
        break;
    case agents_unsubscribing:
        buf_put(out, STR("That isn't a change"));
        return false;
    }
    if (app->has_change) {
        buf_clear(&app->change.who);
        buf_put(&app->change.who, who);
    }
    int64_t id = 0;
    bool kept = tmail_app_keep_change(app, &id);
    agents_spend(app, count, p->trash);
    struct buf done;
    buf_init(&done, app->a);
    struct tmail_change change;
    bool found = false;
    struct tmail_err err;
    if (kept && tmail_store_change(&app->store, id, &change, &found, app->a, &err) == status_ok && found) {
        tmail_app_describe(app, &change, &done);
        tmail_change_drop(&change);
    } else {
        buf_put(&done, buf_str(&p->what));
    }
    tmail_app_infof(app, "%.*s: %.*s · z undoes", (int)who.len, who.ptr, (int)done.len, done.ptr);
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("change"));
    if (kept) {
        decl_json_i64(&w, id);
    } else {
        decl_json_null(&w);
    }
    decl_json_key(&w, STR("done"));
    decl_json_string(&w, buf_str(&done));
    decl_json_object_end(&w);
    if (done_out != nullptr) {
        buf_put(done_out, buf_str(&done));
    }
    buf_drop(&done);
    return true;
}

void tmail_app_question_drop(struct tmail_app_question *ask) {
    buf_drop(&ask->who);
    buf_drop(&ask->what);
    tmail_bufs_drop(&ask->which);
    tmail_agent_request_drop(&ask->request);
    if (ask->reply != nullptr) {
        tmail_agent_reply_unref(ask->reply);
    }
}

// Takes ask n off the list, into out.
static void agents_ask_take(struct tmail_app *app, size_t n, struct tmail_app_question *out) {
    *out = app->agent_asks.items[n];
    for (size_t k = n + 1; k < app->agent_asks.len; k++) {
        app->agent_asks.items[k - 1] = app->agent_asks.items[k];
    }
    app->agent_asks.len--;
}

// An agent's change (app.rs's on_agent, call.changes()): checked, then asked about or made.
static void agents_change(struct tmail_app *app, struct tmail_agent_request *request, struct tmail_agent_reply *reply) {
    struct buf who;
    buf_init(&who, app->a);
    tmail_agent_shown_client(buf_str(&request->client), &who);
    agents_spent_recent(app);
    struct agents_plan plan;
    agents_plan_init(&plan, app->a);
    struct buf out;
    buf_init(&out, app->a);
    if (!agents_plan(app, &request->call, &plan, &out)) {
        tmail_agent_answer_error(reply, buf_str(&out));
    } else if (app->settings.confirm_agents) {
        struct buf asks;
        buf_init(&asks, app->a);
        buf_format(&asks, "asks to %.*s: answer in tuimail", (int)plan.what.len, plan.what.ptr);
        agents_note(app, buf_str(&who), STR(""), buf_str(&asks));
        buf_drop(&asks);
        struct tmail_app_question *ask = DECL_PUSH(app->agent_asks, app->a);
        *ask = (struct tmail_app_question){
            .id = ++app->next_ask,
            .which = {.a = app->a},
            .undoable = plan.action != agents_unsubscribing,
            .request = *request,
            .reply = reply,
            .at = platform_timer_ms(),
        };
        *request = (struct tmail_agent_request){0};
        reply = nullptr;
        ask->who = who;
        buf_init(&who, app->a);
        buf_init(&ask->what, app->a);
        buf_put(&ask->what, buf_str(&plan.what));
        agents_plan_lines(app, &plan, &ask->which);
        tmail_app_ask_agents(app);
    } else if (plan.action == agents_unsubscribing) {
        agents_unsubscribe(app, buf_str(&who), &plan.keys, reply);
        reply = nullptr;
    } else {
        struct buf done;
        buf_init(&done, app->a);
        bool ok = agents_apply(app, buf_str(&who), &plan, &out, &done);
        if (ok) {
            tmail_notifier_add(&app->notifier, STR(""), buf_str(&who), buf_str(&done));
        }
        buf_drop(&done);
        agents_answer(reply, ok, &out);
    }
    buf_drop(&out);
    agents_plan_drop(&plan);
    buf_drop(&who);
    tmail_agent_request_drop(request);
    if (reply != nullptr) {
        tmail_agent_reply_unref(reply);
    }
}

void tmail_app_ask_agents(struct tmail_app *app) {
    agents_reads_late(app);
    agents_unsubscribes_late(app);
    uint64_t now = platform_timer_ms();
    size_t k = 0;
    while (k < app->agent_asks.len) {
        struct tmail_app_question *ask = &app->agent_asks.items[k];
        if (!tmail_agent_reply_gone(ask->reply) && now - ask->at < (uint64_t)TMAIL_AGENT_ASK_FOR_MS) {
            k++;
            continue;
        }
        struct tmail_app_question late;
        agents_ask_take(app, k, &late);
        tmail_agent_answer_error(late.reply, STR("The user didn't answer in time"));
        if (app->confirm != nullptr && app->confirm->kind == tmail_confirm_agent && app->confirm->ask == late.id) {
            tmail_app_confirm_close(app);
        }
        tmail_app_question_drop(&late);
    }
    if (tmail_app_nothing_open(app) && app->agent_asks.len > 0) {
        struct tmail_confirm c = {.kind = tmail_confirm_agent, .ask = app->agent_asks.items[0].id};
        buf_init(&c.folder, app->a);
        tmail_app_ask(app, &c);
    }
}

bool tmail_app_nothing_open(const struct tmail_app *app) {
    return app->confirm == nullptr && app->composer == nullptr && app->prompt == nullptr && app->picker == nullptr &&
           !app->has_help;
}

void tmail_app_agent_answer(struct tmail_app *app, uint64_t id, bool yes) {
    size_t n = 0;
    while (n < app->agent_asks.len && app->agent_asks.items[n].id != id) {
        n++;
    }
    if (n == app->agent_asks.len) {
        return;
    }
    struct tmail_app_question ask;
    agents_ask_take(app, n, &ask);
    struct buf out;
    buf_init(&out, app->a);
    bool ok = false;
    if (yes) {
        agents_spent_recent(app);
        struct agents_plan plan;
        agents_plan_init(&plan, app->a);
        ok = agents_plan(app, &ask.request.call, &plan, &out);
        if (ok && plan.action == agents_unsubscribing) {
            agents_unsubscribe(app, buf_str(&ask.who), &plan.keys, ask.reply);
            ask.reply = nullptr;
        } else if (ok) {
            ok = agents_apply(app, buf_str(&ask.who), &plan, &out, nullptr);
        }
        agents_plan_drop(&plan);
    } else {
        tmail_app_infof(app, "%.*s wasn't let %.*s", (int)ask.who.len, ask.who.ptr, (int)ask.what.len, ask.what.ptr);
        buf_put(&out, STR("The user said no. Don't do it another way, or ask again unless they want it."));
    }
    if (ask.reply != nullptr) {
        agents_answer(ask.reply, ok, &out);
    }
    buf_drop(&out);
    tmail_app_question_drop(&ask);
}

void tmail_app_folder_path(const struct tmail_app *app, size_t i, str folder, struct buf *out) {
    const struct tmail_folder *f =
        i < app->accounts.len ? agents_folder_named(&app->accounts.items[i], folder) : nullptr;
    if (f != nullptr && f->role != tmail_folder_inbox) {
        tmail_one_line(buf_str(&f->shown), 80, out);
    } else {
        tmail_app_folder_name(app, i, folder, out);
    }
}

// --- Asked ------------------------------------------------------------------------------------------

void tmail_app_on_agent(struct tmail_app *app, struct tmail_agent_request *request, struct tmail_agent_reply *reply) {
    struct tmail_agent_call *call = &request->call;
    struct buf out;
    buf_init(&out, app->a);
    bool ok = false;
    switch (call->tool) {
    case tmail_agent_mark_read:
    case tmail_agent_star:
    case tmail_agent_set_tag:
    case tmail_agent_move_messages:
    case tmail_agent_mark_spam:
    case tmail_agent_move_to_trash:
    case tmail_agent_undo_change:
    case tmail_agent_unsubscribe:
        buf_drop(&out);
        agents_change(app, request, reply);
        return;
    case tmail_agent_list_accounts:
        agents_accounts(app, &out);
        ok = true;
        break;
    case tmail_agent_list_folders:
        ok = agents_folders(app, buf_str(&tmail_agent_folder_of(call)->account), &out);
        break;
    case tmail_agent_search_messages:
        ok = agents_search(app, tmail_agent_search_of(call), &out);
        break;
    case tmail_agent_list_changes:
        agents_changes(app, tmail_agent_changes_of(call), &out);
        ok = true;
        break;
    case tmail_agent_release_ready:
        buf_put(&out, STR("That isn't something tuimail does"));
        break;
    case tmail_agent_read_message:
        agents_read(app, tmail_agent_read_of(call), reply);
        tmail_agent_request_drop(request);
        buf_drop(&out);
        return;
    case tmail_agent_read_archived:
        agents_read_archived(app, tmail_agent_read_of(call), reply);
        tmail_agent_request_drop(request);
        buf_drop(&out);
        return;
    case tmail_agent_search_archive:
        agents_search_archive(app, tmail_agent_archive_search_of(call), reply);
        tmail_agent_request_drop(request);
        buf_drop(&out);
        return;
    case tmail_agent_save_attachment: {
        struct buf who;
        buf_init(&who, app->a);
        tmail_agent_shown_client(buf_str(&request->client), &who);
        agents_save(app, tmail_agent_save_of(call), buf_str(&who), reply);
        buf_drop(&who);
        tmail_agent_request_drop(request);
        buf_drop(&out);
        return;
    }
    }
    agents_answer(reply, ok, &out);
    buf_drop(&out);
    tmail_agent_request_drop(request);
    tmail_agent_reply_unref(reply);
}

void tmail_app_on_agent_event(struct tmail_app *app, struct tmail_app_event *e) {
    // at-update's word, not an agent's: it reads and changes no mail, so the agents' rules aren't
    // asked.
    if (e->request.call.tool == tmail_agent_release_ready) {
        // The demo isn't the installed mail window.
        if (!app->demo) {
            app->release.ready = true;
        }
        tmail_agent_answer_ok(e->reply, STR("{\"release\":\"ready\"}"));
        return;
    }
    // Answered only while agents are let in: turned off in another tuimail, or in settings.toml,
    // counts too.
    if (tmail_app_agents_allowed(app)) {
        // Taken from the event: a change asked about keeps them until the user answers.
        struct tmail_agent_request request = e->request;
        e->request = (struct tmail_agent_request){0};
        struct tmail_agent_reply *reply = e->reply;
        e->reply = nullptr;
        tmail_app_on_agent(app, &request, reply);
    } else {
        tmail_agent_answer_error(e->reply, STR("The user turned AI agents off"));
    }
}
