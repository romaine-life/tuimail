// pop3.rs's tests carried over, against a scripted server (script.h).
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "folder.h"
#include "script.h"

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

static bool ok(enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "pop3: %s\n", err->e.text);
    }
    return s == status_ok;
}

static void what_a_server_says_after_err_stays_on_the_screen(void) {
    const struct script_step steps[] = {{nullptr, STR("-ERR no mailbox for private.person@example.org\r\n")}};
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(tmail_pop3_greeting(&pop, &err) == status_failed);
    CHECK(kept_out(&err, TMAIL_CLASS(server_refused)));
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

// A session logged in with a password, its UIDL answered with uidl.
static void login_listing(struct script *s, struct script_step *steps, str uidl, struct tmail_pop3 *pop) {
    steps[0] = (struct script_step){nullptr, STR("+OK POP3 ready\r\n")};
    steps[1] = (struct script_step){"CAPA", STR("+OK\r\nUSER\r\nUIDL\r\n.\r\n")};
    steps[2] = (struct script_step){"USER me@example.org", STR("+OK\r\n")};
    steps[3] = (struct script_step){"PASS secret", STR("+OK\r\n")};
    steps[4] = (struct script_step){"UIDL", uidl};
    script_init(s, steps, 5);
    tmail_pop3_init(pop, script_io(s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(pop, &err), &err));
    CHECK(ok(tmail_pop3_capa(pop, &err), &err));
    CHECK(ok(tmail_pop3_login(pop, STR("me@example.org"), STR("secret"), tmail_auth_password, &err), &err));
}

static void a_listing_counts_each_message_once_and_has_a_limit(void) {
    struct script s;
    struct script_step steps[5];
    struct tmail_pop3 pop;
    login_listing(&s, steps, STR("+OK\r\n1 a\r\n1 b\r\n2 a\r\n2 c\r\n.\r\n"), &pop);
    struct tmail_pop3_ids ids = {0};
    struct tmail_err err;
    CHECK(ok(tmail_pop3_uidl(&pop, &ids, &err), &err));
    CHECK(ids.len == 2);
    if (ids.len == 2) {
        CHECK(ids.items[0].n == 1 && str_eq(buf_str(&ids.items[0].id), STR("a")));
        CHECK(ids.items[1].n == 2 && str_eq(buf_str(&ids.items[1].id), STR("c")));
    }
    tmail_pop3_ids_drop(&ids);
    tmail_pop3_drop(&pop);
    script_drop(&s);

    struct buf many;
    buf_init(&many, alloc_heap());
    buf_put(&many, STR("+OK\r\n"));
    for (unsigned n = 1; n <= TMAIL_POP3_MAX_IDS + 1; n++) {
        buf_format(&many, "%u id%u\r\n", n, n);
    }
    buf_put(&many, STR(".\r\n"));
    login_listing(&s, steps, buf_str(&many), &pop);
    CHECK(tmail_pop3_uidl(&pop, &ids, &err) == status_failed);
    tmail_pop3_ids_drop(&ids);
    tmail_pop3_drop(&pop);
    script_drop(&s);
    buf_drop(&many);
}

static void a_mailbox_is_listed_and_downloaded_with_dots_unstuffed(void) {
    const struct script_step steps[] = {
        {nullptr, STR("+OK POP3 ready\r\n")},
        {"CAPA", STR("+OK\r\nUSER\r\nUIDL\r\nSASL PLAIN\r\n.\r\n")},
        {"USER me@example.org", STR("+OK\r\n")},
        {"PASS secret", STR("+OK logged in\r\n")},
        {"UIDL", STR("+OK\r\n1 abc\r\n2 d\x01" "ef\r\n3 xyz\r\n.\r\n")},
        {"LIST", STR("+OK\r\n1 120\r\n3 50\r\n.\r\n")},
        {"RETR 1", STR("+OK\r\nSubject: hi\r\n\r\n..leading dot\r\nend\r\n.\r\n")},
        {"DELE 3", STR("+OK\r\n")},
        {"QUIT", STR("+OK bye\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    s.chunk = 5; // lines come in pieces
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(ok(tmail_pop3_capa(&pop, &err), &err));
    CHECK(ok(tmail_pop3_login(&pop, STR("me@example.org"), STR("secret"), tmail_auth_password, &err), &err));
    struct tmail_pop3_ids ids = {0};
    CHECK(ok(tmail_pop3_uidl(&pop, &ids, &err), &err));
    CHECK(ids.len == 2); // a bad id is skipped
    if (ids.len == 2) {
        CHECK(ids.items[0].n == 1 && str_eq(buf_str(&ids.items[0].id), STR("abc")));
        CHECK(ids.items[1].n == 3 && str_eq(buf_str(&ids.items[1].id), STR("xyz")));
    }
    tmail_pop3_ids_drop(&ids);
    struct tmail_pop3_sizes sizes = {0};
    CHECK(ok(tmail_pop3_list(&pop, &sizes, &err), &err));
    CHECK(sizes.len == 2);
    if (sizes.len == 2) {
        CHECK(sizes.items[0].n == 1 && sizes.items[0].size == 120);
        CHECK(sizes.items[1].n == 3 && sizes.items[1].size == 50);
    }
    ALLOC_DROP(sizes.a, sizes.items, sizes.cap);
    struct buf message;
    buf_init(&message, alloc_heap());
    CHECK(ok(tmail_pop3_retr(&pop, 1, 1000, &message, &err), &err));
    CHECK(str_eq(buf_str(&message), STR("Subject: hi\r\n\r\n.leading dot\r\nend\r\n")));
    buf_drop(&message);
    CHECK(ok(tmail_pop3_dele(&pop, 3, &err), &err));
    CHECK(ok(tmail_pop3_quit(&pop, &err), &err));
    CHECK(script_done(&s));
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void a_refused_login_is_told_apart(void) {
    const struct script_step wrong[] = {
        {nullptr, STR("+OK\r\n")},
        {"USER me", STR("+OK\r\n")},
        {"PASS wrong", STR("-ERR [AUTH] invalid\r\n")},
    };
    struct script s;
    script_init(&s, wrong, COUNT(wrong));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(tmail_pop3_login(&pop, STR("me"), STR("wrong"), tmail_auth_password, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_login_refused);
    CHECK(str_eq(tmail_err_text(&err), STR("the server refused the login: [AUTH] invalid")));
    tmail_pop3_drop(&pop);
    script_drop(&s);

    // Locked by another device a moment: the password isn't wrong.
    const struct script_step locked[] = {
        {nullptr, STR("+OK\r\n")},
        {"USER me", STR("+OK\r\n")},
        {"PASS right", STR("-ERR [IN-USE] mailbox locked\r\n")},
    };
    script_init(&s, locked, COUNT(locked));
    tmail_pop3_init(&pop, script_io(&s));
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(tmail_pop3_login(&pop, STR("me"), STR("right"), tmail_auth_password, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_server_refused);
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void a_refused_token_comes_as_a_challenge_answered_with_nothing(void) {
    const struct script_step steps[] = {
        {nullptr, STR("+OK\r\n")},
        {"AUTH XOAUTH2 dXNlcj1tZQFhdXRoPUJlYXJlciB0b2tlbgEB", STR("+ eyJzdGF0dXMiOiI0MDAifQ==\r\n")},
        {"", STR("-ERR [AUTH] invalid token\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(tmail_pop3_login(&pop, STR("me"), STR("token"), tmail_auth_oauth2, &err) == status_failed);
    // A refusal, not a server that can't POP3: the user signs in again.
    CHECK(err.class.kind == tmail_class_login_refused);
    CHECK(script_done(&s));
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void sasl_plain_and_xoauth2_are_used_when_needed(void) {
    const struct script_step plain[] = {
        {nullptr, STR("+OK\r\n")},
        {"CAPA", STR("+OK\r\nSASL PLAIN XOAUTH2\r\n.\r\n")},
        {"AUTH PLAIN AG1lAHNlY3JldA==", STR("+OK\r\n")},
    };
    struct script s;
    script_init(&s, plain, COUNT(plain));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(ok(tmail_pop3_capa(&pop, &err), &err));
    CHECK(ok(tmail_pop3_login(&pop, STR("me"), STR("secret"), tmail_auth_password, &err), &err));
    tmail_pop3_drop(&pop);
    script_drop(&s);

    const struct script_step token[] = {
        {nullptr, STR("+OK\r\n")},
        {"AUTH XOAUTH2 dXNlcj1tZQFhdXRoPUJlYXJlciB0b2tlbgEB", STR("+OK\r\n")},
    };
    script_init(&s, token, COUNT(token));
    tmail_pop3_init(&pop, script_io(&s));
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(ok(tmail_pop3_login(&pop, STR("me"), STR("token"), tmail_auth_oauth2, &err), &err));
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void line_breaks_in_a_password_never_reach_the_server(void) {
    const struct script_step steps[] = {{nullptr, STR("+OK\r\n")}};
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(tmail_pop3_login(&pop, STR("me"), STR("x\r\nDELE 1"), tmail_auth_password, &err) == status_failed);
    CHECK(!s.wrong);
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void a_message_over_the_limit_is_refused(void) {
    const struct script_step steps[] = {
        {nullptr, STR("+OK\r\n")},
        {"RETR 1", STR("+OK\r\n0123456789\r\n0123456789\r\n.\r\n")},
        {"RETR 2", STR("+OK\r\nsmall\r\n.\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    struct buf message;
    buf_init(&message, alloc_heap());
    CHECK(tmail_pop3_retr(&pop, 1, 15, &message, &err) == status_failed);
    CHECK(pop.failure == tmail_pop3_too_big);
    CHECK(message.len == 0);
    // Read to its end: the next message comes through whole.
    CHECK(ok(tmail_pop3_retr(&pop, 2, 15, &message, &err), &err));
    CHECK(str_eq(buf_str(&message), STR("small\r\n")));
    buf_drop(&message);
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

static void a_line_too_long_ends_the_session(void) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    buf_put(&answer, STR("+OK\r\n"));
    for (size_t i = 0; i < ((size_t)4 << 20) + 1; i++) {
        buf_put_byte(&answer, 'x');
    }
    buf_put(&answer, STR("\r\n.\r\n"));
    const struct script_step steps[] = {{nullptr, STR("+OK\r\n")}, {"RETR 1", buf_str(&answer)}};
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    struct buf message;
    buf_init(&message, alloc_heap());
    CHECK(tmail_pop3_retr(&pop, 1, (size_t)64 << 20, &message, &err) == status_failed);
    CHECK(pop.failure == tmail_pop3_bad_message);
    CHECK(str_eq(tmail_err_text(&err), STR("a message has a line too long to read")));
    buf_drop(&message);
    tmail_pop3_drop(&pop);
    script_drop(&s);
    buf_drop(&answer);
}

static void data_sent_with_the_answer_to_stls_is_refused(void) {
    const struct script_step steps[] = {
        {nullptr, STR("+OK\r\n")},
        {"STLS", STR("+OK begin TLS\r\n+OK injected\r\n")},
    };
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_pop3 pop;
    tmail_pop3_init(&pop, script_io(&s));
    struct tmail_err err;
    CHECK(ok(tmail_pop3_greeting(&pop, &err), &err));
    CHECK(tmail_pop3_stls(&pop, &err) == status_failed);
    CHECK(test_has(tmail_err_text(&err), "before TLS started"));
    tmail_pop3_drop(&pop);
    script_drop(&s);
}

int main(void) {
    what_a_server_says_after_err_stays_on_the_screen();
    a_listing_counts_each_message_once_and_has_a_limit();
    a_mailbox_is_listed_and_downloaded_with_dots_unstuffed();
    a_refused_login_is_told_apart();
    a_refused_token_comes_as_a_challenge_answered_with_nothing();
    sasl_plain_and_xoauth2_are_used_when_needed();
    line_breaks_in_a_password_never_reach_the_server();
    a_message_over_the_limit_is_refused();
    a_line_too_long_ends_the_session();
    data_sent_with_the_answer_to_stls_is_refused();
    return check_end("pop3");
}
