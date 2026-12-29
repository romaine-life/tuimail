// The app's state and its events (app.rs's App: new, add_account, on_tick, on_event). What it asks of the servers
// and hears from them is in asked.c, the list and the changes are in app_list.c, keys in
// app_keys.c.
#include "app.h"

#include <retry.h>

#include <stdarg.h>
#include <stdlib.h>

#include "platform/core.h"

// --- Lists of messages ----------------------------------------------------------------------------

static bool key_is(const struct tmail_key *k, size_t account, str folder, uint32_t uid) {
    return k->account == account && k->uid == uid && str_eq(buf_str(&k->folder), folder);
}

void tmail_keys_drop(struct tmail_keys *list) {
    tmail_keys_clear(list);
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_keys){0};
}

bool tmail_keys_has(const struct tmail_keys *list, size_t account, str folder, uint32_t uid) {
    for (size_t i = 0; i < list->len; i++) {
        if (key_is(&list->items[i], account, folder, uid)) {
            return true;
        }
    }
    return false;
}

void tmail_keys_add(struct tmail_keys *list, size_t account, str folder, uint32_t uid, struct allocator *a) {
    if (tmail_keys_has(list, account, folder, uid)) {
        return;
    }
    struct tmail_key *k = DECL_PUSH(*list, a);
    k->account = account;
    k->uid = uid;
    buf_init(&k->folder, list->a);
    buf_put(&k->folder, folder);
}

bool tmail_keys_take(struct tmail_keys *list, size_t account, str folder, uint32_t uid) {
    for (size_t i = 0; i < list->len; i++) {
        if (key_is(&list->items[i], account, folder, uid)) {
            buf_drop(&list->items[i].folder);
            list->items[i] = list->items[list->len - 1];
            list->len--;
            return true;
        }
    }
    return false;
}

void tmail_keys_clear(struct tmail_keys *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].folder);
    }
    list->len = 0;
}

void tmail_keys_at_drop(struct tmail_keys_at *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].key.folder);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_keys_at){0};
}

bool tmail_keys_at_find(const struct tmail_keys_at *list, size_t account, str folder, uint32_t uid, uint64_t *at) {
    for (size_t i = 0; i < list->len; i++) {
        if (key_is(&list->items[i].key, account, folder, uid)) {
            *at = list->items[i].at;
            return true;
        }
    }
    return false;
}

void tmail_keys_at_put(struct tmail_keys_at *list, size_t account, str folder, uint32_t uid, uint64_t at,
                       struct allocator *a) {
    for (size_t i = 0; i < list->len; i++) {
        if (key_is(&list->items[i].key, account, folder, uid)) {
            list->items[i].at = at;
            return;
        }
    }
    struct tmail_key_at *k = DECL_PUSH(*list, a);
    k->key.account = account;
    k->key.uid = uid;
    k->at = at;
    buf_init(&k->key.folder, list->a);
    buf_put(&k->key.folder, folder);
}

void tmail_item_drop(struct tmail_item *it) {
    tmail_message_drop(&it->message);
    buf_drop(&it->tree);
}

void tmail_items_drop(struct tmail_items *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_item_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_items){0};
}

void tmail_groups_drop(struct tmail_groups *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].folder);
        tmail_u32s_drop(&list->items[i].uids);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_groups){0};
}

void tmail_i64s_drop(struct tmail_i64s *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_i64s){0};
}

void tmail_rows_drop(struct tmail_rows *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_rows){0};
}

void tmail_folder_rows_drop(struct tmail_folder_rows *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_folder_rows){0};
}

void tmail_picker_drop(struct tmail_picker *p) {
    buf_drop(&p->folder);
    tmail_u32s_drop(&p->uids);
    tmail_bufs_drop(&p->targets);
    tmail_i64s_drop(&p->ids);
    tmail_groups_drop(&p->groups);
    tmail_bufs_drop(&p->tags);
    buf_drop(&p->title);
    tmail_bufs_drop(&p->items);
    tmail_bufs_drop(&p->hosts);
    tmail_bufs_drop(&p->saids);
}

void tmail_confirm_drop(struct tmail_confirm *c) {
    buf_drop(&c->folder);
    buf_drop(&c->url);
    buf_drop(&c->asked_by);
    tmail_u32s_drop(&c->uids);
    buf_drop(&c->subject);
    tmail_bufs_drop(&c->recipients);
    tmail_bufs_drop(&c->files);
    buf_drop(&c->name);
}

static void confirms_drop(struct tmail_confirms *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_confirm_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_confirms){0};
}

void tmail_tries_add(struct tmail_tries *t, struct tmail_try one, struct allocator *a) {
    *DECL_PUSH(*t, a) = one;
}

void tmail_tries_drop(struct tmail_tries *t) {
    if (t->cap > 0) {
        ALLOC_DROP(t->a, t->items, t->cap);
    }
    *t = (struct tmail_tries){0};
}

void tmail_u32s_push(struct tmail_u32s *list, uint32_t v, struct allocator *a) {
    *DECL_PUSH(*list, a) = v;
}

bool tmail_u32s_has(const struct tmail_u32s *list, uint32_t v) {
    for (size_t i = 0; i < list->len; i++) {
        if (list->items[i] == v) {
            return true;
        }
    }
    return false;
}

bool tmail_bufs_has(const struct tmail_bufs *list, str s) {
    for (size_t i = 0; i < list->len; i++) {
        if (str_eq(buf_str(&list->items[i]), s)) {
            return true;
        }
    }
    return false;
}

void tmail_bufs_take(struct tmail_bufs *list, str s) {
    for (size_t i = 0; i < list->len; i++) {
        if (str_eq(buf_str(&list->items[i]), s)) {
            buf_drop(&list->items[i]);
            for (size_t j = i + 1; j < list->len; j++) {
                list->items[j - 1] = list->items[j];
            }
            list->len--;
            return;
        }
    }
}

// --- Copies -------------------------------------------------------------------------------------

void tmail_app_flags_copy(struct tmail_flags *dst, const struct tmail_flags *src, struct allocator *a) {
    *dst = (struct tmail_flags){
        .seen = src->seen, .flagged = src->flagged, .answered = src->answered, .draft = src->draft};
    for (size_t i = 0; i < src->tags.len; i++) {
        tmail_bufs_push(&dst->tags, buf_str(&src->tags.items[i]), a);
    }
}

static void put(struct buf *dst, const struct buf *src) {
    buf_put(dst, buf_str(src));
}

void tmail_app_message_copy(struct tmail_message *dst, const struct tmail_message *src, struct allocator *a) {
    buf_init(&dst->folder, a);
    put(&dst->folder, &src->folder);
    tmail_summary_init(&dst->summary, a);
    const struct tmail_summary *s = &src->summary;
    struct tmail_summary *d = &dst->summary;
    put(&d->message_id, &s->message_id);
    put(&d->in_reply_to, &s->in_reply_to);
    put(&d->references, &s->references);
    d->date = s->date;
    put(&d->from.name, &s->from.name);
    put(&d->from.addr, &s->from.addr);
    put(&d->to, &s->to);
    put(&d->cc, &s->cc);
    put(&d->subject, &s->subject);
    d->attachments = s->attachments;
    tmail_app_flags_copy(&dst->flags, &src->flags, a);
    buf_init(&dst->preview, a);
    put(&dst->preview, &src->preview);
    dst->uid = src->uid;
    dst->size = src->size;
}

// --- Events ---------------------------------------------------------------------------------------

void tmail_app_event_init(struct tmail_app_event *e, enum tmail_app_event_kind kind) {
    struct allocator *a = alloc_heap();
    e->kind = kind;
    buf_init(&e->account, a);
    buf_init(&e->error, a);
    buf_init(&e->raw, a);
    buf_init(&e->name, a);
    buf_init(&e->who, a);
}

static struct tmail_app_event *app_event_new(enum tmail_app_event_kind kind) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, kind);
    return e;
}

void tmail_app_event_free(struct tmail_app_event *e) {
    tmail_app_putting_free(e->put);
    tmail_app_dealing_free(e->deal);
    tmail_app_give_free(e->give);
    if (e->kind == tmail_app_rendered && e->has_body) {
        tmail_parsed_drop(&e->parsed);
        tmail_body_drop(&e->body);
    }
    if (e->kind == tmail_app_agent) {
        tmail_agent_request_drop(&e->request);
    }
    if (e->reply != nullptr) {
        tmail_agent_reply_unref(e->reply);
    }
    if (e->has_draft) {
        tmail_draft_drop(&e->draft);
    }
    tmail_kept_drop(&e->replying);
    tmail_kept_drop(&e->draft_of);
    tmail_addrs_drop(&e->to);
    for (size_t i = 0; i < e->terminal.len; i++) {
        tui_event_drop(&e->terminal.items[i]);
    }
    if (e->has_tokens) {
        tmail_tokens_drop(&e->tokens);
    }
    if (e->home != nullptr) {
        tmail_home_ask_free(e->home);
    }
    tmail_app_reading_free(e->reading);
    if (e->terminal.items != nullptr) {
        ALLOC_DROP(e->terminal.a, e->terminal.items, e->terminal.cap);
    }
    buf_drop(&e->account);
    buf_drop(&e->error);
    buf_drop(&e->raw);
    buf_drop(&e->name);
    buf_drop(&e->who);
    tmail_bufs_drop(&e->folders);
    tmail_u32s_drop(&e->uids);
    tmail_bufs_drop(&e->previews);
    ALLOC_DROP(alloc_heap(), e, 1);
}

void tmail_app_post(struct platform_queue *q, struct tmail_app_event *e) {
    if (!platform_queue_send(q, (const void *)&e)) {
        tmail_app_event_free(e);
    }
}

// --- Work in the background -----------------------------------------------------------------------
//
// A layout for the reader, or the list's previews, made on a thread of its own (mail.rs's
// in_background) from a copy of the bytes. Its event names the job, which is joined when the event
// is handled; tmail_app_drop joins those still running.

struct job_input {
    struct platform_queue *q;
    uint64_t job;
    enum tmail_app_event_kind kind;
    // rendered
    uint64_t generation;
    uint16_t width;
    bool prefer_plain;
    struct buf raw;
    // previews
    struct buf account;
    struct tmail_bufs folders;
    struct tmail_u32s uids;
    struct tmail_bufs raws;
};

static void job_input_free(struct job_input *in) {
    platform_queue_unref(in->q);
    buf_drop(&in->raw);
    buf_drop(&in->account);
    tmail_bufs_drop(&in->folders);
    tmail_u32s_drop(&in->uids);
    tmail_bufs_drop(&in->raws);
    ALLOC_DROP(alloc_heap(), in, 1);
}

static void job_run(void *arg) {
    struct job_input *in = arg;
    struct allocator *a = alloc_heap();
    struct tmail_app_event *e = app_event_new(in->kind);
    e->job = in->job;
    if (in->kind == tmail_app_rendered) {
        e->generation = in->generation;
        e->width = in->width;
        if (tmail_parse(buf_str(&in->raw), &e->parsed, a)) {
            tmail_render(&e->parsed, in->width, in->prefer_plain, &e->body, a);
            e->body.pictures = e->parsed.has_html ? tmail_pictures(buf_str(&e->parsed.html)) : 0;
            e->has_body = true;
        } else {
            tmail_parsed_drop(&e->parsed);
        }
    } else {
        buf_put(&e->account, buf_str(&in->account));
        for (size_t i = 0; i < in->raws.len; i++) {
            struct buf preview;
            buf_init(&preview, a);
            tmail_preview_of(buf_str(&in->raws.items[i]), &preview);
            tmail_bufs_push(&e->folders, buf_str(&in->folders.items[i]), a);
            tmail_u32s_push(&e->uids, in->uids.items[i], a);
            tmail_bufs_push(&e->previews, buf_str(&preview), a);
            buf_drop(&preview);
        }
    }
    tmail_app_post(in->q, e);
    job_input_free(in);
}

static struct job_input *job_input_new(struct tmail_app *app, enum tmail_app_event_kind kind) {
    struct allocator *a = alloc_heap();
    struct job_input *in = ALLOC_ZEROED(a, struct job_input, 1);
    in->q = platform_queue_ref(app->events);
    in->job = ++app->next_job;
    in->kind = kind;
    buf_init(&in->raw, a);
    buf_init(&in->account, a);
    return in;
}

// Starts it; false when no thread could be (in is freed).
static bool job_start(struct tmail_app *app, struct job_input *in) {
    uint64_t id = in->job;
    struct platform_thread *t = nullptr;
    struct error e;
    if (platform_thread_start(job_run, in, 0, "tuimail-render", &t, &e) != status_ok) {
        job_input_free(in);
        return false;
    }
    struct tmail_job *j = DECL_PUSH(app->jobs, app->a);
    j->id = id;
    j->thread = t;
    return true;
}

uint64_t tmail_app_job_id(struct tmail_app *app) {
    return ++app->next_job;
}

bool tmail_app_job_start(struct tmail_app *app, uint64_t id, void (*run)(void *arg), void *arg) {
    struct platform_thread *t = nullptr;
    struct error e;
    if (platform_thread_start(run, arg, 0, "tuimail-agent", &t, &e) != status_ok) {
        return false;
    }
    struct tmail_job *j = DECL_PUSH(app->jobs, app->a);
    j->id = id;
    j->thread = t;
    return true;
}

void tmail_app_job_done_post(struct platform_queue *q, uint64_t id) {
    struct tmail_app_event *e = app_event_new(tmail_app_job_done);
    e->job = id;
    tmail_app_post(q, e);
}

static void job_join(struct tmail_app *app, uint64_t id) {
    for (size_t i = 0; i < app->jobs.len; i++) {
        if (app->jobs.items[i].id == id) {
            platform_thread_join(app->jobs.items[i].thread);
            app->jobs.items[i] = app->jobs.items[app->jobs.len - 1];
            app->jobs.len--;
            return;
        }
    }
}

void tmail_app_start_render(struct tmail_app *app, uint64_t generation, uint16_t width, bool prefer_plain, str raw) {
    struct job_input *in = job_input_new(app, tmail_app_rendered);
    in->generation = generation;
    in->width = width;
    in->prefer_plain = prefer_plain;
    buf_put(&in->raw, raw);
    if (!job_start(app, in)) {
        // No thread: nothing is laid out, and that's said, so the reader doesn't wait for it.
        struct tmail_app_event *e = app_event_new(tmail_app_rendered);
        e->generation = generation;
        e->width = width;
        tmail_app_post(app->events, e);
    }
}

void tmail_app_make_previews(struct tmail_app *app, size_t i, const struct tmail_bufs *folders,
                             const struct tmail_u32s *uids, const struct tmail_bufs *raws) {
    if (raws->len == 0) {
        return;
    }
    struct allocator *a = alloc_heap();
    struct job_input *in = job_input_new(app, tmail_app_previews);
    buf_put(&in->account, buf_str(&app->accounts.items[i].id));
    for (size_t n = 0; n < raws->len; n++) {
        tmail_bufs_push(&in->folders, buf_str(&folders->items[n]), a);
        tmail_u32s_push(&in->uids, uids->items[n], a);
        tmail_bufs_push(&in->raws, buf_str(&raws->items[n]), a);
    }
    (void)job_start(app, in);
}

// --- The cache's failures -------------------------------------------------------------------------

// Logs a failed write to the cache (logfile.rs's stored): the app goes on without it.
void tmail_app_stored(str op, enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        tmail_log_failed(op, TMAIL_NO_ACCOUNT, err->class);
    }
}

// --- The app ----------------------------------------------------------------------------------------

const struct tmail_folder *tmail_app_folder_for(const struct tmail_app_account *acc, enum tmail_folder_role role) {
    for (size_t i = 0; i < acc->folders.len; i++) {
        if (acc->folders.items[i].role == role) {
            return &acc->folders.items[i];
        }
    }
    return nullptr;
}

bool tmail_app_folders_known(const struct tmail_app_account *acc) {
    return acc->folders.len > 0;
}

str tmail_app_inbox(const struct tmail_app_account *acc) {
    const struct tmail_folder *f = tmail_app_folder_for(acc, tmail_folder_inbox);
    return f != nullptr ? buf_str(&f->name) : STR("INBOX");
}

void tmail_prompt_text(const struct tmail_prompt *p, struct buf *out) {
    tui_textarea_text(&p->input, out, STR(""));
}

struct tmail_prompt *tmail_app_prompt_new(struct tmail_app *app, enum tmail_prompt_kind kind, size_t account,
                                          str text) {
    struct tmail_prompt *p = ALLOC_ZEROED(app->a, struct tmail_prompt, 1);
    p->kind = kind;
    p->account = account;
    tui_textarea_init(&p->input, app->a, &text, 1);
    tui_textarea_move_cursor(&p->input, TUI_MOVE(end));
    tui_textarea_set_cursor_line_style(&p->input, tui_style());
    return p;
}

void tmail_app_prompt_close(struct tmail_app *app) {
    if (app->prompt != nullptr) {
        tui_textarea_drop(&app->prompt->input);
        ALLOC_DROP(app->a, app->prompt, 1);
        app->prompt = nullptr;
    }
}

void tmail_app_picker_close(struct tmail_app *app) {
    if (app->picker != nullptr) {
        tmail_picker_drop(app->picker);
        ALLOC_DROP(app->a, app->picker, 1);
        app->picker = nullptr;
    }
}

void tmail_app_confirm_close(struct tmail_app *app) {
    if (app->confirm != nullptr) {
        tmail_confirm_drop(app->confirm);
        ALLOC_DROP(app->a, app->confirm, 1);
        app->confirm = nullptr;
    }
}

void tmail_app_reader_close(struct tmail_app *app) {
    tmail_app_bodies_left(app);
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr) {
        return;
    }
    if (app->picker != nullptr &&
        (app->picker->kind == tmail_picker_links || app->picker->kind == tmail_picker_attachments)) {
        tmail_app_picker_close(app); // its lines are numbers of this message's
    }
    buf_drop(&r->folder);
    tmail_message_drop(&r->message);
    buf_drop(&r->raw);
    if (r->has_parsed) {
        tmail_parsed_drop(&r->parsed);
    }
    if (r->has_body) {
        tmail_body_drop(&r->body);
    }
    buf_drop(&r->error);
    ALLOC_DROP(app->a, r, 1);
    app->reader = nullptr;
}

void tmail_app_place_set(struct tmail_app *app, bool all_inboxes, size_t account, str folder) {
    app->place.all_inboxes = all_inboxes;
    app->place.account = account;
    buf_clear(&app->place.folder);
    buf_put(&app->place.folder, folder);
}

void tmail_app_init(struct tmail_app *app, struct allocator *a, struct tmail_store *store,
                    struct tmail_settings *settings, const struct tmail_account *accounts, size_t n, bool keychain,
                    const str *data_dir, bool demo) {
    *app = (struct tmail_app){
        .a = a,
        .away = store->away,
        .store = *store,
        .settings = *settings,
        .keychain = keychain,
        .focus = tmail_focus_list,
        .reader_width = 80,
        .palette_width = 60,
        .palette_height = 20,
        .reader_rows = 20,
        .list_rows = 20,
        .demo = demo,
        .agent_asks = {.a = a},
        .agent_spent = {.a = a},
        .agent_reads = {.a = a},
        .agent_downloads = {.a = a},
        .agent_fetched = {.a = a},
        .archive_reads = {.a = a},
        .agent_saves = {.a = a},
        .agent_unsubscribes = {.a = a},
        .agent_unsubscribed = {.a = a},
    };
    *store = (struct tmail_store){0};
    *settings = (struct tmail_settings){0};
    buf_init(&app->data_dir, a);
    if (data_dir != nullptr) {
        buf_put(&app->data_dir, *data_dir);
        app->has_data_dir = true;
    }
    tmail_colors_named(buf_str(&app->settings.theme), &app->colors);
    app->icons = tmail_icons_pick(app->settings.icons);
    app->events = platform_queue_new(a, sizeof(struct tmail_app_event *));
    app->place.all_inboxes = true;
    buf_init(&app->place.folder, a);
    buf_init(&app->search, a);
    buf_init(&app->listed, a);
    buf_init(&app->list_why, a);
    buf_init(&app->status.text, a);
    tmail_change_init(&app->change, a);
    tmail_change_init(&app->unkept, a);
    app->confirm_at = platform_timer_ms();
    tmail_notifier_init(&app->notifier, a);
    tmail_release_init(&app->release);
    for (size_t i = 0; i < n; i++) {
        (void)tmail_app_add_account(app, &accounts[i]);
    }
    // No accounts: the list says where they're added (there's no setup form, ORD-362).
    if (app->accounts.len > 0) {
        tmail_app_place_set(app, false, 0, tmail_app_inbox(&app->accounts.items[0]));
        tmail_app_sync_sidebar(app);
    }
    tmail_app_reload(app);
}

static void account_drop(struct tmail_app_account *acc) {
    decl_drop(&tmail_account_decl, &acc->account);
    buf_drop(&acc->id);
    buf_drop(&acc->state.why);
    tmail_folders_drop(&acc->folders);
    tmail_bufs_drop(&acc->syncing);
    buf_drop(&acc->searching.folder);
    tmail_u32s_drop(&acc->searching.uids);
}

void tmail_app_drop(struct tmail_app *app) {
    tmail_saved_close(app);
    // First: they post to the queue.
    tmail_app_follow_end(app);
    if (app->agents != nullptr) {
        tmail_agent_listener_stop(app->agents);
        app->agents = nullptr;
    }
    for (size_t k = 0; k < app->agent_asks.len; k++) {
        tmail_app_question_drop(&app->agent_asks.items[k]);
    }
    if (app->agent_asks.a != nullptr) {
        ALLOC_DROP(app->agent_asks.a, app->agent_asks.items, app->agent_asks.cap);
    }
    if (app->agent_spent.a != nullptr) {
        ALLOC_DROP(app->agent_spent.a, app->agent_spent.items, app->agent_spent.cap);
    }
    for (size_t k = 0; k < app->agent_reads.len; k++) {
        buf_drop(&app->agent_reads.items[k].key.folder);
        buf_drop(&app->agent_reads.items[k].who);
        tmail_agent_reply_unref(app->agent_reads.items[k].reply);
    }
    if (app->agent_reads.a != nullptr) {
        ALLOC_DROP(app->agent_reads.a, app->agent_reads.items, app->agent_reads.cap);
    }
    tmail_keys_at_drop(&app->agent_downloads);
    if (app->agent_fetched.a != nullptr) {
        ALLOC_DROP(app->agent_fetched.a, app->agent_fetched.items, app->agent_fetched.cap);
    }
    if (app->archive_reads.a != nullptr) {
        ALLOC_DROP(app->archive_reads.a, app->archive_reads.items, app->archive_reads.cap);
    }
    if (app->agent_saves.a != nullptr) {
        ALLOC_DROP(app->agent_saves.a, app->agent_saves.items, app->agent_saves.cap);
    }
    for (size_t k = 0; k < app->agent_unsubscribes.len; k++) {
        tmail_app_unsubscribe_drop(&app->agent_unsubscribes.items[k]);
    }
    if (app->agent_unsubscribes.a != nullptr) {
        ALLOC_DROP(app->agent_unsubscribes.a, app->agent_unsubscribes.items, app->agent_unsubscribes.cap);
    }
    if (app->agent_unsubscribed.a != nullptr) {
        ALLOC_DROP(app->agent_unsubscribed.a, app->agent_unsubscribed.items, app->agent_unsubscribed.cap);
    }
    tmail_app_composer_close(app);
    tmail_app_writing_drop(app);
    tmail_app_pending_drop(app);
    tmail_app_sign_in_stop(app);
    if (app->home_asked != nullptr) {
        retry_stop_now(app->home_asked); // its event frees it
    }
    if (app->dealing != nullptr) {
        retry_stop_now(app->dealing); // as its
    }
    tmail_app_bodies_stop(app);
    for (size_t i = 0; i < app->jobs.len; i++) {
        platform_thread_join(app->jobs.items[i].thread);
    }
    app->jobs.len = 0;
    tmail_app_sign_in_free(app);
    platform_queue_close(app->events);
    struct tmail_app_event *e = nullptr;
    while (platform_queue_try_recv(app->events, (void *)&e)) {
        tmail_app_event_free(e);
    }
    platform_queue_unref(app->events);
    for (size_t i = 0; i < app->accounts.len; i++) {
        account_drop(&app->accounts.items[i]);
    }
    if (app->accounts.a != nullptr) {
        ALLOC_DROP(app->accounts.a, app->accounts.items, app->accounts.cap);
    }
    if (app->jobs.a != nullptr) {
        ALLOC_DROP(app->jobs.a, app->jobs.items, app->jobs.cap);
    }
    decl_drop(&tmail_settings_decl, &app->settings);
    buf_drop(&app->data_dir);
    tmail_colors_drop(&app->colors);
    buf_drop(&app->place.folder);
    tmail_items_drop(&app->items);
    tmail_keys_drop(&app->marked);
    tmail_keys_drop(&app->meant);
    buf_drop(&app->search);
    buf_drop(&app->listed);
    buf_drop(&app->list_why);
    tmail_app_reader_close(app);
    tmail_app_prompt_close(app);
    tmail_groups_drop(&app->tagging);
    tmail_change_drop(&app->change);
    tmail_change_drop(&app->unkept);
    if (app->undoing.a != nullptr) {
        ALLOC_DROP(app->undoing.a, app->undoing.items, app->undoing.cap);
    }
    tmail_app_picker_close(app);
    tmail_app_palette_close(app);
    tmail_app_confirm_close(app);
    confirms_drop(&app->deletes_waiting);
    buf_drop(&app->status.text);
    tmail_notifier_drop(&app->notifier);
    tmail_release_drop(&app->release);
}

size_t tmail_app_add_account(struct tmail_app *app, const struct tmail_account *account) {
    struct allocator *a = app->a;
    struct tmail_app_account *acc = DECL_PUSH(app->accounts, a);
    size_t index = app->accounts.len - 1;
    tmail_account_copy(&acc->account, account, a);
    buf_init(&acc->id, a);
    buf_init(&acc->searching.folder, a);
    acc->searching.uids.a = a;
    tmail_account_id(account, &acc->id);
    str id = buf_str(&acc->id);
    struct tmail_err err;
    if (!app->away && tmail_store_folders(&app->store, id, &acc->folders, a, &err) != status_ok) {
        tmail_folders_drop(&acc->folders);
    }
    acc->expanded = true;
    acc->state = (struct tmail_state){.kind = tmail_state_connecting};
    buf_init(&acc->state.why, a);
    return index;
}

// --- The status line ------------------------------------------------------------------------------

static void say(struct tmail_app *app, str text, bool error) {
    buf_clear(&app->status.text);
    buf_put(&app->status.text, text);
    app->status.error = error;
    app->status.at = platform_timer_ms();
    app->has_status = true;
}

void tmail_app_info(struct tmail_app *app, str text) {
    say(app, text, false);
}

void tmail_app_error(struct tmail_app *app, str text) {
    say(app, text, true);
}

void tmail_app_infof(struct tmail_app *app, const char *format, ...) {
    struct buf b;
    buf_init(&b, app->a);
    va_list args;
    va_start(args, format);
    buf_vformat(&b, format, args);
    va_end(args);
    say(app, buf_str(&b), false);
    buf_drop(&b);
}

void tmail_app_errorf(struct tmail_app *app, const char *format, ...) {
    struct buf b;
    buf_init(&b, app->a);
    va_list args;
    va_start(args, format);
    buf_vformat(&b, format, args);
    va_end(args);
    say(app, buf_str(&b), true);
    buf_drop(&b);
}

// --- Now and then ---------------------------------------------------------------------------------

static bool elapsed(uint64_t at, uint64_t ms) {
    uint64_t now = platform_timer_ms();
    return now >= at && now - at >= ms;
}

void tmail_app_after_draw(struct tmail_app *app) {
    tmail_app_palette_resize(app);
    const struct tmail_app_reader *r = app->reader;
    if (r != nullptr && r->has_raw && !r->has_pending && r->width != app->reader_width) {
        tmail_app_render(app);
    }
}

static uint64_t status_for(const struct tmail_app *app) {
    return app->status.error ? TMAIL_ERROR_FOR : TMAIL_STATUS_FOR;
}

static bool reader_shows_unread(const struct tmail_app *app) {
    const struct tmail_app_reader *r = app->reader;
    return r != nullptr && !r->marked_read && r->has_body;
}

static uint64_t due_first(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

uint64_t tmail_app_due(const struct tmail_app *app) {
    uint64_t due = due_first(tmail_app_home_due(app), tmail_app_agents_due(app));
    due = due_first(due, tmail_app_searching_due(app));
    due = due_first(due, tmail_app_writing_due(app));
    if (app->has_status) {
        due = due_first(due, app->status.at + status_for(app));
    }
    if (app->has_moved_at) {
        due = due_first(due, app->moved_at + TMAIL_PREVIEW_AFTER);
    }
    if (reader_shows_unread(app)) {
        due = due_first(due, app->reader->opened_at + TMAIL_PREVIEW_READ_AFTER);
    }
    return due_first(due, tmail_notifier_when(&app->notifier));
}

void tmail_app_on_tick(struct tmail_app *app) {
    tmail_app_ask_home(app);
    tmail_app_searching_look(app);
    tmail_app_follow_place(app); // the list may have been scrolled
    // Agents turned off on the settings tab (tmail_app_agents_allowed): stopped here, once what was
    // refused has been answered.
    if (!app->settings.agents && app->agents != nullptr) {
        tmail_app_listen_for_agents(app);
    }
    tmail_app_ask_agents(app);
    if (app->has_status && elapsed(app->status.at, status_for(app))) {
        app->has_status = false;
        buf_clear(&app->status.text);
    }
    // The message under a resting cursor shows beside the list…
    if (app->has_moved_at && elapsed(app->moved_at, TMAIL_PREVIEW_AFTER)) {
        app->has_moved_at = false;
        if (tmail_app_preview_shown(app)) {
            tmail_app_open_selected(app, false);
        }
    }
    // …and is marked read once it has been shown a moment.
    if (reader_shows_unread(app) && elapsed(app->reader->opened_at, TMAIL_PREVIEW_READ_AFTER)) {
        tmail_app_mark_reader_read(app);
    }
    struct buf title;
    struct buf body;
    buf_init(&title, app->a);
    buf_init(&body, app->a);
    if (tmail_notifier_due(&app->notifier, platform_timer_ms(), &title, &body) && app->terminal != nullptr &&
        app->settings.notifications != tmail_notifications_off) {
        // Between frames; a terminal that can't take it misses one notification, as the Rust's
        // write did. Off is checked here as well as by the escape backend's code, since a native
        // pane's notification is a message the code doesn't reach.
        struct error err;
        (void)tui_terminal_notify(app->terminal, buf_str(&title), buf_str(&body), &err);
    }
    buf_drop(&body);
    buf_drop(&title);
    // The window's title: "(3) tuimail" with three unread in the inboxes.
    uint32_t unread = tmail_app_unread_inboxes(app);
    if (app->terminal != nullptr && (!app->has_title_unread || app->title_unread != unread)) {
        app->has_title_unread = true;
        app->title_unread = unread;
        struct buf t;
        buf_init(&t, app->a);
        if (unread > 0) {
            buf_format(&t, "(%u) ", unread);
        }
        buf_put(&t, STR("tuimail"));
        struct error err;
        (void)tui_terminal_title(app->terminal, buf_str(&t), &err);
        buf_drop(&t);
    }
}

// --- A new release (release.rs) -------------------------------------------------------------------

struct tmail_moment tmail_app_moment(const struct tmail_app *app) {
    return (struct tmail_moment){
        // Seen only on a client's screen (TUI-20).
        .shown = app->release.shown && app->release.attached,
        .writing = app->composer != nullptr || app->prompt != nullptr,
        .asked = app->confirm != nullptr || app->agent_asks.len > 0 || app->deletes_waiting.len > 0,
        // What is asked of the servers waits in the database, and needs no window.
        .unfinished = app->agent_reads.len > 0 || app->agent_unsubscribes.len > 0 || app->signing_in != nullptr,
    };
}

void tmail_app_restart_if_due(struct tmail_app *app) {
    if (app->release.ready && !app->quit && tmail_release_safe(tmail_app_moment(app))) {
        tmail_log_note(STR("restarting onto the new release"), TMAIL_NO_ACCOUNT);
        app->restart = true;
        app->quit = true;
    }
}

uint32_t tmail_app_unread_inboxes(const struct tmail_app *app) {
    uint32_t sum = 0;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_folder *f = tmail_app_folder_for(&app->accounts.items[i], tmail_folder_inbox);
        if (f != nullptr) {
            sum += f->unread;
        }
    }
    return sum;
}

// --- The demo's sent mail ----------------------------------------------------------------------------

void tmail_app_keep_sent_copy(struct tmail_app *app, size_t i, str raw) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    const struct tmail_folder *sent = tmail_app_folder_for(acc, tmail_folder_sent);
    struct buf folder;
    buf_init(&folder, app->a);
    // Which folder it is not known: the PC that fetches asks the server.
    buf_put(&folder, sent != nullptr                              ? buf_str(&sent->name)
                     : app->demo || tmail_app_folders_known(acc) ? STR("Sent")
                                                                  : STR(""));
    str name = buf_str(&folder);
    struct tmail_flags seen = {.seen = true};
    uint32_t uid = 0;
    struct tmail_err err;
    enum status s = tmail_store_add_local(&app->store, buf_str(&acc->id), name, raw, &seen, &uid, &err);
    tmail_app_stored(STR("add_local"), s, &err);
    if (s == status_ok) {
        struct tmail_bufs folders = {.a = app->a};
        struct tmail_u32s uids = {.a = app->a};
        struct tmail_bufs raws = {.a = app->a};
        tmail_bufs_push(&folders, name, app->a);
        *DECL_PUSH(uids, app->a) = uid;
        tmail_bufs_push(&raws, raw, app->a);
        tmail_app_make_previews(app, i, &folders, &uids, &raws);
        tmail_bufs_drop(&folders);
        tmail_u32s_drop(&uids);
        tmail_bufs_drop(&raws);
    }
    tmail_app_refresh_counts(app, i, name);
    if (tmail_app_shows(app, i, name)) {
        tmail_app_reload(app);
    }
    buf_drop(&folder);
}

bool tmail_app_account_index(const struct tmail_app *app, str id, size_t *out) {
    for (size_t i = 0; i < app->accounts.len; i++) {
        if (str_eq(buf_str(&app->accounts.items[i].id), id)) {
            *out = i;
            return true;
        }
    }
    return false;
}

// --- Events -------------------------------------------------------------------------------------------

void tmail_app_on_event(struct tmail_app *app, struct tmail_app_event *e) {
    size_t i = 0;
    switch (e->kind) {
    case tmail_app_news:
        tmail_app_on_news(app);
        break;
    case tmail_app_dealt:
        job_join(app, e->job);
        tmail_app_on_dealt(app, e);
        break;
    case tmail_app_given:
        job_join(app, e->job);
        tmail_app_on_given(app, e);
        break;
    case tmail_app_put:
        job_join(app, e->job);
        tmail_app_on_put(app, e);
        break;
    case tmail_app_rendered: {
        job_join(app, e->job);
        struct tmail_app_reader *r = app->reader;
        if (r == nullptr || !r->has_pending || r->pending != e->generation) {
            break;
        }
        r->has_pending = false;
        r->width = e->width;
        if (e->has_body) {
            if (r->has_parsed) {
                tmail_parsed_drop(&r->parsed);
            }
            if (r->has_body) {
                tmail_body_drop(&r->body);
            }
            r->parsed = e->parsed;
            r->body = e->body;
            r->has_parsed = true;
            r->has_body = true;
            e->has_body = false; // moved
            r->has_error = false;
            buf_clear(&r->error);
        } else {
            buf_clear(&r->error);
            buf_put(&r->error, STR("This message can't be read"));
            r->has_error = true;
        }
        break;
    }
    case tmail_app_previews: {
        job_join(app, e->job);
        if (!tmail_app_account_index(app, buf_str(&e->account), &i)) {
            break;
        }
        for (size_t n = 0; n < e->previews.len; n++) {
            str folder = buf_str(&e->folders.items[n]);
            str preview = buf_str(&e->previews.items[n]);
            uint32_t uid = e->uids.items[n];
            struct tmail_err err;
            tmail_app_stored(STR("set_preview"),
                             tmail_store_set_preview(&app->store, buf_str(&e->account), folder, uid, preview, &err),
                             &err);
            for (size_t k = 0; k < app->items.len; k++) {
                struct tmail_item *it = &app->items.items[k];
                if (it->account == i && it->message.uid == uid && str_eq(buf_str(&it->message.folder), folder)) {
                    buf_clear(&it->message.preview);
                    tmail_one_line(preview, 200, &it->message.preview);
                    break;
                }
            }
        }
        break;
    }
    case tmail_app_agent:
        tmail_app_on_agent_event(app, e);
        break;
    case tmail_app_agent_left:
        tmail_app_ask_agents(app);
        break;
    case tmail_app_job_done:
        job_join(app, e->job);
        break;
    case tmail_app_drafted:
        job_join(app, e->job);
        tmail_app_on_drafted(app, e);
        break;
    case tmail_app_sent:
        job_join(app, e->job);
        tmail_app_on_sent(app, e);
        break;
    case tmail_app_body_read:
        job_join(app, e->job);
        tmail_app_on_body_read(app, e);
        break;
    case tmail_app_home:
        job_join(app, e->job);
        tmail_app_on_home(app, e->home);
        break;
    case tmail_app_accounts:
        tmail_app_late_accounts(app);
        break;
    case tmail_app_extracted:
        job_join(app, e->job);
        tmail_app_on_extracted(app, e);
        break;
    case tmail_app_agent_saved: // its job is joined by its job_done
        tmail_app_on_agent_saved(app, e);
        break;
    case tmail_app_failed:
        tmail_app_error(app, buf_str(&e->error));
        break;
    case tmail_app_quit:
        app->quit = true;
        break;
    case tmail_app_settings:
        tmail_saved_settings_again(app);
        break;
    case tmail_app_terminal:
        tmail_app_on_terminal_events(app, e->terminal.items, e->terminal.len);
        break;
    case tmail_app_attached:
        app->release.attached = e->ok;
        break;
    case tmail_app_sign_in_opened:
        tmail_app_on_sign_in_opened(app, buf_str(&e->raw));
        break;
    case tmail_app_signed_in:
        tmail_app_on_signed_in(app, e);
        break;
    case tmail_app_moving:
        // The demo isn't the installed mail window.
        if (!app->demo) {
            tmail_log_note(STR("the world is moving; restarting onto its new build when safe"), TMAIL_NO_ACCOUNT);
            app->release.ready = true;
            buf_clear(&app->release.moving);
            buf_put(&app->release.moving, buf_str(&e->raw));
        }
        break;
    }
    tmail_app_event_free(e);
}

void tmail_app_drain(struct tmail_app *app) {
    struct tmail_app_event *e = nullptr;
    while (platform_queue_try_recv(app->events, (void *)&e)) {
        tmail_app_on_event(app, e);
    }
}

bool tmail_app_wait_event(struct tmail_app *app, uint64_t ms) {
    struct tmail_app_event *e = nullptr;
    struct lang_world *w = lang_world_current();
    if (w != nullptr) {
        lang_world_idle(w);
    }
    bool got = platform_queue_recv_ms(app->events, (void *)&e, ms) == platform_recv_got;
    if (w != nullptr) {
        // While a move holds the app it stays here, but for what the person does (language.h's hold).
        lang_world_turn(w);
        lang_world_awake(w, true);
    }
    if (!got) {
        return false;
    }
    tmail_app_on_event(app, e);
    tmail_app_drain(app);
    return true;
}

static bool reader_is(const struct tmail_app_reader *r, size_t i, str folder, uint32_t uid) {
    return r != nullptr && r->account == i && r->uid == uid && str_eq(buf_str(&r->folder), folder);
}

void tmail_app_body_came(struct tmail_app *app, size_t i, str folder, uint32_t uid, enum tmail_answer answer,
                         str bytes) {
    str said = answer == tmail_answer_gone ? STR("This message is gone from the server") : bytes;
    bool found = answer == tmail_answer_found;
    tmail_app_agent_downloaded(app, i, folder, uid, answer, answer == tmail_answer_gone ? STR("") : bytes);
    tmail_app_pending_downloaded(app, i, folder, uid, found, found ? bytes : STR(""), found ? STR("") : said);
    struct tmail_app_reader *r = app->reader;
    if (!reader_is(r, i, folder, uid)) {
        return;
    }
    if (found) {
        buf_clear(&r->raw);
        buf_put(&r->raw, bytes);
        r->has_raw = true;
        tmail_app_render(app);
    } else if (!r->has_raw) { // one he has open stays: it was asked for again for an agent
        buf_clear(&r->error);
        buf_put(&r->error, said);
        r->has_error = true;
    }
}

void tmail_app_refresh_counts(struct tmail_app *app, size_t i, str folder) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    str id = buf_str(&acc->id);
    uint32_t unread = 0;
    uint32_t total = 0;
    struct tmail_err err;
    if (tmail_store_count(&app->store, id, folder, &unread, &total, &err) != status_ok) {
        return;
    }
    tmail_app_stored(STR("set_counts"), tmail_store_set_counts(&app->store, id, folder, unread, total, &err), &err);
    for (size_t k = 0; k < acc->folders.len; k++) {
        struct tmail_folder *f = &acc->folders.items[k];
        if (str_eq(buf_str(&f->name), folder)) {
            f->unread = unread;
            f->total = total;
            break;
        }
    }
}

bool tmail_app_shows(const struct tmail_app *app, size_t i, str folder) {
    if (app->place.all_inboxes) {
        return str_eq(tmail_app_inbox(&app->accounts.items[i]), folder);
    }
    return app->place.account == i && str_eq(buf_str(&app->place.folder), folder);
}

bool tmail_app_uidvalidity_read(struct tmail_app *app, size_t account, str folder, uint32_t *out) {
    *out = 0;
    if (account >= app->accounts.len) {
        return false;
    }
    struct tmail_known known = {0};
    struct tmail_err err;
    if (tmail_store_known(&app->store, buf_str(&app->accounts.items[account].id), folder, &known, &err) !=
        status_ok) {
        return false;
    }
    *out = known.uidvalidity;
    return true;
}

uint32_t tmail_app_uidvalidity(struct tmail_app *app, size_t account, str folder) {
    uint32_t now = 0;
    (void)tmail_app_uidvalidity_read(app, account, folder, &now);
    return now;
}

uint32_t tmail_app_uidvalidity_saved(struct tmail_app *app, size_t account, str folder) {
    for (size_t k = 0; k < app->meant.len; k++) {
        const struct tmail_key *m = &app->meant.items[k];
        if (m->account == account && str_eq(buf_str(&m->folder), folder)) {
            return m->uid;
        }
    }
    uint32_t now = 0;
    if (tmail_app_uidvalidity_read(app, account, folder, &now)) {
        tmail_keys_add(&app->meant, account, folder, now, app->a);
    }
    return now;
}

void tmail_app_unreached(struct tmail_app *app, const char *not_done) {
    tmail_app_errorf(app, "%s: the mail can't be reached now. Try again in a moment", not_done);
}

bool tmail_app_still_means(struct tmail_app *app, size_t account, str folder, uint32_t uidvalidity) {
    uint32_t now = 0;
    if (!tmail_app_uidvalidity_read(app, account, folder, &now)) {
        tmail_app_unreached(app, "Nothing was done");
        return false;
    }
    bool same = uidvalidity == 0 || now == 0 || now == uidvalidity;
    if (!same) {
        tmail_app_error(app, STR("That folder was made again on the server: nothing was done"));
    }
    return same;
}
