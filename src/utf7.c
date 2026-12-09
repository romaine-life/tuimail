// house: counter
// IMAP's modified UTF-7 (RFC 3501 §5.1.3), the way folder names are spelled on the wire:
// "Entw&APw-rfe" is "Entwürfe". utf7.rs, ported.
#include "tmail.h"

static const char utf7_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+,";

static int utf7_value(char b) {
    for (int i = 0; i < 64; i++) {
        if (utf7_alphabet[i] == b) {
            return i;
        }
    }
    return -1;
}

// UTF-16 units to UTF-8, appended; false when a surrogate is unpaired.
static bool utf7_from_utf16(const uint16_t *units, size_t count, struct buf *out) {
    for (size_t i = 0; i < count; i++) {
        uint32_t u = units[i];
        if (u >= 0xD800U && u <= 0xDBFFU) {
            size_t next = tmail_size_add(i, 1);
            if (next >= count || units[next] < 0xDC00U || units[next] > 0xDFFFU) {
                return false;
            }
            u = 0x10000U + ((u - 0xD800U) << 10U) + ((uint32_t)units[next] - 0xDC00U);
            i = next;
        } else if (u >= 0xDC00U && u <= 0xDFFFU) {
            return false;
        }
        tmail_utf8_put(out, u);
    }
    return true;
}

bool tmail_utf7_decode(str name, struct buf *out) {
    struct buf text;
    buf_init(&text, alloc_heap());
    uint16_t *units = nullptr;
    size_t cap = 0;
    bool ok = true;
    size_t at = 0;
    while (ok) {
        size_t amp = at;
        while (amp < name.len && name.ptr[amp] != '&') {
            amp++;
        }
        buf_put(&text, str_slice(name, at, tmail_size_sub(amp, at)));
        if (amp == name.len) {
            break;
        }
        size_t from = tmail_size_add(amp, 1);
        size_t end = from;
        while (end < name.len && name.ptr[end] != '-') {
            end++;
        }
        if (end == name.len) {
            ok = false;
            break;
        }
        str encoded = str_slice(name, from, tmail_size_sub(end, from));
        at = tmail_size_add(end, 1);
        if (encoded.len == 0) {
            buf_put_byte(&text, '&');
            continue;
        }
        if (cap < encoded.len) {
            units = units == nullptr ? ALLOC(alloc_heap(), uint16_t, encoded.len)
                                     : ALLOC_RESIZE(alloc_heap(), units, cap, encoded.len);
            cap = encoded.len;
        }
        size_t count = 0;
        uint32_t bits = 0;
        uint32_t nbits = 0;
        for (size_t i = 0; i < encoded.len; i++) {
            int value = utf7_value(encoded.ptr[i]);
            if (value < 0) {
                ok = false;
                break;
            }
            bits = (bits << 6U) | (uint32_t)value;
            nbits += 6U;
            if (nbits >= 16U) {
                nbits -= 16U;
                units[count++] = (uint16_t)(bits >> nbits);
                bits &= (1U << nbits) - 1U;
            }
        }
        // Leftover bits must be zero padding, less than a 16-bit unit.
        if (ok && (nbits >= 6U || bits != 0)) {
            ok = false;
        }
        if (ok) {
            ok = utf7_from_utf16(units, count, &text);
        }
    }
    if (units != nullptr) {
        ALLOC_DROP(alloc_heap(), units, cap);
    }
    if (ok) {
        buf_put(out, buf_str(&text));
    }
    buf_drop(&text);
    return ok;
}

static void utf7_flush(const uint16_t *pending, size_t count, struct buf *out) {
    if (count == 0) {
        return;
    }
    buf_put_byte(out, '&');
    uint32_t bits = 0;
    uint32_t nbits = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t unit = pending[i];
        const uint32_t halves[2] = {unit >> 8U, unit & 0xFFU};
        for (size_t half = 0; half < 2; half++) {
            bits = (bits << 8U) | halves[half];
            nbits += 8U;
            while (nbits >= 6U) {
                nbits -= 6U;
                buf_put_byte(out, utf7_alphabet[(bits >> nbits) & 63U]);
            }
            bits &= (1U << nbits) - 1U;
        }
    }
    if (nbits > 0) {
        buf_put_byte(out, utf7_alphabet[(bits << (6U - nbits)) & 63U]);
    }
    buf_put_byte(out, '-');
}

void tmail_utf7_encode(str name, struct buf *out) {
    uint16_t *pending = nullptr;
    size_t cap = 0;
    size_t count = 0;
    size_t at = 0;
    while (at < name.len) {
        uint32_t c = tmail_utf8_next(name, &at);
        if (c >= ' ' && c <= '~') {
            utf7_flush(pending, count, out);
            count = 0;
            if (c == '&') {
                buf_put(out, STR("&-"));
            } else {
                buf_put_byte(out, (char)c);
            }
            continue;
        }
        if (pending == nullptr || tmail_size_add(count, 2) > cap) {
            size_t grown = cap == 0 ? 16 : tmail_size_add(cap, cap);
            pending = pending == nullptr ? ALLOC(alloc_heap(), uint16_t, grown)
                                         : ALLOC_RESIZE(alloc_heap(), pending, cap, grown);
            cap = grown;
        }
        if (c >= 0x10000U) {
            uint32_t v = c - 0x10000U;
            pending[count++] = (uint16_t)(0xD800U + (v >> 10U));
            pending[count++] = (uint16_t)(0xDC00U + (v & 0x3FFU));
        } else {
            pending[count++] = (uint16_t)c;
        }
    }
    utf7_flush(pending, count, out);
    if (pending != nullptr) {
        ALLOC_DROP(alloc_heap(), pending, cap);
    }
}
