// http.rs's tests carried over.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "folder.h"

static bool parsed_is(str answer, uint16_t want_status, const char *want_body) {
    uint16_t status = 0;
    struct buf body;
    buf_init(&body, alloc_heap());
    struct tmail_err err;
    bool ok = tmail_http_parse_response(answer, &status, &body, &err) == status_ok;
    bool same = want_body == nullptr ? !ok : ok && status == want_status && str_eq(buf_str(&body), str_from(want_body));
    if (!same) {
        fprintf(stderr, "parsed %u \"%.*s\" (%s)\n", (unsigned)status, (int)body.len, body.ptr, ok ? "ok" : err.e.text);
    }
    buf_drop(&body);
    return same;
}

static void answers_are_read_by_length_chunks_or_to_the_end(void) {
    CHECK(parsed_is(STR("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello and more"), 200, "hello"));
    CHECK(parsed_is(STR("HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "4\r\n{\"a\"\r\n3;x=y\r\n:1}\r\n0\r\n\r\n"),
                    400, "{\"a\":1}"));
    CHECK(parsed_is(STR("HTTP/1.0 200 OK\r\n\r\nall of it"), 200, "all of it"));
    CHECK(parsed_is(STR("garbage"), 0, nullptr));
    CHECK(parsed_is(STR("HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\nshort"), 0, nullptr));
    CHECK(parsed_is(STR("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"), 0, nullptr));
}

// A server that reads a request and gives one answer, then the end.
struct canned {
    str answer;
    size_t at;
    struct buf request;
};

STATUS static enum status canned_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got, struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct canned *c = self;
    size_t n = c->answer.len - c->at;
    if (n > cap) {
        n = cap;
    }
    for (size_t i = 0; i < n; i++) {
        ((char *)buffer)[i] = c->answer.ptr[c->at + i];
    }
    c->at += n;
    *got = n;
    return status_ok;
}

STATUS static enum status canned_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct canned *c = self;
    buf_put(&c->request, bytes);
    return status_ok;
}

static struct tmail_io canned_io(struct canned *c, str answer) {
    *c = (struct canned){.answer = answer};
    buf_init(&c->request, alloc_heap());
    return (struct tmail_io){.self = c, .read = canned_read, .write = canned_write};
}

static void a_form_is_posted_and_its_answer_read(void) {
    struct canned c;
    struct tmail_io io = canned_io(&c, STR("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}"));
    uint16_t status = 0;
    struct buf body;
    buf_init(&body, alloc_heap());
    struct tmail_err err;
    CHECK(tmail_http_post_form(io, STR("login.example"), STR("/token"), STR("application/json"), STR("a=1"), 1000,
                               &status, &body, &err) == status_ok);
    CHECK(status == 200);
    CHECK(str_eq(buf_str(&body), STR("{}")));
    str request = buf_str(&c.request);
    CHECK(str_starts_with(request, STR("POST /token HTTP/1.1\r\nHost: login.example\r\n")));
    CHECK(test_has(request, "Content-Length: 3\r\n"));
    CHECK(str_ends_with(request, STR("\r\n\r\na=1")));
    buf_drop(&body);
    buf_drop(&c.request);

    io = canned_io(&c, STR("HTTP/1.1 200 OK\r\n\r\n[]"));
    buf_init(&body, alloc_heap());
    CHECK(tmail_http_get(io, STR("bao.example"), STR("/v1/keys"), STR("application/json"), 1000, &status, &body,
                         &err) == status_ok);
    CHECK(str_eq(buf_str(&c.request), STR("GET /v1/keys HTTP/1.1\r\nHost: bao.example\r\nUser-Agent: tuimail\r\n"
                                          "Accept: application/json\r\nConnection: close\r\n\r\n")));
    CHECK(str_eq(buf_str(&body), STR("[]")));
    buf_drop(&body);
    buf_drop(&c.request);
}

static void only_the_status_is_read_when_thats_all_wanted(void) {
    struct canned c;
    struct tmail_io io = canned_io(&c, STR("HTTP/1.1 202 Accepted\r\nContent-Length: 999999\r\n\r\n<html>"));
    uint16_t status = 0;
    struct tmail_err err;
    CHECK(tmail_http_post_for_status(io, STR("list.example"), STR("/u?x=1"), STR("a=1"), 1000, &status, &err) ==
          status_ok);
    CHECK(status == 202);
    buf_drop(&c.request);

    io = canned_io(&c, STR("nonsense\r\n\r\n"));
    CHECK(tmail_http_post_for_status(io, STR("list.example"), STR("/"), STR("a=1"), 1000, &status, &err) ==
          status_failed);
    buf_drop(&c.request);
}

static void nothing_that_ends_a_line_goes_in_a_request(void) {
    const str cases[][2] = {
        {STR("list.example"), STR("/a b")}, {STR("list.example"), STR("/a\r\nX-Evil: 1")},
        {STR("list.example\r\n"), STR("/")}, {STR(""), STR("/")},
        {STR("list.example"), STR("")},
    };
    struct buf out;
    buf_init(&out, alloc_heap());
    struct tmail_err err;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CHECK(tmail_http_request(cases[i][0], cases[i][1], STR("*/*"), STR(""), &out, &err) == status_failed);
    }
    CHECK(tmail_http_request(STR("list.example"), STR("/u?a=1&b=%20"), STR("*/*"), STR("x"), &out, &err) == status_ok);
    buf_drop(&out);
}

int main(void) {
    answers_are_read_by_length_chunks_or_to_the_end();
    a_form_is_posted_and_its_answer_read();
    only_the_status_is_read_when_thats_all_wanted();
    nothing_that_ends_a_line_goes_in_a_request();
    return check_end("http");
}
