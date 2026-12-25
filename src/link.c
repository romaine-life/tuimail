// Links in mail, for saying where they go and for writing to a mailto: address (app.rs's
// link_host, ascii_label, percent_decoded and mailto_draft). Everything here is the sender's.
#include "tmail.h"

#include "uniseg.h"

// Two characters as a byte, as Rust's u8::from_str_radix(h, 16) reads them (a leading '+' is
// allowed, so "+A" is 10), or -1.
static int link_hex_byte(char a, char b) {
    if (a == '+') {
        return hex_digit_value(b);
    }
    int hi = hex_digit_value(a), lo = hex_digit_value(b);
    return hi < 0 || lo < 0 ? -1 : hi * 16 + lo;
}

void tmail_percent_decoded(str s, struct buf *out) {
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    for (size_t i = 0; i < s.len;) {
        int byte = s.ptr[i] == '%' && i + 2 < s.len ? link_hex_byte(s.ptr[i + 1], s.ptr[i + 2]) : -1;
        if (byte >= 0) {
            buf_put_byte(&bytes, (char)byte);
            i += 3;
        } else {
            buf_put_byte(&bytes, s.ptr[i]);
            i++;
        }
    }
    utf8_lossy(out, buf_str(&bytes), utf8_lossy_rust);
    buf_drop(&bytes);
}

bool tmail_gmail_page(const struct tmail_account *account, str message_id, struct buf *out) {
    str id = tmail_trim(message_id);
    if (id.len == 0 || tmail_oauth_provider_for(account) != tmail_provider_google) {
        return false;
    }
    // In Trash and Junk too, which its search leaves out by itself.
    buf_put(out, STR("https://mail.google.com/mail/u/?authuser="));
    tmail_oauth_encode(tmail_account_username(account), out);
    buf_put(out, STR("#search/in%3Aanywhere+rfc822msgid%3A"));
    tmail_oauth_encode(id, out);
    return true;
}

static bool link_is_ascii(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if ((unsigned char)s.ptr[i] >= 0x80) {
            return false;
        }
    }
    return true;
}

static size_t link_char_count(str s) {
    size_t n = 0;
    for (size_t at = 0; at < s.len; n++) {
        (void)utf8_next(s, &at);
    }
    return n;
}

enum : uint32_t {
    punycode_base = 36,
    punycode_t_min = 1,
    punycode_t_max = 26,
    // The longest label DNS allows.
    link_max_label = 63,
};

static char punycode_digit(uint32_t d) {
    return (char)(d < 26 ? 'a' + d : '0' + (d - 26));
}

static uint32_t punycode_adapt(uint32_t delta, uint32_t points, bool first) {
    delta /= first ? 700 : 2;
    delta += delta / points;
    uint32_t k = 0;
    while (delta > ((punycode_base - punycode_t_min) * punycode_t_max) / 2) {
        delta /= punycode_base - punycode_t_min;
        k += punycode_base;
    }
    return k + (punycode_base - punycode_t_min + 1) * delta / (delta + 38);
}

// label with its letters outside ASCII as '?', appended.
static void link_unreadable(str label, struct buf *out) {
    for (size_t at = 0; at < label.len;) {
        uint32_t c = utf8_next(label, &at);
        buf_put_byte(out, c < 0x80 ? (char)c : '?');
    }
}

// A host's label as DNS has it, appended: punycode for one with letters outside ASCII (RFC 3492).
// Longer than DNS allows, its other letters are '?'.
static void link_ascii_label(str label, struct buf *out) {
    if (link_is_ascii(label)) {
        buf_put(out, label);
        return;
    }
    uint32_t points[link_max_label];
    size_t count = 0;
    for (size_t at = 0; at < label.len; count++) {
        uint32_t c = utf8_next(label, &at);
        if (count == link_max_label) {
            link_unreadable(label, out);
            return;
        }
        points[count] = c;
    }
    buf_put(out, STR("xn--"));
    uint32_t basic = 0;
    for (size_t i = 0; i < count; i++) {
        if (points[i] < 0x80) {
            buf_put_byte(out, (char)points[i]);
            basic++;
        }
    }
    if (basic > 0) {
        buf_put_byte(out, '-');
    }
    uint32_t n = 128, delta = 0, bias = 72, done = basic;
    while (done < count) {
        uint32_t m = UINT32_MAX;
        for (size_t i = 0; i < count; i++) {
            if (points[i] >= n && points[i] < m) {
                m = points[i];
            }
        }
        delta += (m - n) * (done + 1);
        n = m;
        for (size_t i = 0; i < count; i++) {
            if (points[i] < n) {
                delta++;
            } else if (points[i] == n) {
                uint32_t q = delta;
                for (uint32_t k = punycode_base;; k += punycode_base) {
                    uint32_t t = k <= bias ? punycode_t_min : k - bias;
                    t = t < punycode_t_min ? punycode_t_min : t > punycode_t_max ? punycode_t_max : t;
                    if (q < t) {
                        break;
                    }
                    buf_put_byte(out, punycode_digit(t + (q - t) % (punycode_base - t)));
                    q = (q - t) / (punycode_base - t);
                }
                buf_put_byte(out, punycode_digit(q));
                bias = punycode_adapt(delta, done + 1, done == basic);
                delta = 0;
                done++;
            }
        }
        delta++;
        n++;
    }
}

// The length of the label separator at s[i] ('.', '。', '．' or '｡'), or 0.
static size_t link_dot_at(str s, size_t i) {
    static const str dots[] = {STR("."), STR("\xe3\x80\x82"), STR("\xef\xbc\x8e"), STR("\xef\xbd\xa1")};
    for (size_t k = 0; k < sizeof dots / sizeof dots[0]; k++) {
        if (str_starts_with(str_slice(s, i, s.len - i), dots[k])) {
            return dots[k].len;
        }
    }
    return 0;
}

void tmail_link_host(str url, struct buf *out) {
    struct allocator *h = alloc_heap();
    // As browsers read it (the URL Standard): tabs and line breaks dropped, any '/' and '\' after
    // the scheme skipped, the host ended at '\' as at '/'.
    struct buf kept;
    buf_init(&kept, h);
    for (size_t i = 0; i < url.len; i++) {
        if (url.ptr[i] != '\t' && url.ptr[i] != '\n' && url.ptr[i] != '\r') {
            buf_put_byte(&kept, url.ptr[i]);
        }
    }
    str rest = buf_str(&kept);
    size_t colon = str_find(rest, STR(":"));
    if (colon < rest.len) {
        rest = str_slice(rest, colon + 1, rest.len - colon - 1);
    }
    size_t start = 0;
    while (start < rest.len && (rest.ptr[start] == '/' || rest.ptr[start] == '\\')) {
        start++;
    }
    size_t end = start;
    while (end < rest.len && rest.ptr[end] != '/' && rest.ptr[end] != '\\' && rest.ptr[end] != '?' &&
           rest.ptr[end] != '#') {
        end++;
    }
    // Then %XX decoded and letters mapped as IDNA maps them (NFKC, lower case): %2E, '․' and '﹒'
    // are all a dot to the browser, so here.
    struct buf decoded, line, normal, host;
    buf_init(&decoded, h);
    buf_init(&line, h);
    buf_init(&normal, h);
    buf_init(&host, h);
    tmail_percent_decoded(str_slice(rest, start, end - start), &decoded);
    str d = buf_str(&decoded);
    size_t at = d.len;
    while (at > 0 && d.ptr[at - 1] != '@') {
        at--;
    }
    d = str_slice(d, at, d.len - at);
    tmail_one_line(d, d.len, &line);
    uniseg_normalize(&normal, buf_str(&line), UNISEG_NFKC);
    uniseg_lowercase(&host, buf_str(&normal));
    // Letters from other alphabets are shown as the browser sends them (punycode, xn--): аpple.com
    // with a Cyrillic а isn't apple.com.
    str shown = buf_str(&host);
    struct buf labels;
    buf_init(&labels, h);
    if (!link_is_ascii(shown)) {
        size_t from = 0;
        bool first = true;
        for (size_t i = 0;; i++) {
            size_t dot = i < shown.len ? link_dot_at(shown, i) : 0;
            if (i == shown.len || dot > 0) {
                if (!first) {
                    buf_put_byte(&labels, '.');
                }
                first = false;
                link_ascii_label(str_slice(shown, from, i - from), &labels);
                if (i == shown.len) {
                    break;
                }
                from = i + dot;
                i += dot - 1;
            }
        }
        shown = buf_str(&labels);
    }
    // A long host keeps its end: the site it belongs to is there.
    size_t count = link_char_count(shown);
    if (count <= 80) {
        buf_put(out, shown);
    } else {
        size_t skip = 0;
        for (size_t n = 0; n < count - 79; n++) {
            (void)utf8_next(shown, &skip);
        }
        buf_put(out, STR("…"));
        buf_put(out, str_slice(shown, skip, shown.len - skip));
    }
    buf_drop(&labels);
    buf_drop(&host);
    buf_drop(&normal);
    buf_drop(&line);
    buf_drop(&decoded);
    buf_drop(&kept);
}

static bool link_eq_ascii_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        char x = a.ptr[i], y = b.ptr[i];
        x = (char)(x >= 'A' && x <= 'Z' ? x + ('a' - 'A') : x);
        y = (char)(y >= 'A' && y <= 'Z' ? y + ('a' - 'A') : y);
        if (x != y) {
            return false;
        }
    }
    return true;
}

bool tmail_mailto_draft(str link, struct tmail_draft *out, struct allocator *a) {
    if (link.len < 7 || !link_eq_ascii_case(str_slice(link, 0, 7), STR("mailto:"))) {
        return false;
    }
    str rest = str_slice(link, 7, link.len - 7);
    size_t q = str_find(rest, STR("?"));
    str to = str_slice(rest, 0, q);
    str query = q < rest.len ? str_slice(rest, q + 1, rest.len - q - 1) : STR("");
    tmail_draft_init(out, a);
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    for (size_t from = 0; from <= query.len;) {
        size_t amp = from + str_find(str_slice(query, from, query.len - from), STR("&"));
        str pair = str_slice(query, from, amp - from);
        size_t eq = str_find(pair, STR("="));
        if (eq < pair.len && link_eq_ascii_case(str_slice(pair, 0, eq), STR("subject"))) {
            tmail_percent_decoded(str_slice(pair, eq + 1, pair.len - eq - 1), &decoded);
            tmail_one_line(buf_str(&decoded), TMAIL_MAX_SUBJECT, &out->subject);
            break;
        }
        from = amp + 1;
    }
    buf_clear(&decoded);
    tmail_percent_decoded(to, &decoded);
    tmail_one_line(buf_str(&decoded), 1000, &out->to);
    buf_drop(&decoded);
    return true;
}
