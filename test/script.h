// A server in the test itself, for the protocols' tests: pop3.rs's scripted(), which answers each
// line it reads with the next of a script's answers, checking the line is what's expected. A step
// whose expect is nullptr is answered at once, without reading. Once a line isn't what's expected,
// or the script is done, the server has hung up: what's read then is the end.
#ifndef TMAIL_TEST_SCRIPT_H
#define TMAIL_TEST_SCRIPT_H

#include <stdio.h>

#include "../src/tmail.h"
#include "check.h"

struct script_step {
    const char *expect; // the line, without its line break; nullptr: none read
    str answer;
};

struct script {
    const struct script_step *steps;
    size_t len;
    size_t next;
    struct buf pending; // answers not read yet
    size_t at;          // how much of pending has been read
    struct buf partial; // a line written in part
    bool hung_up;
    bool wrong; // a line wasn't what was expected
    size_t chunk; // the most one read gives (0: all it can), to read lines in pieces
};

static inline void script_answer_unasked(struct script *s) {
    while (s->next < s->len && s->steps[s->next].expect == nullptr) {
        buf_put(&s->pending, s->steps[s->next].answer);
        s->next++;
    }
}

static inline void script_init(struct script *s, const struct script_step *steps, size_t len) {
    *s = (struct script){.steps = steps, .len = len};
    buf_init(&s->pending, alloc_heap());
    buf_init(&s->partial, alloc_heap());
    script_answer_unasked(s);
}

static inline void script_drop(struct script *s) {
    buf_drop(&s->pending);
    buf_drop(&s->partial);
}

// Whether every step was taken and every line was what was expected.
static inline bool script_done(const struct script *s) {
    return !s->wrong && s->next == s->len;
}

STATUS static inline enum status script_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                               struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct script *s = self;
    size_t left = s->pending.len - s->at;
    size_t n = left < cap ? left : cap;
    if (s->chunk > 0 && n > s->chunk) {
        n = s->chunk;
    }
    for (size_t i = 0; i < n; i++) {
        ((char *)buffer)[i] = s->pending.ptr[s->at + i];
    }
    s->at += n;
    *got = n;
    return status_ok;
}

STATUS static inline enum status script_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    (void)ms;
    struct script *s = self;
    if (s->hung_up) {
        tmail_fail(err, tmail_class_word(tmail_class_io, STR("BrokenPipe")), "the server hung up");
        return status_failed;
    }
    buf_put(&s->partial, bytes);
    for (;;) {
        str written = buf_str(&s->partial);
        size_t end = str_find(written, STR("\n"));
        if (end == written.len) {
            break;
        }
        str line = str_slice(written, 0, end);
        if (line.len > 0 && line.ptr[line.len - 1] == '\r') {
            line.len--;
        }
        const char *expect = s->next < s->len ? s->steps[s->next].expect : nullptr;
        if (expect == nullptr || !str_eq(line, str_from(expect))) {
            fprintf(stderr, "the server read \"%.*s\", not \"%s\"\n", (int)line.len, line.ptr,
                    expect == nullptr ? "(nothing)" : expect);
            s->wrong = true;
            s->hung_up = true;
            buf_clear(&s->partial);
            return status_ok;
        }
        buf_put(&s->pending, s->steps[s->next].answer);
        s->next++;
        script_answer_unasked(s);
        struct buf rest;
        buf_init(&rest, alloc_heap());
        buf_put(&rest, str_slice(written, end + 1, written.len - end - 1));
        buf_clear(&s->partial);
        buf_put(&s->partial, buf_str(&rest));
        buf_drop(&rest);
    }
    if (s->next == s->len) {
        s->hung_up = true;
    }
    return status_ok;
}

static inline struct tmail_io script_io(struct script *s) {
    return (struct tmail_io){.self = s, .read = script_read, .write = script_write};
}

// What an error a server's words went into is logged as: its class, and not those words.
static inline bool kept_out(const struct tmail_err *err, struct tmail_class class) {
    str text = tmail_err_text(err);
    str private = STR("private.person");
    bool ok = str_find(text, private) < text.len;
    if (!ok) {
        fprintf(stderr, "the test's error has nothing private in it: %s\n", err->e.text);
    }
    if (!tmail_class_eq(err->class, class)) {
        fprintf(stderr, "the class isn't the one expected: %s\n", err->e.text);
        ok = false;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    tmail_log_failure_line(STR("checking for mail"), 1, err->class, &line);
    if (str_find(buf_str(&line), private) < line.len) {
        fprintf(stderr, "private words are in %.*s\n", (int)line.len, line.ptr);
        ok = false;
    }
    buf_drop(&line);
    return ok;
}

#endif
