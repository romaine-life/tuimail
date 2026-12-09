// One worker per account (worker.rs): a thread that holds the connection, runs what the app asks
// for in order, and reports back as events. The app keeps the cache; a worker never touches it.
// For IMAP accounts whose server can, a second thread waits on the inbox (IDLE) on a connection of
// its own, so new mail shows at once. Through tuimail's session (pc.c), a worker is a forwarder: its
// requests, sends, sign-ins and passwords go to the session's worker for the account.
//
// Stopping a worker (the Rust's dropping it) closes its gate at once, so the app hears nothing more
// from it, and shuts its connections down, so a wait on a server ends; its threads end on their own
// after, holding what they use.
#include "tmail.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "platform/core.h"

// After a failed connection, requests fail at once for this long instead of each waiting to time out.
#define OFFLINE_FOR_MS 20'000u
// IDLE is renewed this often (servers drop it after 30 minutes).
#define IDLE_FOR_MS ((uint64_t)25 * 60 * 1000)
// The most folders whose counts are asked for.
#define MAX_STATUS 200u
// The most new POP3 messages downloaded in one check.
#define POP_BATCH 300u
// The biggest POP3 message downloaded.
#define POP_MAX ((size_t)60 << 20U)
// The most bytes one check downloads before leaving the rest for the next.
#define POP_BYTES ((size_t)256 << 20U)
// How many times a held change may break a connection that was up before it's given up: one that
// fails the same way each time would otherwise hold every later change, and the account, offline.
#define MAX_TRIES 3u
// While changes are held for a lost connection, it's tried again this often.
#define RETRY_EVERY_MS 30'000u
// The most newest matches a server search lists.
#define MAX_SEARCHED 200u

// --- Requests and events ---------------------------------------------------------------------------

void tmail_request_init(struct tmail_request *r, enum tmail_request_kind kind, struct allocator *a) {
    *r = (struct tmail_request){.kind = kind};
    buf_init(&r->folder, a);
    buf_init(&r->to, a);
    buf_init(&r->raw, a);
    buf_init(&r->tag, a);
    buf_init(&r->query, a);
}

static void wk_moved_ids_drop(struct tmail_moved_ids *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].id);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_moved_ids){0};
}

void tmail_request_drop(struct tmail_request *r) {
    buf_drop(&r->folder);
    buf_drop(&r->to);
    buf_drop(&r->raw);
    buf_drop(&r->tag);
    buf_drop(&r->query);
    tmail_flags_drop(&r->flags);
    tmail_u32s_drop(&r->uids);
    wk_moved_ids_drop(&r->moved);
    tmail_bufs_drop(&r->seen);
    tmail_bufs_drop(&r->remove);
}

static void wk_bufs_copy(struct tmail_bufs *dst, const struct tmail_bufs *src, struct allocator *a) {
    for (size_t i = 0; i < src->len; i++) {
        tmail_bufs_push(dst, buf_str(&src->items[i]), a);
    }
}

static void wk_u32s_copy(struct tmail_u32s *dst, const struct tmail_u32s *src, struct allocator *a) {
    for (size_t i = 0; i < src->len; i++) {
        *DECL_PUSH(*dst, a) = src->items[i];
    }
}

void tmail_request_copy(struct tmail_request *dst, const struct tmail_request *src, struct allocator *a) {
    tmail_request_init(dst, src->kind, a);
    dst->flag = src->flag;
    dst->on = src->on;
    dst->retry = src->retry;
    dst->first_check = src->first_check;
    dst->count = src->count;
    dst->below = src->below;
    dst->uid = src->uid;
    dst->uidvalidity = src->uidvalidity;
    dst->floor = src->floor;
    dst->id = src->id;
    dst->known = src->known;
    buf_put(&dst->folder, buf_str(&src->folder));
    buf_put(&dst->to, buf_str(&src->to));
    buf_put(&dst->raw, buf_str(&src->raw));
    buf_put(&dst->tag, buf_str(&src->tag));
    buf_put(&dst->query, buf_str(&src->query));
    dst->flags.seen = src->flags.seen;
    dst->flags.flagged = src->flags.flagged;
    dst->flags.answered = src->flags.answered;
    dst->flags.draft = src->flags.draft;
    wk_bufs_copy(&dst->flags.tags, &src->flags.tags, a);
    wk_u32s_copy(&dst->uids, &src->uids, a);
    for (size_t i = 0; i < src->moved.len; i++) {
        struct tmail_moved_id *m = DECL_PUSH(dst->moved, a);
        buf_init(&m->id, a);
        buf_put(&m->id, buf_str(&src->moved.items[i].id));
        m->size = src->moved.items[i].size;
    }
    wk_bufs_copy(&dst->seen, &src->seen, a);
    wk_bufs_copy(&dst->remove, &src->remove, a);
}

bool tmail_request_changes(const struct tmail_request *r) {
    switch (r->kind) {
    case tmail_request_flag:
    case tmail_request_tag:
    case tmail_request_move:
    case tmail_request_move_back:
    case tmail_request_delete:
        return true;
    case tmail_request_append:
        return r->retry;
    case tmail_request_folders:
    case tmail_request_sync:
    case tmail_request_older:
    case tmail_request_body:
    case tmail_request_headers:
    case tmail_request_search:
    case tmail_request_pop:
        return false;
    }
    return false;
}

str tmail_request_what(const struct tmail_request *r) {
    switch (r->kind) {
    case tmail_request_folders:
        return STR("listing folders");
    case tmail_request_older:
        return STR("fetching older mail");
    case tmail_request_body:
        return STR("downloading the message");
    case tmail_request_flag:
        return STR("changing flags");
    case tmail_request_tag:
        return STR("tagging");
    case tmail_request_move:
    case tmail_request_move_back:
        return STR("moving mail");
    case tmail_request_delete:
        return STR("deleting mail");
    case tmail_request_append:
        return STR("saving a copy");
    case tmail_request_search:
        return STR("searching");
    case tmail_request_sync:
    case tmail_request_headers:
    case tmail_request_pop:
        return STR("checking for mail");
    }
    return STR("checking for mail");
}

void tmail_requests_drop(struct tmail_requests *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_request_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_requests){0};
}

void tmail_event_init(struct tmail_event *e, enum tmail_event_kind kind, struct allocator *a) {
    *e = (struct tmail_event){.kind = kind};
    buf_init(&e->folder, a);
    buf_init(&e->to, a);
    buf_init(&e->query, a);
    buf_init(&e->bytes, a);
    buf_init(&e->what, a);
    buf_init(&e->error, a);
    buf_init(&e->state.why, a);
    buf_init(&e->synced.folder, a);
}

void tmail_event_drop(struct tmail_event *e) {
    buf_drop(&e->folder);
    buf_drop(&e->to);
    buf_drop(&e->query);
    buf_drop(&e->bytes);
    buf_drop(&e->what);
    buf_drop(&e->error);
    buf_drop(&e->state.why);
    tmail_u32s_drop(&e->uids);
    tmail_folders_drop(&e->folders);
    tmail_headers_drop(&e->headers);
    buf_drop(&e->synced.folder);
    tmail_headers_drop(&e->synced.new_headers);
    tmail_uid_flags_list_drop(&e->synced.flags);
    tmail_bufs_drop(&e->popped.new_ids);
    tmail_bufs_drop(&e->popped.new_raws);
    tmail_bufs_drop(&e->popped.skipped);
    tmail_bufs_drop(&e->popped.on_server);
    tmail_bufs_drop(&e->popped.deleted);
}

// --- The gate ----------------------------------------------------------------------------------------

struct tmail_gate {
    _Atomic size_t refs;
    struct platform_mutex lock;
    bool open;
    struct tmail_sink sink;
};

struct tmail_gate *tmail_gate_new(struct tmail_sink sink) {
    struct tmail_gate *g = ALLOC_ZEROED(alloc_heap(), struct tmail_gate, 1);
    atomic_init(&g->refs, 1);
    platform_mutex_init(&g->lock);
    g->open = true;
    g->sink = sink;
    return g;
}

struct tmail_gate *tmail_gate_ref(struct tmail_gate *g) {
    atomic_fetch_add(&g->refs, 1);
    return g;
}

void tmail_gate_unref(struct tmail_gate *g) {
    if (g == nullptr || atomic_fetch_sub(&g->refs, 1) != 1) {
        return;
    }
    platform_mutex_finish(&g->lock);
    ALLOC_DROP(alloc_heap(), g, 1);
}

void tmail_gate_emit(struct tmail_gate *g, struct tmail_event *e) {
    platform_mutex_lock(&g->lock);
    if (g->open) {
        g->sink.event(g->sink.self, e);
    } else {
        tmail_event_drop(e);
    }
    platform_mutex_unlock(&g->lock);
}

void tmail_gate_close(struct tmail_gate *g) {
    platform_mutex_lock(&g->lock);
    g->open = false;
    platform_mutex_unlock(&g->lock);
}

void tmail_report_failure(const struct tmail_request *r, str error, struct tmail_gate *gate) {
    struct tmail_event e;
    if (r->kind == tmail_request_append) {
        tmail_event_init(&e, tmail_event_appended, alloc_heap());
        buf_put(&e.folder, buf_str(&r->folder));
        e.id = r->id;
        e.failed = true;
        buf_put(&e.error, error);
    } else if (r->kind == tmail_request_body) {
        tmail_event_init(&e, tmail_event_body, alloc_heap());
        buf_put(&e.folder, buf_str(&r->folder));
        e.uid = r->uid;
        e.answer = tmail_answer_failed;
        buf_put(&e.bytes, str_eq(error, STR("offline")) ? STR("Not downloaded: the account is offline") : error);
    } else {
        tmail_event_init(&e, tmail_event_failed, alloc_heap());
        buf_put(&e.what, tmail_request_what(r));
        buf_put(&e.error, error);
    }
    tmail_gate_emit(gate, &e);
}

// --- Batches -----------------------------------------------------------------------------------------

static bool wk_same_download(const struct tmail_request *x, const struct tmail_request *y) {
    return x->kind == tmail_request_body && y->kind == tmail_request_body && x->uid == y->uid &&
           x->uidvalidity == y->uidvalidity && str_eq(buf_str(&x->folder), buf_str(&y->folder));
}

static bool wk_same_check(const struct tmail_request *x, const struct tmail_request *y) {
    if (x->kind != y->kind) {
        return false;
    }
    if (x->kind == tmail_request_folders || x->kind == tmail_request_pop) {
        return true;
    }
    return x->kind == tmail_request_sync && str_eq(buf_str(&x->folder), buf_str(&y->folder));
}

static void wk_requests_remove(struct tmail_requests *list, size_t i) {
    tmail_request_drop(&list->items[i]);
    memmove(&list->items[i], &list->items[i + 1], (list->len - i - 1) * sizeof list->items[0]);
    list->len--;
}

void tmail_batch(struct tmail_request *first, struct platform_queue *queue, struct tmail_requests *out) {
    struct tmail_requests all = {0};
    *DECL_PUSH(all, alloc_heap()) = *first;
    struct tmail_request next;
    while (platform_queue_try_recv(queue, &next)) {
        *DECL_PUSH(all, alloc_heap()) = next;
    }
    for (size_t k = 0; k < all.len; k++) {
        struct tmail_request *request = &all.items[k];
        // A download already asked for answers everyone waiting for it.
        bool downloading = false;
        for (size_t i = 0; i < out->len; i++) {
            downloading = downloading || wk_same_download(&out->items[i], request);
        }
        if (downloading) {
            tmail_request_drop(request);
            continue;
        }
        // The later one goes last, so a change asked for in between (a flag set) is made before the
        // check reads the flags back.
        for (size_t i = 0; i < out->len; i++) {
            if (wk_same_check(&out->items[i], request)) {
                wk_requests_remove(out, i);
                break;
            }
        }
        *DECL_PUSH(*out, alloc_heap()) = *request;
    }
    if (all.a != nullptr) {
        ALLOC_DROP(all.a, all.items, all.cap);
    }
}

// --- The worker -------------------------------------------------------------------------------------

struct tmail_worker {
    _Atomic size_t refs;
    struct platform_mutex lock;
    struct platform_cond cond; // stopping wakes the watcher's pauses
    bool stopped;
    bool watching;
    // The connections in use, the main one's and the watcher's: stopping shuts them down.
    struct tmail_conn *conns[2];
    struct tmail_gate *gate;
    struct tmail_credentials *creds;
    struct netclient_tls_trust *trust;
    struct tmail_endpoint incoming;
    struct tmail_endpoint smtp;
    struct platform_queue *requests; // struct tmail_request, a local worker's
    // Through the session: the link and the account's id there.
    struct tmail_session_link *link;
    struct buf account;
};

static struct tmail_worker *worker_ref(struct tmail_worker *w) {
    atomic_fetch_add(&w->refs, 1);
    return w;
}

static void worker_unref(struct tmail_worker *w) {
    if (atomic_fetch_sub(&w->refs, 1) != 1) {
        return;
    }
    if (w->requests != nullptr) {
        struct tmail_request r;
        while (platform_queue_try_recv(w->requests, &r)) {
            tmail_request_drop(&r);
        }
        platform_queue_unref(w->requests);
    }
    if (w->link != nullptr) {
        tmail_session_link_unref(w->link);
    }
    buf_drop(&w->account);
    tmail_gate_unref(w->gate);
    tmail_credentials_unref(w->creds);
    netclient_tls_trust_free(w->trust);
    platform_cond_finish(&w->cond);
    platform_mutex_finish(&w->lock);
    ALLOC_DROP(alloc_heap(), w, 1);
}

// Every worker thread, counted, so the app (and a test) can wait for them to end.
static struct platform_mutex wk_threads_lock = PLATFORM_MUTEX_INIT;
static struct platform_cond wk_threads_cond;
static bool wk_threads_cond_made;
static size_t wk_threads;

// A worker thread's last step: its reference let go, and it's counted out.
static void wk_thread_end(struct tmail_worker *w) {
    worker_unref(w);
    platform_mutex_lock(&wk_threads_lock);
    wk_threads--;
    platform_cond_broadcast(&wk_threads_cond);
    platform_mutex_unlock(&wk_threads_lock);
}

bool tmail_workers_wait(uint64_t ms) {
    uint64_t until = tmail_size_add(platform_timer_ms(), ms);
    platform_mutex_lock(&wk_threads_lock);
    while (wk_threads > 0) {
        uint64_t now = platform_timer_ms();
        if (now >= until) {
            break;
        }
        (void)platform_cond_wait_ms(&wk_threads_cond, &wk_threads_lock, until - now);
    }
    bool ended = wk_threads == 0;
    platform_mutex_unlock(&wk_threads_lock);
    return ended;
}

// Starts run(w) on a thread of its own, let go; w is the thread's reference, let go if it can't start.
static bool wk_thread_start(void (*run)(void *arg), struct tmail_worker *w, const char *name, struct error *e) {
    platform_mutex_lock(&wk_threads_lock);
    if (!wk_threads_cond_made) {
        platform_cond_init(&wk_threads_cond);
        wk_threads_cond_made = true;
    }
    wk_threads++;
    platform_mutex_unlock(&wk_threads_lock);
    struct platform_thread *t = nullptr;
    if (platform_thread_start(run, w, 0, name, &t, e) == status_ok) {
        platform_thread_detach(t);
        return true;
    }
    wk_thread_end(w);
    return false;
}

static bool wk_stopped(struct tmail_worker *w) {
    platform_mutex_lock(&w->lock);
    bool s = w->stopped;
    platform_mutex_unlock(&w->lock);
    return s;
}

// Waits ms, or less once the worker stops: false when it has.
static bool wk_pause_ms(struct tmail_worker *w, uint64_t ms) {
    uint64_t until = tmail_size_add(platform_timer_ms(), ms);
    platform_mutex_lock(&w->lock);
    while (!w->stopped) {
        uint64_t now = platform_timer_ms();
        if (now >= until) {
            break;
        }
        (void)platform_cond_wait_ms(&w->cond, &w->lock, until - now);
    }
    bool going = !w->stopped;
    platform_mutex_unlock(&w->lock);
    return going;
}

// The connection a thread is on (slot 0 the main one, 1 the watcher's), shut down at once when the
// worker has stopped already.
static void wk_using_conn(struct tmail_worker *w, size_t slot, struct tmail_conn *c) {
    platform_mutex_lock(&w->lock);
    w->conns[slot] = c;
    if (w->stopped && c != nullptr) {
        tmail_conn_shutdown(c);
    }
    platform_mutex_unlock(&w->lock);
}

static void wk_emit(struct tmail_worker *w, struct tmail_event *e) {
    tmail_gate_emit(w->gate, e);
}

static void wk_emit_state(struct tmail_worker *w, enum tmail_state_kind kind, bool refused, str why) {
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_state, alloc_heap());
    e.state.kind = kind;
    e.state.refused = refused;
    buf_put(&e.state.why, why);
    wk_emit(w, &e);
}

static void wk_emit_folder(struct tmail_worker *w, enum tmail_event_kind kind, str folder) {
    struct tmail_event e;
    tmail_event_init(&e, kind, alloc_heap());
    buf_put(&e.folder, folder);
    wk_emit(w, &e);
}

// An error's words as the app shows them: one line, at most 300 characters.
static void wk_said(const struct tmail_err *err, struct buf *out) {
    tmail_one_line(tmail_err_text(err), 300, out);
}

// A failure while connecting, sorted for the app: a password wanted or refused, else offline.
void tmail_login_failed(const struct tmail_err *err, struct tmail_state *out) {
    bool refused = err->class.kind == tmail_class_login_refused;
    if (refused || err->class.kind == tmail_class_need_password) {
        out->kind = tmail_state_need_password;
        out->refused = refused;
        return;
    }
    out->kind = tmail_state_offline;
    wk_said(err, &out->why);
}

static void wk_login_failed(struct tmail_worker *w, const struct tmail_err *err) {
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_state, alloc_heap());
    tmail_login_failed(err, &e.state);
    wk_emit(w, &e);
}

bool tmail_needs_password(const struct tmail_err *err) {
    return err->class.kind == tmail_class_need_password || err->class.kind == tmail_class_login_refused;
}

static void wk_endpoints_of(struct tmail_worker *w) {
    const struct tmail_account *a = tmail_credentials_account(w->creds);
    w->incoming = (struct tmail_endpoint){
        .host = tmail_trim(buf_str(&a->host)),
        .port = tmail_account_port(a),
        .security = a->security,
        .trust = w->trust,
    };
    w->smtp = (struct tmail_endpoint){
        .host = tmail_trim(buf_str(&a->smtp_host)),
        .port = tmail_account_smtp_port(a),
        .security = a->smtp_security,
        .trust = w->trust,
    };
}

static struct tmail_worker *wk_worker_new(struct tmail_credentials *creds, struct netclient_tls_trust *trust,
                                       struct tmail_gate *gate) {
    struct tmail_worker *w = ALLOC_ZEROED(alloc_heap(), struct tmail_worker, 1);
    atomic_init(&w->refs, 1);
    platform_mutex_init(&w->lock);
    platform_cond_init(&w->cond);
    w->gate = gate;
    w->creds = tmail_credentials_ref(creds);
    w->trust = trust;
    buf_init(&w->account, alloc_heap());
    wk_endpoints_of(w);
    return w;
}

// --- IMAP ------------------------------------------------------------------------------------------------

enum status tmail_imap_login_with(struct tmail_credentials *creds, const struct tmail_endpoint *e,
                                  struct tmail_imap *im, struct tmail_err *err) {
    struct buf secret;
    buf_init(&secret, alloc_heap());
    if (tmail_credentials_get(creds, &secret, err) != status_ok) {
        tmail_secret_drop(&secret);
        return status_failed;
    }
    const struct tmail_account *a = tmail_credentials_account(creds);
    enum status s = tmail_imap_connect(e, tmail_account_username(a), buf_str(&secret), a->auth, im, err);
    if (s == status_ok) {
        struct tmail_err ignored;
        (void)tmail_credentials_remember(creds, buf_str(&secret), &ignored);
    } else if (err->class.kind == tmail_class_login_refused) {
        tmail_credentials_refused(creds, buf_str(&secret));
    }
    tmail_secret_drop(&secret);
    return s;
}

// A folder's name as an error message shows it.
static void wk_shown_folder(str folder, struct buf *out) {
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    if (!tmail_utf7_decode(folder, &decoded)) {
        buf_clear(&decoded);
        buf_put(&decoded, folder);
    }
    tmail_one_line(buf_str(&decoded), 60, out);
    buf_drop(&decoded);
}

// Refuses, as the server would (server_refused), with folder's name in the words.
[[gnu::format(printf, 3, 0)]] static void wk_refuse_about(struct tmail_err *err, str folder, const char *format) {
    struct buf shown;
    buf_init(&shown, alloc_heap());
    wk_shown_folder(folder, &shown);
    tmail_fail(err, TMAIL_CLASS(server_refused), format, (int)shown.len, shown.ptr);
    buf_drop(&shown);
}

// SELECTs folder for something done to UIDs read under uidvalidity (0: unknown). A folder the server
// has made again since has other messages under those UIDs: that's refused, not done.
STATUS static enum status wk_select_same(struct tmail_imap *im, str folder, uint32_t uidvalidity,
                                      struct tmail_imap_selected *out, struct tmail_err *err) {
    if (tmail_imap_select(im, folder, out, err) != status_ok) {
        return status_failed;
    }
    if (uidvalidity != 0 && out->uidvalidity != uidvalidity) {
        tmail_imap_selected_drop(out);
        wk_refuse_about(err, folder, "%.*s was made again on the server, so its messages changed: nothing was done");
        return status_failed;
    }
    return status_ok;
}

// select_same, when what it says isn't wanted.
STATUS static enum status wk_select_only(struct tmail_imap *im, str folder, uint32_t uidvalidity, struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (wk_select_same(im, folder, uidvalidity, &selected, err) != status_ok) {
        return status_failed;
    }
    tmail_imap_selected_drop(&selected);
    return status_ok;
}

// What's new in folder since known, and the flags of what's cached.
STATUS static enum status wk_sync(struct tmail_imap *im, str folder, struct tmail_known known, uint32_t count,
                               struct tmail_synced *out, struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (tmail_imap_select(im, folder, &selected, err) != status_ok) {
        return status_failed;
    }
    uint32_t uidvalidity = selected.uidvalidity;
    uint32_t exists = selected.exists;
    tmail_imap_selected_drop(&selected);
    bool reset = known.uidvalidity != 0 && known.uidvalidity != uidvalidity;
    if (reset || known.uidvalidity == 0) {
        known = (struct tmail_known){0};
    }
    uint32_t want = count > 1 ? count : 1;
    struct tmail_u32s uids = {0};
    enum status s = status_ok;
    if (exists == 0) {
        // nothing
    } else if (known.high == 0) {
        // The newest count, by their place in the folder.
        uint32_t start = exists > want - 1 ? exists - (want - 1) : 1;
        s = tmail_imap_uids_at(im, start, exists, &uids, err);
    } else if (known.high < UINT32_MAX) {
        // Past the last UID there are none (high + 1 would wrap to 0, and 0:* is every message).
        struct buf criteria;
        buf_init(&criteria, alloc_heap());
        buf_format(&criteria, "UID %u:*", (unsigned)(known.high + 1));
        s = tmail_imap_search(im, buf_str(&criteria), &uids, err);
        buf_drop(&criteria);
        size_t kept = 0;
        for (size_t i = 0; s == status_ok && i < uids.len; i++) {
            if (uids.items[i] > known.high) {
                uids.items[kept++] = uids.items[i];
            }
        }
        uids.len = s == status_ok ? kept : uids.len;
    }
    bool gap = uids.len > want;
    size_t skip = gap ? uids.len - want : 0;
    const uint32_t *fresh = uids.items == nullptr ? nullptr : &uids.items[skip];
    size_t n = uids.len - skip;
    s = s == status_ok ? tmail_imap_headers(im, fresh, n, &out->new_headers, err) : s;
    if (s == status_ok && known.high > 0 && !gap) {
        s = tmail_imap_flags(im, known.low, known.high, &out->flags, err);
        out->checked = s == status_ok;
        out->checked_low = known.low;
        out->checked_high = known.high;
    }
    if (s == status_ok) {
        uint32_t first = n > 0 && fresh != nullptr ? fresh[0] : 0;
        uint32_t last = n > 0 && fresh != nullptr ? fresh[n - 1] : 0;
        out->low = known.high == 0 || gap ? first : known.low;
        out->high = last > known.high ? last : known.high;
        struct tmail_u32s unseen = {0};
        struct tmail_err ignored;
        out->unread = tmail_imap_search(im, STR("UNSEEN"), &unseen, &ignored) == status_ok ? (uint32_t)unseen.len : 0;
        tmail_u32s_drop(&unseen);
        buf_put(&out->folder, folder);
        out->uidvalidity = uidvalidity;
        out->reset = reset || gap;
        out->total = exists;
    }
    tmail_u32s_drop(&uids);
    return s;
}

STATUS static enum status wk_handle_folders(struct tmail_worker *w, struct tmail_imap *im, struct tmail_err *err) {
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_folders, alloc_heap());
    if (tmail_imap_folders(im, tmail_credentials_account(w->creds), &e.folders, err) != status_ok) {
        tmail_event_drop(&e);
        return status_failed;
    }
    size_t asked = 0;
    for (size_t i = 0; i < e.folders.len && asked < MAX_STATUS; i++) {
        struct tmail_folder *f = &e.folders.items[i];
        if (!f->selectable) {
            continue;
        }
        asked++;
        uint32_t unread = 0;
        uint32_t total = 0;
        struct tmail_err ignored;
        if (tmail_imap_status(im, buf_str(&f->name), &unread, &total, &ignored) == status_ok) {
            f->unread = unread;
            f->total = total;
        }
    }
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_older(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                       struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (tmail_imap_select(im, buf_str(&r->folder), &selected, err) != status_ok) {
        return status_failed;
    }
    tmail_imap_selected_drop(&selected);
    struct tmail_u32s uids = {0};
    if (r->below > 1) {
        struct buf criteria;
        buf_init(&criteria, alloc_heap());
        buf_format(&criteria, "UID 1:%u", (unsigned)(r->below - 1));
        enum status s = tmail_imap_search(im, buf_str(&criteria), &uids, err);
        buf_drop(&criteria);
        if (s != status_ok) {
            return status_failed;
        }
    }
    size_t kept = 0;
    for (size_t i = 0; i < uids.len; i++) {
        if (uids.items[i] < r->below) {
            uids.items[kept++] = uids.items[i];
        }
    }
    uids.len = kept;
    size_t keep = uids.len > r->count ? uids.len - r->count : 0;
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_older, alloc_heap());
    const uint32_t *older = uids.items == nullptr ? nullptr : &uids.items[keep];
    if (tmail_imap_headers(im, older, uids.len - keep, &e.headers, err) != status_ok) {
        tmail_u32s_drop(&uids);
        tmail_event_drop(&e);
        return status_failed;
    }
    buf_put(&e.folder, buf_str(&r->folder));
    e.low = uids.len > keep ? older[0] : 1;
    tmail_u32s_drop(&uids);
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_body(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                      struct tmail_err *err) {
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_body, alloc_heap());
    buf_put(&e.folder, buf_str(&r->folder));
    e.uid = r->uid;
    bool found = false;
    enum status s = wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err);
    if (s == status_ok) {
        s = tmail_imap_body(im, r->uid, &e.bytes, &found, err);
    }
    if (s != status_ok && !tmail_imap_said(err)) {
        tmail_event_drop(&e);
        return status_failed;
    }
    if (s != status_ok) {
        tmail_log_failed(STR("downloading the message"), tmail_credentials_number(w->creds), err->class);
        e.answer = tmail_answer_failed;
        buf_clear(&e.bytes);
        wk_said(err, &e.bytes);
    } else {
        e.answer = found ? tmail_answer_found : tmail_answer_gone;
    }
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_tag(struct tmail_imap *im, const struct tmail_request *r, struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (wk_select_same(im, buf_str(&r->folder), r->uidvalidity, &selected, err) != status_ok) {
        return status_failed;
    }
    enum status s = status_ok;
    struct tmail_bufs keywords = {0};
    if (r->on) {
        struct buf keyword;
        buf_init(&keyword, alloc_heap());
        if (!tmail_tag_keyword(buf_str(&r->tag), &keyword)) {
            buf_clear(&keyword);
        }
        // A keyword the folder can't keep would be gone at the next connection, with no word said.
        if (!tmail_imap_selected_keeps(&selected, buf_str(&keyword))) {
            wk_refuse_about(err, buf_str(&r->folder), "%.*s doesn't keep tags on the server");
            s = status_failed;
        } else {
            tmail_bufs_push(&keywords, buf_str(&keyword), alloc_heap());
        }
        buf_drop(&keyword);
    } else {
        tmail_tag_keywords(buf_str(&r->tag), &keywords);
    }
    tmail_imap_selected_drop(&selected);
    if (s == status_ok) {
        s = tmail_imap_set_keywords(im, r->uids.items, r->uids.len, keywords.items, keywords.len, r->on, err);
    }
    tmail_bufs_drop(&keywords);
    return s;
}

STATUS static enum status wk_handle_move(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                      struct tmail_err *err) {
    if (wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
        return status_failed;
    }
    // Where they'll be, so the move can be undone: from to's UIDNEXT on. Not known if the server
    // doesn't say.
    uint32_t to_uidvalidity = 0;
    uint32_t floor = 0;
    if (tmail_imap_uid_next(im, buf_str(&r->to), &to_uidvalidity, &floor, err) != status_ok) {
        if (!tmail_imap_said(err)) {
            return status_failed;
        }
        to_uidvalidity = 0;
        floor = 0;
    }
    if (tmail_imap_move_to(im, r->uids.items, r->uids.len, buf_str(&r->to), err) != status_ok) {
        return status_failed;
    }
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_moved, alloc_heap());
    buf_put(&e.folder, buf_str(&r->folder));
    e.uidvalidity = r->uidvalidity;
    wk_u32s_copy(&e.uids, &r->uids, alloc_heap());
    buf_put(&e.to, buf_str(&r->to));
    e.to_uidvalidity = to_uidvalidity;
    e.floor = floor;
    wk_emit(w, &e);
    wk_emit_folder(w, tmail_event_done, buf_str(&r->to));
    return status_ok;
}

STATUS static enum status wk_handle_move_back(struct tmail_worker *w, struct tmail_imap *im,
                                           const struct tmail_request *r, struct tmail_err *err) {
    // The folder as it was when they were moved there.
    if (wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
        return status_failed;
    }
    struct tmail_imap_moved *moved = ALLOC_ZEROED(alloc_heap(), struct tmail_imap_moved, r->moved.len + 1);
    for (size_t i = 0; i < r->moved.len; i++) {
        moved[i] = (struct tmail_imap_moved){.id = buf_str(&r->moved.items[i].id), .size = r->moved.items[i].size};
    }
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_moved_back, alloc_heap());
    enum status s = tmail_imap_find_moved(im, moved, r->moved.len, r->floor, &e.uids, err);
    ALLOC_DROP(alloc_heap(), moved, r->moved.len + 1);
    if (s == status_ok && e.uids.len > 0) {
        s = tmail_imap_move_to(im, e.uids.items, e.uids.len, buf_str(&r->to), err);
    }
    if (s != status_ok) {
        tmail_event_drop(&e);
        return status_failed;
    }
    buf_put(&e.folder, buf_str(&r->folder));
    buf_put(&e.to, buf_str(&r->to));
    e.count = r->moved.len;
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_append(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                        struct tmail_err *err) {
    str folder = buf_str(&r->folder);
    if (tmail_imap_append(im, folder, buf_str(&r->raw), &r->flags, err) != status_ok) {
        // A folder that isn't there yet (Sent, Drafts) is made.
        if (!tmail_imap_said(err) || tmail_imap_create(im, folder, err) != status_ok ||
            tmail_imap_append(im, folder, buf_str(&r->raw), &r->flags, err) != status_ok) {
            return status_failed;
        }
    }
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_appended, alloc_heap());
    buf_put(&e.folder, folder);
    e.id = r->id;
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_search(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                        struct tmail_err *err) {
    struct buf criteria;
    buf_init(&criteria, alloc_heap());
    if (!tmail_imap_search_criteria(buf_str(&r->query), &criteria)) {
        buf_drop(&criteria);
        return status_ok;
    }
    struct tmail_imap_selected selected;
    struct tmail_u32s uids = {0};
    enum status s = tmail_imap_select(im, buf_str(&r->folder), &selected, err);
    if (s == status_ok) {
        tmail_imap_selected_drop(&selected);
        s = tmail_imap_search(im, buf_str(&criteria), &uids, err);
    }
    buf_drop(&criteria);
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_searched, alloc_heap());
    if (s == status_ok) {
        // The newest matches.
        size_t keep = uids.len > MAX_SEARCHED ? uids.len - MAX_SEARCHED : 0;
        s = tmail_imap_headers(im, uids.items == nullptr ? nullptr : &uids.items[keep], uids.len - keep, &e.headers,
                               err);
    }
    tmail_u32s_drop(&uids);
    if (s != status_ok) {
        tmail_event_drop(&e);
        return status_failed;
    }
    buf_put(&e.folder, buf_str(&r->folder));
    buf_put(&e.query, buf_str(&r->query));
    wk_emit(w, &e);
    return status_ok;
}

STATUS static enum status wk_handle_imap(struct tmail_worker *w, struct tmail_imap *im, const struct tmail_request *r,
                                      struct tmail_err *err) {
    switch (r->kind) {
    case tmail_request_folders:
        return wk_handle_folders(w, im, err);
    case tmail_request_sync: {
        struct tmail_event e;
        tmail_event_init(&e, tmail_event_synced, alloc_heap());
        if (wk_sync(im, buf_str(&r->folder), r->known, r->count, &e.synced, err) != status_ok) {
            tmail_event_drop(&e);
            return status_failed;
        }
        wk_emit(w, &e);
        return status_ok;
    }
    case tmail_request_older:
        return wk_handle_older(w, im, r, err);
    case tmail_request_body:
        return wk_handle_body(w, im, r, err);
    case tmail_request_flag:
        if (wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
            return status_failed;
        }
        return tmail_imap_set_flag(im, r->uids.items, r->uids.len, r->flag, r->on, err);
    case tmail_request_tag:
        return wk_handle_tag(im, r, err);
    case tmail_request_move:
        return wk_handle_move(w, im, r, err);
    case tmail_request_move_back:
        return wk_handle_move_back(w, im, r, err);
    case tmail_request_delete: {
        if (wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
            return status_failed;
        }
        bool all = false;
        if (tmail_imap_delete(im, r->uids.items, r->uids.len, &all, err) != status_ok) {
            return status_failed;
        }
        struct tmail_event e;
        tmail_event_init(&e, tmail_event_deleted, alloc_heap());
        buf_put(&e.folder, buf_str(&r->folder));
        wk_u32s_copy(&e.uids, &r->uids, alloc_heap());
        e.all = all;
        wk_emit(w, &e);
        return status_ok;
    }
    case tmail_request_append:
        return wk_handle_append(w, im, r, err);
    case tmail_request_headers: {
        if (wk_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
            return status_failed;
        }
        struct tmail_event e;
        tmail_event_init(&e, tmail_event_headers, alloc_heap());
        if (tmail_imap_headers(im, r->uids.items, r->uids.len, &e.headers, err) != status_ok) {
            tmail_event_drop(&e);
            return status_failed;
        }
        buf_put(&e.folder, buf_str(&r->folder));
        wk_emit(w, &e);
        return status_ok;
    }
    case tmail_request_search:
        return wk_handle_search(w, im, r, err);
    case tmail_request_pop:
        return status_ok;
    }
    return status_ok;
}

// Waits on the inbox with IDLE on a connection of its own, reporting each change; connects again
// after a failure, waiting longer each time.
static void wk_watch_inbox(void *arg) {
    struct tmail_worker *w = arg;
    uint64_t wait = 15'000;
    struct tmail_link link = tmail_link_new(tmail_credentials_number(w->creds));
    while (!wk_stopped(w)) {
        struct tmail_imap im;
        struct tmail_err err;
        enum status s = tmail_imap_login_with(w->creds, &w->incoming, &im, &err);
        if (s == status_ok) {
            wk_using_conn(w, 1, im.conn);
            struct tmail_imap_selected selected;
            s = tmail_imap_examine(&im, STR("INBOX"), &selected, &err);
            if (s == status_ok) {
                tmail_imap_selected_drop(&selected);
                wait = 15'000;
                tmail_link_back(&link);
            }
            while (s == status_ok) {
                bool changed = false;
                s = tmail_imap_idle(&im, IDLE_FOR_MS, &changed, &err);
                if (s == status_ok && changed) {
                    wk_emit_folder(w, tmail_event_changed, STR("INBOX"));
                    // Changes come in bursts (a message, then its flags).
                    if (!wk_pause_ms(w, 1000)) {
                        break;
                    }
                }
            }
            wk_using_conn(w, 1, nullptr);
            tmail_imap_drop(&im);
        }
        if (wk_stopped(w)) {
            break;
        }
        if (s != status_ok) {
            tmail_link_failed(&link, STR("watching the inbox"), err.class);
            if (tmail_needs_password(&err)) {
                // The worker asks for the password; this waits for it.
                wait = 60'000;
            }
        }
        if (!wk_pause_ms(w, wait)) {
            break;
        }
        wait = wait * 2 < 600'000 ? wait * 2 : 600'000;
    }
    wk_thread_end(w);
}

// A request held while the connection is down, and how many times it broke one that was up.
struct wk_held {
    struct tmail_request r;
    uint32_t tries;
};
struct wk_helds {
    struct allocator *a;
    struct wk_held *items;
    size_t len;
    size_t cap;
};

static void wk_helds_push_back(struct wk_helds *list, struct tmail_request *r, uint32_t tries) {
    *DECL_PUSH(*list, alloc_heap()) = (struct wk_held){.r = *r, .tries = tries};
}

static void wk_helds_push_front(struct wk_helds *list, struct wk_held h) {
    (void)DECL_PUSH(*list, alloc_heap());
    memmove(&list->items[1], &list->items[0], (list->len - 1) * sizeof list->items[0]);
    list->items[0] = h;
}

static struct wk_held wk_helds_pop_front(struct wk_helds *list) {
    struct wk_held h = list->items[0];
    memmove(&list->items[0], &list->items[1], (list->len - 1) * sizeof list->items[0]);
    list->len--;
    return h;
}

static void wk_helds_drop(struct wk_helds *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_request_drop(&list->items[i].r);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct wk_helds){0};
}

static size_t wk_changes_in(const struct wk_helds *list) {
    size_t n = 0;
    for (size_t i = 0; i < list->len; i++) {
        n += tmail_request_changes(&list->items[i].r) ? 1 : 0;
    }
    return n;
}

// The IMAP worker's state across its loop.
struct wk_imap_run {
    struct tmail_worker *w;
    struct tmail_imap im;
    bool connected;
    bool failed;         // a connection failed, at failed_at
    uint64_t failed_at;
    struct tmail_link link;
    struct wk_helds held;   // changes asked for while the connection was down, in order
    size_t waiting;      // how many the app was last told of
};

static void wk_report_waiting(struct wk_imap_run *run, size_t n) {
    if (n == run->waiting) {
        return;
    }
    run->waiting = n;
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_waiting, alloc_heap());
    e.count = n;
    wk_emit(run->w, &e);
}

// Holds a change, or fails anything else as offline.
static void wk_hold_or_fail(struct wk_imap_run *run, struct tmail_request *r, uint32_t tries) {
    if (tmail_request_changes(r)) {
        wk_helds_push_back(&run->held, r, tries);
        return;
    }
    tmail_report_failure(r, STR("offline"), run->w->gate);
    tmail_request_drop(r);
}

// Connects for request: false when it couldn't (request held or failed).
static bool wk_imap_connect(struct wk_imap_run *run, struct wk_helds *requests, struct tmail_request *r, uint32_t tries) {
    struct tmail_worker *w = run->w;
    bool recently = run->failed && platform_timer_ms() - run->failed_at < OFFLINE_FOR_MS;
    bool retrying = run->held.len > 0;
    if ((recently || retrying) && r->kind != tmail_request_folders) {
        wk_hold_or_fail(run, r, tries);
        return false;
    }
    wk_emit_state(w, tmail_state_connecting, false, STR(""));
    struct tmail_err err;
    if (tmail_imap_login_with(w->creds, &w->incoming, &run->im, &err) != status_ok) {
        run->failed = true;
        run->failed_at = platform_timer_ms();
        tmail_link_failed(&run->link, STR("logging in"), err.class);
        wk_login_failed(w, &err);
        wk_hold_or_fail(run, r, tries);
        return false;
    }
    run->connected = true;
    run->failed = false;
    wk_using_conn(w, 0, run->im.conn);
    tmail_link_back(&run->link);
    wk_emit_state(w, tmail_state_online, false, STR(""));
    // Back (for a check): what was held goes before anything newer, in order.
    while (run->held.len > 0) {
        wk_helds_push_front(requests, run->held.items[--run->held.len]);
    }
    platform_mutex_lock(&w->lock);
    bool watch = run->im.caps.idle && !w->watching && !w->stopped;
    w->watching = w->watching || watch;
    platform_mutex_unlock(&w->lock);
    if (watch) {
        struct error e;
        (void)wk_thread_start(wk_watch_inbox, worker_ref(w), "tuimail idle", &e);
    }
    return true;
}

// Runs one request on the connection, holding a change the connection broke under.
static void wk_imap_run_one(struct wk_imap_run *run, struct tmail_request *r, uint32_t tries) {
    struct tmail_worker *w = run->w;
    struct tmail_err err;
    if (wk_handle_imap(w, &run->im, r, &err) == status_ok) {
        tmail_request_drop(r);
        return;
    }
    bool lost = !tmail_imap_said(&err);
    str what = tmail_request_what(r);
    if (lost) {
        tmail_link_failed(&run->link, what, err.class);
    } else {
        tmail_log_failed(what, tmail_credentials_number(w->creds), err.class);
    }
    struct buf error;
    buf_init(&error, alloc_heap());
    wk_said(&err, &error);
    bool change = tmail_request_changes(r);
    if (lost && change && tries + 1 < MAX_TRIES) {
        // Made again once the connection is back.
        wk_helds_push_back(&run->held, r, tries + 1);
    } else {
        if (lost && change) {
            // It fails each time: given up, not left holding every later change up for good.
            buf_format(&error, " (each of %u tries: given up)", MAX_TRIES);
        }
        tmail_report_failure(r, buf_str(&error), w->gate);
        tmail_request_drop(r);
    }
    if (lost) {
        wk_using_conn(w, 0, nullptr);
        tmail_imap_drop(&run->im);
        run->connected = false;
        run->failed = true;
        run->failed_at = platform_timer_ms();
        buf_clear(&error);
        wk_said(&err, &error);
        wk_emit_state(w, tmail_state_offline, false, buf_str(&error));
    }
    buf_drop(&error);
}

static void wk_run_imap(void *arg) {
    struct wk_imap_run run = {.w = arg, .link = tmail_link_new(tmail_credentials_number(((struct tmail_worker *)arg)->creds))};
    struct tmail_worker *w = run.w;
    for (;;) {
        struct tmail_request first;
        bool got = false;
        if (run.held.len == 0) {
            got = platform_queue_recv(w->requests, &first);
            if (!got) {
                break;
            }
        } else {
            enum platform_recv r = platform_queue_recv_ms(w->requests, &first, RETRY_EVERY_MS);
            if (r == platform_recv_closed) {
                break;
            }
            got = r == platform_recv_got;
        }
        if (wk_stopped(w)) {
            if (got) {
                tmail_request_drop(&first);
            }
            break;
        }
        // What was held goes first, in the order it was asked for.
        struct wk_helds requests = run.held;
        run.held = (struct wk_helds){0};
        if (got) {
            struct tmail_requests fresh = {0};
            tmail_batch(&first, w->requests, &fresh);
            for (size_t i = 0; i < fresh.len; i++) {
                wk_helds_push_back(&requests, &fresh.items[i], 0);
            }
            if (fresh.a != nullptr) {
                ALLOC_DROP(fresh.a, fresh.items, fresh.cap);
            }
        }
        while (requests.len > 0 && !wk_stopped(w)) {
            struct wk_held h = wk_helds_pop_front(&requests);
            wk_report_waiting(&run, run.held.len + wk_changes_in(&requests) + (tmail_request_changes(&h.r) ? 1 : 0));
            if (!run.connected && !wk_imap_connect(&run, &requests, &h.r, h.tries)) {
                continue;
            }
            wk_imap_run_one(&run, &h.r, h.tries);
        }
        wk_helds_drop(&requests);
        wk_report_waiting(&run, run.held.len);
    }
    if (run.connected) {
        wk_using_conn(w, 0, nullptr);
        if (wk_stopped(w)) {
            tmail_imap_drop(&run.im);
        } else {
            tmail_imap_logout(&run.im);
        }
    }
    wk_helds_drop(&run.held);
    wk_thread_end(w);
}

// --- POP3 ------------------------------------------------------------------------------------------------

static int wk_compare_str(const void *x, const void *y) {
    const str *a = x;
    const str *b = y;
    size_t n = a->len < b->len ? a->len : b->len;
    int c = n == 0 ? 0 : memcmp(a->ptr, b->ptr, n);
    if (c != 0) {
        return c;
    }
    return a->len < b->len ? -1 : (a->len > b->len ? 1 : 0);
}

static int wk_newest_first(const void *x, const void *y) {
    const struct tmail_pop3_id *a = x;
    const struct tmail_pop3_id *b = y;
    return a->n > b->n ? -1 : (a->n < b->n ? 1 : 0);
}

static uint64_t wk_size_of(const struct tmail_pop3_sizes *sizes, uint32_t n) {
    for (size_t i = 0; i < sizes->len; i++) {
        if (sizes->items[i].n == n) {
            return sizes->items[i].size;
        }
    }
    return 0;
}

// What the POP3 check downloads: the server's ids not seen, newest first.
static void wk_pop_new(const struct tmail_pop3_ids *ids, const struct tmail_bufs *seen, struct tmail_pop3_ids *out) {
    size_t n = seen->len;
    str *sorted = ALLOC_ZEROED(alloc_heap(), str, n + 1);
    for (size_t i = 0; i < n; i++) {
        sorted[i] = buf_str(&seen->items[i]);
    }
    qsort(sorted, n, sizeof sorted[0], wk_compare_str);
    for (size_t i = 0; i < ids->len; i++) {
        str id = buf_str(&ids->items[i].id);
        if (n == 0 || bsearch(&id, sorted, n, sizeof sorted[0], wk_compare_str) == nullptr) {
            struct tmail_pop3_id *copy = DECL_PUSH(*out, alloc_heap());
            copy->n = ids->items[i].n;
            buf_init(&copy->id, alloc_heap());
            buf_put(&copy->id, id);
        }
    }
    ALLOC_DROP(alloc_heap(), sorted, n + 1);
    if (out->len > 0) {
        qsort(out->items, out->len, sizeof out->items[0], wk_newest_first);
    }
}

// Downloads what pop_new found, as far as the batch and the bytes go.
STATUS static enum status wk_pop_download(struct tmail_pop3 *pop, struct tmail_pop3_ids *fresh,
                                       const struct tmail_pop3_sizes *sizes, struct tmail_popped *popped,
                                       bool *quit, struct tmail_err *err) {
    size_t bytes = 0;
    for (size_t i = 0; i < fresh->len; i++) {
        str id = buf_str(&fresh->items[i].id);
        uint32_t n = fresh->items[i].n;
        if (wk_size_of(sizes, n) > POP_MAX) {
            tmail_bufs_push(&popped->skipped, id, alloc_heap());
            continue;
        }
        if (bytes > POP_BYTES) {
            // The rest at the next check, so memory stays bounded.
            popped->more = true;
            break;
        }
        struct buf raw;
        buf_init(&raw, alloc_heap());
        if (tmail_pop3_retr(pop, n, POP_MAX, &raw, err) == status_ok) {
            bytes = tmail_size_add(bytes, raw.len);
            tmail_bufs_push(&popped->new_ids, id, alloc_heap());
            struct buf *kept = DECL_PUSH(popped->new_raws, alloc_heap());
            *kept = raw;
            continue;
        }
        buf_drop(&raw);
        if (pop->failure == tmail_pop3_too_big) {
            tmail_bufs_push(&popped->skipped, id, alloc_heap());
            continue;
        }
        if (pop->failure == tmail_pop3_bad_message) {
            // The session is out of step: what came so far is kept, this message skipped for good,
            // the rest next time. No QUIT, so nothing is deleted.
            tmail_bufs_push(&popped->skipped, id, alloc_heap());
            popped->more = true;
            *quit = false;
            return status_ok;
        }
        return status_failed;
    }
    return status_ok;
}

// One POP3 session: new mail downloaded (newest first, at most POP_BATCH), remove deleted.
STATUS static enum status wk_pop_check(struct tmail_worker *w, const struct tmail_request *r, struct tmail_popped *popped,
                                    struct tmail_err *err) {
    struct buf secret;
    buf_init(&secret, alloc_heap());
    if (tmail_credentials_get(w->creds, &secret, err) != status_ok) {
        tmail_secret_drop(&secret);
        return status_failed;
    }
    const struct tmail_account *a = tmail_credentials_account(w->creds);
    struct tmail_pop3 pop;
    if (tmail_pop3_connect(&w->incoming, tmail_account_username(a), buf_str(&secret), a->auth, &pop, err) != status_ok) {
        if (err->class.kind == tmail_class_login_refused) {
            tmail_credentials_refused(w->creds, buf_str(&secret));
        }
        tmail_secret_drop(&secret);
        return status_failed;
    }
    wk_using_conn(w, 0, pop.conn);
    struct tmail_err ignored;
    (void)tmail_credentials_remember(w->creds, buf_str(&secret), &ignored);
    tmail_secret_drop(&secret);
    struct tmail_pop3_ids ids = {0};
    struct tmail_pop3_sizes sizes = {0};
    struct tmail_pop3_ids fresh = {0};
    struct tmail_bufs deleting = {0};
    bool quit = true;
    enum status s = tmail_pop3_uidl(&pop, &ids, err);
    s = s == status_ok ? tmail_pop3_list(&pop, &sizes, err) : s;
    if (s == status_ok) {
        for (size_t i = 0; i < ids.len; i++) {
            tmail_bufs_push(&popped->on_server, buf_str(&ids.items[i].id), alloc_heap());
        }
        wk_pop_new(&ids, &r->seen, &fresh);
        if (r->first_check && fresh.len > r->count) {
            // A first check takes the newest share; the rest stay on the server.
            for (size_t i = r->count; i < fresh.len; i++) {
                tmail_bufs_push(&popped->skipped, buf_str(&fresh.items[i].id), alloc_heap());
                buf_drop(&fresh.items[i].id);
            }
            fresh.len = r->count;
        }
        if (fresh.len > POP_BATCH) {
            for (size_t i = POP_BATCH; i < fresh.len; i++) {
                buf_drop(&fresh.items[i].id);
            }
            fresh.len = POP_BATCH;
            popped->more = true;
        }
        s = wk_pop_download(&pop, &fresh, &sizes, popped, &quit, err);
    }
    for (size_t i = 0; s == status_ok && quit && i < r->remove.len; i++) {
        str id = buf_str(&r->remove.items[i]);
        bool there = false;
        for (size_t k = 0; !there && k < ids.len; k++) {
            if (str_eq(buf_str(&ids.items[k].id), id)) {
                there = true;
                s = tmail_pop3_dele(&pop, ids.items[k].n, err);
                tmail_bufs_push(&deleting, id, alloc_heap());
            }
        }
        if (!there) {
            // Already gone from the server.
            tmail_bufs_push(&popped->deleted, id, alloc_heap());
        }
    }
    // Deletions happen only once QUIT is answered.
    if (s == status_ok && quit && tmail_pop3_quit(&pop, err) == status_ok) {
        wk_bufs_copy(&popped->deleted, &deleting, alloc_heap());
    } else if (quit) {
        s = status_failed;
    }
    wk_using_conn(w, 0, nullptr);
    tmail_pop3_drop(&pop);
    tmail_pop3_ids_drop(&ids);
    tmail_pop3_ids_drop(&fresh);
    if (sizes.a != nullptr) {
        ALLOC_DROP(sizes.a, sizes.items, sizes.cap);
    }
    tmail_bufs_drop(&deleting);
    return s;
}

static void wk_run_pop(void *arg) {
    struct tmail_worker *w = arg;
    struct tmail_link link = tmail_link_new(tmail_credentials_number(w->creds));
    struct tmail_request first;
    while (platform_queue_recv(w->requests, &first)) {
        struct tmail_requests batch = {0};
        tmail_batch(&first, w->requests, &batch);
        for (size_t i = 0; i < batch.len && !wk_stopped(w); i++) {
            const struct tmail_request *r = &batch.items[i];
            if (r->kind != tmail_request_pop) {
                continue;
            }
            wk_emit_state(w, tmail_state_connecting, false, STR(""));
            struct tmail_event e;
            tmail_event_init(&e, tmail_event_popped, alloc_heap());
            struct tmail_err err;
            if (wk_pop_check(w, r, &e.popped, &err) == status_ok) {
                tmail_link_back(&link);
                wk_emit_state(w, tmail_state_online, false, STR(""));
                wk_emit(w, &e);
                continue;
            }
            tmail_event_drop(&e);
            tmail_link_failed(&link, STR("checking for mail"), err.class);
            wk_login_failed(w, &err);
            // The state says it all when the password is wanted.
            if (!tmail_needs_password(&err)) {
                struct tmail_event failed;
                tmail_event_init(&failed, tmail_event_failed, alloc_heap());
                buf_put(&failed.what, STR("checking for mail"));
                wk_said(&err, &failed.error);
                wk_emit(w, &failed);
            }
        }
        tmail_requests_drop(&batch);
        if (wk_stopped(w)) {
            break;
        }
    }
    wk_thread_end(w);
}

// --- Starting, asking and stopping -------------------------------------------------------------------------

STATUS enum status tmail_worker_spawn(struct tmail_credentials *creds, struct netclient_tls_trust *trust,
                                      struct tmail_sink sink, struct tmail_worker **out, struct tmail_err *err) {
    struct tmail_worker *w = wk_worker_new(creds, trust, tmail_gate_new(sink));
    w->requests = platform_queue_new(alloc_heap(), sizeof(struct tmail_request));
    bool pop = tmail_credentials_account(creds)->protocol == tmail_protocol_pop3;
    struct error e;
    if (!wk_thread_start(pop ? wk_run_pop : wk_run_imap, worker_ref(w), "tuimail worker", &e)) {
        worker_unref(w);
        tmail_fail_from(err, TMAIL_CLASS(other), &e);
        return status_failed;
    }
    *out = w;
    return status_ok;
}

struct tmail_worker *tmail_worker_remote(struct tmail_credentials *creds, struct netclient_tls_trust *trust,
                                         struct tmail_gate *gate, struct tmail_session_link *link, str account) {
    struct tmail_worker *w = wk_worker_new(creds, trust, gate);
    w->link = link;
    buf_put(&w->account, account);
    return w;
}

bool tmail_worker_is_remote(const struct tmail_worker *w) {
    return w->link != nullptr;
}

struct tmail_credentials *tmail_worker_credentials(struct tmail_worker *w) {
    return w->creds;
}

const struct tmail_endpoint *tmail_worker_incoming(const struct tmail_worker *w) {
    return &w->incoming;
}

const struct tmail_endpoint *tmail_worker_smtp(const struct tmail_worker *w) {
    return &w->smtp;
}

void tmail_worker_ask(struct tmail_worker *w, struct tmail_request *r) {
    if (w->link != nullptr) {
        tmail_session_link_request(w->link, buf_str(&w->account), r);
        return;
    }
    if (!platform_queue_send(w->requests, r)) {
        tmail_request_drop(r);
    }
}

void tmail_worker_stop(struct tmail_worker *w) {
    if (w == nullptr) {
        return;
    }
    tmail_gate_close(w->gate);
    platform_mutex_lock(&w->lock);
    w->stopped = true;
    for (size_t i = 0; i < 2; i++) {
        if (w->conns[i] != nullptr) {
            tmail_conn_shutdown(w->conns[i]);
        }
    }
    platform_cond_broadcast(&w->cond);
    platform_mutex_unlock(&w->lock);
    if (w->requests != nullptr) {
        platform_queue_close(w->requests);
    }
    if (w->link != nullptr) {
        tmail_session_link_close(w->link, buf_str(&w->account));
    }
    worker_unref(w);
}

enum status tmail_send(struct tmail_credentials *creds, const struct tmail_endpoint *smtp, str from, const str *to,
                       size_t n, str raw, struct tmail_err *err) {
    struct buf secret;
    buf_init(&secret, alloc_heap());
    enum status s = tmail_credentials_get(creds, &secret, err);
    const struct tmail_account *a = tmail_credentials_account(creds);
    if (s == status_ok) {
        s = tmail_smtp_send(smtp, tmail_account_smtp_username(a), buf_str(&secret), a->auth, from, to, n, raw, err);
        if (s != status_ok && err->class.kind == tmail_class_login_refused &&
            str_eq(tmail_account_smtp_username(a), tmail_account_username(a))) {
            tmail_credentials_refused(creds, buf_str(&secret));
        }
    }
    tmail_secret_drop(&secret);
    if (s != status_ok) {
        tmail_log_failed(STR("sending"), tmail_credentials_number(creds), err->class);
    }
    return s;
}

enum status tmail_worker_send(struct tmail_worker *w, str from, const str *to, size_t n, str raw,
                              struct tmail_err *err) {
    if (w->link != nullptr) {
        return tmail_session_link_send(w->link, buf_str(&w->account), from, to, n, raw, err);
    }
    return tmail_send(w->creds, &w->smtp, from, to, n, raw, err);
}

void tmail_worker_use_password(struct tmail_worker *w, str secret) {
    if (w->link != nullptr) {
        tmail_session_link_credential(w->link, buf_str(&w->account), secret);
    }
    tmail_credentials_set(w->creds, secret);
}

void tmail_worker_use_tokens(struct tmail_worker *w, struct tmail_tokens *tokens) {
    if (w->link == nullptr) {
        tmail_credentials_set_tokens(w->creds, tokens);
        return;
    }
    // Through the session, only the refresh token goes, which the session keeps.
    if (tokens->refresh.len > 0) {
        tmail_session_link_credential(w->link, buf_str(&w->account), buf_str(&tokens->refresh));
    }
    tmail_tokens_drop(tokens);
    tmail_tokens_init(tokens);
}

void tmail_worker_give_sign_in(struct tmail_worker *w, str refresh) {
    if (w->link != nullptr) {
        tmail_session_link_credential(w->link, buf_str(&w->account), refresh);
    }
}

void tmail_worker_retry(struct tmail_worker *w) {
    tmail_credentials_retry(w->creds);
    if (w->link != nullptr) {
        tmail_session_link_retry(w->link, buf_str(&w->account));
    }
}
