// Text from other people, made safe to show and copy: everything in a message (names, subjects,
// bodies, file names) comes from its sender. text.rs, ported.
#include "tmail.h"

#include "decl.h"
#include "tui.h"
#include "uniseg.h"

void tmail_strs_drop(struct tmail_strs *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_strs){0};
}

void tmail_bufs_drop(struct tmail_bufs *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i]);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_bufs){0};
}

void tmail_bufs_push(struct tmail_bufs *list, str s, struct allocator *a) {
    struct buf *b = DECL_PUSH(*list, a);
    buf_init(b, list->a);
    buf_put(b, s);
}

uint32_t tmail_utf8_next(str s, size_t *at) {
    const unsigned char *p = (const unsigned char *)s.ptr;
    size_t i = *at;
    uint32_t c = p[i];
    size_t need = 0;
    uint32_t min = 0;
    if (c < 0x80) {
        *at = i + 1;
        return c;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        need = 1;
        c &= 0x1F;
        min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2;
        c &= 0x0F;
        min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3;
        c &= 0x07;
        min = 0x10000;
    } else {
        *at = i + 1;
        return 0xFFFD;
    }
    if (s.len - i - 1 < need) {
        *at = i + 1;
        return 0xFFFD;
    }
    for (size_t k = 1; k <= need; k++) {
        uint32_t b = p[i + k];
        if ((b & 0xC0) != 0x80) {
            *at = i + 1;
            return 0xFFFD;
        }
        c = (c << 6) | (b & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        *at = i + 1;
        return 0xFFFD;
    }
    *at = i + need + 1;
    return c;
}

void tmail_utf8_put(struct buf *out, uint32_t c) {
    if (c < 0x80) {
        buf_put_byte(out, (char)c);
    } else if (c < 0x800) {
        buf_put_byte(out, (char)(0xC0 | (c >> 6)));
        buf_put_byte(out, (char)(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        buf_put_byte(out, (char)(0xE0 | (c >> 12)));
        buf_put_byte(out, (char)(0x80 | ((c >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (c & 0x3F)));
    } else {
        buf_put_byte(out, (char)(0xF0 | (c >> 18)));
        buf_put_byte(out, (char)(0x80 | ((c >> 12) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | ((c >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (c & 0x3F)));
    }
}

bool tmail_is_control(uint32_t c) {
    return c < 0x20 || (c >= 0x7F && c <= 0x9F);
}

bool tmail_is_whitespace(uint32_t c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

bool tmail_is_hidden(uint32_t c) {
    if (tmail_is_control(c) && c != '\n' && c != '\t') {
        return true;
    }
    return (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069) || c == 0x200E || c == 0x200F ||
           c == 0x061C || c == 0x00AD || c == 0x034F || c == 0x115F || c == 0x1160 || c == 0x17B4 || c == 0x17B5 ||
           (c >= 0x180B && c <= 0x180F) || c == 0x2800 || c == 0x200B || c == 0x2028 || c == 0x2029 ||
           (c >= 0x2060 && c <= 0x2064) || (c >= 0x206A && c <= 0x206F) || c == 0x3164 || c == 0xFEFF ||
           c == 0xFFA0 || (c >= 0xFFF9 && c <= 0xFFFB) || (c >= 0x1D173 && c <= 0x1D17A) || c == 0xE0001 ||
           c == 0x10EEEE;
}

void tmail_clean(str text, struct buf *out) {
    size_t at = 0;
    while (at < text.len) {
        size_t from = at;
        uint32_t c = tmail_utf8_next(text, &at);
        if (tmail_is_hidden(c)) {
            continue;
        }
        if (c == 0xFFFD && at - from == 1 && (unsigned char)text.ptr[from] >= 0x80) {
            tmail_utf8_put(out, c);
        } else {
            buf_put(out, str_slice(text, from, at - from));
        }
    }
}

str tmail_first_chars(str text, size_t n) {
    size_t at = 0;
    for (size_t i = 0; i < n && at < text.len; i++) {
        (void)tmail_utf8_next(text, &at);
    }
    return str_slice(text, 0, at);
}

str tmail_trim(str text) {
    size_t start = text.len;
    size_t end = 0;
    size_t at = 0;
    while (at < text.len) {
        size_t here = at;
        if (!tmail_is_whitespace(tmail_utf8_next(text, &at))) {
            if (start == text.len) {
                start = here;
            }
            end = at;
        }
    }
    return start == text.len ? str_slice(text, 0, 0) : str_slice(text, start, end - start);
}

static size_t text_char_count(str text) {
    size_t at = 0;
    size_t n = 0;
    while (at < text.len) {
        (void)tmail_utf8_next(text, &at);
        n++;
    }
    return n;
}

void tmail_one_line(str text, size_t max, struct buf *out) {
    // Cut first, so a huge header costs nothing more to clean.
    size_t first = max > SIZE_MAX / 8 ? SIZE_MAX : max * 8;
    str cut = tmail_first_chars(text, first < 256 ? 256 : first);
    struct buf cleaned;
    buf_init(&cleaned, alloc_heap());
    tmail_clean(cut, &cleaned);
    struct buf line;
    buf_init(&line, alloc_heap());
    str c = buf_str(&cleaned);
    size_t at = 0;
    bool in_word = false;
    while (at < c.len) {
        size_t from = at;
        uint32_t ch = tmail_utf8_next(c, &at);
        if (tmail_is_whitespace(ch)) {
            in_word = false;
            continue;
        }
        if (!in_word && line.len > 0) {
            buf_put_byte(&line, ' ');
        }
        in_word = true;
        buf_put(&line, str_slice(c, from, at - from));
    }
    str l = buf_str(&line);
    if (text_char_count(l) > max) {
        buf_put(out, tmail_first_chars(l, max == 0 ? 0 : max - 1));
        buf_put(out, STR("…"));
    } else {
        buf_put(out, l);
    }
    buf_drop(&line);
    buf_drop(&cleaned);
}

size_t tmail_cols(str text) {
    size_t total = 0;
    struct uniseg_graphemes g = uniseg_graphemes_new(text);
    while (uniseg_graphemes_next(&g)) {
        str one = uniseg_graphemes_str(&g);
        if (!tui_grapheme_is_control(one)) {
            total += tui_grapheme_width(one);
        }
    }
    return total;
}

// Where c first is in s from at, or s.len.
static size_t text_find_byte(str s, size_t at, char c) {
    for (size_t i = at; i < s.len; i++) {
        if (s.ptr[i] == c) {
            return i;
        }
    }
    return s.len;
}

static size_t text_find_not_space(str s, size_t at) {
    for (size_t i = at; i < s.len; i++) {
        if (s.ptr[i] != ' ') {
            return i;
        }
    }
    return s.len;
}

// One unit of a word too long for a line: where it starts in the word and its length.
struct text_unit {
    size_t at;
    size_t len;
};

struct text_units {
    struct allocator *a;
    struct text_unit *items;
    size_t len;
    size_t cap;
};

static void text_push_piece(struct tmail_strs *out, str piece) {
    *DECL_PUSH(*out, alloc_heap()) = piece;
}

// The pieces of one line (no '\n' in it).
static void text_wrap_line(str line, size_t width, struct tmail_strs *out) {
    size_t before = out->len;
    // The line being filled: where it starts and ends in line, and its columns.
    bool open = false;
    size_t open_start = 0;
    size_t open_end = 0;
    size_t open_used = 0;
    size_t spaces = 0;
    size_t at = 0;
    while (at <= line.len) {
        size_t word_end = text_find_byte(line, at, ' ');
        size_t next = text_find_not_space(line, word_end);
        str word = str_slice(line, at, word_end - at);
        size_t w = tmail_cols(word);
        if (open && open_used + spaces + w <= width) {
            open_end = word_end;
            open_used += spaces + w;
        } else {
            if (open) {
                text_push_piece(out, str_slice(line, open_start, open_end - open_start));
            }
            // A word longer than a line: as much as fits on each, by what shows as one character,
            // or by characters where even that is wider (a run of sound marks is one).
            size_t start = at;
            size_t used = 0;
            struct text_units units = {0};
            struct uniseg_graphemes g = uniseg_graphemes_new(word);
            while (uniseg_graphemes_next(&g)) {
                str one = uniseg_graphemes_str(&g);
                size_t from = 0;
                size_t to = 0;
                uniseg_graphemes_positions(&g, &from, &to);
                if (tmail_cols(one) <= width) {
                    *DECL_PUSH(units, alloc_heap()) = (struct text_unit){from, to - from};
                } else {
                    size_t j = 0;
                    while (j < one.len) {
                        size_t k = j;
                        (void)tmail_utf8_next(one, &k);
                        *DECL_PUSH(units, alloc_heap()) = (struct text_unit){from + j, k - j};
                        j = k;
                    }
                }
            }
            for (size_t u = 0; u < units.len; u++) {
                size_t i = units.items[u].at;
                size_t gw = tmail_cols(str_slice(word, i, units.items[u].len));
                if (used > 0 && used + gw > width) {
                    text_push_piece(out, str_slice(line, start, at + i - start));
                    start = at + i;
                    used = 0;
                }
                used += gw;
            }
            if (units.a != nullptr) {
                ALLOC_DROP(units.a, units.items, units.cap);
            }
            open = true;
            open_start = start;
            open_end = word_end;
            open_used = used;
        }
        spaces = next - word_end;
        if (next == line.len) {
            break;
        }
        at = next;
    }
    if (open) {
        text_push_piece(out, str_slice(line, open_start, open_end - open_start));
    }
    if (out->len == before) {
        text_push_piece(out, str_slice(line, 0, 0));
    }
}

void tmail_wrap(str text, size_t width, struct tmail_strs *out) {
    out->len = 0;
    if (width == 0) {
        width = 1;
    }
    size_t at = 0;
    for (;;) {
        size_t end = text_find_byte(text, at, '\n');
        text_wrap_line(str_slice(text, at, end - at), width, out);
        if (end == text.len) {
            break;
        }
        at = end + 1;
    }
}
