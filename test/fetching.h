// The job that fetches and sends the house's mail (src/fetch.h) on two PCs, one at a time, at made-up mail servers on
// 127.0.0.1 (servers.h), with the backend of three of pcs.h: what fetch_test, send_test and agents_test each use some of.
#ifndef TMAIL_TEST_FETCHING_H
#define TMAIL_TEST_FETCHING_H

#include <house_backend_pc.h>
#include <platform/test_waited.h>
#include <sqlite3.h>
#include <test_harness.h>

#include "../src/app.h"
#include "../src/fetch.h"
#include "pcs.h"
#include "servers.h"

#include "tuimail/calls.h"

#define ME "you@example.org"

static struct alloc_arena kept; // a test's answers
#define A (&kept.allocator)

// ---- the account, and the job on a PC

struct made_up {
    uint16_t imap_port, smtp_port;
};

STATUS static enum status made_up_accounts(void *ctx, struct tmail_accounts *out, struct error *err) {
    (void)err;
    const struct made_up *m = ctx;
    struct tmail_account *a = DECL_PUSH(*out, alloc_heap());
    tmail_account_init(a, alloc_heap());
    struct {
        struct buf *field;
        str text;
    } texts[] = {
        {&a->name, STR("Me")}, {&a->email, STR(ME)}, {&a->host, STR("127.0.0.1")}, {&a->smtp_host, STR("127.0.0.1")}};
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        buf_drop(texts[i].field);
        buf_init(texts[i].field, alloc_heap());
        buf_put(texts[i].field, texts[i].text);
    }
    a->protocol = tmail_protocol_imap;
    a->auth = tmail_auth_password;
    a->security = a->smtp_security = tmail_security_none;
    a->port.some = a->smtp_port.some = true;
    a->port.value = m->imap_port;
    a->smtp_port.value = m->smtp_port;
    return status_ok;
}

[[maybe_unused]] static struct tmail_credentials *made_up_credentials(void *ctx, const struct tmail_account *account) {
    (void)ctx;
    struct tmail_credentials *c = tmail_credentials_new(account, false);
    tmail_credentials_set(c, STR("made up"));
    return c;
}

struct job {
    struct tmail_fetch *f;
    struct retry_stop *stop;
    struct platform_thread *thread;
    struct lang_line line;
    atomic_bool may;
};
static struct job jobs[2];
static bool job_asked_alone;        // the job fetches nothing
static struct tmail_endpoint job_lists = {.host = {"127.0.0.1", 9}, .security = tmail_security_none};

[[maybe_unused]] static bool job_may(void *ctx, uint64_t *until_ms) {
    bool may = atomic_load(&((struct job *)ctx)->may);
    *until_ms = may ? UINT64_MAX : 0;
    return may;
}

[[maybe_unused]] static void job_run(void *arg) {
    struct job *j = arg;
    tmail_fetch_run(j->f, j->stop);
}

[[maybe_unused]] static void job_begins(struct job *j, const struct lang_line *line, const struct tmail_fetch_servers *servers) {
    *j = (struct job){.line = *line, .stop = retry_stop_new()};
    atomic_store(&j->may, true);
    // Looked at again only when told: what comes within a test is what it was told of.
    j->f = tmail_fetch_new(&(struct tmail_fetch_options){
        .servers = servers,
        .asked_alone = job_asked_alone,
        .line = &j->line,
        .may = job_may,
        .may_ctx = j,
        .lists = &job_lists,
        .paces = {.again_ms = 100, .again_most_ms = 400, .accounts_ms = 100, .look_s = 1, .first = 2}});
    struct error err;
    if (platform_thread_start(job_run, j, 0, "a PC's job", &j->thread, &err) != status_ok) {
        fault("the job: %s", err.text);
    }
}

// The job stopped: whether it ended within its second, by platform's beats, so a busy PC isn't taken for a wait.
[[maybe_unused]] static bool job_stops(struct job *j) {
    struct platform_waited w;
    platform_waited_begin(&w);
    atomic_store(&j->may, false);
    retry_stop_now(j->stop);
    platform_thread_join(j->thread);
    uint64_t took = platform_waited_end(&w);
    if (took >= HOUSE_BACKEND_JOB_END_MS) {
        (void)fprintf(stderr, "the job took %llu ms to end\n", (unsigned long long)took);
    }
    retry_stop_free(j->stop);
    tmail_fetch_free(j->f);
    return took < HOUSE_BACKEND_JOB_END_MS;
}

// And whether it left nothing running soon after.
[[maybe_unused]] static bool job_ends(struct job *j) {
    bool stopped = job_stops(j);
    return tmail_fetch_wait(20'000) && stopped;
}

[[maybe_unused]] static void a_moment(uint64_t ms) {
    struct retry_stop *pause = retry_stop_new();
    (void)retry_pause(pause, ms);
    retry_stop_free(pause);
}

// Said before the whole test's time is over, or its log wouldn't tell what never came.
[[maybe_unused]] static void still_waits(int tries, const char *what, int line) {
    if (tries == 500) {
        (void)fprintf(stderr, "line %d still waits for: %s\n", line, what);
    }
}

// Waits up to 30 s for x.
#define COMES(x)                                                                                                       \
    do {                                                                                                               \
        for (int tries_ = 0; tries_ < 1500 && !(x); tries_++) {                                                        \
            still_waits(tries_, #x, __LINE__);                                                                         \
            a_moment(20);                                                                                              \
        }                                                                                                              \
        CHECK(x);                                                                                                      \
    } while (0)

// ---- what a PC has of the mail

[[maybe_unused]] static void on(uint32_t pc, const struct lang_call *call, const void *in, void *out) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct error err;
    pcs_must(tmail_line_ask(&s.line, call, A, in, out, &err), &err);
}

// The message's row; its uid is 0 when there is none.
[[maybe_unused]] static struct tmail_rec_message row(uint32_t pc, const char *folder, uint32_t uid) {
    struct tmail_rec_header_answer got = {};
    on(pc, &tmail_rec_header_call,
       &(struct tmail_rec_header_ask){.account = STR(ME), .folder = str_from(folder), .uid = uid}, &got);
    return got.found && got.message != nullptr ? *got.message : (struct tmail_rec_message){};
}

// The message whole, as a PC opens it; empty when it isn't here.
[[maybe_unused]] static str whole(uint32_t pc, const char *folder, uint32_t uid) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct buf raw;
    buf_init(&raw, A);
    bool found = false;
    struct tmail_err err;
    pcs_well(tmail_store_body(&s, STR(ME), str_from(folder), uid, &raw, &found, &err), &err);
    return found ? buf_str(&raw) : STR("");
}

[[maybe_unused]] static size_t archive_len(uint32_t pc) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct tmail_messages list = {};
    struct tmail_err err;
    pcs_well(tmail_store_messages(&s, STR(ME), STR(TMAIL_ARCHIVE_FOLDER), 100, &list, alloc_heap(), &err), &err);
    size_t n = list.len;
    tmail_messages_drop(&list);
    return n;
}

[[maybe_unused]] static str letter(uint32_t n, const char *more) {
    struct buf raw;
    buf_init(&raw, A);
    buf_format(&raw,
               "From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nMessage-ID: <letter-%u@example.org>\r\n"
               "Date: Tue, 01 Dec 2026 08:%02u:00 +0000\r\nSubject: Letter %u\r\n%s\r\nThe boat is at pier %u.\r\n",
               n, n % 60, n, more, n);
    return buf_str(&raw);
}

[[maybe_unused]] static struct lang_trio *pcs_begin(uint64_t seed) {
    alloc_arena_init(&kept, alloc_heap());
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    struct lang_trio *t = lang_trio_new(seed, &tmail_rec_records_tables, true);
    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_up(&pcs[i], t, i);
    }
    lang_trio_lead(t, 0);
    return t;
}

[[maybe_unused]] static void pcs_end(struct lang_trio *t) {
    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_drop(&pcs[i]);
    }
    lang_trio_drop(t);
    alloc_arena_finish(&kept);
    (void)sqlite3_shutdown();
}

// ---- what is asked

[[maybe_unused]] static uint32_t asks(uint32_t pc, struct tmail_rec_asked r) {
    r.account = STR(ME);
    r.at = r.at != 0 ? r.at : platform_unix_ms() / 1000;
    r.pc = pc == 0 ? STR("one") : STR("two");
    r.who = STR("you");
    struct tmail_rec_ask_answer got = {};
    on(pc, &tmail_rec_ask_call, &(struct tmail_rec_ask_ask){.asked = &r}, &got);
    return got.id;
}

// A message's text put under a new id, for one that is sent or put in a folder.
[[maybe_unused]] static uint32_t asks_with(uint32_t pc, struct tmail_rec_asked r, str raw) {
    struct tmail_rec_next_uid_answer got = {};
    on(pc, &tmail_rec_next_uid_call, &(struct tmail_rec_next_uid_ask){STR(ME), STR(TMAIL_ASKED_FOLDER)}, &got);
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct tmail_err err;
    pcs_well(tmail_store_keep_body(&s, STR(ME), STR(TMAIL_ASKED_FOLDER), got.uid, raw, &err), &err);
    r.id = got.uid;
    return asks(pc, r);
}

// What is still asked under id, as a PC sees it: its state is empty once it is made.
[[maybe_unused]] static struct tmail_rec_asked asked(uint32_t pc, uint32_t id) {
    struct tmail_rec_asks_answer got = {};
    on(pc, &tmail_rec_asks_call, &(struct tmail_rec_asks_ask){.account = STR(ME)}, &got);
    for (size_t i = 0; i < got.asked.len; i++) {
        if (got.asked.items[i].id == id) {
            return got.asked.items[i];
        }
    }
    return (struct tmail_rec_asked){};
}

[[maybe_unused]] static bool made(uint32_t pc, uint32_t id) { return asked(pc, id).state.len == 0; }

[[maybe_unused]] static struct lang_u32s one_uid(uint32_t uid) {
    uint32_t *to = ALLOC(A, uint32_t, 1);
    *to = uid;
    return (struct lang_u32s){to, 1};
}

[[maybe_unused]] static uint32_t to_send(int64_t ago, const char *state, const char *id) {
    str to[] = {STR("ann@example.org")};
    struct buf raw;
    buf_init(&raw, A);
    buf_format(&raw, "From: you@example.org\r\nTo: ann@example.org\r\nMessage-ID: <%s>\r\nSubject: The boat\r\n\r\n%s\r\n",
               id, id);
    return asks_with(0,
                     (struct tmail_rec_asked){.at = (platform_unix_ms() / 1000) - ago,
                                              .kind = STR("send"),
                                              .to = STR("Sent"),
                                              .from = STR(ME),
                                              .recipients = {to, 1},
                                              .message_id = str_from(id),
                                              .state = str_from(state)},
                     buf_str(&raw));
}

[[maybe_unused]] static struct tmail_rec_account account_there(uint32_t pc) {
    struct tmail_rec_accounts_answer got = {};
    on(pc, &tmail_rec_accounts_call, &(struct tmail_rec_accounts_ask){}, &got);
    return got.accounts.len == 1 ? got.accounts.items[0] : (struct tmail_rec_account){};
}

[[maybe_unused]] static str account_state(uint32_t pc) { return account_there(pc).state; }

#endif
