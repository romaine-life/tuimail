// http.rs, ported: one HTTP/1.1 request a connection, its answer read capped, nothing followed.
#include "tmail.h"

#include <platform/core.h>

// A value that can go on a request's line: not empty, and only ASCII's visible characters.
static bool http_line_safe(str s) {
    if (s.len == 0) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        unsigned char b = (unsigned char)s.ptr[i];
        if (b < 0x21 || b > 0x7E) {
            return false;
        }
    }
    return true;
}

static bool http_all_safe(str host, str path, str accept, struct tmail_err *err) {
    if (!http_line_safe(host) || !http_line_safe(path) || !http_line_safe(accept)) {
        tmail_fail(err, TMAIL_CLASS(other), "that address can't be asked");
        return false;
    }
    return true;
}

#define HTTP_PIECE(s) (int)(s).len, (s).ptr

enum status tmail_http_request(str host, str path, str accept, str form, struct buf *out, struct tmail_err *err) {
    if (!http_all_safe(host, path, accept, err)) {
        return status_failed;
    }
    buf_format(out,
               "POST %.*s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: tuimail\r\nAccept: %.*s\r\n"
               "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
               HTTP_PIECE(path), HTTP_PIECE(host), HTTP_PIECE(accept), form.len);
    buf_put(out, form);
    return status_ok;
}

// Where the head's blank line starts, or answer.len.
static size_t http_head_end(str answer) {
    return str_find(answer, STR("\r\n\r\n"));
}

// Reads the answer until the end, or once the head has come when head_only, appended to answer,
// failing past max; every read within what's left of ms.
STATUS static enum status http_read(struct tmail_io io, str host, size_t max, bool head_only, uint64_t ms, struct buf *answer,
                             struct tmail_err *err) {
    uint64_t deadline = ms == 0 ? 0 : platform_timer_ms() + ms;
    char chunk[8192];
    while (!(head_only && http_head_end(buf_str(answer)) < answer->len)) {
        uint64_t left = 0;
        if (deadline != 0) {
            uint64_t now = platform_timer_ms();
            if (now >= deadline) {
                tmail_fail(err, TMAIL_CLASS(timeout), "i/o timeout");
                return status_failed;
            }
            left = deadline - now;
        }
        size_t n = 0;
        if (io.read(io.self, chunk, sizeof chunk, left, &n, err) != status_ok) {
            // A TLS connection closed without its close_notify is the end, as rustls's UnexpectedEof.
            if (tmail_class_eq(err->class, tmail_class_word(tmail_class_io, STR("UnexpectedEof")))) {
                break;
            }
            return status_failed;
        }
        if (n == 0) {
            break;
        }
        buf_put(answer, (str){chunk, n});
        if (answer->len > max) {
            tmail_fail(err, TMAIL_CLASS(other), "%.*s's answer is too long", HTTP_PIECE(host));
            return status_failed;
        }
    }
    return status_ok;
}

// The status of a head's first line, HTTP/1.x and three digits.
static bool http_status_of(str head, uint16_t *status) {
    str prefix = STR("HTTP/1.");
    if (!str_starts_with(head, prefix) || head.len < prefix.len + 5) {
        return false;
    }
    str line = str_slice(head, prefix.len, head.len - prefix.len);
    size_t line_end = str_find(line, STR("\r\n"));
    if (line_end < 5) {
        return false;
    }
    unsigned value = 0;
    for (size_t i = 2; i < 5; i++) {
        char c = line.ptr[i];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + (unsigned)(c - '0');
    }
    *status = (uint16_t)value;
    return true;
}

// s without ASCII whitespace at either end.
static str http_trim(str s) {
    while (s.len > 0 && (s.ptr[0] == ' ' || s.ptr[0] == '\t' || s.ptr[0] == '\r' || s.ptr[0] == '\n')) {
        s = str_slice(s, 1, s.len - 1);
    }
    while (s.len > 0 && (s.ptr[s.len - 1] == ' ' || s.ptr[s.len - 1] == '\t' || s.ptr[s.len - 1] == '\r' ||
                         s.ptr[s.len - 1] == '\n')) {
        s.len--;
    }
    return s;
}

static bool http_eq_ignore_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        char x = a.ptr[i];
        char y = b.ptr[i];
        if (x >= 'A' && x <= 'Z') {
            x = (char)(x - 'A' + 'a');
        }
        if (y >= 'A' && y <= 'Z') {
            y = (char)(y - 'A' + 'a');
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

// The first header named name (any case) in head, after its status line, its value trimmed.
static bool http_header(str head, str name, str *value) {
    size_t at = str_find(head, STR("\r\n"));
    while (at < head.len) {
        at += 2;
        str rest = str_slice(head, at, head.len - at);
        size_t end = str_find(rest, STR("\r\n"));
        str line = str_slice(rest, 0, end);
        size_t colon = str_find(line, STR(":"));
        if (colon < line.len && http_eq_ignore_case(http_trim(str_slice(line, 0, colon)), name)) {
            *value = http_trim(str_slice(line, colon + 1, line.len - colon - 1));
            return true;
        }
        at += end;
    }
    return false;
}

// A number in base (10 or 16), all of s, without overflow.
static bool http_number(str s, unsigned base, size_t *out) {
    if (s.len == 0) {
        return false;
    }
    size_t value = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        unsigned digit = 0;
        if (c >= '0' && c <= '9') {
            digit = (unsigned)(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = (unsigned)(c - 'a' + 10);
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = (unsigned)(c - 'A' + 10);
        } else {
            return false;
        }
        if (value > (SIZE_MAX - digit) / base) {
            return false;
        }
        value = value * base + digit;
    }
    *out = value;
    return true;
}

STATUS static enum status http_unchunk(str rest, struct buf *body, struct tmail_err *err) {
    for (;;) {
        size_t line_end = str_find(rest, STR("\r\n"));
        if (line_end == rest.len) {
            tmail_fail(err, TMAIL_CLASS(other), "a chunk has no size");
            return status_failed;
        }
        str size_text = str_slice(rest, 0, line_end);
        size_text = http_trim(str_slice(size_text, 0, str_find(size_text, STR(";"))));
        size_t size = 0;
        if (!http_number(size_text, 16, &size)) {
            tmail_fail(err, TMAIL_CLASS(other), "a chunk's size didn't read");
            return status_failed;
        }
        rest = str_slice(rest, line_end + 2, rest.len - line_end - 2);
        if (size == 0) {
            return status_ok;
        }
        if (size > rest.len || rest.len - size < 2) {
            tmail_fail(err, TMAIL_CLASS(other), "a chunk is cut short");
            return status_failed;
        }
        buf_put(body, str_slice(rest, 0, size));
        rest = str_slice(rest, size + 2, rest.len - size - 2);
    }
}

enum status tmail_http_parse_response(str answer, uint16_t *status, struct buf *body, struct tmail_err *err) {
    size_t end = http_head_end(answer);
    if (end == answer.len) {
        tmail_fail(err, TMAIL_CLASS(other), "the answer has no end of its head");
        return status_failed;
    }
    str head = str_slice(answer, 0, end);
    str rest = str_slice(answer, end + 4, answer.len - end - 4);
    if (!http_status_of(answer, status)) {
        tmail_fail(err, TMAIL_CLASS(other), "the answer has no status");
        return status_failed;
    }
    str value;
    size_t length = 0;
    if (http_header(head, STR("transfer-encoding"), &value) && http_eq_ignore_case(value, STR("chunked"))) {
        return http_unchunk(rest, body, err);
    }
    if (http_header(head, STR("content-length"), &value) && http_number(value, 10, &length)) {
        if (length > rest.len) {
            tmail_fail(err, TMAIL_CLASS(other), "the answer is cut short");
            return status_failed;
        }
        buf_put(body, str_slice(rest, 0, length));
        return status_ok;
    }
    buf_put(body, rest);
    return status_ok;
}

// Sends request and reads the whole answer into status and body.
STATUS static enum status http_exchange(struct tmail_io io, str host, str request, uint64_t ms, uint16_t *status,
                                 struct buf *body, struct tmail_err *err) {
    uint64_t start = platform_timer_ms();
    if (io.write(io.self, request, ms, err) != status_ok) {
        return status_failed;
    }
    uint64_t spent = platform_timer_ms() - start;
    if (ms != 0 && spent >= ms) {
        tmail_fail(err, TMAIL_CLASS(timeout), "i/o timeout");
        return status_failed;
    }
    struct buf answer;
    buf_init(&answer, alloc_heap());
    enum status result = http_read(io, host, TMAIL_HTTP_MAX_RESPONSE, false, ms == 0 ? 0 : ms - spent, &answer, err);
    if (result == status_ok) {
        result = tmail_http_parse_response(buf_str(&answer), status, body, err);
    }
    buf_drop(&answer);
    return result;
}

enum status tmail_http_get(struct tmail_io io, str host, str path, str accept, uint64_t ms, uint16_t *status,
                           struct buf *body, struct tmail_err *err) {
    if (!http_all_safe(host, path, accept, err)) {
        return status_failed;
    }
    struct buf request;
    buf_init(&request, alloc_heap());
    buf_format(&request, "GET %.*s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: tuimail\r\nAccept: %.*s\r\nConnection: close\r\n\r\n",
               HTTP_PIECE(path), HTTP_PIECE(host), HTTP_PIECE(accept));
    enum status result = http_exchange(io, host, buf_str(&request), ms, status, body, err);
    buf_drop(&request);
    return result;
}

enum status tmail_http_post_form(struct tmail_io io, str host, str path, str accept, str form, uint64_t ms,
                                 uint16_t *status, struct buf *body, struct tmail_err *err) {
    struct buf request;
    buf_init(&request, alloc_heap());
    enum status result = tmail_http_request(host, path, accept, form, &request, err);
    if (result == status_ok) {
        result = http_exchange(io, host, buf_str(&request), ms, status, body, err);
    }
    buf_drop(&request);
    return result;
}

enum status tmail_http_post_for_status(struct tmail_io io, str host, str path, str form, uint64_t ms,
                                       uint16_t *status, struct tmail_err *err) {
    struct buf request;
    buf_init(&request, alloc_heap());
    struct buf answer;
    buf_init(&answer, alloc_heap());
    enum status result = tmail_http_request(host, path, STR("*/*"), form, &request, err);
    if (result == status_ok) {
        result = io.write(io.self, buf_str(&request), ms, err);
    }
    if (result == status_ok) {
        result = http_read(io, host, TMAIL_HTTP_MAX_HEAD, true, ms, &answer, err);
    }
    if (result == status_ok) {
        size_t end = http_head_end(buf_str(&answer));
        if (end == answer.len) {
            tmail_fail(err, TMAIL_CLASS(other), "the answer has no end of its head");
            result = status_failed;
        } else if (!http_status_of(str_slice(buf_str(&answer), 0, end + 2), status)) {
            tmail_fail(err, TMAIL_CLASS(other), "the answer has no status");
            result = status_failed;
        }
    }
    buf_drop(&answer);
    buf_drop(&request);
    return result;
}
