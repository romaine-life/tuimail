// imap.rs's tests carried over, against a scripted server (script.h), and the wire the client
// writes and reads in place of async-imap's: tags, quoting, literals, IDLE, APPEND, STARTTLS.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "folder.h"
#include "script.h"

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

static bool ok(enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "imap: %s\n", err->e.text);
    }
    return s == status_ok;
}

// A server that has nothing more to say yet: a read with nothing waiting runs out of time rather
// than ending the connection, until the script is done.
STATUS static enum status quiet_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                                     struct tmail_err *err) {
    struct script *s = self;
    if (script_read(self, buffer, cap, ms, got, err) != status_ok) {
        return status_failed;
    }
    if (*got == 0 && !s->hung_up) {
        tmail_fail(err, TMAIL_CLASS(timeout), "i/o timeout");
        return status_failed;
    }
    return status_ok;
}

static struct tmail_io quiet_io(struct script *s) {
    return (struct tmail_io){.self = s, .read = quiet_read, .write = script_write};
}

// The steps of a login with a password ("me", "pw"), into steps[0..3).
static void login_steps(struct script_step *steps, const char *capabilities) {
    steps[0] = (struct script_step){nullptr, STR("* OK ready\r\n")};
    steps[1] = (struct script_step){"A0001 LOGIN \"me\" \"pw\"", STR("A0001 OK done\r\n")};
    steps[2] = (struct script_step){"A0002 CAPABILITY", str_from(capabilities)};
}

// A session logged in, then answering the n steps after (each command's tag from A0003 on).
static void logged_in(struct script *s, struct script_step *steps, size_t n, struct tmail_imap *im) {
    login_steps(steps, "* CAPABILITY IMAP4rev1 IDLE\r\nA0002 OK done\r\n");
    script_init(s, steps, 3 + n);
    tmail_imap_init(im, quiet_io(s));
    struct tmail_err err;
    CHECK(ok(tmail_imap_greeting(im, STR("127.0.0.1"), &err), &err));
    CHECK(ok(tmail_imap_login(im, STR("127.0.0.1"), STR("me"), STR("pw"), tmail_auth_password, &err), &err));
}

static void a_server_busy_for_now_isnt_a_wrong_password(void) {
    CHECK(tmail_imap_wrong_password(STR("[AUTHENTICATIONFAILED] Invalid credentials")));
    CHECK(tmail_imap_wrong_password(STR("LOGIN failed.")));
    CHECK(!tmail_imap_wrong_password(STR("[UNAVAILABLE] Temporary problem")));
    CHECK(!tmail_imap_wrong_password(STR("[ALERT] Too many simultaneous connections.")));
}

static void a_refusal_quoting_a_folder_stays_on_the_screen(void) {
    struct script_step steps[4];
    steps[3] = (struct script_step){"A0003 SELECT \"Clients/Acme\"",
                                    STR("A0003 NO [NONEXISTENT] private.person doesn't exist\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 1, &im);
    struct tmail_imap_selected selected;
    struct tmail_err err;
    CHECK(tmail_imap_select(&im, STR("Clients/Acme"), &selected, &err) == status_failed);
    CHECK(kept_out(&err, tmail_class_word(tmail_class_server_refused, STR("NONEXISTENT"))));
    CHECK(tmail_imap_said(&err));
    CHECK(str_eq(tmail_err_text(&err), STR("SELECT: no response: [NONEXISTENT] private.person doesn't exist")));
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void a_refused_login_is_its_code_and_not_the_servers_words(void) {
    const struct script_step steps[] = {
        {nullptr, STR("* OK ready\r\n")},
        {"A0001 LOGIN \"me\" \"pw\"", STR("A0001 NO [AUTHENTICATIONFAILED] private.person\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_imap_greeting(&im, STR("127.0.0.1"), &err), &err));
    CHECK(tmail_imap_login(&im, STR("127.0.0.1"), STR("me"), STR("pw"), tmail_auth_password, &err) ==
          status_failed);
    CHECK(kept_out(&err, tmail_class_word(tmail_class_login_refused, STR("AUTHENTICATIONFAILED"))));
    tmail_imap_drop(&im);
    script_drop(&s);

    // A server that can't let anyone in now hasn't refused the password.
    const struct script_step busy[] = {
        {nullptr, STR("* OK ready\r\n")},
        {"A0001 LOGIN \"me\" \"pw\"", STR("A0001 NO [UNAVAILABLE] private.person\r\n")},
    };
    script_init(&s, busy, COUNT(busy));
    tmail_imap_init(&im, script_io(&s));
    CHECK(ok(tmail_imap_greeting(&im, STR("127.0.0.1"), &err), &err));
    CHECK(tmail_imap_login(&im, STR("127.0.0.1"), STR("me"), STR("pw"), tmail_auth_password, &err) ==
          status_failed);
    CHECK(kept_out(&err, tmail_class_word(tmail_class_server_refused, STR("UNAVAILABLE"))));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void a_greeting_that_says_bye_or_never_comes_is_told_apart(void) {
    const struct script_step bye[] = {{nullptr, STR("* BYE too busy\r\n")}};
    struct script s;
    script_init(&s, bye, COUNT(bye));
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_err err;
    CHECK(tmail_imap_greeting(&im, STR("mail.example.org:993"), &err) == status_failed);
    CHECK(str_eq(tmail_err_text(&err), STR("mail.example.org:993 isn't taking connections")));
    tmail_imap_drop(&im);
    script_drop(&s);

    const struct script_step none[] = {{"never", STR("")}};
    script_init(&s, none, COUNT(none));
    tmail_imap_init(&im, quiet_io(&s));
    CHECK(tmail_imap_greeting(&im, STR("mail.example.org:993"), &err) == status_failed);
    CHECK(err.class.kind == tmail_class_timeout);
    CHECK(str_eq(tmail_err_text(&err), STR("mail.example.org:993 didn't greet")));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void logins_are_quoted_and_tags_start_again_after_starttls(void) {
    const struct script_step steps[] = {
        {nullptr, STR("* OK ready\r\n")},
        {"A0001 STARTTLS", STR("A0001 OK begin TLS\r\n* OK injected\r\n")},
        {"A0001 LOGIN \"a\\\"b\\\\c\" \"p w\"", STR("A0001 OK done\r\n")},
        {"A0002 CAPABILITY", STR("* CAPABILITY IMAP4rev1 MOVE UIDPLUS\r\nA0002 OK done\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_imap_greeting(&im, STR("127.0.0.1"), &err), &err));
    CHECK(ok(tmail_imap_starttls(&im, &err), &err));
    // What the server sent along with its answer is dropped with the client.
    tmail_imap_restart(&im, script_io(&s));
    CHECK(ok(tmail_imap_login(&im, STR("127.0.0.1"), STR("a\"b\\c"), STR("p w"), tmail_auth_password, &err), &err));
    CHECK(im.caps.move && im.caps.uidplus && !im.caps.idle);
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void xoauth2_answers_the_challenge_with_the_token_then_nothing(void) {
    // base64("user=me\x01" "auth=Bearer tok\x01\x01")
    const struct script_step steps[] = {
        {nullptr, STR("* OK ready\r\n")},
        {"A0001 AUTHENTICATE XOAUTH2", STR("+ \r\n")},
        {"dXNlcj1tZQFhdXRoPUJlYXJlciB0b2sBAQ==", STR("+ eyJzdGF0dXMiOiI0MDEifQ==\r\n")},
        {"", STR("A0001 NO [AUTHENTICATIONFAILED] private.person\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_imap_greeting(&im, STR("127.0.0.1"), &err), &err));
    CHECK(tmail_imap_login(&im, STR("127.0.0.1"), STR("me"), STR("tok"), tmail_auth_oauth2, &err) == status_failed);
    CHECK(kept_out(&err, tmail_class_word(tmail_class_login_refused, STR("AUTHENTICATIONFAILED"))));
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void a_message_bigger_than_the_cap_is_refused_whatever_size_the_server_gives(void) {
    // No RFC822.SIZE: the size can't be checked beforehand, and the literal is refused unread.
    struct script_step steps[5];
    steps[3] = (struct script_step){"A0003 UID FETCH 1 (UID RFC822.SIZE)", STR("* 1 FETCH (UID 1)\r\nA0003 OK done\r\n")};
    steps[4] = (struct script_step){"A0004 UID FETCH 1 (UID BODY.PEEK[])", STR("* 1 FETCH (UID 1 BODY[] {65011712}\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 2, &im);
    struct buf body;
    buf_init(&body, alloc_heap());
    bool found = false;
    struct tmail_err err;
    CHECK(tmail_imap_body(&im, 1, &body, &found, &err) == status_failed);
    CHECK(!tmail_imap_said(&err) && !found);
    tmail_imap_drop(&im);
    script_drop(&s);

    // A size the server gives over the cap: refused without asking for the message.
    struct script_step sized[4];
    sized[3] = (struct script_step){"A0003 UID FETCH 1 (UID RFC822.SIZE)",
                                    STR("* 1 FETCH (UID 1 RFC822.SIZE 70000000)\r\nA0003 OK done\r\n")};
    logged_in(&s, sized, 1, &im);
    CHECK(tmail_imap_body(&im, 1, &body, &found, &err) == status_failed);
    CHECK(tmail_imap_said(&err) && test_has(tmail_err_text(&err), "too big to download"));
    tmail_imap_drop(&im);
    script_drop(&s);

    // And one that fits comes whole, read in pieces.
    struct script_step fits[5];
    fits[3] = (struct script_step){"A0003 UID FETCH 7 (UID RFC822.SIZE)",
                                   STR("* 3 FETCH (UID 7 RFC822.SIZE 12)\r\nA0003 OK done\r\n")};
    fits[4] = (struct script_step){"A0004 UID FETCH 7 (UID BODY.PEEK[])",
                                   STR("* 3 FETCH (UID 7 BODY[] {12}\r\nhi\r\n{1}\r\n)\"x)\r\nA0004 OK done\r\n")};
    logged_in(&s, fits, 2, &im);
    s.chunk = 3;
    CHECK(ok(tmail_imap_body(&im, 7, &body, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&body), STR("hi\r\n{1}\r\n)\"x")));
    tmail_imap_drop(&im);
    script_drop(&s);
    buf_drop(&body);
}

#define HEADERS_QUERY                                                                                                  \
    " (UID FLAGS RFC822.SIZE INTERNALDATE BODY.PEEK[HEADER.FIELDS (FROM TO CC SUBJECT DATE MESSAGE-ID IN-REPLY-TO "   \
    "REFERENCES CONTENT-TYPE)])"

static void headers_keep_only_what_was_asked_for(void) {
    struct script_step steps[4];
    steps[3] = (struct script_step){
        "A0003 UID FETCH 1:2" HEADERS_QUERY,
        STR("* 1 FETCH (UID 1 FLAGS (\\Seen work) RFC822.SIZE 120 INTERNALDATE \"17-Jul-1996 02:44:25 -0700\" "
            "BODY[HEADER.FIELDS (FROM SUBJECT)] {18}\r\nSubject: hello\r\n\r\n)\r\n"
            "* 2 FETCH (UID 2 FLAGS ())\r\n* 99 FETCH (UID 99 FLAGS ())\r\n* 3 FETCH (UID 3 FLAGS (\\Deleted))\r\n"
            "A0003 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 1, &im);
    const uint32_t asked[] = {2, 1};
    struct tmail_headers got = {0};
    struct tmail_err err;
    CHECK(ok(tmail_imap_headers(&im, asked, COUNT(asked), &got, &err), &err));
    CHECK(got.len == 2);
    if (got.len == 2) {
        const struct tmail_header *h = &got.items[0];
        CHECK(h->uid == 1 && got.items[1].uid == 2);
        CHECK(h->size == 120 && h->flags.seen && !h->flags.flagged);
        CHECK(h->flags.tags.len == 1 && str_eq(buf_str(&h->flags.tags.items[0]), STR("work")));
        CHECK(str_eq(buf_str(&h->summary.subject), STR("hello")));
        CHECK(h->summary.date == 837596665);
    }
    tmail_headers_drop(&got);
    tmail_imap_drop(&im);
    script_drop(&s);

    // Many more answers than asked for: the connection is given up.
    struct buf many;
    buf_init(&many, alloc_heap());
    for (unsigned uid = 1; uid <= 100; uid++) {
        buf_format(&many, "* %u FETCH (UID %u FLAGS ())\r\n", uid, uid);
    }
    buf_put(&many, STR("A0003 OK done\r\n"));
    steps[3] = (struct script_step){"A0003 UID FETCH 1" HEADERS_QUERY, buf_str(&many)};
    logged_in(&s, steps, 1, &im);
    const uint32_t one[] = {1};
    CHECK(tmail_imap_headers(&im, one, 1, &got, &err) == status_failed);
    CHECK(!tmail_imap_said(&err));
    tmail_headers_drop(&got);
    tmail_imap_drop(&im);
    script_drop(&s);
    buf_drop(&many);
}

static void a_no_to_a_fetch_or_a_lost_connection_fails(void) {
    struct script_step steps[4];
    steps[3] = (struct script_step){"A0003 UID FETCH 5:9 (UID FLAGS)",
                                    STR("* 1 FETCH (UID 5 FLAGS (\\Flagged))\r\nA0003 NO [SERVERBUG] oops\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 1, &im);
    struct tmail_uid_flags_list flags = {0};
    struct tmail_err err;
    CHECK(tmail_imap_flags(&im, 5, 9, &flags, &err) == status_failed);
    CHECK(tmail_class_eq(err.class, tmail_class_word(tmail_class_server_refused, STR("SERVERBUG"))));
    tmail_uid_flags_list_drop(&flags);
    tmail_imap_drop(&im);
    script_drop(&s);

    steps[3] = (struct script_step){"A0003 UID FETCH 5:9 (UID FLAGS)", STR("* 1 FETCH (UID 5 FLAGS (\\Flagged))\r\n")};
    logged_in(&s, steps, 1, &im);
    CHECK(tmail_imap_flags(&im, 5, 9, &flags, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_connection_lost);
    CHECK(str_eq(tmail_err_text(&err), STR("FETCH: connection lost")));
    tmail_uid_flags_list_drop(&flags);
    tmail_imap_drop(&im);
    script_drop(&s);

    steps[3] = (struct script_step){"A0003 UID FETCH 5:9 (UID FLAGS)",
                                    STR("* 1 FETCH (UID 5 FLAGS (\\Flagged $label1))\r\n* 2 FETCH (UID 12 FLAGS ())\r\n"
                                        "A0003 OK done\r\n")};
    logged_in(&s, steps, 1, &im);
    CHECK(ok(tmail_imap_flags(&im, 5, 9, &flags, &err), &err));
    CHECK(flags.len == 1 && flags.items[0].uid == 5 && flags.items[0].flags.flagged);
    tmail_uid_flags_list_drop(&flags);
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void select_reads_the_folder_and_what_it_keeps(void) {
    struct script_step steps[5];
    steps[3] = (struct script_step){
        "A0003 SELECT \"INBOX\"",
        STR("* 172 EXISTS\r\n* 1 RECENT\r\n* OK [UIDVALIDITY 3857529045] UIDs valid\r\n"
            "* OK [PERMANENTFLAGS (\\Deleted \\Seen $label1 work)] Limited\r\n* NO something odd\r\n"
            "A0003 OK [READ-WRITE] SELECT completed\r\n")};
    steps[4] = (struct script_step){"A0004 EXAMINE \"Archive\"", STR("* 3 EXISTS\r\nA0004 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 2, &im);
    struct tmail_imap_selected selected;
    struct tmail_err err;
    CHECK(ok(tmail_imap_select(&im, STR("INBOX"), &selected, &err), &err));
    CHECK(selected.exists == 172 && selected.uidvalidity == 3857529045U && !selected.new_keywords);
    CHECK(tmail_imap_selected_keeps(&selected, STR("WORK")) && !tmail_imap_selected_keeps(&selected, STR("x")));
    tmail_imap_selected_drop(&selected);
    // No PERMANENTFLAGS: every keyword can be kept.
    CHECK(ok(tmail_imap_examine(&im, STR("Archive"), &selected, &err), &err));
    CHECK(selected.exists == 3 && selected.new_keywords);
    tmail_imap_selected_drop(&selected);
    // A line break can't reach the server in a folder's name.
    CHECK(tmail_imap_select(&im, STR("a\r\nA9 DELETE INBOX"), &selected, &err) == status_failed);
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void status_and_search_read_their_numbers(void) {
    struct script_step steps[6];
    steps[3] = (struct script_step){"A0003 STATUS \"Sent\" (MESSAGES UNSEEN)",
                                    STR("* STATUS Sent (MESSAGES 12 UNSEEN 3)\r\nA0003 OK done\r\n")};
    steps[4] = (struct script_step){"A0004 STATUS \"Sent\" (UIDVALIDITY UIDNEXT)",
                                    STR("* STATUS \"Sent\" (UIDVALIDITY 9 UIDNEXT 41)\r\nA0004 OK done\r\n")};
    steps[5] = (struct script_step){"A0005 UID SEARCH UID 40:*",
                                    STR("* SEARCH 44 40 42\r\n* SEARCH\r\nA0005 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 3, &im);
    uint32_t a = 0;
    uint32_t b = 0;
    struct tmail_err err;
    CHECK(ok(tmail_imap_status(&im, STR("Sent"), &a, &b, &err), &err));
    CHECK(a == 3 && b == 12);
    CHECK(ok(tmail_imap_uid_next(&im, STR("Sent"), &a, &b, &err), &err));
    CHECK(a == 9 && b == 41);
    struct tmail_u32s found = {0};
    CHECK(ok(tmail_imap_search(&im, STR("UID 40:*"), &found, &err), &err));
    CHECK(found.len == 3 && found.items[0] == 40 && found.items[1] == 42 && found.items[2] == 44);
    tmail_u32s_drop(&found);
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void the_folder_list_reads_names_however_written(void) {
    struct script_step steps[4];
    steps[3] = (struct script_step){
        "A0003 LIST \"\" *",
        STR("* LIST (\\HasNoChildren) \"/\" inbox\r\n* LIST (\\Noselect \\HasChildren) \"/\" \"[Gmail]\"\r\n"
            "* LIST (\\HasNoChildren \\Sent) \"/\" \"[Gmail]/Sent Mail\"\r\n"
            "* LIST (\\HasNoChildren) \"/\" {11}\r\nSay \"hi\"/x\\\r\n* LIST () \"/\" Entw&APw-rfe\r\n"
            "* LIST () NIL Trash\r\nA0003 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 1, &im);
    struct tmail_account account;
    tmail_account_init(&account, alloc_heap());
    struct tmail_folders folders = {0};
    struct tmail_err err;
    CHECK(ok(tmail_imap_folders(&im, &account, &folders, &err), &err));
    CHECK(folders.len == 6);
    if (folders.len == 6) {
        CHECK(str_eq(buf_str(&folders.items[0].name), STR("INBOX")) && folders.items[0].role == tmail_folder_inbox);
        CHECK(!folders.items[1].selectable && folders.items[1].role == tmail_folder_none);
        CHECK(folders.items[2].role == tmail_folder_sent);
        CHECK(str_eq(buf_str(&folders.items[3].name), STR("Say \"hi\"/x\\")));
        CHECK(str_eq(buf_str(&folders.items[4].shown), STR("Entwürfe")));
        CHECK(folders.items[4].role == tmail_folder_drafts);
        CHECK(!folders.items[5].has_delimiter && folders.items[5].role == tmail_folder_trash);
        CHECK(folders.items[2].has_delimiter && str_eq(buf_str(&folders.items[2].delimiter), STR("/")));
    }
    tmail_folders_drop(&folders);
    decl_drop(&tmail_account_decl, &account);
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void changes_are_written_as_async_imap_wrote_them(void) {
    struct script_step steps[11];
    steps[3] = (struct script_step){"A0003 UID STORE 1:3,7 +FLAGS.SILENT (\\Flagged)", STR("A0003 OK done\r\n")};
    steps[4] = (struct script_step){"A0004 UID STORE 7 -FLAGS.SILENT (work $label2)", STR("A0004 OK done\r\n")};
    // No MOVE: a copy, and the copied deleted, by a plain EXPUNGE only when all marked are ours.
    steps[5] = (struct script_step){"A0005 UID COPY 4 \"Old \\\"stuff\\\"\"", STR("A0005 OK done\r\n")};
    steps[6] = (struct script_step){"A0006 UID STORE 4 +FLAGS.SILENT (\\Deleted)", STR("A0006 OK done\r\n")};
    steps[7] = (struct script_step){"A0007 UID SEARCH DELETED", STR("* SEARCH 4 9\r\nA0007 OK done\r\n")};
    steps[8] = (struct script_step){"A0008 CREATE \"Sent\"", STR("A0008 OK done\r\n")};
    steps[9] = (struct script_step){"A0009 APPEND \"Sent\" (\\Seen) {11}",
                                    STR("* 3 EXISTS\r\n+ go ahead\r\n")};
    steps[10] = (struct script_step){"Subject: hi", STR("A0009 OK [APPENDUID 1 5] done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 8, &im);
    struct tmail_err err;
    const uint32_t uids[] = {3, 1, 2, 7};
    CHECK(ok(tmail_imap_set_flag(&im, uids, COUNT(uids), tmail_flag_flagged, true, &err), &err));
    struct buf keywords[2];
    buf_init(&keywords[0], alloc_heap());
    buf_init(&keywords[1], alloc_heap());
    buf_put(&keywords[0], STR("work"));
    buf_put(&keywords[1], STR("$label2"));
    const uint32_t seven[] = {7};
    CHECK(ok(tmail_imap_set_keywords(&im, seven, 1, keywords, 2, false, &err), &err));
    buf_put(&keywords[1], STR(" x"));
    CHECK(tmail_imap_set_keywords(&im, seven, 1, keywords, 2, true, &err) == status_failed);
    CHECK(tmail_imap_said(&err));
    buf_drop(&keywords[0]);
    buf_drop(&keywords[1]);
    const uint32_t four[] = {4};
    CHECK(ok(tmail_imap_move_to(&im, four, 1, STR("Old \"stuff\""), &err), &err));
    CHECK(ok(tmail_imap_create(&im, STR("Sent"), &err), &err));
    struct tmail_flags flags = {.seen = true};
    CHECK(ok(tmail_imap_append(&im, STR("Sent"), STR("Subject: hi"), &flags, &err), &err));
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);

    // A folder that isn't there: the server's no, kept for the caller to make it.
    struct script_step missing[4];
    missing[3] = (struct script_step){"A0003 APPEND \"Drafts\" (\\Draft) {11}",
                                      STR("A0003 NO [TRYCREATE] no private.person\r\n")};
    logged_in(&s, missing, 1, &im);
    struct tmail_flags draft = {.draft = true};
    CHECK(tmail_imap_append(&im, STR("Drafts"), STR("Subject: hi"), &draft, &err) == status_failed);
    CHECK(kept_out(&err, tmail_class_word(tmail_class_server_refused, STR("TRYCREATE"))));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void deletes_expunge_only_whats_ours(void) {
    struct script_step all[8];
    all[3] = (struct script_step){"A0003 UID STORE 4:5 +FLAGS.SILENT (\\Deleted)", STR("A0003 OK done\r\n")};
    all[4] = (struct script_step){"A0004 UID SEARCH DELETED", STR("* SEARCH 4 5\r\nA0004 OK done\r\n")};
    all[5] = (struct script_step){"A0005 EXPUNGE", STR("* 2 EXPUNGE\r\n* 1 EXPUNGE\r\nA0005 OK done\r\n")};
    all[6] = (struct script_step){"A0006 UID STORE 6 +FLAGS.SILENT (\\Deleted)", STR("A0006 OK done\r\n")};
    all[7] = (struct script_step){"A0007 UID SEARCH DELETED", STR("* SEARCH 6 8\r\nA0007 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, all, 5, &im);
    struct tmail_err err;
    bool removed = false;
    const uint32_t ours[] = {5, 4};
    CHECK(ok(tmail_imap_delete(&im, ours, COUNT(ours), &removed, &err), &err));
    CHECK(removed);
    const uint32_t six[] = {6};
    CHECK(ok(tmail_imap_delete(&im, six, 1, &removed, &err), &err));
    CHECK(!removed); // 8 is another program's
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void idle_says_whether_the_inbox_changed(void) {
    struct script_step steps[5];
    steps[3] = (struct script_step){"A0003 IDLE", STR("+ idling\r\n* OK still here\r\n* 4 EXISTS\r\n")};
    steps[4] = (struct script_step){"DONE", STR("A0003 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 2, &im);
    bool changed = false;
    struct tmail_err err;
    CHECK(ok(tmail_imap_idle(&im, 1'000, &changed, &err), &err));
    CHECK(changed && script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);

    // Nothing comes before the limit.
    steps[3] = (struct script_step){"A0003 IDLE", STR("+ idling\r\n")};
    logged_in(&s, steps, 2, &im);
    CHECK(ok(tmail_imap_idle(&im, 1'000, &changed, &err), &err));
    CHECK(!changed && script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);

    // A no to IDLE fails at once.
    steps[3] = (struct script_step){"A0003 IDLE", STR("A0003 NO not now\r\n")};
    logged_in(&s, steps, 1, &im);
    CHECK(tmail_imap_idle(&im, 1'000, &changed, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_io);
    tmail_imap_drop(&im);
    script_drop(&s);
}

static void moved_mail_is_found_by_its_whole_id_and_size(void) {
    struct script_step steps[5];
    steps[3] = (struct script_step){
        "A0003 UID SEARCH UID 40:* OR HEADER Message-ID \"<a@x>\" HEADER Message-ID \"<b@x>\"",
        STR("* SEARCH 39 41 42 43\r\nA0003 OK done\r\n")};
    steps[4] = (struct script_step){
        "A0004 UID FETCH 41:43" HEADERS_QUERY,
        STR("* 1 FETCH (UID 41 RFC822.SIZE 10 BODY[HEADER.FIELDS (MESSAGE-ID)] {20}\r\nMessage-ID: <a@xy>\r\n)\r\n"
            "* 2 FETCH (UID 42 RFC822.SIZE 10 BODY[HEADER.FIELDS (MESSAGE-ID)] {19}\r\nMessage-ID: <a@x>\r\n)\r\n"
            "* 3 FETCH (UID 43 RFC822.SIZE 99 BODY[HEADER.FIELDS (MESSAGE-ID)] {19}\r\nMessage-ID: <b@x>\r\n)\r\n"
            "A0004 OK done\r\n")};
    struct script s;
    struct tmail_imap im;
    logged_in(&s, steps, 2, &im);
    const struct tmail_imap_moved moved[] = {{STR("b@x"), 5}, {STR("a@x"), 10}, {STR("no spaces"), 0}};
    struct tmail_u32s found = {0};
    struct tmail_err err;
    CHECK(ok(tmail_imap_find_moved(&im, moved, COUNT(moved), 40, &found, &err), &err));
    CHECK(found.len == 1 && found.items[0] == 42);
    tmail_u32s_drop(&found);
    CHECK(script_done(&s));
    tmail_imap_drop(&im);
    script_drop(&s);
}

static bool sets_are(const uint32_t *uids, size_t n, const char *want) {
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    bool same = sets.len == 1 && str_eq(buf_str(&sets.items[0]), str_from(want));
    tmail_bufs_drop(&sets);
    return same;
}

static void uids_are_written_as_ranges(void) {
    const uint32_t uids[] = {5, 1, 2, 3, 7, 9, 10, 2};
    CHECK(sets_are(uids, COUNT(uids), "1:3,5,7,9:10"));
    struct tmail_u32s back = {0};
    tmail_imap_set_uids(STR("1:3,5,7,10:9"), &back);
    const uint32_t want[] = {1, 2, 3, 5, 7, 9, 10};
    CHECK(back.len == COUNT(want));
    for (size_t i = 0; i < back.len && i < COUNT(want); i++) {
        CHECK(back.items[i] == want[i]);
    }
    tmail_u32s_drop(&back);
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(nullptr, 0, &sets);
    CHECK(sets.len == 0);
    uint32_t many[500];
    for (uint32_t i = 0; i < 500; i++) {
        many[i] = (i * 2) + 1;
    }
    tmail_imap_uid_sets(many, 500, &sets);
    CHECK(sets.len == 2);
    tmail_bufs_drop(&sets);
}

static enum tmail_folder_role role(const char *raw, const char *shown, const char *delimiter, const char *attribute) {
    str d = delimiter == nullptr ? (str){0} : str_from(delimiter);
    str a = attribute == nullptr ? (str){0} : str_from(attribute);
    enum tmail_role_from from = tmail_role_from_none;
    return tmail_imap_role_of(str_from(raw), str_from(shown), delimiter == nullptr ? nullptr : &d,
                              attribute == nullptr ? nullptr : &a, attribute == nullptr ? 0 : 1, &from);
}

static void folder_at(struct tmail_folder *f, const char *name, enum tmail_folder_role r) {
    tmail_folder_init(f, alloc_heap());
    buf_put(&f->name, str_from(name));
    buf_put(&f->shown, str_from(name));
    f->role = r;
}

static void folder_roles_come_from_attributes_then_names(void) {
    CHECK(role("INBOX", "INBOX", "/", nullptr) == tmail_folder_inbox);
    CHECK(role("Inbox", "Inbox", "/", nullptr) == tmail_folder_inbox);
    CHECK(role("[Gmail]/Sent Mail", "[Gmail]/Sent Mail", "/", "\\Sent") == tmail_folder_sent);
    CHECK(role("INBOX.Trash", "INBOX.Trash", ".", nullptr) == tmail_folder_trash);
    CHECK(role("Entw&APw-rfe", "Entwürfe", "/", nullptr) == tmail_folder_drafts);
    CHECK(role("Projects", "Projects", "/", nullptr) == tmail_folder_none);

    struct tmail_account account;
    tmail_account_init(&account, alloc_heap());
    buf_drop(&account.trash_folder);
    buf_init(&account.trash_folder, alloc_heap());
    buf_put(&account.trash_folder, STR("Bin2"));
    struct tmail_folder folders[2];
    folder_at(&folders[0], "Trash", tmail_folder_trash);
    folder_at(&folders[1], "Bin2", tmail_folder_none);
    enum tmail_role_from said[2] = {tmail_role_from_name, tmail_role_from_none};
    tmail_imap_apply_overrides(folders, said, 2, &account);
    CHECK(folders[0].role == tmail_folder_none && folders[1].role == tmail_folder_trash);
    tmail_folder_drop(&folders[0]);
    tmail_folder_drop(&folders[1]);
    decl_drop(&tmail_account_decl, &account);

    folder_at(&folders[0], "Junk", tmail_folder_junk);
    folder_at(&folders[1], "Spam", tmail_folder_junk);
    const enum tmail_role_from names[2] = {tmail_role_from_name, tmail_role_from_name};
    tmail_imap_dedupe_roles(folders, names, 2);
    CHECK(folders[0].role == tmail_folder_junk && folders[1].role == tmail_folder_none);
    tmail_folder_drop(&folders[0]);
    tmail_folder_drop(&folders[1]);
}

static void other_peoples_folders_take_no_role(void) {
    const char *names[] = {"shared/bob@example.org/Archive", "shared/bob@example.org/Sent", "Other Users/bob/Trash",
                           "Public/Drafts", "Projects/Sent"};
    for (size_t i = 0; i < COUNT(names); i++) {
        CHECK(role(names[i], names[i], "/", nullptr) == tmail_folder_none);
    }
    // Even marked, a shared folder isn't the account's.
    CHECK(role("Shared Folders/team/Sent", "Shared Folders/team/Sent", "/", "\\Sent") == tmail_folder_none);
    // The server's mark wins over a name guessed earlier in the list.
    struct tmail_folder folders[2];
    folder_at(&folders[0], "Sent", tmail_folder_sent);
    folder_at(&folders[1], "Sent Items", tmail_folder_sent);
    const enum tmail_role_from said[2] = {tmail_role_from_name, tmail_role_from_attribute};
    tmail_imap_dedupe_roles(folders, said, 2);
    CHECK(folders[0].role == tmail_folder_none && folders[1].role == tmail_folder_sent);
    tmail_folder_drop(&folders[0]);
    tmail_folder_drop(&folders[1]);
}

static bool criteria_are(const char *query, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    bool any = tmail_imap_search_criteria(str_from(query), &out);
    bool same = want == nullptr ? !any : any && str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "search_criteria(%s) = %.*s\n", query, (int)out.len, out.ptr);
    }
    buf_drop(&out);
    return same;
}

static void search_words_are_quoted_and_cannot_add_commands(void) {
    CHECK(criteria_are("invoice march", "TEXT \"invoice\" TEXT \"march\""));
    CHECK(criteria_are("a\"b\\c", "TEXT \"a\\\"b\\\\c\""));
    CHECK(criteria_are("Jürgen", "CHARSET UTF-8 TEXT \"Jürgen\""));
    CHECK(criteria_are("x\r\nA1 DELETE INBOX", "TEXT \"x\" TEXT \"A1\" TEXT \"DELETE\" TEXT \"INBOX\""));
    CHECK(criteria_are("x\x01y", "TEXT \"xy\""));
    CHECK(criteria_are("   ", nullptr));
}

static void a_tag_word_searches_for_the_tags_keywords(void) {
    CHECK(criteria_are("tag:Receipts march", "KEYWORD receipts TEXT \"march\""));
    CHECK(criteria_are("tag:work", "OR KEYWORD $label2 KEYWORD work"));
    // Not a tag: searched for as text.
    CHECK(criteria_are("tag:a(b", "TEXT \"tag:a(b\""));
}

int main(void) {
    a_server_busy_for_now_isnt_a_wrong_password();
    a_refusal_quoting_a_folder_stays_on_the_screen();
    a_refused_login_is_its_code_and_not_the_servers_words();
    a_greeting_that_says_bye_or_never_comes_is_told_apart();
    logins_are_quoted_and_tags_start_again_after_starttls();
    xoauth2_answers_the_challenge_with_the_token_then_nothing();
    a_message_bigger_than_the_cap_is_refused_whatever_size_the_server_gives();
    headers_keep_only_what_was_asked_for();
    a_no_to_a_fetch_or_a_lost_connection_fails();
    select_reads_the_folder_and_what_it_keeps();
    status_and_search_read_their_numbers();
    the_folder_list_reads_names_however_written();
    changes_are_written_as_async_imap_wrote_them();
    deletes_expunge_only_whats_ours();
    idle_says_whether_the_inbox_changed();
    moved_mail_is_found_by_its_whole_id_and_size();
    uids_are_written_as_ranges();
    folder_roles_come_from_attributes_then_names();
    other_peoples_folders_take_no_role();
    search_words_are_quoted_and_cannot_add_commands();
    a_tag_word_searches_for_the_tags_keywords();
    return check_end("imap");
}
