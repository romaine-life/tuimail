// A letter that may have been sent is never sent again (src/fetch_asked.c), and one that waits isn't sent by a later job once
// the mail is off.
#include "fetching.h"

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

    CHECK_EQ(atomic_load(&s->taken), 0);
    CHECK_EQ(servers_count(s, "INBOX"), 2U);
    servers_free(s);
    pcs_end(t);
}
