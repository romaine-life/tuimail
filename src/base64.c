// house: counter
// Base64 (RFC 4648): the standard alphabet with padding, as the base64 crate's STANDARD engine
// writes and reads it, and the URL-safe one without padding (URL_SAFE_NO_PAD). What the Rust took
// from the base64 crate.
#include "tmail.h"

static const char base64_standard_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char base64_url_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

void tmail_base64_encode(enum tmail_base64 alphabet, str bytes, struct buf *out) {
    const char *chars = alphabet == tmail_base64_url ? base64_url_chars : base64_standard_chars;
    const unsigned char *p = (const unsigned char *)bytes.ptr;
    size_t i = 0;
    while (tmail_size_sub(bytes.len, i) >= 3) {
        uint32_t n = ((uint32_t)p[i] << 16U) | ((uint32_t)p[tmail_size_add(i, 1)] << 8U) |
                     (uint32_t)p[tmail_size_add(i, 2)];
        buf_put_byte(out, chars[(n >> 18U) & 63U]);
        buf_put_byte(out, chars[(n >> 12U) & 63U]);
        buf_put_byte(out, chars[(n >> 6U) & 63U]);
        buf_put_byte(out, chars[n & 63U]);
        i = tmail_size_add(i, 3);
    }
    size_t left = tmail_size_sub(bytes.len, i);
    if (left == 0) {
        return;
    }
    uint32_t n = (uint32_t)p[i] << 16U;
    if (left == 2) {
        n |= (uint32_t)p[tmail_size_add(i, 1)] << 8U;
    }
    buf_put_byte(out, chars[(n >> 18U) & 63U]);
    buf_put_byte(out, chars[(n >> 12U) & 63U]);
    if (left == 2) {
        buf_put_byte(out, chars[(n >> 6U) & 63U]);
    }
    if (alphabet == tmail_base64_standard) {
        buf_put(out, left == 2 ? STR("=") : STR("=="));
    }
}

static int base64_value(enum tmail_base64 alphabet, char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    switch (alphabet) {
    case tmail_base64_standard:
        return c == '+' ? 62 : c == '/' ? 63 : -1;
    case tmail_base64_url:
        return c == '-' ? 62 : c == '_' ? 63 : -1;
    }
    return -1;
}

bool tmail_base64_decode(enum tmail_base64 alphabet, str text, struct buf *out) {
    size_t len = text.len;
    if (alphabet == tmail_base64_standard) {
        // Whole quads, the padding only at the end.
        if (len % 4 != 0) {
            return false;
        }
        size_t pad = 0;
        while (pad < 2 && len > 0 && text.ptr[tmail_size_sub(len, 1)] == '=') {
            len--;
            pad++;
        }
    } else if (len % 4 == 1) {
        return false;
    }
    size_t start = out->len;
    uint32_t bits = 0;
    uint32_t nbits = 0;
    for (size_t i = 0; i < len; i++) {
        int v = base64_value(alphabet, text.ptr[i]);
        if (v < 0) {
            out->len = start;
            return false;
        }
        bits = (bits << 6U) | (uint32_t)v;
        nbits += 6U;
        if (nbits >= 8U) {
            nbits -= 8U;
            buf_put_byte(out, (char)((bits >> nbits) & 0xFFU));
            bits &= (1U << nbits) - 1U;
        }
    }
    // The bits left over must be zero, as the base64 crate checks.
    if (bits != 0) {
        out->len = start;
        return false;
    }
    return true;
}
