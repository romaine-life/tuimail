// No mail is lost and nothing hangs as it is fetched (src/fetch.h): a letter is kept once, whichever PC fetches, and stays when
// the server has it no more; one that is moved, or refused, is where it was or where it went; and the job ends within its
// second whatever it waits for.
#include "fetching.h"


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
