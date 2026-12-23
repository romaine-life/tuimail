// Nothing private passes into the log in any error a server can word.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "platform.h"

#include "check.h"
#include "log.h"

// Everything that must stay out of the log.
static const str private_words[] = {
    STR("private.person@example.org"), STR("Merger talks"), STR("Clients/Acme"), STR("ya29.access-token"),
    STR("1//refresh-token"),
};

static bool has(str hay, str needle) {
    for (size_t at = 0; at + needle.len <= hay.len; at++) {
        if (str_eq(str_slice(hay, at, needle.len), needle)) {
            return true;
        }
    }
    return false;
}

static void nothing_private_passes_in_any_error_a_server_can_word(void) {
    struct buf words;
    buf_init(&words, alloc_heap());
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        buf_put(&words, private_words[i]);
        buf_put_byte(&words, ' ');
    }
    struct buf said;
    buf_init(&said, alloc_heap());
    buf_put(&said, STR("[AUTHENTICATIONFAILED] "));
    buf_put(&said, buf_str(&words));
    CHECK(str_eq(tmail_imap_code(buf_str(&said)), STR("AUTHENTICATIONFAILED")));
    buf_clear(&said);
    buf_put(&said, STR("[trycreate] "));
    buf_put(&said, buf_str(&words));
    CHECK(str_eq(tmail_imap_code(buf_str(&said)), STR("TRYCREATE")));
    buf_clear(&said);
    buf_put(&said, STR("SELECT: no response: "));
    buf_put(&said, buf_str(&words));
    CHECK(tmail_imap_code(buf_str(&said)).len == 0);
    const struct tmail_class classes[] = {
        TMAIL_CLASS(other),
        tmail_class_word(tmail_class_login_refused, tmail_imap_code(STR("[AUTHENTICATIONFAILED] x"))),
        TMAIL_CLASS(server_refused),
        TMAIL_CLASS(login_refused),
        TMAIL_CLASS(sign_in_again),
        tmail_class_word(tmail_class_io, STR("Other")),
        TMAIL_CLASS(keychain),
        TMAIL_CLASS(timeout),
        TMAIL_CLASS(connection_lost),
        TMAIL_CLASS(protocol),
        tmail_class_word(tmail_class_tls, STR("certificate")),
        TMAIL_CLASS(store),
    };
    struct buf line;
    buf_init(&line, alloc_heap());
    for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++) {
        struct tmail_err err;
        tmail_fail(&err, classes[i], "%.*s", (int)words.len, words.ptr);
        CHECK(has(tmail_err_text(&err), STR("Merger talks")));
        buf_clear(&line);
        tmail_log_failure_line(STR("checking for mail"), 1, err.class, &line);
        for (size_t w = 0; w < sizeof private_words / sizeof private_words[0]; w++) {
            CHECK(!has(buf_str(&line), private_words[w]));
        }
    }
    buf_clear(&line);
    tmail_log_failure_line(STR("logging in"), 1, classes[1], &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=\"logging in\" account=1 class=login-refused "
                                     "code=AUTHENTICATIONFAILED")));
    buf_clear(&line);
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, tmail_class_word(tmail_class_tls, STR("certificate")), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=tls kind=certificate")));
    buf_clear(&line);
    // The store's failure is only its class.
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(store), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=store")));
    buf_clear(&line);
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(need_password), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=need-password")));
    buf_drop(&line);
    buf_drop(&said);
    buf_drop(&words);
}

int main(void) {
    size_t before = alloc_live();
    nothing_private_passes_in_any_error_a_server_can_word();
    CHECK(alloc_live() == before);
    return check_end("logfile_test");
}
