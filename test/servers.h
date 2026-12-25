// A made-up account's mail servers on 127.0.0.1: IMAP (IDLE, MOVE, UIDPLUS) and SMTP, as much of them as tuimail asks,
// their mail in memory; and the site of a mailing list (HTTP). Each counts what was asked of it, and can be told to refuse
// a move or a delete, to wait before it searches, or to take what it is given and end the connection without a word.
#ifndef TMAIL_TEST_SERVERS_H
#define TMAIL_TEST_SERVERS_H

#include "../src/tmail.h"

#include <platform/ipc.h>
#include <platform/thread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum : size_t { SERVERS_FOLDERS = 5, SERVERS_MAIL = 1200, SERVERS_CONNS = 64 };

struct servers_mail {
    uint32_t uid;
    bool seen, flagged, answered, draft, deleted;
    struct buf tags; // each with a space before it
    struct buf raw;
};

struct servers_folder {
    const char *name, *attribute;
    uint32_t uidvalidity, next;
    struct servers_mail mail[SERVERS_MAIL];
    size_t len;
};

struct servers;
struct servers_conn {
    struct servers *s;
    struct platform_stream c;
    struct platform_thread *thread;
    void (*run)(void *conn);
    char in[4096]; // read and not yet used
    size_t at, len;
};

struct servers {
    struct platform_mutex mu; // guards the folders and sent
    struct servers_folder folders[SERVERS_FOLDERS];
    struct buf sent; // what SMTP took last
    struct buf clicked; // what the list's site was sent last
    struct platform_tcp_listener imap, smtp, list;
    uint16_t imap_port, smtp_port, list_port;
    struct platform_thread *imap_thread, *smtp_thread, *list_thread;
    struct servers_conn conns[SERVERS_CONNS];
    size_t conns_len;
    atomic_uint changes; // made to the mail: what IDLE tells
    atomic_int logins, idles, selects, headers, bodies, stores, moves, appends, taken, searches, clicks;
    atomic_int flags;     // messages whose flags alone it told
    atomic_int texts;     // messages whose text it asked for
    atomic_int list_says; // the HTTP status the list's site answers; 0: nothing, the connection ended
    atomic_bool holds;    // a search for words waits
    atomic_bool refuses; // a move and a delete: NO
    atomic_bool cuts;    // the message taken, the connection ended
    atomic_bool later;   // nobody signs in to send: 454
    atomic_bool stands;  // a message's text is asked for, and then not read
    atomic_uint withheld;  // the UID of a message it gives nothing of: NO, to all asked for with it
    atomic_uint estimates; // how many bytes more than a message has it says, as a server that only estimates does
};

// ---- its mail, mu held

static struct servers_folder *servers_folder(struct servers *s, str name) {
    for (size_t i = 0; i < SERVERS_FOLDERS; i++) {
        if (str_eq(str_from(s->folders[i].name), name)) {
            return &s->folders[i];
        }
    }
    return nullptr;
}

static struct servers_mail *servers_put(struct servers *s, struct servers_folder *f, str raw) {
    if (f->len == SERVERS_MAIL) {
        fault("the made-up server is full");
    }
    struct servers_mail *m = &f->mail[f->len++];
    *m = (struct servers_mail){.uid = f->next++};
    buf_init(&m->raw, alloc_heap());
    buf_init(&m->tags, alloc_heap());
    buf_put(&m->raw, raw);
    atomic_fetch_add(&s->changes, 1);
    return m;
}

static void servers_take(struct servers *s, struct servers_folder *f, size_t i) {
    buf_drop(&f->mail[i].raw);
    buf_drop(&f->mail[i].tags);
    memmove(&f->mail[i], &f->mail[i + 1], (f->len - i - 1) * sizeof f->mail[0]);
    f->len--;
    atomic_fetch_add(&s->changes, 1);
}

// ---- a connection's words

// A line without its end; false at the connection's. wait_ms 0: as long as it takes; else *none says none came by then.
static bool servers_line(struct servers_conn *c, struct buf *line, uint64_t wait_ms, bool *none) {
    buf_clear(line);
    for (;;) {
        while (c->at < c->len) {
            char ch = c->in[c->at++];
            if (ch == '\n') {
                line->len -= line->len > 0 && line->ptr[line->len - 1] == '\r' ? 1 : 0;
                return true;
            }
            buf_put_byte(line, ch);
        }
        enum platform_stream_failure why = platform_stream_other;
        struct error err;
        c->at = c->len = 0;
        if (platform_stream_read_within(c->c, c->in, sizeof c->in, wait_ms, &c->len, &why, &err) != status_ok) {
            c->len = 0;
            if (none != nullptr && why == platform_stream_timed_out) {
                *none = true;
                return true;
            }
            return false;
        }
        if (c->len == 0) {
            return false;
        }
    }
}

static bool servers_bytes(struct servers_conn *c, size_t n, struct buf *out) {
    while (out->len < n) {
        if (c->at == c->len) {
            enum platform_stream_failure why;
            struct error err;
            c->at = c->len = 0;
            if (platform_stream_read_within(c->c, c->in, sizeof c->in, 0, &c->len, &why, &err) != status_ok ||
                c->len == 0) {
                c->len = 0;
                return false;
            }
        }
        size_t some = c->len - c->at < n - out->len ? c->len - c->at : n - out->len;
        buf_put(out, (str){&c->in[c->at], some});
        c->at += some;
    }
    return true;
}

static void servers_say(struct servers_conn *c, str words) {
    struct error err;
    (void)platform_stream_write_all(c->c, words, &err); // the other end may have gone
}

// The next word of *rest: up to a space, or what a quoted string holds.
static str servers_word(str *rest) {
    while (rest->len > 0 && rest->ptr[0] == ' ') {
        *rest = str_slice(*rest, 1, rest->len - 1);
    }
    bool quoted = rest->len > 0 && rest->ptr[0] == '"';
    str from = quoted ? str_slice(*rest, 1, rest->len - 1) : *rest;
    size_t end = str_find(from, quoted ? STR("\"") : STR(" "));
    end = end < from.len ? end : from.len;
    size_t used = end + (quoted ? 2 : 0);
    *rest = used < rest->len ? str_slice(*rest, used, rest->len - used) : STR("");
    return str_slice(from, 0, end);
}

static uint32_t servers_number(str s, size_t *at) {
    uint32_t n = 0;
    while (*at < s.len && s.ptr[*at] >= '0' && s.ptr[*at] <= '9') {
        n = (n * 10) + (uint32_t)(s.ptr[(*at)++] - '0');
    }
    return n;
}

// Whether set ("1:4,9,12:*") has n; its * is highest.
static bool servers_in(str set, uint32_t n, uint32_t highest) {
    for (size_t at = 0; at < set.len;) {
        uint32_t low = servers_number(set, &at);
        uint32_t high = low;
        if (at < set.len && set.ptr[at] == ':') {
            at++;
            bool star = at < set.len && set.ptr[at] == '*';
            high = star ? highest : servers_number(set, &at);
            at += star ? 1 : 0;
        }
        if (n >= (low < high ? low : high) && n <= (low < high ? high : low)) {
            return true;
        }
        at++; // the comma
    }
    return false;
}

static bool servers_has(str text, const char *what) { return str_find(text, str_from(what)) < text.len; }

// ---- IMAP

static void servers_flags(const struct servers_mail *m, struct buf *out) {
    struct buf f;
    buf_init(&f, alloc_heap());
    buf_format(&f, "%s%s%s%s%s%.*s", m->seen ? " \\Seen" : "", m->flagged ? " \\Flagged" : "",
               m->answered ? " \\Answered" : "", m->draft ? " \\Draft" : "", m->deleted ? " \\Deleted" : "",
               (int)m->tags.len, m->tags.ptr);
    buf_format(out, "FLAGS (%.*s)", f.len > 0 ? (int)f.len - 1 : 0, f.len > 0 ? f.ptr + 1 : "");
    buf_drop(&f);
}

static void servers_fetch(struct servers *s, struct servers_folder *f, str set, str items, bool by_uid,
                          struct buf *out) {
    bool body = servers_has(items, "BODY.PEEK[]"), header = servers_has(items, "BODY.PEEK[HEADER");
    for (size_t i = 0; i < f->len; i++) {
        const struct servers_mail *m = &f->mail[i];
        if (!servers_in(set, by_uid ? m->uid : (uint32_t)i + 1, by_uid ? f->next - 1 : (uint32_t)f->len)) {
            continue;
        }
        buf_format(out, "* %zu FETCH (UID %u", i + 1, (unsigned)m->uid);
        if (servers_has(items, "FLAGS")) {
            buf_put_byte(out, ' ');
            servers_flags(m, out);
        }
        if (servers_has(items, "RFC822.SIZE")) {
            buf_format(out, " RFC822.SIZE %zu", m->raw.len + atomic_load(&s->estimates));
        }
        if (servers_has(items, "INTERNALDATE")) {
            buf_put(out, STR(" INTERNALDATE \"01-Dec-2026 08:00:00 +0000\""));
        }
        if (body || header) {
            str raw = buf_str(&m->raw);
            str some = body ? raw : str_slice(raw, 0, str_find(raw, STR("\r\n\r\n")) + 4);
            buf_format(out, " BODY[%s] {%zu}\r\n", body ? "" : "HEADER", some.len);
            buf_put(out, some);
            atomic_fetch_add(body ? &s->bodies : &s->headers, servers_has(items, "UNSUBSCRIBE") ? 0 : 1);
        } else {
            atomic_fetch_add(&s->flags, 1);
        }
        buf_put(out, STR(")\r\n"));
    }
}

static void servers_search(struct servers_folder *f, str criteria, struct buf *out) {
    str rest = criteria;
    str set = STR("1:*");
    if (str_starts_with(rest, STR("UID "))) {
        (void)servers_word(&rest);
        set = servers_word(&rest);
    }
    buf_put(out, STR("* SEARCH"));
    for (size_t i = 0; i < f->len; i++) {
        const struct servers_mail *m = &f->mail[i];
        bool is = servers_in(set, m->uid, f->next - 1);
        is = is && (!servers_has(rest, "UNSEEN") || !m->seen) && (!servers_has(rest, "DELETED") || m->deleted);
        size_t id = str_find(rest, STR("\"<"));
        if (is && id < rest.len) {
            // One Message-ID, or any of some.
            is = false;
            for (str ids = rest; (id = str_find(ids, STR("\"<"))) < ids.len;) {
                ids = str_slice(ids, id + 1, ids.len - id - 1);
                size_t end = str_find(ids, STR("\""));
                is = is || str_find(buf_str(&m->raw), str_slice(ids, 0, end)) < m->raw.len;
                ids = str_slice(ids, end + 1, ids.len - end - 1);
            }
        }
        for (str words = rest; is && (id = str_find(words, STR("TEXT \""))) < words.len;) {
            words = str_slice(words, id + 6, words.len - id - 6);
            size_t end = str_find(words, STR("\""));
            is = str_find(buf_str(&m->raw), str_slice(words, 0, end)) < m->raw.len;
        }
        if (is) {
            buf_format(out, " %u", (unsigned)m->uid);
        }
    }
    buf_put(out, STR("\r\n"));
}

static void servers_store(struct servers *s, struct servers_folder *f, str set, bool on, str flags) {
    for (size_t i = 0; i < f->len; i++) {
        struct servers_mail *m = &f->mail[i];
        if (!servers_in(set, m->uid, f->next - 1)) {
            continue;
        }
        m->seen = servers_has(flags, "\\Seen") ? on : m->seen;
        m->flagged = servers_has(flags, "\\Flagged") ? on : m->flagged;
        m->answered = servers_has(flags, "\\Answered") ? on : m->answered;
        m->deleted = servers_has(flags, "\\Deleted") ? on : m->deleted;
        if (!servers_has(flags, "\\")) {
            buf_clear(&m->tags); // one tag a message is all the tests have
            buf_format(&m->tags, "%s%.*s", on ? " " : "", on ? (int)flags.len - 2 : 0, flags.ptr + 1);
        }
    }
    atomic_fetch_add(&s->stores, 1);
    atomic_fetch_add(&s->changes, 1);
}

static void servers_select(struct servers *s, struct servers_folder *f, struct buf *out) {
    buf_format(out,
               "* %zu EXISTS\r\n* 0 RECENT\r\n* FLAGS (\\Seen \\Answered \\Flagged \\Deleted \\Draft)\r\n"
               "* OK [PERMANENTFLAGS (\\Seen \\Answered \\Flagged \\Deleted \\Draft \\*)] kept\r\n"
               "* OK [UIDVALIDITY %u] valid\r\n* OK [UIDNEXT %u] next\r\n* OK [HIGHESTMODSEQ %u] so far\r\n",
               f->len, (unsigned)f->uidvalidity, (unsigned)f->next, atomic_load(&s->changes) + 1);
}

// One command but IDLE and APPEND, its answer to its tagged line's words put in out: mu held.
static const char *servers_do(struct servers *s, struct servers_folder **at, str verb, str rest, struct buf *out) {
    if (str_eq(verb, STR("LOGIN"))) {
        atomic_fetch_add(&s->logins, 1);
    } else if (str_eq(verb, STR("CAPABILITY"))) {
        buf_put(out, STR("* CAPABILITY IMAP4rev1 IDLE MOVE UIDPLUS\r\n"));
    } else if (str_eq(verb, STR("LIST"))) {
        for (size_t i = 0; i < SERVERS_FOLDERS; i++) {
            buf_format(out, "* LIST (\\HasNoChildren%s) \"/\" \"%s\"\r\n", s->folders[i].attribute, s->folders[i].name);
        }
    } else if (str_eq(verb, STR("STATUS")) || str_eq(verb, STR("SELECT")) || str_eq(verb, STR("EXAMINE"))) {
        str name = servers_word(&rest);
        struct servers_folder *f = servers_folder(s, name);
        if (f == nullptr) {
            return "NO there is no such folder";
        }
        if (verb.ptr[1] != 'T') {
            *at = f;
            atomic_fetch_add(&s->selects, 1);
            servers_select(s, f, out);
            return "OK done";
        }
        size_t unseen = 0;
        for (size_t i = 0; i < f->len; i++) {
            unseen += f->mail[i].seen ? 0 : 1;
        }
        buf_format(out, "* STATUS \"%s\" (MESSAGES %zu UNSEEN %zu UIDVALIDITY %u UIDNEXT %u)\r\n", f->name, f->len,
                   unseen, (unsigned)f->uidvalidity, (unsigned)f->next);
    } else if (str_eq(verb, STR("FETCH")) && *at != nullptr) {
        str set = servers_word(&rest);
        servers_fetch(s, *at, set, rest, false, out);
    } else if (str_eq(verb, STR("UID")) && *at != nullptr) {
        str what = servers_word(&rest);
        if (str_eq(what, STR("SEARCH"))) {
            servers_search(*at, rest, out);
            return "OK done";
        }
        str set = servers_word(&rest);
        bool expunges = str_eq(what, STR("EXPUNGE")), moves = str_eq(what, STR("MOVE"));
        if ((expunges || moves) && atomic_load(&s->refuses)) {
            return "NO [CANNOT] this mailbox is read-only today";
        }
        const uint32_t withheld = atomic_load(&s->withheld);
        if (str_eq(what, STR("FETCH")) && withheld != 0 && servers_has(rest, "BODY") &&
            servers_in(set, withheld, (*at)->next - 1)) {
            return "NO [CANNOT] one of them can't be read";
        }
        if (str_eq(what, STR("FETCH"))) {
            servers_fetch(s, *at, set, rest, true, out);
        } else if (str_eq(what, STR("STORE"))) {
            str how = servers_word(&rest);
            servers_store(s, *at, set, how.ptr[0] == '+', str_slice(rest, 1, rest.len - 1));
        } else if (expunges || moves) {
            struct servers_folder *to = moves ? servers_folder(s, servers_word(&rest)) : nullptr;
            if (moves && to == nullptr) {
                return "NO [TRYCREATE] there is no such folder";
            }
            atomic_fetch_add(&s->moves, moves ? 1 : 0);
            struct servers_folder *f = *at;
            uint32_t highest = f->next - 1;
            for (size_t i = 0; i < f->len;) {
                if (!servers_in(set, f->mail[i].uid, highest) || (expunges && !f->mail[i].deleted)) {
                    i++;
                    continue;
                }
                bool there = false; // one the folder has already stays the one it has, as in Gmail's All Mail
                for (size_t k = 0; moves && k < to->len; k++) {
                    there = there || str_eq(buf_str(&to->mail[k].raw), buf_str(&f->mail[i].raw));
                }
                if (moves && !there) {
                    struct servers_mail *m = servers_put(s, to, buf_str(&f->mail[i].raw));
                    m->seen = f->mail[i].seen;
                    m->flagged = f->mail[i].flagged;
                }
                servers_take(s, f, i);
            }
        }
    }
    return "OK done";
}

// APPEND's folder, flags and literal.
static bool servers_append(struct servers_conn *c, str rest, struct buf *out) {
    struct servers *s = c->s;
    str name = servers_word(&rest);
    size_t brace = str_find(rest, STR("{"));
    size_t at = brace + 1;
    uint32_t n = servers_number(rest, &at);
    servers_say(c, STR("+ go on\r\n"));
    struct buf raw, end;
    buf_init(&raw, alloc_heap());
    buf_init(&end, alloc_heap());
    bool up = servers_bytes(c, n, &raw) && servers_line(c, &end, 0, nullptr);
    if (up) {
        platform_mutex_lock(&s->mu);
        struct servers_mail *m = servers_put(s, servers_folder(s, name), buf_str(&raw));
        m->seen = servers_has(rest, "\\Seen");
        m->draft = servers_has(rest, "\\Draft");
        platform_mutex_unlock(&s->mu);
        atomic_fetch_add(&s->appends, 1);
    }
    buf_drop(&end);
    buf_drop(&raw);
    buf_put(out, STR(""));
    return up;
}

// IDLE: told of the first change, until the other end says DONE.
static bool servers_idle(struct servers_conn *c, struct buf *line) {
    struct servers *s = c->s;
    unsigned from = atomic_load(&s->changes);
    servers_say(c, STR("+ idling\r\n"));
    atomic_fetch_add(&s->idles, 1);
    for (;;) {
        bool none = false;
        if (!servers_line(c, line, 20, &none)) {
            return false;
        }
        if (!none) {
            return true; // DONE
        }
        if (atomic_load(&s->changes) != from) {
            from = atomic_load(&s->changes);
            servers_say(c, STR("* 1 EXISTS\r\n"));
        }
    }
}

// The literals a command's line ends with, each taken as a quoted string is; false at the connection's end, and for a
// letter past ASCII outside one, which a server may not take (RFC 3501 9).
static bool servers_literals(struct servers_conn *c, struct buf *line) {
    struct buf more;
    buf_init(&more, alloc_heap());
    bool up = true;
    for (size_t from = 0; up;) {
        for (size_t i = from; i < line->len; i++) {
            up = up && (unsigned char)line->ptr[i] < 0x80;
        }
        str said = buf_str(line);
        size_t brace = str_find(said, STR("{"));
        if (!up || brace == said.len || said.ptr[said.len - 1] != '}') {
            break;
        }
        size_t at = brace + 1;
        uint32_t n = servers_number(said, &at);
        servers_say(c, STR("+ go on\r\n"));
        line->len = brace;
        buf_put_byte(line, '"');
        buf_clear(&more);
        up = servers_bytes(c, n, &more);
        buf_put(line, buf_str(&more));
        buf_put_byte(line, '"');
        from = line->len;
        up = up && servers_line(c, &more, 0, nullptr);
        buf_put(line, buf_str(&more));
    }
    buf_drop(&more);
    return up;
}

static void servers_imap(void *arg) {
    struct servers_conn *c = arg;
    struct servers *s = c->s;
    struct servers_folder *at = nullptr;
    struct buf line, out, tag;
    buf_init(&line, alloc_heap());
    buf_init(&out, alloc_heap());
    buf_init(&tag, alloc_heap());
    servers_say(c, STR("* OK made up\r\n"));
    while (servers_line(c, &line, 0, nullptr)) {
        if (str_find(buf_str(&line), STR(" APPEND ")) == line.len && !servers_literals(c, &line)) {
            break;
        }
        str rest = buf_str(&line);
        buf_clear(&tag);
        buf_clear(&out);
        buf_put(&tag, servers_word(&rest));
        str verb = servers_word(&rest);
        const char *said = "OK done";
        if (str_eq(verb, STR("IDLE"))) {
            if (!servers_idle(c, &line)) {
                break;
            }
        } else if (str_eq(verb, STR("APPEND"))) {
            if (!servers_append(c, rest, &out)) {
                break;
            }
        } else {
            if (servers_has(rest, "TEXT \"")) {
                atomic_fetch_add(&s->searches, 1);
                while (atomic_load(&s->holds)) {
                    platform_retry_pause_ms(10);
                }
            }
            platform_mutex_lock(&s->mu);
            said = servers_do(s, &at, verb, rest, &out);
            platform_mutex_unlock(&s->mu);
        }
        buf_format(&out, "%.*s %s\r\n", (int)tag.len, tag.ptr, said);
        servers_say(c, buf_str(&out));
    }
    platform_stream_shutdown(c->c);
    buf_drop(&tag);
    buf_drop(&out);
    buf_drop(&line);
}

// ---- SMTP

static void servers_smtp(void *arg) {
    struct servers_conn *c = arg;
    struct servers *s = c->s;
    struct buf line, mail;
    buf_init(&line, alloc_heap());
    buf_init(&mail, alloc_heap());
    servers_say(c, STR("220 made up\r\n"));
    while (servers_line(c, &line, 0, nullptr)) {
        str said = buf_str(&line);
        if (str_starts_with(said, STR("EHLO"))) {
            servers_say(c, STR("250-made up\r\n250 AUTH PLAIN\r\n"));
        } else if (str_starts_with(said, STR("AUTH"))) {
            servers_say(c, atomic_load(&s->later) ? STR("454 4.7.0 try again later\r\n") : STR("235 in\r\n"));
        } else if (str_starts_with(said, STR("DATA"))) {
            atomic_fetch_add(&s->texts, 1);
            while (atomic_load(&s->stands)) {
                platform_retry_pause_ms(10);
            }
            servers_say(c, STR("354 go on\r\n"));
            bool up = true;
            while ((up = servers_line(c, &line, 0, nullptr)) && !str_eq(buf_str(&line), STR("."))) {
                buf_put(&mail, buf_str(&line));
                buf_put(&mail, STR("\r\n"));
            }
            if (!up) {
                break;
            }
            platform_mutex_lock(&s->mu);
            buf_clear(&s->sent);
            buf_put(&s->sent, buf_str(&mail));
            platform_mutex_unlock(&s->mu);
            atomic_fetch_add(&s->taken, 1);
            if (atomic_load(&s->cuts)) {
                break;
            }
            servers_say(c, STR("250 taken\r\n"));
        } else {
            servers_say(c, STR("250 yes\r\n"));
        }
    }
    platform_stream_shutdown(c->c);
    buf_drop(&mail);
    buf_drop(&line);
}

// ---- the list's site

static void servers_list(void *arg) {
    struct servers_conn *c = arg;
    struct servers *s = c->s;
    struct buf line, all;
    buf_init(&line, alloc_heap());
    buf_init(&all, alloc_heap());
    size_t length = 0;
    bool up = true;
    while ((up = servers_line(c, &line, 0, nullptr)) && line.len > 0) {
        str said = buf_str(&line);
        size_t at = 16;
        length = str_starts_with(said, STR("Content-Length: ")) ? servers_number(said, &at) : length;
        buf_put(&all, said);
        buf_put_byte(&all, '\n');
    }
    struct buf body;
    buf_init(&body, alloc_heap());
    if (up && servers_bytes(c, length, &body)) {
        platform_mutex_lock(&s->mu);
        buf_clear(&s->clicked);
        buf_put(&s->clicked, buf_str(&all));
        buf_put_byte(&s->clicked, '\n');
        buf_put(&s->clicked, buf_str(&body));
        platform_mutex_unlock(&s->mu);
        atomic_fetch_add(&s->clicks, 1);
        int status = atomic_load(&s->list_says);
        if (status != 0) {
            buf_clear(&line);
            buf_format(&line, "HTTP/1.1 %d made up\r\nLocation: https://elsewhere.example.org/\r\n\r\n", status);
            servers_say(c, buf_str(&line));
        }
    }
    platform_stream_shutdown(c->c);
    buf_drop(&body);
    buf_drop(&all);
    buf_drop(&line);
}

// ---- all

static void servers_accept(struct servers *s, struct platform_tcp_listener *l, void (*run)(void *conn)) {
    struct platform_stream c;
    struct error err;
    while (platform_tcp_accept(l, &c, &err) == status_ok) {
        platform_mutex_lock(&s->mu);
        if (s->conns_len == SERVERS_CONNS) {
            fault("the made-up servers have had too many connections");
        }
        struct servers_conn *to = &s->conns[s->conns_len++];
        *to = (struct servers_conn){.s = s, .c = c, .run = run};
        if (platform_thread_start(run, to, 0, "made-up server", &to->thread, &err) !=
            status_ok) {
            fault("the made-up server: %s", err.text);
        }
        platform_mutex_unlock(&s->mu);
    }
}

static void servers_imap_run(void *arg) {
    struct servers *s = arg;
    servers_accept(s, &s->imap, servers_imap);
}

static void servers_smtp_run(void *arg) {
    struct servers *s = arg;
    servers_accept(s, &s->smtp, servers_smtp);
}

static void servers_list_run(void *arg) {
    struct servers *s = arg;
    servers_accept(s, &s->list, servers_list);
}

static struct servers *servers_new(void) {
    struct servers *s = ALLOC_ZEROED(alloc_heap(), struct servers, 1);
    platform_mutex_init(&s->mu);
    buf_init(&s->sent, alloc_heap());
    buf_init(&s->clicked, alloc_heap());
    atomic_store(&s->list_says, 200);
    static const char *const names[SERVERS_FOLDERS][2] = {
        {"INBOX", ""}, {"Sent", " \\Sent"}, {"Drafts", " \\Drafts"}, {"Trash", " \\Trash"}, {"Boat", ""}};
    for (size_t i = 0; i < SERVERS_FOLDERS; i++) {
        s->folders[i].name = names[i][0];
        s->folders[i].attribute = names[i][1];
        s->folders[i].uidvalidity = 100 + (uint32_t)i;
        s->folders[i].next = 1;
    }
    struct error err;
    bool in_use = false;
    if (platform_tcp_listen(0, &s->imap, &s->imap_port, &in_use, &err) != status_ok ||
        platform_tcp_listen(0, &s->smtp, &s->smtp_port, &in_use, &err) != status_ok ||
        platform_tcp_listen(0, &s->list, &s->list_port, &in_use, &err) != status_ok ||
        platform_thread_start(servers_list_run, s, 0, "made-up list", &s->list_thread, &err) != status_ok ||
        platform_thread_start(servers_imap_run, s, 0, "made-up IMAP", &s->imap_thread, &err) != status_ok ||
        platform_thread_start(servers_smtp_run, s, 0, "made-up SMTP", &s->smtp_thread, &err) != status_ok) {
        fault("the made-up servers: %s", err.text);
    }
    return s;
}

static void servers_free(struct servers *s) {
    platform_tcp_listener_stop(&s->imap);
    platform_tcp_listener_stop(&s->smtp);
    platform_tcp_listener_stop(&s->list);
    platform_thread_join(s->imap_thread);
    platform_thread_join(s->smtp_thread);
    platform_thread_join(s->list_thread);
    platform_tcp_listener_close(&s->imap);
    platform_tcp_listener_close(&s->smtp);
    platform_tcp_listener_close(&s->list);
    for (size_t i = 0; i < s->conns_len; i++) {
        platform_stream_shutdown(s->conns[i].c);
        platform_thread_join(s->conns[i].thread);
        platform_stream_close(&s->conns[i].c);
    }
    for (size_t i = 0; i < SERVERS_FOLDERS; i++) {
        while (s->folders[i].len > 0) {
            servers_take(s, &s->folders[i], s->folders[i].len - 1);
        }
    }
    buf_drop(&s->sent);
    buf_drop(&s->clicked);
    platform_mutex_finish(&s->mu);
    ALLOC_DROP(alloc_heap(), s, 1);
}

// ---- for a test

// raw come to a folder: its UID.
static uint32_t servers_deliver(struct servers *s, const char *folder, str raw) {
    platform_mutex_lock(&s->mu);
    uint32_t uid = servers_put(s, servers_folder(s, str_from(folder)), raw)->uid;
    platform_mutex_unlock(&s->mu);
    return uid;
}

// The message under uid in folder as it is there now; its uid is 0 when it isn't. Its bytes are the server's.
static struct servers_mail servers_look(struct servers *s, const char *folder, uint32_t uid) {
    struct servers_mail found = {};
    platform_mutex_lock(&s->mu);
    const struct servers_folder *f = servers_folder(s, str_from(folder));
    for (size_t i = 0; i < f->len; i++) {
        found = f->mail[i].uid == uid ? f->mail[i] : found;
    }
    platform_mutex_unlock(&s->mu);
    return found;
}

static size_t servers_count(struct servers *s, const char *folder) {
    platform_mutex_lock(&s->mu);
    size_t n = servers_folder(s, str_from(folder))->len;
    platform_mutex_unlock(&s->mu);
    return n;
}

#endif
