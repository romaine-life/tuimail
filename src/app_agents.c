// What the app answers AI agents (app.rs's App: listen_for_agents, agents_allowed, on_agent and the
// reads: agent_accounts, agent_folders, agent_search, agent_changes, fetch_older_for_agent).
// Answers are JSON as serde_json writes the Rust's json! values: an object's keys sorted (no
// preserve_order), nulls kept.
//
// Chunk 11a (ORD-456): the reads. Changes (agent_plan, agent_apply and the questions), reading a
// message, saving an attachment, the archive and unsubscribing come after it, and until then are
// refused as tuimail not doing them yet.
#include "app.h"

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
    if (wanted && app->agents == nullptr) {
        struct buf socket;
        buf_init(&socket, app->a);
        tmail_agent_socket(buf_str(&app->data_dir), app->demo, &socket);
        bool held = false;
        struct tmail_err err;
        struct tmail_agent_listener *l = nullptr;
        struct tmail_agent_sink sink = {.self = app->events, .ask = agents_sink};
        if (tmail_agent_listen(buf_str(&socket), sink, &l, &held, &err) == status_ok) {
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

// --- Asked ------------------------------------------------------------------------------------------

void tmail_app_on_agent(struct tmail_app *app, struct tmail_agent_request *request, struct tmail_agent_reply *reply) {
    struct tmail_agent_call *call = &request->call;
    struct buf out;
    buf_init(&out, app->a);
    bool ok = false;
    switch (call->tool) {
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
    // Changes, reads of a message, attachments, the archive and unsubscribing: chunk 11's later
    // pieces (ORD-362).
    case tmail_agent_read_message:
    case tmail_agent_mark_read:
    case tmail_agent_star:
    case tmail_agent_set_tag:
    case tmail_agent_move_messages:
    case tmail_agent_mark_spam:
    case tmail_agent_move_to_trash:
    case tmail_agent_undo_change:
    case tmail_agent_unsubscribe:
    case tmail_agent_search_archive:
    case tmail_agent_read_archived:
    case tmail_agent_save_attachment:
        buf_put(&out, STR("That isn't something this tuimail does yet"));
        break;
    }
    agents_answer(reply, ok, &out);
    buf_drop(&out);
}

void tmail_app_on_agent_event(struct tmail_app *app, struct tmail_app_event *e) {
    // at-update's word, not an agent's: it reads and changes no mail, so the agents' rules aren't
    // asked.
    if (e->request.call.tool == tmail_agent_release_ready) {
        app->release_ready = true;
        tmail_agent_answer_ok(e->reply, STR("{\"release\":\"ready\"}"));
        return;
    }
    // Answered only while agents are let in: turned off in another tuimail, or in settings.toml,
    // counts too.
    if (tmail_app_agents_allowed(app)) {
        tmail_app_on_agent(app, &e->request, e->reply);
    } else {
        tmail_agent_answer_error(e->reply, STR("The user turned AI agents off"));
    }
}
