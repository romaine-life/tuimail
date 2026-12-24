// How tuimail's records are keyed and ordered (keys.h).
#include "keys.h"

#include <inttypes.h>

static void key_text(struct buf *key, str text) {
    buf_format(key, "%zu:", text.len);
    buf_put(key, text);
}

void tmail_key(struct buf *key, str account, const str *folder, const uint32_t *uid) {
    buf_clear(key);
    key_text(key, account);
    if (folder != nullptr) {
        key_text(key, *folder);
    }
    if (uid != nullptr) {
        buf_format(key, "%010" PRIu32, *uid);
    }
}

void tmail_key_local(struct buf *key, str account, const str *folder) {
    buf_clear(key);
    buf_put(key, STR("local:"));
    key_text(key, account);
    if (folder != nullptr) {
        key_text(key, *folder);
    }
}

void tmail_key_change(struct buf *key, int64_t id) {
    buf_clear(key);
    buf_format(key, "%020" PRId64, id);
}

void tmail_key_part(struct buf *key, str body, uint32_t n) {
    buf_clear(key);
    buf_put(key, body);
    buf_format(key, "%05" PRIu32, n);
}

void tmail_key_words(struct buf *key, str body, uint32_t n) {
    buf_clear(key);
    buf_put(key, body);
    buf_format(key, "w%05" PRIu32, n);
}

uint64_t tmail_hash(uint64_t h, str bytes) {
    for (size_t i = 0; i < bytes.len; i++) {
        h ^= (uint8_t)bytes.ptr[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static uint64_t key_hash(str account, const str *folder) {
    struct buf key;
    buf_init(&key, alloc_heap());
    tmail_key(&key, account, folder, nullptr);
    uint64_t h = tmail_hash(TMAIL_HASH_START, buf_str(&key));
    buf_drop(&key);
    return h;
}

// The hash, the date moved to unsigned, the UID.
static void key_sorts(struct buf *out, uint64_t hash, int64_t date, uint32_t uid) {
    buf_clear(out);
    buf_format(out, "%016" PRIx64 "%016" PRIx64 "%08" PRIx32, hash, (uint64_t)date ^ (UINT64_C(1) << 63U), uid);
}

void tmail_orders(str account, str folder, int64_t date, uint32_t uid, struct buf *place, struct buf *order) {
    key_sorts(place, key_hash(account, &folder), date, uid);
    key_sorts(order, key_hash(account, nullptr), date, uid);
}

void tmail_order_ends(str account, const str *folder, struct buf *low, struct buf *high) {
    uint64_t hash = key_hash(account, folder);
    buf_clear(low);
    buf_clear(high);
    buf_format(low, "%016" PRIx64 "000000000000000000000000", hash);
    buf_format(high, "%016" PRIx64 "ffffffffffffffffffffffff", hash);
}

static char key_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

void tmail_lower_ascii(str text, struct buf *out) {
    for (size_t i = 0; i < text.len; i++) {
        buf_put_byte(out, key_lower(text.ptr[i]));
    }
}

bool tmail_begins_like(str text, str word) {
    if (word.len > text.len) {
        return false;
    }
    for (size_t i = 0; i < word.len; i++) {
        if (key_lower(text.ptr[i]) != key_lower(word.ptr[i])) {
            return false;
        }
    }
    return true;
}

bool tmail_holds_like(str text, str word) {
    for (size_t at = 0; at + word.len <= text.len; at++) {
        if (tmail_begins_like(str_slice(text, at, text.len - at), word)) {
            return true;
        }
    }
    return false;
}

static bool key_wordy(char c) {
    return (uint8_t)c >= 0x80 || (c >= '0' && c <= '9') || (key_lower(c) >= 'a' && key_lower(c) <= 'z');
}

bool tmail_next_word(str text, size_t *at, str *word) {
    size_t i = *at;
    while (i < text.len && !key_wordy(text.ptr[i])) {
        i++;
    }
    size_t from = i;
    while (i < text.len && key_wordy(text.ptr[i])) {
        i++;
    }
    *at = i;
    *word = str_slice(text, from, i - from);
    return i > from;
}
