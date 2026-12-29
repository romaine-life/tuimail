// No mail is lost, none sent twice, and nothing hangs: the job that fetches the house's mail (src/fetch.h) on two PCs, one
// at a time, at made-up mail servers on 127.0.0.1 (servers.h), with the backend of three of pcs.h. A letter is kept once
// and stays when the server has it no more; one that is moved, or refused, is where it was or where it went; one that may
// have been sent is never sent again; the job ends within its second whatever it waits for. And what Claude may do in the
// mail is held here, before the place that has the mail is asked.
#include <house_backend_pc.h>
#include <platform/test_waited.h>
#include <sqlite3.h>
#include <test_harness.h>

#include "../src/app.h"
#include "../src/fetch.h"
#include "../src/split.h"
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

static struct tmail_credentials *made_up_credentials(void *ctx, const struct tmail_account *account) {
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

static bool job_may(void *ctx, uint64_t *until_ms) {
    bool may = atomic_load(&((struct job *)ctx)->may);
    *until_ms = may ? UINT64_MAX : 0;
    return may;
}

static void job_run(void *arg) {
    struct job *j = arg;
    tmail_fetch_run(j->f, j->stop);
}

static void job_begins(struct job *j, const struct lang_line *line, const struct tmail_fetch_servers *servers) {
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
static bool job_stops(struct job *j) {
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
static bool job_ends(struct job *j) {
    bool stopped = job_stops(j);
    return tmail_fetch_wait(20'000) && stopped;
}

static void a_moment(uint64_t ms) {
    struct retry_stop *pause = retry_stop_new();
    (void)retry_pause(pause, ms);
    retry_stop_free(pause);
}

// Said before the whole test's time is over, or its log wouldn't tell what never came.
static void still_waits(int tries, const char *what, int line) {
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

static void on(uint32_t pc, const struct lang_call *call, const void *in, void *out) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct error err;
    pcs_must(tmail_line_ask(&s.line, call, A, in, out, &err), &err);
}

// The message's row; its uid is 0 when there is none.
static struct tmail_rec_message row(uint32_t pc, const char *folder, uint32_t uid) {
    struct tmail_rec_header_answer got = {};
    on(pc, &tmail_rec_header_call,
       &(struct tmail_rec_header_ask){.account = STR(ME), .folder = str_from(folder), .uid = uid}, &got);
    return got.found && got.message != nullptr ? *got.message : (struct tmail_rec_message){};
}

// The message whole, as a PC opens it; empty when it isn't here.
static str whole(uint32_t pc, const char *folder, uint32_t uid) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct buf raw;
    buf_init(&raw, A);
    bool found = false;
    struct tmail_err err;
    pcs_well(tmail_store_body(&s, STR(ME), str_from(folder), uid, &raw, &found, &err), &err);
    return found ? buf_str(&raw) : STR("");
}

static size_t archive_len(uint32_t pc) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct tmail_messages list = {};
    struct tmail_err err;
    pcs_well(tmail_store_messages(&s, STR(ME), STR(TMAIL_ARCHIVE_FOLDER), 100, &list, alloc_heap(), &err), &err);
    size_t n = list.len;
    tmail_messages_drop(&list);
    return n;
}

static str letter(uint32_t n, const char *more) {
    struct buf raw;
    buf_init(&raw, A);
    buf_format(&raw,
               "From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nMessage-ID: <letter-%u@example.org>\r\n"
               "Date: Tue, 01 Dec 2026 08:%02u:00 +0000\r\nSubject: Letter %u\r\n%s\r\nThe boat is at pier %u.\r\n",
               n, n % 60, n, more, n);
    return buf_str(&raw);
}

static struct lang_trio *pcs_begin(uint64_t seed) {
    alloc_arena_init(&kept, alloc_heap());
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    struct lang_trio *t = lang_trio_new(seed, &tmail_rec_records_tables, true);
    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_up(&pcs[i], t, i);
    }
    lang_trio_lead(t, 0);
    return t;
}

static void pcs_end(struct lang_trio *t) {
    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_drop(&pcs[i]);
    }
    lang_trio_drop(t);
    alloc_arena_finish(&kept);
    (void)sqlite3_shutdown();
}

// ---- what is asked

static uint32_t asks(uint32_t pc, struct tmail_rec_asked r) {
    r.account = STR(ME);
    r.at = r.at != 0 ? r.at : platform_unix_ms() / 1000;
    r.pc = pc == 0 ? STR("one") : STR("two");
    r.who = STR("you");
    struct tmail_rec_ask_answer got = {};
    on(pc, &tmail_rec_ask_call, &(struct tmail_rec_ask_ask){.asked = &r}, &got);
    return got.id;
}

// A message's text put under a new id, for one that is sent or put in a folder.
static uint32_t asks_with(uint32_t pc, struct tmail_rec_asked r, str raw) {
    struct tmail_rec_next_uid_answer got = {};
    on(pc, &tmail_rec_next_uid_call, &(struct tmail_rec_next_uid_ask){STR(ME), STR(TMAIL_ASKED_FOLDER)}, &got);
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct tmail_err err;
    pcs_well(tmail_store_keep_body(&s, STR(ME), STR(TMAIL_ASKED_FOLDER), got.uid, raw, &err), &err);
    r.id = got.uid;
    return asks(pc, r);
}

// What is still asked under id, as a PC sees it: its state is empty once it is made.
static struct tmail_rec_asked asked(uint32_t pc, uint32_t id) {
    struct tmail_rec_asks_answer got = {};
    on(pc, &tmail_rec_asks_call, &(struct tmail_rec_asks_ask){.account = STR(ME)}, &got);
    for (size_t i = 0; i < got.asked.len; i++) {
        if (got.asked.items[i].id == id) {
            return got.asked.items[i];
        }
    }
    return (struct tmail_rec_asked){};
}

static bool made(uint32_t pc, uint32_t id) { return asked(pc, id).state.len == 0; }

static struct lang_u32s one_uid(uint32_t uid) {
    uint32_t *to = ALLOC(A, uint32_t, 1);
    *to = uid;
    return (struct lang_u32s){to, 1};
}

static uint32_t to_send(int64_t ago, const char *state, const char *id) {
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

static struct tmail_rec_account account_there(uint32_t pc) {
    struct tmail_rec_accounts_answer got = {};
    on(pc, &tmail_rec_accounts_call, &(struct tmail_rec_accounts_ask){}, &got);
    return got.accounts.len == 1 ? got.accounts.items[0] : (struct tmail_rec_account){};
}

static str account_state(uint32_t pc) { return account_there(pc).state; }

// ---- a letter is there, once

TEST(a_letter_is_kept_once_whichever_pc_fetches_and_stays_when_the_server_has_it_no_more) {
    struct lang_trio *t = pcs_begin(83);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    for (uint32_t n = 1; n <= 3; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, ""));
    }
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 1).kept_as != 0 && row(1, "INBOX", 2).kept_as != 0 && row(1, "INBOX", 3).kept_as != 0);
    const uint32_t third = row(1, "INBOX", 3).kept_as;

    // Moved; and refused, it is where it was.
    struct tmail_rec_asked move = {
        .kind = STR("move"), .folder = STR("INBOX"), .uidvalidity = 100, .uids = one_uid(1), .to = STR("Boat")};
    uint32_t id = asks(1, move);
    COMES(made(1, id) && row(1, "Boat", 1).uid == 1);
    CHECK(row(1, "INBOX", 1).uid == 0 && servers_count(s, "Boat") == 1 && servers_count(s, "INBOX") == 2);
    atomic_store(&s->refuses, true);
    move.uids = one_uid(2);
    id = asks(0, move);
    COMES(str_eq(asked(0, id).state, STR("failed")) && row(0, "INBOX", 2).uid == 2);
    CHECK_EQ(servers_count(s, "INBOX"), 2U);
    atomic_store(&s->refuses, false);
    CHECK(job_ends(&jobs[0]));

    // The other PC's turn, and one has gone from the server meanwhile.
    platform_mutex_lock(&s->mu);
    servers_take(s, &s->folders[0], 1);
    platform_mutex_unlock(&s->mu);
    (void)servers_deliver(s, "INBOX", letter(4, ""));
    job_begins(&jobs[1], &lines[1], &servers);
    COMES(row(0, "INBOX", 4).kept_as != 0 && row(0, "INBOX", 3).uid == 0);
    CHECK(str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, third), letter(3, "")));
    CHECK_EQ(archive_len(0), 4U);
    CHECK(job_ends(&jobs[1]));
    servers_free(s);
    pcs_end(t);
}

// As it is to be while the cluster's tuimail has the mail and sending is still ix's: the job fetches nothing.
TEST(a_letter_that_may_have_been_sent_is_never_sent_again) {
    struct lang_trio *t = pcs_begin(97);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    job_asked_alone = true;
    job_begins(&jobs[0], &line, &servers);
    const uint32_t sent = to_send(0, "waiting", "boat-1@example.org");
    COMES(made(1, sent) && servers_count(s, "Sent") == 1);
    // The connection lost as the server took it: he is told, and its text is there.
    atomic_store(&s->cuts, true);
    const uint32_t cut = to_send(0, "waiting", "boat-2@example.org");
    COMES(str_eq(asked(0, cut).state, STR("failed")));
    CHECK(servers_has(asked(0, cut).why, "may have been sent"));
    atomic_store(&s->cuts, false);
    CHECK(job_ends(&jobs[0]));
    // One that a job had begun as it ended is looked for in Sent.
    const uint32_t begun = to_send(0, "begun", "boat-1@example.org");
    job_begins(&jobs[0], &line, &servers);
    COMES(made(1, begun));
    CHECK(job_ends(&jobs[0]));
    job_asked_alone = false;
    CHECK_EQ(atomic_load(&s->taken), 2);
    CHECK_EQ(servers_count(s, "Sent"), 1U);
    CHECK(str_eq(asked(1, cut).state, STR("failed")) && servers_has(whole(1, TMAIL_ASKED_FOLDER, cut), "boat-2"));
    CHECK_EQ(atomic_load(&s->bodies) + atomic_load(&s->idles), 0);
    servers_free(s);
    pcs_end(t);
}

// ---- what Claude may do

// The place that has the mail, here a PC's database: how often it was asked, and how often to change mail.
struct service {
    struct lang_line to;
    atomic_uint asked, changes;
};

STATUS static enum status service_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in,
                                       void *out, const struct lang_asking *how, bool *stale, struct error *err) {
    struct service *s = backend;
    atomic_fetch_add(&s->asked, 1);
    if (str_eq(call->name, tmail_rec_ask_call.name) || str_eq(call->name, tmail_rec_set_asked_call.name) ||
        str_eq(call->name, tmail_rec_add_change_call.name) || str_eq(call->name, tmail_rec_edit_changes_call.name)) {
        atomic_fetch_add(&s->changes, 1);
    }
    return lang_line_ask(&s->to, call, a, in, out, how, stale, err);
}

// Claude asks for a star on letter uid; the reply is the asker's.
static struct tmail_agent_reply *claude_stars(struct tmail_app *w, uint32_t uid) {
    struct buf id, json;
    buf_init(&id, A);
    buf_init(&json, A);
    tmail_agent_handle(STR(ME), STR("INBOX"), 100, uid, &id);
    buf_format(&json, "{\"ids\":[\"%.*s\"],\"starred\":true}", (int)id.len, id.ptr);
    struct tmail_app_event e = {};
    tmail_app_event_init(&e, tmail_app_agent);
    buf_init(&e.request.client, alloc_heap());
    buf_put(&e.request.client, STR("Claude"));
    struct error err;
    pcs_must(tmail_agent_args_read(tmail_agent_star, buf_str(&json), &e.request.call, alloc_heap(), &err), &err);
    struct tmail_agent_reply *reply = tmail_agent_reply_new();
    e.reply = reply;
    tmail_app_on_agent_event(w, &e);
    if (e.reply != nullptr) { // not taken: it wasn't let in
        tmail_agent_reply_unref(e.reply);
        tmail_agent_request_drop(&e.request);
    }
    return reply;
}

// Whether it was answered, and with a yes; the reply let go.
static bool answered(struct tmail_agent_reply *reply, bool *ok) {
    struct buf text;
    buf_init(&text, A);
    *ok = false;
    const bool is = tmail_agent_reply_answered(reply, ok, &text);
    tmail_agent_reply_unref(reply);
    return is;
}

TEST(what_claude_may_not_do_in_the_mail_never_reaches_the_place_that_has_it) {
    struct lang_trio *t = pcs_begin(101);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    (void)servers_deliver(s, "INBOX", letter(2, ""));
    job_begins(&jobs[0], &line, &servers);
    COMES(row(0, "INBOX", 1).uid == 1 && row(0, "INBOX", 2).uid == 2);

    struct service service = {.to = line};
    struct tmail_store store = {
        .line = tmail_split_line((struct lang_line){.here = service_here, .backend = &service}, line)};
    struct tmail_accounts accounts = {0};
    struct error err;
    pcs_must(made_up_accounts(&ports, &accounts, &err), &err);
    struct tmail_settings settings;
    tmail_settings_init(&settings, alloc_heap());
    settings.agents = true;
    settings.confirm_agents = true;
    settings.agent_changes_per_hour = 1;
    struct tmail_app *w = ALLOC_ZEROED(alloc_heap(), struct tmail_app, 1);
    const str dir = buf_str(&pcs[0].dir);
    tmail_app_init(w, alloc_heap(), &store, &settings, accounts.items, 1, false, &dir, false);
    tmail_accounts_drop(&accounts);
    tmail_app_listen_for_agents(w);
    CHECK(tmail_app_agents_allowed(w));

    // Turned off: nothing is asked there at all.
    bool ok = false;
    w->settings.agents = false;
    uint32_t before = atomic_load(&service.asked);
    CHECK(before > 0); // the window's list is from there
    CHECK(answered(claude_stars(w, 1), &ok) && !ok);
    CHECK_EQ(atomic_load(&service.asked), before);
    w->settings.agents = true;

    // To be asked about: no change before his answer, none after a no, and one after a yes.
    struct tmail_agent_reply *reply = claude_stars(w, 1);
    CHECK_EQ(w->agent_asks.len, 1U);
    CHECK_EQ(atomic_load(&service.changes), 0U);
    tmail_app_agent_answer(w, w->agent_asks.items[0].id, false);
    CHECK(answered(reply, &ok) && !ok);
    CHECK(atomic_load(&service.changes) == 0 && !row(0, "INBOX", 1).flagged);
    reply = claude_stars(w, 1);
    CHECK_EQ(w->agent_asks.len, 1U);
    tmail_app_agent_answer(w, w->agent_asks.items[0].id, true);
    CHECK(answered(reply, &ok) && ok);
    CHECK(atomic_load(&service.changes) > 0 && row(0, "INBOX", 1).flagged);

    // The hour's most is spent: no more, asked about or not.
    w->settings.confirm_agents = false;
    before = atomic_load(&service.changes);
    CHECK(answered(claude_stars(w, 2), &ok) && !ok);
    CHECK(atomic_load(&service.changes) == before && !row(0, "INBOX", 2).flagged);

    tmail_app_drop(w);
    ALLOC_DROP(alloc_heap(), w, 1);
    CHECK(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
}

// ---- its end, and its being off

// A home that never answers: the ask waits as long as it may.
STATUS static enum status carry_never(void *ctx, str ask, struct retry_stop *stop, struct buf *answer,
                                      struct error *err) {
    (void)ask, (void)answer;
    atomic_fetch_add((atomic_int *)ctx, 1);
    while (stop != nullptr && retry_pause(stop, 60'000)) {
    }
    error_set(err, "made up: no PC answers");
    return status_failed;
}

TEST(the_job_ends_within_its_second_with_servers_or_a_home_that_never_answer) {
    struct lang_trio *t = pcs_begin(97);
    // A server that takes a connection and never says a word: a listener nobody accepts on.
    struct platform_tcp_listener silent;
    struct made_up ports = {};
    bool in_use = false;
    struct error err;
    pcs_must(platform_tcp_listen(0, &silent, &ports.imap_port, &in_use, &err), &err);
    ports.smtp_port = ports.imap_port;
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    job_begins(&jobs[0], &line, &servers);
    a_moment(200);
    EXPECT(job_ends(&jobs[0]));
    platform_tcp_listener_stop(&silent);
    platform_tcp_listener_close(&silent);

    struct servers *s = servers_new();
    ports = (struct made_up){s->imap_port, s->smtp_port};
    atomic_int asked_of = 0;
    const struct lang_line away = lang_line_to((struct lang_carrier){.carry = carry_never, .ctx = &asked_of});
    job_begins(&jobs[0], &away, &servers);
    COMES(atomic_load(&asked_of) > 0 && atomic_load(&s->logins) > 0);
    EXPECT(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
}

// As src/here.c has it in an ix that fetches no mail: what an ix that did left waiting is never made by itself later.
TEST(without_servers_nothing_waits_for_a_later_job_to_make) {
    struct lang_trio *t = pcs_begin(151);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    (void)servers_deliver(s, "INBOX", letter(2, ""));
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 1).uid == 1 && row(1, "INBOX", 2).uid == 2);
    CHECK(job_ends(&jobs[0]));
    const uint32_t letter_to_go = to_send(0, "waiting", "boat-1@example.org");
    struct tmail_store second = pcs_store(&pcs[1]);
    struct tmail_err why;
    const uint32_t two = 2;
    struct tmail_u32s noted = {0};
    pcs_well(tmail_store_add_pending_deletes(&second, STR(ME), STR("INBOX"), 100, &two, 1, &noted, alloc_heap(), &why),
             &why);
    tmail_u32s_drop(&noted);
    struct tmail_rec_asked other = {.account = STR("new@example.org"), .kind = STR("check")}; // the job never met it
    struct tmail_rec_ask_answer other_id = {};
    on(0, &tmail_rec_ask_call, &(struct tmail_rec_ask_ask){.asked = &other}, &other_id);
    // One such job was cut off after it had said so, and before it was through what waits.
    struct tmail_rec_account there = account_there(0);
    there.state = STR("off");
    there.why = STR("cut off");
    on(0, &tmail_rec_set_account_call, &(struct tmail_rec_set_account_ask){.account = &there},
       &(struct tmail_rec_set_account_answer){});

    job_begins(&jobs[1], &lines[1], nullptr);
    COMES(str_eq(account_state(0), STR("off")) && str_eq(asked(0, letter_to_go).state, STR("failed")));
    struct tmail_rec_asks_answer left = {};
    COMES((left = (struct tmail_rec_asks_answer){},
           on(0, &tmail_rec_asks_call, &(struct tmail_rec_asks_ask){.to_make = true}, &left),
           left.deletes.len == 0 && left.asked.len == 0));
    CHECK(servers_has(whole(0, TMAIL_ASKED_FOLDER, letter_to_go), "boat-1")); // its text is kept
    // And nothing more is taken.
    struct tmail_rec_asked star = {
        .account = STR(ME), .kind = STR("flagged"), .folder = STR("INBOX"), .uids = one_uid(1), .on = true};
    struct tmail_rec_ask_answer got = {};
    on(0, &tmail_rec_ask_call, &(struct tmail_rec_ask_ask){.asked = &star}, &got);
    CHECK(got.refused.len > 0 && !row(0, "INBOX", 1).flagged);
    star.account = STR("new@example.org"); // the job never met it
    got = (struct tmail_rec_ask_answer){};
    on(0, &tmail_rec_ask_call, &(struct tmail_rec_ask_ask){.asked = &star}, &got);
    CHECK(got.refused.len > 0);
    CHECK(tmail_store_add_pending_deletes(&second, STR(ME), STR("INBOX"), 100, &two, 1, &noted, alloc_heap(), &why) !=
          status_ok);
    CHECK(job_ends(&jobs[1]));

    // The one not deleted is listed again, though the server has nothing new.
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 2).uid == 2 && str_eq(account_state(1), STR("online")));
    (void)servers_deliver(s, "INBOX", letter(3, ""));
    COMES(row(1, "INBOX", 3).uid == 3);
    CHECK(job_ends(&jobs[0]));
    CHECK_EQ(atomic_load(&s->taken), 0);
    CHECK_EQ(servers_count(s, "INBOX"), 3U);
    servers_free(s);
    pcs_end(t);
}
