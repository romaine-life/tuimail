// A PC's tuimail going through the session (relay/pc.rs, the `session` setting): one connection,
// the link, carries every account's requests and events, so each account's worker here is a
// forwarder and the session's worker does the work with the house's one sign-in.
//
// The link connects, and connects again after it's lost (backing off from one second to a minute),
// opening every account again each time. While it's down, reads fail at once, as a worker's do
// offline, and changes (tmail_request_changes) are held, in order, and sent once it's back. A
// sign-in or password given meanwhile goes once it's back too. A send can't wait: it fails at
// once, and one under way when the link breaks is said to be unknown.
//
// One thread runs it, reading one queue: what the app's side asks, and what the connection hears
// (tagged with the connection's number, so what a connection already given up says is passed
// over). Sends and the archive's answers are waited for on a slot the link answers, always: when
// the session does, when the connection breaks, or when the link stops.
#include "tmail.h"

#include <stdatomic.h>
#include <string.h>

#include "platform/core.h"
#include "retry.h"

// The first wait before connecting again, doubled each failure up to RETRY_MOST_MS (ix/retry's pace).
#define RETRY_FIRST_MS 1'000u
#define RETRY_MOST_MS 60'000u

// Where a send's or the archive's answer goes, on the waiting caller's stack.
struct link_slot {
    struct platform_mutex lock;
    struct platform_cond cond;
    bool done;
    bool failed;
    struct buf error;           // failed: why
    enum tmail_answer answer;   // read_archived
    struct buf *bytes;          // read_archived
    struct tmail_founds *found; // search_archive
};

enum link_kind : uint8_t {
    link_register,   // account, gate
    link_unregister, // account
    link_request,    // account, request
    link_send,       // out (account, from, to, raw), slot
    link_credential, // out (account, text)
    link_retry,      // out (account)
    link_search,     // out (text: the query), slot
    link_read,       // out (message), slot
    link_message,    // generation, message: the connection heard it
    link_ended,      // generation: the connection ended
};

struct link_item {
    enum link_kind kind;
    uint64_t generation;
    struct buf account;
    struct tmail_gate *gate;
    struct tmail_request *request;
    struct tmail_to_session *out;
    struct tmail_from_session *message;
    struct link_slot *slot;
};

struct link_account {
    struct buf id;
    struct tmail_gate *gate;
};
struct link_held {
    struct buf account;
    struct tmail_request *request;
};
struct link_secret {
    struct buf account;
    struct buf secret;
};
struct link_waiting {
    uint64_t id;
    enum link_kind kind;
    struct link_slot *slot;
};

struct link_accounts {
    struct allocator *a;
    struct link_account *items;
    size_t len;
    size_t cap;
};
struct link_helds {
    struct allocator *a;
    struct link_held *items;
    size_t len;
    size_t cap;
};
struct link_secrets {
    struct allocator *a;
    struct link_secret *items;
    size_t len;
    size_t cap;
};
struct link_waitings {
    struct allocator *a;
    struct link_waiting *items;
    size_t len;
    size_t cap;
};

struct tmail_session_link {
    _Atomic size_t refs;
    atomic_bool stopped;
    struct platform_queue *items; // struct link_item
    struct netclient_cancel *cancel; // stopping ends a connecting or a connection at once
    struct platform_thread *thread;
    struct tmail_relay_address address;
    struct tmail_token_source tokens;
    // The link's thread's alone:
    struct link_accounts accounts;
    struct tmail_relay *conn; // when up
    uint64_t generation;      // the connection's number
    struct link_helds held;
    struct link_secrets credentials;
    struct link_waitings waiting;
    uint64_t next_id;
    // A connection has been tried: until then (the app's first checks, made as it starts) reads
    // wait for it with the changes, rather than failing before it's known.
    bool tried;
};

// What a connection's sink is: the link, and which connection.
struct link_hearing {
    struct tmail_session_link *link;
    uint64_t generation;
};

// --- Items and slots -----------------------------------------------------------------------------------

static void link_item_drop(struct link_item *item) {
    buf_drop(&item->account);
    tmail_gate_unref(item->gate);
    if (item->request != nullptr) {
        tmail_request_drop(item->request);
        ALLOC_DROP(alloc_heap(), item->request, 1);
    }
    if (item->out != nullptr) {
        tmail_to_session_drop(item->out);
        ALLOC_DROP(alloc_heap(), item->out, 1);
    }
    if (item->message != nullptr) {
        tmail_from_session_drop(item->message);
        ALLOC_DROP(alloc_heap(), item->message, 1);
    }
}

static struct link_item link_item_new(enum link_kind kind, str account) {
    struct link_item item = {.kind = kind};
    buf_init(&item.account, alloc_heap());
    buf_put(&item.account, account);
    return item;
}

static struct tmail_to_session *link_out(enum tmail_to_session_kind kind, str account) {
    struct tmail_to_session *m = ALLOC_ZEROED(alloc_heap(), struct tmail_to_session, 1);
    tmail_to_session_init(m, kind, alloc_heap());
    buf_put(&m->account, account);
    return m;
}

static void link_slot_init(struct link_slot *slot) {
    *slot = (struct link_slot){0};
    platform_mutex_init(&slot->lock);
    platform_cond_init(&slot->cond);
    buf_init(&slot->error, alloc_heap());
}

static void link_slot_finish(struct link_slot *slot) {
    buf_drop(&slot->error);
    platform_cond_finish(&slot->cond);
    platform_mutex_finish(&slot->lock);
}

static void link_slot_wait(struct link_slot *slot) {
    platform_mutex_lock(&slot->lock);
    while (!slot->done) {
        platform_cond_wait(&slot->cond, &slot->lock);
    }
    platform_mutex_unlock(&slot->lock);
}

// Answers slot: failed with error, or as filled in already.
static void link_slot_answer(struct link_slot *slot, bool failed, str error) {
    platform_mutex_lock(&slot->lock);
    slot->failed = failed;
    if (failed) {
        buf_put(&slot->error, error);
        if (slot->bytes != nullptr) {
            slot->answer = tmail_answer_failed;
            buf_clear(slot->bytes);
            buf_put(slot->bytes, error);
        }
    }
    slot->done = true;
    platform_cond_broadcast(&slot->cond);
    platform_mutex_unlock(&slot->lock);
}

// An item that won't be handled: its waiter answered, its parts dropped.
static void link_item_refused(struct link_item *item, str why) {
    if (item->slot != nullptr) {
        link_slot_answer(item->slot, true, why);
    }
    link_item_drop(item);
}

// --- The link's state ----------------------------------------------------------------------------------

static struct tmail_gate *link_gate(struct tmail_session_link *l, str account) {
    for (size_t i = 0; i < l->accounts.len; i++) {
        if (str_eq(buf_str(&l->accounts.items[i].id), account)) {
            return l->accounts.items[i].gate;
        }
    }
    return nullptr;
}

// Sends m (taken) when the connection is up: false when it isn't.
static bool link_to_session(struct tmail_session_link *l, struct tmail_to_session *m) {
    bool sent = l->conn != nullptr && tmail_relay_send(l->conn, m);
    if (l->conn == nullptr) {
        tmail_to_session_drop(m);
    }
    return sent;
}

static void link_to_session_heap(struct tmail_session_link *l, struct tmail_to_session **m) {
    (void)link_to_session(l, *m);
    ALLOC_DROP(alloc_heap(), *m, 1);
    *m = nullptr;
}

static void link_tell(struct tmail_gate *gate, enum tmail_state_kind kind, str why) {
    struct tmail_event e;
    tmail_event_init(&e, tmail_event_state, alloc_heap());
    e.state.kind = kind;
    buf_put(&e.state.why, why);
    tmail_gate_emit(gate, &e);
}

static void link_tell_all(struct tmail_session_link *l, enum tmail_state_kind kind, str why) {
    for (size_t i = 0; i < l->accounts.len; i++) {
        link_tell(l->accounts.items[i].gate, kind, why);
    }
}

static void link_open(struct tmail_session_link *l, str account) {
    struct tmail_to_session m;
    tmail_to_session_init(&m, tmail_to_session_open, alloc_heap());
    buf_put(&m.account, account);
    (void)link_to_session(l, &m);
}

static void link_send_request(struct tmail_session_link *l, struct link_held *h) {
    struct tmail_to_session m;
    tmail_to_session_init(&m, tmail_to_session_request, alloc_heap());
    buf_put(&m.account, buf_str(&h->account));
    tmail_request_drop(&m.request);
    m.request = *h->request;
    ALLOC_DROP(alloc_heap(), h->request, 1);
    buf_drop(&h->account);
    (void)link_to_session(l, &m);
}

static void link_held_drop(struct link_held *h) {
    buf_drop(&h->account);
    tmail_request_drop(h->request);
    ALLOC_DROP(alloc_heap(), h->request, 1);
}

// The connection is up: every account opened and said to be connecting (the app checks it,
// catching up on what it missed), then what was held, in order.
static void link_up(struct tmail_session_link *l) {
    l->tried = true;
    link_tell_all(l, tmail_state_connecting, STR(""));
    for (size_t i = 0; i < l->accounts.len; i++) {
        link_open(l, buf_str(&l->accounts.items[i].id));
    }
    for (size_t i = 0; i < l->credentials.len; i++) {
        struct link_secret *c = &l->credentials.items[i];
        struct tmail_to_session m;
        tmail_to_session_init(&m, tmail_to_session_credential, alloc_heap());
        buf_put(&m.account, buf_str(&c->account));
        buf_put(&m.text, buf_str(&c->secret));
        (void)link_to_session(l, &m);
        buf_drop(&c->account);
        tmail_secret_drop(&c->secret);
    }
    l->credentials.len = 0;
    for (size_t i = 0; i < l->held.len; i++) {
        link_send_request(l, &l->held.items[i]);
    }
    l->held.len = 0;
}

// Answers everything waiting on the session.
static void link_answer_waiting(struct tmail_session_link *l, str send_why, str why) {
    for (size_t i = 0; i < l->waiting.len; i++) {
        struct link_waiting *w = &l->waiting.items[i];
        link_slot_answer(w->slot, true, w->kind == link_send ? send_why : why);
    }
    l->waiting.len = 0;
}

// The connection is gone: sends under way can't be known.
static void link_down(struct tmail_session_link *l, str why) {
    // The first try failed: the reads that waited for it fail now; changes still wait.
    if (!l->tried) {
        l->tried = true;
        size_t kept = 0;
        for (size_t i = 0; i < l->held.len; i++) {
            struct link_held h = l->held.items[i];
            if (tmail_request_changes(h.request)) {
                l->held.items[kept++] = h;
                continue;
            }
            struct tmail_gate *gate = link_gate(l, buf_str(&h.account));
            if (gate != nullptr) {
                tmail_report_failure(h.request, STR("offline"), gate);
            }
            link_held_drop(&h);
        }
        l->held.len = kept;
    }
    link_answer_waiting(
        l, STR("The link to tuimail's session broke while sending: look in Sent before sending again"),
        STR("lost tuimail's session"));
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_one_line(why, 300, &shown);
    link_tell_all(l, tmail_state_offline, buf_str(&shown));
    buf_drop(&shown);
}

static void link_remove_account(struct tmail_session_link *l, str account) {
    size_t kept = 0;
    for (size_t i = 0; i < l->accounts.len; i++) {
        struct link_account a = l->accounts.items[i];
        if (str_eq(buf_str(&a.id), account)) {
            buf_drop(&a.id);
            tmail_gate_unref(a.gate);
        } else {
            l->accounts.items[kept++] = a;
        }
    }
    l->accounts.len = kept;
}

static void link_wait_for(struct tmail_session_link *l, struct link_item *item, enum tmail_to_session_kind kind) {
    l->next_id++;
    item->out->id = l->next_id;
    struct tmail_to_session *out = item->out;
    item->out = nullptr;
    if (l->conn != nullptr && tmail_relay_send(l->conn, out)) {
        *DECL_PUSH(l->waiting, alloc_heap()) =
            (struct link_waiting){.id = l->next_id, .kind = item->kind, .slot = item->slot};
        item->slot = nullptr;
    } else {
        if (l->conn == nullptr) {
            tmail_to_session_drop(out);
        }
        link_slot_answer(item->slot,
                         true, kind == tmail_to_session_send ? STR("Not sent: can't reach tuimail's session")
                                                             : STR("can't reach tuimail's session"));
        item->slot = nullptr;
    }
    ALLOC_DROP(alloc_heap(), out, 1);
}

static void link_handle(struct tmail_session_link *l, struct link_item *item) {
    str account = buf_str(&item->account);
    switch (item->kind) {
    case link_register:
        link_remove_account(l, account);
        *DECL_PUSH(l->accounts, alloc_heap()) = (struct link_account){.id = item->account, .gate = item->gate};
        buf_init(&item->account, alloc_heap());
        item->gate = nullptr;
        link_open(l, buf_str(&l->accounts.items[l->accounts.len - 1].id));
        break;
    case link_unregister: {
        link_remove_account(l, account);
        size_t kept = 0;
        for (size_t i = 0; i < l->held.len; i++) {
            if (str_eq(buf_str(&l->held.items[i].account), account)) {
                link_held_drop(&l->held.items[i]);
            } else {
                l->held.items[kept++] = l->held.items[i];
            }
        }
        l->held.len = kept;
        struct tmail_to_session m;
        tmail_to_session_init(&m, tmail_to_session_close, alloc_heap());
        buf_put(&m.account, account);
        (void)link_to_session(l, &m);
        break;
    }
    case link_request: {
        struct link_held h = {.account = item->account, .request = item->request};
        buf_init(&item->account, alloc_heap());
        item->request = nullptr;
        struct tmail_gate *gate = link_gate(l, buf_str(&h.account));
        if (l->conn != nullptr) {
            link_send_request(l, &h);
        } else if (!l->tried || tmail_request_changes(h.request)) {
            *DECL_PUSH(l->held, alloc_heap()) = h;
            if (l->tried && gate != nullptr) {
                size_t waiting = 0;
                for (size_t i = 0; i < l->held.len; i++) {
                    waiting += str_eq(buf_str(&l->held.items[i].account), buf_str(&h.account)) ? 1 : 0;
                }
                struct tmail_event e;
                tmail_event_init(&e, tmail_event_waiting, alloc_heap());
                e.count = waiting;
                tmail_gate_emit(gate, &e);
            }
        } else {
            if (gate != nullptr) {
                tmail_report_failure(h.request, STR("offline"), gate);
            }
            link_held_drop(&h);
        }
        break;
    }
    case link_send:
        link_wait_for(l, item, tmail_to_session_send);
        break;
    case link_credential:
        if (l->conn == nullptr) {
            struct link_secret *kept = nullptr;
            for (size_t i = 0; i < l->credentials.len && kept == nullptr; i++) {
                if (str_eq(buf_str(&l->credentials.items[i].account), buf_str(&item->out->account))) {
                    kept = &l->credentials.items[i];
                    buf_clear(&kept->secret);
                }
            }
            if (kept == nullptr) {
                kept = DECL_PUSH(l->credentials, alloc_heap());
                buf_init(&kept->account, alloc_heap());
                buf_put(&kept->account, buf_str(&item->out->account));
                buf_init(&kept->secret, alloc_heap());
            }
            buf_put(&kept->secret, buf_str(&item->out->text));
        } else {
            link_to_session_heap(l, &item->out);
        }
        break;
    case link_retry:
        link_to_session_heap(l, &item->out);
        break;
    case link_search:
        link_wait_for(l, item, tmail_to_session_search_archive);
        break;
    case link_read:
        link_wait_for(l, item, tmail_to_session_read_archived);
        break;
    case link_message:
    case link_ended:
        break;
    }
    link_item_drop(item);
}

static struct link_slot *link_waiter(struct tmail_session_link *l, uint64_t id, enum link_kind kind) {
    for (size_t i = 0; i < l->waiting.len; i++) {
        if (l->waiting.items[i].id == id && l->waiting.items[i].kind == kind) {
            struct link_slot *slot = l->waiting.items[i].slot;
            l->waiting.items[i] = l->waiting.items[--l->waiting.len];
            return slot;
        }
    }
    return nullptr;
}

static void link_received(struct tmail_session_link *l, struct tmail_from_session *m) {
    switch (m->kind) {
    case tmail_from_session_accounts:
        for (size_t i = 0; i < l->accounts.len; i++) {
            bool served = false;
            for (size_t k = 0; k < m->accounts.len && !served; k++) {
                served = str_eq(buf_str(&m->accounts.items[k]), buf_str(&l->accounts.items[i].id));
            }
            if (!served) {
                link_tell(l->accounts.items[i].gate, tmail_state_offline,
                          STR("tuimail's session doesn't have this account"));
            }
        }
        break;
    case tmail_from_session_event: {
        struct tmail_gate *gate = link_gate(l, buf_str(&m->account));
        if (gate != nullptr) {
            tmail_gate_emit(gate, &m->event);
            tmail_event_init(&m->event, tmail_event_state, alloc_heap());
        }
        break;
    }
    case tmail_from_session_sent: {
        struct link_slot *slot = link_waiter(l, m->id, link_send);
        if (slot != nullptr) {
            link_slot_answer(slot, m->failed, buf_str(&m->error));
        }
        break;
    }
    case tmail_from_session_found: {
        struct link_slot *slot = link_waiter(l, m->id, link_search);
        if (slot != nullptr) {
            if (!m->failed) {
                struct tmail_founds found = *slot->found;
                *slot->found = m->found;
                m->found = found;
            }
            link_slot_answer(slot, m->failed, buf_str(&m->error));
        }
        break;
    }
    case tmail_from_session_archived: {
        struct link_slot *slot = link_waiter(l, m->id, link_read);
        if (slot != nullptr) {
            slot->answer = m->answer;
            if (m->answer == tmail_answer_found) {
                buf_clear(slot->bytes);
                buf_put(slot->bytes, buf_str(&m->bytes));
            }
            link_slot_answer(slot, m->answer == tmail_answer_failed, buf_str(&m->bytes));
        }
        break;
    }
    }
}

// --- The connection's sink --------------------------------------------------------------------------------

static void link_heard(void *self, struct tmail_from_session *m) {
    struct link_hearing *h = self;
    struct link_item item = {.kind = link_message, .generation = h->generation};
    buf_init(&item.account, alloc_heap());
    item.message = ALLOC_ZEROED(alloc_heap(), struct tmail_from_session, 1);
    *item.message = *m;
    if (!platform_queue_send(h->link->items, &item)) {
        link_item_drop(&item);
    }
}

static void link_conn_ended(void *self) {
    struct link_hearing *h = self;
    struct link_item item = {.kind = link_ended, .generation = h->generation};
    buf_init(&item.account, alloc_heap());
    if (!platform_queue_send(h->link->items, &item)) {
        link_item_drop(&item);
    }
}

// --- The thread -----------------------------------------------------------------------------------------

static void link_free(struct tmail_session_link *l) {
    struct link_item item;
    while (platform_queue_try_recv(l->items, &item)) {
        link_item_refused(&item, STR("tuimail's session link has stopped"));
    }
    platform_queue_unref(l->items);
    netclient_cancel_unref(l->cancel);
    tmail_relay_address_drop(&l->address);
    for (size_t i = 0; i < l->accounts.len; i++) {
        buf_drop(&l->accounts.items[i].id);
        tmail_gate_unref(l->accounts.items[i].gate);
    }
    for (size_t i = 0; i < l->held.len; i++) {
        link_held_drop(&l->held.items[i]);
    }
    for (size_t i = 0; i < l->credentials.len; i++) {
        buf_drop(&l->credentials.items[i].account);
        tmail_secret_drop(&l->credentials.items[i].secret);
    }
    if (l->accounts.a != nullptr) {
        ALLOC_DROP(l->accounts.a, l->accounts.items, l->accounts.cap);
    }
    if (l->held.a != nullptr) {
        ALLOC_DROP(l->held.a, l->held.items, l->held.cap);
    }
    if (l->credentials.a != nullptr) {
        ALLOC_DROP(l->credentials.a, l->credentials.items, l->credentials.cap);
    }
    if (l->waiting.a != nullptr) {
        ALLOC_DROP(l->waiting.a, l->waiting.items, l->waiting.cap);
    }
    ALLOC_DROP(alloc_heap(), l, 1);
}

static void link_end_conn(struct tmail_session_link *l, struct link_hearing **hearing) {
    tmail_relay_close(l->conn);
    l->conn = nullptr;
    if (*hearing != nullptr) {
        ALLOC_DROP(alloc_heap(), *hearing, 1);
        *hearing = nullptr;
    }
}

static void link_run(void *arg) {
    struct tmail_session_link *l = arg;
    struct link_hearing *hearing = nullptr;
    // When it may connect again, asked each turn while the loop waits on its items: due at once.
    struct retry_pace pace = {.first_ms = RETRY_FIRST_MS, .max_ms = RETRY_MOST_MS};
    struct tmail_link log = tmail_link_new(TMAIL_NO_ACCOUNT);
    struct link_item item;
    while (!atomic_load(&l->stopped)) {
        if (l->conn == nullptr && retry_pace_due(&pace)) {
            // What was asked meanwhile is handled first, so registrations made at start are opened
            // by link_up.
            while (platform_queue_try_recv(l->items, &item)) {
                link_handle(l, &item);
            }
            l->generation++;
            hearing = ALLOC_ZEROED(alloc_heap(), struct link_hearing, 1);
            *hearing = (struct link_hearing){.link = l, .generation = l->generation};
            struct tmail_relay_sink sink = {.self = hearing, .message = link_heard, .ended = link_conn_ended};
            struct tmail_err err;
            if (tmail_relay_connect(&l->address, l->tokens, l->cancel, sink, &l->conn, &err) == status_ok) {
                tmail_link_back(&log);
                retry_pace_worked(&pace);
                link_up(l);
            } else {
                l->conn = nullptr;
                ALLOC_DROP(alloc_heap(), hearing, 1);
                hearing = nullptr;
                tmail_link_failed(&log, STR("reaching the session"), err.class);
                struct buf why;
                buf_init(&why, alloc_heap());
                buf_format(&why, "can't reach tuimail's session: %.*s", (int)tmail_err_text(&err).len,
                           tmail_err_text(&err).ptr);
                link_down(l, buf_str(&why));
                buf_drop(&why);
                retry_pace_failed(&pace);
            }
            continue;
        }
        if (l->conn != nullptr) {
            if (!platform_queue_recv(l->items, &item)) {
                break;
            }
        } else {
            enum retry_recv got = retry_queue_recv_until(l->items, &item, pace.at_ms, nullptr);
            if (got == retry_recv_closed) {
                break;
            }
            if (got == retry_recv_time_up) {
                continue;
            }
        }
        if (atomic_load(&l->stopped)) {
            link_item_refused(&item, STR("tuimail's session link has stopped"));
            break;
        }
        bool current = l->conn != nullptr && item.generation == l->generation;
        if (item.kind == link_message) {
            if (current) {
                link_received(l, item.message);
            }
            link_item_drop(&item);
        } else if (item.kind == link_ended) {
            link_item_drop(&item);
            if (current) {
                link_end_conn(l, &hearing);
                tmail_link_failed(&log, STR("reaching the session"), TMAIL_CLASS(connection_lost));
                link_down(l, STR("lost tuimail's session: connecting again"));
                // the first pause again, which a failure then grows from
                retry_pace_after(&pace, RETRY_FIRST_MS);
            }
        } else {
            link_handle(l, &item);
        }
    }
    if (l->conn != nullptr) {
        link_end_conn(l, &hearing);
    }
    // Nothing more can be asked once the queue is closed: what was is refused now, not when the
    // last worker lets go.
    platform_queue_close(l->items);
    while (platform_queue_try_recv(l->items, &item)) {
        link_item_refused(&item, STR("tuimail's session link has stopped"));
    }
    link_answer_waiting(l, STR("Not sent: tuimail's session link has stopped"),
                        STR("tuimail's session link has stopped"));
    tmail_session_link_unref(l);
}

// --- The app's side --------------------------------------------------------------------------------------

struct tmail_session_link *tmail_session_link_start(const struct tmail_relay_address *address,
                                                    struct tmail_token_source tokens) {
    struct tmail_session_link *l = ALLOC_ZEROED(alloc_heap(), struct tmail_session_link, 1);
    atomic_init(&l->refs, 2); // the caller's and the thread's
    atomic_init(&l->stopped, false);
    l->items = platform_queue_new(alloc_heap(), sizeof(struct link_item));
    l->cancel = netclient_cancel_new();
    buf_init(&l->address.host, alloc_heap());
    buf_put(&l->address.host, buf_str(&address->host));
    l->address.port = address->port;
    l->address.tls = address->tls;
    l->tokens = tokens;
    struct error e;
    if (platform_thread_start(link_run, l, 0, "tuimail session link", &l->thread, &e) != status_ok) {
        l->thread = nullptr;
        // No thread: everything asked is refused as if it had stopped.
        atomic_store(&l->stopped, true);
        platform_queue_close(l->items);
        tmail_session_link_unref(l);
    }
    return l;
}

struct tmail_session_link *tmail_session_link_ref(struct tmail_session_link *l) {
    atomic_fetch_add(&l->refs, 1);
    return l;
}

void tmail_session_link_unref(struct tmail_session_link *l) {
    if (l == nullptr || atomic_fetch_sub(&l->refs, 1) != 1) {
        return;
    }
    link_free(l);
}

void tmail_session_link_stop(struct tmail_session_link *l) {
    if (l == nullptr) {
        return;
    }
    atomic_store(&l->stopped, true);
    netclient_cancel_cancel(l->cancel);
    platform_queue_close(l->items);
    if (l->thread != nullptr) {
        platform_thread_join(l->thread);
        l->thread = nullptr;
    }
    tmail_session_link_unref(l);
}

static void link_ask(struct tmail_session_link *l, struct link_item *item) {
    if (!platform_queue_send(l->items, item)) {
        link_item_refused(item, STR("tuimail's session link has stopped"));
    }
}

struct tmail_worker *tmail_session_link_spawn(struct tmail_session_link *l, struct tmail_credentials *creds,
                                              struct netclient_tls_trust *trust, struct tmail_sink sink) {
    struct buf account;
    buf_init(&account, alloc_heap());
    tmail_account_id(tmail_credentials_account(creds), &account);
    struct tmail_gate *gate = tmail_gate_new(sink);
    struct link_item item = link_item_new(link_register, buf_str(&account));
    item.gate = tmail_gate_ref(gate);
    link_ask(l, &item);
    struct tmail_worker *w = tmail_worker_remote(creds, trust, gate, tmail_session_link_ref(l), buf_str(&account));
    buf_drop(&account);
    return w;
}

void tmail_session_link_request(struct tmail_session_link *l, str account, struct tmail_request *r) {
    struct link_item item = link_item_new(link_request, account);
    item.request = ALLOC_ZEROED(alloc_heap(), struct tmail_request, 1);
    *item.request = *r;
    link_ask(l, &item);
}

enum status tmail_session_link_send(struct tmail_session_link *l, str account, str from, const str *to, size_t n,
                                    str raw, struct tmail_err *err) {
    struct link_slot slot;
    link_slot_init(&slot);
    struct link_item item = link_item_new(link_send, STR(""));
    item.out = link_out(tmail_to_session_send, account);
    buf_put(&item.out->text, from);
    for (size_t i = 0; i < n; i++) {
        tmail_bufs_push(&item.out->to, to[i], alloc_heap());
    }
    buf_put(&item.out->raw, raw);
    item.slot = &slot;
    if (!platform_queue_send(l->items, &item)) {
        link_item_refused(&item, STR("Not sent: tuimail's session link has stopped"));
    }
    link_slot_wait(&slot);
    enum status s = status_ok;
    if (slot.failed) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s", (int)slot.error.len, slot.error.ptr);
        s = status_failed;
    }
    link_slot_finish(&slot);
    return s;
}

void tmail_session_link_credential(struct tmail_session_link *l, str account, str secret) {
    struct link_item item = link_item_new(link_credential, STR(""));
    item.out = link_out(tmail_to_session_credential, account);
    buf_put(&item.out->text, secret);
    link_ask(l, &item);
}

void tmail_session_link_retry(struct tmail_session_link *l, str account) {
    struct link_item item = link_item_new(link_retry, STR(""));
    item.out = link_out(tmail_to_session_retry, account);
    link_ask(l, &item);
}

void tmail_session_link_close(struct tmail_session_link *l, str account) {
    struct link_item item = link_item_new(link_unregister, account);
    link_ask(l, &item);
}

void tmail_session_link_search_archive(struct tmail_session_link *l, str query, struct tmail_founds *found,
                                       bool *failed, struct buf *error) {
    struct link_slot slot;
    link_slot_init(&slot);
    slot.found = found;
    struct link_item item = link_item_new(link_search, STR(""));
    item.out = link_out(tmail_to_session_search_archive, STR(""));
    buf_put(&item.out->text, query);
    item.slot = &slot;
    link_ask(l, &item);
    link_slot_wait(&slot);
    *failed = slot.failed;
    if (slot.failed) {
        buf_put(error, buf_str(&slot.error));
    }
    link_slot_finish(&slot);
}

void tmail_session_link_read_archived(struct tmail_session_link *l, int64_t message, enum tmail_answer *answer,
                                      struct buf *bytes) {
    struct link_slot slot;
    link_slot_init(&slot);
    slot.bytes = bytes;
    struct link_item item = link_item_new(link_read, STR(""));
    item.out = link_out(tmail_to_session_read_archived, STR(""));
    item.out->message = message;
    item.slot = &slot;
    link_ask(l, &item);
    link_slot_wait(&slot);
    *answer = slot.answer;
    link_slot_finish(&slot);
}

const struct tmail_home_asker tmail_home_auth_client = {.ask = authclient_home_token};

STATUS static enum status home_token(void *self, struct netclient_cancel *cancel, struct buf *out,
                                     struct tmail_err *err) {
    const struct tmail_home_asker *asker = self;
    struct netclient_cancel *within = cancel != nullptr ? netclient_cancel_child_with_timeout(cancel, TMAIL_TOKEN_FOR_MS)
                                                        : netclient_cancel_with_timeout(TMAIL_TOKEN_FOR_MS);
    struct authclient_credentials creds;
    struct authclient_error e;
    enum status s = asker->ask(within, STR("tuimail"), &creds, &e);
    if (s == status_ok && creds.token.len == 0) {
        tmail_fail(err, TMAIL_CLASS(other), "the home token is empty");
        s = status_failed;
    } else if (s == status_ok) {
        buf_put(out, buf_str(&creds.token));
    } else if (netclient_cancel_ended(within) == netclient_ended_deadline &&
               (cancel == nullptr || netclient_cancel_ended(cancel) == netclient_ended_not)) {
        tmail_fail(err, TMAIL_CLASS(timeout), "getting the home token took too long");
    } else {
        str text = authclient_error_text(&e);
        tmail_fail(err, TMAIL_CLASS(other), "%.*s", (int)text.len, text.ptr);
    }
    tmail_secret_drop(&creds.token);
    authclient_credentials_drop(&creds);
    netclient_cancel_unref(within);
    return s;
}

struct tmail_token_source tmail_home_tokens(const struct tmail_home_asker *asker) {
    // The source holds asker only: the caller's lasts as long as the link (a static one on a PC).
    return (struct tmail_token_source){.self = (void *)asker, .get = home_token};
}
