// Unicode's letters, digits and lower case, for tags: Rust's char::is_alphanumeric and
// str::to_lowercase, from PCRE2's Unicode tables (its \p{Alphabetic} and \p{N}, and its \L case
// forcing), compiled once and kept for the process's life.
#include "tmail.h"

#include <stdatomic.h>

#include "pcre2_world.h"

enum : uint8_t {
    unicode_alnum,
    unicode_any,
    unicode_patterns,
};

static const char *const unicode_sources[unicode_patterns] = {
    [unicode_alnum] = "\\A[\\p{Alphabetic}\\p{N}]\\z",
    [unicode_any] = "(?s).+",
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
    tmail_utf8_put(&one, c);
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
    bool ascii = true;
    for (size_t i = 0; i < text.len; i++) {
        if ((unsigned char)text.ptr[i] >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii || text.len == 0) {
        for (size_t i = 0; i < text.len; i++) {
            char c = text.ptr[i];
            buf_put_byte(out, c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c);
        }
        return;
    }
    unicode_compile();
    pcre2_general_context *memory = pcre2_world_context(alloc_heap());
    pcre2_match_data *md = pcre2_match_data_create(1, memory);
    static const char replacement[] = "\\L$0";
    // Lower case never more than triples a character's bytes.
    size_t cap = text.len * 3 + 16;
    struct buf lowered;
    buf_init(&lowered, alloc_heap());
    buf_reserve(&lowered, cap);
    PCRE2_SIZE got = cap;
    int rc = pcre2_substitute(unicode_compiled[unicode_any], (PCRE2_SPTR)text.ptr, text.len, 0,
                              PCRE2_SUBSTITUTE_EXTENDED | PCRE2_SUBSTITUTE_GLOBAL, md, nullptr,
                              (PCRE2_SPTR)replacement, sizeof replacement - 1, (PCRE2_UCHAR *)lowered.ptr, &got);
    if (rc < 0) {
        // Not UTF-8: its ASCII letters alone.
        for (size_t i = 0; i < text.len; i++) {
            char c = text.ptr[i];
            buf_put_byte(out, c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c);
        }
    } else {
        lowered.len = got;
        buf_put(out, buf_str(&lowered));
    }
    buf_drop(&lowered);
    pcre2_match_data_free(md);
    pcre2_general_context_free(memory);
}
