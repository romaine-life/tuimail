// Unicode's letters, digits and lower case: Rust's char::is_alphanumeric, from PCRE2's Unicode
// tables (its \p{Alphabetic} and \p{N}), compiled once and kept for the process's life; and
// str::to_lowercase, ix/uniseg's (its full mappings and final sigma).
#include "tmail.h"

#include <stdatomic.h>

#include "pcre2_world.h"
#include "uniseg.h"

enum : uint8_t {
    unicode_alnum,
    unicode_patterns,
};

static const char *const unicode_sources[unicode_patterns] = {
    [unicode_alnum] = "\\A[\\p{Alphabetic}\\p{N}]\\z",
};

static pcre2_code *unicode_compiled[unicode_patterns];
static atomic_int unicode_state;

static void unicode_compile(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&unicode_state, &expected, 1)) {
        pcre2_general_context *kept = pcre2_world_context(alloc_process());
        pcre2_compile_context *compiling = pcre2_compile_context_create(kept);
        if (compiling == nullptr) {
            fault("tuimail: no memory to compile Unicode's patterns");
        }
        for (size_t i = 0; i < unicode_patterns; i++) {
            int code = 0;
            PCRE2_SIZE offset = 0;
            str source = str_from(unicode_sources[i]);
            unicode_compiled[i] = pcre2_compile((PCRE2_SPTR)source.ptr, source.len, PCRE2_UTF | PCRE2_UCP, &code,
                                                &offset, compiling);
            if (unicode_compiled[i] == nullptr) {
                PCRE2_UCHAR message[256];
                pcre2_get_error_message(code, message, sizeof message);
                fault("tuimail: Unicode pattern %zu doesn't compile at %zu: %s", i, (size_t)offset,
                      (const char *)message);
            }
        }
        pcre2_compile_context_free(compiling);
        pcre2_general_context_free(kept);
        atomic_store(&unicode_state, 2);
        return;
    }
    while (atomic_load(&unicode_state) != 2) {
    }
}

bool tmail_is_alphanumeric(uint32_t c) {
    if (c < 0x80) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    unicode_compile();
    struct buf one;
    buf_init(&one, alloc_heap());
    utf8_encode(&one, c);
    pcre2_general_context *memory = pcre2_world_context(alloc_heap());
    pcre2_match_data *md = pcre2_match_data_create(1, memory);
    int rc = pcre2_match(unicode_compiled[unicode_alnum], (PCRE2_SPTR)one.ptr, one.len, 0, 0, md,
                         nullptr);
    pcre2_match_data_free(md);
    pcre2_general_context_free(memory);
    buf_drop(&one);
    return rc > 0;
}

void tmail_to_lower(str text, struct buf *out) {
    struct buf valid;
    buf_init(&valid, alloc_heap());
    utf8_lossy(&valid, text, utf8_lossy_rust);
    if (str_eq(buf_str(&valid), text)) {
        uniseg_lowercase(out, text);
    } else {
        // Not UTF-8: its ASCII letters alone.
        for (size_t i = 0; i < text.len; i++) {
            char c = text.ptr[i];
            buf_put_byte(out, c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c);
        }
    }
    buf_drop(&valid);
}
