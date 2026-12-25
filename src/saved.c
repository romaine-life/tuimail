// tuimail's save (ORD-707, ORD-692; kb c-world-app-save-in-the-language), declared in gen/save/:
// where the person was and what they were writing, which nothing else keeps, and the settings
// changed on the settings tab (Settings, whose defaults are declared there). The mail and the
// folders are in tuimail's records and the accounts in ix/secrets, and a start reads them again; what's
// here is the place, the focus, the list's cursor and marks, the search, the sidebar, the message
// open in the reader and the message being written.
//
// ix/save keeps it in tuimail.save, a mapped file in the world's saves folder. The run's loop
// checkpoints it after each turn (run.c), writing only when it changed, never on a timer; the
// start reads it back before the first frame (entry.c). Nothing in it names this PC: an account is
// its id, never its place in accounts.toml. A restore never fails: an account or folder that is
// gone falls back to all inboxes, a message that is gone (or a folder made again on the server,
// another UIDVALIDITY) to none, and a reply whose message is gone marks nothing answered once it's
// sent. The log holds static words only (CLAUDE.md's Security), so a save's failure is logged by
// what was being done, never by its text.
//
// It also lists what the OS holds for tuimail (ORD-728): the agent listener, and the listener of a
// sign-in waiting in the browser, each kept with ix/save under a token while tuimail holds it. A
// release hands what the newest save lists to the next build: its start takes them here, the agent
// listener then answering on the socket it was given (tmail_app_listen_for_agents) and the sign-in
// going on waiting for the same browser. After a crash nothing came across: the agent listener is
// made again, and the sign-in is given up and said so.
#include "app.h"

#include "decl.h"
#include "save.h"

#include "platform/hand.h"
#include "platform/system.h"
#include "save/save.h"
#include "save/save.inc"
#include "platform/core.h"

struct tmail_saving {
    struct save_file file;
    struct tmail_saved_save *last; // what was written last (nullptr: nothing yet), to write only a change
    bool failed;             // a write failed, and was said
    // The handles kept with ix/save (ORD-728), by the socket each is (-1 for none) and its token.
    intptr_t agents_socket;
    uint64_t agents_token;
    intptr_t agents_taken; // the agent listener a release handed across, till it's listened on; -1
    intptr_t sign_in_sockets[2];
    uint64_t sign_in_tokens[2];
    size_t sign_in_len;
};

// --- The handles (ORD-728) ------------------------------------------------------------------------

static void saved_keep(struct tmail_saving *sv, intptr_t socket, uint64_t *token) {
    struct error err;
    if (save_handle_keep(&sv->file, (struct platform_handle){platform_handle_socket, socket}, token, &err) !=
        status_ok) {
        *token = 0;
        tmail_log_failed(STR("keeping a listener for a release"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
    }
}

static void saved_forget(struct tmail_saving *sv, uint64_t *token) {
    if (*token != 0) {
        save_handle_forget(&sv->file, *token);
        *token = 0;
    }
}

// Keeps what tuimail listens on now, and forgets what it no longer does.
static void saved_handles_keep(struct tmail_app *app, struct tmail_saving *sv) {
    intptr_t agents = app->agents != nullptr ? tmail_agent_listener_socket(app->agents) : -1;
    if (agents != sv->agents_socket) {
        saved_forget(sv, &sv->agents_token);
        sv->agents_socket = agents;
        if (agents != -1) {
            saved_keep(sv, agents, &sv->agents_token);
        }
    }
    intptr_t sockets[2] = {-1, -1};
    size_t n = tmail_app_sign_in_sockets(app, sockets);
    n = n < 2 ? n : 2;
    bool same = n == sv->sign_in_len;
    for (size_t i = 0; same && i < n; i++) {
        same = sockets[i] == sv->sign_in_sockets[i];
    }
    if (!same) {
        for (size_t i = 0; i < sv->sign_in_len && i < 2; i++) {
            saved_forget(sv, &sv->sign_in_tokens[i]);
        }
        sv->sign_in_len = n;
        for (size_t i = 0; i < n; i++) {
            sv->sign_in_sockets[i] = sockets[i];
            saved_keep(sv, sockets[i], &sv->sign_in_tokens[i]);
        }
    }
}

static struct tmail_saved_save_handle *saved_handle_new(struct allocator *a, uint64_t token) {
    struct tmail_saved_save_handle *h = lang_new(a, &tmail_saved_save_handle_desc);
    h->token = token;
    h->kind = platform_handle_socket;
    return h;
}

// The handles kept, into out.
static void saved_handles_fill(struct tmail_app *app, struct allocator *a, struct tmail_saved_save *out) {
    struct tmail_saving *sv = app->saving;
    if (sv == nullptr) {
        return;
    }
    if (sv->agents_token != 0) {
        out->agents = saved_handle_new(a, sv->agents_token);
    }
    struct tmail_app_sign_in_kept k;
    if (sv->sign_in_len == 0 || !tmail_app_sign_in_kept(app, a, &k)) {
        return;
    }
    struct tmail_saved_sign_in *in = lang_new(a, &tmail_saved_sign_in_desc);
    in->account = k.account;
    in->state = k.k.state;
    in->verifier = k.k.verifier;
    in->redirect = k.k.redirect;
    in->port = k.k.port;
    in->until_ms = k.until_ms;
    for (size_t i = 0; i < sv->sign_in_len; i++) {
        if (sv->sign_in_tokens[i] != 0) {
            struct tmail_saved_save_handle *h = lang_list_push(a, &tmail_saved_save_handle_desc, &in->listeners);
            h->token = sv->sign_in_tokens[i];
            h->kind = platform_handle_socket;
        }
    }
    out->sign_in = in;
}

// What a release handed across for what s lists, taken: the agent listener for the loop to listen
// on, and a sign-in waiting in the browser, gone on with.
static void saved_handles_take(struct tmail_app *app, struct tmail_saving *sv, const struct tmail_saved_save *s) {
    struct platform_handle h;
    if (s->agents != nullptr && save_handle_take(&sv->file, s->agents->token, platform_handle_socket, &h)) {
        sv->agents_taken = h.value;
        sv->agents_socket = h.value;
        sv->agents_token = s->agents->token;
    }
    const struct tmail_saved_sign_in *in = s->sign_in;
    if (in == nullptr) {
        return;
    }
    struct tmail_sign_in_kept k = {
        .state = in->state, .verifier = in->verifier, .redirect = in->redirect, .port = (uint16_t)in->port};
    uint64_t tokens[2] = {0};
    for (size_t i = 0; i < in->listeners.len && k.sockets_len < 2; i++) {
        uint64_t token = in->listeners.items[i].token;
        if (save_handle_take(&sv->file, token, platform_handle_socket, &h)) {
            tokens[k.sockets_len] = token;
            k.sockets[k.sockets_len++] = h.value;
        }
    }
    int64_t left = in->until_ms - platform_unix_ms();
    size_t account = 0;
    bool went_on = false;
    if (k.sockets_len > 0 && left > 0 && in->port <= UINT16_MAX &&
        tmail_app_account_index(app, in->account, &account)) {
        // Closes what came when it can't go on.
        went_on = tmail_app_sign_in_resume(app, account, &k, in->until_ms);
    } else {
        for (size_t i = 0; i < k.sockets_len; i++) {
            platform_handle_close((struct platform_handle){platform_handle_socket, k.sockets[i]});
        }
    }
    if (went_on) {
        sv->sign_in_len = k.sockets_len;
        for (size_t i = 0; i < k.sockets_len; i++) {
            sv->sign_in_sockets[i] = k.sockets[i];
            sv->sign_in_tokens[i] = tokens[i];
        }
        tmail_app_info(app, STR("Still waiting for your browser to finish signing in"));
        return;
    }
    // Not gone on with: what came is closed, and forgotten.
    for (size_t i = 0; i < k.sockets_len; i++) {
        save_handle_forget(&sv->file, tokens[i]);
    }
    if (left > 0) {
        tmail_app_error(app, STR("A sign-in waiting in your browser was lost: sign in again"));
    }
}

intptr_t tmail_saved_agents_taken(struct tmail_app *app) {
    struct tmail_saving *sv = app->saving;
    if (sv == nullptr) {
        return -1;
    }
    intptr_t taken = sv->agents_taken;
    sv->agents_taken = -1;
    return taken;
}

// --- Filling it from the app ----------------------------------------------------------------------

static enum tmail_saved_focus saved_focus_saved(enum tmail_focus f) {
    switch (f) {
    case tmail_focus_sidebar:
        return tmail_saved_focus_sidebar;
    case tmail_focus_reader:
        return tmail_saved_focus_reader;
    case tmail_focus_list:
        break;
    }
    return tmail_saved_focus_list;
}

static enum tmail_saved_compose_kind saved_kind_saved(enum tmail_compose_kind k) {
    switch (k) {
    case tmail_compose_reply:
        return tmail_saved_compose_reply;
    case tmail_compose_forward:
        return tmail_saved_compose_forward;
    case tmail_compose_draft:
        return tmail_saved_compose_draft;
    case tmail_compose_new:
        break;
    }
    return tmail_saved_compose_new;
}

static enum tmail_saved_field saved_field_saved(enum tmail_field f) {
    switch (f) {
    case tmail_field_from:
        return tmail_saved_field_from;
    case tmail_field_to:
        return tmail_saved_field_to;
    case tmail_field_cc:
        return tmail_saved_field_cc;
    case tmail_field_bcc:
        return tmail_saved_field_bcc;
    case tmail_field_subject:
        return tmail_saved_field_subject;
    case tmail_field_files:
        return tmail_saved_field_files;
    case tmail_field_body:
        break;
    }
    return tmail_saved_field_body;
}

static enum tmail_saved_row_kind saved_row_saved(enum tmail_row_kind k) {
    switch (k) {
    case tmail_row_account:
        return tmail_saved_row_account;
    case tmail_row_folder:
        return tmail_saved_row_folder;
    case tmail_row_add:
        return tmail_saved_row_add;
    case tmail_row_all_inboxes:
        break;
    }
    return tmail_saved_row_all_inboxes;
}

static str saved_account_id(const struct tmail_app *app, size_t account) {
    return buf_str(&app->accounts.items[account].id);
}

// m as account's message in folder, read under uidvalidity.
static void saved_message_put(struct tmail_saved_message *m, const struct tmail_app *app, struct allocator *a, size_t account,
                        str folder, uint32_t uidvalidity, uint32_t uid) {
    m->account = lang_str_copy(a, saved_account_id(app, account));
    m->folder = lang_str_copy(a, folder);
    m->uidvalidity = uidvalidity;
    m->uid = uid;
}

// A new message for account's message in folder, read under the folder's UIDVALIDITY now; nullptr
// when the account isn't here.
static struct tmail_saved_message *saved_message_new(struct tmail_app *app, struct allocator *a, size_t account, str folder,
                                         uint32_t uid) {
    if (account >= app->accounts.len) return nullptr;
    struct tmail_saved_message *m = lang_new(a, &tmail_saved_message_desc);
    saved_message_put(m, app, a, account, folder, tmail_app_uidvalidity_saved(app, account, folder), uid);
    return m;
}

static struct tmail_saved_message *saved_kept_new(struct tmail_app *app, struct allocator *a, const struct tmail_kept *k) {
    if (!k->has || k->account >= app->accounts.len) return nullptr;
    struct tmail_saved_message *m = lang_new(a, &tmail_saved_message_desc);
    saved_message_put(m, app, a, k->account, buf_str(&k->folder), k->uidvalidity, k->uid);
    return m;
}

static uint32_t saved_clamp32(size_t n) {
    return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}

static struct tmail_saved_composer *saved_composer_new(struct tmail_app *app, struct allocator *a) {
    const struct tmail_composer *c = app->composer;
    if (c == nullptr || c->account >= app->accounts.len) return nullptr;
    struct tmail_saved_composer *out = lang_new(a, &tmail_saved_composer_desc);
    struct tmail_draft d;
    tmail_composer_draft(c, &d);
    out->account = lang_str_copy(a, saved_account_id(app, c->account));
    out->kind = saved_kind_saved(c->kind);
    out->to = lang_str_copy(a, buf_str(&d.to));
    out->cc = lang_str_copy(a, buf_str(&d.cc));
    out->bcc = lang_str_copy(a, buf_str(&d.bcc));
    out->subject = lang_str_copy(a, buf_str(&d.subject));
    out->body = lang_str_copy(a, buf_str(&d.body));
    tmail_draft_drop(&d);
    out->field = saved_field_saved(c->field);
    out->body_row = saved_clamp32(c->body.cursor.row);
    out->body_col = saved_clamp32(c->body.cursor.col);
    for (size_t i = 0; i < c->files.len; i++) {
        const struct tmail_draft_file *f = &c->files.items[i];
        struct tmail_saved_file *saved = lang_list_push(a, &tmail_saved_file_desc, &out->files);
        saved->on_disk = f->on_disk;
        saved->path = lang_str_copy(a, buf_str(&f->path));
        saved->name = lang_str_copy(a, buf_str(&f->name));
        saved->mime = lang_str_copy(a, buf_str(&f->mime));
        saved->bytes = lang_str_copy(a, buf_str(&f->bytes));
    }
    out->attachment = c->attachment;
    out->in_reply_to = lang_str_copy(a, buf_str(&c->in_reply_to));
    out->references = lang_str_copy(a, buf_str(&c->references));
    out->replying = saved_kept_new(app, a, &c->replying);
    out->draft_of = saved_kept_new(app, a, &c->draft_of);
    out->start = c->start;
    out->sending = c->sending || c->tried.len > 0;
    return out;
}

void tmail_saved_fill(struct tmail_app *app, struct allocator *a, struct tmail_saved_save *out) {
    *out = (struct tmail_saved_save){0};
    out->place = lang_new(a, &tmail_saved_place_desc);
    out->place->all_inboxes = app->place.all_inboxes || app->place.account >= app->accounts.len;
    if (!out->place->all_inboxes) {
        out->place->account = lang_str_copy(a, saved_account_id(app, app->place.account));
        out->place->folder = lang_str_copy(a, buf_str(&app->place.folder));
    }
    out->focus = saved_focus_saved(app->focus);
    const struct tmail_item *it = tmail_app_selected_item(app);
    if (it != nullptr) {
        out->selected = saved_message_new(app, a, it->account, buf_str(&it->message.folder), it->message.uid);
    }
    out->list_scroll = app->list_scroll;
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    if (app->sidebar_selected < rows.len) {
        const struct tmail_row *row = &rows.items[app->sidebar_selected];
        out->sidebar = lang_new(a, &tmail_saved_row_desc);
        out->sidebar->kind = saved_row_saved(row->kind);
        if ((row->kind == tmail_row_account || row->kind == tmail_row_folder) && row->account < app->accounts.len) {
            const struct tmail_app_account *acc = &app->accounts.items[row->account];
            out->sidebar->account = lang_str_copy(a, buf_str(&acc->id));
            if (row->kind == tmail_row_folder && row->folder < acc->folders.len) {
                out->sidebar->folder = lang_str_copy(a, buf_str(&acc->folders.items[row->folder].name));
            }
        }
    }
    tmail_rows_drop(&rows);
    for (size_t i = 0; i < app->accounts.len; i++) {
        if (!app->accounts.items[i].expanded) lang_strs_push(a, &out->collapsed, saved_account_id(app, i));
    }
    out->searching = app->has_search;
    if (app->has_search) out->search = lang_str_copy(a, buf_str(&app->search));
    for (size_t i = 0; i < app->marked.len; i++) {
        const struct tmail_key *k = &app->marked.items[i];
        if (k->account >= app->accounts.len) continue;
        struct tmail_saved_message *m = lang_list_push(a, &tmail_saved_message_desc, &out->marked);
        str folder = buf_str(&k->folder);
        saved_message_put(m, app, a, k->account, folder, tmail_app_uidvalidity_saved(app, k->account, folder), k->uid);
    }
    const struct tmail_app_reader *r = app->reader;
    if (r != nullptr) {
        struct tmail_saved_message *m = saved_message_new(app, a, r->account, buf_str(&r->folder), r->uid);
        if (m != nullptr) {
            out->reader = lang_new(a, &tmail_saved_reader_desc);
            out->reader->message = m;
            out->reader->scroll = r->scroll;
            out->reader->chosen = r->has_plain;
            out->reader->plain = r->has_plain && r->plain;
        }
    }
    out->composer = saved_composer_new(app, a);
    saved_handles_fill(app, a, out);
    if (app->settings_kept != nullptr) {
        out->settings = lang_copy(a, &tmail_saved_settings_desc, app->settings_kept);
    }
    for (size_t i = 0; i < app->keychain_carried.len; i++) {
        lang_strs_push(a, &out->keychain_carried, buf_str(&app->keychain_carried.items[i]));
    }
}

// --- Restoring it -----------------------------------------------------------------------------------

static enum tmail_compose_kind saved_kind_restored(enum tmail_saved_compose_kind k) {
    switch (k) {
    case tmail_saved_compose_reply:
        return tmail_compose_reply;
    case tmail_saved_compose_forward:
        return tmail_compose_forward;
    case tmail_saved_compose_draft:
        return tmail_compose_draft;
    case tmail_saved_compose_new:
        break;
    }
    return tmail_compose_new;
}

static enum tmail_field saved_field_restored(enum tmail_saved_field f) {
    switch (f) {
    case tmail_saved_field_from:
        return tmail_field_from;
    case tmail_saved_field_to:
        return tmail_field_to;
    case tmail_saved_field_cc:
        return tmail_field_cc;
    case tmail_saved_field_bcc:
        return tmail_field_bcc;
    case tmail_saved_field_subject:
        return tmail_field_subject;
    case tmail_saved_field_files:
        return tmail_field_files;
    case tmail_saved_field_body:
        break;
    }
    return tmail_field_body;
}

// The account m is in, if it's here and m's UID still means its message there.
static bool saved_message_here(struct tmail_app *app, const struct tmail_saved_message *m, size_t *account) {
    if (m == nullptr || !tmail_app_account_index(app, m->account, account)) return false;
    uint32_t now = tmail_app_uidvalidity(app, *account, m->folder);
    return m->uidvalidity == 0 || now == 0 || now == m->uidvalidity;
}

// Where m is in the list, if it's listed.
static bool saved_listed(struct tmail_app *app, const struct tmail_saved_message *m, size_t *at) {
    size_t account = 0;
    if (!saved_message_here(app, m, &account)) return false;
    for (size_t i = 0; i < app->items.len; i++) {
        const struct tmail_item *it = &app->items.items[i];
        if (it->account == account && it->message.uid == m->uid && str_eq(buf_str(&it->message.folder), m->folder)) {
            *at = i;
            return true;
        }
    }
    return false;
}

static bool saved_has_folder(const struct tmail_app_account *acc, str name) {
    for (size_t i = 0; i < acc->folders.len; i++) {
        if (str_eq(buf_str(&acc->folders.items[i].name), name)) return true;
    }
    return false;
}

static void saved_place_restore(struct tmail_app *app, const struct tmail_saved_place *p) {
    struct tmail_app_place place = {.all_inboxes = true};
    size_t account = 0;
    str folder = {0};
    if (p != nullptr && !p->all_inboxes && tmail_app_account_index(app, p->account, &account) &&
        saved_has_folder(&app->accounts.items[account], p->folder)) {
        place = (struct tmail_app_place){.all_inboxes = false, .account = account};
        folder = p->folder;
    }
    buf_init(&place.folder, app->a);
    buf_put(&place.folder, folder);
    tmail_app_open_place(app, &place);
}

static bool saved_row_is(const struct tmail_app *app, const struct tmail_row *row, const struct tmail_saved_row *saved) {
    if (saved_row_saved(row->kind) != saved->kind) return false;
    if (row->kind != tmail_row_account && row->kind != tmail_row_folder) return true;
    if (row->account >= app->accounts.len) return false;
    const struct tmail_app_account *acc = &app->accounts.items[row->account];
    if (!str_eq(buf_str(&acc->id), saved->account)) return false;
    return row->kind == tmail_row_account ||
           (row->folder < acc->folders.len && str_eq(buf_str(&acc->folders.items[row->folder].name), saved->folder));
}

static void saved_sidebar_restore(struct tmail_app *app, const struct tmail_saved_row *saved) {
    if (saved == nullptr) return;
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    for (size_t i = 0; i < rows.len; i++) {
        if (saved_row_is(app, &rows.items[i], saved)) {
            app->sidebar_selected = i;
            break;
        }
    }
    tmail_rows_drop(&rows);
}

static void saved_reader_restore(struct tmail_app *app, const struct tmail_saved_reader *saved) {
    size_t at = 0;
    if (saved == nullptr || !saved_listed(app, saved->message, &at)) return;
    size_t selected = app->selected;
    app->selected = at;
    tmail_app_open_selected(app, false);
    app->selected = selected;
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr) return;
    // A start shows it, not he: one he left unread stays so until he opens it.
    r->marked_read = true;
    r->scroll = saved->scroll;
    if (saved->chosen) {
        r->has_plain = true;
        r->plain = saved->plain;
        tmail_app_render(app);
    }
}

static void saved_kept_restore(struct tmail_app *app, const struct tmail_saved_message *m, struct tmail_kept *k) {
    size_t account = 0;
    if (saved_message_here(app, m, &account)) tmail_kept_set(k, account, m->folder, m->uidvalidity, m->uid, app->a);
}

static void saved_composer_restore(struct tmail_app *app, const struct tmail_saved_composer *saved) {
    if (saved == nullptr || app->accounts.len == 0) return;
    size_t account = 0;
    if (!tmail_app_account_index(app, saved->account, &account)) account = 0;
    struct tmail_draft d;
    tmail_draft_init(&d, app->a);
    buf_put(&d.to, saved->to);
    buf_put(&d.cc, saved->cc);
    buf_put(&d.bcc, saved->bcc);
    buf_put(&d.subject, saved->subject);
    buf_put(&d.body, saved->body);
    buf_put(&d.in_reply_to, saved->in_reply_to);
    buf_put(&d.references, saved->references);
    for (size_t i = 0; i < saved->files.len; i++) {
        const struct tmail_saved_file *f = &saved->files.items[i];
        struct tmail_draft_file *file = DECL_PUSH(d.files, app->a);
        tmail_draft_file_init(file, app->a);
        file->on_disk = f->on_disk;
        buf_put(&file->path, f->path);
        buf_put(&file->name, f->name);
        buf_put(&file->mime, f->mime);
        buf_put(&file->bytes, f->bytes);
    }
    tmail_app_compose(app, account, saved_kind_restored(saved->kind), &d);
    tmail_draft_drop(&d);
    struct tmail_composer *c = app->composer;
    // Only a field it has: Files only with files.
    enum tmail_field fields[TMAIL_FIELDS];
    size_t n = tmail_composer_fields(c, fields);
    enum tmail_field field = saved_field_restored(saved->field);
    for (size_t i = 0; i < n; i++) {
        if (fields[i] == field) c->field = field;
    }
    c->attachment = saved->attachment < c->files.len ? (size_t)saved->attachment : 0;
    uint16_t row = saved->body_row > UINT16_MAX ? UINT16_MAX : (uint16_t)saved->body_row;
    uint16_t col = saved->body_col > UINT16_MAX ? UINT16_MAX : (uint16_t)saved->body_col;
    tui_textarea_move_cursor(&c->body, TUI_JUMP(row, col));
    saved_kept_restore(app, saved->replying, &c->replying);
    saved_kept_restore(app, saved->draft_of, &c->draft_of);
    // Whether it changed since it opened, as before: closing it still asks.
    c->start = saved->start;
    if (saved->sending) {
        tmail_app_error(app, STR("This message was being sent, or may have been, when tuimail stopped: look in Sent, and "
                                 "at what E lists, before sending it again"));
    }
}

void tmail_saved_restore(struct tmail_app *app, const struct tmail_saved_save *s) {
    for (size_t i = 0; i < s->collapsed.len; i++) {
        size_t account = 0;
        if (tmail_app_account_index(app, s->collapsed.items[i], &account)) {
            app->accounts.items[account].expanded = false;
        }
    }
    saved_place_restore(app, s->place);
    if (s->searching) {
        app->has_search = true;
        buf_clear(&app->search);
        buf_put(&app->search, s->search);
        tmail_app_reload(app);
        tmail_app_search_server(app);
    }
    size_t at = 0;
    app->selected = saved_listed(app, s->selected, &at) ? at : 0;
    app->list_scroll = s->list_scroll < app->selected ? (size_t)s->list_scroll : app->selected;
    for (size_t i = 0; i < s->marked.len; i++) {
        const struct tmail_saved_message *m = &s->marked.items[i];
        size_t account = 0;
        if (saved_listed(app, m, &at) && saved_message_here(app, m, &account)) {
            tmail_keys_add(&app->marked, account, m->folder, m->uid, app->a);
        }
    }
    saved_sidebar_restore(app, s->sidebar);
    saved_reader_restore(app, s->reader);
    // A focus this build doesn't know is the list's.
    app->focus = tmail_focus_list;
    switch (s->focus) {
    case tmail_saved_focus_sidebar:
        app->focus = tmail_focus_sidebar;
        break;
    case tmail_saved_focus_reader:
        if (app->reader != nullptr) app->focus = tmail_focus_reader;
        break;
    case tmail_saved_focus_list:
        break;
    }
    saved_composer_restore(app, s->composer);
}

// --- The settings (Settings in the save) ------------------------------------------------------------

// The settings in force s says, as the app reads them. out must own nothing.
static void saved_settings_into(const struct tmail_saved_settings *s, struct tmail_settings *out, struct allocator *a) {
    *out = (struct tmail_settings){0};
    buf_init(&out->theme, a);
    buf_put(&out->theme, s->theme);
    out->icons = s->icons == tmail_saved_icons_nerd    ? tmail_icon_mode_nerd
                 : s->icons == tmail_saved_icons_plain ? tmail_icon_mode_plain
                                                       : tmail_icon_mode_auto;
    out->notifications = tmail_notifications_auto;
    switch (s->notifications) {
    case tmail_saved_notifications_off:
        out->notifications = tmail_notifications_off;
        break;
    case tmail_saved_notifications_bell:
        out->notifications = tmail_notifications_bell;
        break;
    case tmail_saved_notifications_osc9:
        out->notifications = tmail_notifications_osc9;
        break;
    case tmail_saved_notifications_osc777:
        out->notifications = tmail_notifications_osc777;
        break;
    case tmail_saved_notifications_osc99:
        out->notifications = tmail_notifications_osc99;
        break;
    case tmail_saved_notifications_auto:
        break;
    }
    out->preview = s->preview;
    out->prefer_plain = s->prefer_plain;
    out->mark_read = s->mark_read;
    out->threads = s->threads;
    out->confirm_delete = s->confirm_delete;
    out->confirm_send = s->confirm_send;
    out->sidebar_width = (uint16_t)(s->sidebar_width > UINT16_MAX ? UINT16_MAX : s->sidebar_width);
    if (s->downloads.len > 0) {
        out->downloads.some = true;
        buf_init(&out->downloads.value, a);
        buf_put(&out->downloads.value, s->downloads);
    }
    out->agents = s->agents;
    out->confirm_agents = s->confirm_agents;
    out->agent_changes_per_hour = s->agent_changes_per_hour > SIZE_MAX ? SIZE_MAX : (size_t)s->agent_changes_per_hour;
}

void tmail_settings_init(struct tmail_settings *out, struct allocator *a) {
    saved_settings_into(&tmail_saved_settings_defaults, out, a);
}

// The settings kept in the save s are the app's: each changed one, else its default.
static void saved_settings_take(struct tmail_app *app, const struct tmail_saved_settings *kept) {
    lang_free(app->a, &tmail_saved_settings_desc, app->settings_kept);
    app->settings_kept = kept != nullptr ? lang_copy(app->a, &tmail_saved_settings_desc, kept) : nullptr;
    struct tmail_saved_settings now = tmail_saved_settings_of(app->settings_kept);
    struct tmail_settings settings;
    saved_settings_into(&now, &settings, app->a);
    decl_drop(&tmail_settings_decl, &app->settings);
    app->settings = settings;
    tmail_colors_drop(&app->colors);
    tmail_colors_named(buf_str(&app->settings.theme), &app->colors);
    app->icons = tmail_icons_pick(app->settings.icons);
}

// The kept settings as a save holds them, for a generated setter, and back.
static struct tmail_saved_save saved_settings_lend(struct tmail_app *app) {
    return (struct tmail_saved_save){.settings = app->settings_kept};
}

void tmail_saved_set_bool(struct tmail_app *app, str key, bool value) {
    struct tmail_saved_save save = saved_settings_lend(app);
    if (str_eq(key, STR("preview"))) {
        tmail_saved_settings_set_preview(app->a, &save, value);
    } else if (str_eq(key, STR("prefer_plain"))) {
        tmail_saved_settings_set_prefer_plain(app->a, &save, value);
    } else if (str_eq(key, STR("mark_read"))) {
        tmail_saved_settings_set_mark_read(app->a, &save, value);
    } else if (str_eq(key, STR("threads"))) {
        tmail_saved_settings_set_threads(app->a, &save, value);
    } else if (str_eq(key, STR("confirm_delete"))) {
        tmail_saved_settings_set_confirm_delete(app->a, &save, value);
    } else if (str_eq(key, STR("confirm_send"))) {
        tmail_saved_settings_set_confirm_send(app->a, &save, value);
    } else if (str_eq(key, STR("agents"))) {
        tmail_saved_settings_set_agents(app->a, &save, value);
    } else if (str_eq(key, STR("confirm_agents"))) {
        tmail_saved_settings_set_confirm_agents(app->a, &save, value);
    } else {
        fault("tuimail has no setting %.*s", (int)key.len, key.ptr);
    }
    app->settings_kept = save.settings;
    tmail_saved_checkpoint(app);
}

void tmail_saved_set_text(struct tmail_app *app, str key, str value) {
    struct tmail_saved_save save = saved_settings_lend(app);
    if (str_eq(key, STR("theme"))) {
        tmail_saved_settings_set_theme(app->a, &save, value);
    } else {
        fault("tuimail has no text setting %.*s", (int)key.len, key.ptr);
    }
    app->settings_kept = save.settings;
    tmail_saved_checkpoint(app);
}

void tmail_saved_set_notifications(struct tmail_app *app, enum tmail_notifications value) {
    struct tmail_saved_save save = saved_settings_lend(app);
    tmail_saved_settings_set_notifications(app->a, &save, value == tmail_notifications_off
                                                              ? tmail_saved_notifications_off
                                                              : tmail_saved_notifications_auto);
    app->settings_kept = save.settings;
    tmail_saved_checkpoint(app);
}

// --- The sign-ins Credential Manager kept, carried once into ix/secrets -------------------------------

static bool saved_carried(const struct tmail_app *app, str id) {
    for (size_t i = 0; i < app->keychain_carried.len; i++) {
        if (str_eq(buf_str(&app->keychain_carried.items[i]), id)) {
            return true;
        }
    }
    return false;
}

// Each account that signs in here and hasn't been carried yet: its old Credential Manager sign-in
// looked for once, kept in ix/secrets if there, and the account listed so it's never looked for again.
// A read that failed is tried again at the next start.
static void saved_carry_sign_ins(struct tmail_app *app) {
    if (!app->keychain || app->demo || !platform_credential_store()) {
        return;
    }
    bool changed = false;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        str id = buf_str(&acc->id);
        if (!tmail_oauth_built_in(&acc->account) || acc->account.password != tmail_password_keychain ||
            saved_carried(app, id)) {
            continue;
        }
        bool carried = false;
        struct tmail_err err;
        if (tmail_kept_token_carry(id, platform_credential_read, &carried, &err) != status_ok) {
            tmail_log_failed(STR("carrying the sign-in to ix's secrets"), i + 1, err.class);
            continue;
        }
        tmail_bufs_push(&app->keychain_carried, id, app->a);
        changed = true;
    }
    if (changed) {
        tmail_saved_checkpoint(app);
    }
}

// --- The file ---------------------------------------------------------------------------------------

enum status tmail_saved_open(struct tmail_app *app, str path, struct error *err) {
    struct tmail_saving *sv = ALLOC_ZEROED(app->a, struct tmail_saving, 1);
    sv->agents_socket = -1;
    sv->agents_taken = -1;
    bool held = false;
    enum status s = path.len == 0 ? save_open(STR(TMAIL_SAVE_APP), tmail_saved_save_declaration, &sv->file, &held, err)
                                  : save_open_at(path, tmail_saved_save_declaration, &sv->file, &held, err);
    if (s != status_ok) {
        ALLOC_DROP(app->a, sv, 1);
        return status_failed;
    }
    app->saving = sv;
    struct tmail_saved_save *saved = lang_new(app->a, &tmail_saved_save_desc);
    enum save_got got = save_got_none;
    struct error read_err;
    if (save_read(&sv->file, app->a, &tmail_saved_save_desc, saved, &got, &read_err) != status_ok) {
        // Saves, none whole: tuimail opens as it always has, and says so.
        tmail_log_failed(STR("restoring"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
        tmail_app_error(app, STR("Where you were couldn't be read back: tuimail opened as it starts"));
        got = save_got_none;
    }
    if (got == save_got_none) {
        lang_free(app->a, &tmail_saved_save_desc, saved);
        saved_carry_sign_ins(app);
        return status_ok;
    }
    for (size_t i = 0; i < saved->keychain_carried.len; i++) {
        tmail_bufs_push(&app->keychain_carried, saved->keychain_carried.items[i], app->a);
    }
    if (saved->settings != nullptr) {
        saved_settings_take(app, saved->settings);
    }
    tmail_saved_restore(app, saved);
    saved_handles_take(app, sv, saved);
    sv->last = saved;
    saved_carry_sign_ins(app);
    return status_ok;
}

void tmail_saved_checkpoint(struct tmail_app *app) {
    struct tmail_saving *sv = app->saving;
    if (sv == nullptr) return;
    saved_handles_keep(app, sv);
    struct tmail_saved_save *now = lang_new(app->a, &tmail_saved_save_desc);
    tmail_saved_fill(app, app->a, now);
    if (sv->last != nullptr && lang_equal(&tmail_saved_save_desc, sv->last, now)) {
        lang_free(app->a, &tmail_saved_save_desc, now);
        return;
    }
    struct error err;
    if (save_write(&sv->file, &tmail_saved_save_desc, now, &err) != status_ok) {
        if (!sv->failed) {
            sv->failed = true;
            tmail_log_failed(STR("saving"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
            tmail_app_error(app, STR("Where you are can't be saved: a release or a crash would lose it"));
        }
        lang_free(app->a, &tmail_saved_save_desc, now);
        return;
    }
    lang_free(app->a, &tmail_saved_save_desc, sv->last);
    sv->last = now;
}

void tmail_saved_close(struct tmail_app *app) {
    lang_free(app->a, &tmail_saved_settings_desc, app->settings_kept);
    app->settings_kept = nullptr;
    tmail_bufs_drop(&app->keychain_carried);
    struct tmail_saving *sv = app->saving;
    if (sv == nullptr) return;
    struct error err;
    if (save_flush(&sv->file, &err) != status_ok) {
        tmail_log_failed(STR("saving"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
    }
    // An agent listener handed across that nothing listened on is closed.
    if (sv->agents_taken != -1) {
        platform_handle_close((struct platform_handle){platform_handle_socket, sv->agents_taken});
    }
    save_close(&sv->file);
    lang_free(app->a, &tmail_saved_save_desc, sv->last);
    ALLOC_DROP(app->a, sv, 1);
    app->saving = nullptr;
}
