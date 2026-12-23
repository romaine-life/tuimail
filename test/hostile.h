// Messages and answers made to cost far more than their length, or to be misread: one small case for each fault found
// by the fuzz targets (fuzz/) and by reading. hostile_full_test.c (at night) reads them whole: the costly ones in a second
// or so, and they took ten to minutes, or memory by their square, before their reader had a limit. hostile_test.c reads an
// eighth of each in every build: that none crashes its reader, holds it for ever or runs it out of memory.
#ifndef TUIMAIL_TEST_HOSTILE_H
#define TUIMAIL_TEST_HOSTILE_H
#include "../src/tmail.h"

#include <stdatomic.h>
#include <stdio.h>

#include "check.h"
#include "platform/usage.h"
#include "script.h"

// The heap, with the most held at once counted.
static _Atomic size_t held;
static _Atomic size_t most;

static void hold(size_t n) {
    size_t now = atomic_fetch_add(&held, n) + n;
    size_t was = atomic_load(&most);
    while (now > was && !atomic_compare_exchange_weak(&most, &was, now)) {
    }
}

static void *counted_grab(struct allocator *self, size_t n, size_t align, struct alloc_site at) {
    (void)self;
    struct allocator *heap = alloc_heap_runtime();
    hold(n);
    return heap->grab(heap, n, align, at);
}

static void *counted_resize(struct allocator *self, void *p, size_t old, size_t n, size_t align, struct alloc_site at) {
    (void)self;
    struct allocator *heap = alloc_heap_runtime();
    hold(n);
    void *q = heap->resize(heap, p, old, n, align, at);
    atomic_fetch_sub(&held, old);
    return q;
}

static void counted_drop(struct allocator *self, void *p, size_t n, size_t align, struct alloc_site at) {
    (void)self;
    struct allocator *heap = alloc_heap_runtime();
    atomic_fetch_sub(&held, n);
    heap->drop(heap, p, n, align, at);
}

static struct allocator counted = {.grab = counted_grab, .resize = counted_resize, .drop = counted_drop};

static void again(struct buf *b, const char *piece, size_t n) {
    for (size_t i = 0; i < n; i++) {
        buf_put(b, str_from(piece));
    }
}

// How many of a case's pieces are written: one in HOSTILE_SHARE.
static size_t share(size_t n) {
    return n / HOSTILE_SHARE;
}

#define HTML "Content-Type: text/html\r\n\r\n"

static void encoded_words(struct buf *b) {
    buf_put(b, STR("From: "));
    again(b, "=?aa?q? ", share(13'000));
    buf_put(b, STR("\r\n\r\nx"));
}

static void deep_boundary(struct buf *b) {
    buf_put(b, STR("Content-Type: multipart/mixed; boundary="));
    again(b, "zzzzzzzzzz", 2000);
    buf_put(b, STR("\r\n\r\n--"));
    again(b, "zzzzzzzzzz", 2000);
    buf_put(b, STR("\n"));
    again(b, "Content-Type: message/rfc822\n\n", share(10'000));
}

static void lost_boundaries(struct buf *b) {
    buf_put(b, STR("Content-Type: multipart/mixed; boundary=b\r\n\r\n"));
    again(b, "--b\nContent-Type: multipart/x; boundary=zz\n\n", share(14'000));
}

static void continuations(struct buf *b) {
    buf_put(b, STR("Content-Type: a/b"));
    for (size_t i = share(15'000); i > 0; i--) {
        buf_format(b, "; a*%zu=x", i);
    }
    buf_put(b, STR("\r\n\r\nx"));
}

static void moved_out_of_table(struct buf *b) {
    buf_put(b, STR(HTML "<table>"));
    again(b, "<br>a", share(30'000));
}

static void reopened(struct buf *b) {
    buf_put(b, STR(HTML "<div>"));
    for (size_t i = 0; i < share(1900); i++) {
        buf_format(b, "<b a=%zu>", i);
    }
    buf_put(b, STR("</div>"));
    again(b, "<div>x</div>", share(1000));
}

static void many_attributes(struct buf *b) {
    buf_put(b, STR(HTML "<b "));
    for (size_t i = 0; i < share(30'000); i++) {
        buf_format(b, "a%zu ", i);
    }
    buf_put(b, STR(">x"));
}

static void deep_open(struct buf *b) {
    buf_put(b, STR(HTML));
    again(b, "<x>", share(1900));
    again(b, "</q>", share(10'000));
}

static void colspans(struct buf *b) {
    buf_put(b, STR(HTML "<table><tr>"));
    again(b, "<td colspan=1000>a", share(4000));
}

static void wide_blocks(struct buf *b) {
    buf_put(b, STR(HTML));
    again(b, "<table><tr><td colspan=1000>", share(300));
    buf_put(b, STR("<table><tr><td>x<td>"));
    again(b, "<br>", share(1000));
}

static void strikes(struct buf *b) {
    buf_put(b, STR(HTML));
    again(b, "<s>", share(1500));
    again(b, "abc ", share(500));
}

static void deep_quotes(struct buf *b) {
    buf_put(b, STR(HTML));
    again(b, "<blockquote>", share(1500));
    again(b, "a<br>", share(300));
}

static void long_address(struct buf *b) {
    buf_put(b, STR(HTML "<div><a href=\"http://"));
    again(b, "xxxxxxxxxx", share(5000));
    buf_put(b, STR("\"></div>"));
    again(b, "<div>x</div>", share(3000));
}

static void deep_links(struct buf *b) {
    buf_put(b, STR(HTML));
    again(b, "<table><tr><td><a href=http://a.example/1>", share(500));
    again(b, "a<i>b</i>", share(2000));
}

static void read_all(str raw) {
    struct tmail_parsed p;
    if (tmail_parse(raw, &p, alloc_heap())) {
        struct tmail_body body;
        tmail_render(&p, 80, false, &body, alloc_heap());
        struct buf said;
        buf_init(&said, alloc_heap());
        tmail_body_link_text(&body, 0, &said);
        tmail_plain_text(&p, &said);
        buf_drop(&said);
        tmail_body_drop(&body);
    }
    tmail_parsed_drop(&p);
}

// This process's processor time so far: what a message costs, whatever else the PC does meanwhile.
static uint64_t cpu_ms(void) {
    struct platform_usage u = {0};
    CHECK(platform_own_usage(&u));
    return u.cpu_ns / 1'000'000;
}

static void messages(void) {
    static const struct {
        const char *name;
        void (*write)(struct buf *b);
    } cases[] = {
        {"encoded words with no end", encoded_words},
        {"a long boundary, messages in messages", deep_boundary},
        {"boundaries that never come", lost_boundaries},
        {"numbered attributes backwards", continuations},
        {"text moved out of a table", moved_out_of_table},
        {"formatting opened again", reopened},
        {"attributes", many_attributes},
        {"end tags under deep elements", deep_open},
        {"colspans", colspans},
        {"tables wider at each level", wide_blocks},
        {"strikes in strikes", strikes},
        {"lines in deep quotes", deep_quotes},
        {"a long address opened again", long_address},
        {"links in links", deep_links},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct buf raw;
        buf_init(&raw, alloc_heap());
        cases[i].write(&raw);
        size_t before = atomic_load(&held);
        atomic_store(&most, before);
        uint64_t began = cpu_ms();
        read_all(buf_str(&raw));
        uint64_t took = cpu_ms() - began;
        size_t memory = (atomic_load(&most) - before) >> 20U;
        if (took > 10'000 || memory > 64) {
            fprintf(stderr, "%s: %llu ms of a processor, %zu MB\n", cases[i].name, (unsigned long long)took, memory);
        }
        CHECK(took <= 10'000);
        CHECK(memory <= 64);
        buf_drop(&raw);
    }
}

// A search answered with no end: given up, not kept. Past the 64 MB an answer may hold, whatever the share.
[[maybe_unused]] static void endless_answer(void) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    for (size_t i = 0; i < 9; i++) {
        buf_put(&answer, STR("* SEARCH "));
        again(&answer, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", 1 << 17);
        buf_put(&answer, STR("\r\n"));
    }
    const struct script_step steps[] = {{"A0001 UID SEARCH ALL", buf_str(&answer)}};
    struct script s;
    script_init(&s, steps, 1);
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_u32s found = {0};
    struct tmail_err err;
    CHECK(tmail_imap_search(&im, STR("ALL"), &found, &err) != status_ok);
    CHECK(str_eq(str_from(err.e.text), STR("the server sent more than was asked for")));
    tmail_u32s_drop(&found);
    tmail_imap_drop(&im);
    script_drop(&s);
    buf_drop(&answer);
}

// A name cut to 120 characters ends as Windows takes it.
static void cut_name(void) {
    struct buf name;
    buf_init(&name, alloc_heap());
    again(&name, "a", 118);
    buf_put(&name, STR(". and a tail that is no extension"));
    struct buf safe;
    buf_init(&safe, alloc_heap());
    tmail_safe_file_name(buf_str(&name), &safe);
    CHECK(safe.len == 118);
    buf_drop(&safe);
    buf_drop(&name);
}

// A sender with a name of two words, a comment and no address: read, where the reader once never came back.
static void name_and_comment(void) {
    struct tmail_parsed p;
    CHECK(tmail_parse(STR("From: Ann Lee (home)\r\n\r\nx"), &p, alloc_heap()));
    CHECK(p.from.len == 0 && p.has_text);
    tmail_parsed_drop(&p);
}

// A line as long as the room it is read into: what is looked at is where the line is now.
static void line_fills_room(void) {
    struct buf answer;
    buf_init(&answer, alloc_heap());
    for (size_t n = 1; n < 200; n++) {
        buf_put(&answer, STR("* "));
        again(&answer, "x", n);
        buf_put(&answer, STR("\n"));
    }
    buf_put(&answer, STR("* SEARCH 5\r\nA0001 OK\r\n"));
    const struct script_step steps[] = {{"A0001 UID SEARCH ALL", buf_str(&answer)}};
    struct script s;
    script_init(&s, steps, 1);
    struct tmail_imap im;
    tmail_imap_init(&im, script_io(&s));
    struct tmail_u32s found = {0};
    struct tmail_err err;
    CHECK(tmail_imap_search(&im, STR("ALL"), &found, &err) == status_ok && found.len == 1);
    tmail_u32s_drop(&found);
    tmail_imap_drop(&im);
    script_drop(&s);
    buf_drop(&answer);
}

#endif
