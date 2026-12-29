// The mail fetched once for the house (backend plan 5.7, src/fetch.h): the job on two PCs, one at a time, at made-up
// mail servers on 127.0.0.1 (servers.h), with the backend of three of pcs.h. Each message comes once, whichever PC runs
// the job; the archive's numbers hold with what the cluster's session kept loaded before the job and after; what is
// asked on the PC that doesn't run it is made on the servers by the one that does; a refusal says why; a message that
// may have been sent is never sent again; and the job ends within its second whatever it waits for. The windows of two
// PCs (app.h) show the same mail, and each what is done on the other. Given no servers, it does nothing.
#include <house_backend_pc.h>
#include <platform/test_waited.h>
#include <sqlite3.h>
#include <test_harness.h>

#include "../src/app.h"
#include "../src/bring.h"
#include "../src/fetch.h"
#include "archived.h"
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
static uint64_t job_again_ms = 100; // after a failure
static bool job_asked_alone;        // the job fetches nothing
static uint64_t job_day_most;       // what may come in a day; 0: as in the house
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
        .paces = {.again_ms = job_again_ms,
                  .again_most_ms = 4 * job_again_ms,
                  .accounts_ms = 100,
                  .look_s = 2,
                  .first = 2,
                  .day_most = job_day_most}});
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

#define SESSION_KEPT ((int64_t)1546509999)

// Letter n as the cluster's session kept it, under its number, seen in folder.
static struct archived_letter session_kept(uint32_t number, uint32_t n, const char *folder) {
    struct buf id;
    buf_init(&id, A);
    buf_format(&id, "letter-%u@example.org", n);
    struct tmail_rec_message m = {.account = STR(ME),
                                  .uid = number,
                                  .date = 1546509600,
                                  .message_id = buf_str(&id),
                                  .subject = STR("Letter"),
                                  .kept_at = SESSION_KEPT};
    *(struct tmail_rec_archived_place *)lang_list_push(A, &tmail_rec_archived_place_desc, &m.archived) =
        (struct tmail_rec_archived_place){
            .folder = str_from(folder), .uidvalidity = 100, .uid = n, .seen_at = SESSION_KEPT};
    return (struct archived_letter){.m = m, .raw = letter(n, "")};
}

// What it kept brought in as a birth's load does; how many records were put.
static size_t session_loaded(uint32_t pc, const struct archived_letter *letters, size_t n) {
    struct buf born;
    buf_init(&born, A);
    platform_path_join(&born, buf_str(&pcs[pc].dir), STR("born"));
    archived_files(buf_str(&born), letters, n);
    struct tmail_store s = pcs_store(&pcs[pc]);
    size_t put = 0;
    struct error err;
    pcs_must(tmail_born_over(&s.line, buf_str(&born), &put, &err), &err);
    return put;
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

// ---- the mail

TEST(each_message_comes_once_whichever_pc_fetches_and_the_archives_numbers_hold) {
    struct lang_trio *t = pcs_begin(83);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    for (uint32_t n = 1; n <= 3; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, ""));
    }
    (void)servers_deliver(s, "INBOX", letter(4, "List-Unsubscribe: <https://example.org/off>\r\n"));
    // The session kept the first, and that much was loaded before the job began.
    CHECK_EQ(session_loaded(0, (struct archived_letter[]){session_kept(7, 1, "INBOX")}, 1), 2U);

    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 1).kept_as == 7);
    COMES(row(1, "INBOX", 2).kept_as != 0 && row(1, "INBOX", 3).kept_as != 0);
    const uint32_t second = row(1, "INBOX", 2).kept_as, third = row(1, "INBOX", 3).kept_as;
    CHECK(second >= TMAIL_ARCHIVE_FIRST && third >= TMAIL_ARCHIVE_FIRST && second != third);
    CHECK(str_eq(whole(1, TMAIL_ARCHIVE_FOLDER, second), letter(2, "")));
    struct tmail_rec_message first = row(1, TMAIL_ARCHIVE_FOLDER, 7);
    CHECK(first.archived.len == 1 && str_eq(first.archived.items[0].folder, STR("INBOX")) &&
          first.archived.items[0].uid == 1);
    // Bulk mail is in its folder, and not in the archive (TMAIL_ARCHIVE_BULK).
    COMES(row(1, "INBOX", 4).passed == TMAIL_PASSED_BULK);
    CHECK_EQ(atomic_load(&s->bodies), 2);
    // New mail, told at once.
    COMES(atomic_load(&s->idles) > 0);
    CHECK_EQ(servers_deliver(s, "INBOX", letter(5, "")), 5U);
    COMES(row(1, "INBOX", 5).kept_as != 0);

    // The job moves. While nobody fetches, one is read elsewhere, one deleted and one comes.
    CHECK(job_ends(&jobs[0]));
    platform_mutex_lock(&s->mu);
    s->folders[0].mail[1].seen = true;
    servers_take(s, &s->folders[0], 2);
    platform_mutex_unlock(&s->mu);
    CHECK_EQ(servers_deliver(s, "INBOX", letter(6, "")), 6U);
    job_begins(&jobs[1], &lines[1], &servers);
    COMES(row(0, "INBOX", 6).kept_as != 0);
    COMES(row(0, "INBOX", 2).seen && row(0, "INBOX", 3).uid == 0);
    // What is gone from the server stays in the archive, which says when it went.
    const struct tmail_rec_message gone = row(0, TMAIL_ARCHIVE_FOLDER, third);
    CHECK(gone.archived.len == 1 && gone.archived.items[0].gone_at != 0 &&
          str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, third), letter(3, "")));
    // Each header and each body was fetched once, by one PC or the other.
    CHECK_EQ(atomic_load(&s->headers), 6);
    CHECK_EQ(atomic_load(&s->bodies), 4);
    CHECK_EQ(archive_len(0), 5U);
    // A start with nothing new since compares no folder again, on whichever PC: the server is asked for each one's numbers.
    CHECK(job_ends(&jobs[1]));
    const int selects = atomic_load(&s->selects), flags = atomic_load(&s->flags);
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(atomic_load(&s->selects) > selects + (int)SERVERS_FOLDERS); // and the inbox's wait
    CHECK(job_ends(&jobs[0]));
    CHECK_EQ(atomic_load(&s->flags), flags);
    job_begins(&jobs[1], &lines[1], &servers);

    // All the session kept, loaded with the job running: what is new under its own numbers, and what ix has by then
    // once, under ix's, with where the session saw it.
    const struct archived_letter all[] = {session_kept(7, 1, "INBOX"), session_kept(8, 9, "Old"),
                                          session_kept(9, 2, "Old"), session_kept(10, 3, "INBOX")};
    CHECK_EQ(session_loaded(1, all, 4), 2U);
    CHECK_EQ(archive_len(0), 6U);
    CHECK(row(0, TMAIL_ARCHIVE_FOLDER, 9).uid == 0 && row(0, TMAIL_ARCHIVE_FOLDER, 10).uid == 0);
    const struct tmail_rec_message two = row(0, TMAIL_ARCHIVE_FOLDER, second);
    CHECK(two.kept_at == SESSION_KEPT && two.archived.len == 2 && str_eq(two.archived.items[0].folder, STR("Old")) &&
          str_eq(two.archived.items[1].folder, STR("INBOX")));
    const struct tmail_rec_message three = row(0, TMAIL_ARCHIVE_FOLDER, third);
    CHECK(three.archived.len == 1 && three.archived.items[0].seen_at == SESSION_KEPT &&
          three.archived.items[0].gone_at != 0);
    // One of them the job was downloading meanwhile is that one too, wherever it put its parts.
    struct tmail_rec_message nine = {.account = STR(ME),
                                           .folder = STR("INBOX"),
                                           .uid = 70,
                                           .message_id = STR("letter-9@example.org"),
                                           .size = (uint32_t)letter(9, "").len};
    struct tmail_rec_body body = {.raw = letter(9, ""), .size = nine.size};
    struct tmail_rec_archived of = {.body = &body};
    on(0, &tmail_rec_keep_archived_call,
       &(struct tmail_rec_keep_archived_ask){.account = STR(ME),
                                             .number = TMAIL_ARCHIVE_FIRST + 99,
                                             .message = &nine,
                                             .uidvalidity = 100,
                                             .at = SESSION_KEPT + 1,
                                             .archived = &of},
       &(struct tmail_rec_keep_archived_answer){});
    CHECK(archive_len(0) == 6 && row(0, TMAIL_ARCHIVE_FOLDER, 8).archived.len == 2);
    CHECK_EQ(session_loaded(0, all, 4), 0U); // again: nothing
    CHECK_EQ(row(0, "INBOX", 2).kept_as, second);
    CHECK(str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, second), letter(2, "")) &&
          str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, 8), letter(9, "")));
    // One it kept, met on the server only now, is that one.
    (void)servers_deliver(s, "INBOX", letter(9, ""));
    COMES(row(0, "INBOX", 7).kept_as == 8);
    CHECK_EQ(atomic_load(&s->bodies), 4);
    // One the server won't give keeps none of the others from coming.
    atomic_store(&s->withheld, 8);
    (void)servers_deliver(s, "INBOX", letter(12, ""));
    (void)servers_deliver(s, "INBOX", letter(13, ""));
    COMES(row(0, "INBOX", 9).kept_as != 0);
    CHECK_EQ(row(0, "INBOX", 8).uid, 0U);
    atomic_store(&s->withheld, 0);
    // A server that only estimates the sizes: what both have is in the archive once all the same, whichever came first.
    atomic_store(&s->estimates, 7);
    const struct archived_letter ten = session_kept(11, 10, "Old"), eleven = session_kept(12, 11, "Old");
    CHECK_EQ(session_loaded(1, &ten, 1), 2U);
    (void)servers_deliver(s, "INBOX", letter(10, ""));
    (void)servers_deliver(s, "INBOX", letter(11, ""));
    COMES(row(0, "INBOX", 10).kept_as == 11 && row(0, "INBOX", 11).kept_as >= TMAIL_ARCHIVE_FIRST);
    COMES(row(0, "INBOX", 8).kept_as != 0); // given now
    CHECK_EQ(session_loaded(0, &eleven, 1), 0U);
    CHECK_EQ(archive_len(0), 10U);
    CHECK(job_ends(&jobs[1]));

    servers_free(s);
    pcs_end(t);
}

// A letter without a Message-ID, of len bytes about, as the archive has it under its number since kept_at.
static struct archived_letter nameless(uint32_t number, size_t len, int64_t kept_at, const char *more) {
    struct buf raw;
    buf_init(&raw, A);
    buf_format(&raw,
               "From: Old Radio <radio@example.org>\r\nTo: you@example.org\r\nDate: Thu, 23 Feb 2006 20:16:%02zu +0000\r\n"
               "Subject: No name\r\n%s\r\n",
               len % 60, more);
    while (raw.len < len) {
        buf_put(&raw, STR("The boat has no name either.\r\n"));
    }
    struct tmail_rec_message m = {
        .account = STR(ME), .uid = number, .date = 1140725760 + (int64_t)(len % 60), .kept_at = kept_at};
    return (struct archived_letter){.m = m, .raw = buf_str(&raw)};
}

// What the session kept, met on the server in two folders and once more in one of them.
TEST(letters_the_archive_has_are_placed_there_many_at_once_and_none_comes_again) {
    enum : uint32_t { MANY = 120, TWICE = 5 };
    struct lang_trio *t = pcs_begin(139);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    struct archived_letter kept_letters[MANY];
    for (uint32_t n = 1; n <= MANY; n++) {
        kept_letters[n - 1] = session_kept(n, n, "INBOX");
        CHECK_EQ(servers_deliver(s, "INBOX", letter(n, "")), n);
        CHECK_EQ(servers_deliver(s, "Boat", letter(n, "")), n);
    }
    CHECK_EQ(servers_deliver(s, "Boat", letter(TWICE, "")), MANY + 1);
    (void)servers_deliver(s, "Boat", letter(MANY + 1, "")); // new to it
    CHECK_EQ(session_loaded(0, kept_letters, MANY), 2U * MANY);
    // Four without a Message-ID, known by their bytes: as ix kept them on its first day, the first in a record and the second
    // in parts, one not the same as the first to the byte, and the first again, of another day.
    enum : uint32_t { OLD = 201, OWN = TMAIL_ARCHIVE_FIRST + 40 };
    const size_t big = 2 * (size_t)TMAIL_BODY_PART + 7;
    const int64_t first_day = 1'798'185'600 + 45'000;
    const struct archived_letter own[] = {
        nameless(OWN, 300, first_day, ""), nameless(OWN + 1, big, first_day, ""),
        nameless(OWN + 2, 300, first_day, "X-Other: 1\r\n"), nameless(OWN + 3, 300, SESSION_KEPT, "")};
    CHECK_EQ(session_loaded(0, own, 4), 4U * 2U + 3U);
    for (uint32_t i = 0; i < 2; i++) {
        CHECK_EQ(servers_deliver(s, "INBOX", own[i].raw), MANY + 1 + i);
        CHECK_EQ(servers_deliver(s, "Boat", own[i].raw), MANY + 3 + i);
    }
    job_begins(&jobs[0], &line, &servers);
    COMES(row(1, "Boat", 1).kept_as == 1 && row(1, "Boat", MANY + 2).kept_as >= TMAIL_ARCHIVE_FIRST);
    for (uint32_t n = 1; n <= MANY; n++) {
        CHECK_EQ(row(1, "INBOX", n).kept_as, n);
        CHECK_EQ(row(1, "Boat", n).kept_as, n);
        const struct tmail_rec_message r = row(1, TMAIL_ARCHIVE_FOLDER, n);
        CHECK(r.kept_at == SESSION_KEPT && r.archived.items[0].seen_at == SESSION_KEPT);
        CHECK_EQ(r.archived.len, n == TWICE ? 3U : 2U);
    }
    CHECK_EQ(row(1, "Boat", MANY + 1).kept_as, TWICE);
    COMES(row(1, "INBOX", MANY + 2).kept_as != 0 && row(1, "INBOX", MANY + 1).kept_as != 0);
    CHECK_EQ(atomic_load(&s->bodies), 5);
    CHECK(job_ends(&jobs[0]));
    // The archive had both before: the first day's go, where they were seen goes to the archive's own, and no byte is lost.
    const struct archived_letter old[] = {nameless(OLD, 300, SESSION_KEPT, ""), nameless(OLD + 1, big, SESSION_KEPT, "")};
    CHECK_EQ(session_loaded(0, old, 2), 2U * 2U + 3U);
    job_begins(&jobs[0], &line, &servers);
    COMES(row(1, TMAIL_ARCHIVE_FOLDER, OWN).uid == 0 && row(1, TMAIL_ARCHIVE_FOLDER, OWN + 1).uid == 0);
    for (uint32_t i = 0; i < 2; i++) {
        CHECK(row(1, "INBOX", MANY + 1 + i).kept_as == OLD + i && row(1, "Boat", MANY + 3 + i).kept_as == OLD + i);
        CHECK_EQ(row(1, TMAIL_ARCHIVE_FOLDER, OLD + i).archived.len, 2U);
        CHECK(str_eq(whole(1, TMAIL_ARCHIVE_FOLDER, OLD + i), own[i].raw));
        CHECK_EQ(whole(1, TMAIL_ARCHIVE_FOLDER, OWN + i).len, 0U);
        CHECK(str_eq(whole(1, TMAIL_ARCHIVE_FOLDER, OWN + 2 + i), own[2 + i].raw));
    }
    CHECK_EQ(atomic_load(&s->bodies), 5);
    CHECK(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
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

TEST(what_is_asked_on_one_pc_is_made_by_the_one_that_fetches) {
    struct lang_trio *t = pcs_begin(89);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    s->folders[2].name = "My drafts";
    for (uint32_t n = 1; n <= 5; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, n == 5 ? "Precedence: bulk\r\n" : ""));
    }
    (void)servers_deliver(s, "Boat", letter(3, "")); // which it moves to: as All Mail, it has it already
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 1).kept_as != 0 && row(1, "INBOX", 5).passed != 0);
    const str inbox = STR("INBOX");

    // A star, shown on both at once; a tag; and a bulk message opened, which the archive left out.
    uint32_t id =
        asks(1, (struct tmail_rec_asked){
                    .kind = STR("flagged"), .folder = inbox, .uidvalidity = 100, .uids = one_uid(1), .on = true});
    CHECK(row(0, "INBOX", 1).flagged && row(1, "INBOX", 1).flagged);
    COMES(made(1, id));
    CHECK(servers_look(s, "INBOX", 1).flagged);
    id = asks(1, (struct tmail_rec_asked){.kind = STR("tag"),
                                          .folder = inbox,
                                          .uidvalidity = 100,
                                          .uids = one_uid(2),
                                          .tag = STR("boat"),
                                          .on = true});
    COMES(made(1, id));
    CHECK(servers_look(s, "INBOX", 2).tags.len > 0 && str_eq(row(0, "INBOX", 2).tags, STR("boat")));
    id =
        asks(1, (struct tmail_rec_asked){.kind = STR("body"), .folder = inbox, .uidvalidity = 100, .uids = one_uid(5)});
    COMES(made(1, id));
    CHECK(str_eq(whole(1, "INBOX", 5), letter(5, "Precedence: bulk\r\n")));

    // Moved, and back.
    id = asks(1, (struct tmail_rec_asked){
                     .kind = STR("move"), .folder = inbox, .uidvalidity = 100, .uids = one_uid(3), .to = STR("Boat")});
    COMES(made(1, id) && row(1, "Boat", 1).uid == 1);
    CHECK(row(1, "INBOX", 3).uid == 0 && servers_count(s, "Boat") == 1);
    struct tmail_rec_asked_moved moved = {.message_id = STR("letter-3@example.org"),
                                          .size = (uint32_t)letter(3, "").len};
    id = asks(1, (struct tmail_rec_asked){.kind = STR("move back"),
                                          .folder = STR("Boat"),
                                          .uidvalidity = 104,
                                          .to = inbox,
                                          .floor = 2, // its UIDNEXT as they were moved there
                                          .moved = {&moved, 1}});
    COMES(made(1, id) && row(1, "INBOX", 6).uid == 6);
    CHECK_EQ(servers_count(s, "Boat"), 0U);
    // The one message in the archive all along.
    CHECK_EQ(archive_len(1), 4U);

    // Sent once, without its Bcc, its copy put in Sent, and what it answers marked so.
    str to[] = {STR("ann@example.org"), STR("bo@example.org")};
    struct tmail_rec_asked send = {.kind = STR("send"),
                                   .folder = inbox,
                                   .uidvalidity = 100,
                                   .uids = one_uid(2),
                                   .to = STR("Sent"),
                                   .from = STR(ME),
                                   .recipients = {to, 2},
                                   .message_id = STR("letter-20@example.org")};
    str text = letter(20, "Bcc: bo@example.org\r\n");
    id = asks_with(1, send, text);
    COMES(made(1, id) && servers_count(s, "Sent") == 1);
    CHECK_EQ(atomic_load(&s->taken), 1);
    CHECK(str_eq(buf_str(&s->sent), letter(20, "")));
    const struct servers_mail copy = servers_look(s, "Sent", 1);
    CHECK(str_eq(buf_str(&copy.raw), text));
    COMES(servers_look(s, "INBOX", 2).answered);

    // Deleted for good while no PC fetches: made once one does.
    CHECK(job_ends(&jobs[0]));
    struct tmail_store second = pcs_store(&pcs[1]);
    struct tmail_err err;
    const uint32_t four = 4;
    struct tmail_u32s noted = {0};
    pcs_well(tmail_store_add_pending_deletes(&second, STR(ME), inbox, 100, &four, 1, &noted, alloc_heap(), &err), &err);
    CHECK_EQ(noted.len, 1U);
    tmail_u32s_drop(&noted);
    pcs_well(tmail_store_remove(&second, STR(ME), inbox, &four, 1, &err), &err);
    a_moment(300);
    CHECK_EQ(servers_look(s, "INBOX", 4).uid, 4U);
    job_begins(&jobs[1], &lines[1], &servers);
    COMES(servers_look(s, "INBOX", 4).uid == 0);

    // Refused: it says why, and the message is where it was, on the PC that asked too.
    atomic_store(&s->refuses, true);
    id = asks(0, (struct tmail_rec_asked){
                     .kind = STR("move"), .folder = inbox, .uidvalidity = 100, .uids = one_uid(1), .to = STR("Boat")});
    COMES(str_eq(asked(0, id).state, STR("failed")));
    CHECK(servers_has(asked(0, id).why, "read-only today"));
    COMES(row(0, "INBOX", 1).uid == 1); // as the folder is compared whole, right after
    atomic_store(&s->refuses, false);

    // The connection lost as the server took it: it may have gone. It is never sent again, by this PC or the next; he
    // is told so, and its text is there to send.
    atomic_store(&s->cuts, true);
    send.at = (platform_unix_ms() / 1000) - 7200; // written offline long ago: it is looked for since it was begun
    send.message_id = STR("letter-21@example.org");
    id = asks_with(0, send, letter(21, ""));
    COMES(str_eq(asked(0, id).state, STR("failed")));
    CHECK(servers_has(asked(0, id).why, "may have been sent"));
    atomic_store(&s->cuts, false);
    CHECK(job_ends(&jobs[1]));
    // Begun as its job ended, and the server took it: its copy says so, in the folder that the server has for those sent.
    send.state = STR("begun");
    send.to = STR("");
    send.message_id = STR("letter-20@example.org");
    const uint32_t begun = asks_with(0, send, letter(20, ""));
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(made(0, begun));
    CHECK_EQ(atomic_load(&s->taken), 2);
    CHECK(str_eq(asked(1, id).state, STR("failed")));
    CHECK(str_eq(whole(1, TMAIL_ASKED_FOLDER, id), letter(21, "")));
    CHECK_EQ(servers_count(s, "Sent"), 1U);
    // A draft whose folder the one asking doesn't know: the server's own for drafts.
    id = asks_with(1,
                   (struct tmail_rec_asked){
                       .kind = STR("append"), .draft = true, .message_id = STR("letter-22@example.org")},
                   letter(22, ""));
    COMES(made(1, id));
    CHECK_EQ(servers_count(s, "My drafts"), 1U);
    CHECK(job_ends(&jobs[0]));

    servers_free(s);
    pcs_end(t);
}

// As it is to be while the cluster's tuimail has the mail and sending is still ix's.
TEST(a_job_that_fetches_nothing_still_sends_a_letter_once_and_puts_its_copy_in_sent) {
    struct lang_trio *t = pcs_begin(97);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    str to[] = {STR("ann@example.org")};
    struct tmail_rec_asked send = {.kind = STR("send"),
                                   .folder = STR("INBOX"),
                                   .uidvalidity = 100,
                                   .uids = one_uid(1),
                                   .to = STR("Sent"),
                                   .from = STR(ME),
                                   .recipients = {to, 1},
                                   .message_id = STR("letter-20@example.org")};
    job_asked_alone = true;
    job_begins(&jobs[0], &line, &servers);
    const uint32_t id = asks_with(1, send, letter(20, ""));
    COMES(made(1, id) && servers_count(s, "Sent") == 1);
    COMES(servers_look(s, "INBOX", 1).answered);
    // One a job had begun is looked for in Sent, and not sent again.
    CHECK(job_ends(&jobs[0]));
    send.state = STR("begun");
    const uint32_t begun = asks_with(1, send, letter(20, ""));
    job_begins(&jobs[0], &line, &servers);
    COMES(made(1, begun));
    CHECK(job_ends(&jobs[0]));
    job_asked_alone = false;
    CHECK_EQ(atomic_load(&s->taken), 1);
    CHECK_EQ(servers_count(s, "Sent"), 1U);
    CHECK_EQ(atomic_load(&s->bodies) + atomic_load(&s->idles), 0);
    CHECK_EQ(row(1, "INBOX", 1).uid, 0U);
    servers_free(s);
    pcs_end(t);
}

// ---- the windows

// A PC's tuimail, with the made-up account, told of changes by the database.
static void window_begins(struct tmail_app *w, uint32_t pc, struct made_up *ports) {
    struct tmail_accounts accounts = {0};
    struct error err;
    pcs_must(made_up_accounts(ports, &accounts, &err), &err);
    struct tmail_store store = pcs_store(&pcs[pc]);
    struct tmail_settings settings;
    tmail_settings_init(&settings, alloc_heap());
    tmail_app_init(w, alloc_heap(), &store, &settings, accounts.items, 1, false, nullptr, false);
    tmail_accounts_drop(&accounts);
    tmail_app_follow(w);
}

static void windows_turn(struct tmail_app w[2]) {
    for (size_t i = 0; i < 2; i++) {
        while (tmail_app_wait_event(&w[i], 5)) {
        }
    }
}

// Waits up to 30 s for x, the windows w at work.
#define SHOWS(x)                                                                                                       \
    do {                                                                                                               \
        for (int tries_ = 0; tries_ < 1500 && !(x); tries_++) {                                                        \
            still_waits(tries_, #x, __LINE__);                                                                         \
            windows_turn(w);                                                                                           \
            a_moment(10);                                                                                              \
        }                                                                                                              \
        CHECK(x);                                                                                                      \
    } while (0)

static const struct tmail_item *shown(const struct tmail_app *w, uint32_t uid) {
    for (size_t i = 0; i < w->items.len; i++) {
        if (w->items.items[i].message.uid == uid) {
            return &w->items.items[i];
        }
    }
    return nullptr;
}

static bool says(const struct tmail_app *w, const char *text) {
    return w->has_status && servers_has(buf_str(&w->status.text), text);
}

static void press(struct tmail_app *w, struct tui_key_code key) { tmail_app_on_key(w, tui_key_new(key, 0)); }

TEST(two_windows_show_the_same_mail_and_what_is_done_in_one_holds_in_the_other) {
    struct lang_trio *t = pcs_begin(103);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    for (uint32_t n = 1; n <= 4; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, ""));
    }
    struct tmail_app w[2];
    window_begins(&w[0], 0, &ports);
    window_begins(&w[1], 1, &ports);
    job_begins(&jobs[0], &lines[0], &servers);
    SHOWS(w[0].items.len == 4 && w[1].items.len == 4 && shown(&w[1], 1) != nullptr);
    SHOWS(w[0].accounts.items[0].state.kind == tmail_state_online &&
          w[1].accounts.items[0].state.kind == tmail_state_online);

    // A star in the first, seen in the second and on the server.
    const struct tmail_key one = {.account = 0, .folder = w[0].items.items[0].message.folder, .uid = 1};
    CHECK(tmail_app_set_flag(&w[0], &one, 1, tmail_flag_flagged, true) && shown(&w[0], 1)->message.flags.flagged);
    SHOWS(shown(&w[1], 1)->message.flags.flagged && servers_look(s, "INBOX", 1).flagged);
    SHOWS(w[0].accounts.items[0].waiting == 0);
    // New mail, in both.
    (void)servers_deliver(s, "INBOX", letter(5, ""));
    SHOWS(shown(&w[0], 5) != nullptr && shown(&w[1], 5) != nullptr);

    // Deleted for good in the second while no PC fetches: gone from both, and from the server once one does.
    CHECK(job_ends(&jobs[0]));
    const uint32_t two = 2;
    CHECK(tmail_app_delete_forever(&w[1], 0, STR("INBOX"), 100, &two, 1));
    SHOWS(shown(&w[0], 2) == nullptr && shown(&w[1], 2) == nullptr);
    SHOWS(w[1].accounts.items[0].waiting == 1);
    CHECK_EQ(servers_look(s, "INBOX", 2).uid, 2U);
    job_begins(&jobs[1], &lines[1], &servers);
    SHOWS(servers_look(s, "INBOX", 2).uid == 0 && w[0].accounts.items[0].waiting == 0);

    // Refused: both say why, and the message is back in the list.
    atomic_store(&s->refuses, true);
    const uint32_t three = 3;
    tmail_app_move_messages(&w[0], 0, STR("INBOX"), &three, 1, STR("Boat"));
    CHECK(shown(&w[0], 3) == nullptr);
    SHOWS(tmail_app_not_done(&w[0]) == 1 && tmail_app_not_done(&w[1]) == 1);
    CHECK(says(&w[0], "Not moved to Boat, 1 message in Inbox") && says(&w[0], "read-only today"));
    CHECK(says(&w[1], "read-only today"));
    SHOWS(shown(&w[0], 3) != nullptr && shown(&w[1], 3) != nullptr);
    atomic_store(&s->refuses, false);
    // Taken off the list in one, off in both.
    tmail_app_pick_not_done(&w[1]);
    CHECK(w[1].picker != nullptr && w[1].picker->items.len == 1);
    press(&w[1], tui_char('d'));
    SHOWS(tmail_app_not_done(&w[0]) == 0 && tmail_app_not_done(&w[1]) == 0);

    // The connection lost as the server took a message: it may have gone, both say. Its text is opened in the second,
    // and sent again by him alone.
    str to[] = {STR("ann@example.org")};
    atomic_store(&s->cuts, true);
    (void)asks_with(0,
                    (struct tmail_rec_asked){.at = (platform_unix_ms() / 1000) - 120, // it is looked for no longer
                                             .kind = STR("send"),
                                             .to = STR("Sent"),
                                             .from = STR(ME),
                                             .recipients = {to, 1},
                                             .message_id = STR("letter-30@example.org")},
                    STR("From: you@example.org\r\nTo: ann@example.org\r\nMessage-ID: <letter-30@example.org>\r\n"
                        "Subject: The boat\r\n\r\nIt is at pier 30.\r\n"));
    SHOWS(says(&w[0], "may have been sent") && says(&w[1], "may have been sent"));
    atomic_store(&s->cuts, false);
    CHECK_EQ(atomic_load(&s->taken), 1);
    tmail_app_pick_not_done(&w[1]);
    CHECK(w[1].picker != nullptr);
    press(&w[1], tui_key_code(tui_key_enter));
    SHOWS(w[1].composer != nullptr);
    CHECK(w[1].composer->again.has);
    tmail_app_send_message(&w[1], false, 0);
    if (w[1].confirm != nullptr) {
        w[1].confirm_at = 0;
        press(&w[1], tui_char('y'));
    }
    SHOWS(w[1].composer == nullptr && atomic_load(&s->taken) == 2);
    SHOWS(tmail_app_not_done(&w[0]) == 0 && tmail_app_not_done(&w[1]) == 0);
    SHOWS(servers_count(s, "Sent") == 1);
    platform_mutex_lock(&s->mu);
    CHECK(servers_has(buf_str(&s->sent), "It is at pier 30."));
    platform_mutex_unlock(&s->mu);

    tmail_app_drop(&w[0]);
    tmail_app_drop(&w[1]);
    CHECK(job_ends(&jobs[1]));
    servers_free(s);
    pcs_end(t);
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

// Sent, starred while no PC fetches: both wait in the database, not in the window, so a tuimail that ends keeps them. He
// sees what is still to be sent and takes it back, its text kept; one a server may have can't be; and a sending server
// that can't be reached is waited for however long, never given up.
TEST(what_is_sent_offline_waits_is_seen_and_is_taken_back) {
    struct lang_trio *t = pcs_begin(131);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(0, "INBOX", 1).uid == 1);
    CHECK(job_ends(&jobs[0]));

    struct tmail_app w[2];
    window_begins(&w[0], 0, &ports);
    window_begins(&w[1], 1, &ports);
    SHOWS(shown(&w[0], 1) != nullptr);
    const struct tmail_key one = {.account = 0, .folder = w[0].items.items[0].message.folder, .uid = 1};
    CHECK(tmail_app_set_flag(&w[0], &one, 1, tmail_flag_flagged, true));
    uint32_t id = to_send(0, "waiting", "boat-1@example.org");
    SHOWS(tmail_app_to_go(&w[0]) == 1 && tmail_app_to_go(&w[1]) == 1 && w[0].accounts.items[0].waiting == 2);
    // The window ends with nothing said, as in a crash; the next has both.
    tmail_app_drop(&w[0]);
    window_begins(&w[0], 0, &ports);
    SHOWS(tmail_app_to_go(&w[0]) == 1 && w[0].accounts.items[0].waiting == 2);
    CHECK(shown(&w[0], 1) != nullptr && shown(&w[0], 1)->message.flags.flagged);

    // Taken back: its text opened, and still listed until it is sent again.
    tmail_app_pick_not_done(&w[0]);
    CHECK(w[0].picker != nullptr && w[0].picker->items.len == 1);
    CHECK(servers_has(buf_str(&w[0].picker->items.items[0]), "To be sent, to ann@example.org"));
    press(&w[0], tui_key_code(tui_key_enter));
    SHOWS(w[0].composer != nullptr && tmail_app_to_go(&w[1]) == 0 && tmail_app_not_done(&w[1]) == 1);
    CHECK(str_eq(asked(0, id).state, STR("failed")) && servers_has(whole(0, TMAIL_ASKED_FOLDER, id), "boat-1"));
    // One a server is being given stays.
    uint32_t begun = to_send(0, "begun", "boat-2@example.org");
    struct tmail_store first = pcs_store(&pcs[0]);
    struct tmail_rec_set_asked_answer got = {};
    struct error err;
    const struct tmail_rec_set_asked_ask back = {
        .account = STR(ME), .id = begun, .taken_back = true, .why = STR("taken back")};
    CHECK(tmail_line_ask(&first.line, &tmail_rec_set_asked_call, A, &back, &got, &err) != status_ok);
    // And one taken back isn't begun by a PC that had it from before.
    on(1, &tmail_rec_set_asked_call,
       &(struct tmail_rec_set_asked_ask){.account = STR(ME), .id = id, .state = STR("begun")}, &got);
    CHECK(got.gone && str_eq(asked(0, id).state, STR("failed")));
    // Nor is one that another PC has begun.
    on(1, &tmail_rec_set_asked_call,
       &(struct tmail_rec_set_asked_ask){.account = STR(ME), .id = begun, .state = STR("begun")}, &got);
    CHECK(got.gone && str_eq(asked(0, begun).state, STR("begun")));
    on(0, &tmail_rec_set_asked_call,
       &(struct tmail_rec_set_asked_ask){.account = STR(ME), .id = begun, .given_up = true}, &got);

    // Sent hours ago, and the sending server still away: it waits, with why. Reached, it goes; the one taken back doesn't.
    uint32_t late = to_send(7200, "waiting", "boat-3@example.org");
    ports.smtp_port = 9; // nothing is there
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(asked(0, late).why.len > 0);
    CHECK(str_eq(asked(0, late).state, STR("waiting")));
    SHOWS(servers_look(s, "INBOX", 1).flagged);
    CHECK(job_ends(&jobs[0]));
    CHECK_EQ(atomic_load(&s->taken), 0);
    ports.smtp_port = s->smtp_port;
    atomic_store(&s->later, true);
    job_begins(&jobs[1], &lines[1], &servers);
    COMES(servers_has(asked(0, late).why, "try again later"));
    CHECK(str_eq(asked(0, late).state, STR("waiting")));
    atomic_store(&s->later, false);
    SHOWS(made(0, late) && servers_count(s, "Sent") == 1);
    CHECK_EQ(atomic_load(&s->taken), 1);
    CHECK(str_eq(asked(0, id).state, STR("failed")));

    // Its PC is updated as a letter is being given: the server hasn't its end, so has nothing, and the next job sends it.
    atomic_store(&s->stands, true);
    const int texts = atomic_load(&s->texts);
    const uint32_t cut = to_send(0, "waiting", "boat-4@example.org");
    COMES(atomic_load(&s->texts) > texts);
    CHECK(job_ends(&jobs[1]));
    CHECK(str_eq(asked(0, cut).state, STR("waiting")));
    atomic_store(&s->stands, false);
    job_begins(&jobs[0], &lines[0], &servers);
    SHOWS(made(0, cut) && servers_count(s, "Sent") == 2);
    CHECK_EQ(atomic_load(&s->taken), 2);

    tmail_app_drop(&w[0]);
    tmail_app_drop(&w[1]);
    CHECK(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
}

// ---- a file

// UTF-16, as Windows PowerShell writes a list of files; and a form feed in plain words.
TEST(a_text_file_goes_and_comes_as_it_is) {
    alloc_arena_init(&kept, alloc_heap());
    static const str files[] = {STR("\xFF\xFEh\0i\0\r\0\n\0"), STR("one page of plain words\fand another\r\n")};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        const struct tmail_mw_leaf leaf = {
            .content_type = STR("text/plain"), .body = files[i], .filename = STR("list.txt"), .attachment = true};
        struct buf raw;
        buf_init(&raw, A);
        tmail_mw_mixed(STR("made-up"), &leaf, 1, &raw);
        for (size_t k = 0; k < raw.len; k++) {
            unsigned char c = (unsigned char)raw.ptr[k];
            CHECK((c >= 32 && c < 127) || c == '\t' || c == '\r' || c == '\n');
        }
        struct buf name, data;
        buf_init(&name, A);
        buf_init(&data, A);
        CHECK(tmail_attachment(buf_str(&raw), 0, &name, &data) && str_eq(buf_str(&data), files[i]));
    }
    // From another's program, in the letters of its own country.
    struct buf name, data;
    buf_init(&name, A);
    buf_init(&data, A);
    CHECK(tmail_attachment(STR("Subject: a table\r\nContent-Type: text/csv; charset=windows-1252\r\n"
                               "Content-Disposition: attachment; filename=a.csv\r\n\r\ncaf\xE9;1\r\n"),
                           0, &name, &data));
    CHECK(str_eq(buf_str(&data), STR("caf\xE9;1\r\n")));
    alloc_arena_finish(&kept);
}

// ---- a search on the server, and a list told once

static void windows_go_on(struct tmail_app w[2]) {
    tmail_app_on_tick(&w[0]);
    tmail_app_on_tick(&w[1]);
}

TEST(a_search_looks_through_whole_messages_on_the_server_and_holds_nothing_up) {
    struct lang_trio *t = pcs_begin(107);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    for (uint32_t n = 1; n <= 4; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, n == 2 ? "X-Cargo: herring\r\n" : n == 3 ? "X-Cargo: smör\r\n" : ""));
    }
    struct tmail_app w[2];
    window_begins(&w[0], 0, &ports);
    window_begins(&w[1], 1, &ports);
    // Asked while no PC fetches: it waits, and says why.
    struct tmail_app_place inbox = {.account = 0};
    buf_init(&inbox.folder, alloc_heap());
    buf_put(&inbox.folder, STR("INBOX"));
    tmail_app_open_place(&w[1], &inbox);
    tmail_app_run_search(&w[1], STR("herring"));
    SHOWS((windows_go_on(w), says(&w[1], "once a PC fetches the mail: none does now")));
    CHECK(w[1].items.len == 0 && w[1].accounts.items[0].waiting == 0);

    // The server takes its time: new mail comes, and a star is made, all the same.
    atomic_store(&s->holds, true);
    job_begins(&jobs[0], &lines[0], &servers);
    SHOWS(atomic_load(&s->searches) == 1 && w[0].items.len == 4);
    (void)servers_deliver(s, "INBOX", letter(5, ""));
    SHOWS(shown(&w[0], 5) != nullptr);
    const struct tmail_key five = {.account = 0, .folder = w[0].items.items[0].message.folder, .uid = 5};
    CHECK(tmail_app_set_flag(&w[0], &five, 1, tmail_flag_flagged, true));
    SHOWS(servers_look(s, "INBOX", 5).flagged);
    CHECK(w[1].accounts.items[0].searching.state == tmail_searching_asked && w[1].items.len == 0);
    atomic_store(&s->holds, false);
    SHOWS(says(&w[1], "The server found 1 message in Inbox"));
    CHECK(w[1].items.len == 1 && shown(&w[1], 2) != nullptr);

    // Let go of before the server answers: nothing of it is left, and nothing is shown.
    atomic_store(&s->holds, true);
    tmail_app_run_search(&w[1], STR("pier"));
    SHOWS(atomic_load(&s->searches) == 2);
    press(&w[1], tui_key_code(tui_key_esc));
    CHECK(!w[1].has_search && w[1].accounts.items[0].searching.state == tmail_searching_none);
    atomic_store(&s->holds, false);
    struct tmail_rec_asks_answer left = {};
    SHOWS((on(0, &tmail_rec_asks_call, &(struct tmail_rec_asks_ask){}, &left), left.asked.len == 0));
    SHOWS(w[1].items.len == 5);

    // Words past ASCII, and one after them.
    tmail_app_run_search(&w[1], STR("smör pier"));
    SHOWS(w[1].accounts.items[0].searching.state == tmail_searching_found); // the line said is still the first search's until then
    CHECK(says(&w[1], "The server found 1 message in Inbox"));
    CHECK(w[1].items.len == 1 && shown(&w[1], 3) != nullptr);

    tmail_app_drop(&w[0]);
    tmail_app_drop(&w[1]);
    CHECK(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
}

#define LIST STR("https://lists.example.org/off?who=1")

static bool clicks(struct tmail_app *w, str link) {
    struct buf why;
    buf_init(&why, A);
    return tmail_app_click(w, 0, STR("INBOX"), 1, link, 0, 0, &why);
}

TEST(a_lists_link_is_the_whole_of_what_its_brackets_hold) {
    alloc_arena_init(&kept, alloc_heap());
    struct tmail_unsubscribe u;
    tmail_unsubscribe_of(STR("List-Unsubscribe: (off) <mailto:off@example.org?subject=1,2>,\r\n"
                             " <https://example.org/(off)?who=1,2\r\n &list=3>\r\n\r\n"),
                         &u, A);
    CHECK(str_eq(buf_str(&u.mailto), STR("mailto:off@example.org?subject=1,2")));
    CHECK(str_eq(buf_str(&u.https), STR("https://example.org/(off)?who=1,2&list=3")));
    alloc_arena_finish(&kept);
}

TEST(a_list_is_told_once_to_unsubscribe_him) {
    struct lang_trio *t = pcs_begin(109);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    job_lists.port = s->list_port;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    struct tmail_app w[2];
    window_begins(&w[0], 0, &ports);
    window_begins(&w[1], 1, &ports);
    // Asked in both while no PC fetches: once, when one does, and both hear it.
    CHECK(clicks(&w[1], LIST) && clicks(&w[0], LIST));
    SHOWS(w[0].accounts.items[0].waiting == 1 && w[1].accounts.items[0].waiting == 1);
    CHECK_EQ(atomic_load(&s->clicks), 0);
    job_begins(&jobs[0], &lines[0], &servers);
    SHOWS(says(&w[0], "Unsubscribed with one click") && says(&w[1], "Unsubscribed with one click"));
    CHECK_EQ(atomic_load(&s->clicks), 1);
    platform_mutex_lock(&s->mu);
    EXPECT_STR_EQ(buf_str(&s->clicked),
                  STR("POST /off?who=1 HTTP/1.1\nHost: lists.example.org\nUser-Agent: tuimail\nAccept: */*\n"
                      "Content-Type: application/x-www-form-urlencoded\nContent-Length: 26\nConnection: close\n\n"
                      "List-Unsubscribe=One-Click"));
    platform_mutex_unlock(&s->mu);

    // A redirect isn't followed; and while it is listed the list isn't asked again.
    atomic_store(&s->list_says, 302);
    CHECK(clicks(&w[1], LIST));
    SHOWS(says(&w[1], "Not unsubscribed at lists.example.org") && says(&w[1], "isn't followed"));
    SHOWS(tmail_app_not_done(&w[0]) == 1);
    CHECK(!clicks(&w[0], LIST) && says(&w[0], "asked before"));
    CHECK_EQ(atomic_load(&s->clicks), 2);

    // The connection lost once it was told, or its job ended then: it may have been, and it is never told again, by
    // this PC or the next.
    atomic_store(&s->list_says, 0);
    CHECK(clicks(&w[1], STR("https://lists.example.org/off?who=2")));
    SHOWS(says(&w[1], "The list may have been told") && atomic_load(&s->clicks) == 3);
    atomic_store(&s->list_says, 200);
    CHECK(job_ends(&jobs[0]));
    const uint32_t begun = asks(0, (struct tmail_rec_asked){.kind = STR("unsubscribe"),
                                                            .link = STR("https://lists.example.org/off?who=3"),
                                                            .state = STR("begun")});
    job_begins(&jobs[1], &lines[1], &servers);
    COMES(str_eq(asked(0, begun).state, STR("failed")) && servers_has(asked(0, begun).why, "may have been told"));

    // The link is somebody else's words: none of the house's, a PC's, or without TLS is asked.
    static const char *const never[] = {"https://192.168.1.5/off",
                                        "https://127.0.0.1/off",
                                        "https://nas.home.romaine.life/off",
                                        "https://upstairspc/off",
                                        "https://box.tail1.ts.net/off",
                                        "http://lists.example.org/off",
                                        "https://lists.example.org:8443/off",
                                        "https://me@lists.example.org/off",
                                        "https://localhost/off",
                                        "https://[::1]/off"};
    for (size_t i = 0; i < sizeof never / sizeof never[0]; i++) {
        const uint32_t id = asks(0, (struct tmail_rec_asked){.kind = STR("unsubscribe"), .link = str_from(never[i])});
        COMES(str_eq(asked(0, id).state, STR("failed")) && servers_has(asked(0, id).why, "isn't one tuimail asks"));
    }
    CHECK_EQ(atomic_load(&s->clicks), 3);

    tmail_app_drop(&w[0]);
    tmail_app_drop(&w[1]);
    CHECK(job_ends(&jobs[1]));
    servers_free(s);
    pcs_end(t);
}

TEST(a_lists_site_is_asked_at_the_internets_addresses_alone) {
    static const char *const no[] = {"10.1.2.3",
                                     "172.16.0.1",
                                     "172.31.255.255",
                                     "192.168.1.1",
                                     "127.0.0.1",
                                     "0.0.0.0",
                                     "169.254.1.1",
                                     "100.64.0.1",
                                     "100.127.9.9",
                                     "224.0.0.1",
                                     "255.255.255.255",
                                     "198.18.0.1",
                                     "::1",
                                     "8.8.8",
                                     "8.8.8.8.8",
                                     "8.8.8.300",
                                     ""};
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) {
        EXPECT(!tmail_public_ipv4(str_from(no[i])));
    }
    static const char *const yes[] = {"8.8.8.8",     "172.15.0.1",  "172.32.0.1",
                                      "100.128.0.1", "192.167.1.1", "223.255.255.1"};
    for (size_t i = 0; i < sizeof yes / sizeof yes[0]; i++) {
        EXPECT(tmail_public_ipv4(str_from(yes[i])));
    }
}

// ---- signed in again

static struct tmail_credentials *signs_in; // the account's, for the test to give it its password

static struct tmail_credentials *no_credentials(void *ctx, const struct tmail_account *account) {
    (void)ctx;
    signs_in = tmail_credentials_new(account, false);
    return tmail_credentials_ref(signs_in);
}

static struct tmail_rec_account account_there(uint32_t pc) {
    struct tmail_rec_accounts_answer got = {};
    on(pc, &tmail_rec_accounts_call, &(struct tmail_rec_accounts_ask){}, &got);
    return got.accounts.len == 1 ? got.accounts.items[0] : (struct tmail_rec_account){};
}

static str account_state(uint32_t pc) { return account_there(pc).state; }

TEST(an_account_that_needs_him_is_asked_again_once_he_has_signed_in) {
    struct lang_trio *t = pcs_begin(101);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = no_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    job_again_ms = 600'000; // it would look by itself much later
    job_begins(&jobs[0], &line, &servers);
    COMES(str_eq(account_state(1), STR("sign in")));
    tmail_credentials_set(signs_in, STR("made up"));
    (void)asks(1, (struct tmail_rec_asked){.kind = STR("check")});
    COMES(row(1, "INBOX", 1).uid == 1 && str_eq(account_state(1), STR("online")));
    CHECK(job_ends(&jobs[0]));
    tmail_credentials_unref(signs_in);
    job_again_ms = 100;
    servers_free(s);
    pcs_end(t);
}

// ---- the day's end of it

static str heavy(uint32_t n) {
    struct buf raw;
    buf_init(&raw, A);
    buf_put(&raw, letter(n, ""));
    for (size_t i = 0; i < 10'000; i++) {
        buf_put(&raw, STR("The boat is at the pier, and all day long.\r\n"));
    }
    return buf_str(&raw);
}

// Google shuts an account that had too much in a day, everywhere: what came is counted over the PCs, and stops it first.
TEST(what_came_in_a_day_is_counted_whichever_pc_fetches_and_stops_all_but_what_he_asks) {
    struct lang_trio *t = pcs_begin(149);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line lines[] = {pcs_store(&pcs[0]).line, pcs_store(&pcs[1]).line};
    for (uint32_t n = 1; n <= 2; n++) {
        (void)servers_deliver(s, "INBOX", heavy(n));
    }
    const str bulk = letter(3, "Precedence: bulk\r\n");
    (void)servers_deliver(s, "INBOX", bulk);
    job_day_most = 2 * heavy(1).len;
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(1, "INBOX", 1).kept_as != 0 && row(1, "INBOX", 2).kept_as != 0);
    COMES(str_eq(account_state(1), STR("offline")) && servers_has(account_there(1).why, "New mail comes again at "));
    CHECK(job_ends(&jobs[0]));
    (void)servers_deliver(s, "INBOX", letter(4, ""));
    // Opened as a job begins, which has yet to ask for the folders.
    const uint32_t open = asks(0, (struct tmail_rec_asked){
                                      .kind = STR("body"), .folder = STR("INBOX"), .uidvalidity = 100, .uids = one_uid(3)});
    job_begins(&jobs[1], &lines[1], &servers);
    const uint32_t id = asks(0, (struct tmail_rec_asked){.kind = STR("flagged"),
                                                         .folder = STR("INBOX"),
                                                         .uidvalidity = 100,
                                                         .uids = one_uid(1),
                                                         .on = true});
    COMES(made(0, id) && servers_look(s, "INBOX", 1).flagged);
    COMES(made(0, open) && str_eq(whole(0, "INBOX", 3), bulk));
    COMES(str_eq(account_state(0), STR("offline")));
    CHECK_EQ(row(0, "INBOX", 4).uid, 0U);
    CHECK(job_ends(&jobs[1]));
    // With more to come by, as on the next day.
    job_day_most = 0;
    job_begins(&jobs[0], &lines[0], &servers);
    COMES(row(0, "INBOX", 4).kept_as != 0 && str_eq(account_state(0), STR("online")));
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
    a_moment(500);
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
