// imap.rs, ported, with a client of tuimail's own in place of async-imap 0.12 (RFC 3501 and the
// extensions tuimail uses: IDLE, MOVE, UIDPLUS, SPECIAL-USE, XOAUTH2). Commands are written as
// async-imap wrote them; responses are read whole (literals and all) within the command's time
// limit, each capped, and only what tuimail asked for is kept.
#include "tmail.h"

#include <platform/core.h>
#include <platform/secret.h>
#include <stdio.h>
#include <stdlib.h>

// Fetching a message's text may take longer than a command.
#define IMAP_BODY_TIMEOUT_MS 300'000u
// The most flags one check reads back.
#define IMAP_MAX_FLAGS ((size_t)100'000)
// The most keywords read for one message, or one folder's PERMANENTFLAGS.
#define IMAP_MAX_KEYWORDS ((size_t)100)
// UIDs per command, so no command line gets too long.
#define IMAP_UIDS_PER_COMMAND ((size_t)400)
// The most folders listed.
#define IMAP_MAX_FOLDERS ((size_t)2000)
// The longest line of a response, and the most a response other than a FETCH's holds in literals.
#define IMAP_MAX_LINE ((size_t)16 << 20U)
#define IMAP_MAX_LITERALS ((size_t)16 << 20U)
// The most a command's responses hold together: a server can send small ones, or one of many lines, with no end.
#define IMAP_MAX_ANSWER ((size_t)64 << 20U)
// The most words kept of one parenthesized list.
#define IMAP_MAX_WORDS ((size_t)1000)
// How long LOGOUT is waited on.
#define IMAP_LOGOUT_MS 5'000u
// How long the answer to IDLE's end may take: past it the connection is gone, though nothing said so.
#define IMAP_DONE_MS 20'000u

// The headers fetched for the list.
#define IMAP_HEADER_FIELDS                                                                                             \
    "BODY.PEEK[HEADER.FIELDS (FROM TO CC SUBJECT DATE MESSAGE-ID IN-REPLY-TO REFERENCES CONTENT-TYPE)]"

void tmail_imap_init(struct tmail_imap *im, struct tmail_io io) {
    *im = (struct tmail_imap){0};
    tmail_reader_init(&im->reader, io);
}

void tmail_imap_drop(struct tmail_imap *im) {
    tmail_reader_drop(&im->reader);
    tmail_conn_close(im->conn);
    *im = (struct tmail_imap){0};
}

void tmail_imap_restart(struct tmail_imap *im, struct tmail_io io) {
    tmail_reader_drop(&im->reader);
    tmail_reader_init(&im->reader, io);
    im->sent = 0;
}

bool tmail_imap_said(const struct tmail_err *err) {
    return err->class.kind == tmail_class_server_refused;
}

// --- Text -----------------------------------------------------------------------------------------

static char imap_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

static bool imap_eq_nocase(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        if (imap_upper(a.ptr[i]) != imap_upper(b.ptr[i])) {
            return false;
        }
    }
    return true;
}

// Lower case by Unicode's simple mappings (Rust's to_lowercase), appended.
static void imap_lower(str s, struct buf *out) {
    tmail_to_lower(s, out);
}

// s as a quoted string, async-imap's quote!: \ and " escaped. Appended.
static void imap_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == '\\' || s.ptr[i] == '"') {
            buf_put_byte(out, '\\');
        }
        buf_put_byte(out, s.ptr[i]);
    }
    buf_put_byte(out, '"');
}

// --- Commands and their time limits ------------------------------------------------------------------

// A command under way: its name for errors, when its time is up, its tag, and how much more a
// response may hold in literals, and all its responses together in all.
struct imap_cmd {
    const char *what;
    uint64_t deadline;
    char tag[8];
    size_t literal_cap;
    size_t left;
};

static struct imap_cmd imap_cmd_new(const char *what, uint64_t ms) {
    return (struct imap_cmd){.what = what,
                             .deadline = platform_timer_ms() + ms,
                             .literal_cap = IMAP_MAX_LITERALS,
                             .left = IMAP_MAX_ANSWER};
}

// What's left of the command's time, at least 1 ms; *over once it's passed.
static uint64_t imap_left(const struct imap_cmd *cmd, bool *over) {
    uint64_t now = platform_timer_ms();
    *over = now >= cmd->deadline;
    return *over ? 1 : cmd->deadline - now;
}

static str imap_tag(const struct imap_cmd *cmd) {
    return str_from(cmd->tag);
}

// The command's time ran out: "<what>: the server stopped answering".
static void imap_timed_out(const struct imap_cmd *cmd, struct tmail_err *err) {
    tmail_fail(err, TMAIL_CLASS(timeout), "%s: the server stopped answering", cmd->what);
}

// The server said no: "<what>: <words>" on one line (the Rust's Said), classed by its code.
static void imap_said(const struct imap_cmd *cmd, str words, struct tmail_err *err) {
    struct buf line;
    buf_init(&line, alloc_heap());
    tmail_one_line(words, 300, &line);
    tmail_fail(err, tmail_class_word(tmail_class_server_refused, tmail_imap_code(buf_str(&line))), "%s: %.*s",
               cmd->what, (int)line.len, line.ptr);
    buf_drop(&line);
}

// A string tuimail won't put in a command (async-imap's validate): it would end the line.
STATUS static enum status imap_valid(const struct imap_cmd *cmd, str s, struct tmail_err *err) {
    size_t lf = str_find(s, STR("\n"));
    size_t cr = str_find(s, STR("\r"));
    if (lf < s.len || cr < s.len) {
        // As the Rust worded it, its line break made a space by one_line.
        imap_said(cmd, STR("validate: invalid character in input: ' '"), err);
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status imap_write(struct tmail_imap *im, struct imap_cmd *cmd, str bytes, struct tmail_err *err) {
    bool over = false;
    uint64_t left = imap_left(cmd, &over);
    if (over) {
        imap_timed_out(cmd, err);
        return status_failed;
    }
    if (tmail_reader_write(&im->reader, bytes, left, err) != status_ok) {
        if (err->class.kind == tmail_class_timeout) {
            imap_timed_out(cmd, err);
        } else {
            tmail_err_context(err, str_from(cmd->what));
        }
        return status_failed;
    }
    return status_ok;
}

// Sends command under the next tag.
STATUS static enum status imap_send(struct tmail_imap *im, struct imap_cmd *cmd, str command, struct tmail_err *err) {
    im->sent++;
    (void)snprintf(cmd->tag, sizeof cmd->tag, "A%04u", (unsigned)(im->sent % 10'000));
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, imap_tag(cmd));
    buf_put_byte(&line, ' ');
    buf_put(&line, command);
    buf_put(&line, STR("\r\n"));
    enum status result = imap_write(im, cmd, buf_str(&line), err);
    buf_drop(&line);
    return result;
}

// A failed read, worded for the command.
static void imap_read_failed(const struct imap_cmd *cmd, enum tmail_line_failure why, struct tmail_err *err) {
    switch (why) {
    case tmail_line_timed_out:
        imap_timed_out(cmd, err);
        return;
    case tmail_line_closed:
        tmail_fail(err, TMAIL_CLASS(connection_lost), "%s: connection lost", cmd->what);
        return;
    case tmail_line_too_long:
    case tmail_line_other:
        break;
    }
    tmail_err_context(err, str_from(cmd->what));
}

// Whether a response's line can't end in a literal: a continuation or a status response (OK, NO,
// BAD, BYE, PREAUTH), whose text is the server's words, braces and all.
static bool imap_text_line(str line) {
    if (str_starts_with(line, STR("+"))) {
        return true;
    }
    size_t space = str_find(line, STR(" "));
    if (space == line.len) {
        return false;
    }
    str rest = str_slice(line, space + 1, line.len - space - 1);
    size_t end = str_find(rest, STR(" "));
    str word = str_slice(rest, 0, end);
    return imap_eq_nocase(word, STR("OK")) || imap_eq_nocase(word, STR("NO")) || imap_eq_nocase(word, STR("BAD")) ||
           imap_eq_nocase(word, STR("BYE")) || imap_eq_nocase(word, STR("PREAUTH"));
}

// The size of the literal a line ends with ({n} or {n+}); false when it ends with none.
static bool imap_literal_at_end(str line, size_t *n) {
    if (line.len < 3 || line.ptr[line.len - 1] != '}') {
        return false;
    }
    size_t end = line.len - 1;
    if (line.ptr[end - 1] == '+') {
        end--;
    }
    size_t start = end;
    while (start > 0 && line.ptr[start - 1] >= '0' && line.ptr[start - 1] <= '9') {
        start--;
    }
    if (start == end || start == 0 || line.ptr[start - 1] != '{' || end - start > 12) {
        return false;
    }
    size_t value = 0;
    for (size_t i = start; i < end; i++) {
        value = value * 10 + (size_t)(line.ptr[i] - '0');
    }
    *n = value;
    return true;
}

// The next response, as the server sent it (lines ending in CRLF, literals inline), into raw
// (emptied first). Literals together may hold at most cmd->literal_cap bytes, and what's read
// cmd->left: past either, the server sent more than was asked for. *partial says whether anything
// of it was read when it failed.
STATUS static enum status imap_next_partial(struct tmail_imap *im, struct imap_cmd *cmd, struct buf *raw,
                                            bool *partial, struct tmail_err *err) {
    buf_clear(raw);
    *partial = false;
    size_t literals = 0;
    for (;;) {
        size_t start = raw->len;
        bool over = false;
        uint64_t left = imap_left(cmd, &over);
        enum tmail_line_failure why = tmail_line_timed_out;
        if (over) {
            imap_timed_out(cmd, err);
            return status_failed;
        }
        if (tmail_read_line(&im->reader, IMAP_MAX_LINE, left, raw, &why, err) != status_ok) {
            *partial = raw->len > 0;
            imap_read_failed(cmd, why, err);
            return status_failed;
        }
        buf_put(raw, STR("\r\n")); // raw may move: line is taken after
        str line = str_slice(buf_str(raw), start, raw->len - start - 2);
        size_t read = raw->len - start;
        bool more = read > cmd->left;
        cmd->left -= more ? cmd->left : read;
        size_t n = 0;
        if (!more && start == 0 && imap_text_line(line)) {
            return status_ok;
        }
        if (!more && !imap_literal_at_end(line, &n)) {
            return status_ok;
        }
        if (more || n > cmd->literal_cap - literals || n > cmd->left) {
            *partial = true;
            tmail_fail(err, TMAIL_CLASS(other), "the server sent more than was asked for");
            return status_failed;
        }
        literals += n;
        cmd->left -= n;
        over = false;
        left = imap_left(cmd, &over);
        if (over || tmail_read_exact(&im->reader, n, left, raw, &why, err) != status_ok) {
            *partial = true;
            if (over) {
                imap_timed_out(cmd, err);
            } else {
                imap_read_failed(cmd, why, err);
            }
            return status_failed;
        }
    }
}

STATUS static enum status imap_next(struct tmail_imap *im, struct imap_cmd *cmd, struct buf *raw,
                                    struct tmail_err *err) {
    bool partial = false;
    return imap_next_partial(im, cmd, raw, &partial, err);
}

// --- Reading a response ---------------------------------------------------------------------------

// A response read a piece at a time. Its bytes are the response's own, so quoted strings are
// unescaped where they are.
struct imap_lex {
    char *p;
    size_t len;
    size_t at;
};

static struct imap_lex imap_lex_of(struct buf *raw, size_t at) {
    return (struct imap_lex){.p = raw->ptr, .len = raw->len, .at = at};
}

static bool imap_lex_end(const struct imap_lex *lx) {
    return lx->at >= lx->len || lx->p[lx->at] == '\r' || lx->p[lx->at] == '\n';
}

static char imap_lex_peek(const struct imap_lex *lx) {
    return imap_lex_end(lx) ? '\0' : lx->p[lx->at];
}

static void imap_lex_spaces(struct imap_lex *lx) {
    while (lx->at < lx->len && lx->p[lx->at] == ' ') {
        lx->at++;
    }
}

static bool imap_lex_take(struct imap_lex *lx, char c) {
    imap_lex_spaces(lx);
    if (imap_lex_peek(lx) != c) {
        return false;
    }
    lx->at++;
    return true;
}

// The rest of the line.
static str imap_lex_rest(const struct imap_lex *lx) {
    size_t end = lx->at;
    while (end < lx->len && lx->p[end] != '\r' && lx->p[end] != '\n') {
        end++;
    }
    return (str){&lx->p[lx->at], end - lx->at};
}

// A word: an atom, a number, a flag (\Seen, \*), or a fetch item's name with its section
// (BODY[HEADER.FIELDS (FROM)]<0>): up to a space, a parenthesis or the line's end.
static bool imap_lex_word(struct imap_lex *lx, str *out) {
    imap_lex_spaces(lx);
    size_t start = lx->at;
    while (!imap_lex_end(lx)) {
        char c = lx->p[lx->at];
        if (c == ' ' || c == '(' || c == ')' || ((c == '"' || c == '{') && lx->at == start)) {
            break;
        }
        lx->at++;
        if (c == '[') {
            while (!imap_lex_end(lx) && lx->p[lx->at] != ']') {
                lx->at++;
            }
            if (!imap_lex_end(lx)) {
                lx->at++;
            }
        }
    }
    *out = (str){&lx->p[start], lx->at - start};
    return out->len > 0;
}

static bool imap_number(str s, uint64_t limit, uint64_t *out) {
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

static bool imap_lex_u32(struct imap_lex *lx, uint32_t *out) {
    str word;
    uint64_t n = 0;
    if (!imap_lex_word(lx, &word) || !imap_number(word, UINT32_MAX, &n)) {
        return false;
    }
    *out = (uint32_t)n;
    return true;
}

// A string: quoted (unescaped where it is), a literal, an atom, or NIL (*nil, out empty).
static bool imap_lex_string(struct imap_lex *lx, str *out, bool *nil) {
    imap_lex_spaces(lx);
    *nil = false;
    char c = imap_lex_peek(lx);
    if (c == '"') {
        lx->at++;
        size_t start = lx->at;
        size_t to = start;
        while (!imap_lex_end(lx) && lx->p[lx->at] != '"') {
            if (lx->p[lx->at] == '\\' && lx->at + 1 < lx->len) {
                lx->at++;
            }
            lx->p[to++] = lx->p[lx->at++];
        }
        if (imap_lex_peek(lx) != '"') {
            return false;
        }
        lx->at++;
        *out = (str){&lx->p[start], to - start};
        return true;
    }
    if (c == '{') {
        size_t at = lx->at + 1;
        size_t n = 0;
        size_t digits = 0;
        while (at < lx->len && lx->p[at] >= '0' && lx->p[at] <= '9' && digits < 13) {
            n = n * 10 + (size_t)(lx->p[at] - '0');
            at++;
            digits++;
        }
        if (at < lx->len && lx->p[at] == '+') {
            at++;
        }
        if (digits == 0 || at + 3 > lx->len || lx->p[at] != '}' || lx->p[at + 1] != '\r' || lx->p[at + 2] != '\n' ||
            n > lx->len - (at + 3)) {
            return false;
        }
        at += 3;
        *out = (str){&lx->p[at], n};
        lx->at = at + n;
        return true;
    }
    if (!imap_lex_word(lx, out)) {
        return false;
    }
    if (imap_eq_nocase(*out, STR("NIL"))) {
        *nil = true;
        *out = (str){0};
    }
    return true;
}

// Skips one value of any kind: a string, a word, or a parenthesized list of them.
static bool imap_lex_skip(struct imap_lex *lx, size_t depth) {
    imap_lex_spaces(lx);
    if (imap_lex_peek(lx) == '(') {
        if (depth > 100) {
            return false;
        }
        lx->at++;
        for (;;) {
            if (imap_lex_take(lx, ')')) {
                return true;
            }
            if (imap_lex_end(lx) || !imap_lex_skip(lx, depth + 1)) {
                return false;
            }
        }
    }
    str s;
    bool nil = false;
    return imap_lex_string(lx, &s, &nil);
}

// A parenthesized list of words (flags, attributes), each appended to out, IMAP_MAX_WORDS at most; false when it
// isn't one.
static bool imap_lex_words(struct imap_lex *lx, struct tmail_strs *out) {
    if (!imap_lex_take(lx, '(')) {
        return false;
    }
    for (;;) {
        if (imap_lex_take(lx, ')')) {
            return true;
        }
        str word;
        if (!imap_lex_word(lx, &word)) {
            return false;
        }
        if (out->len < IMAP_MAX_WORDS) {
            *DECL_PUSH(*out, alloc_heap()) = word;
        }
    }
}

// The kind of a response, and where what follows it starts.
enum imap_kind : uint8_t {
    imap_untagged,     // "* ..."
    imap_continuation, // "+ ..."
    imap_tagged,       // "<tag> ..."
};

static enum imap_kind imap_kind_of(struct buf *raw, struct imap_lex *lx, str *tag) {
    *lx = imap_lex_of(raw, 0);
    *tag = (str){0};
    if (imap_lex_peek(lx) == '+') {
        lx->at++;
        imap_lex_spaces(lx);
        return imap_continuation;
    }
    if (imap_lex_peek(lx) == '*') {
        lx->at++;
        imap_lex_spaces(lx);
        return imap_untagged;
    }
    (void)imap_lex_word(lx, tag);
    imap_lex_spaces(lx);
    return imap_tagged;
}

// Whether raw ends the command: its tagged response, which must be OK. A NO or BAD fails as the
// server's words ("<what>: no response: ..."); a response with another tag is passed over.
STATUS static enum status imap_done(const struct imap_cmd *cmd, struct buf *raw, bool *done, struct tmail_err *err) {
    *done = false;
    struct imap_lex lx;
    str tag;
    if (imap_kind_of(raw, &lx, &tag) != imap_tagged || !str_eq(tag, imap_tag(cmd))) {
        return status_ok;
    }
    *done = true;
    str status;
    if (!imap_lex_word(&lx, &status)) {
        status = (str){0};
    }
    imap_lex_spaces(&lx);
    str words = imap_lex_rest(&lx);
    struct buf said;
    buf_init(&said, alloc_heap());
    enum status result = status_failed;
    if (imap_eq_nocase(status, STR("OK"))) {
        result = status_ok;
    } else if (imap_eq_nocase(status, STR("NO"))) {
        buf_put(&said, STR("no response: "));
        buf_put(&said, words);
        imap_said(cmd, buf_str(&said), err);
    } else if (imap_eq_nocase(status, STR("BAD"))) {
        buf_put(&said, STR("bad response: "));
        buf_put(&said, words);
        imap_said(cmd, buf_str(&said), err);
    } else {
        tmail_fail(err, TMAIL_CLASS(protocol), "%s: the server isn't speaking IMAP", cmd->what);
    }
    buf_drop(&said);
    return result;
}

// Reads to the command's end, passing over what else the server says.
STATUS static enum status imap_finish(struct tmail_imap *im, struct imap_cmd *cmd, struct tmail_err *err) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = status_ok;
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(cmd, &raw, &done, err);
        }
    }
    buf_drop(&raw);
    return result;
}

// Waits for the server's go-ahead to a literal, or its no (a folder that isn't there: TRYCREATE). An OK without one is
// a failure too: refused says what wasn't done.
STATUS static enum status imap_go_ahead(struct tmail_imap *im, struct imap_cmd *cmd, str refused,
                                        struct tmail_err *err) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    enum status result = status_ok;
    bool done = false;
    for (bool ready = false; !ready && !done && result == status_ok;) {
        result = imap_next(im, cmd, &answer, err);
        if (result == status_ok) {
            result = imap_done(cmd, &answer, &done, err);
        }
        struct imap_lex lx;
        str tag;
        ready = result == status_ok && imap_kind_of(&answer, &lx, &tag) == imap_continuation;
    }
    buf_drop(&answer);
    if (result == status_ok && done) {
        imap_said(cmd, refused, err);
        return status_failed;
    }
    return result;
}

// Sends command and reads to its end: async-imap's run_command_and_check_ok.
STATUS static enum status imap_simple(struct tmail_imap *im, const char *what, uint64_t ms, str command,
                                      struct tmail_err *err) {
    struct imap_cmd cmd = imap_cmd_new(what, ms);
    if (imap_send(im, &cmd, command, err) != status_ok) {
        return status_failed;
    }
    return imap_finish(im, &cmd, err);
}

// --- Logging in -----------------------------------------------------------------------------------

enum status tmail_imap_greeting(struct tmail_imap *im, str shown, struct tmail_err *err) {
    struct imap_cmd cmd = imap_cmd_new("greeting", TMAIL_IMAP_TIMEOUT_MS);
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = imap_next(im, &cmd, &raw, err);
    if (result != status_ok) {
        if (err->class.kind == tmail_class_timeout) {
            tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't greet", (int)shown.len, shown.ptr);
        } else if (err->class.kind == tmail_class_connection_lost) {
            tmail_fail(err, TMAIL_CLASS(connection_lost), "%.*s closed the connection", (int)shown.len, shown.ptr);
        }
    } else {
        struct imap_lex lx;
        str tag;
        str status;
        if (imap_kind_of(&raw, &lx, &tag) == imap_untagged && imap_lex_word(&lx, &status) &&
            imap_eq_nocase(status, STR("BYE"))) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s isn't taking connections", (int)shown.len, shown.ptr);
            result = status_failed;
        }
    }
    buf_drop(&raw);
    return result;
}

enum status tmail_imap_starttls(struct tmail_imap *im, struct tmail_err *err) {
    return imap_simple(im, "STARTTLS", TMAIL_IMAP_TIMEOUT_MS, STR("STARTTLS"), err);
}

bool tmail_imap_wrong_password(str words) {
    struct buf upper;
    buf_init(&upper, alloc_heap());
    for (size_t i = 0; i < words.len; i++) {
        buf_put_byte(&upper, imap_upper(words.ptr[i]));
    }
    // The last two are Google's: so many connections, and as much as it lets an account do in a day.
    static const str busy[] = {STR("[UNAVAILABLE]"), STR("[INUSE]"),           STR("[SERVERBUG]"),
                               STR("[LIMIT]"),       STR("[THROTTLED]"),       STR("[OVERQUOTA]"),
                               STR("SIMULTANEOUS CONNECTIONS"), STR("BANDWIDTH LIMITS")};
    bool wrong = true;
    for (size_t i = 0; i < sizeof busy / sizeof busy[0]; i++) {
        if (str_find(buf_str(&upper), busy[i]) < upper.len) {
            wrong = false;
        }
    }
    buf_drop(&upper);
    return wrong;
}

// XOAUTH2's exchange: each challenge answered, the first with the token, the next (an error)
// with nothing so the server ends it.
STATUS static enum status imap_xoauth2(struct tmail_imap *im, struct imap_cmd *cmd, str user, str token,
                                       struct tmail_err *err) {
    if (imap_send(im, cmd, STR("AUTHENTICATE XOAUTH2"), err) != status_ok) {
        return status_failed;
    }
    struct buf raw;
    buf_init(&raw, alloc_heap());
    struct buf line;
    buf_init(&line, platform_secret_heap());
    bool sent = false;
    enum status result = status_ok;
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, cmd, &raw, err);
        if (result != status_ok) {
            break;
        }
        struct imap_lex lx;
        str tag;
        if (imap_kind_of(&raw, &lx, &tag) != imap_continuation) {
            result = imap_done(cmd, &raw, &done, err);
            continue;
        }
        struct buf challenge;
        buf_init(&challenge, alloc_heap());
        str text = imap_lex_rest(&lx);
        bool decoded = base64_decode(&challenge, base64_standard, text);
        buf_drop(&challenge);
        if (!decoded) {
            tmail_fail(err, TMAIL_CLASS(protocol), "%s: parse: unable to parse authentication response", cmd->what);
            result = status_failed;
            break;
        }
        buf_clear(&line);
        if (!sent) {
            struct buf plain;
            buf_init(&plain, platform_secret_heap());
            buf_format(&plain, "user=%.*s\x01" "auth=Bearer %.*s\x01\x01", (int)user.len, user.ptr, (int)token.len,
                       token.ptr);
            base64_encode(&line, base64_standard, buf_str(&plain));
            buf_drop(&plain);
            sent = true;
        }
        buf_put(&line, STR("\r\n"));
        result = imap_write(im, cmd, buf_str(&line), err);
    }
    buf_drop(&line);
    buf_drop(&raw);
    return result;
}

// The capabilities tuimail uses, from CAPABILITY.
STATUS static enum status imap_capabilities(struct tmail_imap *im, struct tmail_err *err) {
    struct imap_cmd cmd = imap_cmd_new("CAPABILITY", TMAIL_IMAP_TIMEOUT_MS);
    if (imap_send(im, &cmd, STR("CAPABILITY"), err) != status_ok) {
        return status_failed;
    }
    struct tmail_imap_caps caps = {0};
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = status_ok;
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_lex lx;
        str tag;
        str word;
        if (result != status_ok || done || imap_kind_of(&raw, &lx, &tag) != imap_untagged ||
            !imap_lex_word(&lx, &word) || !imap_eq_nocase(word, STR("CAPABILITY"))) {
            continue;
        }
        while (imap_lex_word(&lx, &word)) {
            caps.idle |= str_eq(word, STR("IDLE"));
            caps.move |= str_eq(word, STR("MOVE"));
            caps.uidplus |= str_eq(word, STR("UIDPLUS"));
        }
    }
    buf_drop(&raw);
    if (result == status_ok) {
        im->caps = caps;
    }
    return result;
}

enum status tmail_imap_login(struct tmail_imap *im, str shown, str user, str secret, enum tmail_auth auth,
                             struct tmail_err *err) {
    if (tmail_check_login(user, secret, err) != status_ok) {
        return status_failed;
    }
    struct imap_cmd cmd = imap_cmd_new("cannot log in", TMAIL_IMAP_TIMEOUT_MS);
    enum status result = status_ok;
    if (auth == tmail_auth_oauth2) {
        result = imap_xoauth2(im, &cmd, user, secret, err);
    } else {
        // A password: the tests' alone (GreenMail, the stand-ins); users sign in (ORD-362).
        struct buf line;
        buf_init(&line, alloc_heap());
        buf_put(&line, STR("LOGIN "));
        imap_quote(user, &line);
        buf_put_byte(&line, ' ');
        imap_quote(secret, &line);
        result = imap_send(im, &cmd, buf_str(&line), err);
        buf_drop(&line);
        if (result == status_ok) {
            result = imap_finish(im, &cmd, err);
        }
    }
    if (result != status_ok) {
        str text = tmail_err_text(err);
        str no = STR("cannot log in: no response: ");
        if (err->class.kind == tmail_class_timeout) {
            tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer the login", (int)shown.len, shown.ptr);
        } else if (str_starts_with(text, no) && tmail_imap_wrong_password(str_slice(text, no.len, text.len - no.len))) {
            struct buf words;
            buf_init(&words, alloc_heap());
            tmail_one_line(str_slice(text, no.len, text.len - no.len), 200, &words);
            tmail_fail(err, tmail_class_word(tmail_class_login_refused, tmail_imap_code(buf_str(&words))),
                       "the server refused the login: %.*s", (int)words.len, words.ptr);
            buf_drop(&words);
        }
        return status_failed;
    }
    return imap_capabilities(im, err);
}

enum status tmail_imap_connect(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                               struct tmail_imap *im, struct tmail_err *err) {
    *im = (struct tmail_imap){0};
    if (tmail_check_login(user, secret, err) != status_ok) {
        return status_failed;
    }
    struct tmail_conn *conn = nullptr;
    if (tmail_connect(e, tmail_way_imap, &conn, err) != status_ok) {
        return status_failed;
    }
    tmail_imap_init(im, tmail_conn_io(conn));
    im->conn = conn;
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_endpoint_shown(e, &shown);
    enum status result = tmail_imap_greeting(im, buf_str(&shown), err);
    if (result == status_ok && e->security == tmail_security_starttls) {
        result = tmail_imap_starttls(im, err);
        if (result == status_ok) {
            result = tmail_start_tls(conn, e, err);
        }
        if (result == status_ok) {
            // Whatever the server sent before TLS is dropped with the client.
            tmail_imap_restart(im, tmail_conn_io(conn));
        }
    }
    if (result == status_ok) {
        result = tmail_imap_login(im, buf_str(&shown), user, secret, auth, err);
    }
    buf_drop(&shown);
    if (result != status_ok) {
        tmail_imap_drop(im);
    }
    return result;
}

void tmail_imap_logout(struct tmail_imap *im) {
    struct tmail_err ignored;
    (void)imap_simple(im, "LOGOUT", IMAP_LOGOUT_MS, STR("LOGOUT"), &ignored);
    tmail_imap_drop(im);
}

// --- Folders --------------------------------------------------------------------------------------

// A name's parts, by its delimiter, else by / and . both.
static void imap_parts(str shown, const str *delimiter, struct tmail_strs *out) {
    size_t start = 0;
    for (size_t i = 0; i <= shown.len;) {
        bool by_delimiter = delimiter != nullptr && delimiter->len > 0;
        size_t skip = by_delimiter ? delimiter->len : 1;
        bool cut = i == shown.len ||
                   (by_delimiter ? str_starts_with(str_slice(shown, i, shown.len - i), *delimiter)
                                 : shown.ptr[i] == '/' || shown.ptr[i] == '.');
        if (cut) {
            *DECL_PUSH(*out, alloc_heap()) = str_slice(shown, start, i - start);
            if (i == shown.len) {
                break;
            }
            i += skip;
            start = i;
        } else {
            i++;
        }
    }
}

// Whether s in lower case is one of names.
static bool imap_lower_is(str s, const str *names, size_t n) {
    struct buf lower;
    buf_init(&lower, alloc_heap());
    imap_lower(s, &lower);
    bool found = false;
    for (size_t i = 0; i < n && !found; i++) {
        found = str_eq(buf_str(&lower), names[i]);
    }
    buf_drop(&lower);
    return found;
}

// Folders of other users, shared and public ones, by the names servers give their namespaces.
static bool imap_other_namespace(const struct tmail_strs *parts) {
    static const str names[] = {STR("shared"),         STR("shared folders"), STR("other users"), STR("public"),
                                STR("public folders"), STR("#shared"),        STR("#public"),     STR("#users"),
                                STR("user"),           STR("users")};
    return parts->len > 1 && imap_lower_is(parts->items[0], names, sizeof names / sizeof names[0]);
}

bool tmail_imap_foreign(str shown, const str *delimiter) {
    struct tmail_strs parts = {0};
    imap_parts(shown, delimiter, &parts);
    bool foreign = imap_other_namespace(&parts);
    tmail_strs_drop(&parts);
    return foreign;
}

// A special-use attribute's role, or none.
static enum tmail_folder_role imap_attribute_role(str a) {
    static const struct {
        str name;
        enum tmail_folder_role role;
    } marks[] = {
        {STR("\\Sent"), tmail_folder_sent},   {STR("\\Drafts"), tmail_folder_drafts},
        {STR("\\Trash"), tmail_folder_trash}, {STR("\\Junk"), tmail_folder_junk},
        {STR("\\Archive"), tmail_folder_archive}, {STR("\\All"), tmail_folder_all},
        {STR("\\Flagged"), tmail_folder_flagged},
    };
    for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) {
        if (imap_eq_nocase(a, marks[i].name)) {
            return marks[i].role;
        }
    }
    return tmail_folder_none;
}

enum tmail_folder_role tmail_imap_role_of(str raw, str shown, const str *delimiter, const str *attributes, size_t n,
                                          enum tmail_role_from *from) {
    *from = tmail_role_from_none;
    if (imap_eq_nocase(raw, STR("INBOX"))) {
        *from = tmail_role_from_attribute;
        return tmail_folder_inbox;
    }
    if (tmail_imap_foreign(shown, delimiter)) {
        return tmail_folder_none;
    }
    for (size_t i = 0; i < n; i++) {
        enum tmail_folder_role role = imap_attribute_role(attributes[i]);
        if (role != tmail_folder_none) {
            *from = tmail_role_from_attribute;
            return role;
        }
    }
    struct tmail_strs parts = {0};
    imap_parts(shown, delimiter, &parts);
    static const str parents[] = {STR("inbox"), STR("[gmail]"), STR("[google mail]")};
    bool personal = parts.len == 1 || (parts.len == 2 && imap_lower_is(parts.items[0], parents, 3));
    enum tmail_folder_role role = tmail_folder_none;
    if (personal) {
        static const str sent[] = {STR("sent"),     STR("sent items"),         STR("sent messages"),
                                   STR("sent mail"), STR("gesendet"),          STR("gesendete elemente"),
                                   STR("envoyés"),   STR("enviados")};
        static const str drafts[] = {STR("drafts"), STR("draft"), STR("entwürfe"), STR("brouillons"),
                                     STR("borradores")};
        static const str trash[] = {STR("trash"),     STR("deleted items"), STR("deleted messages"), STR("bin"),
                                    STR("papierkorb"), STR("corbeille"),    STR("papelera")};
        static const str junk[] = {STR("junk"), STR("spam"), STR("junk e-mail"), STR("junk email"),
                                   STR("bulk mail")};
        static const str archive[] = {STR("archive"), STR("archives"), STR("archiv")};
        str leaf = parts.items[parts.len - 1];
        if (imap_lower_is(leaf, sent, sizeof sent / sizeof sent[0])) {
            role = tmail_folder_sent;
        } else if (imap_lower_is(leaf, drafts, sizeof drafts / sizeof drafts[0])) {
            role = tmail_folder_drafts;
        } else if (imap_lower_is(leaf, trash, sizeof trash / sizeof trash[0])) {
            role = tmail_folder_trash;
        } else if (imap_lower_is(leaf, junk, sizeof junk / sizeof junk[0])) {
            role = tmail_folder_junk;
        } else if (imap_lower_is(leaf, archive, sizeof archive / sizeof archive[0])) {
            role = tmail_folder_archive;
        }
    }
    tmail_strs_drop(&parts);
    if (role != tmail_folder_none) {
        *from = tmail_role_from_name;
    }
    return role;
}

void tmail_imap_apply_overrides(struct tmail_folder *folders, enum tmail_role_from *said, size_t n,
                                const struct tmail_account *account) {
    const struct {
        str name;
        enum tmail_folder_role role;
    } overrides[] = {
        {buf_str(&account->sent_folder), tmail_folder_sent},
        {buf_str(&account->drafts_folder), tmail_folder_drafts},
        {buf_str(&account->trash_folder), tmail_folder_trash},
        {buf_str(&account->archive_folder), tmail_folder_archive},
        {buf_str(&account->junk_folder), tmail_folder_junk},
    };
    for (size_t o = 0; o < sizeof overrides / sizeof overrides[0]; o++) {
        str name = tmail_trim(overrides[o].name);
        if (name.len == 0) {
            continue;
        }
        bool there = false;
        for (size_t i = 0; i < n; i++) {
            there |= str_eq(buf_str(&folders[i].shown), name) || str_eq(buf_str(&folders[i].name), name);
        }
        if (!there) {
            continue;
        }
        for (size_t i = 0; i < n; i++) {
            if (folders[i].role == overrides[o].role) {
                folders[i].role = tmail_folder_none;
            }
            if (str_eq(buf_str(&folders[i].shown), name) || str_eq(buf_str(&folders[i].name), name)) {
                folders[i].role = overrides[o].role;
                said[i] = tmail_role_from_setting;
            }
        }
    }
}

void tmail_imap_dedupe_roles(struct tmail_folder *folders, const enum tmail_role_from *said, size_t n) {
    // The best folder for each role: its place, and how sure.
    size_t best[tmail_folder_none] = {0};
    enum tmail_role_from by[tmail_folder_none];
    for (size_t r = 0; r < tmail_folder_none; r++) {
        best[r] = SIZE_MAX;
        by[r] = tmail_role_from_none;
    }
    for (size_t i = 0; i < n; i++) {
        enum tmail_folder_role role = folders[i].role;
        if (role == tmail_folder_none || said[i] == tmail_role_from_none) {
            continue;
        }
        if (best[role] == SIZE_MAX || said[i] < by[role]) {
            best[role] = i;
            by[role] = said[i];
        }
    }
    for (size_t i = 0; i < n; i++) {
        enum tmail_folder_role role = folders[i].role;
        if (role != tmail_folder_none && best[role] != i) {
            folders[i].role = tmail_folder_none;
        }
    }
}

// One LIST answer read into f: its attributes, delimiter and name. False when it isn't one.
static bool imap_list_entry(struct imap_lex *lx, struct tmail_folder *f, enum tmail_role_from *from) {
    struct tmail_strs attributes = {0};
    str delimiter;
    str name;
    bool no_delimiter = false;
    bool nil = false;
    bool ok = imap_lex_words(lx, &attributes) && imap_lex_string(lx, &delimiter, &no_delimiter) &&
              imap_lex_string(lx, &name, &nil) && !nil;
    if (ok) {
        if (imap_eq_nocase(name, STR("INBOX"))) {
            name = STR("INBOX");
        }
        struct buf shown;
        buf_init(&shown, alloc_heap());
        if (!tmail_utf7_decode(name, &shown)) {
            buf_put(&shown, name);
        }
        bool selectable = true;
        for (size_t i = 0; i < attributes.len; i++) {
            if (imap_eq_nocase(attributes.items[i], STR("\\Noselect")) ||
                imap_eq_nocase(attributes.items[i], STR("\\NonExistent"))) {
                selectable = false;
            }
        }
        f->role = tmail_imap_role_of(name, buf_str(&shown), no_delimiter ? nullptr : &delimiter, attributes.items,
                                     attributes.len, from);
        tmail_one_line(buf_str(&shown), 200, &f->shown);
        buf_put(&f->name, name);
        f->has_delimiter = !no_delimiter;
        if (!no_delimiter) {
            tmail_one_line(delimiter, 2, &f->delimiter);
        }
        f->selectable = selectable;
        buf_drop(&shown);
    }
    tmail_strs_drop(&attributes);
    return ok;
}

enum status tmail_imap_folders(struct tmail_imap *im, const struct tmail_account *account, struct tmail_folders *out,
                               struct tmail_err *err) {
    tmail_folders_drop(out);
    struct imap_cmd cmd = imap_cmd_new("LIST", TMAIL_IMAP_TIMEOUT_MS);
    if (imap_send(im, &cmd, STR("LIST \"\" *"), err) != status_ok) {
        return status_failed;
    }
    // Where each folder's role came from, in the same order.
    struct {
        struct allocator *a;
        enum tmail_role_from *items;
        size_t len;
        size_t cap;
    } said = {0};
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = status_ok;
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_lex lx;
        str tag;
        str word;
        if (result != status_ok || done || out->len >= IMAP_MAX_FOLDERS ||
            imap_kind_of(&raw, &lx, &tag) != imap_untagged || !imap_lex_word(&lx, &word) ||
            !imap_eq_nocase(word, STR("LIST"))) {
            continue;
        }
        struct tmail_folder f;
        tmail_folder_init(&f, alloc_heap());
        enum tmail_role_from from = tmail_role_from_none;
        if (!imap_list_entry(&lx, &f, &from)) {
            tmail_folder_drop(&f);
            tmail_fail(err, TMAIL_CLASS(protocol), "LIST: parse: unable to parse status response");
            result = status_failed;
            continue;
        }
        *DECL_PUSH(*out, alloc_heap()) = f;
        *DECL_PUSH(said, alloc_heap()) = from;
    }
    buf_drop(&raw);
    if (result == status_ok && said.len > 0 && said.len == out->len) {
        tmail_imap_apply_overrides(out->items, said.items, said.len, account);
        tmail_imap_dedupe_roles(out->items, said.items, said.len);
    }
    if (said.a != nullptr) {
        ALLOC_DROP(said.a, said.items, said.cap);
    }
    if (result != status_ok) {
        tmail_folders_drop(out);
    }
    return result;
}

// --- STATUS and SELECT ----------------------------------------------------------------------------

struct imap_status {
    uint32_t uidvalidity;
    uint32_t uidnext;
};

// STATUS folder items: what the server says of folder itself.
STATUS static enum status imap_status(struct tmail_imap *im, str folder, str items, struct imap_status *out,
                                      struct tmail_err *err) {
    *out = (struct imap_status){0};
    struct imap_cmd cmd = imap_cmd_new("STATUS", TMAIL_IMAP_TIMEOUT_MS);
    if (imap_valid(&cmd, folder, err) != status_ok) {
        return status_failed;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, STR("STATUS "));
    imap_quote(folder, &line);
    buf_put_byte(&line, ' ');
    buf_put(&line, items);
    enum status result = imap_send(im, &cmd, buf_str(&line), err);
    buf_drop(&line);
    struct buf raw;
    buf_init(&raw, alloc_heap());
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_lex lx;
        str tag;
        str word;
        str name;
        bool nil = false;
        if (result != status_ok || done || imap_kind_of(&raw, &lx, &tag) != imap_untagged ||
            !imap_lex_word(&lx, &word) || !imap_eq_nocase(word, STR("STATUS")) ||
            !imap_lex_string(&lx, &name, &nil)) {
            continue;
        }
        // As async-imap, whatever folder it names (a server answers for the one asked about).
        if (!imap_lex_take(&lx, '(')) {
            continue;
        }
        str item;
        uint32_t n = 0;
        while (imap_lex_word(&lx, &item) && imap_lex_u32(&lx, &n)) {
            if (imap_eq_nocase(item, STR("UIDVALIDITY"))) {
                out->uidvalidity = n;
            } else if (imap_eq_nocase(item, STR("UIDNEXT"))) {
                out->uidnext = n;
            }
        }
    }
    buf_drop(&raw);
    return result;
}

enum status tmail_imap_uid_next(struct tmail_imap *im, str folder, uint32_t *uidvalidity, uint32_t *uidnext,
                                struct tmail_err *err) {
    struct imap_status s;
    if (imap_status(im, folder, STR("(UIDVALIDITY UIDNEXT)"), &s, err) != status_ok) {
        return status_failed;
    }
    *uidvalidity = s.uidvalidity;
    *uidnext = s.uidnext;
    return status_ok;
}

void tmail_imap_selected_drop(struct tmail_imap_selected *s) {
    tmail_bufs_drop(&s->keywords);
}

bool tmail_imap_selected_keeps(const struct tmail_imap_selected *s, str keyword) {
    if (s->new_keywords) {
        return true;
    }
    for (size_t i = 0; i < s->keywords.len; i++) {
        if (imap_eq_nocase(buf_str(&s->keywords.items[i]), keyword)) {
            return true;
        }
    }
    return false;
}

// A flag async-imap knew (Flag::from): the system flags, exactly as written, and \*.
static bool imap_known_flag(str flag) {
    static const str known[] = {STR("\\Seen"),  STR("\\Answered"), STR("\\Flagged"), STR("\\Deleted"),
                                STR("\\Draft"), STR("\\Recent"),   STR("\\*")};
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        if (str_eq(flag, known[i])) {
            return true;
        }
    }
    return false;
}

STATUS static enum status imap_select_as(struct tmail_imap *im, const char *what, str folder,
                                         struct tmail_imap_selected *out, struct tmail_err *err) {
    *out = (struct tmail_imap_selected){0};
    struct imap_cmd cmd = imap_cmd_new(what, TMAIL_IMAP_TIMEOUT_MS);
    if (imap_valid(&cmd, folder, err) != status_ok) {
        return status_failed;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, str_from(what));
    buf_put_byte(&line, ' ');
    imap_quote(folder, &line);
    enum status result = imap_send(im, &cmd, buf_str(&line), err);
    buf_drop(&line);
    size_t permanent = 0;
    bool may_create = false;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_lex lx;
        str tag;
        str first;
        str second;
        if (result != status_ok || done || imap_kind_of(&raw, &lx, &tag) != imap_untagged ||
            !imap_lex_word(&lx, &first)) {
            continue;
        }
        uint64_t n = 0;
        if (imap_number(first, UINT32_MAX, &n)) {
            if (imap_lex_word(&lx, &second) && imap_eq_nocase(second, STR("EXISTS"))) {
                out->exists = (uint32_t)n;
            }
            continue;
        }
        if (!imap_eq_nocase(first, STR("OK")) || !imap_lex_take(&lx, '[')) {
            continue;
        }
        str code;
        if (!imap_lex_word(&lx, &code)) {
            continue;
        }
        if (code.len > 0 && code.ptr[code.len - 1] == ']') {
            code.len--;
        }
        // A code's number is a word that runs to the bracket: "3857529045]".
        str number;
        uint64_t value = 0;
        const bool validity = imap_eq_nocase(code, STR("UIDVALIDITY")), next = imap_eq_nocase(code, STR("UIDNEXT"));
        const bool modseq = imap_eq_nocase(code, STR("HIGHESTMODSEQ"));
        if ((validity || next || modseq) && imap_lex_word(&lx, &number)) {
            if (number.len > 0 && number.ptr[number.len - 1] == ']') {
                number.len--;
            }
            if (imap_number(number, modseq ? (uint64_t)INT64_MAX : UINT32_MAX, &value)) {
                out->uidvalidity = validity ? (uint32_t)value : out->uidvalidity;
                out->uidnext = next ? (uint32_t)value : out->uidnext;
                out->modseq = modseq ? value : out->modseq;
            }
        } else if (imap_eq_nocase(code, STR("PERMANENTFLAGS"))) {
            struct tmail_strs flags = {0};
            if (imap_lex_words(&lx, &flags)) {
                for (size_t i = 0; i < flags.len; i++) {
                    permanent++;
                    may_create |= str_eq(flags.items[i], STR("\\*"));
                    if (!imap_known_flag(flags.items[i]) && out->keywords.len < IMAP_MAX_KEYWORDS) {
                        tmail_bufs_push(&out->keywords, flags.items[i], alloc_heap());
                    }
                }
            }
            tmail_strs_drop(&flags);
        }
    }
    buf_drop(&raw);
    out->new_keywords = permanent == 0 || may_create;
    if (result != status_ok) {
        tmail_imap_selected_drop(out);
    }
    return result;
}

enum status tmail_imap_select(struct tmail_imap *im, str folder, struct tmail_imap_selected *out,
                              struct tmail_err *err) {
    return imap_select_as(im, "SELECT", folder, out, err);
}

enum status tmail_imap_examine(struct tmail_imap *im, str folder, struct tmail_imap_selected *out,
                               struct tmail_err *err) {
    return imap_select_as(im, "EXAMINE", folder, out, err);
}

// --- UIDs -----------------------------------------------------------------------------------------

static int imap_u32_order(const void *x, const void *y) {
    uint32_t a = *(const uint32_t *)x;
    uint32_t b = *(const uint32_t *)y;
    return (a > b) - (a < b);
}

// Sorts a list and drops repeats. The numbers are the server's, and it can order them so that qsort takes time by
// their square, so they go by their bytes, last byte first.
static void imap_sort_unique(struct tmail_u32s *list) {
    if (list->len == 0) {
        return;
    }
    uint32_t *from = list->items;
    uint32_t *other = ALLOC(alloc_heap(), uint32_t, list->len);
    uint32_t *to = other;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        size_t at[257] = {0};
        for (size_t i = 0; i < list->len; i++) {
            at[((from[i] >> shift) & 0xFFU) + 1]++;
        }
        for (size_t b = 1; b < 256; b++) {
            at[b] += at[b - 1];
        }
        for (size_t i = 0; i < list->len; i++) {
            to[at[(from[i] >> shift) & 0xFFU]++] = from[i];
        }
        uint32_t *sorted = to;
        to = from;
        from = sorted;
    }
    ALLOC_DROP(alloc_heap(), other, list->len);
    size_t kept = 1;
    for (size_t i = 1; i < list->len; i++) {
        if (list->items[i] != list->items[kept - 1]) {
            list->items[kept++] = list->items[i];
        }
    }
    list->len = kept;
}

static bool imap_has_uid(const struct tmail_u32s *sorted, uint32_t uid) {
    return sorted->len > 0 &&
           bsearch(&uid, sorted->items, sorted->len, sizeof sorted->items[0], imap_u32_order) != nullptr;
}

static void imap_u32s_clear(struct tmail_u32s *list) {
    list->len = 0;
}

void tmail_imap_uid_sets(const uint32_t *uids, size_t n, struct tmail_bufs *out) {
    tmail_bufs_drop(out);
    struct tmail_u32s sorted = {0};
    for (size_t i = 0; i < n; i++) {
        *DECL_PUSH(sorted, alloc_heap()) = uids[i];
    }
    imap_sort_unique(&sorted);
    struct buf set;
    buf_init(&set, alloc_heap());
    for (size_t chunk = 0; chunk < sorted.len; chunk += IMAP_UIDS_PER_COMMAND) {
        size_t end = chunk + IMAP_UIDS_PER_COMMAND < sorted.len ? chunk + IMAP_UIDS_PER_COMMAND : sorted.len;
        buf_clear(&set);
        for (size_t i = chunk; i < end; i++) {
            uint32_t start = sorted.items[i];
            uint32_t last = start;
            while (i + 1 < end && sorted.items[i + 1] == last + 1) {
                i++;
                last = sorted.items[i];
            }
            if (set.len > 0) {
                buf_put_byte(&set, ',');
            }
            if (start == last) {
                buf_format(&set, "%u", (unsigned)start);
            } else {
                buf_format(&set, "%u:%u", (unsigned)start, (unsigned)last);
            }
        }
        tmail_bufs_push(out, buf_str(&set), alloc_heap());
    }
    buf_drop(&set);
    tmail_u32s_drop(&sorted);
}

void tmail_imap_set_uids(str set, struct tmail_u32s *out) {
    imap_u32s_clear(out);
    size_t start = 0;
    for (size_t i = 0; i <= set.len; i++) {
        if (i < set.len && set.ptr[i] != ',') {
            continue;
        }
        str part = str_slice(set, start, i - start);
        start = i + 1;
        size_t colon = str_find(part, STR(":"));
        uint64_t a = 0;
        uint64_t b = 0;
        if (colon == part.len) {
            if (imap_number(part, UINT32_MAX, &a)) {
                *DECL_PUSH(*out, alloc_heap()) = (uint32_t)a;
            }
        } else if (imap_number(str_slice(part, 0, colon), UINT32_MAX, &a) &&
                   imap_number(str_slice(part, colon + 1, part.len - colon - 1), UINT32_MAX, &b)) {
            uint64_t low = a < b ? a : b;
            uint64_t high = a < b ? b : a;
            for (uint64_t u = low; u <= high; u++) {
                *DECL_PUSH(*out, alloc_heap()) = (uint32_t)u;
            }
        }
    }
    imap_sort_unique(out);
}

enum status tmail_imap_search(struct tmail_imap *im, str criteria, struct tmail_u32s *out, struct tmail_err *err) {
    imap_u32s_clear(out);
    struct imap_cmd cmd = imap_cmd_new("SEARCH", TMAIL_IMAP_TIMEOUT_MS);
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, STR("UID SEARCH "));
    // A line break in criteria is a literal's: what follows waits for the server's go-ahead.
    size_t end = str_find(criteria, STR("\r\n"));
    buf_put(&line, str_slice(criteria, 0, end));
    enum status result = imap_send(im, &cmd, buf_str(&line), err);
    while (end < criteria.len && result == status_ok) {
        criteria = str_slice(criteria, end + 2, criteria.len - end - 2);
        end = str_find(criteria, STR("\r\n"));
        buf_clear(&line);
        buf_put(&line, str_slice(criteria, 0, end));
        buf_put(&line, STR("\r\n"));
        result = imap_go_ahead(im, &cmd, STR("the words were not taken"), err);
        if (result == status_ok) {
            result = imap_write(im, &cmd, buf_str(&line), err);
        }
    }
    buf_drop(&line);
    struct buf raw;
    buf_init(&raw, alloc_heap());
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_lex lx;
        str tag;
        str word;
        if (result != status_ok || done || imap_kind_of(&raw, &lx, &tag) != imap_untagged ||
            !imap_lex_word(&lx, &word) || !imap_eq_nocase(word, STR("SEARCH"))) {
            continue;
        }
        for (;;) {
            imap_lex_spaces(&lx);
            uint64_t uid = 0;
            if (imap_lex_end(&lx)) {
                break;
            }
            if (imap_lex_peek(&lx) == '(') {
                // "(MODSEQ n)" (CONDSTORE): not a UID.
                if (!imap_lex_skip(&lx, 0)) {
                    break;
                }
            } else if (!imap_lex_word(&lx, &word)) {
                break;
            } else if (imap_number(word, UINT32_MAX, &uid)) {
                *DECL_PUSH(*out, alloc_heap()) = (uint32_t)uid;
            }
        }
    }
    buf_drop(&raw);
    imap_sort_unique(out);
    if (result != status_ok) {
        imap_u32s_clear(out);
    }
    return result;
}

// --- FETCH ----------------------------------------------------------------------------------------

// One FETCH answer: what tuimail reads of it, pieces of its own bytes.
struct imap_fetch {
    struct buf raw;
    uint32_t message;
    uint32_t uid;
    uint32_t size;
    bool has_uid;
    bool has_size;
    bool has_header;
    bool has_body;
    bool has_date;
    str header;
    str body;
    str date;
    struct tmail_strs flags;
};

struct imap_fetches {
    struct allocator *a;
    struct imap_fetch *items;
    size_t len;
    size_t cap;
};

static void imap_fetches_drop(struct imap_fetches *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].raw);
        tmail_strs_drop(&list->items[i].flags);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct imap_fetches){0};
}

// A BODY[...] item's section: what's between its brackets.
static str imap_section(str item) {
    size_t open = str_find(item, STR("["));
    size_t close = str_find(item, STR("]"));
    if (open == item.len || close == item.len || close < open) {
        return (str){0};
    }
    return str_slice(item, open + 1, close - open - 1);
}

// The items of "* n FETCH (...)" at lx into f; false when they don't read as such.
static bool imap_fetch_items(struct imap_lex *lx, struct imap_fetch *f) {
    if (!imap_lex_take(lx, '(')) {
        return false;
    }
    for (;;) {
        if (imap_lex_take(lx, ')')) {
            return true;
        }
        str item;
        if (!imap_lex_word(lx, &item)) {
            return false;
        }
        bool nil = false;
        str value;
        uint32_t n = 0;
        if (imap_eq_nocase(item, STR("UID"))) {
            if (!imap_lex_u32(lx, &n)) {
                return false;
            }
            f->uid = n;
            f->has_uid = true;
        } else if (imap_eq_nocase(item, STR("RFC822.SIZE"))) {
            if (!imap_lex_u32(lx, &n)) {
                return false;
            }
            f->size = n;
            f->has_size = true;
        } else if (imap_eq_nocase(item, STR("FLAGS"))) {
            if (!imap_lex_words(lx, &f->flags)) {
                return false;
            }
        } else if (imap_eq_nocase(item, STR("INTERNALDATE"))) {
            if (!imap_lex_string(lx, &value, &nil)) {
                return false;
            }
            if (!f->has_date && !nil) {
                f->date = value;
                f->has_date = true;
            }
        } else if (item.len >= 5 && imap_eq_nocase(str_slice(item, 0, 5), STR("BODY["))) {
            if (!imap_lex_string(lx, &value, &nil)) {
                return false;
            }
            str section = imap_section(item);
            bool header = section.len >= 6 && imap_eq_nocase(str_slice(section, 0, 6), STR("HEADER"));
            if (!nil && section.len == 0 && !f->has_body) {
                f->body = value;
                f->has_body = true;
            } else if (!nil && header && !f->has_header) {
                f->header = value;
                f->has_header = true;
            }
        } else if (imap_eq_nocase(item, STR("RFC822")) || imap_eq_nocase(item, STR("RFC822.HEADER"))) {
            if (!imap_lex_string(lx, &value, &nil)) {
                return false;
            }
            bool header = item.len > 6;
            if (!nil && !header && !f->has_body) {
                f->body = value;
                f->has_body = true;
            } else if (!nil && header && !f->has_header) {
                f->header = value;
                f->has_header = true;
            }
        } else if (!imap_lex_skip(lx, 0)) {
            return false;
        }
    }
}

// Whether raw is a FETCH answer, read into f (which then owns raw's bytes; raw is left empty).
// *bad when it is one that doesn't read.
static bool imap_fetch_of(struct buf *raw, struct imap_fetch *f, bool *bad) {
    *bad = false;
    struct imap_lex lx;
    str tag;
    str word;
    uint32_t message = 0;
    if (imap_kind_of(raw, &lx, &tag) != imap_untagged || !imap_lex_u32(&lx, &message) ||
        !imap_lex_word(&lx, &word) || !imap_eq_nocase(word, STR("FETCH"))) {
        return false;
    }
    *f = (struct imap_fetch){.raw = *raw, .message = message};
    buf_init(raw, alloc_heap());
    struct imap_lex items = imap_lex_of(&f->raw, lx.at);
    if (!imap_fetch_items(&items, f)) {
        *bad = true;
    }
    return true;
}

// A FETCH's answers: at most max of them and max_bytes of message data, so a server can't make
// tuimail hold more than it asked for. Past either the session is given up (a failure that isn't
// the server saying no), since what's still coming would be read as the next command's answer.
STATUS static enum status imap_collect(struct tmail_imap *im, const char *what, uint64_t ms, str command, size_t max,
                                       size_t max_bytes, struct imap_fetches *out, struct tmail_err *err) {
    struct imap_cmd cmd = imap_cmd_new(what, ms);
    cmd.literal_cap = max_bytes + 1;
    cmd.left = max_bytes + max * 1024 + IMAP_MAX_LINE;
    if (imap_send(im, &cmd, command, err) != status_ok) {
        return status_failed;
    }
    size_t bytes = 0;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = status_ok;
    for (bool done = false; !done && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result == status_ok) {
            result = imap_done(&cmd, &raw, &done, err);
        }
        struct imap_fetch f;
        bool bad = false;
        if (result != status_ok || done || !imap_fetch_of(&raw, &f, &bad)) {
            continue;
        }
        *DECL_PUSH(*out, alloc_heap()) = f;
        if (bad) {
            tmail_fail(err, TMAIL_CLASS(protocol), "%s: parse: unable to parse status response", what);
            result = status_failed;
            break;
        }
        bytes += (f.has_body ? f.body.len : 0) + (f.has_header ? f.header.len : 0);
        if (out->len > max || bytes > max_bytes) {
            tmail_fail(err, TMAIL_CLASS(other), "the server sent more than was asked for");
            result = status_failed;
            break;
        }
        cmd.literal_cap = max_bytes - bytes + 1;
    }
    buf_drop(&raw);
    if (result != status_ok) {
        imap_fetches_drop(out);
    }
    return result;
}

// Whether a message is marked deleted: it's as good as gone, and isn't listed.
static bool imap_deleted(const struct imap_fetch *f) {
    for (size_t i = 0; i < f->flags.len; i++) {
        if (str_eq(f->flags.items[i], STR("\\Deleted"))) {
            return true;
        }
    }
    return false;
}

static void imap_flags_of(const struct imap_fetch *f, struct tmail_flags *out) {
    *out = (struct tmail_flags){0};
    struct tmail_strs keywords = {0};
    for (size_t i = 0; i < f->flags.len; i++) {
        str flag = f->flags.items[i];
        if (str_eq(flag, STR("\\Seen"))) {
            out->seen = true;
        } else if (str_eq(flag, STR("\\Flagged"))) {
            out->flagged = true;
        } else if (str_eq(flag, STR("\\Answered"))) {
            out->answered = true;
        } else if (str_eq(flag, STR("\\Draft"))) {
            out->draft = true;
        } else if (!imap_known_flag(flag) && keywords.len < IMAP_MAX_KEYWORDS) {
            *DECL_PUSH(keywords, alloc_heap()) = flag;
        }
    }
    tmail_tags_from_keywords(keywords.items, keywords.len, &out->tags);
    tmail_strs_drop(&keywords);
}

// Reads digits at *at, at most max of them (and at least one).
static bool imap_digits(str s, size_t *at, size_t max, int64_t *out) {
    size_t start = *at;
    int64_t v = 0;
    while (*at < s.len && *at - start < max && s.ptr[*at] >= '0' && s.ptr[*at] <= '9') {
        v = v * 10 + (s.ptr[*at] - '0');
        (*at)++;
    }
    *out = v;
    return *at > start;
}

static bool imap_char(str s, size_t *at, char c) {
    if (*at < s.len && s.ptr[*at] == c) {
        (*at)++;
        return true;
    }
    return false;
}

// INTERNALDATE ("17-Jul-1996 02:44:25 -0700", chrono's %d-%b-%Y %H:%M:%S %z) as Unix seconds.
static bool imap_internal_date(str s, int64_t *out) {
    static const char months[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    size_t at = 0;
    while (at < s.len && s.ptr[at] == ' ') {
        at++;
    }
    int64_t day = 0;
    int64_t year = 0;
    int64_t hour = 0;
    int64_t minute = 0;
    int64_t second = 0;
    int64_t zone = 0;
    if (!imap_digits(s, &at, 2, &day) || !imap_char(s, &at, '-') || at + 3 > s.len) {
        return false;
    }
    int64_t month = 0;
    for (int64_t m = 0; m < 12; m++) {
        bool same = true;
        for (size_t i = 0; i < 3; i++) {
            char c = s.ptr[at + i];
            same &= (c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c) == months[(m * 3) + (int64_t)i];
        }
        if (same) {
            month = m + 1;
        }
    }
    at += 3;
    if (month == 0 || !imap_char(s, &at, '-') || !imap_digits(s, &at, 4, &year) || !imap_char(s, &at, ' ') ||
        !imap_digits(s, &at, 2, &hour) || !imap_char(s, &at, ':') || !imap_digits(s, &at, 2, &minute) ||
        !imap_char(s, &at, ':') || !imap_digits(s, &at, 2, &second) || !imap_char(s, &at, ' ') || at >= s.len) {
        return false;
    }
    char sign = s.ptr[at++];
    size_t zone_at = at;
    if ((sign != '+' && sign != '-') || !imap_digits(s, &at, 4, &zone) || at - zone_at != 4 || at != s.len) {
        return false;
    }
    if (day < 1 || day > date_month_days(year, (int)month) || hour > 23 || minute > 59 || second > 60 || zone % 100 > 59) {
        return false;
    }
    int64_t offset = ((zone / 100) * 3600) + ((zone % 100) * 60);
    *out = (date_days(year, month, day) * 86400) + (hour * 3600) + (minute * 60) + second -
           (sign == '-' ? -offset : offset);
    return true;
}

void tmail_headers_drop(struct tmail_headers *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_header_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_headers){0};
}

enum status tmail_imap_headers(struct tmail_imap *im, const uint32_t *uids, size_t n, struct tmail_headers *out,
                               struct tmail_err *err) {
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    struct tmail_u32s asked = {0};
    struct buf command;
    buf_init(&command, alloc_heap());
    enum status result = status_ok;
    for (size_t s = 0; s < sets.len && result == status_ok; s++) {
        str set = buf_str(&sets.items[s]);
        tmail_imap_set_uids(set, &asked);
        buf_clear(&command);
        buf_format(&command, "UID FETCH %.*s (UID FLAGS RFC822.SIZE INTERNALDATE " IMAP_HEADER_FIELDS ")",
                   (int)set.len, set.ptr);
        struct imap_fetches fetched = {0};
        result = imap_collect(im, "FETCH", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), asked.len + 16,
                              TMAIL_IMAP_MAX_MESSAGE, &fetched, err);
        for (size_t i = 0; i < fetched.len && result == status_ok; i++) {
            // Only what was asked for: a FETCH the server adds unasked isn't a header to keep.
            const struct imap_fetch *f = &fetched.items[i];
            const bool asked_for = f->has_uid && imap_has_uid(&asked, f->uid);
            out->told += asked_for ? 1 : 0;
            if (!asked_for || imap_deleted(f)) {
                continue;
            }
            struct tmail_header *h = DECL_PUSH(*out, alloc_heap());
            *h = (struct tmail_header){.uid = f->uid, .size = f->has_size ? f->size : 0};
            tmail_summarize(f->has_header ? f->header : STR(""), &h->summary, alloc_heap());
            if (h->summary.date == 0) {
                int64_t date = 0;
                h->summary.date = f->has_date && imap_internal_date(f->date, &date) ? date : 0;
            }
            imap_flags_of(f, &h->flags);
        }
        imap_fetches_drop(&fetched);
    }
    buf_drop(&command);
    tmail_u32s_drop(&asked);
    tmail_bufs_drop(&sets);
    return result;
}

enum status tmail_imap_find_moved(struct tmail_imap *im, const struct tmail_imap_moved *moved, size_t n,
                                  uint32_t floor, struct tmail_u32s *out, struct tmail_err *err) {
    imap_u32s_clear(out);
    floor = floor > 1 ? floor : 1;
    // Valid ids have no quotes, backslashes, spaces or brackets: they go in a quoted string as they are.
    struct tmail_strs ids = {0};
    for (size_t i = 0; i < n; i++) {
        if (tmail_valid_id(moved[i].id)) {
            *DECL_PUSH(ids, alloc_heap()) = moved[i].id;
        }
    }
    // Sorted and deduplicated, as the Rust's sort_unstable and dedup.
    for (size_t i = 1; i < ids.len; i++) {
        for (size_t j = i; j > 0 && str_compare(ids.items[j - 1], ids.items[j]) > 0; j--) {
            str t = ids.items[j];
            ids.items[j] = ids.items[j - 1];
            ids.items[j - 1] = t;
        }
    }
    size_t kept = 0;
    for (size_t i = 0; i < ids.len; i++) {
        if (kept == 0 || !str_eq(ids.items[kept - 1], ids.items[i])) {
            ids.items[kept++] = ids.items[i];
        }
    }
    ids.len = kept;
    struct tmail_u32s found = {0};
    struct tmail_u32s some = {0};
    struct buf criteria;
    buf_init(&criteria, alloc_heap());
    enum status result = status_ok;
    for (size_t chunk = 0; chunk < ids.len && result == status_ok; chunk += 20) {
        size_t end = chunk + 20 < ids.len ? chunk + 20 : ids.len;
        // "OR a OR b c": the first id outermost, as the Rust's fold over the reversed chunk.
        buf_clear(&criteria);
        buf_format(&criteria, "UID %u:* ", (unsigned)floor);
        for (size_t i = chunk; i + 1 < end; i++) {
            buf_put(&criteria, STR("OR "));
            buf_format(&criteria, "HEADER Message-ID \"<%.*s>\" ", (int)ids.items[i].len, ids.items[i].ptr);
        }
        buf_format(&criteria, "HEADER Message-ID \"<%.*s>\"", (int)ids.items[end - 1].len, ids.items[end - 1].ptr);
        result = tmail_imap_search(im, buf_str(&criteria), &some, err);
        for (size_t i = 0; i < some.len; i++) {
            // "n:*" also matches the highest UID when that's below n.
            if (some.items[i] >= floor) {
                *DECL_PUSH(found, alloc_heap()) = some.items[i];
            }
        }
    }
    buf_drop(&criteria);
    tmail_u32s_drop(&some);
    imap_sort_unique(&found);
    struct tmail_headers headers = {0};
    if (result == status_ok && found.len > 0) {
        result = tmail_imap_headers(im, found.items, found.len, &headers, err);
    }
    if (result == status_ok) {
        // Each moved message is the lowest UID with its whole Message-ID and size, each UID taken once.
        bool *taken = headers.len > 0 ? ALLOC_ZEROED(alloc_heap(), bool, headers.len) : nullptr;
        for (size_t m = 0; m < n; m++) {
            if (!tmail_valid_id(moved[m].id)) {
                continue;
            }
            size_t best = SIZE_MAX;
            for (size_t h = 0; h < headers.len; h++) {
                const struct tmail_header *hd = &headers.items[h];
                bool same = !taken[h] && str_eq(buf_str(&hd->summary.message_id), moved[m].id) &&
                            (moved[m].size == 0 || hd->size == moved[m].size);
                if (same && (best == SIZE_MAX || hd->uid < headers.items[best].uid)) {
                    best = h;
                }
            }
            if (best != SIZE_MAX) {
                taken[best] = true;
                *DECL_PUSH(*out, alloc_heap()) = headers.items[best].uid;
            }
        }
        if (taken != nullptr) {
            ALLOC_DROP(alloc_heap(), taken, headers.len);
        }
        imap_sort_unique(out);
    }
    tmail_headers_drop(&headers);
    tmail_u32s_drop(&found);
    tmail_strs_drop(&ids);
    if (result != status_ok) {
        imap_u32s_clear(out);
    }
    return result;
}

enum status tmail_imap_uids_at(struct tmail_imap *im, uint32_t start, uint32_t end, struct tmail_u32s *out,
                               struct tmail_err *err) {
    imap_u32s_clear(out);
    if (start == 0 || end < start) {
        return status_ok;
    }
    size_t range = (size_t)(end - start) + 1;
    struct buf command;
    buf_init(&command, alloc_heap());
    buf_format(&command, "FETCH %u:%u (UID)", (unsigned)start, (unsigned)end);
    struct imap_fetches fetched = {0};
    enum status result = imap_collect(im, "FETCH", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command),
                                      (range < IMAP_MAX_FLAGS ? range : IMAP_MAX_FLAGS) + 16, (size_t)1 << 20U,
                                      &fetched, err);
    buf_drop(&command);
    for (size_t i = 0; i < fetched.len && result == status_ok; i++) {
        const struct imap_fetch *f = &fetched.items[i];
        if (f->message >= start && f->message <= end && f->has_uid) {
            *DECL_PUSH(*out, alloc_heap()) = f->uid;
        }
    }
    imap_fetches_drop(&fetched);
    imap_sort_unique(out);
    return result;
}

static bool imap_named(str line, str name) {
    return line.len > name.len && line.ptr[name.len] == ':' && imap_eq_nocase(str_slice(line, 0, name.len), name);
}

// The rule genesis's wad left bulk mail out of the archive by (genesis-wad's tm_bulk), over the header's lines.
bool tmail_bulk(str raw) {
    struct buf value;
    buf_init(&value, alloc_heap());
    bool bulk = false, precedence = false;
    for (size_t at = 0; !bulk && at < raw.len;) {
        str rest = str_slice(raw, at, raw.len - at);
        size_t end = str_find(rest, STR("\n"));
        end = end < rest.len ? end : rest.len;
        str line = str_slice(rest, 0, end > 0 && rest.ptr[end - 1] == '\r' ? end - 1 : end);
        at += end + 1;
        bool folded = line.len > 0 && (line.ptr[0] == ' ' || line.ptr[0] == '\t');
        if (folded && precedence) {
            buf_put(&value, line);
            continue;
        }
        // The one before is whole.
        str said = tmail_trim(buf_str(&value));
        bulk = precedence && (imap_eq_nocase(said, STR("bulk")) || imap_eq_nocase(said, STR("list")));
        precedence = !folded && imap_named(line, STR("Precedence"));
        buf_clear(&value);
        if (precedence) {
            buf_put(&value, str_slice(line, 11, line.len - 11));
        }
        bulk = bulk || (!folded && imap_named(line, STR("List-Unsubscribe")));
        if (line.len == 0) {
            break;
        }
    }
    str said = tmail_trim(buf_str(&value));
    bulk = bulk || (precedence && (imap_eq_nocase(said, STR("bulk")) || imap_eq_nocase(said, STR("list"))));
    buf_drop(&value);
    return bulk;
}

enum status tmail_imap_bulk(struct tmail_imap *im, const uint32_t *uids, size_t n, struct tmail_u32s *out,
                            struct tmail_err *err) {
    imap_u32s_clear(out);
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    struct buf command;
    buf_init(&command, alloc_heap());
    enum status result = status_ok;
    for (size_t s = 0; s < sets.len && result == status_ok; s++) {
        buf_clear(&command);
        buf_format(&command, "UID FETCH %.*s (UID BODY.PEEK[HEADER.FIELDS (LIST-UNSUBSCRIBE PRECEDENCE)])",
                   (int)sets.items[s].len, sets.items[s].ptr);
        struct imap_fetches fetched = {0};
        result = imap_collect(im, "FETCH", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), n + 16, (size_t)8 << 20U, &fetched,
                              err);
        for (size_t i = 0; i < fetched.len && result == status_ok; i++) {
            const struct imap_fetch *f = &fetched.items[i];
            if (f->has_uid && f->has_header && tmail_bulk(f->header)) {
                *DECL_PUSH(*out, alloc_heap()) = f->uid;
            }
        }
        imap_fetches_drop(&fetched);
    }
    buf_drop(&command);
    tmail_bufs_drop(&sets);
    imap_sort_unique(out);
    return result;
}

void tmail_uid_flags_list_drop(struct tmail_uid_flags_list *list) {
    for (size_t i = 0; i < list->len; i++) {
        tmail_flags_drop(&list->items[i].flags);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_uid_flags_list){0};
}

enum status tmail_imap_flags(struct tmail_imap *im, uint32_t low, uint32_t high, struct tmail_uid_flags_list *out,
                             struct tmail_err *err) {
    if (low == 0 || high < low) {
        return status_ok;
    }
    size_t range = (size_t)(high - low) + 1;
    struct buf command;
    buf_init(&command, alloc_heap());
    buf_format(&command, "UID FETCH %u:%u (UID FLAGS)", (unsigned)low, (unsigned)high);
    struct imap_fetches fetched = {0};
    enum status result = imap_collect(im, "FETCH", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command),
                                      (range < IMAP_MAX_FLAGS ? range : IMAP_MAX_FLAGS) + 16, TMAIL_IMAP_MAX_MESSAGE,
                                      &fetched, err);
    buf_drop(&command);
    for (size_t i = 0; i < fetched.len && result == status_ok; i++) {
        const struct imap_fetch *f = &fetched.items[i];
        if (imap_deleted(f) || !f->has_uid || f->uid < low || f->uid > high) {
            continue;
        }
        struct tmail_uid_flags *u = DECL_PUSH(*out, alloc_heap());
        u->uid = f->uid;
        imap_flags_of(f, &u->flags);
    }
    imap_fetches_drop(&fetched);
    return result;
}

enum status tmail_imap_body(struct tmail_imap *im, uint32_t uid, struct buf *out, bool *found,
                            struct tmail_err *err) {
    *found = false;
    struct buf command;
    buf_init(&command, alloc_heap());
    buf_format(&command, "UID FETCH %u (UID RFC822.SIZE)", (unsigned)uid);
    struct imap_fetches fetched = {0};
    enum status result =
        imap_collect(im, "FETCH", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), 16, (size_t)1 << 20U, &fetched, err);
    bool there = false;
    uint32_t size = 0;
    for (size_t i = 0; i < fetched.len && result == status_ok && !there; i++) {
        if (fetched.items[i].has_uid && fetched.items[i].uid == uid) {
            there = true;
            size = fetched.items[i].has_size ? fetched.items[i].size : 0;
        }
    }
    imap_fetches_drop(&fetched);
    if (result == status_ok && there && size > TMAIL_IMAP_MAX_MESSAGE) {
        struct buf said;
        buf_init(&said, alloc_heap());
        tmail_size_said(size, &said);
        tmail_fail(err, TMAIL_CLASS(server_refused), "the message is %.*s, too big to download", (int)said.len,
                   said.ptr);
        buf_drop(&said);
        result = status_failed;
    }
    if (result == status_ok && there) {
        // The size the server gave is only its word: the bytes that come are held to the cap too.
        buf_clear(&command);
        buf_format(&command, "UID FETCH %u (UID BODY.PEEK[])", (unsigned)uid);
        result = imap_collect(im, "FETCH", IMAP_BODY_TIMEOUT_MS, buf_str(&command), 16,
                              (size_t)TMAIL_IMAP_MAX_MESSAGE + ((size_t)1 << 20U), &fetched, err);
        for (size_t i = 0; i < fetched.len && result == status_ok; i++) {
            const struct imap_fetch *f = &fetched.items[i];
            if (!f->has_uid || f->uid != uid) {
                continue;
            }
            if (f->has_body && f->body.len > TMAIL_IMAP_MAX_MESSAGE) {
                tmail_fail(err, TMAIL_CLASS(server_refused), "the message is too big to download");
                result = status_failed;
            } else if (f->has_body) {
                buf_put(out, f->body);
                *found = true;
            }
            break;
        }
        imap_fetches_drop(&fetched);
    }
    buf_drop(&command);
    return result;
}

// --- Changes --------------------------------------------------------------------------------------

// +FLAGS or -FLAGS with list (flags already checked) on each command's worth of uids.
STATUS static enum status imap_store_flags(struct tmail_imap *im, const uint32_t *uids, size_t n, str list, bool on,
                                           struct tmail_err *err) {
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    struct buf command;
    buf_init(&command, alloc_heap());
    enum status result = status_ok;
    for (size_t s = 0; s < sets.len && result == status_ok; s++) {
        buf_clear(&command);
        buf_format(&command, "UID STORE %.*s %cFLAGS.SILENT (%.*s)", (int)sets.items[s].len, sets.items[s].ptr,
                   on ? '+' : '-', (int)list.len, list.ptr);
        result = imap_simple(im, "STORE", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), err);
    }
    buf_drop(&command);
    tmail_bufs_drop(&sets);
    return result;
}

enum status tmail_imap_set_flag(struct tmail_imap *im, const uint32_t *uids, size_t n, enum tmail_flag_kind flag,
                                bool on, struct tmail_err *err) {
    str name = STR("\\Seen");
    if (flag == tmail_flag_flagged) {
        name = STR("\\Flagged");
    } else if (flag == tmail_flag_answered) {
        name = STR("\\Answered");
    }
    return imap_store_flags(im, uids, n, name, on, err);
}

enum status tmail_imap_set_keywords(struct tmail_imap *im, const uint32_t *uids, size_t n, const struct buf *keywords,
                                    size_t count, bool on, struct tmail_err *err) {
    bool fine = count > 0;
    for (size_t i = 0; i < count && fine; i++) {
        str k = buf_str(&keywords[i]);
        fine = tmail_is_atom(k) && !str_starts_with(k, STR("\\"));
    }
    if (!fine) {
        tmail_fail(err, TMAIL_CLASS(server_refused), "that isn't a tag the server can keep");
        return status_failed;
    }
    struct buf list;
    buf_init(&list, alloc_heap());
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            buf_put_byte(&list, ' ');
        }
        buf_put(&list, buf_str(&keywords[i]));
    }
    enum status result = imap_store_flags(im, uids, n, buf_str(&list), on, err);
    buf_drop(&list);
    return result;
}

// Marks set deleted and removes them: with UIDPLUS just those; without, a plain EXPUNGE, sent only
// if every message marked deleted is one of ours (else *removed false).
STATUS static enum status imap_expunge(struct tmail_imap *im, str set, const struct tmail_u32s *ours, bool *removed,
                                       struct tmail_err *err) {
    *removed = true;
    struct buf command;
    buf_init(&command, alloc_heap());
    buf_format(&command, "UID STORE %.*s +FLAGS.SILENT (\\Deleted)", (int)set.len, set.ptr);
    enum status result = imap_simple(im, "STORE", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), err);
    if (result == status_ok && im->caps.uidplus) {
        buf_clear(&command);
        buf_format(&command, "UID EXPUNGE %.*s", (int)set.len, set.ptr);
        result = imap_simple(im, "EXPUNGE", TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), err);
    } else if (result == status_ok) {
        // A plain EXPUNGE removes every message marked deleted, also ones another program only
        // marked: it's sent only if all are ours (every delete tuimail still has pending there).
        struct tmail_u32s marked = {0};
        result = tmail_imap_search(im, STR("DELETED"), &marked, err);
        for (size_t i = 0; i < marked.len && result == status_ok; i++) {
            if (!imap_has_uid(ours, marked.items[i])) {
                *removed = false;
            }
        }
        tmail_u32s_drop(&marked);
        if (result == status_ok && *removed) {
            result = imap_simple(im, "EXPUNGE", TMAIL_IMAP_TIMEOUT_MS, STR("EXPUNGE"), err);
        }
    }
    buf_drop(&command);
    return result;
}

enum status tmail_imap_move_to(struct tmail_imap *im, const uint32_t *uids, size_t n, str to, struct tmail_err *err) {
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    struct buf command;
    buf_init(&command, alloc_heap());
    struct tmail_u32s ours = {0};
    enum status result = status_ok;
    for (size_t s = 0; s < sets.len && result == status_ok; s++) {
        str set = buf_str(&sets.items[s]);
        const char *what = im->caps.move ? "MOVE" : "COPY";
        struct imap_cmd check = imap_cmd_new(what, TMAIL_IMAP_TIMEOUT_MS);
        result = imap_valid(&check, to, err);
        if (result != status_ok) {
            break;
        }
        buf_clear(&command);
        buf_format(&command, "UID %s %.*s ", what, (int)set.len, set.ptr);
        imap_quote(to, &command);
        result = imap_simple(im, what, TMAIL_IMAP_TIMEOUT_MS, buf_str(&command), err);
        if (result == status_ok && !im->caps.move) {
            bool removed = false;
            tmail_imap_set_uids(set, &ours);
            result = imap_expunge(im, set, &ours, &removed, err);
        }
    }
    tmail_u32s_drop(&ours);
    buf_drop(&command);
    tmail_bufs_drop(&sets);
    return result;
}

enum status tmail_imap_delete(struct tmail_imap *im, const uint32_t *uids, size_t n, bool *all,
                              struct tmail_err *err) {
    *all = true;
    struct tmail_u32s ours = {0};
    for (size_t i = 0; i < n; i++) {
        *DECL_PUSH(ours, alloc_heap()) = uids[i];
    }
    imap_sort_unique(&ours);
    struct tmail_bufs sets = {0};
    tmail_imap_uid_sets(uids, n, &sets);
    enum status result = status_ok;
    for (size_t s = 0; s < sets.len && result == status_ok; s++) {
        bool removed = false;
        result = imap_expunge(im, buf_str(&sets.items[s]), &ours, &removed, err);
        *all = *all && removed;
    }
    tmail_bufs_drop(&sets);
    tmail_u32s_drop(&ours);
    return result;
}

enum status tmail_imap_append(struct tmail_imap *im, str folder, str raw, const struct tmail_flags *flags,
                              struct tmail_err *err) {
    struct imap_cmd cmd = imap_cmd_new("APPEND", IMAP_BODY_TIMEOUT_MS);
    if (imap_valid(&cmd, folder, err) != status_ok) {
        return status_failed;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, STR("APPEND "));
    imap_quote(folder, &line);
    buf_put(&line, STR(" ("));
    if (flags->seen) {
        buf_put(&line, STR("\\Seen"));
    }
    if (flags->draft) {
        buf_put(&line, flags->seen ? STR(" \\Draft") : STR("\\Draft"));
    }
    buf_format(&line, ") {%zu}", raw.len);
    enum status result = imap_send(im, &cmd, buf_str(&line), err);
    buf_drop(&line);
    if (result == status_ok) {
        result = imap_go_ahead(im, &cmd, STR("could not append mail to mailbox"), err);
    }
    if (result == status_ok) {
        result = imap_write(im, &cmd, raw, err);
    }
    if (result == status_ok) {
        result = imap_write(im, &cmd, STR("\r\n"), err);
    }
    if (result == status_ok) {
        result = imap_finish(im, &cmd, err);
    }
    return result;
}

enum status tmail_imap_create(struct tmail_imap *im, str folder, struct tmail_err *err) {
    struct imap_cmd check = imap_cmd_new("CREATE", TMAIL_IMAP_TIMEOUT_MS);
    if (imap_valid(&check, folder, err) != status_ok) {
        return status_failed;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_put(&line, STR("CREATE "));
    imap_quote(folder, &line);
    enum status result = imap_simple(im, "CREATE", TMAIL_IMAP_TIMEOUT_MS, buf_str(&line), err);
    buf_drop(&line);
    return result;
}

// --- Searching ------------------------------------------------------------------------------------

// The next word of s at *at, split by Unicode's whitespace (Rust's split_whitespace).
static bool imap_next_word(str s, size_t *at, str *word) {
    size_t start = *at;
    while (start < s.len) {
        size_t next = start;
        if (!tmail_is_whitespace(utf8_next(s, &next))) {
            break;
        }
        start = next;
    }
    size_t end = start;
    while (end < s.len) {
        size_t next = end;
        if (tmail_is_whitespace(utf8_next(s, &next))) {
            break;
        }
        end = next;
    }
    *at = end;
    *word = str_slice(s, start, end - start);
    return end > start;
}

static bool imap_ascii(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if ((unsigned char)s.ptr[i] >= 0x80) {
            return false;
        }
    }
    return true;
}

bool tmail_imap_search_criteria(str query, struct buf *out) {
    struct buf criteria;
    buf_init(&criteria, alloc_heap());
    struct buf word;
    buf_init(&word, alloc_heap());
    struct buf tag;
    buf_init(&tag, alloc_heap());
    struct tmail_bufs keywords = {0};
    size_t at = 0;
    str piece;
    for (size_t taken = 0; taken < 8 && imap_next_word(query, &at, &piece); taken++) {
        buf_clear(&word);
        for (size_t i = 0; i < piece.len;) {
            size_t from = i;
            uint32_t c = utf8_next(piece, &i);
            if (!tmail_is_control(c)) {
                buf_put(&word, str_slice(piece, from, i - from));
            }
        }
        if (word.len == 0) {
            continue;
        }
        if (criteria.len > 0) {
            buf_put_byte(&criteria, ' ');
        }
        buf_clear(&tag);
        tmail_bufs_drop(&keywords);
        if (tmail_tag_searched(buf_str(&word), &tag)) {
            tmail_tag_keywords(buf_str(&tag), &keywords);
        }
        if (keywords.len > 0) {
            // Any spelling of the tag (OR takes two at a time).
            struct buf all;
            buf_init(&all, alloc_heap());
            buf_put(&all, STR("KEYWORD "));
            buf_put(&all, buf_str(&keywords.items[0]));
            for (size_t k = 1; k < keywords.len; k++) {
                struct buf next;
                buf_init(&next, alloc_heap());
                buf_put(&next, STR("OR "));
                buf_put(&next, buf_str(&all));
                buf_put(&next, STR(" KEYWORD "));
                buf_put(&next, buf_str(&keywords.items[k]));
                buf_drop(&all);
                all = next;
            }
            buf_put(&criteria, buf_str(&all));
            buf_drop(&all);
        } else {
            buf_put(&criteria, STR("TEXT "));
            if (imap_ascii(buf_str(&word))) {
                imap_quote(buf_str(&word), &criteria);
            } else {
                // A quoted string holds ASCII alone (RFC 3501 9, QUOTED-CHAR): other letters go in a literal.
                buf_format(&criteria, "{%zu}\r\n", word.len);
                buf_put(&criteria, buf_str(&word));
            }
        }
    }
    bool any = criteria.len > 0;
    if (any) {
        if (!imap_ascii(query)) {
            buf_put(out, STR("CHARSET UTF-8 "));
        }
        buf_put(out, buf_str(&criteria));
    }
    tmail_bufs_drop(&keywords);
    buf_drop(&tag);
    buf_drop(&word);
    buf_drop(&criteria);
    return any;
}

// --- IDLE -----------------------------------------------------------------------------------------

// Whether a line says something of the folder: untagged, and more than a plain OK.
static bool imap_news(enum imap_kind kind, struct imap_lex lx) {
    str status;
    return kind != imap_continuation && kind != imap_tagged &&
           !(imap_lex_word(&lx, &status) && imap_eq_nocase(status, STR("OK")));
}

enum status tmail_imap_idle(struct tmail_imap *im, uint64_t limit_ms, bool *changed, struct tmail_err *err) {
    *changed = false;
    struct imap_cmd cmd = imap_cmd_new("IDLE", TMAIL_IMAP_TIMEOUT_MS);
    if (imap_send(im, &cmd, STR("IDLE"), err) != status_ok) {
        return status_failed;
    }
    struct buf raw;
    buf_init(&raw, alloc_heap());
    enum status result = status_ok;
    // Up to the server's go-ahead.
    for (bool ready = false; !ready && result == status_ok;) {
        result = imap_next(im, &cmd, &raw, err);
        if (result != status_ok) {
            break;
        }
        struct imap_lex lx;
        str tag;
        enum imap_kind kind = imap_kind_of(&raw, &lx, &tag);
        ready = kind == imap_continuation;
        str status;
        *changed = *changed || imap_news(kind, lx);
        if (kind == imap_tagged && str_eq(tag, imap_tag(&cmd)) && imap_lex_word(&lx, &status) &&
            !imap_eq_nocase(status, STR("OK"))) {
            imap_lex_spaces(&lx);
            str words = imap_lex_rest(&lx);
            struct buf line;
            buf_init(&line, alloc_heap());
            tmail_one_line(words, 300, &line);
            tmail_fail(err, tmail_class_word(tmail_class_io, STR("ConnectionRefused")), "IDLE: io: %.*s",
                       (int)line.len, line.ptr);
            buf_drop(&line);
            result = status_failed;
        }
    }
    // Then whatever comes first: news, or the end of the wait.
    struct imap_cmd wait = cmd;
    wait.deadline = platform_timer_ms() + limit_ms;
    while (result == status_ok && !*changed) {
        bool partial = false;
        if (imap_next_partial(im, &wait, &raw, &partial, err) != status_ok) {
            if (err->class.kind != tmail_class_timeout || partial) {
                result = status_failed;
            }
            break; // a timeout with nothing read: the wait is over
        }
        struct imap_lex lx;
        str tag;
        enum imap_kind kind = imap_kind_of(&raw, &lx, &tag);
        *changed = imap_news(kind, lx);
    }
    if (result == status_ok) {
        cmd.deadline = platform_timer_ms() + IMAP_DONE_MS;
        result = imap_write(im, &cmd, STR("DONE\r\n"), err);
        // News that crosses it counts too.
        for (bool done = false; result == status_ok && !done;) {
            result = imap_next(im, &cmd, &raw, err);
            if (result == status_ok) {
                struct imap_lex lx;
                str tag;
                enum imap_kind kind = imap_kind_of(&raw, &lx, &tag);
                *changed = *changed || imap_news(kind, lx);
                result = imap_done(&cmd, &raw, &done, err);
            }
        }
    }
    buf_drop(&raw);
    return result;
}
