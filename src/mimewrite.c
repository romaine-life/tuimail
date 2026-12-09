// Messages written as mail-builder 1.0.0 writes them, the parts tuimail sends with: header values
// folded at 78 columns (its FoldWriter), RFC 2047 words for text and names that need them, RFC 2231
// parameters, dates, message ids, and bodies in 7bit, quoted-printable or base64, whichever
// mail-builder would choose. What goes out is byte for byte what the Rust sent.
#include "tmail.h"

// ---- folding ------------------------------------------------------------------------------------

enum {
    fold_target = 78,
    max_encoded_word = 75,
    encoded_line_target = 76,
    max_q_char_len = 12,
    max_b_char_len = 8,
};

#define PENDING_NONE 0U
#define PENDING_SPACE 1U
#define PENDING_SEMICOLON 2U
#define SEPARATOR_MASK 3U
#define ENCODED_LINE 4U

static const char q_utf8[] = "=?utf-8?Q?";
static const char q_ascii[] = "=?us-ascii?Q?";
static const char b_utf8[] = "=?utf-8?B?";
#define B_OVERHEAD (sizeof b_utf8 - 1 + 2)

static size_t sat_sub(size_t a, size_t b) {
    return a > b ? a - b : 0;
}

static size_t sat_add(size_t a, size_t b) {
    return a > SIZE_MAX - b ? SIZE_MAX : a + b;
}

static size_t min_size(size_t a, size_t b) {
    return a < b ? a : b;
}

static size_t max_size(size_t a, size_t b) {
    return a > b ? a : b;
}

static bool is_break(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_line_break(char c) {
    return c == '\r' || c == '\n';
}

static bool is_wsp(char c) {
    return c == ' ' || c == '\t';
}

static size_t line_limit(unsigned pending) {
    return fold_target - ((pending & ENCODED_LINE) >> 1U);
}

struct fold {
    struct buf *out;
    size_t column;
    size_t line_start;
    unsigned pending;
};

static struct fold fold_new(struct buf *out, size_t column) {
    bool folds_first = column >= fold_target;
    return (struct fold){
        .out = out,
        .column = column,
        .line_start = folds_first ? 0 : column,
        .pending = folds_first ? PENDING_SPACE : PENDING_NONE,
    };
}

static bool can_fold(const struct fold *f) {
    return f->column > f->line_start;
}

static void fold_write(struct fold *f, str bytes) {
    buf_put(f->out, bytes);
    f->column += bytes.len;
}

static void fold_byte(struct fold *f, char c) {
    buf_put_byte(f->out, c);
    f->column++;
}

static void fold_space(struct fold *f) {
    f->pending = (f->pending & ENCODED_LINE) | PENDING_SPACE;
}

static void fold_semicolon(struct fold *f) {
    f->pending = (f->pending & ENCODED_LINE) | PENDING_SEMICOLON;
}

static size_t separator_len(const struct fold *f) {
    return f->pending & SEPARATOR_MASK;
}

static void begin_atom(struct fold *f, size_t len) {
    unsigned pending = f->pending;
    size_t separator = pending & SEPARATOR_MASK;
    if (separator == 0) {
        return;
    }
    if (can_fold(f) && f->column + separator + len > line_limit(pending)) {
        buf_put(f->out, separator == 2 ? STR(";\r\n ") : STR("\r\n "));
        f->pending = PENDING_NONE;
        f->column = 1;
        f->line_start = 1;
    } else {
        buf_put(f->out, separator == 2 ? STR("; ") : STR(" "));
        f->pending = pending & ENCODED_LINE;
        f->column += separator;
    }
}

static void fold_or_write(struct fold *f, str ws, size_t atom_len) {
    if (can_fold(f) && f->column + ws.len + atom_len > line_limit(f->pending)) {
        if (str_eq(ws, STR(" "))) {
            buf_put(f->out, STR("\r\n "));
        } else {
            buf_put(f->out, STR("\r\n"));
            buf_put(f->out, ws);
        }
        f->pending = PENDING_NONE;
        f->column = ws.len;
        f->line_start = ws.len;
    } else {
        fold_write(f, ws);
    }
}

// Where the last line break in ws is, or ws.len when there's none.
static size_t last_line_break(str ws) {
    for (size_t i = ws.len; i > 0; i--) {
        if (is_line_break(ws.ptr[i - 1])) {
            return i - 1;
        }
    }
    return ws.len;
}

static void keep_mixed_ws(struct fold *f, str ws, size_t atom_len) {
    size_t pos = last_line_break(ws);
    if (pos == ws.len) {
        fold_or_write(f, ws, atom_len);
        return;
    }
    str indent = str_slice(ws, pos + 1, ws.len);
    if (indent.len > 0 && can_fold(f)) {
        buf_put(f->out, STR("\r\n"));
        buf_put(f->out, indent);
        f->pending = PENDING_NONE;
        f->column = indent.len;
        f->line_start = indent.len;
    } else if (indent.len > 0) {
        fold_write(f, indent);
    } else {
        fold_or_write(f, STR(" "), atom_len);
    }
}

static void keep_ws(struct fold *f, str ws, size_t atom_len) {
    if (ws.len == 0) {
        return;
    }
    if (ws.len == 1 && !is_line_break(ws.ptr[0])) {
        fold_or_write(f, ws, atom_len);
    } else {
        keep_mixed_ws(f, ws, atom_len);
    }
}

static void trailing_ws(struct fold *f, str ws) {
    size_t pos = last_line_break(ws);
    fold_write(f, pos == ws.len ? ws : str_slice(ws, pos + 1, ws.len));
}

static bool fits(const struct fold *f, size_t len) {
    return !can_fold(f) || f->column + len <= line_limit(f->pending);
}

static bool certainly_fits(const struct fold *f, size_t len) {
    return f->column + separator_len(f) + len <= line_limit(f->pending);
}

static bool word_fits(const struct fold *f, size_t len) {
    return f->column + separator_len(f) + len <= encoded_line_target || (can_fold(f) && len < encoded_line_target);
}

static void begin_word(struct fold *f, size_t len) {
    f->pending |= ENCODED_LINE;
    begin_atom(f, len);
    f->pending |= ENCODED_LINE;
}

// How much payload the next encoded word may carry, after folding first when it wouldn't fit.
// lower and upper bound the whole rest as one word; whole is it exactly (SIZE_MAX past a word).
static size_t take_word_budget(struct fold *f, size_t overhead, size_t min_payload, size_t reserve, size_t lower,
                               size_t upper, size_t whole) {
    size_t separator = separator_len(f);
    size_t room = sat_sub(encoded_line_target, f->column + separator + reserve);
    bool keep_line = !can_fold(f) || room >= max_encoded_word || room >= upper ||
                     (room >= min_size(lower, overhead + min_payload) &&
                      room >= (whole <= max_encoded_word ? whole : overhead + min_payload));
    if (keep_line) {
        begin_atom(f, 0);
    } else {
        buf_put(f->out, (f->pending & SEPARATOR_MASK) == PENDING_SEMICOLON ? STR(";\r\n ") : STR("\r\n "));
        f->column = 1;
        f->line_start = 1;
        room = encoded_line_target - 1 - reserve;
    }
    f->pending = ENCODED_LINE;
    return max_size(sat_sub(min_size(room, max_encoded_word), overhead), min_payload);
}

static void fold_finish(struct fold *f) {
    buf_put(f->out, STR("\r\n"));
}

static bool has_line_break(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if (is_line_break(s.ptr[i])) {
            return true;
        }
    }
    return false;
}

static void write_unstructured(struct fold *f, str value) {
    if (f->column + value.len <= line_limit(f->pending) && !has_line_break(value)) {
        fold_write(f, value);
        return;
    }
    size_t at = 0;
    while (at < value.len) {
        size_t ws_end = at;
        while (ws_end < value.len && is_break(value.ptr[ws_end])) {
            ws_end++;
        }
        str ws = str_slice(value, at, ws_end - at);
        if (ws_end == value.len) {
            trailing_ws(f, ws);
            return;
        }
        size_t atom_end = ws_end;
        while (atom_end < value.len && !is_break(value.ptr[atom_end])) {
            atom_end++;
        }
        keep_ws(f, ws, atom_end - ws_end);
        fold_write(f, str_slice(value, ws_end, atom_end - ws_end));
        at = atom_end;
    }
}

// ---- encoded words (RFC 2047) -------------------------------------------------------------------

enum q_class : uint8_t {
    q_plain,
    q_space,
    q_escape,
};

static enum q_class q_unstructured_class(uint8_t c) {
    if (c == '=' || c == '?' || c == '_' || c == '\t' || c == '\r' || c == '\n' || c >= 127) {
        return q_escape;
    }
    return c == ' ' ? q_space : q_plain;
}

static bool ascii_alnum(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static enum q_class q_phrase_class(uint8_t c) {
    if (ascii_alnum(c) || c == '!' || c == '*' || c == '+' || c == '-' || c == '/') {
        return q_plain;
    }
    return c == ' ' ? q_space : q_escape;
}

static enum q_class q_class_of(bool phrase, uint8_t c) {
    return phrase ? q_phrase_class(c) : q_unstructured_class(c);
}

static size_t q_byte_len(bool phrase, uint8_t c) {
    return q_class_of(phrase, c) == q_escape ? 3 : 1;
}

static bool q_literal(bool phrase, uint8_t c) {
    return q_byte_len(phrase, c) == 1 && c != ' ';
}

static const char hex_upper[] = "0123456789ABCDEF";

static void put_escaped(struct buf *out, uint8_t c) {
    buf_put_byte(out, '=');
    buf_put_byte(out, hex_upper[(unsigned)c >> 4U]);
    buf_put_byte(out, hex_upper[(unsigned)c & 15U]);
}

static void q_encode_byte(bool phrase, uint8_t c, struct buf *out) {
    switch (q_class_of(phrase, c)) {
    case q_plain:
        buf_put_byte(out, (char)c);
        break;
    case q_space:
        buf_put_byte(out, '_');
        break;
    case q_escape:
        put_escaped(out, c);
        break;
    }
}

// The whole of text's payload, or SIZE_MAX when it's over max.
static size_t q_whole_len(bool phrase, str text, size_t max) {
    if (text.len > max) {
        return SIZE_MAX;
    }
    size_t len = 0;
    for (size_t i = 0; i < text.len; i++) {
        len += q_byte_len(phrase, (uint8_t)text.ptr[i]);
    }
    return len > max ? SIZE_MAX : len;
}

// How many bytes the character led by c has: its leading ones, one for ASCII and a stray
// continuation.
static size_t char_len(uint8_t c) {
    size_t ones = 0;
    for (unsigned bit = 0x80U; bit != 0 && ((unsigned)c & bit) != 0; bit >>= 1U) {
        ones++;
    }
    return ones <= 1 ? 1 : ones;
}

// As much of text as fits in budget, Q-encoded onto out, never splitting a character; *consumed
// says how much of text that was. Returns the payload's length.
static size_t write_q_payload(bool phrase, struct buf *out, str text, size_t budget, size_t *consumed) {
    size_t at = 0;
    size_t len = 0;
    for (;;) {
        size_t run = 0;
        while (at + run < text.len && q_literal(phrase, (uint8_t)text.ptr[at + run])) {
            run++;
        }
        size_t take = min_size(run, budget - len);
        if (take > 0) {
            buf_put(out, str_slice(text, at, take));
            len += take;
            at += take;
        }
        if (take < run || at == text.len) {
            break;
        }
        uint8_t c = (uint8_t)text.ptr[at];
        size_t chars = char_len(c);
        size_t cost = chars == 1 ? q_byte_len(phrase, c) : chars * 3;
        if (len + cost > budget) {
            break;
        }
        size_t n = min_size(chars, text.len - at);
        for (size_t i = 0; i < n; i++) {
            q_encode_byte(phrase, (uint8_t)text.ptr[at + i], out);
        }
        len += cost;
        at += n;
    }
    *consumed = at;
    return len;
}

static void fold_tail(struct fold *f, str tail) {
    fold_write(f, tail);
}

static void write_q_words(struct fold *f, str text, bool phrase, bool is_ascii, str tail) {
    size_t overhead = (is_ascii ? sizeof q_ascii - 1 : sizeof q_utf8 - 1) + 2;
    size_t max_payload = max_encoded_word - overhead;
    str rest = text;
    for (;;) {
        size_t lower = sat_add(overhead, rest.len);
        size_t upper = sat_add(overhead, rest.len > SIZE_MAX / 3 ? SIZE_MAX : rest.len * 3);
        size_t whole = sat_add(overhead, q_whole_len(phrase, rest, max_payload));
        size_t budget = take_word_budget(f, overhead, max_q_char_len, tail.len, lower, upper, whole);
        fold_write(f, is_ascii ? STR(q_ascii) : STR(q_utf8));
        size_t consumed = 0;
        f->column += write_q_payload(phrase, f->out, rest, budget, &consumed);
        fold_write(f, STR("?="));
        rest = str_slice(rest, consumed, rest.len);
        if (rest.len == 0) {
            fold_tail(f, tail);
            return;
        }
        fold_space(f);
    }
}

static size_t base64_encoded_len(size_t len) {
    return (len + 2) / 3 * 4;
}

static void fold_base64(struct fold *f, str bytes) {
    size_t start = f->out->len;
    tmail_base64_encode(tmail_base64_standard, bytes, f->out);
    f->column += f->out->len - start;
}

static bool is_char_boundary(str s, size_t at) {
    return at >= s.len || ((unsigned)(uint8_t)s.ptr[at] & 0xC0U) != 0x80U;
}

static void write_b_words(struct fold *f, str text, str tail) {
    size_t overhead = B_OVERHEAD;
    size_t whole = overhead + base64_encoded_len(text.len);
    if (whole <= max_encoded_word && word_fits(f, whole + tail.len)) {
        begin_word(f, whole + tail.len);
        fold_write(f, STR(b_utf8));
        fold_base64(f, text);
        fold_write(f, STR("?="));
        fold_tail(f, tail);
        return;
    }
    str rest = text;
    for (;;) {
        whole = sat_add(overhead, base64_encoded_len(rest.len));
        size_t budget = take_word_budget(f, overhead, max_b_char_len, tail.len, whole, whole, whole);
        size_t consumed = min_size(budget / 4 * 3, rest.len);
        while (consumed > 0 && !is_char_boundary(rest, consumed)) {
            consumed--;
        }
        fold_write(f, STR(b_utf8));
        fold_base64(f, str_slice(rest, 0, consumed));
        fold_write(f, STR("?="));
        rest = str_slice(rest, consumed, rest.len);
        if (rest.len == 0) {
            fold_tail(f, tail);
            return;
        }
        fold_space(f);
    }
}

// ---- which mw_encoding ------------------------------------------------------------------------------

enum mw_encoding : uint8_t {
    encoding_none,
    encoding_qp,
    encoding_base64,
};

struct encoding_type {
    enum mw_encoding mw_encoding;
    bool ascii; // quoted-printable of ASCII alone
};

// mail-builder's estimate of base64's length, for choosing.
static size_t base64_len(size_t len) {
    size_t times = len > SIZE_MAX / 4 ? SIZE_MAX : len * 4;
    return sat_add(times / 3, 3) & ~(size_t)3;
}

// A header value's mw_encoding: get_encoding_type(input, true, false).
static struct encoding_type inline_encoding_type(str input) {
    size_t escapes = 0;
    bool has_high = false;
    for (size_t i = 0; i < input.len; i++) {
        uint8_t c = (uint8_t)input.ptr[i];
        if (c >= 127) {
            has_high = true;
            escapes++;
        } else if (c == '=' || c == '\r' || c == '\t' || c == '\n' || c == '?') {
            escapes++;
        }
    }
    bool needs = has_high || input.len > 77;
    if (input.len > 0 && is_wsp(input.ptr[input.len - 1])) {
        needs = true;
        if (input.ptr[input.len - 1] == ' ') {
            escapes++;
        }
    }
    size_t qp_len = input.len + 2 * escapes;
    if (!needs) {
        return (struct encoding_type){encoding_none, false};
    }
    if (qp_len < base64_len(input.len)) {
        return (struct encoding_type){encoding_qp, !has_high};
    }
    return (struct encoding_type){encoding_base64, false};
}

// ---- quoted strings and parameters --------------------------------------------------------------

static bool needs_escape(char c) {
    return c == '\\' || c == '"' || c == '\r' || c == '\n';
}

static bool has_escape(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if (needs_escape(s.ptr[i])) {
            return true;
        }
    }
    return false;
}

struct quoted_metrics {
    size_t len;
    bool verbatim;
};

static struct quoted_metrics quoted_metrics(str s) {
    if (!has_escape(s)) {
        return (struct quoted_metrics){s.len, true};
    }
    size_t len = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        len += c == '\\' || c == '"' ? 2 : c == '\r' || c == '\n' ? 0 : 1;
    }
    return (struct quoted_metrics){len, false};
}

static void write_quoted_known(struct fold *f, str s, bool verbatim) {
    if (verbatim) {
        fold_write(f, s);
        return;
    }
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c == '\\') {
            fold_write(f, STR("\\\\"));
        } else if (c == '"') {
            fold_write(f, STR("\\\""));
        } else if (c != '\r' && c != '\n') {
            fold_byte(f, c);
        }
    }
}

static void write_quoted_words(struct fold *f, str s, size_t close) {
    size_t at = 0;
    for (;;) {
        size_t ws_end = at;
        while (ws_end < s.len && is_wsp(s.ptr[ws_end])) {
            ws_end++;
        }
        str ws = str_slice(s, at, ws_end - at);
        if (ws_end == s.len) {
            fold_write(f, ws);
            return;
        }
        size_t word_end = ws_end;
        while (word_end < s.len && !is_wsp(s.ptr[word_end])) {
            word_end++;
        }
        str word = str_slice(s, ws_end, word_end - ws_end);
        struct quoted_metrics m = quoted_metrics(word);
        size_t closing = word_end == s.len ? close + 1 : 0;
        keep_ws(f, ws, m.len + closing);
        write_quoted_known(f, word, m.verbatim);
        at = word_end;
    }
}

static void write_quoted_inner(struct fold *f, str s, size_t len, bool verbatim, size_t close) {
    if (fits(f, len - 1 + close)) {
        write_quoted_known(f, s, verbatim);
    } else {
        write_quoted_words(f, s, close);
    }
}

static void write_quoted_string(struct fold *f, str s, str tail) {
    size_t upper = s.len * 2 + 2 + tail.len;
    if (certainly_fits(f, upper)) {
        begin_atom(f, upper);
        fold_byte(f, '"');
        write_quoted_known(f, s, !has_escape(s));
        fold_byte(f, '"');
    } else {
        struct quoted_metrics m = quoted_metrics(s);
        size_t len = m.len + 2;
        begin_atom(f, len + tail.len);
        fold_byte(f, '"');
        write_quoted_inner(f, s, len, m.verbatim, tail.len);
        fold_byte(f, '"');
    }
    fold_tail(f, tail);
}

// A display name or group name: a quoted string, or encoded words when it needs them.
static void write_phrase(struct fold *f, str name, str tail) {
    struct encoding_type type = inline_encoding_type(name);
    switch (type.mw_encoding) {
    case encoding_base64:
        write_b_words(f, name, tail);
        break;
    case encoding_qp:
        write_q_words(f, name, true, type.ascii, tail);
        break;
    case encoding_none:
        write_quoted_string(f, name, tail);
        break;
    }
}

enum {
    max_parameter_atom = 75,
    min_section_payload = 12,
};

static const char extended_charset[] = "UTF-8''";

static bool attribute_char(uint8_t c) {
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '&':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '{':
    case '|':
    case '}':
    case '~':
        return true;
    default:
        return ascii_alnum(c);
    }
}

static size_t attribute_len(uint8_t c) {
    return attribute_char(c) ? 1 : 3;
}

static void put_percent(struct buf *out, uint8_t c) {
    if (attribute_char(c)) {
        buf_put_byte(out, (char)c);
    } else {
        buf_put_byte(out, '%');
        buf_put_byte(out, hex_upper[(unsigned)c >> 4U]);
        buf_put_byte(out, hex_upper[(unsigned)c & 15U]);
    }
}

static bool needs_extended_encoding(str s) {
    for (size_t i = 0; i < s.len; i++) {
        uint8_t c = (uint8_t)s.ptr[i];
        if (c < 0x20 || c >= 0x7F) {
            return true;
        }
    }
    return false;
}

static size_t decimal_digits(size_t n) {
    size_t digits = 1;
    while (n >= 10) {
        n /= 10;
        digits++;
    }
    return digits;
}

static void write_extended_parameter(struct fold *f, str key, str value, size_t reserve) {
    struct buf encoded;
    buf_init(&encoded, alloc_heap());
    size_t prefix = key.len + 2 + sizeof extended_charset - 1;
    size_t budget = sat_sub(max_parameter_atom, prefix + reserve);
    bool whole = true;
    for (size_t i = 0; i < value.len; i++) {
        uint8_t c = (uint8_t)value.ptr[i];
        if (encoded.len + attribute_len(c) > budget) {
            whole = false;
            break;
        }
        put_percent(&encoded, c);
    }
    if (whole) {
        begin_atom(f, prefix + encoded.len + reserve);
        fold_write(f, key);
        fold_write(f, STR("*="));
        fold_write(f, STR(extended_charset));
        fold_write(f, buf_str(&encoded));
        buf_drop(&encoded);
        return;
    }
    str rest = value;
    for (size_t section = 0;; section++) {
        size_t digits = decimal_digits(section);
        size_t charset = section == 0 ? sizeof extended_charset - 1 : 0;
        prefix = key.len + 3 + digits + charset;
        budget = max_size(sat_sub(max_parameter_atom, prefix + 1), min_section_payload);
        buf_clear(&encoded);
        size_t taken = 0;
        while (taken < rest.len) {
            size_t n = min_size(char_len((uint8_t)rest.ptr[taken]), rest.len - taken);
            size_t len = 0;
            for (size_t i = 0; i < n; i++) {
                len += attribute_len((uint8_t)rest.ptr[taken + i]);
            }
            if (encoded.len + len > budget && taken > 0) {
                break;
            }
            for (size_t i = 0; i < n; i++) {
                put_percent(&encoded, (uint8_t)rest.ptr[taken + i]);
            }
            taken += n;
        }
        str tail = str_slice(rest, taken, rest.len);
        if (section > 0) {
            fold_semicolon(f);
        }
        begin_atom(f, prefix + encoded.len + (tail.len == 0 ? reserve : 1));
        fold_write(f, key);
        struct buf number;
        buf_init(&number, alloc_heap());
        buf_format(&number, "*%zu*=", section);
        fold_write(f, buf_str(&number));
        buf_drop(&number);
        if (section == 0) {
            fold_write(f, STR(extended_charset));
        }
        fold_write(f, buf_str(&encoded));
        if (tail.len == 0) {
            buf_drop(&encoded);
            return;
        }
        rest = tail;
    }
}

// key="value", or key*=UTF-8''… (RFC 2231) when value isn't printable ASCII; reserve is room kept
// for what follows on the line.
static void write_parameter(struct fold *f, str key, str value, size_t reserve) {
    if (needs_extended_encoding(value)) {
        write_extended_parameter(f, key, value, reserve);
        return;
    }
    size_t fixed = key.len + 1 + reserve;
    size_t upper = fixed + value.len * 2 + 2;
    if (certainly_fits(f, upper)) {
        begin_atom(f, upper);
        fold_write(f, key);
        fold_write(f, STR("=\""));
        write_quoted_known(f, value, !has_escape(value));
    } else {
        struct quoted_metrics m = quoted_metrics(value);
        size_t len = m.len + 2;
        begin_atom(f, fixed + len);
        fold_write(f, key);
        fold_write(f, STR("=\""));
        write_quoted_inner(f, value, len, m.verbatim, reserve);
    }
    fold_byte(f, '"');
}

// ---- headers ------------------------------------------------------------------------------------

static void header_name(str name, struct buf *out) {
    buf_put(out, name);
    buf_put(out, STR(": "));
}

void tmail_mw_text(str name, str text, struct buf *out) {
    header_name(name, out);
    struct fold f = fold_new(out, name.len + 2);
    struct encoding_type type = inline_encoding_type(text);
    switch (type.mw_encoding) {
    case encoding_base64:
        write_b_words(&f, text, STR(""));
        break;
    case encoding_qp:
        write_q_words(&f, text, false, type.ascii, STR(""));
        break;
    case encoding_none:
        write_unstructured(&f, text);
        break;
    }
    fold_finish(&f);
}

void tmail_mw_raw(str name, str raw, struct buf *out) {
    header_name(name, out);
    struct fold f = fold_new(out, name.len + 2);
    write_unstructured(&f, raw);
    fold_finish(&f);
}

void tmail_mw_ids(str name, const str *ids, size_t n, struct buf *out) {
    header_name(name, out);
    if (n == 0) {
        buf_put(out, STR("\r\n"));
        return;
    }
    struct fold f = fold_new(out, name.len + 2);
    for (size_t i = 0; i < n; i++) {
        begin_atom(&f, ids[i].len + 2);
        fold_byte(&f, '<');
        fold_write(&f, ids[i]);
        fold_byte(&f, '>');
        fold_space(&f);
    }
    buf_put(out, STR("\r\n"));
}

static const char week_days[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char month_names[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

void tmail_mw_rfc822_date(int64_t date, struct buf *out) {
    int64_t days = floor_div(date, 86400);
    int64_t seconds = date - days * 86400;
    int64_t z = days + 719468;
    int64_t era = floor_div(z, 146097);
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1;
    int64_t month = mp < 10 ? mp + 3 : mp - 9;
    int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    int64_t dow = days + 4 - floor_div(days + 4, 7) * 7;
    buf_format(out, "%s, %d %s ", week_days[dow], (int)day, month_names[month - 1]);
    if (year >= 0) {
        buf_format(out, "%04lld", (long long)year);
    } else {
        // mail-builder pads the digits and the sign together to four.
        unsigned long long abs = (unsigned long long)-(year + 1) + 1;
        buf_put_byte(out, '-');
        buf_format(out, abs < 100 ? "%03llu" : "%llu", abs);
    }
    buf_format(out, " %02d:%02d:%02d +0000", (int)(seconds / 3600), (int)(seconds / 60 % 60), (int)(seconds % 60));
}

void tmail_mw_date(str name, int64_t date, struct buf *out) {
    header_name(name, out);
    tmail_mw_rfc822_date(date, out);
    buf_put(out, STR("\r\n"));
}

static void write_mailbox(struct fold *f, const struct tmail_addr *x, str tail) {
    if (x->name.len > 0) {
        write_phrase(f, buf_str(&x->name), STR(""));
        fold_space(f);
    }
    begin_atom(f, x->addr.len + 2 + tail.len);
    fold_byte(f, '<');
    fold_write(f, buf_str(&x->addr));
    fold_byte(f, '>');
    fold_tail(f, tail);
}

void tmail_mw_addresses(str name, const struct tmail_addr *addrs, size_t n, bool list, struct buf *out) {
    header_name(name, out);
    size_t column = name.len + 2;
    if (!list && n == 1 && addrs[0].name.len == 0 && column + addrs[0].addr.len + 2 <= fold_target) {
        buf_put_byte(out, '<');
        buf_put(out, buf_str(&addrs[0].addr));
        buf_put(out, STR(">\r\n"));
        return;
    }
    struct fold f = fold_new(out, column);
    for (size_t i = 0; i < n; i++) {
        bool last = i + 1 == n;
        write_mailbox(&f, &addrs[i], last ? STR("") : STR(","));
        if (!last) {
            fold_space(&f);
        }
    }
    fold_finish(&f);
}

// A content type and its parameters, from column.
static void write_content_type(str type, const str *keys, const str *values, size_t n, size_t column,
                               struct buf *out) {
    struct fold f = fold_new(out, column);
    fold_write(&f, type);
    for (size_t i = 0; i < n; i++) {
        fold_semicolon(&f);
        write_parameter(&f, keys[i], values[i], i + 1 == n ? 0 : 1);
    }
    fold_finish(&f);
}

// ---- bodies -------------------------------------------------------------------------------------

struct scan {
    size_t qp_len;
    size_t base64_len;
    bool needs_encoding;
    bool has_high;
    bool bare_line_feed;
    size_t line_start;
};

static void scan_newline(struct scan *s, str input, size_t at, bool is_body) {
    if (at + 1 - s->line_start > 77) {
        s->needs_encoding = true;
    }
    s->line_start = at + 1;
    bool after_cr = at >= 1 && input.ptr[at - 1] == '\r';
    s->bare_line_feed |= !after_cr;
    if (is_body) {
        if (!after_cr) {
            s->qp_len++;
        }
        size_t back = after_cr ? 2 : 1;
        if (at >= back && is_wsp(input.ptr[at - back])) {
            s->qp_len += 2;
            s->needs_encoding = true;
        }
    } else {
        s->qp_len += 2;
        if (!after_cr) {
            s->needs_encoding = true;
        }
    }
}

static struct scan scan_encoding(str input, bool is_body) {
    struct scan s = {
        .qp_len = input.len / 76 + input.len,
        .base64_len = base64_len(input.len),
    };
    for (size_t i = 0; i < input.len; i++) {
        uint8_t c = (uint8_t)input.ptr[i];
        if (c >= 127) {
            s.has_high = true;
            s.qp_len += 2;
        } else if (c == '=' || (!is_body && c == '\r')) {
            s.qp_len += 2;
        } else if (c == '\n') {
            scan_newline(&s, input, i, is_body);
        }
    }
    s.needs_encoding |= s.has_high;
    if (input.len > 0 && is_wsp(input.ptr[input.len - 1])) {
        s.qp_len += 2;
        s.needs_encoding = true;
    }
    if (input.len - s.line_start > 77) {
        s.needs_encoding = true;
    }
    return s;
}

static enum mw_encoding scan_choice(const struct scan *s) {
    if (!s->needs_encoding) {
        return encoding_none;
    }
    return s->qp_len < s->base64_len ? encoding_qp : encoding_base64;
}

enum {
    qp_max_content = 75,
};

static size_t qp_plain(str run, struct buf *out, size_t column) {
    while (column + run.len > qp_max_content) {
        size_t head = sat_sub(qp_max_content, column);
        buf_put(out, str_slice(run, 0, head));
        buf_put(out, STR("=\r\n"));
        column = 0;
        run = str_slice(run, head, run.len);
    }
    buf_put(out, run);
    return column + run.len;
}

static size_t qp_escape(uint8_t c, struct buf *out, size_t column) {
    if (column + 3 > qp_max_content) {
        buf_put(out, STR("=\r\n"));
        put_escaped(out, c);
        return 3;
    }
    put_escaped(out, c);
    return column + 3;
}

static size_t qp_run_with_trailing_ws(str run, struct buf *out, size_t column) {
    if (run.len > 0 && is_wsp(run.ptr[run.len - 1])) {
        column = qp_plain(str_slice(run, 0, run.len - 1), out, column);
        return qp_escape((uint8_t)run.ptr[run.len - 1], out, column);
    }
    return qp_plain(run, out, column);
}

static bool body_escape(uint8_t c) {
    return c >= 127 || c == '=';
}

static bool attachment_escape(uint8_t c) {
    return c >= 127 || c == '=' || c == '\n' || c == '\r';
}

static void qp_body(str input, struct buf *out) {
    size_t column = 0;
    str rest = input;
    for (;;) {
        size_t stop = 0;
        while (stop < rest.len && !body_escape((uint8_t)rest.ptr[stop]) && rest.ptr[stop] != '\n') {
            stop++;
        }
        if (stop == rest.len) {
            qp_run_with_trailing_ws(rest, out, column);
            return;
        }
        str run = str_slice(rest, 0, stop);
        if (rest.ptr[stop] == '\n') {
            if (run.len > 0 && run.ptr[run.len - 1] == '\r') {
                run = str_slice(run, 0, run.len - 1);
            }
            qp_run_with_trailing_ws(run, out, column);
            buf_put(out, STR("\r\n"));
            column = 0;
            rest = str_slice(rest, stop + 1, rest.len);
        } else {
            column = qp_plain(run, out, column);
            size_t end = stop;
            while (end < rest.len && body_escape((uint8_t)rest.ptr[end])) {
                column = qp_escape((uint8_t)rest.ptr[end], out, column);
                end++;
            }
            rest = str_slice(rest, end, rest.len);
        }
    }
}

static void qp_attachment(str input, struct buf *out) {
    bool trailing = input.len > 0 && is_wsp(input.ptr[input.len - 1]);
    str rest = trailing ? str_slice(input, 0, input.len - 1) : input;
    size_t column = 0;
    for (;;) {
        size_t stop = 0;
        while (stop < rest.len && !attachment_escape((uint8_t)rest.ptr[stop])) {
            stop++;
        }
        column = qp_plain(str_slice(rest, 0, stop), out, column);
        if (stop == rest.len) {
            break;
        }
        size_t end = stop;
        while (end < rest.len && attachment_escape((uint8_t)rest.ptr[end])) {
            column = qp_escape((uint8_t)rest.ptr[end], out, column);
            end++;
        }
        rest = str_slice(rest, end, rest.len);
    }
    if (trailing) {
        qp_escape((uint8_t)input.ptr[input.len - 1], out, column);
    }
}

void tmail_mw_base64_lines(str bytes, struct buf *out) {
    struct buf encoded;
    buf_init(&encoded, alloc_heap());
    tmail_base64_encode(tmail_base64_standard, bytes, &encoded);
    for (size_t at = 0; at < encoded.len; at += 76) {
        buf_put(out, str_slice(buf_str(&encoded), at, 76));
        buf_put(out, STR("\r\n"));
    }
    buf_drop(&encoded);
}

static void write_encoded_body(str input, bool is_body, struct buf *out) {
    struct scan s = scan_encoding(input, is_body);
    switch (scan_choice(&s)) {
    case encoding_base64:
        buf_put(out, STR("Content-Transfer-Encoding: base64\r\n\r\n"));
        tmail_mw_base64_lines(input, out);
        break;
    case encoding_qp:
        buf_put(out, STR("Content-Transfer-Encoding: quoted-printable\r\n\r\n"));
        if (is_body) {
            qp_body(input, out);
        } else {
            qp_attachment(input, out);
        }
        break;
    case encoding_none:
        buf_put(out, STR("Content-Transfer-Encoding: 7bit\r\n\r\n"));
        if (is_body && s.bare_line_feed) {
            for (size_t i = 0; i < input.len; i++) {
                if (input.ptr[i] == '\n' && (i == 0 || input.ptr[i - 1] != '\r')) {
                    buf_put_byte(out, '\r');
                }
                buf_put_byte(out, input.ptr[i]);
            }
        } else {
            buf_put(out, input);
        }
        break;
    }
}

void tmail_mw_leaf(const struct tmail_mw_leaf *part, struct buf *out) {
    header_name(STR("Content-Type"), out);
    if (part->text) {
        const str key = STR("charset");
        const str value = STR("utf-8");
        write_content_type(part->content_type, &key, &value, 1, 14, out);
    } else {
        write_content_type(part->content_type, nullptr, nullptr, 0, 14, out);
    }
    if (part->attachment) {
        header_name(STR("Content-Disposition"), out);
        const str key = STR("filename");
        write_content_type(STR("attachment"), &key, &part->filename, 1, 21, out);
    }
    bool is_text = part->text || str_starts_with(part->content_type, STR("text/"));
    if (is_text) {
        write_encoded_body(part->body, !part->attachment, out);
    } else {
        buf_put(out, STR("Content-Transfer-Encoding: base64\r\n\r\n"));
        tmail_mw_base64_lines(part->body, out);
    }
}

void tmail_mw_mixed(str boundary, const struct tmail_mw_leaf *parts, size_t n, struct buf *out) {
    header_name(STR("Content-Type"), out);
    const str key = STR("boundary");
    write_content_type(STR("multipart/mixed"), &key, &boundary, 1, 14, out);
    buf_put(out, STR("\r\n"));
    for (size_t i = 0; i < n; i++) {
        buf_put(out, STR("\r\n--"));
        buf_put(out, boundary);
        buf_put(out, STR("\r\n"));
        tmail_mw_leaf(&parts[i], out);
    }
    buf_put(out, STR("\r\n--"));
    buf_put(out, boundary);
    buf_put(out, STR("--\r\n"));
}
