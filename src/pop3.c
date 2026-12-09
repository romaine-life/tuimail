// pop3.rs, ported: a POP3 session (RFC 1939, CAPA and STLS from RFC 2449 and 2595, SASL PLAIN and
// XOAUTH2), every answer read with a time limit and capped.
#include "tmail.h"

// How long the server may take to answer a command.
#define POP3_TIMEOUT_MS 60'000u
// The longest status line read.
#define POP3_MAX_LINE ((size_t)8 << 10)
// The longest line inside a message: base64 without line breaks can be long, but not longer.
#define POP3_MAX_DATA_LINE ((size_t)4 << 20)
// The most a list (UIDL, LIST) may hold.
#define POP3_MAX_LIST ((size_t)16 << 20)

void tmail_pop3_init(struct tmail_pop3 *p, struct tmail_io io) {
    *p = (struct tmail_pop3){0};
    tmail_reader_init(&p->reader, io);
}

void tmail_pop3_drop(struct tmail_pop3 *p) {
    tmail_reader_drop(&p->reader);
    tmail_bufs_drop(&p->capabilities);
    tmail_conn_close(p->conn);
    *p = (struct tmail_pop3){0};
}

// What a status line was.
enum pop3_answer : uint8_t {
    pop3_ok,        // +OK
    pop3_said,      // -ERR, its words (one line, at most 200 characters) in the caller's said
    pop3_challenge, // a SASL challenge: "+" or "+ ..."
};

STATUS static enum status pop3_fail(struct tmail_pop3 *p, struct tmail_err *err) {
    (void)err;
    p->failure = tmail_pop3_failed;
    return status_failed;
}

// Reads a status line. A line that's none of them is "the server isn't speaking POP3".
STATUS static enum status pop3_answer(struct tmail_pop3 *p, enum pop3_answer *answer, struct buf *said,
                               struct tmail_err *err) {
    struct buf line;
    buf_init(&line, alloc_heap());
    enum tmail_line_failure why = tmail_line_other;
    enum status result = tmail_read_line(&p->reader, POP3_MAX_LINE, POP3_TIMEOUT_MS, &line, &why, err);
    if (result != status_ok) {
        if (why == tmail_line_timed_out) {
            tmail_fail(err, TMAIL_CLASS(timeout), "the POP3 server stopped answering");
        }
        buf_drop(&line);
        return pop3_fail(p, err);
    }
    str l = buf_str(&line);
    if (str_starts_with(l, STR("+OK"))) {
        *answer = pop3_ok;
    } else if (str_starts_with(l, STR("-ERR"))) {
        *answer = pop3_said;
        tmail_one_line(str_slice(l, 4, l.len - 4), 200, said);
    } else if (str_eq(l, STR("+")) || str_starts_with(l, STR("+ "))) {
        *answer = pop3_challenge;
    } else {
        tmail_fail(err, TMAIL_CLASS(protocol), "the server isn't speaking POP3");
        result = pop3_fail(p, err);
    }
    buf_drop(&line);
    return result;
}

// A status line that must be +OK or -ERR: the latter fails as "the POP3 server said: ...", the
// words left in said when it's given.
STATUS static enum status pop3_status_said(struct tmail_pop3 *p, struct buf *said, struct tmail_err *err) {
    enum pop3_answer answer = pop3_ok;
    struct buf words;
    buf_init(&words, alloc_heap());
    enum status result = pop3_answer(p, &answer, &words, err);
    if (result == status_ok && answer == pop3_said) {
        tmail_fail(err, TMAIL_CLASS(server_refused), "the POP3 server said: %.*s", (int)words.len, words.ptr);
        if (said != nullptr) {
            buf_put(said, buf_str(&words));
        }
        result = pop3_fail(p, err);
    } else if (result == status_ok && answer == pop3_challenge) {
        tmail_fail(err, TMAIL_CLASS(protocol), "the server isn't speaking POP3");
        result = pop3_fail(p, err);
    }
    buf_drop(&words);
    return result;
}

STATUS static enum status pop3_status(struct tmail_pop3 *p, struct tmail_err *err) {
    return pop3_status_said(p, nullptr, err);
}

STATUS static enum status pop3_send(struct tmail_pop3 *p, str line, struct tmail_err *err) {
    if (str_find(line, STR("\r")) < line.len || str_find(line, STR("\n")) < line.len) {
        tmail_fail(err, TMAIL_CLASS(other), "a POP3 command can't have a line break");
        return pop3_fail(p, err);
    }
    struct buf out;
    buf_init(&out, alloc_heap());
    buf_put(&out, line);
    buf_put(&out, STR("\r\n"));
    enum status result = tmail_reader_write(&p->reader, buf_str(&out), POP3_TIMEOUT_MS, err);
    buf_drop(&out);
    if (result != status_ok) {
        if (err->class.kind == tmail_class_timeout) {
            tmail_fail(err, TMAIL_CLASS(timeout), "the POP3 server stopped reading");
        }
        return pop3_fail(p, err);
    }
    return status_ok;
}

// Sends line and reads its status line.
STATUS static enum status pop3_command(struct tmail_pop3 *p, str line, struct buf *said, struct tmail_err *err) {
    if (pop3_send(p, line, err) != status_ok) {
        return status_failed;
    }
    return pop3_status_said(p, said, err);
}

// The lines of a multi-line answer, up to the "." that ends it, with dot-stuffing taken out, each
// ending in CRLF; at most max bytes, appended to out. One over max is read to its end without
// being kept, so the session stays in step, and is then too big. A line longer than
// POP3_MAX_DATA_LINE leaves the session out of step: a bad message, and the session must end.
STATUS static enum status pop3_data(struct tmail_pop3 *p, size_t max, struct buf *out, struct tmail_err *err) {
    struct buf data;
    buf_init(&data, alloc_heap());
    struct buf line;
    buf_init(&line, alloc_heap());
    bool too_big = false;
    enum status result = status_ok;
    for (;;) {
        buf_clear(&line);
        enum tmail_line_failure why = tmail_line_other;
        if (tmail_read_line(&p->reader, POP3_MAX_DATA_LINE, POP3_TIMEOUT_MS, &line, &why, err) != status_ok) {
            if (why == tmail_line_timed_out) {
                tmail_fail(err, TMAIL_CLASS(timeout), "the POP3 server stopped sending");
            }
            result = pop3_fail(p, err);
            if (why == tmail_line_too_long) {
                tmail_fail(err, TMAIL_CLASS(other), "a message has a line too long to read");
                p->failure = tmail_pop3_bad_message;
            }
            break;
        }
        str l = buf_str(&line);
        if (str_eq(l, STR("."))) {
            if (too_big) {
                tmail_fail(err, TMAIL_CLASS(other), "the message is too big");
                result = pop3_fail(p, err);
                p->failure = tmail_pop3_too_big;
            } else {
                buf_put(out, buf_str(&data));
            }
            break;
        }
        if (str_starts_with(l, STR("."))) {
            l = str_slice(l, 1, l.len - 1);
        }
        if (too_big || data.len + l.len + 2 > max) {
            too_big = true;
            buf_drop(&data);
            buf_init(&data, alloc_heap());
            continue;
        }
        buf_put(&data, l);
        buf_put(&data, STR("\r\n"));
    }
    buf_drop(&line);
    buf_drop(&data);
    return result;
}

// The next line of data at *at, without its CRLF (Rust's str::lines on lines that all end in one).
static bool pop3_next_line(str data, size_t *at, str *line) {
    if (*at >= data.len) {
        return false;
    }
    str rest = str_slice(data, *at, data.len - *at);
    size_t end = str_find(rest, STR("\n"));
    *line = str_slice(rest, 0, end);
    *at += end < rest.len ? end + 1 : rest.len;
    if (line->len > 0 && line->ptr[line->len - 1] == '\r') {
        line->len--;
    }
    return true;
}

static bool pop3_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

// The next word of s at *at, split by whitespace (Rust's split_whitespace).
static bool pop3_next_word(str s, size_t *at, str *word) {
    while (*at < s.len && pop3_space(s.ptr[*at])) {
        (*at)++;
    }
    if (*at >= s.len) {
        return false;
    }
    size_t start = *at;
    while (*at < s.len && !pop3_space(s.ptr[*at])) {
        (*at)++;
    }
    *word = str_slice(s, start, *at - start);
    return true;
}

static str pop3_trim(str s) {
    while (s.len > 0 && pop3_space(s.ptr[0])) {
        s = str_slice(s, 1, s.len - 1);
    }
    while (s.len > 0 && pop3_space(s.ptr[s.len - 1])) {
        s.len--;
    }
    return s;
}

// A whole decimal number no bigger than limit, as Rust's parse reads one (a leading + allowed).
static bool pop3_number(str s, uint64_t limit, uint64_t *out) {
    if (s.len > 0 && s.ptr[0] == '+') {
        s = str_slice(s, 1, s.len - 1);
    }
    if (s.len == 0) {
        return false;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(c - '0');
        if (value > (limit - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static void pop3_upper(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        buf_put_byte(out, c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c);
    }
}

enum status tmail_pop3_greeting(struct tmail_pop3 *p, struct tmail_err *err) {
    return pop3_status(p, err);
}

enum status tmail_pop3_capa(struct tmail_pop3 *p, struct tmail_err *err) {
    if (pop3_send(p, STR("CAPA"), err) != status_ok) {
        return status_failed;
    }
    tmail_bufs_drop(&p->capabilities);
    struct tmail_err ignored;
    if (pop3_status(p, &ignored) != status_ok) {
        return status_ok;
    }
    struct buf data;
    buf_init(&data, alloc_heap());
    enum status result = pop3_data(p, (size_t)64 << 10, &data, err);
    if (result == status_ok) {
        size_t at = 0;
        str line;
        struct buf upper;
        buf_init(&upper, alloc_heap());
        while (pop3_next_line(buf_str(&data), &at, &line)) {
            buf_clear(&upper);
            pop3_upper(pop3_trim(line), &upper);
            tmail_bufs_push(&p->capabilities, buf_str(&upper), alloc_heap());
        }
        buf_drop(&upper);
    }
    buf_drop(&data);
    return result;
}

static bool pop3_has(const struct tmail_pop3 *p, str capability) {
    for (size_t i = 0; i < p->capabilities.len; i++) {
        str c = buf_str(&p->capabilities.items[i]);
        if (str_eq(c, capability) ||
            (str_starts_with(c, capability) && c.len > capability.len && c.ptr[capability.len] == ' ')) {
            return true;
        }
    }
    return false;
}

static bool pop3_sasl(const struct tmail_pop3 *p, str mechanism) {
    for (size_t i = 0; i < p->capabilities.len; i++) {
        str c = buf_str(&p->capabilities.items[i]);
        if (!str_starts_with(c, STR("SASL "))) {
            continue;
        }
        str mechanisms = str_slice(c, 5, c.len - 5);
        size_t at = 0;
        str m;
        while (pop3_next_word(mechanisms, &at, &m)) {
            if (str_eq(m, mechanism)) {
                return true;
            }
        }
    }
    return false;
}

enum status tmail_pop3_stls(struct tmail_pop3 *p, struct tmail_err *err) {
    if (pop3_command(p, STR("STLS"), nullptr, err) != status_ok) {
        tmail_err_context(err, STR("the server won't start TLS (STLS)"));
        return status_failed;
    }
    if (tmail_reader_buffered(&p->reader)) {
        tmail_fail(err, TMAIL_CLASS(other), "the server sent more than it should before TLS started");
        return pop3_fail(p, err);
    }
    return status_ok;
}

// Whether a login's -ERR says the server can't let anyone in now (RFC 2449's IN-USE and
// LOGIN-DELAY, RFC 3206's SYS), not that the password is wrong: then it isn't forgotten.
static bool pop3_busy(str words) {
    struct buf upper;
    buf_init(&upper, alloc_heap());
    str trimmed = words;
    while (trimmed.len > 0 && pop3_space(trimmed.ptr[0])) {
        trimmed = str_slice(trimmed, 1, trimmed.len - 1);
    }
    pop3_upper(trimmed, &upper);
    str u = buf_str(&upper);
    bool busy = str_starts_with(u, STR("[IN-USE]")) || str_starts_with(u, STR("[LOGIN-DELAY]")) ||
                str_starts_with(u, STR("[SYS/"));
    buf_drop(&upper);
    return busy;
}

static void pop3_base64_command(str verb, str plain, struct buf *out) {
    buf_put(out, verb);
    tmail_base64_encode(tmail_base64_standard, plain, out);
}

// The login's exchange; a -ERR's words in said.
STATUS static enum status pop3_login_exchange(struct tmail_pop3 *p, str user, str secret, enum tmail_auth auth,
                                       struct buf *said, struct tmail_err *err) {
    struct buf plain;
    buf_init(&plain, alloc_heap());
    struct buf line;
    buf_init(&line, alloc_heap());
    enum status result = status_ok;
    if (auth == tmail_auth_oauth2) {
        buf_format(&plain, "user=%.*s\x01" "auth=Bearer %.*s\x01\x01", (int)user.len, user.ptr, (int)secret.len,
                   secret.ptr);
        pop3_base64_command(STR("AUTH XOAUTH2 "), buf_str(&plain), &line);
        result = pop3_send(p, buf_str(&line), err);
        enum pop3_answer answer = pop3_ok;
        struct buf words;
        buf_init(&words, alloc_heap());
        if (result == status_ok) {
            result = pop3_answer(p, &answer, &words, err);
        }
        if (result == status_ok && answer == pop3_challenge) {
            result = pop3_send(p, STR(""), err);
            if (result == status_ok) {
                result = pop3_status_said(p, said, err);
            }
        } else if (result == status_ok && answer == pop3_said) {
            tmail_fail(err, TMAIL_CLASS(server_refused), "the POP3 server said: %.*s", (int)words.len, words.ptr);
            buf_put(said, buf_str(&words));
            result = pop3_fail(p, err);
        }
        buf_drop(&words);
    } else if (!pop3_has(p, STR("USER")) && pop3_sasl(p, STR("PLAIN"))) {
        buf_put_byte(&plain, '\0');
        buf_put(&plain, user);
        buf_put_byte(&plain, '\0');
        buf_put(&plain, secret);
        pop3_base64_command(STR("AUTH PLAIN "), buf_str(&plain), &line);
        result = pop3_command(p, buf_str(&line), said, err);
    } else {
        buf_put(&line, STR("USER "));
        buf_put(&line, user);
        result = pop3_command(p, buf_str(&line), said, err);
        if (result == status_ok) {
            buf_clear(&line);
            buf_put(&line, STR("PASS "));
            buf_put(&line, secret);
            result = pop3_command(p, buf_str(&line), said, err);
        }
    }
    buf_drop(&line);
    buf_drop(&plain);
    return result;
}

enum status tmail_pop3_login(struct tmail_pop3 *p, str user, str secret, enum tmail_auth auth,
                             struct tmail_err *err) {
    if (tmail_check_login(user, secret, err) != status_ok) {
        return pop3_fail(p, err);
    }
    struct buf said;
    buf_init(&said, alloc_heap());
    enum status result = pop3_login_exchange(p, user, secret, auth, &said, err);
    if (result != status_ok && err->class.kind == tmail_class_server_refused && !pop3_busy(buf_str(&said))) {
        tmail_fail(err, TMAIL_CLASS(login_refused), "the server refused the login: %.*s", (int)said.len, said.ptr);
    }
    buf_drop(&said);
    return result;
}

void tmail_pop3_ids_drop(struct tmail_pop3_ids *ids) {
    for (size_t i = 0; i < ids->len; i++) {
        buf_drop(&ids->items[i].id);
    }
    if (ids->a != nullptr) {
        ALLOC_DROP(ids->a, ids->items, ids->cap);
    }
    *ids = (struct tmail_pop3_ids){0};
}

// A unique id as RFC 1939 allows: 1 to 70 printable characters.
static bool pop3_valid_uid(str id) {
    if (id.len < 1 || id.len > 70) {
        return false;
    }
    for (size_t i = 0; i < id.len; i++) {
        unsigned char b = (unsigned char)id.ptr[i];
        if (b < 0x21 || b > 0x7E) {
            return false;
        }
    }
    return true;
}

// The sets UIDL's numbers and ids are checked against: open addressing, a power of two of slots.
struct pop3_seen {
    str *ids;        // .ptr nullptr: empty
    uint64_t *numbers; // n + 1; 0: empty
    size_t cap;
};

static uint64_t pop3_hash(str s) {
    uint64_t h = 0xCBF29CE484222325u;
    for (size_t i = 0; i < s.len; i++) {
        h = (h ^ (unsigned char)s.ptr[i]) * 0x100000001B3u;
    }
    return h;
}

// Adds n and id; false if either was there already (and then neither is added).
static bool pop3_seen_add(struct pop3_seen *seen, uint32_t n, str id) {
    size_t mask = seen->cap - 1;
    size_t i = (size_t)(((uint64_t)n * 0x9E3779B97F4A7C15u) >> 32) & mask;
    while (seen->numbers[i] != 0 && seen->numbers[i] != (uint64_t)n + 1) {
        i = (i + 1) & mask;
    }
    size_t j = (size_t)pop3_hash(id) & mask;
    while (seen->ids[j].ptr != nullptr && !str_eq(seen->ids[j], id)) {
        j = (j + 1) & mask;
    }
    if (seen->numbers[i] != 0 || seen->ids[j].ptr != nullptr) {
        return false;
    }
    seen->numbers[i] = (uint64_t)n + 1;
    seen->ids[j] = id;
    return true;
}

enum status tmail_pop3_uidl(struct tmail_pop3 *p, struct tmail_pop3_ids *out, struct tmail_err *err) {
    if (pop3_command(p, STR("UIDL"), nullptr, err) != status_ok) {
        tmail_err_context(err, STR("the server can't list its messages' ids (UIDL)"));
        return status_failed;
    }
    struct buf data;
    buf_init(&data, alloc_heap());
    if (pop3_data(p, POP3_MAX_LIST, &data, err) != status_ok) {
        buf_drop(&data);
        return status_failed;
    }
    str text = buf_str(&data);
    // Room for every line, at most a listing's worth, at most half full.
    size_t lines = 0;
    for (size_t i = 0; i < text.len; i++) {
        lines += text.ptr[i] == '\n';
    }
    if (lines > TMAIL_POP3_MAX_IDS + 1) {
        lines = TMAIL_POP3_MAX_IDS + 1;
    }
    struct pop3_seen seen = {.cap = 16};
    while (seen.cap < lines * 2) {
        seen.cap *= 2;
    }
    seen.ids = ALLOC_ZEROED(alloc_heap(), str, seen.cap);
    seen.numbers = ALLOC_ZEROED(alloc_heap(), uint64_t, seen.cap);
    enum status result = status_ok;
    size_t listed = 0;
    size_t at = 0;
    str line;
    while (pop3_next_line(text, &at, &line)) {
        size_t word_at = 0;
        str number;
        str id;
        uint64_t n = 0;
        if (!pop3_next_word(line, &word_at, &number) || !pop3_next_word(line, &word_at, &id)) {
            continue;
        }
        if (pop3_number(number, UINT32_MAX, &n) && pop3_valid_uid(id) && pop3_seen_add(&seen, (uint32_t)n, id)) {
            struct tmail_pop3_id *item = DECL_PUSH(*out, alloc_heap());
            item->n = (uint32_t)n;
            buf_init(&item->id, alloc_heap());
            buf_put(&item->id, id);
            listed++;
        }
        if (listed > TMAIL_POP3_MAX_IDS) {
            tmail_fail(err, TMAIL_CLASS(other),
                       "the server lists more than %u messages: tuimail reads at most that many", TMAIL_POP3_MAX_IDS);
            result = pop3_fail(p, err);
            break;
        }
    }
    ALLOC_DROP(alloc_heap(), seen.ids, seen.cap);
    ALLOC_DROP(alloc_heap(), seen.numbers, seen.cap);
    buf_drop(&data);
    return result;
}

enum status tmail_pop3_list(struct tmail_pop3 *p, struct tmail_pop3_sizes *out, struct tmail_err *err) {
    if (pop3_command(p, STR("LIST"), nullptr, err) != status_ok) {
        return status_failed;
    }
    struct buf data;
    buf_init(&data, alloc_heap());
    enum status result = pop3_data(p, POP3_MAX_LIST, &data, err);
    size_t at = 0;
    str line;
    while (result == status_ok && pop3_next_line(buf_str(&data), &at, &line)) {
        size_t word_at = 0;
        str number;
        str size;
        uint64_t n = 0;
        uint64_t bytes = 0;
        if (pop3_next_word(line, &word_at, &number) && pop3_number(number, UINT32_MAX, &n) &&
            pop3_next_word(line, &word_at, &size) && pop3_number(size, UINT64_MAX, &bytes)) {
            *DECL_PUSH(*out, alloc_heap()) = (struct tmail_pop3_size){.n = (uint32_t)n, .size = bytes};
        }
    }
    buf_drop(&data);
    return result;
}

enum status tmail_pop3_retr(struct tmail_pop3 *p, uint32_t n, size_t max, struct buf *out, struct tmail_err *err) {
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_format(&line, "RETR %u", (unsigned)n);
    enum status result = pop3_command(p, buf_str(&line), nullptr, err);
    buf_drop(&line);
    if (result != status_ok) {
        return status_failed;
    }
    return pop3_data(p, max, out, err);
}

enum status tmail_pop3_dele(struct tmail_pop3 *p, uint32_t n, struct tmail_err *err) {
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_format(&line, "DELE %u", (unsigned)n);
    enum status result = pop3_command(p, buf_str(&line), nullptr, err);
    buf_drop(&line);
    return result;
}

enum status tmail_pop3_quit(struct tmail_pop3 *p, struct tmail_err *err) {
    return pop3_command(p, STR("QUIT"), nullptr, err);
}

enum status tmail_pop3_connect(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                               struct tmail_pop3 *p, struct tmail_err *err) {
    struct tmail_conn *conn = nullptr;
    *p = (struct tmail_pop3){0};
    if (tmail_connect(e, &conn, err) != status_ok) {
        return status_failed;
    }
    tmail_pop3_init(p, tmail_conn_io(conn));
    p->conn = conn;
    enum status result = tmail_pop3_greeting(p, err);
    if (result == status_ok && e->security == tmail_security_starttls) {
        result = tmail_pop3_stls(p, err);
        if (result == status_ok) {
            result = tmail_start_tls(conn, e, err);
        }
        if (result == status_ok) {
            // A new reader over the encrypted connection, as the Rust's new Pop3.
            tmail_reader_drop(&p->reader);
            tmail_reader_init(&p->reader, tmail_conn_io(conn));
        }
    }
    if (result == status_ok) {
        result = tmail_pop3_capa(p, err);
    }
    if (result == status_ok) {
        result = tmail_pop3_login(p, user, secret, auth, err);
    }
    if (result != status_ok) {
        tmail_pop3_drop(p);
    }
    return result;
}
