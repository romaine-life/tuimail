// house: counter
// A message read as mail-parser 0.11.9 reads it (MessageParser::parse and parse_headers), the parts
// tuimail uses: the parts and which are bodies and attachments, and the headers' values on demand
// (text, addresses, ids, dates, content types). Everything here is from a message's sender.
#include "tmail.h"

#include "decl.h"

// ---- sizes and lists ----------------------------------------------------------------------------

static size_t up(size_t a, size_t b) {
    return tmail_size_add(a, b);
}

static size_t down(size_t a, size_t b) {
    return tmail_size_sub(a, b);
}

// a - b, or 0 when b is more (Rust's saturating_sub).
static size_t down_to_zero(size_t a, size_t b) {
    return a > b ? tmail_size_sub(a, b) : 0;
}

static void sizes_push(struct tmail_sizes *list, size_t v, struct allocator *a) {
    *DECL_PUSH(*list, a) = v;
}

static void sizes_drop(struct tmail_sizes *list) {
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_sizes){0};
}

static bool ascii_whitespace(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool eq_ignore_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        if (lower(a.ptr[i]) != lower(b.ptr[i])) {
            return false;
        }
    }
    return true;
}

// ---- text in charsets ----------------------------------------------------------------------------

// How many continuation bytes follow a lead byte, and the range the first of them must be in.
struct utf8_lead {
    size_t need;
    uint8_t lo;
    uint8_t hi;
};

static struct utf8_lead utf8_need(uint8_t lead) {
    struct utf8_lead l = {.need = 0, .lo = 0x80, .hi = 0xBF};
    if (lead >= 0xC2 && lead <= 0xDF) {
        l.need = 1;
    } else if (lead == 0xE0) {
        l.need = 2;
        l.lo = 0xA0;
    } else if (lead == 0xED) {
        l.need = 2;
        l.hi = 0x9F;
    } else if (lead >= 0xE1 && lead <= 0xEF) {
        l.need = 2;
    } else if (lead == 0xF0) {
        l.need = 3;
        l.lo = 0x90;
    } else if (lead == 0xF4) {
        l.need = 3;
        l.hi = 0x8F;
    } else if (lead >= 0xF1 && lead <= 0xF3) {
        l.need = 3;
    }
    return l;
}

static const char replacement[] = "\xEF\xBF\xBD";

void tmail_utf8_lossy(str bytes, struct buf *out) {
    size_t at = 0;
    while (at < bytes.len) {
        uint8_t lead = (uint8_t)bytes.ptr[at];
        if (lead < 0x80) {
            buf_put_byte(out, (char)lead);
            at++;
            continue;
        }
        struct utf8_lead l = utf8_need(lead);
        size_t need = l.need;
        uint8_t lo = l.lo;
        uint8_t hi = l.hi;
        if (need == 0) {
            buf_put(out, STR(replacement));
            at++;
            continue;
        }
        // The longest start of a well-formed sequence is one U+FFFD (the maximal subpart).
        size_t got = 0;
        while (got < need) {
            size_t i = up(up(at, 1), got);
            if (i >= bytes.len) {
                break;
            }
            uint8_t b = (uint8_t)bytes.ptr[i];
            uint8_t min = got == 0 ? lo : 0x80;
            uint8_t max = got == 0 ? hi : 0xBF;
            if (b < min || b > max) {
                break;
            }
            got++;
        }
        if (got == need) {
            buf_put(out, str_slice(bytes, at, up(need, 1)));
        } else {
            buf_put(out, STR(replacement));
        }
        at = up(up(at, 1), got);
    }
}

// mail-parser's cp1252 table: the five bytes Windows leaves out are U+FFFD.
static uint32_t cp1252(uint8_t b) {
    if (b == 0x81 || b == 0x8D || b == 0x8F || b == 0x90 || b == 0x9D) {
        return 0xFFFD;
    }
    return tmail_cp1252_high(b);
}

static uint32_t latin9(uint8_t b) {
    switch (b) {
    case 0xA4:
        return 0x20AC;
    case 0xA6:
        return 0x160;
    case 0xA8:
        return 0x161;
    case 0xB4:
        return 0x17D;
    case 0xB8:
        return 0x17E;
    case 0xBC:
        return 0x152;
    case 0xBD:
        return 0x153;
    case 0xBE:
        return 0x178;
    default:
        return b;
    }
}

// The names mail-parser decodes (charsets/map.rs), lower case with '-' as '_'.
static const char *const charset_cp1252[] = {
    "ansi_x3.4_1968", "ascii", "cp1252", "cp819", "csisolatin1", "cswindows1252", "ibm819", "iso88591", "iso8859_1",
    "iso_8859_1", "iso_8859_1:1987", "iso_ir_100", "l1", "latin1", "us_ascii", "windows_1252", "x_cp1252",
};

static const char *const charset_latin9[] = {
    "csiso885915", "csisolatin9", "iso885915", "iso8859_15", "iso_8859_15", "l9", "latin_9",
};

// Charsets mail-parser decodes that tuimail doesn't: read as UTF-8 when they are, else as cp1252
// (ORD-362 lists this).
static const char *const charset_other[] = {
    "850", "866", "arabic", "asmo_708", "big5", "big5_hkscs", "chinese", "cn_big5", "cp1250", "cp1251", "cp1253",
    "cp1254", "cp1255", "cp1256", "cp1257", "cp1258", "cp850", "cp866", "cp936", "csbig5", "cseuckr",
    "cseucpkdfmtjapanese", "csgb18030", "csgb2312", "csgbk", "csibm866", "csiso2022jp", "csiso2022kr",
    "csiso58gb231280", "csiso885913", "csiso885914", "csiso885916", "csiso88596e", "csiso88596i", "csiso88598e",
    "csiso88598i", "csisolatin2", "csisolatin3", "csisolatin4", "csisolatin5", "csisolatin6", "csisolatinarabic",
    "csisolatincyrillic", "csisolatingreek", "csisolatinhebrew", "cskoi8r", "cskoi8u", "csksc56011987",
    "csmacintosh", "cspc850multilingual", "csshiftjis", "cstis620", "csunicode", "csutf16", "csutf16be",
    "csutf16le", "csutf7", "cswindows1250", "cswindows1251", "cswindows1253", "cswindows1254", "cswindows1255",
    "cswindows1256", "cswindows1257", "cswindows1258", "cswindows874", "cyrillic", "dos_874", "ecma_114",
    "ecma_118", "elot_928", "euc_jp", "euc_kr", "extended_unix_code_packed_format_for_japanese", "gb18030",
    "gb2312", "gb_2312", "gb_2312_80", "gbk", "greek", "greek8", "hebrew", "hz_gb_2312", "ibm850", "ibm866",
    "iso885910", "iso885911", "iso885913", "iso885914", "iso88592", "iso88593", "iso88594", "iso88595",
    "iso88596", "iso88597", "iso88598", "iso88599", "iso8859_10", "iso8859_11", "iso8859_13", "iso8859_14",
    "iso8859_2", "iso8859_3", "iso8859_4", "iso8859_5", "iso8859_6", "iso8859_7", "iso8859_8", "iso8859_9",
    "iso_10646_ucs_2", "iso_2022_cn", "iso_2022_cn_ext", "iso_2022_jp", "iso_2022_kr", "iso_8859_10",
    "iso_8859_10:1992", "iso_8859_11", "iso_8859_13", "iso_8859_14", "iso_8859_14:1998", "iso_8859_16",
    "iso_8859_16:2001", "iso_8859_2", "iso_8859_2:1987", "iso_8859_3", "iso_8859_3:1988", "iso_8859_4",
    "iso_8859_4:1988", "iso_8859_5", "iso_8859_5:1988", "iso_8859_6", "iso_8859_6:1987", "iso_8859_6_e",
    "iso_8859_6_i", "iso_8859_7", "iso_8859_7:1987", "iso_8859_8", "iso_8859_8:1988", "iso_8859_8_e",
    "iso_8859_8_i", "iso_8859_9", "iso_8859_9:1989", "iso_celtic", "iso_ir_101", "iso_ir_109", "iso_ir_110",
    "iso_ir_126", "iso_ir_127", "iso_ir_138", "iso_ir_144", "iso_ir_148", "iso_ir_149", "iso_ir_157",
    "iso_ir_199", "iso_ir_226", "iso_ir_58", "koi", "koi8", "koi8_r", "koi8_ru", "koi8_u", "korean",
    "ks_c_5601_1987", "ks_c_5601_1989", "ksc5601", "ksc_5601", "l10", "l2", "l3", "l4", "l5", "l6", "l8",
    "latin10", "latin2", "latin3", "latin4", "latin5", "latin6", "latin8", "logical", "mac", "macintosh",
    "ms932", "ms936", "ms_kanji", "replacement", "shift_jis", "sjis", "sun_eu_greek", "tis_620", "ucs_2",
    "unicode", "unicodefeff", "unicodefffe", "utf_16", "utf_16be", "utf_16le", "utf_7", "visual", "windows_1250",
    "windows_1251", "windows_1253", "windows_1254", "windows_1255", "windows_1256", "windows_1257",
    "windows_1258", "windows_31j", "windows_874", "windows_936", "windows_949", "x_cp1250", "x_cp1251",
    "x_cp1253", "x_cp1254", "x_cp1255", "x_cp1256", "x_cp1257", "x_cp1258", "x_euc_jp", "x_gbk",
    "x_mac_cyrillic", "x_mac_roman", "x_mac_ukrainian", "x_sjis", "x_user_defined", "x_x_big5",
};

static bool charset_in(str name, const char *const *list, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (str_eq(name, str_from(list[i]))) {
            return true;
        }
    }
    return false;
}

static void single_byte(str bytes, uint32_t (*table)(uint8_t), struct buf *out) {
    for (size_t i = 0; i < bytes.len; i++) {
        tmail_utf8_put(out, table((uint8_t)bytes.ptr[i]));
    }
}

static bool valid_utf8(str bytes) {
    size_t at = 0;
    while (at < bytes.len) {
        size_t from = at;
        uint32_t c = tmail_utf8_next(bytes, &at);
        if (c == 0xFFFD && !str_eq(str_slice(bytes, from, down(at, from)), STR(replacement))) {
            return false;
        }
    }
    return true;
}

void tmail_mime_charset(str charset, bool has_charset, str bytes, struct buf *out) {
    char name[45];
    size_t len = 0;
    if (has_charset) {
        // charset_decoder's key: up to 45 bytes, lower case, '-' as '_'.
        len = charset.len < sizeof name ? charset.len : sizeof name;
        for (size_t i = 0; i < len; i++) {
            char c = charset.ptr[i];
            name[i] = c == '-' ? '_' : lower(c);
        }
    }
    str key = {name, len};
    bool other = len > 0 && charset_in(key, charset_other, sizeof charset_other / sizeof charset_other[0]) &&
                 !valid_utf8(bytes);
    if (other || (len > 0 && charset_in(key, charset_cp1252, sizeof charset_cp1252 / sizeof charset_cp1252[0]))) {
        single_byte(bytes, cp1252, out);
    } else if (len > 0 && charset_in(key, charset_latin9, sizeof charset_latin9 / sizeof charset_latin9[0])) {
        single_byte(bytes, latin9, out);
    } else {
        tmail_utf8_lossy(bytes, out);
    }
}

// ---- the stream (parsers/mod.rs) ---------------------------------------------------------------

struct ms {
    str d;
    size_t at;
    size_t restore;
};

static int ms_next(struct ms *m) {
    if (m->at >= m->d.len) {
        return -1;
    }
    return (unsigned char)m->d.ptr[m->at++];
}

static int ms_peek(const struct ms *m) {
    return m->at < m->d.len ? (unsigned char)m->d.ptr[m->at] : -1;
}

static void ms_checkpoint(struct ms *m) {
    m->restore = m->at;
}

static void ms_restore(struct ms *m) {
    m->at = m->restore;
    m->restore = 0;
}

static bool ms_peek_char(const struct ms *m, int c) {
    return ms_peek(m) == c;
}

static bool ms_try_skip(struct ms *m, str bytes) {
    if (down(m->d.len, m->at) >= bytes.len && str_eq(str_slice(m->d, m->at, bytes.len), bytes)) {
        m->at = up(m->at, bytes.len);
        return true;
    }
    return false;
}

static bool ms_try_skip_char(struct ms *m, int c) {
    if (ms_peek_char(m, c)) {
        (void)ms_next(m);
        return true;
    }
    return false;
}

static bool ms_next_is_space(struct ms *m) {
    int c = ms_next(m);
    return c == ' ' || c == '\t';
}

static bool ms_peek_next_is_space(const struct ms *m) {
    int c = ms_peek(m);
    return c == ' ' || c == '\t';
}

static bool ms_try_next_is_space(struct ms *m) {
    if (ms_peek_next_is_space(m)) {
        (void)ms_next(m);
        return true;
    }
    return false;
}

// The bytes from..to, or none when that isn't a range of them (Rust's get(range).unwrap_or_default()).
static str ms_bytes(const struct ms *m, size_t from, size_t to) {
    if (from > to || to > m->d.len) {
        return str_slice(m->d, 0, 0);
    }
    return str_slice(m->d, from, down(to, from));
}

// A token's bytes: its start is the offset after its first byte (0 for none), as mail-parser keeps it.
static str ms_token(const struct ms *m, size_t start, size_t end) {
    return ms_bytes(m, down(start, 1), end);
}

// ---- decoders (decoders/) ----------------------------------------------------------------------

static int hex_value(int c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int b64_value(int c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

// Base64 four characters at a time; what padding leaves of a group.
struct b64 {
    uint32_t chunk;
    unsigned count;
};

static void b64_add(struct b64 *b, int v, struct buf *out) {
    b->chunk = (b->chunk << 6U) | (uint32_t)v;
    b->count = (b->count + 1U) & 3U;
    if (b->count == 0) {
        buf_put_byte(out, (char)(b->chunk >> 16U));
        buf_put_byte(out, (char)(b->chunk >> 8U));
        buf_put_byte(out, (char)b->chunk);
        b->chunk = 0;
    }
}

static void b64_pad(struct b64 *b, struct buf *out) {
    switch (b->count) {
    case 1:
        buf_put_byte(out, (char)(b->chunk << 2U));
        break;
    case 2:
        buf_put_byte(out, (char)(b->chunk >> 4U));
        break;
    case 3:
        buf_put_byte(out, (char)(b->chunk >> 10U));
        buf_put_byte(out, (char)(b->chunk >> 2U));
        break;
    default:
        break;
    }
    b->count = 0;
    b->chunk = 0;
}

static bool decode_base64_word(struct ms *m, struct buf *out) {
    struct b64 b = {0};
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            return false;
        }
        if (c == '=') {
            b64_pad(&b, out);
        } else if (c == '?') {
            return ms_next(m) == '=';
        } else if (c == '\n') {
            if (!ms_next_is_space(m)) {
                return false;
            }
        } else if (c == ' ' || c == '\t' || c == '\r') {
            continue;
        } else {
            int v = b64_value(c);
            if (v < 0) {
                return false;
            }
            b64_add(&b, v, out);
        }
    }
}

static bool decode_quoted_printable_word(struct ms *m, struct buf *out) {
    int state = 0; // 0 none, 1 after '=', 2 after its first digit
    int hex1 = 0;
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            return false;
        }
        if (c == '=') {
            if (state != 0) {
                return false;
            }
            state = 1;
        } else if (c == '?') {
            if (ms_peek_char(m, '=')) {
                (void)ms_next(m);
                return true;
            }
            buf_put_byte(out, '?');
        } else if (c == '\n') {
            if (!ms_peek_next_is_space(m)) {
                return false;
            }
            do {
                (void)ms_next(m);
            } while (ms_peek_next_is_space(m));
        } else if (c == '_') {
            buf_put_byte(out, ' ');
        } else if (c == '\r') {
            continue;
        } else if (state == 0) {
            buf_put_byte(out, (char)c);
        } else if (state == 1) {
            hex1 = hex_value(c);
            if (hex1 < 0) {
                return false;
            }
            state = 2;
        } else {
            int hex2 = hex_value(c);
            state = 0;
            if (hex2 < 0) {
                return false;
            }
            buf_put_byte(out, (char)(((unsigned)hex1 << 4U) | (unsigned)hex2));
        }
    }
}

// An RFC 2047 word after its '=' (encoded_word.rs); appended to out when it reads as one.
static bool decode_rfc2047(struct ms *m, struct buf *out) {
    int state = 0; // 0 start, 1 charset, 2 encoding, 3 data
    size_t charset_start = 0;
    size_t charset_end = 0;
    int encoding = 0;
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        if (state == 0) {
            if (c != '?') {
                return false;
            }
            state = 1;
            charset_start = m->at;
            charset_end = m->at;
        } else if (state == 1) {
            if (c == '?') {
                if (charset_end == charset_start) {
                    charset_end = down(m->at, 1);
                }
                if (down(charset_end, charset_start) < 2) {
                    return false;
                }
                state = 2;
            } else if (c == '*' && charset_end == charset_start) {
                charset_end = down(m->at, 1);
            } else if (c == '\n') {
                return false;
            }
        } else if (state == 2) {
            if (c == 'q' || c == 'Q' || c == 'b' || c == 'B') {
                encoding = c == 'q' || c == 'Q' ? 'q' : 'b';
            } else {
                return false;
            }
            state = 3;
        } else {
            if (c != '?') {
                return false;
            }
            break;
        }
    }
    if (encoding == 0) {
        return false;
    }
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    bool ok = encoding == 'q' ? decode_quoted_printable_word(m, &bytes) : decode_base64_word(m, &bytes);
    if (ok) {
        tmail_mime_charset(ms_bytes(m, charset_start, charset_end), true, buf_str(&bytes), out);
    }
    buf_drop(&bytes);
    return ok;
}

// A part's end: (where it ends, its bytes), or SIZE_MAX for a boundary never found (mime.rs).
static size_t mime_part(struct ms *m, str boundary, struct buf *out) {
    int last = '\n';
    int before_last = 0;
    size_t start = m->at;
    size_t end = m->at;
    ms_checkpoint(m);
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        if (c == '\n') {
            end = down(m->at, last == '\r' ? 2 : 1);
        } else if (c == '-' && boundary.len > 0 && last == '-' && ms_try_skip(m, boundary)) {
            if (before_last != '\n') {
                end = down(down(m->at, boundary.len), 2);
            }
            buf_put(out, ms_bytes(m, start, end));
            return end;
        }
        before_last = last;
        last = c;
    }
    buf_put(out, ms_bytes(m, start, m->d.len));
    if (boundary.len == 0) {
        return m->at;
    }
    ms_restore(m);
    return SIZE_MAX;
}

static size_t decode_base64_mime(struct ms *m, str boundary, struct buf *out) {
    struct b64 b = {0};
    int last = '\n';
    int before_last = 0;
    size_t end = m->at;
    size_t had = out->len;
    ms_checkpoint(m);
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        int v = b64_value(c);
        if (v >= 0) {
            b64_add(&b, v, out);
        } else if (c == '=') {
            b64_pad(&b, out);
        } else if (c == '\n') {
            end = down(m->at, last == '\r' ? 2 : 1);
        } else if (c == ' ' || c == '\t' || c == '\r') {
            // skipped
        } else if (c == '-') {
            if (last == '-') {
                if (boundary.len > 0 && ms_try_skip(m, boundary)) {
                    return before_last == '\n' ? end : down(down(m->at, boundary.len), 2);
                }
                ms_restore(m);
                out->len = had;
                return SIZE_MAX;
            }
        } else {
            ms_restore(m);
            out->len = had;
            return SIZE_MAX;
        }
        before_last = last;
        last = c;
    }
    if (boundary.len == 0) {
        return m->at;
    }
    ms_restore(m);
    out->len = had;
    return SIZE_MAX;
}

static void truncate_by(struct buf *b, size_t by, size_t floor) {
    size_t to = down_to_zero(b->len, by);
    b->len = to < floor ? floor : to;
}

static size_t decode_quoted_printable_mime(struct ms *m, str boundary, struct buf *out) {
    int state = 0;
    int hex1 = 0;
    int last = 0;
    int before_last = 0;
    size_t ws = 0;
    size_t end = m->at;
    size_t crlf = 1;
    size_t had = out->len;
    ms_checkpoint(m);
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        if (c == '=') {
            if (state != 0) {
                ms_restore(m);
                out->len = had;
                return SIZE_MAX;
            }
            state = 1;
        } else if (c == '\n') {
            end = down(m->at, last == '\r' ? 2 : 1);
            if (state == 1) {
                state = 0;
            } else {
                truncate_by(out, ws, had);
                buf_put(out, crlf == 2 ? STR("\r\n") : STR("\n"));
            }
            ws = 0;
        } else if (c == '\r') {
            crlf = 2;
        } else if (c == '-' && boundary.len > 0 && last == '-' && ms_try_skip(m, boundary)) {
            if (before_last == '\n') {
                truncate_by(out, up(crlf, 1), had);
            } else {
                truncate_by(out, 1, had);
                end = down(down(m->at, boundary.len), 2);
            }
            return end;
        } else if (state == 0) {
            ws = ascii_whitespace(c) ? up(ws, 1) : 0;
            buf_put_byte(out, (char)c);
        } else if (state == 1) {
            hex1 = hex_value(c);
            if (hex1 >= 0) {
                state = 2;
            } else if (!ascii_whitespace(c)) {
                state = 0;
                buf_put_byte(out, '=');
                buf_put_byte(out, (char)c);
                ws = 0;
            }
        } else {
            int hex2 = hex_value(c);
            state = 0;
            if (hex2 >= 0) {
                buf_put_byte(out, (char)(((unsigned)hex1 << 4U) | (unsigned)hex2));
            } else {
                buf_put_byte(out, '=');
                buf_put_byte(out, (char)last);
                buf_put_byte(out, (char)c);
            }
            ws = 0;
        }
        before_last = last;
        last = c;
    }
    if (boundary.len == 0) {
        return m->at;
    }
    ms_restore(m);
    out->len = had;
    return SIZE_MAX;
}

static bool seek_next_part(struct ms *m, str boundary) {
    if (boundary.len > 0) {
        int last = 0;
        ms_checkpoint(m);
        for (;;) {
            int c = ms_next(m);
            if (c < 0) {
                break;
            }
            if (c == '-' && last == '-' && ms_try_skip(m, boundary)) {
                return true;
            }
            last = c;
        }
        ms_restore(m);
    }
    return false;
}

static bool seek_next_part_offset(struct ms *m, str boundary, size_t *offset) {
    int last = '\n';
    size_t pos = m->at;
    ms_checkpoint(m);
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        if (c == '\n') {
            pos = down(m->at, last == '\r' ? 2 : 1);
        } else if (c == '-' && last == '-' && ms_try_skip(m, boundary)) {
            *offset = pos;
            return true;
        }
        last = c;
    }
    ms_restore(m);
    return false;
}

// Where a part that didn't decode ends, and whether its boundary was found.
static size_t seek_part_end(struct ms *m, bool has_boundary, str boundary, bool *found) {
    int last = '\n';
    int before_last = 0;
    size_t end = m->at;
    if (!has_boundary) {
        m->at = m->d.len;
        *found = true;
        return m->at;
    }
    for (;;) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        if (c == '\n') {
            end = down(m->at, last == '\r' ? 2 : 1);
        } else if (c == '-' && last == '-' && ms_try_skip(m, boundary)) {
            if (before_last != '\n') {
                end = down(down(m->at, boundary.len), 2);
            }
            *found = true;
            return end;
        }
        before_last = last;
        last = c;
    }
    *found = false;
    return m->at;
}

static void skip_crlf(struct ms *m) {
    for (;;) {
        int c = ms_peek(m);
        if (c == '\r' || c == ' ' || c == '\t') {
            (void)ms_next(m);
        } else {
            if (c == '\n') {
                (void)ms_next(m);
            }
            return;
        }
    }
}

static bool is_multipart_end(struct ms *m) {
    ms_checkpoint(m);
    int c = ms_next(m);
    int next = ms_peek(m);
    if (c == '\r' && next == '\n') {
        (void)ms_next(m);
        return false;
    }
    if (c == '-' && next == '-') {
        (void)ms_next(m);
        return true;
    }
    if (c == '\n') {
        return false;
    }
    if (c >= 0 && ascii_whitespace(c)) {
        skip_crlf(m);
        return false;
    }
    ms_restore(m);
    return false;
}

// ---- header values (parsers/fields/) -------------------------------------------------------------

static struct ms value_stream(const struct tmail_mime_header *h, str raw) {
    return (struct ms){raw, h->value_at, 0};
}

// Tokens joined into one text.
struct tokens {
    struct buf text;
    size_t count;
};

static void tokens_push(struct tokens *t, str s) {
    buf_put(&t->text, s);
    t->count++;
}

bool tmail_mime_text(const struct tmail_mime_header *h, str raw, struct buf *out) {
    struct ms m = value_stream(h, raw);
    struct tokens t = {0};
    buf_init(&t.text, alloc_heap());
    size_t start = 0;
    size_t end = 0;
    bool last_encoded = true;
    bool result = false;
    struct buf word;
    buf_init(&word, alloc_heap());
    for (;;) {
        int c = ms_next(&m);
        if (c < 0) {
            break;
        }
        if (c == '\n' || c == '=') {
            bool encoded = false;
            if (c == '=' && ms_peek_char(&m, '?')) {
                ms_checkpoint(&m);
                buf_clear(&word);
                encoded = decode_rfc2047(&m, &word);
                if (!encoded) {
                    ms_restore(&m);
                }
            }
            if (c == '\n' || encoded) {
                if (start > 0) {
                    if (t.count > 0) {
                        tokens_push(&t, STR(" "));
                    }
                    struct buf piece;
                    buf_init(&piece, alloc_heap());
                    tmail_utf8_lossy(ms_token(&m, start, end), &piece);
                    tokens_push(&t, buf_str(&piece));
                    buf_drop(&piece);
                    start = 0;
                    last_encoded = false;
                }
                if (encoded) {
                    if (!last_encoded) {
                        tokens_push(&t, STR(" "));
                    }
                    tokens_push(&t, buf_str(&word));
                    last_encoded = true;
                    continue;
                }
                if (!ms_try_next_is_space(&m)) {
                    result = t.count > 0;
                    break;
                }
                continue;
            }
        } else if (c == ' ' || c == '\t' || c == '\r') {
            continue;
        }
        if (start == 0) {
            start = m.at;
        }
        end = m.at;
    }
    if (result) {
        buf_put(out, buf_str(&t.text));
    }
    buf_drop(&word);
    buf_drop(&t.text);
    return result;
}

void tmail_mime_ids(const struct tmail_mime_header *h, str raw, struct tmail_bufs *out, struct allocator *a) {
    struct ms m = value_stream(h, raw);
    size_t start = 0;
    size_t end = 0;
    size_t invalid_start = 0;
    size_t invalid_end = 0;
    bool in_id = false;
    struct tmail_bufs ids = {0};
    for (;;) {
        int c = ms_next(&m);
        if (c < 0) {
            break; // Empty: an id header ends with its line
        }
        if (c == '\n') {
            if (!ms_try_next_is_space(&m)) {
                if (ids.len > 0) {
                    for (size_t i = 0; i < ids.len; i++) {
                        tmail_bufs_push(out, buf_str(&ids.items[i]), a);
                    }
                } else if (invalid_start > 0) {
                    struct buf text;
                    buf_init(&text, alloc_heap());
                    tmail_utf8_lossy(ms_token(&m, invalid_start, invalid_end), &text);
                    tmail_bufs_push(out, buf_str(&text), a);
                    buf_drop(&text);
                }
                break;
            }
            continue;
        }
        if (c == '<') {
            in_id = true;
            continue;
        }
        if (c == '>') {
            in_id = false;
            if (start == 0) {
                continue;
            }
            struct buf text;
            buf_init(&text, alloc_heap());
            tmail_utf8_lossy(ms_token(&m, start, end), &text);
            tmail_bufs_push(&ids, buf_str(&text), alloc_heap());
            buf_drop(&text);
            start = 0;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            continue;
        }
        if (in_id) {
            if (start == 0) {
                start = m.at;
            }
            end = m.at;
        } else {
            if (invalid_start == 0) {
                invalid_start = m.at;
            }
            invalid_end = m.at;
        }
    }
    tmail_bufs_drop(&ids);
}

// The month a name's second and third letters spell (date.rs's MONTH_HASH and MONTH_MAP).
static size_t month_hash(int c) {
    switch (lower((char)c)) {
    case 'a':
    case 't':
    case 'y':
        return 0;
    case 'b':
    case 'g':
        return 14;
    case 'c':
    case 'l':
        return 4;
    case 'e':
    case 'n':
        return 10;
    case 'o':
    case 'p':
    case 'v':
        return 15;
    case 'r':
    case 'u':
        return 5;
    default:
        return 31;
    }
}

static const uint8_t month_map[31] = {5, 0, 0, 0, 10, 3, 0, 0, 0, 7, 1, 0, 0, 0, 12, 6, 0, 0, 0, 8, 4, 0, 0, 0, 2, 9, 0, 0, 0, 0, 11};

static int64_t days_from_civil(int64_t year, uint32_t month, uint32_t day) {
    // date.rs's to_timestamp_local, in days.
    uint32_t m_adj = month - 3U;
    int64_t carry = m_adj > month ? 1 : 0;
    uint32_t adjust = carry > 0 ? 12U : 0U;
    int64_t y_adj = year + 4800 - carry;
    int64_t month_days = (int64_t)(((m_adj + adjust) * 62719U + 769U) / 2048U);
    int64_t leap_days = y_adj / 4 - y_adj / 100 + y_adj / 400;
    return y_adj * 365 + leap_days + month_days + ((int64_t)day - 1) - 2472632;
}

static void date_reset(uint32_t parts[7], uint32_t sizes[7]) {
    static const uint32_t initial[7] = {2, 2, 4, 2, 2, 2, 4};
    for (size_t i = 0; i < 7; i++) {
        parts[i] = 0;
        sizes[i] = initial[i];
    }
}

static uint32_t pow10(uint32_t n) {
    uint32_t v = 1;
    for (uint32_t i = 0; i < n; i++) {
        v *= 10U;
    }
    return v;
}

static int obs_zone(struct ms *m, int first) {
    char zone[3] = {(char)first, 0, 0};
    for (size_t i = 1; i < 3; i++) {
        int c = ms_next(m);
        if (c < 0) {
            break;
        }
        zone[i] = (char)c;
    }
    static const struct {
        const char *name;
        int hours;
    } zones[] = {{"EDT", -4}, {"EST", -5}, {"CDT", -5}, {"CST", -6}, {"MDT", -6}, {"MST", -7}, {"PDT", -7}, {"PST", -8}};
    for (size_t i = 0; i < sizeof zones / sizeof zones[0]; i++) {
        if (str_eq((str){zone, 3}, str_from(zones[i].name))) {
            return zones[i].hours;
        }
    }
    return 0;
}

bool tmail_mime_date(const struct tmail_mime_header *h, str raw, int64_t *out) {
    struct ms m = value_stream(h, raw);
    size_t pos = 0;
    uint32_t parts[7];
    uint32_t sizes[7];
    date_reset(parts, sizes);
    size_t hash = 0;
    size_t month_pos = 0;
    bool plus = true;
    bool new_token = true;
    bool ignore = true;
    size_t comments = 0;
    for (;;) {
        int c = ms_next(&m);
        if (c < 0) {
            break;
        }
        bool next_part = false;
        if (c == '\n') {
            if (!ms_try_next_is_space(&m)) {
                break;
            }
            if (new_token || ignore || comments > 0) {
                continue;
            }
            next_part = true;
        } else if (comments > 0) {
            if (c == ')') {
                comments = down(comments, 1);
            } else if (c == '(') {
                comments = up(comments, 1);
            } else if (c == '\\') {
                (void)ms_try_skip_char(&m, ')');
            }
            continue;
        } else if (c >= '0' && c <= '9') {
            if (pos < 7 && sizes[pos] > 0) {
                sizes[pos]--;
                parts[pos] += (uint32_t)(c - '0') * pow10(sizes[pos]);
                ignore = false;
            }
            new_token = false;
        } else if (((c == ':' && (pos == 3 || pos == 4)) || c == ' ' || c == '\t') && !new_token && !ignore) {
            next_part = true;
        } else if (c == '+') {
            pos = 6;
        } else if (c == '-') {
            plus = false;
            pos = 6;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            if (pos == 1) {
                if (month_pos >= 1 && month_pos <= 2) {
                    hash = up(hash, month_hash(c));
                }
                month_pos++;
            }
            if (pos == 6) {
                int zone = obs_zone(&m, c);
                plus = zone >= 0;
                parts[pos] = 100U * (uint32_t)(zone < 0 ? -zone : zone);
                sizes[pos] = 0;
                next_part = true;
            }
            new_token = false;
        } else if (c == '(') {
            comments = up(comments, 1);
            new_token = true;
            continue;
        } else if (c == ';') {
            pos = 0;
            date_reset(parts, sizes);
            hash = 0;
            month_pos = 0;
            plus = true;
            new_token = true;
            ignore = true;
            continue;
        }
        if (next_part) {
            if (pos < 7 && sizes[pos] > 0) {
                parts[pos] /= pow10(sizes[pos]);
            }
            pos++;
            new_token = true;
        }
    }
    if (pos < 6) {
        return false;
    }
    uint32_t month = month_pos == 3 ? (hash < 31 ? month_map[hash] : 0) : (uint8_t)parts[1];
    if (month < 1 || month > 12) {
        return false;
    }
    uint32_t year = parts[2] <= 49 ? parts[2] + 2000U : parts[2] <= 99 ? parts[2] + 1900U : parts[2];
    year &= 0xFFFFU; // a u16
    int64_t local = days_from_civil(year, month, (uint8_t)parts[0]) * 86400 + (int64_t)(uint8_t)parts[3] * 3600 +
                    (int64_t)(uint8_t)parts[4] * 60 + (int64_t)(uint8_t)parts[5];
    int64_t tz_hour = (int64_t)((parts[6] / 100U) % 24U);
    int64_t tz_minute = (int64_t)((parts[6] % 100U) % 60U);
    *out = local + (tz_hour * 3600 + tz_minute * 60) * (plus ? -1 : 1);
    return true;
}

// ---- addresses (address.rs) ----------------------------------------------------------------------

enum addr_state : uint8_t {
    addr_address,
    addr_name,
    addr_quote,
    addr_comment,
};

struct addr_states {
    struct allocator *a;
    enum addr_state *items;
    size_t len;
    size_t cap;
};

struct addr_parser {
    struct ms *m;
    size_t start;
    size_t end;
    bool token_email;
    bool token_start;
    bool escaped;
    bool last_encoded;
    struct tokens name;
    struct tokens mail;
    struct tokens comment;
    enum addr_state state;
    struct addr_states stack;
    struct tmail_mime_addrs *out;
    struct allocator *a;
};

static void ap_token(struct addr_parser *p) {
    if (p->start == 0) {
        return;
    }
    struct tokens *list;
    bool space = false;
    switch (p->state) {
    case addr_address:
        list = &p->mail;
        break;
    case addr_name:
        if (p->token_email) {
            list = &p->mail;
        } else {
            space = true;
            list = &p->name;
        }
        break;
    case addr_quote:
        list = &p->name;
        break;
    case addr_comment:
        space = true;
        list = &p->comment;
        break;
    }
    if (space && list->count > 0) {
        tokens_push(list, STR(" "));
    }
    struct buf piece;
    buf_init(&piece, alloc_heap());
    tmail_utf8_lossy(ms_token(p->m, p->start, p->end), &piece);
    tokens_push(list, buf_str(&piece));
    buf_drop(&piece);
    p->start = 0;
    p->token_email = false;
    p->token_start = true;
    p->escaped = false;
    p->last_encoded = false;
}

static void ap_rfc2047(struct addr_parser *p, str word) {
    bool space = !p->last_encoded && p->state != addr_quote;
    struct tokens *list = p->state != addr_comment ? &p->name : &p->comment;
    if (space && list->count > 0) {
        tokens_push(list, STR(" "));
    }
    tokens_push(list, word);
    p->last_encoded = true;
}

static void tokens_take(struct tokens *t, struct buf *out) {
    buf_put(out, buf_str(&t->text));
    buf_clear(&t->text);
    t->count = 0;
}

static void ap_address(struct addr_parser *p) {
    bool mail = p->mail.count > 0;
    bool name = p->name.count > 0;
    bool comment = p->comment.count > 0;
    if (!mail && !name && !comment) {
        return;
    }
    struct tmail_mime_addr *addr = DECL_PUSH(*p->out, p->a);
    buf_init(&addr->name, p->a);
    buf_init(&addr->address, p->a);
    if (mail) {
        addr->has_address = true;
        tokens_take(&p->mail, &addr->address);
        if (name && comment) {
            addr->has_name = true;
            tokens_take(&p->name, &addr->name);
            buf_put(&addr->name, STR(" ("));
            tokens_take(&p->comment, &addr->name);
            buf_put_byte(&addr->name, ')');
        } else if (name) {
            addr->has_name = true;
            tokens_take(&p->name, &addr->name);
        } else if (comment) {
            addr->has_name = true;
            tokens_take(&p->comment, &addr->name);
        }
        return;
    }
    if (name && comment) {
        struct buf n;
        buf_init(&n, alloc_heap());
        tokens_take(&p->name, &n);
        bool spaced = false;
        str ns = buf_str(&n);
        size_t at = 0;
        while (at < ns.len) {
            spaced = spaced || tmail_is_whitespace(tmail_utf8_next(ns, &at));
        }
        addr->has_name = true;
        if (!spaced) {
            addr->has_address = true;
            buf_put(&addr->address, ns);
            tokens_take(&p->comment, &addr->name);
        } else {
            buf_put(&addr->name, ns);
            buf_put(&addr->name, STR(" ("));
            tokens_take(&p->comment, &addr->name);
            buf_put_byte(&addr->name, ')');
        }
        buf_drop(&n);
        return;
    }
    addr->has_name = true;
    tokens_take(name ? &p->name : &p->comment, &addr->name);
}

// A group's name goes nowhere tuimail looks; what's in its tokens is dropped as add_group_details
// takes it.
static void ap_group_details(struct addr_parser *p) {
    buf_clear(&p->name.text);
    p->name.count = 0;
    buf_clear(&p->comment.text);
    p->comment.count = 0;
    buf_clear(&p->mail.text);
    p->mail.count = 0;
}

static void ap_push_state(struct addr_parser *p, enum addr_state s) {
    *DECL_PUSH(p->stack, alloc_heap()) = s;
}

static enum addr_state ap_pop_state(struct addr_parser *p) {
    if (p->stack.len == 0) {
        return addr_name; // mail-parser never pops an empty stack: its pushes and pops pair up
    }
    p->stack.len--;
    return p->stack.items[p->stack.len];
}

void tmail_mime_addresses(const struct tmail_mime_header *h, str raw, struct tmail_mime_addrs *out,
                          struct allocator *a) {
    struct ms m = value_stream(h, raw);
    struct addr_parser p = {.m = &m, .token_start = true, .last_encoded = true, .state = addr_name, .out = out, .a = a};
    buf_init(&p.name.text, alloc_heap());
    buf_init(&p.mail.text, alloc_heap());
    buf_init(&p.comment.text, alloc_heap());
    struct buf word;
    buf_init(&word, alloc_heap());
    for (;;) {
        int c = ms_next(&m);
        if (c < 0) {
            break;
        }
        switch (c) {
        case '\n':
            ap_token(&p);
            if (p.state == addr_quote) {
                if (ms_peek_next_is_space(&m)) {
                    continue;
                }
                goto done;
            }
            if (ms_try_next_is_space(&m)) {
                p.token_start = true;
                continue;
            }
            goto done;
        case '\\':
            if (p.state != addr_name && !p.escaped) {
                if (p.start > 0) {
                    if (p.state == addr_quote) {
                        p.end = down(m.at, 1);
                    }
                    ap_token(&p);
                }
                p.escaped = true;
                continue;
            }
            break;
        case ',':
            if (p.state == addr_name) {
                ap_token(&p);
                ap_address(&p);
                continue;
            }
            break;
        case '<':
            if (p.state == addr_name) {
                p.token_email = false;
                ap_token(&p);
                ap_push_state(&p, addr_name);
                p.state = addr_address;
                continue;
            }
            break;
        case '>':
            if (p.state == addr_address) {
                ap_token(&p);
                p.state = ap_pop_state(&p);
                continue;
            }
            break;
        case '"':
            if (!p.escaped) {
                if (p.state == addr_name) {
                    ap_push_state(&p, addr_name);
                    p.state = addr_quote;
                    ap_token(&p);
                    continue;
                }
                if (p.state == addr_quote) {
                    ap_token(&p);
                    p.state = ap_pop_state(&p);
                    continue;
                }
            }
            break;
        case '@':
            if (p.state == addr_name) {
                p.token_email = true;
            }
            break;
        case '=':
            if (p.token_start && !p.escaped && ms_peek_char(&m, '?')) {
                ms_checkpoint(&m);
                buf_clear(&word);
                if (decode_rfc2047(&m, &word)) {
                    ap_token(&p);
                    ap_rfc2047(&p, buf_str(&word));
                    continue;
                }
                ms_restore(&m);
            }
            break;
        case ' ':
        case '\t':
            p.token_start = true;
            p.escaped = false;
            if (p.state == addr_quote) {
                if (p.start == 0) {
                    p.start = m.at;
                    p.end = p.start;
                } else {
                    p.end = m.at;
                }
            }
            continue;
        case '\r':
            continue;
        case '(':
            if (p.state != addr_quote && !p.escaped) {
                ap_push_state(&p, p.state);
                if (p.state != addr_comment) {
                    ap_token(&p);
                    p.state = addr_comment;
                    p.last_encoded = false;
                    continue;
                }
            }
            break;
        case ')':
            if (p.state == addr_comment && !p.escaped) {
                enum addr_state back = ap_pop_state(&p);
                if (p.state != back) {
                    ap_token(&p);
                    p.state = back;
                    p.last_encoded = false;
                    continue;
                }
            }
            break;
        case ':':
            if (p.state == addr_name && !p.escaped) {
                ap_token(&p);
                ap_group_details(&p);
                continue;
            }
            break;
        case ';':
            if (p.state == addr_name) {
                ap_token(&p);
                ap_address(&p);
                continue;
            }
            break;
        default:
            break;
        }
        p.escaped = false;
        p.token_start = false;
        if (p.start == 0) {
            p.start = m.at;
            p.end = p.start;
        } else {
            p.end = m.at;
        }
    }
done:
    ap_address(&p);
    buf_drop(&word);
    buf_drop(&p.name.text);
    buf_drop(&p.mail.text);
    buf_drop(&p.comment.text);
    if (p.stack.a != nullptr) {
        ALLOC_DROP(p.stack.a, p.stack.items, p.stack.cap);
    }
}

void tmail_mime_addrs_drop(struct tmail_mime_addrs *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].name);
        buf_drop(&list->items[i].address);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_mime_addrs){0};
}

// ---- content types (content_type.rs) -------------------------------------------------------------

enum ct_state : uint8_t {
    ct_type,
    ct_subtype,
    ct_attr_name,
    ct_attr_value,
    ct_attr_quoted,
    ct_comment,
};

struct ct_states {
    struct allocator *a;
    enum ct_state *items;
    size_t len;
    size_t cap;
};

// An RFC 2231 continuation: its attribute, its number and its value.
struct ct_continuation {
    struct buf name;
    uint32_t position;
    struct buf value;
};

struct ct_continuations {
    struct allocator *a;
    struct ct_continuation *items;
    size_t len;
    size_t cap;
};

struct ct_parser {
    struct ms *m;
    enum ct_state state;
    struct ct_states stack;
    bool has_type;
    bool has_subtype;
    bool has_attr_name;
    bool has_charset;
    struct buf type;
    struct buf subtype;
    struct buf attr_name;
    struct buf charset;
    uint32_t position;
    struct tokens values;
    struct ct_continuations continuations;
    size_t start;
    size_t end;
    bool continuation;
    bool encoded;
    bool escaped;
    bool remove_crlf;
    bool is_lower;
    bool token_start;
    struct tmail_mime_ctype *out;
    struct allocator *a;
};

static void ct_reset(struct ct_parser *p) {
    p->start = 0;
    p->token_start = true;
}

static void ct_lower(struct buf *b) {
    for (size_t i = 0; i < b->len; i++) {
        b->ptr[i] = lower(b->ptr[i]);
    }
}

static bool ct_add_attribute(struct ct_parser *p) {
    if (p->start == 0) {
        return false;
    }
    struct buf *to;
    switch (p->state) {
    case ct_type:
        to = &p->type;
        p->has_type = true;
        break;
    case ct_subtype:
        to = &p->subtype;
        p->has_subtype = true;
        break;
    case ct_attr_name:
        to = &p->attr_name;
        p->has_attr_name = true;
        break;
    case ct_attr_value:
    case ct_attr_quoted:
    case ct_comment:
        fault("tuimail: a content type's name in a value"); // mail-parser's unreachable!()
    }
    buf_clear(to);
    tmail_utf8_lossy(ms_token(p->m, p->start, p->end), to);
    if (!p->is_lower) {
        ct_lower(to);
        p->is_lower = true;
    }
    ct_reset(p);
    return true;
}

static struct tmail_mime_attr *ct_find(struct tmail_mime_attrs *attrs, str name) {
    for (size_t i = 0; i < attrs->len; i++) {
        if (str_eq(buf_str(&attrs->items[i].name), name)) {
            return &attrs->items[i];
        }
    }
    return nullptr;
}

static void ct_push_attr(struct ct_parser *p, str name, str value) {
    struct tmail_mime_attr *attr = DECL_PUSH(p->out->attrs, p->a);
    buf_init(&attr->name, p->a);
    buf_init(&attr->value, p->a);
    buf_put(&attr->name, name);
    buf_put(&attr->value, value);
}

static void ct_add_parameter(struct ct_parser *p) {
    if (p->start == 0) {
        return;
    }
    struct buf part;
    buf_init(&part, alloc_heap());
    tmail_utf8_lossy(ms_token(p->m, p->start, p->end), &part);
    if (!p->has_charset) {
        p->has_charset = true;
        buf_clear(&p->charset);
        buf_put(&p->charset, buf_str(&part));
    } else {
        struct buf name;
        buf_init(&name, alloc_heap());
        buf_put(&name, p->has_attr_name ? buf_str(&p->attr_name) : STR("unknown"));
        buf_put(&name, STR("-language"));
        if (ct_find(&p->out->attrs, buf_str(&name)) == nullptr) {
            ct_push_attr(p, buf_str(&name), buf_str(&part));
        } else {
            tokens_push(&p->values, STR("'"));
            tokens_push(&p->values, buf_str(&part));
        }
        buf_drop(&name);
    }
    buf_drop(&part);
    ct_reset(p);
}

static void ct_add_partial(struct ct_parser *p, bool to_here) {
    if (p->start == 0) {
        return;
    }
    bool quoted = p->state == ct_attr_quoted;
    size_t end = quoted && to_here ? down(p->m->at, 1) : p->end;
    struct buf part;
    buf_init(&part, alloc_heap());
    tmail_utf8_lossy(ms_token(p->m, p->start, end), &part);
    tokens_push(&p->values, buf_str(&part));
    buf_drop(&part);
    if (!quoted) {
        tokens_push(&p->values, STR(" "));
    }
    ct_reset(p);
}

// decode_hex: %XX escapes; false when one is broken.
static bool ct_decode_hex(str s, struct buf *out) {
    int state = 0;
    int hex1 = 0;
    for (size_t i = 0; i < s.len; i++) {
        int c = (unsigned char)s.ptr[i];
        if (c == '%') {
            if (state != 0) {
                return false;
            }
            state = 1;
        } else if (state == 0) {
            buf_put_byte(out, (char)c);
        } else if (state == 1) {
            hex1 = hex_value(c);
            if (hex1 < 0) {
                return false;
            }
            state = 2;
        } else {
            int hex2 = hex_value(c);
            state = 0;
            if (hex2 < 0) {
                return false;
            }
            buf_put_byte(out, (char)(((unsigned)hex1 << 4U) | (unsigned)hex2));
        }
    }
    return true;
}

static void ct_add_value(struct ct_parser *p) {
    if (!p->has_attr_name) {
        return;
    }
    bool has_values = p->values.count > 0;
    bool has_value = p->start > 0;
    struct buf value;
    buf_init(&value, alloc_heap());
    if (has_value) {
        str bytes = ms_token(p->m, p->start, p->end);
        if (!p->remove_crlf) {
            tmail_utf8_lossy(bytes, &value);
        } else {
            p->remove_crlf = false;
            struct buf kept;
            buf_init(&kept, alloc_heap());
            for (size_t i = 0; i < bytes.len; i++) {
                if (bytes.ptr[i] != '\r' && bytes.ptr[i] != '\n') {
                    buf_put_byte(&kept, bytes.ptr[i]);
                }
            }
            tmail_utf8_lossy(buf_str(&kept), &value);
            buf_drop(&kept);
        }
    } else if (!has_values) {
        buf_drop(&value);
        return;
    }
    struct buf whole;
    buf_init(&whole, alloc_heap());
    buf_put(&whole, buf_str(&p->values.text));
    buf_put(&whole, buf_str(&value));
    p->has_attr_name = false;
    if (!p->continuation) {
        ct_push_attr(p, buf_str(&p->attr_name), buf_str(&whole));
    } else {
        if (p->encoded) {
            struct buf bytes;
            buf_init(&bytes, alloc_heap());
            if (ct_decode_hex(buf_str(&whole), &bytes)) {
                buf_clear(&whole);
                tmail_mime_charset(buf_str(&p->charset), p->has_charset, buf_str(&bytes), &whole);
            }
            buf_drop(&bytes);
            p->encoded = false;
        }
        if (p->position > 0) {
            struct ct_continuation *c = DECL_PUSH(p->continuations, alloc_heap());
            buf_init(&c->name, alloc_heap());
            buf_init(&c->value, alloc_heap());
            buf_put(&c->name, buf_str(&p->attr_name));
            buf_put(&c->value, buf_str(&whole));
            c->position = p->position;
            p->position = 0;
        } else {
            ct_push_attr(p, buf_str(&p->attr_name), buf_str(&whole));
        }
        p->continuation = false;
        p->has_charset = false;
    }
    buf_drop(&whole);
    buf_drop(&value);
    buf_clear(&p->values.text);
    p->values.count = 0;
    ct_reset(p);
}

static bool ct_add_position(struct ct_parser *p) {
    if (p->start == 0) {
        return false;
    }
    // Rust's str::parse::<u32>: digits only (a leading '+' allowed), else 0.
    str s = ms_token(p->m, p->start, p->end);
    uint32_t v = 0;
    bool ok = s.len > 0;
    for (size_t i = 0; i < s.len && ok; i++) {
        char c = s.ptr[i];
        if (i == 0 && c == '+' && s.len > 1) {
            continue;
        }
        if (c < '0' || c > '9' || v > (UINT32_MAX - (uint32_t)(c - '0')) / 10U) {
            ok = false;
        } else {
            v = v * 10U + (uint32_t)(c - '0');
        }
    }
    p->position = ok ? v : 0;
    ct_reset(p);
    return true;
}

// Continuations in order (Rust sorts the tuples: name, then number, then value), each appended to
// its attribute.
static int ct_compare(const struct ct_continuation *a, const struct ct_continuation *b) {
    str an = buf_str(&a->name);
    str bn = buf_str(&b->name);
    size_t n = an.len < bn.len ? an.len : bn.len;
    for (size_t i = 0; i < n; i++) {
        if (an.ptr[i] != bn.ptr[i]) {
            return (unsigned char)an.ptr[i] < (unsigned char)bn.ptr[i] ? -1 : 1;
        }
    }
    if (an.len != bn.len) {
        return an.len < bn.len ? -1 : 1;
    }
    if (a->position != b->position) {
        return a->position < b->position ? -1 : 1;
    }
    str av = buf_str(&a->value);
    str bv = buf_str(&b->value);
    n = av.len < bv.len ? av.len : bv.len;
    for (size_t i = 0; i < n; i++) {
        if (av.ptr[i] != bv.ptr[i]) {
            return (unsigned char)av.ptr[i] < (unsigned char)bv.ptr[i] ? -1 : 1;
        }
    }
    return av.len == bv.len ? 0 : av.len < bv.len ? -1 : 1;
}

static void ct_merge(struct ct_parser *p) {
    struct ct_continuations *list = &p->continuations;
    for (size_t i = 1; i < list->len; i++) {
        for (size_t k = i; k > 0 && ct_compare(&list->items[down(k, 1)], &list->items[k]) > 0; k--) {
            struct ct_continuation t = list->items[k];
            list->items[k] = list->items[down(k, 1)];
            list->items[down(k, 1)] = t;
        }
    }
    for (size_t i = 0; i < list->len; i++) {
        struct tmail_mime_attr *old = ct_find(&p->out->attrs, buf_str(&list->items[i].name));
        if (old != nullptr) {
            buf_put(&old->value, buf_str(&list->items[i].value));
        } else {
            ct_push_attr(p, buf_str(&list->items[i].name), buf_str(&list->items[i].value));
        }
    }
}

static void ct_push_state(struct ct_parser *p, enum ct_state s) {
    *DECL_PUSH(p->stack, alloc_heap()) = s;
}

static enum ct_state ct_pop_state(struct ct_parser *p) {
    if (p->stack.len == 0) {
        return ct_attr_name; // pushes and pops pair up in mail-parser
    }
    p->stack.len--;
    return p->stack.items[p->stack.len];
}

static void ct_parser_drop(struct ct_parser *p) {
    buf_drop(&p->type);
    buf_drop(&p->subtype);
    buf_drop(&p->attr_name);
    buf_drop(&p->charset);
    buf_drop(&p->values.text);
    for (size_t i = 0; i < p->continuations.len; i++) {
        buf_drop(&p->continuations.items[i].name);
        buf_drop(&p->continuations.items[i].value);
    }
    if (p->continuations.a != nullptr) {
        ALLOC_DROP(p->continuations.a, p->continuations.items, p->continuations.cap);
    }
    if (p->stack.a != nullptr) {
        ALLOC_DROP(p->stack.a, p->stack.items, p->stack.cap);
    }
}

// One byte of a content type; true when the header has ended (*done says whether it read as one).
static bool ct_byte(struct ct_parser *p, int c, bool *done) {
    struct ms *m = p->m;
    switch (c) {
    case ' ':
    case '\t':
        p->token_start = true;
        if (p->state == ct_attr_quoted) {
            if (p->start == 0) {
                p->start = m->at;
                p->end = p->start;
            } else {
                p->end = m->at;
            }
        }
        return false;
    case '\n': {
        bool next_space = ms_peek_next_is_space(m);
        switch (p->state) {
        case ct_type:
        case ct_attr_name:
        case ct_subtype:
            (void)ct_add_attribute(p);
            break;
        case ct_attr_value:
            ct_add_value(p);
            break;
        case ct_attr_quoted:
            if (next_space) {
                (void)ms_next(m);
                p->remove_crlf = true;
                return false;
            }
            ct_add_value(p);
            break;
        case ct_comment:
            break;
        }
        if (next_space) {
            if (p->state == ct_type) {
                return false;
            }
            p->state = ct_attr_name;
            (void)ms_next(m);
            p->token_start = true;
            return false;
        }
        if (p->continuations.len > 0) {
            ct_merge(p);
        }
        *done = p->has_type;
        return true;
    }
    case '/':
        if (p->state == ct_type) {
            (void)ct_add_attribute(p);
            p->state = ct_subtype;
            return false;
        }
        break;
    case ';':
        switch (p->state) {
        case ct_type:
        case ct_subtype:
        case ct_attr_name:
            (void)ct_add_attribute(p);
            p->state = ct_attr_name;
            return false;
        case ct_attr_value:
            if (!p->escaped) {
                ct_add_value(p);
                p->state = ct_attr_name;
            } else {
                p->escaped = false;
            }
            return false;
        case ct_attr_quoted:
        case ct_comment:
            break;
        }
        break;
    case '*':
        if (p->state == ct_attr_name) {
            if (!p->continuation) {
                p->continuation = ct_add_attribute(p);
            } else if (!p->encoded) {
                (void)ct_add_position(p);
                p->encoded = true;
            } else {
                ct_reset(p);
            }
            return false;
        }
        break;
    case '=':
        if (p->state == ct_attr_name) {
            if (!p->continuation) {
                if (!ct_add_attribute(p)) {
                    return false;
                }
            } else if (!p->encoded) {
                // A '*' just before means the value is encoded.
                p->encoded = !ct_add_position(p);
            } else {
                ct_reset(p);
            }
            p->state = ct_attr_value;
            return false;
        }
        if ((p->state == ct_attr_value || p->state == ct_attr_quoted) && p->token_start && ms_peek_char(m, '?')) {
            ms_checkpoint(m);
            struct buf word;
            buf_init(&word, alloc_heap());
            bool decoded = decode_rfc2047(m, &word);
            if (decoded) {
                ct_add_partial(p, false);
                tokens_push(&p->values, buf_str(&word));
            } else {
                ms_restore(m);
            }
            buf_drop(&word);
            if (decoded) {
                return false;
            }
        }
        break;
    case '"':
        switch (p->state) {
        case ct_attr_value:
            p->token_start = true;
            p->state = ct_attr_quoted;
            return false;
        case ct_attr_quoted:
            if (!p->escaped) {
                ct_add_value(p);
                p->state = ct_attr_name;
                return false;
            }
            p->escaped = false;
            break;
        case ct_type:
        case ct_subtype:
        case ct_attr_name:
        case ct_comment:
            return false;
        }
        break;
    case '\\':
        switch (p->state) {
        case ct_attr_quoted:
        case ct_attr_value:
            if (!p->escaped) {
                ct_add_partial(p, true);
                p->escaped = true;
                return false;
            }
            p->escaped = false;
            break;
        case ct_comment:
            p->escaped = !p->escaped;
            break;
        case ct_type:
        case ct_subtype:
        case ct_attr_name:
            return false;
        }
        break;
    case '\'':
        if (p->encoded && !p->escaped && (p->state == ct_attr_value || p->state == ct_attr_quoted)) {
            ct_add_parameter(p);
            return false;
        }
        break;
    case '(':
        if (p->state != ct_attr_quoted) {
            if (!p->escaped) {
                switch (p->state) {
                case ct_type:
                case ct_attr_name:
                case ct_subtype:
                    (void)ct_add_attribute(p);
                    break;
                case ct_attr_value:
                    ct_add_value(p);
                    break;
                case ct_attr_quoted:
                case ct_comment:
                    break;
                }
                ct_push_state(p, p->state);
                p->state = ct_comment;
            } else {
                p->escaped = false;
            }
            return false;
        }
        break;
    case ')':
        if (p->state == ct_comment) {
            if (!p->escaped) {
                p->state = ct_pop_state(p);
                ct_reset(p);
            } else {
                p->escaped = false;
            }
            return false;
        }
        break;
    case '\r':
        return false;
    default:
        if (c >= 'A' && c <= 'Z' && p->is_lower &&
            (p->state == ct_type || p->state == ct_subtype || p->state == ct_attr_name)) {
            p->is_lower = false;
        }
        break;
    }
    p->escaped = false;
    p->token_start = false;
    if (p->start == 0) {
        p->start = m->at;
        p->end = p->start;
    } else {
        p->end = m->at;
    }
    return false;
}

bool tmail_mime_content_type(const struct tmail_mime_header *h, str raw, struct tmail_mime_ctype *out,
                             struct allocator *a) {
    struct ms m = value_stream(h, raw);
    *out = (struct tmail_mime_ctype){0};
    buf_init(&out->type, a);
    buf_init(&out->subtype, a);
    struct ct_parser p = {.m = &m, .state = ct_type, .is_lower = true, .token_start = true, .out = out, .a = a};
    buf_init(&p.type, alloc_heap());
    buf_init(&p.subtype, alloc_heap());
    buf_init(&p.attr_name, alloc_heap());
    buf_init(&p.charset, alloc_heap());
    buf_init(&p.values.text, alloc_heap());
    bool done = false;
    for (;;) {
        int c = ms_next(&m);
        if (c < 0 || ct_byte(&p, c, &done)) {
            break;
        }
    }
    if (done) {
        buf_put(&out->type, buf_str(&p.type));
        out->has_subtype = p.has_subtype;
        buf_put(&out->subtype, buf_str(&p.subtype));
    }
    ct_parser_drop(&p);
    if (!done) {
        tmail_mime_ctype_drop(out);
    }
    return done;
}

void tmail_mime_ctype_drop(struct tmail_mime_ctype *ct) {
    buf_drop(&ct->type);
    buf_drop(&ct->subtype);
    for (size_t i = 0; i < ct->attrs.len; i++) {
        buf_drop(&ct->attrs.items[i].name);
        buf_drop(&ct->attrs.items[i].value);
    }
    if (ct->attrs.a != nullptr) {
        ALLOC_DROP(ct->attrs.a, ct->attrs.items, ct->attrs.cap);
    }
    *ct = (struct tmail_mime_ctype){0};
}

bool tmail_mime_attr(const struct tmail_mime_ctype *ct, str name, str *value) {
    for (size_t i = 0; i < ct->attrs.len; i++) {
        if (str_eq(buf_str(&ct->attrs.items[i].name), name)) {
            *value = buf_str(&ct->attrs.items[i].value);
            return true;
        }
    }
    return false;
}

// ---- headers (header.rs) -------------------------------------------------------------------------

// The header names tuimail asks for that mail-parser knows by name; any other is compared as
// written (HeaderName::Other).
static bool known_name(str name) {
    static const char *const known[] = {
        "subject",       "from",         "to",       "cc",         "date",
        "reply-to",      "in-reply-to",  "message-id", "references", "list-unsubscribe",
        "content-type",  "content-disposition", "content-transfer-encoding",
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        if (str_eq(name, str_from(known[i]))) {
            return true;
        }
    }
    return false;
}

const struct tmail_mime_header *tmail_mime_header(const struct tmail_mime_part *part, str raw, str name) {
    bool known = known_name(name);
    for (size_t i = part->headers.len; i > 0; i--) {
        const struct tmail_mime_header *h = &part->headers.items[down(i, 1)];
        str written = str_slice(raw, h->name_at, h->name_len);
        if (!known) {
            if (eq_ignore_case(written, name)) {
                return h;
            }
            continue;
        }
        // A known name is its letters without spaces, lower case, at most 34 of them.
        size_t k = 0;
        bool same = true;
        for (size_t j = 0; j < written.len; j++) {
            char c = written.ptr[j];
            if (ascii_whitespace((unsigned char)c)) {
                continue;
            }
            if (k >= name.len || lower(c) != name.ptr[k]) {
                same = false;
            }
            k++;
        }
        if (same && k == name.len && k <= 34) {
            return h;
        }
    }
    return nullptr;
}

str tmail_mime_header_raw(const struct tmail_mime_header *h, str raw) {
    return str_slice(raw, h->value_at, down(h->end, h->value_at));
}

// The headers up to the empty line (parse_headers); false when the bytes end first.
static bool parse_headers(struct ms *m, struct tmail_mime_headers *out, struct allocator *a) {
    for (;;) {
        for (;;) {
            int c = ms_peek(m);
            if (c == '\n') {
                (void)ms_next(m);
                return true;
            }
            if (c < 0) {
                return false;
            }
            if (!ascii_whitespace(c)) {
                break;
            }
            (void)ms_next(m);
        }
        size_t start = 0;
        size_t end = 0;
        bool line_ended = false;
        for (;;) {
            int c = ms_next(m);
            if (c < 0) {
                break;
            }
            if (c == ':') {
                if (start != 0) {
                    break;
                }
            } else if (c == '\n') {
                line_ended = true;
                break;
            } else if (!ascii_whitespace(c)) {
                if (start == 0) {
                    start = m->at;
                }
                end = m->at;
            }
        }
        if (!line_ended && start != 0) {
            size_t value_at = m->at;
            for (;;) {
                int c = ms_next(m);
                if (c < 0 || (c == '\n' && !ms_try_next_is_space(m))) {
                    break;
                }
            }
            *DECL_PUSH(*out, a) = (struct tmail_mime_header){
                .name_at = down(start, 1), .name_len = down(end, down(start, 1)), .value_at = value_at, .end = m->at};
        } else if (ms_peek(m) < 0) {
            return false;
        }
    }
}

// ---- the message (message.rs) ----------------------------------------------------------------------

enum mt : uint8_t {
    mt_mixed,
    mt_alternative,
    mt_related,
    mt_digest,
    mt_text_plain,
    mt_text_html,
    mt_text_other,
    mt_inline,
    mt_message,
    mt_other,
};

struct mp_state {
    enum mt mime_type;
    bool has_boundary;
    struct buf boundary;
    bool in_alternative;
    size_t parts;
    size_t html_parts;
    size_t text_parts;
    bool need_html;
    bool need_text;
    size_t part_id;
    struct tmail_sizes sub_part_ids;
    size_t offset_header;
    size_t offset_body;
    size_t offset_end;
};

struct mp_frame {
    struct mp_state state;
    bool has_message;
    size_t message;
};

struct mp_frames {
    struct allocator *a;
    struct mp_frame *items;
    size_t len;
    size_t cap;
};

static void state_init(struct mp_state *s) {
    *s = (struct mp_state){.mime_type = mt_message};
    buf_init(&s->boundary, alloc_heap());
}

static void state_drop(struct mp_state *s) {
    buf_drop(&s->boundary);
    sizes_drop(&s->sub_part_ids);
}

static void headers_drop(struct tmail_mime_headers *h) {
    if (h->a != nullptr) {
        ALLOC_DROP(h->a, h->items, h->cap);
    }
    *h = (struct tmail_mime_headers){0};
}

static void message_drop(struct tmail_mime_message *msg) {
    for (size_t i = 0; i < msg->parts.len; i++) {
        headers_drop(&msg->parts.items[i].headers);
        buf_drop(&msg->parts.items[i].data);
    }
    if (msg->parts.a != nullptr) {
        ALLOC_DROP(msg->parts.a, msg->parts.items, msg->parts.cap);
    }
    sizes_drop(&msg->text_body);
    sizes_drop(&msg->html_body);
    sizes_drop(&msg->attachments);
    *msg = (struct tmail_mime_message){0};
}

static size_t new_message(struct tmail_mime *doc, str raw) {
    size_t at = doc->messages.len;
    struct tmail_mime_message *msg = DECL_PUSH(doc->messages, doc->a);
    msg->raw = raw;
    return at;
}

static struct tmail_mime_message *msg_at(struct tmail_mime *doc, size_t i) {
    return &doc->messages.items[i];
}

static struct tmail_mime_part *push_part(struct tmail_mime *doc, size_t msg, struct tmail_mime_headers *headers) {
    struct tmail_mime_part *part = DECL_PUSH(msg_at(doc, msg)->parts, doc->a);
    part->headers = *headers;
    *headers = (struct tmail_mime_headers){0};
    buf_init(&part->data, doc->a);
    part->kind = tmail_mime_kind_multipart; // PartType's default
    return part;
}

// The part's last Content-Type, read; false (ct owning nothing) when there's none or it doesn't read.
static bool part_content_type(const struct tmail_mime_headers *headers, str raw, struct tmail_mime_ctype *ct) {
    struct tmail_mime_part tmp = {.headers = *headers};
    const struct tmail_mime_header *h = tmail_mime_header(&tmp, raw, STR("content-type"));
    *ct = (struct tmail_mime_ctype){0};
    return h != nullptr && tmail_mime_content_type(h, raw, ct, alloc_heap());
}

static enum mt mime_type(bool has_ct, const struct tmail_mime_ctype *ct, enum mt parent, bool *multipart, bool *inline_,
                         bool *text) {
    *multipart = false;
    *inline_ = false;
    *text = false;
    if (!has_ct) {
        if (parent == mt_digest) {
            return mt_message;
        }
        *inline_ = true;
        *text = true;
        return mt_text_plain;
    }
    str type = buf_str(&ct->type);
    str sub = ct->has_subtype ? buf_str(&ct->subtype) : STR("");
    if (str_eq(type, STR("multipart"))) {
        *multipart = true;
        if (ct->has_subtype && str_eq(sub, STR("mixed"))) {
            return mt_mixed;
        }
        if (ct->has_subtype && str_eq(sub, STR("alternative"))) {
            return mt_alternative;
        }
        if (ct->has_subtype && str_eq(sub, STR("related"))) {
            return mt_related;
        }
        if (ct->has_subtype && str_eq(sub, STR("digest"))) {
            return mt_digest;
        }
        return mt_other;
    }
    if (str_eq(type, STR("text"))) {
        *text = true;
        if (ct->has_subtype && str_eq(sub, STR("plain"))) {
            *inline_ = true;
            return mt_text_plain;
        }
        if (ct->has_subtype && str_eq(sub, STR("html"))) {
            *inline_ = true;
            return mt_text_html;
        }
        return mt_text_other;
    }
    if (str_eq(type, STR("image")) || str_eq(type, STR("audio")) || str_eq(type, STR("video"))) {
        *inline_ = true;
        return mt_inline;
    }
    if (str_eq(type, STR("message")) && ct->has_subtype && (str_eq(sub, STR("rfc822")) || str_eq(sub, STR("global")))) {
        return mt_message;
    }
    return mt_other;
}

enum encoding : uint8_t {
    enc_none,
    enc_base64,
    enc_qp,
};

static enum encoding part_encoding(const struct tmail_mime_headers *headers, str raw) {
    struct tmail_mime_part tmp = {.headers = *headers};
    const struct tmail_mime_header *h = tmail_mime_header(&tmp, raw, STR("content-transfer-encoding"));
    enum encoding e = enc_none;
    if (h != nullptr) {
        struct buf text;
        buf_init(&text, alloc_heap());
        if (tmail_mime_text(h, raw, &text)) {
            if (eq_ignore_case(buf_str(&text), STR("base64"))) {
                e = enc_base64;
            } else if (eq_ignore_case(buf_str(&text), STR("quoted-printable"))) {
                e = enc_qp;
            }
        }
        buf_drop(&text);
    }
    return e;
}

// Not an attachment by its Content-Disposition.
static bool not_disposed_attachment(const struct tmail_mime_headers *headers, str raw) {
    struct tmail_mime_part tmp = {.headers = *headers};
    const struct tmail_mime_header *h = tmail_mime_header(&tmp, raw, STR("content-disposition"));
    if (h == nullptr) {
        return true;
    }
    struct tmail_mime_ctype cd;
    if (!tmail_mime_content_type(h, raw, &cd, alloc_heap())) {
        return true;
    }
    bool attachment = eq_ignore_case(buf_str(&cd.type), STR("attachment"));
    tmail_mime_ctype_drop(&cd);
    return !attachment;
}

static size_t parse_message(struct tmail_mime *doc, str raw, size_t depth, bool skip_body);

// Where an inline message part's message ended, from the boundary that ends it.
static size_t nested_end(const struct ms *m, const struct mp_state *state) {
    if (!state->has_boundary) {
        return m->at;
    }
    size_t pos = down_to_zero(m->at, up(state->boundary.len, 2));
    if (pos < 2 || pos > m->d.len) {
        return down_to_zero(pos, 1);
    }
    return m->d.ptr[down(pos, 2)] == '\r' ? down(pos, 2) : down(pos, 1);
}

// A message that is a part of another (message.rs's parse_), into doc; its place in doc's
// messages, or SIZE_MAX when it isn't a message at all.
static size_t parse_message(struct tmail_mime *doc, str raw, size_t depth, bool skip_body) {
    struct ms m = {raw, 0, 0};
    size_t first = doc->messages.len;
    size_t msg = new_message(doc, raw);
    struct mp_state state;
    state_init(&state);
    state.need_html = true;
    state.need_text = true;
    struct mp_frames stack = {0};
    struct tmail_mime_headers part_headers = {0};
    struct tmail_mime_ctype ct = {0};
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    for (;;) {
        state.offset_header = m.at;
        if (!parse_headers(&m, &part_headers, doc->a)) {
            break;
        }
        state.offset_body = m.at;
        if (skip_body) {
            break;
        }
        state.parts = up(state.parts, 1);
        sizes_push(&state.sub_part_ids, msg_at(doc, msg)->parts.len, alloc_heap());
        tmail_mime_ctype_drop(&ct);
        bool has_ct = part_content_type(&part_headers, raw, &ct);
        bool is_multipart = false;
        bool is_inline = false;
        bool is_text = false;
        enum mt type = mime_type(has_ct, &ct, state.mime_type, &is_multipart, &is_inline, &is_text);
        str boundary = {0};
        if (is_multipart && has_ct && tmail_mime_attr(&ct, STR("boundary"), &boundary)) {
            if (seek_next_part(&m, boundary)) {
                struct mp_state next;
                state_init(&next);
                next.in_alternative = state.in_alternative || type == mt_alternative;
                next.mime_type = type;
                next.has_boundary = true;
                buf_put(&next.boundary, boundary);
                next.html_parts = msg_at(doc, msg)->html_body.len;
                next.text_parts = msg_at(doc, msg)->text_body.len;
                next.need_html = state.need_html;
                next.need_text = state.need_text;
                next.part_id = msg_at(doc, msg)->parts.len;
                struct tmail_mime_part *part = push_part(doc, msg, &part_headers);
                part->offset_header = state.offset_header;
                part->offset_body = state.offset_body;
                *DECL_PUSH(stack, alloc_heap()) = (struct mp_frame){.state = state};
                state = next;
                skip_crlf(&m);
                continue;
            }
            type = mt_text_other;
            is_text = true;
        }
        enum encoding encoding = part_encoding(&part_headers, raw);
        if (type == mt_message && encoding == enc_none) {
            struct mp_state next;
            state_init(&next);
            next.mime_type = mt_message;
            next.has_boundary = state.has_boundary;
            buf_put(&next.boundary, buf_str(&state.boundary));
            state.has_boundary = false;
            buf_clear(&state.boundary);
            next.need_html = true;
            next.need_text = true;
            next.part_id = msg_at(doc, msg)->parts.len;
            sizes_push(&msg_at(doc, msg)->attachments, msg_at(doc, msg)->parts.len, doc->a);
            struct tmail_mime_part *part = push_part(doc, msg, &part_headers);
            part->offset_header = state.offset_header;
            part->offset_body = state.offset_body;
            *DECL_PUSH(stack, alloc_heap()) = (struct mp_frame){.state = state, .has_message = true, .message = msg};
            msg = new_message(doc, raw);
            state = next;
            continue;
        }
        buf_clear(&bytes);
        str bound = state.has_boundary ? buf_str(&state.boundary) : STR("");
        size_t offset_end = encoding == enc_base64 ? decode_base64_mime(&m, bound, &bytes)
                            : encoding == enc_qp   ? decode_quoted_printable_mime(&m, bound, &bytes)
                                                   : mime_part(&m, bound, &bytes);
        bool problem = offset_end == SIZE_MAX;
        if (problem) {
            if (type != mt_text_plain) {
                type = mt_text_other;
            }
            is_inline = false;
            is_text = true;
            bool found = false;
            state.offset_end = seek_part_end(&m, state.has_boundary, buf_str(&state.boundary), &found);
            buf_clear(&bytes);
            buf_put(&bytes, ms_bytes(&m, state.offset_body, state.offset_end));
            if (!found) {
                state.has_boundary = false;
                buf_clear(&state.boundary);
            }
        } else {
            state.offset_end = offset_end;
        }
        size_t index = msg_at(doc, msg)->parts.len;
        enum tmail_mime_kind kind = tmail_mime_kind_text;
        size_t nested = 0;
        if (type != mt_message) {
            str no_name = {0};
            bool inline_part = is_inline && not_disposed_attachment(&part_headers, raw) &&
                               (state.parts == 1 ||
                                (state.mime_type != mt_related &&
                                 (type == mt_inline || !has_ct || !tmail_mime_attr(&ct, STR("name"), &no_name))));
            inline_part = inline_part ||
                          (state.parts == 1 && state.mime_type == mt_message && type == mt_text_plain && problem);
            bool to_html = false;
            bool to_text = false;
            if (state.mime_type == mt_alternative) {
                to_html = type == mt_text_html;
                to_text = type == mt_text_plain;
            } else if (inline_part) {
                if (state.in_alternative && (state.need_text || state.need_html)) {
                    if (type == mt_text_html) {
                        state.need_text = false;
                    } else if (type == mt_text_plain) {
                        state.need_html = false;
                    }
                }
                to_html = state.need_html;
                to_text = state.need_text;
            }
            if (to_html) {
                sizes_push(&msg_at(doc, msg)->html_body, index, doc->a);
            }
            if (to_text) {
                sizes_push(&msg_at(doc, msg)->text_body, index, doc->a);
            }
            if (is_text) {
                bool is_html = type == mt_text_html;
                if ((!to_html && is_html) || (!to_text && !is_html)) {
                    sizes_push(&msg_at(doc, msg)->attachments, index, doc->a);
                }
                kind = is_html ? tmail_mime_kind_html : tmail_mime_kind_text;
            } else {
                sizes_push(&msg_at(doc, msg)->attachments, index, doc->a);
                kind = inline_part ? tmail_mime_kind_inline_binary : tmail_mime_kind_binary;
            }
        } else {
            sizes_push(&msg_at(doc, msg)->attachments, index, doc->a);
            kind = tmail_mime_kind_binary;
            if (depth != 0) {
                tmail_bufs_push(&doc->owned, buf_str(&bytes), doc->a);
                str inner = buf_str(&doc->owned.items[down(doc->owned.len, 1)]);
                size_t got = parse_message(doc, inner, down(depth, 1), false);
                if (got != SIZE_MAX) {
                    kind = tmail_mime_kind_message;
                    nested = got;
                } else {
                    problem = true;
                }
            } else {
                problem = true;
            }
        }
        struct tmail_mime_part *part = push_part(doc, msg, &part_headers);
        part->kind = kind;
        part->nested = nested;
        part->encoding_problem = problem;
        part->offset_header = state.offset_header;
        part->offset_body = state.offset_body;
        part->offset_end = state.offset_end;
        if (kind == tmail_mime_kind_text || kind == tmail_mime_kind_html) {
            str cs = {0};
            bool has_cs = has_ct && tmail_mime_attr(&ct, STR("charset"), &cs);
            tmail_mime_charset(cs, has_cs, buf_str(&bytes), &part->data);
        } else if (kind != tmail_mime_kind_message) {
            buf_put(&part->data, buf_str(&bytes));
        }
        if (!state.has_boundary) {
            if (m.at >= m.d.len) {
                break;
            }
            continue;
        }
        bool end_outer = false;
        for (;;) {
            if (state.mime_type == mt_message) {
                if (stack.len == 0 || !stack.items[down(stack.len, 1)].has_message) {
                    end_outer = true; // mail-parser's "failed to restore parent message"
                    break;
                }
                struct mp_frame frame = stack.items[down(stack.len, 1)];
                stack.len--;
                size_t end = nested_end(&m, &state);
                struct tmail_mime_part *outer = &msg_at(doc, frame.message)->parts.items[state.part_id];
                outer->offset_end = end;
                if (msg_at(doc, msg)->parts.len == 0) {
                    outer->encoding_problem = true;
                    outer->kind = tmail_mime_kind_text;
                    tmail_utf8_lossy(ms_bytes(&m, outer->offset_body, end), &outer->data);
                } else {
                    outer->kind = tmail_mime_kind_message;
                    outer->nested = msg;
                }
                msg = frame.message;
                frame.state.has_boundary = state.has_boundary;
                buf_clear(&frame.state.boundary);
                buf_put(&frame.state.boundary, buf_str(&state.boundary));
                state_drop(&state);
                state = frame.state;
            }
            if (!is_multipart_end(&m)) {
                break;
            }
            struct tmail_mime_message *cur = msg_at(doc, msg);
            if (state.mime_type == mt_alternative && state.need_html && state.need_text) {
                if (state.text_parts == cur->text_body.len && state.html_parts != cur->html_body.len) {
                    for (size_t i = state.html_parts; i < cur->html_body.len; i++) {
                        sizes_push(&cur->text_body, cur->html_body.items[i], doc->a);
                    }
                }
                if (state.html_parts == cur->html_body.len && state.text_parts != cur->text_body.len) {
                    for (size_t i = state.text_parts; i < cur->text_body.len; i++) {
                        sizes_push(&cur->html_body, cur->text_body.items[i], doc->a);
                    }
                }
            }
            size_t part_id = state.part_id;
            if (part_id >= cur->parts.len) {
                end_outer = true;
                break;
            }
            if (state.sub_part_ids.len != 1 || state.sub_part_ids.items[0] != 0) {
                cur->parts.items[part_id].kind = tmail_mime_kind_multipart;
            }
            if (stack.len > 0) {
                struct mp_frame frame = stack.items[down(stack.len, 1)];
                stack.len--;
                state_drop(&state);
                state = frame.state;
                size_t offset = 0;
                if (state.has_boundary && seek_next_part_offset(&m, buf_str(&state.boundary), &offset)) {
                    cur->parts.items[part_id].offset_end = offset;
                    continue;
                }
            }
            cur->parts.items[part_id].offset_end = m.at;
            end_outer = true;
            break;
        }
        if (end_outer) {
            break;
        }
    }
    while (stack.len > 0) {
        struct mp_frame frame = stack.items[down(stack.len, 1)];
        stack.len--;
        if (frame.has_message) {
            struct tmail_mime_part *outer = &msg_at(doc, frame.message)->parts.items[state.part_id];
            outer->offset_end = m.at;
            if (msg_at(doc, msg)->parts.len == 0) {
                outer->encoding_problem = true;
                outer->kind = tmail_mime_kind_text;
                str text = ms_bytes(&m, outer->offset_body, m.at);
                // What's before the boundary's last appearance and its "--", when it's all UTF-8.
                bool cut = false;
                if (state.has_boundary && valid_utf8(text) && valid_utf8(buf_str(&state.boundary))) {
                    str b = buf_str(&state.boundary);
                    for (size_t i = text.len; i >= b.len && i > 0 && !cut; i--) {
                        size_t at = down(i, b.len);
                        if (str_eq(str_slice(text, at, b.len), b)) {
                            str before = str_slice(text, 0, at);
                            if (before.len >= 2 && str_eq(str_slice(before, down(before.len, 2), 2), STR("--"))) {
                                before = str_slice(before, 0, down(before.len, 2));
                                if (before.len > 0 && before.ptr[down(before.len, 1)] == '\n') {
                                    before = str_slice(before, 0, down(before.len, 1));
                                }
                                if (before.len > 0 && before.ptr[down(before.len, 1)] == '\r') {
                                    before = str_slice(before, 0, down(before.len, 1));
                                }
                                buf_put(&outer->data, before);
                                cut = true;
                            }
                            break;
                        }
                    }
                }
                if (!cut) {
                    tmail_utf8_lossy(text, &outer->data);
                }
            } else {
                outer->kind = tmail_mime_kind_message;
                outer->nested = msg;
            }
            msg = frame.message;
        } else if (state.part_id < msg_at(doc, msg)->parts.len) {
            struct tmail_mime_part *part = &msg_at(doc, msg)->parts.items[state.part_id];
            part->offset_end = m.at;
            if (state.sub_part_ids.len != 1 || state.sub_part_ids.items[0] != 0) {
                part->kind = tmail_mime_kind_multipart;
            }
        }
        state_drop(&state);
        state = frame.state;
    }
    struct tmail_mime_message *top = msg_at(doc, msg);
    size_t result = msg;
    if (top->parts.len > 0) {
        top->parts.items[0].offset_end = raw.len;
    } else if (part_headers.len > 0) {
        struct tmail_mime_part *part = push_part(doc, msg, &part_headers);
        part->kind = tmail_mime_kind_text;
        part->encoding_problem = true;
        part->offset_header = 0;
        part->offset_body = raw.len;
        part->offset_end = raw.len;
    } else {
        // Not a message: drop what this call made.
        while (doc->messages.len > first) {
            message_drop(&doc->messages.items[down(doc->messages.len, 1)]);
            doc->messages.len--;
        }
        result = SIZE_MAX;
    }
    headers_drop(&part_headers);
    tmail_mime_ctype_drop(&ct);
    buf_drop(&bytes);
    state_drop(&state);
    for (size_t i = 0; i < stack.len; i++) {
        state_drop(&stack.items[i].state);
    }
    if (stack.a != nullptr) {
        ALLOC_DROP(stack.a, stack.items, stack.cap);
    }
    return result;
}

bool tmail_mime_parse(str raw, bool headers_only, struct tmail_mime *out, struct allocator *a) {
    *out = (struct tmail_mime){.a = a};
    // mail-parser returns the message it was reading when it stopped, which is the outer one unless
    // a multipart ended inside a message part.
    out->top = parse_message(out, raw, 3, headers_only);
    if (out->top == SIZE_MAX) {
        tmail_mime_drop(out);
        return false;
    }
    return true;
}

str tmail_mime_contents(const struct tmail_mime *doc, const struct tmail_mime_part *part) {
    switch (part->kind) {
    case tmail_mime_kind_text:
    case tmail_mime_kind_html:
    case tmail_mime_kind_binary:
    case tmail_mime_kind_inline_binary:
        return buf_str(&part->data);
    case tmail_mime_kind_message: {
        // Message::raw_message: its first part's bytes, headers and all.
        const struct tmail_mime_message *msg = &doc->messages.items[part->nested];
        if (msg->parts.len == 0) {
            return STR("");
        }
        const struct tmail_mime_part *first = &msg->parts.items[0];
        if (first->offset_header > first->offset_end || first->offset_end > msg->raw.len) {
            return STR("");
        }
        return str_slice(msg->raw, first->offset_header, down(first->offset_end, first->offset_header));
    }
    case tmail_mime_kind_multipart:
        return STR("");
    }
    return STR("");
}

bool tmail_mime_text_contents(const struct tmail_mime *doc, const struct tmail_mime_part *part, str *out) {
    switch (part->kind) {
    case tmail_mime_kind_text:
    case tmail_mime_kind_html:
        *out = buf_str(&part->data);
        return true;
    case tmail_mime_kind_binary:
    case tmail_mime_kind_inline_binary:
    case tmail_mime_kind_message:
        *out = tmail_mime_contents(doc, part);
        return valid_utf8(*out);
    case tmail_mime_kind_multipart:
        return false;
    }
    return false;
}

void tmail_mime_drop(struct tmail_mime *m) {
    for (size_t i = 0; i < m->messages.len; i++) {
        message_drop(&m->messages.items[i]);
    }
    if (m->messages.a != nullptr) {
        ALLOC_DROP(m->messages.a, m->messages.items, m->messages.cap);
    }
    tmail_bufs_drop(&m->owned);
    *m = (struct tmail_mime){0};
}
