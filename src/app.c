// The app's state and the workers' events (app.rs's App: new, add_account, on_tick, check,
// on_event, on_worker, on_synced). The list and the changes are in app_list.c, keys in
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

void tmail_keys_at_since(struct tmail_keys_at *list, uint64_t cutoff) {
    size_t kept = 0;
    for (size_t i = 0; i < list->len; i++) {
        if (list->items[i].at >= cutoff) {
            list->items[kept++] = list->items[i];
        } else {
            buf_drop(&list->items[i].key.folder);
        }
    }
    list->len = kept;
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

static void bufs_clear(struct tmail_bufs *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i]);
    }
    list->len = 0;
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
    if (e->kind == tmail_app_worker && !e->taken) {
        tmail_event_drop(&e->event);
    }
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

// What a worker's events go through: the app's queue, with the account's id (an index could mean
// another account once one is removed).
struct tmail_app_sink {
    struct platform_queue *q;
    struct buf account;
};

static void sink_event(void *self, struct tmail_event *e) {
    struct tmail_app_sink *s = self;
    struct tmail_app_event *ae = app_event_new(tmail_app_worker);
    buf_put(&ae->account, buf_str(&s->account));
    ae->event = *e; // moved: the event is the app's now
    tmail_app_post(s->q, ae);
}

static void sink_free(struct tmail_app_sink *s) {
    platform_queue_unref(s->q);
    buf_drop(&s->account);
    ALLOC_DROP(alloc_heap(), s, 1);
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
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr) {
        return;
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
        .appends = {.a = a},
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
    tmail_bufs_drop(&acc->older_asked);
}

void tmail_app_drop(struct tmail_app *app) {
    tmail_saved_close(app);
    // First: its connections post to the queue.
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
    tmail_app_pending_drop(app);
    tmail_app_appends_drop(&app->appends);
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        if (acc->worker != nullptr) {
            tmail_worker_stop(acc->worker);
            acc->worker = nullptr;
        }
        if (acc->sink != nullptr) {
            sink_free(acc->sink);
            acc->sink = nullptr;
        }
    }
    tmail_app_sign_in_stop(app);
    if (app->home_asked != nullptr) {
        retry_stop_now(app->home_asked); // its event frees it
    }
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
    tmail_keys_drop(&app->searched);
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
    tmail_keys_at_drop(&app->local_flags);
    tmail_keys_at_drop(&app->local_removed);
    tmail_notifier_drop(&app->notifier);
    tmail_release_drop(&app->release);
}

size_t tmail_app_add_account(struct tmail_app *app, const struct tmail_account *account) {
    struct allocator *a = app->a;
    struct tmail_app_account *acc = DECL_PUSH(app->accounts, a);
    size_t index = app->accounts.len - 1;
    size_t number = app->accounts.len;
    tmail_account_copy(&acc->account, account, a);
    buf_init(&acc->id, a);
    tmail_account_id(account, &acc->id);
    str id = buf_str(&acc->id);
    struct tmail_err err;
    if (!app->away && tmail_store_folders(&app->store, id, &acc->folders, a, &err) != status_ok) {
        tmail_folders_drop(&acc->folders);
    }
    acc->expanded = true;
    acc->state = (struct tmail_state){.kind = tmail_state_connecting};
    buf_init(&acc->state.why, a);
    if (!app->demo) {
        struct netclient_tls_trust *trust = nullptr;
        str certificate = account->certificate.some ? buf_str(&account->certificate.value) : STR("");
        bool ok = tmail_tls_trust(certificate, &trust, &err) == status_ok;
        if (ok) {
            struct tmail_credentials *creds = tmail_credentials_new(&acc->account, app->keychain);
            tmail_credentials_numbered(creds, number);
            struct tmail_app_sink *sink = ALLOC_ZEROED(alloc_heap(), struct tmail_app_sink, 1);
            sink->q = platform_queue_ref(app->events);
            buf_init(&sink->account, alloc_heap());
            buf_put(&sink->account, id);
            struct tmail_sink s = {.self = sink, .event = sink_event};
            if (tmail_worker_spawn(creds, trust, s, &acc->worker, &err) != status_ok) {
                acc->worker = nullptr;
                ok = false;
            }
            tmail_credentials_unref(creds);
            if (acc->worker != nullptr) {
                acc->sink = sink;
            } else {
                sink_free(sink);
            }
        }
        if (!ok) {
            tmail_log_failed(STR("starting the account"), number, err.class);
            struct buf name;
            buf_init(&name, a);
            tmail_account_shown_name(account, &name);
            str text = tmail_err_text(&err);
            tmail_app_errorf(app, "%.*s: %.*s", (int)name.len, name.ptr, (int)text.len, text.ptr);
            buf_drop(&name);
        }
    }
    // With no worker nothing connects: said, so nothing waits on it.
    if (acc->worker == nullptr && !app->demo) {
        acc->state.kind = tmail_state_offline;
        buf_put(&acc->state.why, STR("can't connect: see the error at start"));
    }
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
    if (app->has_status) {
        due = due_first(due, app->status.at + status_for(app));
    }
    if (app->has_moved_at) {
        due = due_first(due, app->moved_at + TMAIL_PREVIEW_AFTER);
    }
    if (reader_shows_unread(app)) {
        due = due_first(due, app->reader->opened_at + TMAIL_PREVIEW_READ_AFTER);
    }
    due = due_first(due, tmail_notifier_when(&app->notifier));
    uint64_t every = tmail_settings_check_every(&app->settings) * 1000;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        if (acc->has_last_check) {
            due = due_first(due, acc->last_check + every);
        }
    }
    return due;
}

void tmail_app_on_tick(struct tmail_app *app) {
    tmail_app_ask_home(app);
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
    uint64_t every = tmail_settings_check_every(&app->settings) * 1000;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        if (acc->has_last_check && elapsed(acc->last_check, every)) {
            tmail_app_check(app, i, false);
        }
    }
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
    size_t waiting = 0;
    for (size_t i = 0; i < app->accounts.len; i++) {
        waiting += app->accounts.items[i].waiting;
    }
    return (struct tmail_moment){
        // Seen only on a client's screen (TUI-20).
        .shown = app->release.shown && app->release.attached,
        .writing = app->composer != nullptr || app->prompt != nullptr,
        .asked = app->confirm != nullptr || app->agent_asks.len > 0 || app->deletes_waiting.len > 0,
        .unfinished = waiting > 0 || app->appends.len > 0 || app->agent_reads.len > 0 ||
                      app->agent_unsubscribes.len > 0 || app->signing_in != nullptr,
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

// --- Asking the workers ---------------------------------------------------------------------------

void tmail_app_check(struct tmail_app *app, size_t i, bool all) {
    if (app->demo) {
        return;
    }
    struct tmail_app_account *acc = &app->accounts.items[i];
    acc->last_check = platform_timer_ms();
    acc->has_last_check = true;
    // Every folder's counts take a command each: not every time.
    if (all || acc->checks % TMAIL_FOLDERS_EVERY == 0) {
        struct tmail_request r;
        tmail_request_init(&r, tmail_request_folders, app->a);
        tmail_app_send(app, i, &r);
    }
    acc = &app->accounts.items[i];
    acc->checks++;
    struct buf inbox;
    buf_init(&inbox, app->a);
    buf_put(&inbox, tmail_app_inbox(acc));
    tmail_app_sync_folder(app, i, buf_str(&inbox));
    if (!app->place.all_inboxes && app->place.account == i && !str_eq(buf_str(&app->place.folder), buf_str(&inbox))) {
        struct buf folder;
        buf_init(&folder, app->a);
        put(&folder, &app->place.folder);
        tmail_app_sync_folder(app, i, buf_str(&folder));
        buf_drop(&folder);
    }
    buf_drop(&inbox);
}

void tmail_app_sync_folder(struct tmail_app *app, size_t i, str folder) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (app->demo) {
        return;
    }
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_sync, app->a);
    struct tmail_err err;
    if (tmail_store_known(&app->store, buf_str(&acc->id), folder, &r.known, &err) != status_ok) {
        r.known = (struct tmail_known){0};
    }
    if (!tmail_bufs_has(&acc->syncing, folder)) {
        tmail_bufs_push(&acc->syncing, folder, app->a);
    }
    buf_put(&r.folder, folder);
    r.count = tmail_settings_fetch_count(&app->settings);
    tmail_app_send(app, i, &r);
}

void tmail_app_send(struct tmail_app *app, size_t i, struct tmail_request *r) {
    if (app->sent.sent != nullptr) {
        app->sent.sent(app->sent.self, i, r);
    }
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (acc->worker == nullptr) {
        tmail_request_drop(r);
        return;
    }
    // Counted at once, until the worker says how many wait: one still on its way to a worker busy
    // with a long download would otherwise not count when quitting asks.
    if (tmail_request_changes(r)) {
        acc->waiting++;
    }
    tmail_worker_ask(acc->worker, r);
}

void tmail_app_keep_sent_copy(struct tmail_app *app, size_t i, str raw) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    const struct tmail_folder *sent = tmail_app_folder_for(acc, tmail_folder_sent);
    struct buf folder;
    buf_init(&folder, app->a);
    // Which folder it is not known: the worker asks the server.
    buf_put(&folder, sent != nullptr                              ? buf_str(&sent->name)
                     : app->demo || tmail_app_folders_known(acc) ? STR("Sent")
                                                                  : STR(""));
    str name = buf_str(&folder);
    if (app->demo) {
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
    } else if (tmail_account_save_sent(&acc->account)) {
        // With no Sent folder, the worker makes one.
        struct tmail_request r;
        tmail_request_init(&r, tmail_request_append, app->a);
        buf_put(&r.folder, name);
        buf_put(&r.raw, raw);
        r.flags.seen = true;
        r.id = tmail_app_next_append(app, false, nullptr);
        r.retry = true; // made once the connection is back, if it's down
        tmail_app_send(app, i, &r);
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
    case tmail_app_worker:
        if (tmail_app_account_index(app, buf_str(&e->account), &i)) {
            e->taken = true; // dropped there
            tmail_app_on_worker(app, i, &e->event);
        }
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
    case tmail_app_unsubscribed:
        job_join(app, e->job);
        tmail_app_on_unsubscribed(app, e);
        break;
    case tmail_app_drafted:
        job_join(app, e->job);
        tmail_app_on_drafted(app, e);
        break;
    case tmail_app_sent:
        job_join(app, e->job);
        tmail_app_on_sent(app, e);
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

static void on_state(struct tmail_app *app, size_t i, struct tmail_state *state) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    struct buf name;
    buf_init(&name, app->a);
    tmail_app_account_name(app, i, &name);
    // Signing in is the one way left (ORD-362: no password prompt, no password_command).
    if (state->kind == tmail_state_need_password) {
        tmail_app_errorf(app, "%.*s needs you to sign in: P on its row opens your browser", (int)name.len, name.ptr);
    }
    // Why it's offline, once: each later try that fails says nothing until it was back.
    if (state->kind == tmail_state_offline && !acc->said_offline) {
        tmail_app_errorf(app, "%.*s is offline, and tried again by itself: %.*s", (int)name.len, name.ptr,
                         (int)state->why.len, state->why.ptr);
    }
    // What said so isn't left standing once it's back.
    if (state->kind == tmail_state_online && acc->said_offline &&
        str_starts_with(buf_str(&app->status.text), buf_str(&name)) &&
        str_starts_with(str_slice(buf_str(&app->status.text), name.len, app->status.text.len - name.len),
                        STR(" is offline, and tried again"))) {
        tmail_app_infof(app, "%.*s is online again", (int)name.len, name.ptr);
    }
    acc->said_offline = state->kind == tmail_state_offline || (acc->said_offline && state->kind == tmail_state_connecting);
    if (state->kind != tmail_state_online && state->kind != tmail_state_connecting) {
        bufs_clear(&acc->syncing);
    }
    acc->state.kind = state->kind;
    acc->state.refused = state->refused;
    buf_clear(&acc->state.why);
    put(&acc->state.why, &state->why);
    buf_drop(&name);
}

static bool has_folder(const struct tmail_app_account *acc, str name) {
    for (size_t k = 0; k < acc->folders.len; k++) {
        if (str_eq(buf_str(&acc->folders.items[k].name), name)) {
            return true;
        }
    }
    return false;
}

// The server's own list, for when it can't be kept or read back.
static void folders_copy(const struct tmail_folders *from, struct tmail_folders *out, struct allocator *a) {
    for (size_t k = 0; k < from->len; k++) {
        const struct tmail_folder *f = &from->items[k];
        struct tmail_folder *to = DECL_PUSH(*out, a);
        tmail_folder_init(to, a);
        put(&to->name, &f->name);
        put(&to->shown, &f->shown);
        put(&to->delimiter, &f->delimiter);
        to->has_delimiter = f->has_delimiter;
        to->role = f->role;
        to->selectable = f->selectable;
        to->unread = f->unread;
        to->total = f->total;
    }
    if (out->len > 0) {
        tmail_sort_folders(out->items, out->len);
    }
}

static void on_folders(struct tmail_app *app, size_t i, const struct tmail_folders *folders) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    str id = buf_str(&acc->id);
    struct tmail_err err;
    bool kept = tmail_store_set_folders(&app->store, id, folders->items, folders->len, &err) == status_ok;
    if (kept) {
        for (size_t k = 0; k < folders->len; k++) {
            const struct tmail_folder *f = &folders->items[k];
            tmail_app_stored(STR("set_counts"),
                             tmail_store_set_counts(&app->store, id, buf_str(&f->name), f->unread, f->total, &err),
                             &err);
        }
    }
    struct tmail_folders now = {0};
    if (!kept || tmail_store_folders(&app->store, id, &now, app->a, &err) != status_ok) {
        tmail_folders_drop(&now);
        now = (struct tmail_folders){0};
        folders_copy(folders, &now, app->a);
    }
    if (now.len > 0) {
        tmail_folders_drop(&acc->folders);
        acc->folders = now; // moved
    }
    // Deletes waiting in a folder the server no longer has went with it: not asked for again at
    // every start.
    struct tmail_pending_deletes pending = {0};
    if (folders->len > 0 && tmail_store_pending_deletes(&app->store, id, &pending, app->a, &err) == status_ok) {
        for (size_t k = 0; k < pending.len; k++) {
            const struct tmail_pending_delete *p = &pending.items[k];
            bool there = false;
            for (size_t f = 0; f < folders->len; f++) {
                there = there || str_eq(buf_str(&folders->items[f].name), buf_str(&p->folder));
            }
            if (!there) {
                tmail_app_stored(STR("done_deletes"),
                                 tmail_store_done_deletes(&app->store, id, buf_str(&p->folder), p->uids.items,
                                                          p->uids.len, &err),
                                 &err);
            }
        }
    }
    tmail_pending_deletes_drop(&pending);
    if (!app->place.all_inboxes && app->place.account == i && !has_folder(acc, buf_str(&app->place.folder))) {
        tmail_app_place_set(app, false, i, tmail_app_inbox(acc));
        tmail_app_reload(app);
    }
}

static void on_older(struct tmail_app *app, size_t i, const struct tmail_event *e) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    str id = buf_str(&acc->id);
    str folder = buf_str(&e->folder);
    struct tmail_err err;
    tmail_app_stored(STR("add_headers"),
                     tmail_store_add_headers(&app->store, id, folder, e->headers.items, e->headers.len, &err), &err);
    struct tmail_known known = {0};
    if (tmail_store_known(&app->store, id, folder, &known, &err) != status_ok) {
        known = (struct tmail_known){0};
    }
    if (known.high > 0 && e->low < known.low) {
        known.low = e->low;
        tmail_app_stored(STR("set_known"), tmail_store_set_known(&app->store, id, folder, known, &err), &err);
    }
    // Asked again only if more came back.
    if (e->headers.len > 0) {
        tmail_bufs_take(&acc->older_asked, folder);
    }
    if (tmail_app_shows(app, i, folder)) {
        tmail_app_reload(app);
    }
}

static bool reader_is(const struct tmail_app_reader *r, size_t i, str folder, uint32_t uid) {
    return r != nullptr && r->account == i && r->uid == uid && str_eq(buf_str(&r->folder), folder);
}

static void on_body(struct tmail_app *app, size_t i, struct tmail_event *e) {
    str id = buf_str(&app->accounts.items[i].id);
    str folder = buf_str(&e->folder);
    struct tmail_app_reader *r = app->reader;
    bool reading = reader_is(r, i, folder, e->uid);
    struct tmail_err err;
    switch (e->answer) {
    case tmail_answer_found: {
        str raw = buf_str(&e->bytes);
        tmail_app_stored(STR("save_body"), tmail_store_save_body(&app->store, id, folder, e->uid, raw, &err), &err);
        tmail_app_agent_downloaded(app, i, folder, e->uid, e->answer, raw);
        tmail_app_pending_downloaded(app, i, folder, e->uid, true, raw, STR(""));
        struct tmail_bufs folders = {0};
        struct tmail_u32s uids = {0};
        struct tmail_bufs raws = {0};
        tmail_bufs_push(&folders, folder, app->a);
        tmail_u32s_push(&uids, e->uid, app->a);
        tmail_bufs_push(&raws, raw, app->a);
        tmail_app_make_previews(app, i, &folders, &uids, &raws);
        tmail_bufs_drop(&folders);
        tmail_u32s_drop(&uids);
        tmail_bufs_drop(&raws);
        if (reading) {
            buf_clear(&r->raw);
            buf_put(&r->raw, raw);
            r->has_raw = true;
            tmail_app_render(app);
        }
        break;
    }
    case tmail_answer_gone:
        tmail_app_agent_downloaded(app, i, folder, e->uid, e->answer, STR(""));
        tmail_app_pending_downloaded(app, i, folder, e->uid, false, STR(""), STR("This message is gone from the server"));
        if (reading) {
            buf_clear(&r->error);
            buf_put(&r->error, STR("This message is gone from the server"));
            r->has_error = true;
        }
        break;
    case tmail_answer_failed:
        tmail_app_agent_downloaded(app, i, folder, e->uid, e->answer, buf_str(&e->bytes));
        tmail_app_pending_downloaded(app, i, folder, e->uid, false, STR(""), buf_str(&e->bytes));
        if (reading) {
            buf_clear(&r->error);
            put(&r->error, &e->bytes);
            r->has_error = true;
        }
        break;
    }
}

static void on_searched(struct tmail_app *app, size_t i, const struct tmail_event *e) {
    str id = buf_str(&app->accounts.items[i].id);
    str folder = buf_str(&e->folder);
    struct tmail_err err;
    tmail_app_stored(STR("add_headers"),
                     tmail_store_add_headers(&app->store, id, folder, e->headers.items, e->headers.len, &err), &err);
    // Of what is shown now: the same words may have been searched elsewhere before.
    if (app->has_search && str_eq(buf_str(&app->search), buf_str(&e->query)) && tmail_app_shows(app, i, folder)) {
        for (size_t k = 0; k < e->headers.len; k++) {
            tmail_keys_add(&app->searched, i, folder, e->headers.items[k].uid, app->a);
        }
        tmail_app_reload(app);
        struct buf said;
        buf_init(&said, app->a);
        // In all inboxes each server answers in its own time: all found so far.
        size_t n = app->place.all_inboxes ? app->searched.len : e->headers.len;
        tmail_plural(n, STR("message"), &said);
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_folder_name(app, i, folder, &name);
        tmail_app_infof(app, "The server found %.*s in %.*s", (int)said.len, said.ptr, (int)name.len, name.ptr);
        buf_drop(&name);
        buf_drop(&said);
    }
}

static void on_moved_back(struct tmail_app *app, size_t i, const struct tmail_event *e) {
    str id = buf_str(&app->accounts.items[i].id);
    str folder = buf_str(&e->folder);
    // Off the list here: the next check of to brings them back there.
    uint32_t unread = tmail_app_unread_among(app, i, folder, e->uids.items, e->uids.len);
    struct tmail_err err;
    tmail_app_stored(STR("remove"), tmail_store_remove(&app->store, id, folder, e->uids.items, e->uids.len, &err),
                     &err);
    struct tmail_keys keys = {0};
    uint64_t now = platform_timer_ms();
    for (size_t k = 0; k < e->uids.len; k++) {
        tmail_keys_at_put(&app->local_removed, i, folder, e->uids.items[k], now, app->a);
        tmail_keys_add(&keys, i, folder, e->uids.items[k], app->a);
    }
    tmail_app_note_removed(app, i, folder, e->uids.len, unread);
    tmail_app_take_off_list(app, keys.items, keys.len);
    tmail_keys_drop(&keys);
    tmail_app_folder_changed(app, i, folder);
    tmail_app_folder_changed(app, i, buf_str(&e->to));
    if (e->uids.len < e->count) {
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_folder_name(app, i, folder, &name);
        tmail_app_errorf(app, "%llu of them weren't in %.*s any more, so stay where they are",
                         (unsigned long long)(e->count - e->uids.len), (int)name.len, name.ptr);
        buf_drop(&name);
    }
}

void tmail_app_on_worker(struct tmail_app *app, size_t i, struct tmail_event *e) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    str id = buf_str(&acc->id);
    struct tmail_err err;
    switch (e->kind) {
    case tmail_event_state:
        on_state(app, i, &e->state);
        break;
    case tmail_event_folders:
        on_folders(app, i, &e->folders);
        break;
    case tmail_event_synced:
        tmail_app_on_synced(app, i, &e->synced);
        break;
    case tmail_event_older:
        on_older(app, i, e);
        break;
    case tmail_event_body:
        on_body(app, i, e);
        break;
    case tmail_event_searched:
        on_searched(app, i, e);
        break;
    case tmail_event_done:
        tmail_app_folder_changed(app, i, buf_str(&e->folder));
        break;
    case tmail_event_moved:
        // Where the move put them, for undoing it.
        if (e->floor != 0) {
            (void)tmail_store_set_moved(&app->store, id, buf_str(&e->folder), e->uidvalidity, e->uids.items,
                                        e->uids.len, buf_str(&e->to), e->to_uidvalidity, e->floor, &err);
        }
        break;
    case tmail_event_moved_back:
        on_moved_back(app, i, e);
        break;
    case tmail_event_waiting:
        acc->waiting = (size_t)e->count;
        break;
    case tmail_event_deleted:
        if (e->all) {
            tmail_app_stored(STR("done_deletes"),
                             tmail_store_done_deletes(&app->store, id, buf_str(&e->folder), e->uids.items,
                                                      e->uids.len, &err),
                             &err);
        } else {
            tmail_app_info(app, STR("Deleted here; on the server they stay marked until another program's "
                                    "deletions there are done"));
        }
        break;
    case tmail_event_appended:
        tmail_app_on_appended(app, e->id, e->failed, buf_str(&e->error));
        tmail_app_folder_changed(app, i, buf_str(&e->folder));
        break;
    case tmail_event_headers:
        tmail_app_stored(STR("add_headers"),
                         tmail_store_add_headers(&app->store, id, buf_str(&e->folder), e->headers.items,
                                                 e->headers.len, &err),
                         &err);
        if (tmail_app_shows(app, i, buf_str(&e->folder))) {
            tmail_app_reload(app);
        }
        break;
    case tmail_event_failed: {
        bufs_clear(&acc->syncing);
        if (str_eq(buf_str(&e->error), STR("offline"))) {
            if (app->has_search && str_eq(buf_str(&e->what), STR("searching"))) {
                tmail_app_info(app, STR("Offline: only what is on this PC was searched"));
            }
            break;
        }
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_account_name(app, i, &name);
        tmail_app_errorf(app, "%.*s: %.*s failed: %.*s", (int)name.len, name.ptr, (int)e->what.len, e->what.ptr,
                         (int)e->error.len, e->error.ptr);
        buf_drop(&name);
        break;
    }
    case tmail_event_changed:
        tmail_app_sync_folder(app, i, buf_str(&e->folder));
        break;
    }
    tmail_event_drop(e);
}

void tmail_app_folder_changed(struct tmail_app *app, size_t i, str folder) {
    if (!has_folder(&app->accounts.items[i], folder)) {
        // A folder just made: list them again.
        struct tmail_request r;
        tmail_request_init(&r, tmail_request_folders, app->a);
        tmail_app_send(app, i, &r);
    } else if (tmail_app_shows(app, i, folder)) {
        tmail_app_sync_folder(app, i, folder);
    }
}

static bool flags_has(const struct tmail_uid_flags_list *flags, uint32_t uid) {
    for (size_t k = 0; k < flags->len; k++) {
        if (flags->items[k].uid == uid) {
            return true;
        }
    }
    return false;
}

static int u32_order(const void *x, const void *y) {
    uint32_t a = *(const uint32_t *)x;
    uint32_t b = *(const uint32_t *)y;
    return (a > b) - (a < b);
}

// What a check found compared with the cache: messages gone are removed, those the cache lost
// are asked for again, and flags are taken unless changed here a moment ago.
static void synced_checked(struct tmail_app *app, size_t i, const struct tmail_synced *s) {
    str id = buf_str(&app->accounts.items[i].id);
    str folder = buf_str(&s->folder);
    struct tmail_err err;
    struct tmail_u32s cached = {0};
    if (tmail_store_uids(&app->store, id, folder, s->checked_low, s->checked_high, &cached, app->a, &err) !=
        status_ok) {
        tmail_u32s_drop(&cached);
    }
    struct tmail_u32s gone = {0};
    for (size_t k = 0; k < cached.len; k++) {
        if (!flags_has(&s->flags, cached.items[k])) {
            tmail_u32s_push(&gone, cached.items[k], app->a);
        }
    }
    tmail_app_stored(STR("remove"), tmail_store_remove(&app->store, id, folder, gone.items, gone.len, &err), &err);
    tmail_u32s_drop(&gone);
    // Messages the server has that the cache lost (a move or delete the server refused) come back,
    // unless moved away here just now.
    uint64_t now = platform_timer_ms();
    uint64_t cutoff = now > TMAIL_LOCAL_FLAGS_WIN ? now - TMAIL_LOCAL_FLAGS_WIN + 1 : 0;
    tmail_keys_at_since(&app->local_removed, cutoff);
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_headers, app->a);
    for (size_t k = 0; k < s->flags.len; k++) {
        uint32_t uid = s->flags.items[k].uid;
        uint64_t at = 0;
        if (!tmail_u32s_has(&cached, uid) && !tmail_u32s_has(&r.uids, uid) &&
            !tmail_keys_at_find(&app->local_removed, i, folder, uid, &at)) {
            tmail_u32s_push(&r.uids, uid, app->a);
        }
    }
    tmail_u32s_drop(&cached);
    if (r.uids.len > 0) {
        qsort(r.uids.items, r.uids.len, sizeof r.uids.items[0], u32_order);
        if (r.uids.len > 1000) {
            r.uids.len = 1000;
        }
        buf_put(&r.folder, folder);
        r.uidvalidity = s->uidvalidity;
        tmail_app_send(app, i, &r);
    } else {
        tmail_request_drop(&r);
    }
    // Flags changed here a moment ago stay as they are.
    tmail_keys_at_since(&app->local_flags, cutoff);
    struct tmail_uid_flags_list flags = {0};
    for (size_t k = 0; k < s->flags.len; k++) {
        uint64_t at = 0;
        if (!tmail_keys_at_find(&app->local_flags, i, folder, s->flags.items[k].uid, &at)) {
            struct tmail_uid_flags *f = DECL_PUSH(flags, app->a);
            f->uid = s->flags.items[k].uid;
            tmail_app_flags_copy(&f->flags, &s->flags.items[k].flags, app->a);
        }
    }
    tmail_app_stored(STR("set_flags"), tmail_store_set_flags(&app->store, id, folder, flags.items, flags.len, &err),
                     &err);
    tmail_uid_flags_list_drop(&flags);
}

// announce: new mail told about, with its account's name when there's more than one.
static void announce_one(struct tmail_app *app, size_t i, const struct tmail_summary *s) {
    struct buf account;
    buf_init(&account, app->a);
    if (app->accounts.len > 1) {
        tmail_app_account_name(app, i, &account);
    }
    tmail_notifier_add(&app->notifier, buf_str(&account), tmail_addr_short(&s->from), buf_str(&s->subject));
    buf_drop(&account);
}

void tmail_app_on_synced(struct tmail_app *app, size_t i, const struct tmail_synced *s) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    struct buf idb;
    buf_init(&idb, app->a);
    put(&idb, &acc->id);
    str id = buf_str(&idb);
    str folder = buf_str(&s->folder);
    struct tmail_err err;
    tmail_bufs_take(&acc->syncing, folder);
    struct tmail_known before = {0};
    if (tmail_store_known(&app->store, id, folder, &before, &err) != status_ok) {
        before = (struct tmail_known){0};
    }
    if (s->reset) {
        tmail_app_stored(STR("reset_folder"), tmail_store_reset_folder(&app->store, id, folder, &err), &err);
        // Its UIDs mean other messages now: nothing may act on the old.
        if (app->reader != nullptr && app->reader->account == i && str_eq(buf_str(&app->reader->folder), folder)) {
            tmail_app_reader_close(app);
            if (app->focus == tmail_focus_reader) {
                app->focus = tmail_focus_list;
            }
        }
        for (size_t k = app->marked.len; k-- > 0;) {
            const struct tmail_key *m = &app->marked.items[k];
            if (m->account == i && str_eq(buf_str(&m->folder), folder)) {
                (void)tmail_keys_take(&app->marked, m->account, folder, m->uid);
            }
        }
    }
    tmail_app_stored(STR("add_headers"),
                     tmail_store_add_headers(&app->store, id, folder, s->new_headers.items, s->new_headers.len, &err),
                     &err);
    // People who write to you are offered when you write.
    struct tmail_addr *senders = ALLOC(app->a, struct tmail_addr, s->new_headers.len + 1);
    for (size_t k = 0; k < s->new_headers.len; k++) {
        senders[k] = s->new_headers.items[k].summary.from;
    }
    tmail_app_stored(STR("remember"),
                     tmail_store_remember(&app->store, senders, s->new_headers.len, false,
                                          platform_unix_ms() / 1000, &err),
                     &err);
    ALLOC_DROP(app->a, senders, s->new_headers.len + 1);
    if (s->checked) {
        synced_checked(app, i, s);
    }
    struct tmail_known known = {.uidvalidity = s->uidvalidity, .low = s->low, .high = s->high};
    tmail_app_stored(STR("set_known"), tmail_store_set_known(&app->store, id, folder, known, &err), &err);
    tmail_keys_clear(&app->meant);
    tmail_app_stored(STR("set_counts"), tmail_store_set_counts(&app->store, id, folder, s->unread, s->total, &err),
                     &err);
    acc = &app->accounts.items[i];
    for (size_t k = 0; k < acc->folders.len; k++) {
        struct tmail_folder *f = &acc->folders.items[k];
        if (str_eq(buf_str(&f->name), folder)) {
            f->unread = s->unread;
            f->total = s->total;
            break;
        }
    }
    // New unread mail in an inbox checked before is announced.
    if (str_eq(tmail_app_inbox(acc), folder) && before.high > 0 && !s->reset) {
        for (size_t k = 0; k < s->new_headers.len; k++) {
            const struct tmail_header *h = &s->new_headers.items[k];
            if (!h->flags.seen && h->uid > before.high) {
                announce_one(app, i, &h->summary);
            }
        }
    }
    if (tmail_app_shows(app, i, folder)) {
        tmail_app_reload(app);
    }
    buf_drop(&idb);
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

void tmail_app_redo_deletes(struct tmail_app *app, size_t i) {
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (app->demo || acc->worker == nullptr) {
        return;
    }
    struct buf idb;
    buf_init(&idb, app->a);
    put(&idb, &acc->id);
    str id = buf_str(&idb);
    struct tmail_err err;
    struct tmail_pending_deletes pending = {0};
    if (tmail_store_pending_deletes(&app->store, id, &pending, app->a, &err) == status_ok) {
        for (size_t k = 0; k < pending.len; k++) {
            const struct tmail_pending_delete *p = &pending.items[k];
            str folder = buf_str(&p->folder);
            uint32_t now = tmail_app_uidvalidity(app, i, folder);
            const struct tmail_app_account *in = &app->accounts.items[i];
            bool gone = tmail_app_folders_known(in) && !has_folder(in, folder);
            if (gone || (now != 0 && p->uidvalidity != 0 && now != p->uidvalidity)) {
                tmail_app_stored(STR("done_deletes"),
                                 tmail_store_done_deletes(&app->store, id, folder, p->uids.items, p->uids.len, &err),
                                 &err);
                continue;
            }
            struct tmail_request r;
            tmail_request_init(&r, tmail_request_delete, app->a);
            buf_put(&r.folder, folder);
            for (size_t u = 0; u < p->uids.len; u++) {
                tmail_u32s_push(&r.uids, p->uids.items[u], app->a);
            }
            r.uidvalidity = p->uidvalidity;
            tmail_app_send(app, i, &r);
        }
    }
    tmail_pending_deletes_drop(&pending);
    buf_drop(&idb);
}

void tmail_app_ask_quit(struct tmail_app *app) {
    size_t waiting = 0;
    for (size_t i = 0; i < app->accounts.len; i++) {
        waiting += app->accounts.items[i].waiting;
    }
    if (waiting > 0) {
        struct tmail_confirm c = {.kind = tmail_confirm_quit, .waiting = waiting};
        buf_init(&c.folder, app->a);
        tmail_app_ask(app, &c);
    } else {
        app->quit = true;
    }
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
