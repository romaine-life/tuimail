// mail.rs's tests carried over: headers summed up, bodies laid out, attachments and file names.
#include "../src/tmail.h"

#include "check.h"

static const char simple[] = "From: \"Alice Rivera\" <alice@example.com>\r\n"
                             "To: Bob <bob@example.org>, carol@example.net\r\n"
                             "Cc: =?utf-8?q?J=C3=BCrgen?= <j@example.de>\r\n"
                             "Subject: =?utf-8?b?THVuY2ggdG9tb3Jyb3c/?=\r\n"
                             "Date: Sat, 11 Oct 2026 10:42:00 +0000\r\n"
                             "Message-ID: <abc.123@example.com>\r\n"
                             "In-Reply-To: <prev@example.org>\r\n"
                             "References: <first@example.org> <prev@example.org>\r\n"
                             "Content-Type: text/plain; charset=utf-8\r\n"
                             "\r\n"
                             "Hi Bob,\r\n"
                             "\r\n"
                             "see https://example.com/menu. Thanks!\r\n"
                             "\r\n"
                             "> Earlier: are we on?\r\n"
                             ">> Even earlier\r\n";

static bool is(str got, const char *want) {
    bool same = str_eq(got, str_from(want));
    if (!same) {
        fprintf(stderr, "got \"%.*s\", want \"%s\"\n", (int)got.len, got.ptr, want);
    }
    return same;
}

static bool line_is(const struct tmail_body *b, size_t i, const char *want) {
    if (i >= b->lines.len) {
        fprintf(stderr, "no line %zu (of %zu)\n", i, b->lines.len);
        return false;
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    tmail_body_line(b, i, &line);
    bool same = is(buf_str(&line), want);
    buf_drop(&line);
    return same;
}

static bool line_has(const struct tmail_body *b, size_t i, const char *want) {
    struct buf line;
    buf_init(&line, alloc_heap());
    if (i < b->lines.len) {
        tmail_body_line(b, i, &line);
    }
    str l = buf_str(&line);
    str w = str_from(want);
    bool found = false;
    for (size_t k = 0; k + w.len <= l.len && !found; k++) {
        found = str_eq(str_slice(l, k, w.len), w);
    }
    if (!found) {
        fprintf(stderr, "line %zu \"%.*s\" lacks \"%s\"\n", i, (int)l.len, l.ptr, want);
    }
    buf_drop(&line);
    return found;
}

static struct tmail_role role(enum tmail_role_kind kind, size_t n) {
    return (struct tmail_role){.kind = kind, .n = n};
}

// Every line's text, each ended by \n.
static void all_text(const struct tmail_body *b, struct buf *out) {
    for (size_t i = 0; i < b->lines.len; i++) {
        tmail_body_line(b, i, out);
        buf_put_byte(out, '\n');
    }
}

static bool has(str s, const char *want) {
    str w = str_from(want);
    for (size_t k = 0; k + w.len <= s.len; k++) {
        if (str_eq(str_slice(s, k, w.len), w)) {
            return true;
        }
    }
    return false;
}

static void headers_are_decoded_and_summed_up(void) {
    struct tmail_summary s;
    tmail_summarize(STR(simple), &s, alloc_heap());
    CHECK(is(buf_str(&s.subject), "Lunch tomorrow?"));
    CHECK(is(buf_str(&s.from.name), "Alice Rivera"));
    CHECK(is(buf_str(&s.from.addr), "alice@example.com"));
    CHECK(is(buf_str(&s.to), "Bob <bob@example.org>, carol@example.net"));
    CHECK(is(buf_str(&s.cc), "Jürgen <j@example.de>"));
    CHECK(is(buf_str(&s.message_id), "abc.123@example.com"));
    CHECK(is(buf_str(&s.in_reply_to), "prev@example.org"));
    CHECK(is(buf_str(&s.references), "first@example.org prev@example.org"));
    CHECK(s.date == 1791715320);
    CHECK(!s.attachments);
    tmail_summary_drop(&s);
    // Not a message: an empty summary.
    tmail_summarize(STR(""), &s, alloc_heap());
    CHECK(s.subject.len == 0 && s.date == 0);
    tmail_summary_drop(&s);
}

static void plain_text_is_wrapped_with_quotes_and_links_marked(void) {
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(simple), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 80, false, &b, alloc_heap());
    CHECK(line_is(&b, 0, "Hi Bob,"));
    CHECK(line_is(&b, 2, "see https://example.com/menu. Thanks!"));
    CHECK(b.links.len == 1 && is(buf_str(&b.links.items[0]), "https://example.com/menu"));
    bool linked = false;
    for (size_t k = 0; k < b.lines.items[2].len; k++) {
        linked |= tmail_role_eq(b.lines.items[2].items[k].role, role(tmail_role_link, 0));
    }
    CHECK(linked);
    CHECK(line_is(&b, 4, "> Earlier: are we on?"));
    CHECK(tmail_role_eq(b.lines.items[4].items[0].role, role(tmail_role_quote, 1)));
    CHECK(line_is(&b, 5, ">> Even earlier"));
    CHECK(tmail_role_eq(b.lines.items[5].items[0].role, role(tmail_role_quote, 2)));
    tmail_body_drop(&b);
    // A link that wraps stays a link, on both lines.
    tmail_render(&p, 25, false, &b, alloc_heap());
    struct buf rows;
    buf_init(&rows, alloc_heap());
    for (size_t i = 0; i < b.lines.len; i++) {
        for (size_t k = 0; k < b.lines.items[i].len; k++) {
            if (tmail_role_eq(b.lines.items[i].items[k].role, role(tmail_role_link, 0))) {
                buf_put(&rows, buf_str(&b.lines.items[i].items[k].text));
            }
        }
    }
    CHECK(is(buf_str(&rows), "https://example.com/menu"));
    buf_drop(&rows);
    tmail_body_drop(&b);
    tmail_render(&p, 20, false, &b, alloc_heap());
    for (size_t i = 0; i < b.lines.len; i++) {
        struct buf line;
        buf_init(&line, alloc_heap());
        tmail_body_line(&b, i, &line);
        CHECK(tmail_cols(buf_str(&line)) <= 20);
        buf_drop(&line);
    }
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
}

static void a_huge_line_of_links_lays_out_quickly(void) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    buf_put(&raw, STR("From: a@b.c\r\n\r\n"));
    for (int i = 0; i < 20000; i++) {
        buf_put(&raw, STR("(https://x.example/a) "));
    }
    buf_put(&raw, STR(" end\r\n"));
    struct tmail_parsed p;
    CHECK(tmail_parse(buf_str(&raw), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 80, false, &b, alloc_heap());
    CHECK(b.links.len == 1 && is(buf_str(&b.links.items[0]), "https://x.example/a"));
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
    buf_clear(&raw);
    buf_put(&raw, STR("x https://y.example/"));
    for (int i = 0; i < 400000; i++) {
        buf_put_byte(&raw, 'a');
    }
    buf_put(&raw, STR(" z"));
    size_t start = 0;
    size_t end = 0;
    CHECK(!tmail_find_url(buf_str(&raw), &start, &end)); // too long to be a link
    buf_drop(&raw);
}

static bool url_is(const char *text, const char *want) {
    str t = str_from(text);
    size_t start = 0;
    size_t end = 0;
    if (!tmail_find_url(t, &start, &end)) {
        if (want != nullptr) {
            fprintf(stderr, "no url in \"%s\"\n", text);
        }
        return want == nullptr;
    }
    return want != nullptr && is(str_slice(t, start, end - start), want);
}

static void urls_stop_at_punctuation_and_unopened_brackets(void) {
    CHECK(url_is("go to https://a.b/c.", "https://a.b/c"));
    CHECK(url_is("(see https://a.b/c)", "https://a.b/c"));
    CHECK(url_is("https://en.wikipedia.org/wiki/Rust_(language)", "https://en.wikipedia.org/wiki/Rust_(language)"));
    CHECK(url_is("<mailto:x@y.z>", "mailto:x@y.z"));
    CHECK(url_is("nohttps://x", nullptr));
    CHECK(url_is("https://", nullptr));
    CHECK(url_is("HTTPS://A.B/c", "HTTPS://A.B/c"));
    CHECK(url_is("é https://a.b", "https://a.b"));
    CHECK(url_is("éhttps://a.b", nullptr));
}

static void html_is_laid_out_as_text_with_links_and_no_pictures_fetched(void) {
    static const char raw[] =
        "From: a@b.c\r\nContent-Type: text/html\r\n\r\n"
        "<html><body><h1>Sale</h1><p>Hello <b>there</b>, <a href=\"https://shop.example/x\">click</a>"
        "<img src=\"https://tracker.example/p.gif\" alt=\"logo\"></p>"
        "<p></p><p></p><p></p><p>Bye</p></body></html>";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    CHECK(!p.has_text && p.has_html);
    struct tmail_body b;
    tmail_render(&p, 60, false, &b, alloc_heap());
    CHECK(b.from_html);
    CHECK(b.links.len == 1 && is(buf_str(&b.links.items[0]), "https://shop.example/x")); // the picture isn't one
    struct buf all;
    buf_init(&all, alloc_heap());
    all_text(&b, &all);
    CHECK(has(buf_str(&all), "Hello there"));
    CHECK(has(buf_str(&all), "click"));
    CHECK(!has(buf_str(&all), "tracker.example"));
    CHECK(!has(buf_str(&all), "\n\n\n")); // blank rows squeezed
    bool bold = false;
    bool found = false;
    for (size_t i = 0; i < b.lines.len && !found; i++) {
        for (size_t k = 0; k < b.lines.items[i].len && !found; k++) {
            if (has(buf_str(&b.lines.items[i].items[k].text), "there")) {
                found = true;
                bold = tmail_role_eq(b.lines.items[i].items[k].role, role(tmail_role_bold, 0));
            }
        }
    }
    CHECK(found && bold);
    buf_drop(&all);
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
}

static void a_link_says_what_its_text_says_unless_that_looks_like_an_address(void) {
    static const char raw[] = "From: a@b.c\r\nContent-Type: text/html\r\n\r\n"
                              "<h2><a href=\"https://r.example.com/1\">Aerial view</a></h2>"
                              "<p><a href=\"https://r.example.com/2\">Try it</a></p>"
                              "<p><a href=\"https://r.example.com/3\"><img src=\"x.png\" alt=\"Logo\"></a></p>"
                              "<p><a href=\"https://evil.example/a\">paypal.com</a></p>"
                              "<p><a href=\"https://evil.example/b\">https://paypal.com/login</a></p>"
                              "<p><a href=\"https://r.example.com/2\">Try it</a></p>";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 60, false, &b, alloc_heap());
    CHECK(b.links.len == 5);
    static const char *const said[] = {"Aerial view", "Try it", "", "", ""};
    for (size_t n = 0; n < b.links.len && n < 5; n++) {
        struct buf text;
        buf_init(&text, alloc_heap());
        tmail_body_link_text(&b, n, &text);
        CHECK(is(buf_str(&text), said[n]));
        buf_drop(&text);
    }
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
}

static bool safe_is(const char *name, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_safe_file_name(str_from(name), &out);
    bool same = is(buf_str(&out), want);
    buf_drop(&out);
    return same;
}

static bool safe_starts_attachment(const char *name) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_safe_file_name(str_from(name), &out);
    bool yes = out.len >= 10 && str_eq(str_slice(buf_str(&out), 0, 10), STR("attachment"));
    buf_drop(&out);
    return yes;
}

static void windows_device_names_never_pass(void) {
    static const char *const devices[] = {"CON .txt",    "nul .pdf",     "PRN .txt",    "COM1 .txt",
                                          "LPT1 .txt",   "COM\xc2\xb9.txt", "LPT\xc2\xb2.txt", "CONIN$.txt",
                                          "CONOUT$.txt", "CON\t.txt",    "aux"};
    for (size_t i = 0; i < sizeof devices / sizeof devices[0]; i++) {
        CHECK(safe_starts_attachment(devices[i]));
    }
    static const char *const fine[] = {"CONSOLE.txt", "COM10.txt", "nullish.pdf", "report.pdf"};
    for (size_t i = 0; i < sizeof fine / sizeof fine[0]; i++) {
        CHECK(!safe_starts_attachment(fine[i]));
    }
}

static void an_unnamed_attachment_is_saved_under_the_name_it_was_listed_by(void) {
    static const char raw[] =
        "From: a@b.c\r\nSubject: x\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n"
        "--b\r\nContent-Type: text/plain\r\n\r\nsee\r\n"
        "--b\r\nContent-Type: image/png\r\nContent-Transfer-Encoding: base64\r\n\r\nPGh0bWw+PC9odG1sPg==\r\n--b--\r\n";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    CHECK(p.attachments.len == 1 && is(buf_str(&p.attachments.items[0].name), "image.png"));
    struct buf name;
    struct buf data;
    buf_init(&name, alloc_heap());
    buf_init(&data, alloc_heap());
    CHECK(tmail_attachment(STR(raw), 0, &name, &data));
    CHECK(is(buf_str(&name), "image.png"));
    CHECK(!tmail_attachment(STR(raw), 1, &name, &data));
    buf_drop(&data);
    buf_drop(&name);
    tmail_parsed_drop(&p);
}

static void plain_is_preferred_only_when_asked(void) {
    static const char raw[] = "From: a@b.c\r\nContent-Type: multipart/alternative; boundary=x\r\n\r\n"
                              "--x\r\nContent-Type: text/plain\r\n\r\nplain version\r\n"
                              "--x\r\nContent-Type: text/html\r\n\r\n<p>html version</p>\r\n--x--\r\n";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 60, false, &b, alloc_heap());
    CHECK(line_has(&b, 0, "html version"));
    tmail_body_drop(&b);
    tmail_render(&p, 60, true, &b, alloc_heap());
    CHECK(line_has(&b, 0, "plain version"));
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
}

static void attachments_are_listed_with_safe_names(void) {
    static const char raw[] =
        "From: a@b.c\r\nSubject: files\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n"
        "--b\r\nContent-Type: text/plain\r\n\r\nsee attached\r\n"
        "--b\r\nContent-Type: application/pdf; name=\"../../etc/invoice\xe2\x80\xae"
        "fdp.exe\"\r\n"
        "Content-Disposition: attachment\r\nContent-Transfer-Encoding: base64\r\n\r\naGVsbG8=\r\n--b--\r\n";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    CHECK(p.summary.attachments);
    CHECK(p.attachments.len == 1);
    if (p.attachments.len == 1) {
        const struct tmail_attachment *a = &p.attachments.items[0];
        CHECK(is(buf_str(&a->name), "invoicefdp.exe"));
        CHECK(is(buf_str(&a->mime), "application/pdf"));
        CHECK(a->size == 5);
    }
    struct buf name;
    struct buf data;
    buf_init(&name, alloc_heap());
    buf_init(&data, alloc_heap());
    CHECK(tmail_attachment(STR(raw), 0, &name, &data));
    CHECK(is(buf_str(&name), "invoicefdp.exe"));
    CHECK(is(buf_str(&data), "hello"));
    buf_drop(&data);
    buf_drop(&name);
    tmail_parsed_drop(&p);
}

static void file_names_cannot_escape_or_pose(void) {
    CHECK(safe_is("../../.bashrc", "bashrc"));
    CHECK(safe_is("C:\\Windows\\evil.dll", "evil.dll"));
    CHECK(safe_is("a:b*c?.txt", "a_b_c_.txt"));
    CHECK(safe_is("CON.txt", "attachment CON.txt"));
    CHECK(safe_is("...", "attachment"));
    CHECK(safe_is("x\r\ny.txt", "x y.txt"));
    struct buf name;
    buf_init(&name, alloc_heap());
    for (int i = 0; i < 300; i++) {
        buf_put_byte(&name, 'a');
    }
    buf_put(&name, STR(".pdf"));
    struct buf safe;
    buf_init(&safe, alloc_heap());
    tmail_safe_file_name(buf_str(&name), &safe);
    CHECK(safe.len == 120);
    CHECK(str_eq(str_slice(buf_str(&safe), 116, 4), STR(".pdf")));
    buf_drop(&safe);
    buf_drop(&name);
}

static void flowed_text_is_joined_back(void) {
    static const char raw[] = "From: a@b.c\r\nContent-Type: text/plain; format=flowed\r\n\r\n"
                              "This is a long \r\nline that was \r\nsplit.\r\n>quoted \r\n>more\r\n-- \r\nsig\r\n";
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    CHECK(p.flowed);
    struct tmail_body b;
    tmail_render(&p, 80, false, &b, alloc_heap());
    CHECK(line_is(&b, 0, "This is a long line that was split."));
    CHECK(line_is(&b, 1, "> quoted more"));
    CHECK(line_is(&b, 2, "--")); // the signature line, not joined
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
}

static void replies_quote_every_line(void) {
    struct buf q;
    buf_init(&q, alloc_heap());
    tmail_quote(STR("a\n\n> b\n"), &q);
    CHECK(is(buf_str(&q), "> a\n> \n>> b\n"));
    buf_drop(&q);
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(simple), &p, alloc_heap()));
    struct buf text;
    buf_init(&text, alloc_heap());
    tmail_plain_text(&p, &text);
    CHECK(text.len >= 7 && str_eq(str_slice(buf_str(&text), 0, 7), STR("Hi Bob,")));
    buf_drop(&text);
    tmail_parsed_drop(&p);
}

// text with each ~ the escape character and each ^ BEL: made at run time, since only ix/tui writes
// escape codes as literals.
static void with_controls(const char *text, struct buf *out) {
    for (const char *c = text; *c != 0; c = &c[1]) {
        if (*c == '~') {
            buf_put_byte(out, (char)27); // the escape character
        } else if (*c == '^') {
            buf_put_byte(out, '\a');
        } else {
            buf_put_byte(out, *c);
        }
    }
}

static bool has_byte(str s, char c) {
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == c) {
            return true;
        }
    }
    return false;
}

static void control_characters_in_a_body_never_reach_the_screen(void) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    with_controls("From: a@b.c\r\nSubject: x~[2Jy\r\n\r\nline~]52;c;ZXZpbA==^ end\r\n", &raw);
    struct tmail_parsed p;
    CHECK(tmail_parse(buf_str(&raw), &p, alloc_heap()));
    CHECK(!has_byte(buf_str(&p.summary.subject), (char)0x1b));
    struct tmail_body b;
    tmail_render(&p, 80, false, &b, alloc_heap());
    struct buf all;
    buf_init(&all, alloc_heap());
    all_text(&b, &all);
    CHECK(!has_byte(buf_str(&all), (char)0x1b) && !has_byte(buf_str(&all), (char)0x07));
    CHECK(has(buf_str(&all), "line"));
    buf_drop(&all);
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
    buf_drop(&raw);
}

static void deep_html(size_t quotes, const char *open, size_t depth, const char *close, struct buf *raw) {
    buf_put(raw, STR("From: a@b.c\r\nContent-Type: text/html\r\n\r\n"));
    for (size_t i = 0; i < quotes; i++) {
        buf_put(raw, STR("<blockquote>"));
    }
    for (size_t i = 0; i < depth; i++) {
        buf_put(raw, str_from(open));
    }
    buf_put_byte(raw, 'x');
    for (size_t i = 0; close != nullptr && i < depth; i++) {
        buf_put(raw, str_from(close));
    }
}

static bool too_deep_repeated(const char *before, const char *piece, size_t times, const char *after) {
    struct buf html;
    buf_init(&html, alloc_heap());
    buf_put(&html, str_from(before));
    for (size_t i = 0; i < times; i++) {
        buf_put(&html, str_from(piece));
    }
    buf_put(&html, str_from(after));
    bool deep = tmail_too_deep(buf_str(&html));
    buf_drop(&html);
    return deep;
}

static void deeply_nested_html_does_not_crash(void) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    deep_html(0, "<div>", 20000, "</div>", &raw);
    struct tmail_parsed p;
    CHECK(tmail_parse(buf_str(&raw), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 80, false, &b, alloc_heap());
    CHECK(b.lines.len > 0);
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
    buf_drop(&raw);
}

static void the_deepest_html_allowed_is_laid_out(void) {
    size_t quotes = 200;
    size_t depth = (TMAIL_MAX_HTML - quotes * 12 - 1) / 3;
    struct buf raw;
    buf_init(&raw, alloc_heap());
    deep_html(quotes, "<b>", depth, nullptr, &raw);
    struct tmail_parsed p;
    CHECK(tmail_parse(buf_str(&raw), &p, alloc_heap()));
    struct tmail_body b;
    tmail_render(&p, 400, false, &b, alloc_heap());
    CHECK(b.lines.len > 0);
    struct buf plain;
    buf_init(&plain, alloc_heap());
    tmail_plain_text(&p, &plain);
    CHECK(has(buf_str(&plain), "x"));
    buf_drop(&plain);
    tmail_body_drop(&b);
    tmail_parsed_drop(&p);
    buf_drop(&raw);
    // Ordinary depth is still laid out as HTML.
    CHECK(!too_deep_repeated("", "<div><p>", 1000, "x"));
    CHECK(too_deep_repeated("", "<div>", TMAIL_MAX_HTML_DEPTH + 1, ""));
    CHECK(!too_deep_repeated("", "<div></div>", (size_t)TMAIL_MAX_HTML_DEPTH * 2, ""));
    // Closing tags that close nothing don't make it shallower, nor do ones written to look closed.
    CHECK(too_deep_repeated("", "<div></x>", TMAIL_MAX_HTML_DEPTH + 1, ""));
    CHECK(too_deep_repeated("", "<div/>", TMAIL_MAX_HTML_DEPTH + 1, ""));
    CHECK(!too_deep_repeated("<svg>", "<path/>", (size_t)TMAIL_MAX_HTML_DEPTH * 2, "</svg>"));
    // A closing tag closes what's open inside its element too.
    CHECK(!too_deep_repeated("", "<div><span><b></div>", TMAIL_MAX_HTML_DEPTH, ""));
    // Names are compared without case.
    CHECK(!too_deep_repeated("", "<DIV></div>", (size_t)TMAIL_MAX_HTML_DEPTH * 2, ""));
    // Tags with no end cost no more than their length.
    (void)too_deep_repeated("", "<a", 200000, "");
}

static void sizes_and_dates_read_naturally(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_size_said(512, &out);
    CHECK(is(buf_str(&out), "512 B"));
    buf_clear(&out);
    tmail_size_said(12345, &out);
    CHECK(is(buf_str(&out), "12 KB"));
    buf_clear(&out);
    tmail_size_said(3400000, &out);
    CHECK(is(buf_str(&out), "3.4 MB"));
    int64_t now = 1791715320;
    buf_clear(&out);
    tmail_short_date(0, now, &out);
    CHECK(out.len == 0);
    tmail_short_date(now - (int64_t)400 * 86400, now, &out);
    CHECK(has(buf_str(&out), "-"));
    buf_clear(&out);
    tmail_long_date(now, &out);
    CHECK(has(buf_str(&out), "2026"));
    buf_drop(&out);
}

static void unsubscribing_is_read_from_the_head(void) {
    static const char raw[] = "From: list@x.y\r\n"
                              "List-Unsubscribe: <mailto:u@x.y?subject=unsubscribe>, <https://x.y/u?a=1>\r\n"
                              "List-Unsubscribe-Post:  List-Unsubscribe=One-Click \r\n"
                              "\r\n"
                              "List-Unsubscribe: <https://body.example/no>\r\n";
    struct tmail_unsubscribe u;
    tmail_unsubscribe_of(STR(raw), &u, alloc_heap());
    CHECK(u.has_https && is(buf_str(&u.https), "https://x.y/u?a=1"));
    CHECK(u.has_mailto && is(buf_str(&u.mailto), "mailto:u@x.y?subject=unsubscribe"));
    CHECK(u.one_click);
    tmail_unsubscribe_drop(&u);
    struct tmail_parsed p;
    CHECK(tmail_parse(STR(raw), &p, alloc_heap()));
    CHECK(p.has_unsubscribe && is(buf_str(&p.unsubscribe), "mailto:u@x.y?subject=unsubscribe"));
    tmail_parsed_drop(&p);
    tmail_unsubscribe_of(STR("From: a@b.c\r\nList-Unsubscribe: <http://x.y/u>\r\n\r\n"), &u, alloc_heap());
    CHECK(!u.has_https && !u.has_mailto && !u.one_click);
    tmail_unsubscribe_drop(&u);
}

static void names_that_read_as_addresses_are_quoted(void) {
    struct tmail_addr x;
    buf_init(&x.name, alloc_heap());
    buf_init(&x.addr, alloc_heap());
    struct buf out;
    buf_init(&out, alloc_heap());
    buf_put(&x.name, STR("Doe, \"J\""));
    buf_put(&x.addr, STR("john@x.y"));
    tmail_addr_display(&x, &out);
    CHECK(is(buf_str(&out), "\"Doe, \\\"J\\\"\" <john@x.y>"));
    buf_clear(&out);
    buf_clear(&x.name);
    buf_put(&x.name, STR("Bob \xef\xbc\xa0 home")); // a fullwidth @
    tmail_addr_display(&x, &out);
    CHECK(is(buf_str(&out), "\"Bob \xef\xbc\xa0 home\" <john@x.y>"));
    buf_clear(&out);
    buf_clear(&x.name);
    buf_clear(&x.addr);
    buf_put(&x.addr, STR("a\"b@x.y"));
    tmail_addr_display(&x, &out);
    CHECK(is(buf_str(&out), "<a\"b@x.y>"));
    CHECK(is(tmail_addr_short(&x), "a\"b@x.y"));
    buf_drop(&out);
    buf_drop(&x.name);
    buf_drop(&x.addr);
    CHECK(tmail_valid_id(STR("a.b@c")));
    CHECK(!tmail_valid_id(STR("a b@c")) && !tmail_valid_id(STR("")) && !tmail_valid_id(STR("<a@b>")));
}

int main(void) {
    headers_are_decoded_and_summed_up();
    plain_text_is_wrapped_with_quotes_and_links_marked();
    a_huge_line_of_links_lays_out_quickly();
    urls_stop_at_punctuation_and_unopened_brackets();
    html_is_laid_out_as_text_with_links_and_no_pictures_fetched();
    a_link_says_what_its_text_says_unless_that_looks_like_an_address();
    windows_device_names_never_pass();
    an_unnamed_attachment_is_saved_under_the_name_it_was_listed_by();
    plain_is_preferred_only_when_asked();
    attachments_are_listed_with_safe_names();
    file_names_cannot_escape_or_pose();
    flowed_text_is_joined_back();
    replies_quote_every_line();
    control_characters_in_a_body_never_reach_the_screen();
    deeply_nested_html_does_not_crash();
    the_deepest_html_allowed_is_laid_out();
    sizes_and_dates_read_naturally();
    unsubscribing_is_read_from_the_head();
    names_that_read_as_addresses_are_quoted();
    return check_end("mail_test");
}
