// Reading tuimail.log back in tests, as logfile.rs's tests::events read it: each line checked to be
// the house's standard line, and given from its level on.
#ifndef TMAIL_TEST_LOG_H
#define TMAIL_TEST_LOG_H

#include "logline.h"
#include "platform/file.h"

#include "check.h"

// dir's tuimail.log, into out (empty when there's none).
static inline void read_log(str dir, struct buf *out) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, dir, STR(TMAIL_LOG_FILE));
    struct error err;
    if (platform_file_read(buf_str(&path), out, &err) != status_ok) {
        buf_clear(out);
    }
    buf_drop(&path);
}

// The log's lines from their level on ("error failed op=..."), each checked to be the standard
// line: events[i] points into log.
static inline size_t events_of(str log, str *events, size_t cap) {
    size_t n = 0;
    size_t at = 0;
    while (at < log.len) {
        size_t end = at;
        while (end < log.len && log.ptr[end] != '\n') {
            end++;
        }
        str line = str_slice(log, at, end - at);
        at = end + 1;
        if (line.len > 0 && line.ptr[line.len - 1] == '\r') {
            line.len--;
        }
        if (line.len == 0) {
            continue;
        }
        struct logline_entry entry = {0};
        struct error err;
        CHECK(logline_parse(line, &entry, &err) == status_ok);
        logline_entry_drop(&entry);
        size_t spaces = 0;
        size_t from = 0;
        while (from < line.len && spaces < 2) {
            spaces += line.ptr[from] == ' ' ? 1 : 0;
            from++;
        }
        if (n < cap) {
            events[n] = str_slice(line, from, line.len - from);
        }
        n++;
    }
    return n;
}

#endif
