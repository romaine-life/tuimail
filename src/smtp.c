// smtp.rs, ported: sending (RFC 5321, STARTTLS, AUTH PLAIN, LOGIN and XOAUTH2), every reply read
// with a time limit and capped.
#include "tmail.h"

#include <platform/secret.h>

// How long the server may take to answer a command.
#define SMTP_TIMEOUT_MS 60'000u
// How long sending the message and its answer may take.
#define SMTP_DATA_TIMEOUT_MS 600'000u
// The longest reply line read.
#define SMTP_MAX_LINE ((size_t)8 << 10)
// The most lines a reply may have.
#define SMTP_MAX_REPLY_LINES 200

void tmail_smtp_init(struct tmail_smtp *s, struct tmail_io io) {
    *s = (struct tmail_smtp){0};
    tmail_reader_init(&s->reader, io);
}

void tmail_smtp_drop(struct tmail_smtp *s) {
    tmail_reader_drop(&s->reader);
    tmail_bufs_drop(&s->extensions);
    tmail_conn_close(s->conn);
    *s = (struct tmail_smtp){0};
}

// A reply: its code, and its lines' text after the code, joined by line breaks.
struct smtp_reply {
    uint16_t code;
    struct buf text;
};

STATUS static enum status smtp_reply_within(struct tmail_smtp *s, uint64_t ms, struct smtp_reply *reply,
                                     struct tmail_err *err) {
    buf_init(&reply->text, alloc_heap());
    reply->code = 0;
    struct buf line;
    buf_init(&line, alloc_heap());
    enum status result = status_failed;
    bool done = false;
    for (size_t n = 0; n < SMTP_MAX_REPLY_LINES && !done; n++) {
        buf_clear(&line);
        enum tmail_line_failure why = tmail_line_other;
        if (tmail_read_line(&s->reader, SMTP_MAX_LINE, ms, &line, &why, err) != status_ok) {
            if (why == tmail_line_timed_out) {
                tmail_fail(err, TMAIL_CLASS(timeout), "the SMTP server stopped answering");
            }
            done = true;
            break;
        }
        str l = buf_str(&line);
        unsigned code = 0;
        bool digits = l.len >= 3;
        for (size_t i = 0; digits && i < 3; i++) {
            digits = l.ptr[i] >= '0' && l.ptr[i] <= '9';
            code = code * 10 + (unsigned)(l.ptr[i] - '0');
        }
        if (!digits || code < 200 || code >= 600) {
            tmail_fail(err, TMAIL_CLASS(protocol), "the server isn't speaking SMTP");
            done = true;
            break;
        }
        reply->code = (uint16_t)code;
        bool more = l.len > 3 && l.ptr[3] == '-';
        if (n > 0) {
            buf_put_byte(&reply->text, '\n');
        }
        if (l.len > 4) {
            buf_put(&reply->text, str_slice(l, 4, l.len - 4));
        }
        if (!more) {
            result = status_ok;
            done = true;
        }
    }
    if (!done) {
        tmail_fail(err, TMAIL_CLASS(protocol), "the SMTP server's reply is too long");
    }
    buf_drop(&line);
    if (result != status_ok) {
        buf_drop(&reply->text);
    }
    return result;
}

STATUS static enum status smtp_reply(struct tmail_smtp *s, struct smtp_reply *reply, struct tmail_err *err) {
    return smtp_reply_within(s, SMTP_TIMEOUT_MS, reply, err);
}

STATUS static enum status smtp_send(struct tmail_smtp *s, str line, struct tmail_err *err) {
    if (str_find(line, STR("\r")) < line.len || str_find(line, STR("\n")) < line.len) {
        tmail_fail(err, TMAIL_CLASS(other), "an SMTP command can't have a line break");
        return status_failed;
    }
    struct buf out;
    buf_init(&out, platform_secret_heap()); // it may sign in
    buf_put(&out, line);
    buf_put(&out, STR("\r\n"));
    enum status result = tmail_reader_write(&s->reader, buf_str(&out), SMTP_TIMEOUT_MS, err);
    buf_drop(&out);
    if (result != status_ok && err->class.kind == tmail_class_timeout) {
        tmail_fail(err, TMAIL_CLASS(timeout), "the SMTP server stopped reading");
    }
    return result;
}

// "what: the server said <code> <text>", classed by the code.
static void smtp_said(const struct smtp_reply *reply, str what, struct tmail_err *err) {
    struct buf words;
    buf_init(&words, alloc_heap());
    tmail_one_line(buf_str(&reply->text), 200, &words);
    tmail_fail(err, tmail_class_number(tmail_class_smtp, reply->code), "%.*s: the server said %u %.*s", (int)what.len,
               what.ptr, (unsigned)reply->code, (int)words.len, words.ptr);
    buf_drop(&words);
}

// Sends line and reads its reply, which must have one of the ok codes (0 ends them).
STATUS static enum status smtp_command(struct tmail_smtp *s, str line, const uint16_t *ok, str what,
                                struct smtp_reply *reply, struct tmail_err *err) {
    if (smtp_send(s, line, err) != status_ok || smtp_reply(s, reply, err) != status_ok) {
        buf_init(&reply->text, alloc_heap());
        return status_failed;
    }
    for (size_t i = 0; ok[i] != 0; i++) {
        if (ok[i] == reply->code) {
            return status_ok;
        }
    }
    smtp_said(reply, what, err);
    return status_failed;
}

// smtp_command, its reply not wanted.
STATUS static enum status smtp_command_only(struct tmail_smtp *s, str line, const uint16_t *ok, str what,
                                     struct tmail_err *err) {
    struct smtp_reply reply;
    enum status result = smtp_command(s, line, ok, what, &reply, err);
    buf_drop(&reply.text);
    return result;
}

static const uint16_t smtp_250[] = {250, 0};

enum status tmail_smtp_greeting(struct tmail_smtp *s, struct tmail_err *err) {
    struct smtp_reply reply;
    if (smtp_reply(s, &reply, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    if (reply.code != 220) {
        struct buf words;
        buf_init(&words, alloc_heap());
        tmail_one_line(buf_str(&reply.text), 200, &words);
        tmail_fail(err, tmail_class_number(tmail_class_smtp, reply.code), "the server isn't taking mail: %.*s",
                   (int)words.len, words.ptr);
        buf_drop(&words);
        result = status_failed;
    }
    buf_drop(&reply.text);
    return result;
}

static bool smtp_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

enum status tmail_smtp_ehlo(struct tmail_smtp *s, struct tmail_err *err) {
    struct smtp_reply reply;
    if (smtp_command(s, STR("EHLO [127.0.0.1]"), smtp_250, STR("EHLO"), &reply, err) != status_ok) {
        buf_drop(&reply.text);
        return status_failed;
    }
    tmail_bufs_drop(&s->extensions);
    str text = buf_str(&reply.text);
    size_t at = str_find(text, STR("\n"));
    struct buf upper;
    buf_init(&upper, alloc_heap());
    while (at < text.len) {
        at++;
        str rest = str_slice(text, at, text.len - at);
        size_t end = str_find(rest, STR("\n"));
        str line = str_slice(rest, 0, end);
        while (line.len > 0 && smtp_space(line.ptr[0])) {
            line = str_slice(line, 1, line.len - 1);
        }
        while (line.len > 0 && smtp_space(line.ptr[line.len - 1])) {
            line.len--;
        }
        buf_clear(&upper);
        for (size_t i = 0; i < line.len; i++) {
            char c = line.ptr[i];
            buf_put_byte(&upper, c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c);
        }
        tmail_bufs_push(&s->extensions, buf_str(&upper), alloc_heap());
        at += end;
    }
    buf_drop(&upper);
    buf_drop(&reply.text);
    return status_ok;
}

static bool smtp_has(const struct tmail_smtp *s, str extension) {
    for (size_t i = 0; i < s->extensions.len; i++) {
        str e = buf_str(&s->extensions.items[i]);
        if (str_eq(e, extension) ||
            (str_starts_with(e, extension) && e.len > extension.len && e.ptr[extension.len] == ' ')) {
            return true;
        }
    }
    return false;
}

// Whether EHLO's AUTH offers mechanism (split by spaces and =, as AUTH=LOGIN is written too).
static bool smtp_auth_mechanism(const struct tmail_smtp *s, str mechanism) {
    for (size_t i = 0; i < s->extensions.len; i++) {
        str e = buf_str(&s->extensions.items[i]);
        if (!str_starts_with(e, STR("AUTH"))) {
            continue;
        }
        str rest = str_slice(e, 4, e.len - 4);
        size_t start = 0;
        for (size_t j = 0; j <= rest.len; j++) {
            if (j == rest.len || rest.ptr[j] == ' ' || rest.ptr[j] == '=') {
                if (str_eq(str_slice(rest, start, j - start), mechanism)) {
                    return true;
                }
                start = j + 1;
            }
        }
    }
    return false;
}

STATUS static enum status smtp_starttls(struct tmail_smtp *s, struct tmail_err *err) {
    if (!smtp_has(s, STR("STARTTLS"))) {
        tmail_fail(err, TMAIL_CLASS(other), "the server can't encrypt the connection (no STARTTLS)");
        return status_failed;
    }
    static const uint16_t ready[] = {220, 0};
    if (smtp_command_only(s, STR("STARTTLS"), ready, STR("STARTTLS"), err) != status_ok) {
        return status_failed;
    }
    if (tmail_reader_buffered(&s->reader)) {
        tmail_fail(err, TMAIL_CLASS(other), "the server sent more than it should before TLS started");
        return status_failed;
    }
    return status_ok;
}

// A login the server didn't take: a 4xx is the server's for now, anything else a refusal.
static void smtp_refused(const struct smtp_reply *reply, struct tmail_err *err) {
    struct buf words;
    buf_init(&words, alloc_heap());
    tmail_one_line(buf_str(&reply->text), 200, &words);
    if (reply->code >= 400 && reply->code < 500) {
        tmail_fail(err, tmail_class_number(tmail_class_smtp, reply->code), "the server can't log in now: %.*s",
                   (int)words.len, words.ptr);
    } else {
        tmail_fail(err, TMAIL_CLASS(login_refused), "the server refused the login: %.*s", (int)words.len, words.ptr);
    }
    buf_drop(&words);
}

// Sends line, and reads a reply that must be want; else the login was refused.
STATUS static enum status smtp_step(struct tmail_smtp *s, str line, uint16_t want, struct tmail_err *err) {
    struct smtp_reply reply;
    if (smtp_send(s, line, err) != status_ok || smtp_reply(s, &reply, err) != status_ok) {
        return status_failed;
    }
    enum status result = status_ok;
    if (reply.code != want) {
        smtp_refused(&reply, err);
        result = status_failed;
    }
    buf_drop(&reply.text);
    return result;
}

static void smtp_base64(str verb, str plain, struct buf *out) {
    buf_clear(out);
    buf_put(out, verb);
    base64_encode(out, base64_standard, plain);
}

enum status tmail_smtp_login(struct tmail_smtp *s, str user, str secret, enum tmail_auth auth,
                             struct tmail_err *err) {
    if (tmail_check_login(user, secret, err) != status_ok) {
        return status_failed;
    }
    struct buf plain;
    buf_init(&plain, platform_secret_heap());
    struct buf line;
    buf_init(&line, platform_secret_heap());
    enum status result = status_ok;
    if (auth == tmail_auth_oauth2) {
        buf_format(&plain, "user=%.*s\x01" "auth=Bearer %.*s\x01\x01", (int)user.len, user.ptr, (int)secret.len,
                   secret.ptr);
        smtp_base64(STR("AUTH XOAUTH2 "), buf_str(&plain), &line);
        struct smtp_reply reply;
        result = smtp_send(s, buf_str(&line), err);
        if (result == status_ok) {
            result = smtp_reply(s, &reply, err);
        }
        if (result == status_ok && reply.code == 334) {
            buf_drop(&reply.text);
            result = smtp_send(s, STR(""), err);
            if (result == status_ok) {
                result = smtp_reply(s, &reply, err);
            }
        }
        if (result == status_ok) {
            if (reply.code != 235) {
                smtp_refused(&reply, err);
                result = status_failed;
            }
            buf_drop(&reply.text);
        }
    } else if (smtp_auth_mechanism(s, STR("PLAIN")) || !smtp_auth_mechanism(s, STR("LOGIN"))) {
        // A password: the tests' alone (GreenMail, the stand-ins); users sign in (ORD-362).
        buf_put_byte(&plain, '\0');
        buf_put(&plain, user);
        buf_put_byte(&plain, '\0');
        buf_put(&plain, secret);
        smtp_base64(STR("AUTH PLAIN "), buf_str(&plain), &line);
        result = smtp_step(s, buf_str(&line), 235, err);
    } else {
        static const uint16_t go_on[] = {334, 0};
        result = smtp_command_only(s, STR("AUTH LOGIN"), go_on, STR("AUTH LOGIN"), err);
        if (result == status_ok) {
            smtp_base64(STR(""), user, &line);
            result = smtp_step(s, buf_str(&line), 334, err);
        }
        if (result == status_ok) {
            smtp_base64(STR(""), secret, &line);
            result = smtp_step(s, buf_str(&line), 235, err);
        }
    }
    buf_drop(&line);
    buf_drop(&plain);
    return result;
}

static bool smtp_is_ascii(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if ((unsigned char)s.ptr[i] >= 0x80) {
            return false;
        }
    }
    return true;
}

void tmail_smtp_dot_stuffed(str message, struct buf *out) {
    buf_reserve(out, message.len + message.len / 50 + 5);
    bool line_start = true;
    for (size_t i = 0; i < message.len; i++) {
        char b = message.ptr[i];
        if (line_start && b == '.') {
            buf_put_byte(out, '.');
        }
        if (b == '\r') {
            buf_put(out, STR("\r\n"));
            if (i + 1 < message.len && message.ptr[i + 1] == '\n') {
                i++;
            }
            line_start = true;
        } else if (b == '\n') {
            buf_put(out, STR("\r\n"));
            line_start = true;
        } else {
            buf_put_byte(out, b);
            line_start = false;
        }
    }
    if (!line_start) {
        buf_put(out, STR("\r\n"));
    }
    buf_put(out, STR(".\r\n"));
}

// Checks the envelope's addresses, and says whether any needs SMTPUTF8.
STATUS static enum status smtp_envelope(str from, const str *to, size_t to_len, bool *utf8, struct tmail_err *err) {
    for (size_t i = 0; i <= to_len; i++) {
        str addr = i == 0 ? from : to[i - 1];
        if (!tmail_valid_address(addr)) {
            struct buf shown;
            buf_init(&shown, alloc_heap());
            tmail_one_line(addr, 80, &shown);
            tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't an email address", (int)shown.len, shown.ptr);
            buf_drop(&shown);
            return status_failed;
        }
    }
    if (to_len == 0) {
        tmail_fail(err, TMAIL_CLASS(other), "the message has no recipients");
        return status_failed;
    }
    *utf8 = !smtp_is_ascii(from);
    for (size_t i = 0; i < to_len; i++) {
        *utf8 = *utf8 || !smtp_is_ascii(to[i]);
    }
    return status_ok;
}

enum status tmail_smtp_send_mail(struct tmail_smtp *s, str from, const str *to, size_t to_len, str message,
                                 struct tmail_err *err) {
    bool utf8 = false;
    if (smtp_envelope(from, to, to_len, &utf8, err) != status_ok) {
        return status_failed;
    }
    if (utf8 && !smtp_has(s, STR("SMTPUTF8"))) {
        tmail_fail(err, TMAIL_CLASS(other), "the server can't take addresses with non-ASCII characters");
        return status_failed;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_format(&line, "MAIL FROM:<%.*s>", (int)from.len, from.ptr);
    if (smtp_has(s, STR("SIZE"))) {
        buf_format(&line, " SIZE=%zu", message.len);
    }
    if (smtp_has(s, STR("8BITMIME")) && !smtp_is_ascii(message)) {
        buf_put(&line, STR(" BODY=8BITMIME"));
    }
    if (utf8) {
        buf_put(&line, STR(" SMTPUTF8"));
    }
    enum status result = smtp_command_only(s, buf_str(&line), smtp_250, STR("the sender"), err);
    static const uint16_t taken[] = {250, 251, 0};
    struct buf shown;
    buf_init(&shown, alloc_heap());
    for (size_t i = 0; i < to_len && result == status_ok; i++) {
        buf_clear(&line);
        buf_format(&line, "RCPT TO:<%.*s>", (int)to[i].len, to[i].ptr);
        buf_clear(&shown);
        tmail_one_line(to[i], 80, &shown);
        result = smtp_command_only(s, buf_str(&line), taken, buf_str(&shown), err);
    }
    buf_drop(&shown);
    static const uint16_t go_on[] = {354, 0};
    if (result == status_ok) {
        result = smtp_command_only(s, STR("DATA"), go_on, STR("DATA"), err);
    }
    if (result == status_ok) {
        buf_clear(&line);
        tmail_smtp_dot_stuffed(message, &line);
        const str all = buf_str(&line);
        const size_t end = all.len - STR(".\r\n").len;
        result = tmail_reader_write(&s->reader, str_slice(all, 0, end), SMTP_DATA_TIMEOUT_MS, err);
        if (result == status_ok && s->ends != nullptr && !s->ends(s->ends_ctx)) {
            tmail_fail(err, TMAIL_CLASS(connection_lost), "it wasn't sent");
            result = status_failed;
        }
        if (result == status_ok) {
            s->given = true;
            result = tmail_reader_write(&s->reader, str_slice(all, end, all.len - end), SMTP_DATA_TIMEOUT_MS, err);
        }
        if (result != status_ok && err->class.kind == tmail_class_timeout) {
            tmail_fail(err, TMAIL_CLASS(timeout), "sending took too long");
        }
    }
    if (result == status_ok) {
        struct smtp_reply reply;
        result = smtp_reply_within(s, SMTP_DATA_TIMEOUT_MS, &reply, err);
        if (result == status_ok) {
            if (reply.code != 250) {
                s->given = false;
                smtp_said(&reply, STR("the server didn't take the message"), err);
                result = status_failed;
            }
            buf_drop(&reply.text);
        }
    }
    buf_drop(&line);
    return result;
}

enum status tmail_smtp_quit(struct tmail_smtp *s, struct tmail_err *err) {
    if (smtp_send(s, STR("QUIT"), err) != status_ok) {
        return status_failed;
    }
    struct smtp_reply reply;
    struct tmail_err ignored;
    if (smtp_reply(s, &reply, &ignored) == status_ok) {
        buf_drop(&reply.text);
    }
    return status_ok;
}

static bool smtp_offers_auth(const struct tmail_smtp *s) {
    for (size_t i = 0; i < s->extensions.len; i++) {
        if (str_starts_with(buf_str(&s->extensions.items[i]), STR("AUTH"))) {
            return true;
        }
    }
    return false;
}

enum status tmail_smtp_open(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                            struct tmail_smtp *s, struct tmail_err *err) {
    struct tmail_conn *conn = nullptr;
    *s = (struct tmail_smtp){0};
    if (tmail_connect(e, tmail_way_smtp, &conn, err) != status_ok) {
        return status_failed;
    }
    tmail_smtp_init(s, tmail_conn_io(conn));
    s->conn = conn;
    enum status result = tmail_smtp_greeting(s, err);
    if (result == status_ok) {
        result = tmail_smtp_ehlo(s, err);
    }
    if (result == status_ok && e->security == tmail_security_starttls) {
        result = smtp_starttls(s, err);
        if (result == status_ok) {
            result = tmail_start_tls(conn, e, err);
        }
        if (result == status_ok) {
            // A new reader over the encrypted connection, as the Rust's new Smtp.
            tmail_bufs_drop(&s->extensions);
            tmail_reader_drop(&s->reader);
            tmail_reader_init(&s->reader, tmail_conn_io(conn));
            result = tmail_smtp_ehlo(s, err);
        }
    }
    if (result == status_ok && smtp_offers_auth(s)) {
        result = tmail_smtp_login(s, user, secret, auth, err);
        if (result != status_ok) {
            tmail_err_context(err, STR("cannot log in to send"));
        }
    }
    if (result != status_ok) {
        tmail_smtp_drop(s);
    }
    return result;
}

enum status tmail_smtp_check(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                             struct tmail_err *err) {
    struct tmail_smtp s;
    if (tmail_smtp_open(e, user, secret, auth, &s, err) != status_ok) {
        return status_failed;
    }
    enum status result = tmail_smtp_quit(&s, err);
    tmail_smtp_drop(&s);
    return result;
}

enum status tmail_smtp_send(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth, str from,
                            const str *to, size_t to_len, str message, struct tmail_err *err) {
    struct tmail_smtp s;
    if (tmail_smtp_open(e, user, secret, auth, &s, err) != status_ok) {
        return status_failed;
    }
    enum status result = tmail_smtp_send_mail(&s, from, to, to_len, message, err);
    if (result == status_ok) {
        struct tmail_err ignored;
        (void)tmail_smtp_quit(&s, &ignored);
    }
    tmail_smtp_drop(&s);
    return result;
}
