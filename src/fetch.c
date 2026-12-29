// The job itself (fetch.h): the accounts, a thread for each, its connections and what it does when.
#include "fetch_in.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "language/follow.h"
#include "platform/core.h"
#include "platform/system.h"

#include "tuimail/calls.h"

// IDLE is renewed this often: a net that is gone without a word is found out by it.
#define FETCH_IDLE_MS 60'000u
// How long a stopped job waits for its threads, inside HOUSE_BACKEND_JOB_END_MS.
#define FETCH_END_MS 600U
// The accounts are read again this often though nobody said so.
#define FETCH_ACCOUNTS_MS ((uint64_t)60 * 60 * 1000)
// What a server sent is put to the day's count each time it is so much.
#define FETCH_COUNTED ((uint64_t)1 << 20U)
#define FETCH_DAY_S 86400

struct tmail_fetch {
    struct tmail_fetch_options o;
    struct platform_mutex lock;
    struct tmail_fetch_run *run; // under lock: the one that reads the accounts, while there is one
};

// A run of it, from when this PC has the job until it hasn't: counted by its accounts, whose threads may outlast it.
struct tmail_fetch_run {
    _Atomic size_t refs;
    struct tmail_fetch_options o;
    struct tmail_fetch_servers servers;
    struct lang_line line;
    struct buf pc;
    struct retry_ready *told;
    struct platform_mutex lock; // guards these
    bool accounts_due;
    bool asked;
    size_t threads;
};

// ---- the house's servers

STATUS static enum status house_accounts(void *ctx, struct tmail_accounts *out, struct error *err) {
    (void)ctx;
    struct tmail_bufs warnings = {0};
    enum status st = tmail_accounts_load(out, &warnings, alloc_heap(), err);
    tmail_bufs_drop(&warnings);
    return st;
}

static struct tmail_credentials *house_credentials(void *ctx, const struct tmail_account *account) {
    (void)ctx;
    return tmail_credentials_new(account, true);
}

const struct tmail_fetch_servers tmail_house_servers = {.accounts = house_accounts, .credentials = house_credentials};

// ---- its threads, counted

static struct platform_mutex fetch_threads_lock = PLATFORM_MUTEX_INIT;
static struct retry_ready *fetch_threads_told; // made with the first, for the process's life
static size_t fetch_threads;

static void run_unref(struct tmail_fetch_run *r) {
    if (atomic_fetch_sub(&r->refs, 1) == 1) {
        buf_drop(&r->pc);
        retry_ready_free(r->told);
        platform_mutex_finish(&r->lock);
        ALLOC_DROP(alloc_heap(), r, 1);
    }
}

static void account_unref(struct tmail_fetch_account *a) {
    if (atomic_fetch_sub(&a->refs, 1) != 1) {
        return;
    }
    tmail_made_drop(&a->got);
    tmail_credentials_unref(a->creds);
    netclient_tls_trust_free(a->trust);
    decl_drop(&tmail_account_decl, &a->account);
    tmail_fetch_folders_drop(&a->folders);
    buf_drop(&a->id);
    retry_stop_free(a->stop);
    retry_ready_free(a->told);
    platform_mutex_finish(&a->lock);
    run_unref(a->run);
    ALLOC_DROP(alloc_heap(), a, 1);
}

// A thread's last step.
static void thread_end(struct tmail_fetch_account *a) {
    struct tmail_fetch_run *r = a->run;
    atomic_fetch_add(&r->refs, 1);
    account_unref(a);
    platform_mutex_lock(&r->lock);
    r->threads--;
    platform_mutex_unlock(&r->lock);
    retry_ready_tell(r->told);
    run_unref(r);
    platform_mutex_lock(&fetch_threads_lock);
    fetch_threads--;
    retry_ready_tell(fetch_threads_told);
    platform_mutex_unlock(&fetch_threads_lock);
}

static bool thread_start(void (*run)(void *arg), struct tmail_fetch_account *a, const char *name) {
    platform_mutex_lock(&fetch_threads_lock);
    if (fetch_threads_told == nullptr) {
        fetch_threads_told = retry_ready_new_on(alloc_process());
    }
    fetch_threads++;
    platform_mutex_unlock(&fetch_threads_lock);
    atomic_fetch_add(&a->refs, 1);
    platform_mutex_lock(&a->run->lock);
    a->run->threads++;
    platform_mutex_unlock(&a->run->lock);
    struct platform_thread *t = nullptr;
    struct error err;
    if (platform_thread_start(run, a, 0, name, &t, &err) == status_ok) {
        platform_thread_detach(t);
        return true;
    }
    thread_end(a);
    return false;
}

static bool threads_ended(void *ctx) {
    (void)ctx;
    platform_mutex_lock(&fetch_threads_lock);
    bool ended = fetch_threads == 0;
    platform_mutex_unlock(&fetch_threads_lock);
    return ended;
}

bool tmail_fetch_wait(uint64_t ms) {
    platform_mutex_lock(&fetch_threads_lock);
    struct retry_ready *told = fetch_threads_told;
    platform_mutex_unlock(&fetch_threads_lock);
    struct error err;
    return told == nullptr ||
           retry_ready_wait(told, STR("the mail job's end"), ms, nullptr, threads_ended, nullptr, &err) == status_ok;
}

// ---- what an account's files ask of it

bool tmail_fetch_ended(struct tmail_fetch_account *a) {
    platform_mutex_lock(&a->lock);
    bool ended = a->ended;
    platform_mutex_unlock(&a->lock);
    return ended;
}

bool tmail_fetch_may(struct tmail_fetch_account *a) {
    uint64_t until = 0;
    return !tmail_fetch_ended(a) && (a->run->o.may == nullptr || a->run->o.may(a->run->o.may_ctx, &until));
}

const struct tmail_fetch_paces *tmail_fetch_paces_of(const struct tmail_fetch_account *a) { return &a->run->o.paces; }

const struct tmail_endpoint *tmail_fetch_lists(const struct tmail_fetch_account *a) { return a->run->o.lists; }

str tmail_fetch_pc(const struct tmail_fetch_account *a) { return buf_str(&a->run->pc); }

void tmail_fetch_accounts_again(struct tmail_fetch_account *a) {
    platform_mutex_lock(&a->run->lock);
    a->run->accounts_due = true;
    platform_mutex_unlock(&a->run->lock);
    retry_ready_tell(a->run->told);
}

void tmail_fetch_log(const struct tmail_fetch_account *a, str what, struct tmail_class class) {
    struct buf said;
    buf_init(&said, alloc_heap());
    tmail_log_failure_line(what, tmail_credentials_number(a->creds), class, &said);
    platform_log_fields(logline_level_error, STR("fetching the mail"),
                        &(struct platform_log_field){STR("what"), buf_str(&said), true}, 1);
    buf_drop(&said);
}

int64_t tmail_fetch_now(void) { return platform_unix_ms() / 1000; }

struct tmail_fetch_folder *tmail_fetch_folder(struct tmail_fetch_account *a, str name) {
    for (size_t i = 0; i < a->folders.len; i++) {
        if (str_eq(buf_str(&a->folders.items[i].name), name)) {
            return &a->folders.items[i];
        }
    }
    return nullptr;
}

enum status tmail_fetch_ask(struct tmail_fetch_account *a, const struct lang_call *call, struct allocator *arena,
                            const void *in, void *out) {
    struct error err;
    if (tmail_line_ask_until(&a->store.line, a->stop, call, arena, in, out, &err) == status_ok) {
        return status_ok;
    }
    if (!tmail_fetch_ended(a)) {
        tmail_fetch_log(a, STR("asking tuimail's database"), TMAIL_CLASS(store));
    }
    return status_failed;
}

enum tmail_fetch_end tmail_fetch_failed(const struct tmail_err *err) {
    return tmail_imap_said(err) ? tmail_fetch_more : tmail_fetch_lost;
}

// ---- the day's count

uint64_t tmail_fetch_day_over(void) {
    return platform_timer_ms() + ((uint64_t)(FETCH_DAY_S - (tmail_fetch_now() % FETCH_DAY_S)) * 1000);
}

enum tmail_fetch_end tmail_fetch_count(struct tmail_fetch_account *a, uint64_t ahead) {
    const uint32_t day = (uint32_t)(tmail_fetch_now() / FETCH_DAY_S);
    uint64_t came = atomic_load(&a->came);
    const uint64_t known = came < a->paid ? came : a->paid;
    atomic_fetch_sub(&a->came, known);
    a->paid -= known;
    came -= known;
    a->left = day == a->day ? a->left : 0; // it was the other day's
    const uint64_t left = ahead < a->left ? ahead : a->left;
    if (day == a->day && ahead == left && came < FETCH_COUNTED) {
        a->left -= left;
        a->paid += left;
        return tmail_fetch_more;
    }
    const struct tmail_rec_spend_ask ask = {.account = buf_str(&a->id), .day = day, .bytes = came + ahead - left};
    struct tmail_rec_spend_answer got = {};
    if (tmail_fetch_ask(a, &tmail_rec_spend_call, alloc_heap(), &ask, &got) != status_ok) {
        return tmail_fetch_home;
    }
    atomic_fetch_sub(&a->came, came);
    a->left -= left;
    a->paid += ahead;
    a->day = day;
    a->spent = got.spent;
    return tmail_fetch_more;
}

void tmail_fetch_count_left(struct tmail_fetch_account *a, uint64_t bytes) {
    a->paid -= bytes;
    a->left += bytes;
}

uint64_t tmail_fetch_counted(const struct tmail_fetch_account *a) { return a->spent - a->left; }

// tmail_endpoint's, ctx the account, on any thread of it.
static void account_came(void *ctx, size_t bytes) {
    atomic_fetch_add(&((struct tmail_fetch_account *)ctx)->came, bytes);
}

// ---- an account

void tmail_fetch_using(void *ctx, struct tmail_conn *conn, bool up) {
    struct tmail_fetch_account *a = ctx;
    platform_mutex_lock(&a->lock);
    for (size_t i = 0; i < TMAIL_FETCH_CONNS; i++) {
        if (a->conns[i] == (up ? nullptr : conn)) {
            a->conns[i] = up ? conn : nullptr;
            break;
        }
    }
    if (up && a->ended) {
        tmail_conn_shutdown(conn);
    }
    platform_mutex_unlock(&a->lock);
}

static struct tmail_fetch_account *account_new(struct tmail_fetch_run *r, const struct tmail_account *account,
                                               size_t number) {
    struct tmail_fetch_account *a = ALLOC_ZEROED(alloc_heap(), struct tmail_fetch_account, 1);
    atomic_init(&a->refs, 1);
    atomic_fetch_add(&r->refs, 1);
    a->run = r;
    platform_mutex_init(&a->lock);
    a->stop = retry_stop_new();
    a->told = retry_ready_new();
    buf_init(&a->id, alloc_heap());
    tmail_account_id(account, &a->id);
    tmail_account_copy(&a->account, account, alloc_heap());
    a->creds = r->servers.credentials(r->servers.ctx, account);
    tmail_credentials_numbered(a->creds, number);
    a->store = (struct tmail_store){.line = r->line, .stop = a->stop};
    a->pace = (struct retry_pace){.first_ms = r->o.paces.again_ms, .max_ms = r->o.paces.again_most_ms};
    str certificate = a->account.certificate.some ? buf_str(&a->account.certificate.value) : STR("");
    struct tmail_err err;
    if (tmail_tls_trust(certificate, &a->trust, &err) != status_ok) {
        tmail_fetch_log(a, STR("reading its certificate"), err.class);
    }
    a->incoming = (struct tmail_endpoint){.host = tmail_trim(buf_str(&a->account.host)),
                                          .port = tmail_account_port(&a->account),
                                          .security = a->account.security,
                                          .trust = a->trust,
                                          .using = tmail_fetch_using,
                                          .came = account_came,
                                          .ctx = a};
    a->smtp = (struct tmail_endpoint){.host = tmail_trim(buf_str(&a->account.smtp_host)),
                                      .port = tmail_account_smtp_port(&a->account),
                                      .security = a->account.smtp_security,
                                      .trust = a->trust,
                                      .using = tmail_fetch_using,
                                      .ctx = a};
    return a;
}

// Its threads end, at once wherever they wait on a server or the database.
static void account_end(struct tmail_fetch_account *a) {
    platform_mutex_lock(&a->lock);
    a->ended = true;
    for (size_t i = 0; i < TMAIL_FETCH_CONNS; i++) {
        if (a->conns[i] != nullptr) {
            tmail_conn_shutdown(a->conns[i]);
        }
    }
    platform_mutex_unlock(&a->lock);
    retry_stop_now(a->stop);
    retry_ready_tell(a->told);
}

static void account_tell(struct tmail_fetch_account *a, bool asked, bool changed) {
    platform_mutex_lock(&a->lock);
    a->asked = a->asked || asked;
    a->aside = a->aside || asked;
    a->changed = a->changed || changed;
    platform_mutex_unlock(&a->lock);
    retry_ready_tell(a->told);
}

// The server answers, so an account that waits to try again needn't.
static void account_reached(struct tmail_fetch_account *a) {
    platform_mutex_lock(&a->lock);
    a->now = true;
    platform_mutex_unlock(&a->lock);
    account_tell(a, false, true);
}

// Waits on the inbox with IDLE, on a connection of its own, saying each change.
static void account_inbox(void *arg) {
    struct tmail_fetch_account *a = arg;
    const struct tmail_fetch_paces *paces = &a->run->o.paces;
    struct retry_pace pace = {.first_ms = paces->again_ms, .max_ms = paces->again_most_ms};
    while (!tmail_fetch_ended(a)) {
        struct tmail_imap im;
        struct tmail_err err;
        if (tmail_imap_login_with(a->creds, &a->incoming, &im, &err) == status_ok) {
            struct tmail_imap_selected selected;
            enum status s = tmail_imap_examine(&im, STR("INBOX"), &selected, &err);
            if (s == status_ok) {
                tmail_imap_selected_drop(&selected);
                account_tell(a, false, true); // what came while nobody waited
            }
            bool waited = s == status_ok;
            // It worked once a wait has: a server that takes the login and then drops it isn't logged in to for ever at
            // the first pause, for which a provider may lock the account.
            bool held = false;
            while (s == status_ok && !tmail_fetch_ended(a)) {
                bool changed = false;
                s = tmail_imap_idle(&im, held ? FETCH_IDLE_MS : paces->again_ms, &changed, &err);
                if (s == status_ok && !held && !changed) {
                    held = true;
                    retry_pace_worked(&pace);
                    account_reached(a);
                } else if (s == status_ok && changed) {
                    account_tell(a, false, true);
                }
            }
            tmail_imap_drop(&im);
            if (waited) {
                account_tell(a, false, true); // looked at now, which finds out whether the account can still be reached
            }
        }
        retry_pace_failed(&pace);
        uint64_t now = platform_timer_ms();
        if (pace.at_ms > now) {
            (void)retry_pause(a->stop, pace.at_ms - now);
        }
    }
    thread_end(a);
}

static void account_aside(void *arg) {
    struct tmail_fetch_account *a = arg;
    tmail_fetch_aside(a);
    thread_end(a);
}

// How the account's server was found, for every PC to read.
static void account_state(struct tmail_fetch_account *a, str state, str why) {
    struct tmail_rec_account r = {
        .account = buf_str(&a->id), .state = state, .why = why, .since = tmail_fetch_now(), .pc = tmail_fetch_pc(a)};
    (void)tmail_fetch_ask(a, &tmail_rec_set_account_call, alloc_heap(),
                          &(struct tmail_rec_set_account_ask){.account = &r}, &(struct tmail_rec_set_account_answer){});
}

static void account_down(struct tmail_fetch_account *a, const struct tmail_err *err, str what) {
    if (a->up) {
        tmail_imap_drop(&a->im);
        a->up = false;
    }
    if (tmail_fetch_ended(a)) {
        return;
    }
    retry_pace_failed(&a->pace);
    if (!a->failing) {
        a->failing = true;
        tmail_fetch_log(a, what, err->class);
    }
    struct tmail_state state = {.kind = tmail_state_offline};
    buf_init(&state.why, alloc_heap());
    tmail_login_failed(err, &state);
    account_state(a, state.kind == tmail_state_need_password ? STR("sign in") : STR("offline"), buf_str(&state.why));
    buf_drop(&state.why);
}

STATUS static enum status account_up(struct tmail_fetch_account *a) {
    struct tmail_err err;
    if (tmail_imap_login_with(a->creds, &a->incoming, &a->im, &err) != status_ok) {
        account_down(a, &err, STR("logging in"));
        return status_failed;
    }
    a->up = true;
    if (a->failing) {
        a->failing = false;
        platform_log(logline_level_info, STR("fetching the mail again"));
    }
    account_state(a, STR("online"), STR(""));
    a->full = false; // said again, if it is
    // It may have been a long while: the folders are read again, and what is asked.
    a->folders_at = 0;
    a->asked_at = 0;
    if (a->im.caps.idle && !a->waits && !a->run->o.asked_alone) {
        a->waits = thread_start(account_inbox, a, "mail inbox");
    }
    return status_ok;
}

static bool account_woken(void *ctx) {
    struct tmail_fetch_account *a = ctx;
    platform_mutex_lock(&a->lock);
    bool woken = a->ended || a->now || (a->up && (a->asked || a->changed));
    platform_mutex_unlock(&a->lock);
    return woken;
}

static void account_wait(struct tmail_fetch_account *a, uint64_t until) {
    // An hour at most, though nothing is due before.
    uint64_t most = platform_timer_ms() + FETCH_ACCOUNTS_MS;
    struct error err;
    (void)retry_ready_wait_until(a->told, STR("mail to fetch"), until < most ? until : most, a->stop, account_woken, a,
                                 &err);
}

static uint64_t sooner(uint64_t x, uint64_t y) { return x < y ? x : y; }

// What it was told since it last looked.
static void account_heard(struct tmail_fetch_account *a) {
    struct tmail_fetch_folder *inbox = tmail_fetch_folder(a, STR("INBOX"));
    platform_mutex_lock(&a->lock);
    a->asked_at = a->asked ? 0 : a->asked_at;
    a->asked = false;
    if (inbox != nullptr && a->changed) {
        inbox->quick_at = 0;
    }
    a->changed = false; // with no folders yet, all are looked at first
    platform_mutex_unlock(&a->lock);
}

// Whether so much came today that all but what he asks waits for the next day. It is said, or no mail would look like no
// news.
static bool account_full(struct tmail_fetch_account *a) {
    const bool full = tmail_fetch_counted(a) >= a->run->o.paces.day_most;
    if (full && !a->full) {
        const int64_t over = (tmail_fetch_now() / FETCH_DAY_S + 1) * FETCH_DAY_S;
        const int64_t local = over + platform_utc_offset(over);
        struct buf why;
        buf_init(&why, alloc_heap());
        buf_format(&why, "ix has fetched as much today as the server gives in a day. New mail comes again at %02d:%02d",
                   (int)(local % FETCH_DAY_S / 3600), (int)(local % 3600 / 60));
        tmail_fetch_log(a, STR("fetching any more today, as so much came"), TMAIL_CLASS(other));
        account_state(a, STR("offline"), buf_str(&why));
        buf_drop(&why);
    } else if (!full && a->full) {
        account_state(a, STR("online"), STR(""));
    }
    a->full = full;
    return full;
}

static enum tmail_fetch_end account_folders(struct tmail_fetch_account *a) {
    enum tmail_fetch_end end = tmail_fetch_folders(a);
    a->folders_at = end == tmail_fetch_lost || end == tmail_fetch_home
                        ? 0
                        : platform_timer_ms() + a->run->o.paces.full_ms;
    return end;
}

// What the account does next, one thing: what was asked, then what may have changed, then what is still to come. With
// nothing to do, *until is when there is.
static enum tmail_fetch_end account_step(struct tmail_fetch_account *a, uint64_t *until) {
    const struct tmail_fetch_paces *paces = &a->run->o.paces;
    const enum tmail_fetch_end counted = tmail_fetch_count(a, 0);
    if (counted != tmail_fetch_more) {
        return counted;
    }
    account_heard(a);
    uint64_t now = platform_timer_ms();
    // The folders there are come before all else, on a full day too: without them a message he opens would seem gone, and
    // one that may have been sent couldn't be looked for among those sent.
    if (a->folders.len == 0 && a->folders_at <= now) {
        return account_folders(a);
    }
    if (a->asked_at <= now) {
        a->asked_at = UINT64_MAX;
        enum tmail_fetch_end end = tmail_fetch_asked(a);
        if (end == tmail_fetch_lost || end == tmail_fetch_home) {
            a->asked_at = 0;
        }
        if (end != tmail_fetch_idle) {
            return end;
        }
    }
    if (account_full(a)) {
        *until = sooner(a->asked_at, tmail_fetch_day_over());
        return tmail_fetch_idle;
    }
    if (a->folders_at <= now) {
        return account_folders(a);
    }
    *until = sooner(a->folders_at, a->asked_at);
    if (a->run->o.asked_alone) {
        return tmail_fetch_idle;
    }
    for (size_t i = 0; i < a->folders.len; i++) {
        struct tmail_fetch_folder *f = &a->folders.items[i];
        if (f->quick_at <= now || f->full_at <= now) {
            bool all = f->full_at <= now;
            enum tmail_fetch_end end = tmail_fetch_check(a, f, all);
            if (end != tmail_fetch_lost && end != tmail_fetch_home) {
                f->quick_at = now + paces->quick_ms;
                f->full_at = all ? now + paces->full_ms : f->full_at;
            }
            return end;
        }
        *until = sooner(*until, sooner(f->quick_at, f->full_at));
    }
    if (tmail_fetch_counted(a) >= paces->day_bytes) {
        *until = sooner(*until, tmail_fetch_day_over());
        return tmail_fetch_idle;
    }
    enum tmail_fetch_end end = tmail_fetch_older(a);
    if (end == tmail_fetch_idle && a->archive_at <= now) {
        end = tmail_fetch_archive(a);
    }
    *until = a->archive_at > now ? sooner(*until, a->archive_at) : *until;
    return end;
}

static void account_run(void *arg) {
    struct tmail_fetch_account *a = arg;
    while (!tmail_fetch_ended(a)) {
        platform_mutex_lock(&a->lock);
        bool again = a->now;
        a->now = false;
        platform_mutex_unlock(&a->lock);
        if (!a->up && !again && !retry_pace_due(&a->pace)) {
            account_wait(a, a->pace.at_ms);
            continue;
        }
        if (!a->up && account_up(a) != status_ok) {
            continue;
        }
        uint64_t until = UINT64_MAX;
        enum tmail_fetch_end end = account_step(a, &until);
        if (end == tmail_fetch_more || end == tmail_fetch_idle) {
            retry_pace_worked(&a->pace);
        }
        if (end == tmail_fetch_idle) {
            account_wait(a, until);
        } else if (end == tmail_fetch_home) {
            (void)retry_pause(a->stop, a->run->o.paces.again_ms);
        } else if (end == tmail_fetch_lost) {
            struct tmail_err err;
            tmail_fail(&err, TMAIL_CLASS(connection_lost), "the connection was lost");
            account_down(a, &err, STR("fetching"));
        }
    }
    if (a->up) {
        tmail_imap_drop(&a->im);
        a->up = false;
    }
    thread_end(a);
}

// ---- the run

struct run_accounts {
    struct allocator *a;
    struct tmail_fetch_account **items;
    size_t len;
    size_t cap;
};

static void accounts_remove(struct run_accounts *list, size_t i) {
    account_end(list->items[i]);
    account_unref(list->items[i]);
    list->items[i] = list->items[--list->len];
}

// The accounts there are now: a thread begun for each new one, and one gone or changed ended. The others try again now.
static void accounts_read(struct tmail_fetch_run *r, struct run_accounts *list) {
    struct tmail_accounts now = {};
    struct error err;
    if (r->servers.accounts(r->servers.ctx, &now, &err) != status_ok) {
        platform_log(logline_level_error, STR("fetching the mail: the accounts couldn't be read"));
        tmail_accounts_drop(&now);
        return;
    }
    bool *there = ALLOC_ZEROED(alloc_heap(), bool, now.len + 1);
    for (size_t i = list->len; i-- > 0;) {
        struct tmail_fetch_account *a = list->items[i];
        bool same = false;
        for (size_t k = 0; k < now.len && !same; k++) {
            same = !there[k] && tmail_account_eq(&a->account, &now.items[k]);
            there[k] = there[k] || same;
        }
        if (!same) {
            accounts_remove(list, i);
            continue;
        }
        tmail_credentials_retry(a->creds);
        platform_mutex_lock(&a->lock);
        a->now = true;
        a->aside = true;
        platform_mutex_unlock(&a->lock);
        retry_ready_tell(a->told);
    }
    for (size_t k = 0; k < now.len; k++) {
        if (there[k] || now.items[k].protocol != tmail_protocol_imap) {
            continue;
        }
        struct tmail_fetch_account *a = account_new(r, &now.items[k], k + 1);
        a->aside = true;
        if (thread_start(account_run, a, "mail account")) {
            if (!thread_start(account_aside, a, "mail aside")) {
                platform_log(logline_level_error, STR("fetching the mail: searches and unsubscribes couldn't be started"));
            }
            *DECL_PUSH(*list, alloc_heap()) = a;
        } else {
            account_unref(a);
        }
    }
    ALLOC_DROP(alloc_heap(), there, now.len + 1);
    tmail_accounts_drop(&now);
}

static bool run_told(void *ctx) {
    struct tmail_fetch_run *r = ctx;
    platform_mutex_lock(&r->lock);
    bool told = r->accounts_due || r->asked;
    platform_mutex_unlock(&r->lock);
    return told;
}

void tmail_fetch_accounts_changed(void *fetch) {
    struct tmail_fetch *f = fetch;
    platform_mutex_lock(&f->lock);
    struct tmail_fetch_run *r = f->run;
    if (r != nullptr) {
        platform_mutex_lock(&r->lock);
        r->accounts_due = true;
        platform_mutex_unlock(&r->lock);
        retry_ready_tell(r->told);
    }
    platform_mutex_unlock(&f->lock);
}

static void run_is(struct tmail_fetch *f, struct tmail_fetch_run *r) {
    platform_mutex_lock(&f->lock);
    f->run = r;
    platform_mutex_unlock(&f->lock);
}

static bool run_over(void *ctx) {
    struct tmail_fetch_run *r = ctx;
    platform_mutex_lock(&r->lock);
    bool over = r->threads == 0;
    platform_mutex_unlock(&r->lock);
    return over;
}

// lang_follow's: what is asked of the servers has changed, on this PC or another.
static void run_asked(void *ctx) {
    struct tmail_fetch_run *r = ctx;
    platform_mutex_lock(&r->lock);
    r->asked = true;
    platform_mutex_unlock(&r->lock);
    retry_ready_tell(r->told);
}

// Whether the accounts are to be read again for what is asked: something of one this doesn't know, added since, or that
// every one be checked, which an account that is down (he has signed in again) would never come to by itself.
static bool asked_of_accounts(struct lang_follow *follow, const struct run_accounts *list) {
    bool read = false;
    struct tmail_rec_asks_answer got = {};
    struct error why;
    for (enum lang_follow_news news; (news = lang_follow_take(follow, &got, &why)) != lang_follow_none;) {
        for (size_t i = 0; news == lang_follow_answered && i < got.asked.len; i++) {
            bool known = false;
            for (size_t k = 0; k < list->len; k++) {
                known = known || str_eq(buf_str(&list->items[k]->id), got.asked.items[i].account);
            }
            const struct tmail_rec_asked *r = &got.asked.items[i];
            read = read || !known || (str_eq(r->kind, STR("check")) && r->folder.len == 0);
        }
        lang_clear(alloc_heap(), &tmail_rec_asks_answer_desc, &got);
        got = (struct tmail_rec_asks_answer){};
    }
    return read;
}

static void run_accounts(struct tmail_fetch_run *r, struct lang_follow *follow, struct run_accounts *list,
                         struct retry_stop *stop) {
    accounts_read(r, list);
    uint64_t read = platform_timer_ms();
    uint64_t due = read + FETCH_ACCOUNTS_MS;
    while (!retry_stopped(stop)) {
        struct error err;
        (void)retry_ready_wait_until(r->told, STR("mail asked for"), due, stop, run_told, r, &err);
        platform_mutex_lock(&r->lock);
        bool again = r->accounts_due, asked = r->asked;
        r->accounts_due = r->asked = false;
        platform_mutex_unlock(&r->lock);
        if (retry_stopped(stop)) {
            break;
        }
        if (asked && asked_of_accounts(follow, list)) {
            due = sooner(due, read + r->o.paces.accounts_ms);
        }
        if (again || platform_timer_ms() >= due) {
            accounts_read(r, list);
            read = platform_timer_ms();
            due = read + FETCH_ACCOUNTS_MS;
        }
        for (size_t i = 0; asked && i < list->len; i++) {
            account_tell(list->items[i], true, false);
        }
    }
}

// ---- off

#define OFF_WHY STR("this version of ix fetches no mail and sends none")

// Every account the job has met is off, so nothing more is asked of its servers.
STATUS static enum status off_accounts(const struct lang_line *line, struct retry_stop *stop, struct allocator *a,
                                       struct error *err) {
    struct tmail_rec_accounts_answer got = {};
    enum status st = tmail_line_ask_until(line, stop, &tmail_rec_accounts_call, a, &(struct tmail_rec_accounts_ask){},
                                          &got, err);
    for (size_t i = 0; st == status_ok && i < got.accounts.len; i++) {
        struct tmail_rec_account off = got.accounts.items[i];
        off.state = STR(TMAIL_ACCOUNT_OFF);
        off.why = OFF_WHY;
        off.since = tmail_fetch_now();
        st = tmail_line_ask_until(line, stop, &tmail_rec_set_account_call, a,
                                  &(struct tmail_rec_set_account_ask){.account = &off},
                                  &(struct tmail_rec_set_account_answer){}, err);
    }
    return st;
}

// What waits, whichever account's, is said not to be done, and the deletes for good are given up, each said too; one that a
// server may have been given stays, for a later job to look for.
STATUS static enum status off_asked(const struct lang_line *line, struct retry_stop *stop, struct allocator *a,
                                    struct error *err) {
    struct tmail_rec_asks_answer got = {};
    enum status st = status_ok;
    for (bool more = true; st == status_ok && more;) {
        got = (struct tmail_rec_asks_answer){};
        st = tmail_line_ask_until(line, stop, &tmail_rec_asks_call, a, &(struct tmail_rec_asks_ask){.to_make = true},
                                  &got, err);
        more = false;
        for (size_t i = 0; st == status_ok && i < got.asked.len; i++) {
            const struct tmail_rec_asked *r = &got.asked.items[i];
            if (str_eq(r->state, STR("begun"))) {
                continue;
            }
            const struct tmail_rec_set_asked_ask not_done = {
                .account = r->account, .id = r->id, .state = STR("failed"), .why = OFF_WHY, .at = tmail_fetch_now()};
            st = tmail_line_ask_until(line, stop, &tmail_rec_set_asked_call, a, &not_done,
                                      &(struct tmail_rec_set_asked_answer){}, err);
            more = got.more;
        }
    }
    struct buf pc;
    buf_init(&pc, a);
    platform_hostname(&pc);
    for (size_t i = 0; st == status_ok && i < got.deletes.len; i++) {
        const struct tmail_rec_pending_delete *d = &got.deletes.items[i];
        uint32_t uid = d->uid;
        struct tmail_rec_asked not_done = {.account = d->account,
                                           .at = tmail_fetch_now(),
                                           .pc = buf_str(&pc),
                                           .kind = STR("delete"),
                                           .folder = d->folder,
                                           .uidvalidity = d->uidvalidity,
                                           .uids = {&uid, 1},
                                           .state = STR("failed"),
                                           .why = OFF_WHY};
        const struct tmail_rec_set_deletes_ask gone = {
            .account = d->account, .folder = d->folder, .uids = {&uid, 1}, .done = true};
        st = tmail_line_ask_until(line, stop, &tmail_rec_ask_call, a, &(struct tmail_rec_ask_ask){.asked = &not_done},
                                  &(struct tmail_rec_ask_answer){}, err);
        st = st == status_ok ? tmail_line_ask_until(line, stop, &tmail_rec_set_deletes_call, a, &gone,
                                                    &(struct tmail_rec_set_deletes_answer){}, err)
                             : st;
    }
    return st;
}

// All that an ix which fetched left, once, also what one that is off already did: the job before may have been cut off
// midway. Then it waits to be stopped.
static void off_run(const struct tmail_fetch *f, struct retry_stop *stop) {
    const struct lang_line line = f->o.line != nullptr ? *f->o.line : tmail_line();
    for (bool said = false; !said;) {
        struct alloc_arena arena;
        alloc_arena_init(&arena, alloc_heap());
        struct error err;
        said = (off_accounts(&line, stop, &arena.allocator, &err) == status_ok &&
                off_asked(&line, stop, &arena.allocator, &err) == status_ok) ||
               !retry_pause(stop, f->o.paces.again_ms);
        alloc_arena_finish(&arena);
    }
    while (retry_pause(stop, FETCH_ACCOUNTS_MS)) {
    }
}

void tmail_fetch_run(void *fetch, struct retry_stop *stop) {
    struct tmail_fetch *f = fetch;
    if (f->o.servers == nullptr) {
        off_run(f, stop);
        return;
    }
    struct tmail_fetch_run *r = ALLOC_ZEROED(alloc_heap(), struct tmail_fetch_run, 1);
    atomic_init(&r->refs, 1);
    r->o = f->o;
    r->servers = *f->o.servers;
    r->line = f->o.line != nullptr ? *f->o.line : tmail_line();
    r->told = retry_ready_new();
    platform_mutex_init(&r->lock);
    buf_init(&r->pc, alloc_heap());
    platform_hostname(&r->pc);
    struct run_accounts list = {};
    struct lang_follow *follow = nullptr;
    const struct lang_follow_config config = {.line = &r->line,
                                              .call = &tmail_rec_asks_call,
                                              .in = &(struct tmail_rec_asks_ask){.to_make = true},
                                              .told = run_asked,
                                              .ctx = r};
    struct error err;
    if (lang_follow_start(&config, &follow, &err) == status_ok) {
        run_is(f, r);
        run_accounts(r, follow, &list, stop);
        run_is(f, nullptr);
    } else {
        platform_log(logline_level_error, STR("fetching the mail: it couldn't be started"));
        while (retry_pause(stop, FETCH_ACCOUNTS_MS)) {
        }
    }
    for (size_t i = 0; i < list.len; i++) {
        account_end(list.items[i]);
    }
    lang_follow_end(follow);
    (void)retry_ready_wait(r->told, STR("the mail job's end"), FETCH_END_MS, nullptr, run_over, r, &err);
    while (list.len > 0) {
        accounts_remove(&list, list.len - 1);
    }
    if (list.a != nullptr) {
        ALLOC_DROP(list.a, list.items, list.cap);
    }
    run_unref(r);
}

struct tmail_fetch *tmail_fetch_new(const struct tmail_fetch_options *options) {
    struct tmail_fetch *f = ALLOC(alloc_heap(), struct tmail_fetch, 1);
    *f = (struct tmail_fetch){.o = *options};
    platform_mutex_init(&f->lock);
    struct tmail_fetch_paces *p = &f->o.paces;
    p->quick_ms = p->quick_ms != 0 ? p->quick_ms : 300'000;
    p->full_ms = p->full_ms != 0 ? p->full_ms : 3'600'000;
    p->again_ms = p->again_ms != 0 ? p->again_ms : 5000;
    p->accounts_ms = p->accounts_ms != 0 ? p->accounts_ms : 5000;
    p->look_s = p->look_s != 0 ? p->look_s : 60;
    p->again_most_ms = p->again_most_ms != 0 ? p->again_most_ms : 300'000;
    p->day_bytes = p->day_bytes != 0 ? p->day_bytes : 500'000'000;
    p->day_most = p->day_most != 0 ? p->day_most : 1'000'000'000;
    p->first = p->first != 0 ? p->first : 200;
    return f;
}

void tmail_fetch_free(struct tmail_fetch *f) {
    platform_mutex_finish(&f->lock);
    ALLOC_DROP(alloc_heap(), f, 1);
}
