// smtp.rs's tests carried over, against a scripted server (script.h).
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "folder.h"
#include "script.h"

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

static bool ok(enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "smtp: %s\n", err->e.text);
    }
    return s == status_ok;
}

static bool stuffed_is(str message, str want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_smtp_dot_stuffed(message, &out);
    bool same = str_eq(buf_str(&out), want);
    if (!same) {
        fprintf(stderr, "stuffed \"%.*s\"\n", (int)out.len, out.ptr);
    }
    buf_drop(&out);
    return same;
}

static void dots_are_stuffed_and_lines_end_in_crlf(void) {
    CHECK(stuffed_is(STR("a\r\n.b\r\n"), STR("a\r\n..b\r\n.\r\n")));
    CHECK(stuffed_is(STR(".\nx"), STR("..\r\nx\r\n.\r\n")));
    CHECK(stuffed_is(STR("a\rb"), STR("a\r\nb\r\n.\r\n")));
    CHECK(stuffed_is(STR(""), STR(".\r\n")));
}

// A session greeted and EHLO'd by steps.
static void opened(struct script *s, const struct script_step *steps, size_t len, struct tmail_smtp *smtp) {
    script_init(s, steps, len);
    tmail_smtp_init(smtp, script_io(s));
    struct tmail_err err;
    CHECK(ok(tmail_smtp_greeting(smtp, &err), &err));
    CHECK(ok(tmail_smtp_ehlo(smtp, &err), &err));
}

static void a_refused_recipient_is_a_code_in_the_log(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 mx ESMTP\r\n")},
        {"EHLO [127.0.0.1]", STR("250 mx hello\r\n")},
        {"MAIL FROM:<me@example.org>", STR("250 ok\r\n")},
        {"RCPT TO:<private.person@example.org>", STR("550 5.1.1 <private.person@example.org> no such user\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    const str to[] = {STR("private.person@example.org")};
    struct tmail_err err;
    CHECK(tmail_smtp_send_mail(&smtp, STR("me@example.org"), to, 1, STR("x"), &err) == status_failed);
    CHECK(kept_out(&err, tmail_class_number(tmail_class_smtp, 550)));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void a_message_is_sent_to_every_recipient(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 mx ESMTP\r\n")},
        {"EHLO [127.0.0.1]", STR("250-mx hello\r\n250-SIZE 1000000\r\n250-AUTH LOGIN PLAIN\r\n250 8BITMIME\r\n")},
        {"AUTH PLAIN AG1lAHNlY3JldA==", STR("235 ok\r\n")},
        {"MAIL FROM:<me@example.org> SIZE=17", STR("250 ok\r\n")},
        {"RCPT TO:<a@example.com>", STR("250 ok\r\n")},
        {"RCPT TO:<b@example.com>", STR("251 forwarded\r\n")},
        {"DATA", STR("354 go\r\n")},
        {"Subject: hi", STR("")},
        {"..dot", STR("")},
        {".", STR("250 queued\r\n")},
        {"QUIT", STR("221 bye\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    s.chunk = 7; // replies come in pieces
    struct tmail_err err;
    CHECK(ok(tmail_smtp_login(&smtp, STR("me"), STR("secret"), tmail_auth_password, &err), &err));
    const str to[] = {STR("a@example.com"), STR("b@example.com")};
    CHECK(ok(tmail_smtp_send_mail(&smtp, STR("me@example.org"), to, 2, STR("Subject: hi\r\n.dot"), &err), &err));
    CHECK(ok(tmail_smtp_quit(&smtp, &err), &err));
    CHECK(script_done(&s));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void auth_login_is_used_when_plain_is_not_offered(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 ready\r\n")},
        {"EHLO [127.0.0.1]", STR("250-hi\r\n250 AUTH LOGIN\r\n")},
        {"AUTH LOGIN", STR("334 VXNlcm5hbWU6\r\n")},
        {"bWU=", STR("334 UGFzc3dvcmQ6\r\n")},
        {"c2VjcmV0", STR("535 bad credentials\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    struct tmail_err err;
    CHECK(tmail_smtp_login(&smtp, STR("me"), STR("secret"), tmail_auth_password, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_login_refused);
    CHECK(str_eq(tmail_err_text(&err), STR("the server refused the login: bad credentials")));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void a_server_busy_for_now_isnt_a_refused_password(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 ready\r\n")},
        {"EHLO [127.0.0.1]", STR("250-hi\r\n250 AUTH PLAIN\r\n")},
        {"AUTH PLAIN AG1lAHNlY3JldA==", STR("454 4.7.0 try again later\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    struct tmail_err err;
    CHECK(tmail_smtp_login(&smtp, STR("me"), STR("secret"), tmail_auth_password, &err) == status_failed);
    CHECK(tmail_class_eq(err.class, tmail_class_number(tmail_class_smtp, 454)));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void bad_addresses_and_rejected_recipients_stop_the_send(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 ready\r\n")},
        {"EHLO [127.0.0.1]", STR("250 hi\r\n")},
        {"MAIL FROM:<me@example.org>", STR("250 ok\r\n")},
        {"RCPT TO:<nobody@example.com>", STR("550 no such user\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    struct tmail_err err;
    const str injected[] = {STR("x@y.z>\r\nRCPT TO:<evil@example.com")};
    CHECK(tmail_smtp_send_mail(&smtp, STR("me@example.org"), injected, 1, STR("x"), &err) == status_failed);
    const str to[] = {STR("nobody@example.com")};
    CHECK(tmail_smtp_send_mail(&smtp, STR("me@example.org"), to, 1, STR("x"), &err) == status_failed);
    CHECK(test_has(tmail_err_text(&err), "550 no such user"));
    CHECK(!s.wrong);
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void a_token_is_sent_as_xoauth2_and_a_challenge_answered_with_nothing(void) {
    const struct script_step steps[] = {
        {nullptr, STR("220 ready\r\n")},
        {"EHLO [127.0.0.1]", STR("250-hi\r\n250 AUTH XOAUTH2\r\n")},
        {"AUTH XOAUTH2 dXNlcj1tZQFhdXRoPUJlYXJlciB0b2tlbgEB", STR("334 eyJzdGF0dXMiOiI0MDAifQ==\r\n")},
        {"", STR("535 5.7.8 bad token\r\n")},
    };
    struct script s;
    struct tmail_smtp smtp;
    opened(&s, steps, COUNT(steps), &smtp);
    struct tmail_err err;
    CHECK(tmail_smtp_login(&smtp, STR("me"), STR("token"), tmail_auth_oauth2, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_login_refused);
    CHECK(script_done(&s));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

static void what_isnt_smtp_is_said_so(void) {
    const struct script_step steps[] = {{nullptr, STR("* OK IMAP4rev1 ready\r\n")}};
    struct script s;
    script_init(&s, steps, COUNT(steps));
    struct tmail_smtp smtp;
    tmail_smtp_init(&smtp, script_io(&s));
    struct tmail_err err;
    CHECK(tmail_smtp_greeting(&smtp, &err) == status_failed);
    CHECK(err.class.kind == tmail_class_protocol);
    CHECK(str_eq(tmail_err_text(&err), STR("the server isn't speaking SMTP")));
    tmail_smtp_drop(&smtp);
    script_drop(&s);
}

int main(void) {
    dots_are_stuffed_and_lines_end_in_crlf();
    a_refused_recipient_is_a_code_in_the_log();
    a_message_is_sent_to_every_recipient();
    auth_login_is_used_when_plain_is_not_offered();
    a_server_busy_for_now_isnt_a_refused_password();
    bad_addresses_and_rejected_recipients_stop_the_send();
    a_token_is_sent_as_xoauth2_and_a_challenge_answered_with_nothing();
    what_isnt_smtp_is_said_so();
    return check_end("smtp");
}
