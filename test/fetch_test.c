// The mail fetched once for the house (backend plan 5.7, src/fetch.h): the job on two PCs, one at a time, at made-up
// mail servers on 127.0.0.1 (servers.h), with the backend of three of pcs.h. Each message comes once, whichever PC runs
// the job; the archive's numbers hold with what the cluster's session kept loaded before the job and after; what is
// asked on the PC that doesn't run it is made on the servers by the one that does; a refusal says why; a message that
// may have been sent is never sent again; and the job ends within its second whatever it waits for. As ix has it, it is
// off.
#include <house_backend_pc.h>
#include <platform/test_waited.h>
#include <sqlite3.h>
#include <test_harness.h>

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
    j->f = tmail_fetch_new(&(struct tmail_fetch_options){.servers = servers,
                                                         .line = &j->line,
                                                         .may = job_may,
                                                         .may_ctx = j,
                                                         .paces = {.again_ms = job_again_ms,
                                                                   .again_most_ms = 4 * job_again_ms,
                                                                   .first = 2}});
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

// Waits up to 30 s for x.
#define COMES(x)                                                                                                       \
    do {                                                                                                               \
        for (int tries_ = 0; tries_ < 1500 && !(x); tries_++) {                                                        \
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

// raw as the cluster's session kept it, under its number, brought in as a birth's load does.
static bool session_kept(uint32_t pc, uint32_t number, uint32_t n) {
    struct tmail_store s = pcs_store(&pcs[pc]);
    struct buf id;
    buf_init(&id, A);
    buf_format(&id, "letter-%u@example.org", n);
    const struct tmail_rec_message m = {
        .account = STR(ME), .uid = number, .date = 1546509600, .message_id = buf_str(&id), .subject = STR("Letter")};
    return archived_bring(&s, m, letter(n, ""));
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
    CHECK(session_kept(0, 7, 1));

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

    // The rest of what the session kept, loaded with the job running: its own numbers, and ix's as they were.
    CHECK(session_kept(0, 8, 9) && session_kept(1, 9, 2));
    CHECK_EQ(row(0, "INBOX", 2).kept_as, second);
    CHECK(str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, second), letter(2, "")) &&
          str_eq(whole(0, TMAIL_ARCHIVE_FOLDER, 8), letter(9, "")));
    // One it kept, met on the server only now, is that one.
    (void)servers_deliver(s, "INBOX", letter(9, ""));
    COMES(row(0, "INBOX", 7).kept_as == 8);
    CHECK_EQ(atomic_load(&s->bodies), 4);
    CHECK(job_ends(&jobs[1]));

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
    CHECK(row(1, "INBOX", 3).uid == 0);
    struct tmail_rec_asked_moved moved = {.message_id = STR("letter-3@example.org"),
                                          .size = (uint32_t)letter(3, "").len};
    id = asks(1, (struct tmail_rec_asked){.kind = STR("move back"),
                                          .folder = STR("Boat"),
                                          .uidvalidity = 104,
                                          .to = inbox,
                                          .floor = 1,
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
    CHECK_EQ(row(0, "INBOX", 1).uid, 1U);
    atomic_store(&s->refuses, false);

    // The connection lost as the server took it: it may have gone. It is never sent again, by this PC or the next; he
    // is told so, and its text is there to send.
    atomic_store(&s->cuts, true);
    send.at = (platform_unix_ms() / 1000) - 120; // the time it is looked for in Sent is over
    send.message_id = STR("letter-21@example.org");
    id = asks_with(0, send, letter(21, ""));
    COMES(str_eq(asked(0, id).state, STR("failed")));
    CHECK(servers_has(asked(0, id).why, "may have been sent"));
    atomic_store(&s->cuts, false);
    CHECK(job_ends(&jobs[1]));
    job_begins(&jobs[0], &lines[0], &servers);
    // Begun as its job ended, and the server took it: its copy says so.
    send.state = STR("begun");
    send.message_id = STR("letter-20@example.org");
    const uint32_t begun = asks_with(0, send, letter(20, ""));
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

// ---- a search on the server

TEST(words_past_ascii_are_looked_for_as_imap_allows) {
    struct lang_trio *t = pcs_begin(107);
    struct servers *s = servers_new();
    for (uint32_t n = 1; n <= 4; n++) {
        (void)servers_deliver(s, "INBOX", letter(n, n == 3 ? "X-Cargo: smör\r\n" : ""));
    }
    const struct tmail_endpoint e = {
        .host = STR("127.0.0.1"), .port = s->imap_port, .security = tmail_security_none};
    struct tmail_imap im;
    struct tmail_err err;
    pcs_well(tmail_imap_connect(&e, STR(ME), STR("made up"), tmail_auth_password, &im, &err), &err);
    struct tmail_imap_selected in;
    pcs_well(tmail_imap_select(&im, STR("INBOX"), &in, &err), &err);
    struct buf criteria;
    buf_init(&criteria, A);
    // One such word, and one after it; then the connection still in step.
    CHECK(tmail_imap_search_criteria(STR("smör pier"), &criteria));
    struct tmail_u32s found = {.a = A};
    pcs_well(tmail_imap_search(&im, buf_str(&criteria), &found, &err), &err);
    CHECK(found.len == 1 && found.items[0] == 3);
    pcs_well(tmail_imap_search(&im, STR("ALL"), &found, &err), &err);
    CHECK_EQ(found.len, 4U);
    tmail_imap_selected_drop(&in);
    tmail_imap_logout(&im);
    servers_free(s);
    pcs_end(t);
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

// ---- signed in again

static struct tmail_credentials *signs_in; // the account's, for the test to give it its password

static struct tmail_credentials *no_credentials(void *ctx, const struct tmail_account *account) {
    (void)ctx;
    signs_in = tmail_credentials_new(account, false);
    return tmail_credentials_ref(signs_in);
}

static str account_state(uint32_t pc) {
    struct tmail_rec_accounts_answer got = {};
    on(pc, &tmail_rec_accounts_call, &(struct tmail_rec_accounts_ask){}, &got);
    return got.accounts.len == 1 ? got.accounts.items[0].state : STR("");
}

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
    EXPECT(job_stops(&jobs[0]));
    // Its thread there waits for that server's word still, and does nothing after: the server gone ends it.
    platform_tcp_listener_stop(&silent);
    platform_tcp_listener_close(&silent);
    EXPECT(tmail_fetch_wait(20'000));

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

static const char src_here[] = {
#embed "../src/here.c"
};

TEST(as_ix_runs_it_it_is_given_no_servers_and_does_nothing) {
    const str here = {src_here, sizeof src_here};
    EXPECT(str_find(here, STR(".servers = nullptr,")) < here.len);
    atomic_int asked_of = 0;
    const struct lang_line away = lang_line_to((struct lang_carrier){.carry = carry_never, .ctx = &asked_of});
    job_begins(&jobs[0], &away, nullptr);
    a_moment(200);
    EXPECT(job_ends(&jobs[0]));
    EXPECT_EQ(atomic_load(&asked_of), 0);
}
