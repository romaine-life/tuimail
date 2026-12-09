// house: counter
// Tags: words put on messages to sort them ("work", "receipts"). An IMAP account keeps them on the
// server as keywords, so other programs see them too; a POP3 account's are kept here. tags.rs,
// ported.
//
// A tag is spelled as Thunderbird spells its keywords: lower case, IMAP's modified UTF-7, and
// Thunderbird's first five tags ($label1 ...) by their names. Keywords servers and programs use
// for themselves ($Junk, $Forwarded, NonJunk, ...) aren't tags. Keywords come from the server, so
// a tag is shown only if it reads back as one could be typed here.
#include "tmail.h"

#include <stdlib.h>

struct tags_label {
    str keyword;
    str name;
};

// Thunderbird's own tags, by the keywords it gives them.
static const struct tags_label tags_thunderbird[5] = {
    {STR("$label1"), STR("important")}, {STR("$label2"), STR("work")}, {STR("$label3"), STR("personal")},
    {STR("$label4"), STR("todo")},      {STR("$label5"), STR("later")},
};

// Keywords that mean junk or not, which spam filters set: never tags.
static const str tags_reserved[3] = {STR("junk"), STR("nonjunk"), STR("notjunk")};

static bool tags_eq_ascii_nocase(str a, str b) {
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

bool tmail_tag_normalize(str typed, struct buf *out) {
    struct buf joined;
    buf_init(&joined, alloc_heap());
    size_t at = 0;
    bool in_word = false;
    while (at < typed.len) {
        size_t from = at;
        uint32_t c = tmail_utf8_next(typed, &at);
        if (tmail_is_whitespace(c)) {
            in_word = false;
            continue;
        }
        if (!in_word && joined.len > 0) {
            buf_put_byte(&joined, '-');
        }
        in_word = true;
        buf_put(&joined, str_slice(typed, from, tmail_size_sub(at, from)));
    }
    struct buf tag;
    buf_init(&tag, alloc_heap());
    tmail_to_lower(buf_str(&joined), &tag);
    buf_drop(&joined);
    str t = buf_str(&tag);
    bool ok = t.len > 0;
    size_t chars = 0;
    at = 0;
    while (ok && at < t.len) {
        uint32_t c = tmail_utf8_next(t, &at);
        chars++;
        // Not a letter that shows as nothing (a Hangul filler): "work" and "work" with one would
        // look the same.
        ok = (tmail_is_alphanumeric(c) && !tmail_is_hidden(c)) || c == '-' || c == '_' || c == '.';
    }
    ok = ok && chars <= TMAIL_MAX_TAG;
    for (size_t i = 0; ok && i < 3; i++) {
        ok = !str_eq(t, tags_reserved[i]);
    }
    if (ok) {
        buf_put(out, t);
    }
    buf_drop(&tag);
    return ok;
}

bool tmail_is_atom(str keyword) {
    if (keyword.len == 0 || keyword.len > 200) {
        return false;
    }
    for (size_t i = 0; i < keyword.len; i++) {
        unsigned char b = (unsigned char)keyword.ptr[i];
        if (b < 0x21 || b > 0x7E) {
            return false;
        }
        switch (b) {
        case '(':
        case ')':
        case '{':
        case '%':
        case '*':
        case '"':
        case '\\':
        case ']':
            return false;
        default:
            break;
        }
    }
    return true;
}

bool tmail_tag_keyword(str tag, struct buf *out) {
    struct buf keyword;
    buf_init(&keyword, alloc_heap());
    bool found = false;
    for (size_t i = 0; i < 5; i++) {
        if (str_eq(tags_thunderbird[i].name, tag)) {
            buf_put(&keyword, tags_thunderbird[i].keyword);
            found = true;
            break;
        }
    }
    if (!found) {
        tmail_utf7_encode(tag, &keyword);
    }
    bool atom = tmail_is_atom(buf_str(&keyword));
    if (atom) {
        buf_put(out, buf_str(&keyword));
    }
    buf_drop(&keyword);
    return atom;
}

void tmail_tag_keywords(str tag, struct tmail_bufs *out) {
    tmail_bufs_drop(out);
    struct buf keyword;
    buf_init(&keyword, alloc_heap());
    if (tmail_tag_keyword(tag, &keyword)) {
        tmail_bufs_push(out, buf_str(&keyword), alloc_heap());
    }
    struct buf plain;
    buf_init(&plain, alloc_heap());
    tmail_utf7_encode(tag, &plain);
    bool have = false;
    for (size_t i = 0; i < out->len; i++) {
        have = have || str_eq(buf_str(&out->items[i]), buf_str(&plain));
    }
    if (!have && tmail_is_atom(buf_str(&plain))) {
        tmail_bufs_push(out, buf_str(&plain), alloc_heap());
    }
    buf_drop(&plain);
    buf_drop(&keyword);
}

bool tmail_tag_from_keyword(str keyword, struct buf *out) {
    for (size_t i = 0; i < 5; i++) {
        if (tags_eq_ascii_nocase(tags_thunderbird[i].keyword, keyword)) {
            buf_put(out, tags_thunderbird[i].name);
            return true;
        }
    }
    if ((keyword.len > 0 && (keyword.ptr[0] == '$' || keyword.ptr[0] == '\\')) || !tmail_is_atom(keyword)) {
        return false;
    }
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    if (!tmail_utf7_decode(keyword, &decoded)) {
        buf_put(&decoded, keyword);
    }
    struct buf tag;
    buf_init(&tag, alloc_heap());
    bool ok = tmail_tag_normalize(buf_str(&decoded), &tag);
    // Only a keyword that reads as it would be typed, and is what that tag is written back as:
    // anything else would show as one tag and be taken off as another (É written &AMk- shows as
    // é, which is &AOk-), so it couldn't be taken off.
    if (ok) {
        struct buf lower;
        buf_init(&lower, alloc_heap());
        tmail_to_lower(buf_str(&decoded), &lower);
        ok = str_eq(buf_str(&tag), buf_str(&lower));
        buf_drop(&lower);
    }
    if (ok) {
        struct tmail_bufs all = {0};
        tmail_tag_keywords(buf_str(&tag), &all);
        bool any = false;
        for (size_t i = 0; i < all.len; i++) {
            any = any || tags_eq_ascii_nocase(buf_str(&all.items[i]), keyword);
        }
        tmail_bufs_drop(&all);
        ok = any;
    }
    if (ok) {
        buf_put(out, buf_str(&tag));
    }
    buf_drop(&tag);
    buf_drop(&decoded);
    return ok;
}

static int tags_compare(const void *a, const void *b) {
    return str_compare(buf_str((const struct buf *)a), buf_str((const struct buf *)b));
}

void tmail_tags_tidy(struct tmail_bufs *tags) {
    if (tags->len > 1) {
        qsort(tags->items, tags->len, sizeof tags->items[0], tags_compare);
    }
    size_t kept = 0;
    for (size_t i = 0; i < tags->len; i++) {
        if (kept > 0 && str_eq(buf_str(&tags->items[tmail_size_sub(kept, 1)]), buf_str(&tags->items[i]))) {
            buf_drop(&tags->items[i]);
            continue;
        }
        if (kept != i) {
            tags->items[kept] = tags->items[i];
        }
        kept++;
    }
    for (size_t i = TMAIL_MAX_TAGS; i < kept; i++) {
        buf_drop(&tags->items[i]);
    }
    tags->len = kept < TMAIL_MAX_TAGS ? kept : TMAIL_MAX_TAGS;
}

void tmail_tags_from_keywords(const str *keywords, size_t count, struct tmail_bufs *out) {
    tmail_bufs_drop(out);
    struct buf tag;
    buf_init(&tag, alloc_heap());
    for (size_t i = 0; i < count; i++) {
        buf_clear(&tag);
        if (tmail_tag_from_keyword(keywords[i], &tag)) {
            tmail_bufs_push(out, buf_str(&tag), alloc_heap());
        }
    }
    buf_drop(&tag);
    tmail_tags_tidy(out);
}

void tmail_tags_to_stored(const struct tmail_bufs *tags, struct buf *out) {
    for (size_t i = 0; i < tags->len; i++) {
        if (i > 0) {
            buf_put_byte(out, ' ');
        }
        buf_put(out, buf_str(&tags->items[i]));
    }
}

void tmail_tags_from_stored(str stored, struct tmail_bufs *out) {
    tmail_bufs_drop(out);
    struct buf tag;
    buf_init(&tag, alloc_heap());
    size_t taken = 0;
    size_t at = 0;
    while (at < stored.len && taken < (size_t)TMAIL_MAX_TAGS * 4) {
        size_t from = at;
        uint32_t c = tmail_utf8_next(stored, &at);
        if (tmail_is_whitespace(c)) {
            continue;
        }
        size_t end = at;
        while (end < stored.len) {
            size_t next = end;
            if (tmail_is_whitespace(tmail_utf8_next(stored, &next))) {
                break;
            }
            end = next;
        }
        str word = str_slice(stored, from, tmail_size_sub(end, from));
        at = end;
        taken++;
        buf_clear(&tag);
        if (tmail_tag_normalize(word, &tag) && str_eq(buf_str(&tag), word)) {
            tmail_bufs_push(out, word, alloc_heap());
        }
    }
    buf_drop(&tag);
    tmail_tags_tidy(out);
}

bool tmail_tag_searched(str word, struct buf *out) {
    if (word.len < 4 || !tags_eq_ascii_nocase(str_slice(word, 0, 4), STR("tag:"))) {
        return false;
    }
    return tmail_tag_normalize(str_slice(word, 4, tmail_size_sub(word.len, 4)), out);
}
