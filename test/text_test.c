// text.rs's, utf7.rs's tests carried over, and base64 as the base64 crate reads and writes it.
#include "../src/tmail.h"

#include "check.h"

// before, the right-to-left override, after: made at run time, since a literal holding it is what
// clang-tidy's misleading-bidirectional check refuses.
static void with_rlo(struct buf *out, str before, str after) {
    buf_init(out, alloc_heap());
    buf_put(out, before);
    tmail_utf8_put(out, 0x202E);
    buf_put(out, after);
}

static bool cleaned_is(str in, str want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_clean(in, &out);
    bool same = str_eq(buf_str(&out), want);
    buf_drop(&out);
    return same;
}

static bool one_line_is(str in, size_t max, str want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_one_line(in, max, &out);
    bool same = str_eq(buf_str(&out), want);
    if (!same) {
        fprintf(stderr, "one_line: got \"%.*s\"\n", (int)out.len, out.ptr);
    }
    buf_drop(&out);
    return same;
}

static void repeat(struct buf *out, str s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        buf_put(out, s);
    }
}

static void controls_and_bidi_overrides_are_dropped_but_line_breaks_and_tabs_stay(void) {
    struct buf rlo;
    with_rlo(&rlo, STR("invoice"), STR("fdp.exe"));
    CHECK(cleaned_is(buf_str(&rlo), STR("invoicefdp.exe")));
    buf_drop(&rlo);
    // The escape character is put in at run time: no literal here writes escape codes.
    struct buf codes;
    buf_init(&codes, alloc_heap());
    buf_put(&codes, STR("a"));
    buf_put_byte(&codes, (char)27);
    buf_put(&codes, STR("[2Jb\rc\x07" "d\u009b" "e"));
    CHECK(cleaned_is(buf_str(&codes), STR("a[2Jbcde")));
    buf_drop(&codes);
    CHECK(cleaned_is(STR("one\ntwo\tthree"), STR("one\ntwo\tthree")));
    CHECK(cleaned_is(STR("עברית and العربية"), STR("עברית and العربية")));
    // Line and paragraph separators go, so a body can't break its pane.
    CHECK(cleaned_is(STR("legit\u2028spoof\u2029more"), STR("legitspoofmore")));
}

static void invisible_fillers_go_but_emoji_keep_their_joiners_and_selectors(void) {
    struct buf filler;
    buf_init(&filler, alloc_heap());
    buf_put(&filler, STR("x"));
    repeat(&filler, STR("\u3164"), 40);
    buf_put(&filler, STR("SPOOF"));
    CHECK(cleaned_is(buf_str(&filler), STR("xSPOOF")));
    buf_drop(&filler);
    CHECK(cleaned_is(STR("a\uFFA0\u00AD\u200B\uFEFF" "b"), STR("ab")));
    // A blank Braille cell and Mongolian selectors look like nothing.
    CHECK(cleaned_is(STR("a\u2800\u2800" "b\u180B" "c"), STR("abc")));
    str family = STR("👨\u200D👩\u200D👧");
    CHECK(cleaned_is(family, family));
    CHECK(cleaned_is(STR("❤️"), STR("❤️")));
    str england = STR("🏴\U000E0067\U000E0062\U000E0065\U000E006E\U000E0067\U000E007F");
    CHECK(cleaned_is(england, england));
}

static void one_line_collapses_whitespace_and_caps_the_length(void) {
    CHECK(one_line_is(STR("  Re:\r\n  lunch\t tomorrow? "), 50, STR("Re: lunch tomorrow?")));
    CHECK(one_line_is(STR("abcdef"), 4, STR("abc…")));
    struct buf rlo;
    with_rlo(&rlo, STR("a"), STR("b"));
    CHECK(one_line_is(buf_str(&rlo), 10, STR("ab")));
    buf_drop(&rlo);
    struct buf many;
    buf_init(&many, alloc_heap());
    repeat(&many, STR("x "), 10000);
    CHECK(one_line_is(buf_str(&many), 5, STR("x x …")));
    buf_clear(&many);
    repeat(&many, STR(" "), 100);
    buf_put(&many, STR("hi"));
    CHECK(one_line_is(buf_str(&many), 5, STR("hi")));
    buf_drop(&many);
}

static void halfwidth_sound_marks_take_the_column_they_are_drawn_in(void) {
    CHECK(tmail_cols(STR("ab")) == 2);
    CHECK(tmail_cols(STR("ﾞﾟ")) == 2);
    CHECK(tmail_cols(STR("ｶﾞ")) == 2);
    CHECK(tmail_cols(STR("❤️")) == 2);
    CHECK(tmail_cols(STR("a\nb\tc")) == 3);
}

static bool wrapped_is(str text, size_t width, const str *want, size_t count) {
    struct tmail_strs got = {0};
    tmail_wrap(text, width, &got);
    bool same = got.len == count;
    for (size_t i = 0; same && i < count; i++) {
        same = str_eq(got.items[i], want[i]);
    }
    if (!same) {
        fprintf(stderr, "wrap \"%.*s\" at %zu:", (int)text.len, text.ptr, width);
        for (size_t i = 0; i < got.len; i++) {
            fprintf(stderr, " [%.*s]", (int)got.items[i].len, got.items[i].ptr);
        }
        fprintf(stderr, "\n");
    }
    tmail_strs_drop(&got);
    return same;
}

static bool str_contains(str hay, str needle) {
    for (size_t at = 0; at + needle.len <= hay.len; at++) {
        if (str_eq(str_slice(hay, at, needle.len), needle)) {
            return true;
        }
    }
    return false;
}

static void wrap_breaks_at_spaces_by_columns_and_keeps_pieces_of_the_text(void) {
    CHECK(wrapped_is(STR("one two three"), 7, (str[]){STR("one two"), STR("three")}, 2));
    CHECK(wrapped_is(STR("  indented text"), 10, (str[]){STR("  indented"), STR("text")}, 2));
    CHECK(wrapped_is(STR("abcdefgh"), 3, (str[]){STR("abc"), STR("def"), STR("gh")}, 3));
    CHECK(wrapped_is(STR("a\n\nb"), 5, (str[]){STR("a"), STR(""), STR("b")}, 3));
    CHECK(wrapped_is(STR(""), 5, (str[]){STR("")}, 1));
    CHECK(wrapped_is(STR("x   "), 5, (str[]){STR("x")}, 1));
    // Marks count as the columns they take, so nothing runs past.
    struct buf marks;
    buf_init(&marks, alloc_heap());
    repeat(&marks, STR("ﾞ"), 10);
    buf_put(&marks, STR(" "));
    repeat(&marks, STR("ﾞ"), 10);
    struct tmail_strs got = {0};
    tmail_wrap(buf_str(&marks), 8, &got);
    for (size_t i = 0; i < got.len; i++) {
        CHECK(tmail_cols(got.items[i]) <= 8);
    }
    tmail_strs_drop(&got);
    buf_drop(&marks);
    str text = STR("it's the pieces themselves");
    tmail_wrap(text, 9, &got);
    for (size_t i = 0; i < got.len; i++) {
        CHECK(str_contains(text, got.items[i]));
    }
    tmail_strs_drop(&got);
}

static void first_chars_stops_on_a_character_boundary(void) {
    CHECK(str_eq(tmail_first_chars(STR("héllo"), 2), STR("hé")));
    CHECK(str_eq(tmail_first_chars(STR("hi"), 5), STR("hi")));
}

static void folder_names_decode_and_encode_both_ways(void) {
    static const struct {
        str wire;
        str text;
    } names[] = {
        {STR("INBOX"), STR("INBOX")},
        {STR("Entw&APw-rfe"), STR("Entwürfe")},
        {STR("&-"), STR("&")},
        {STR("Tom &- Jerry"), STR("Tom & Jerry")},
        {STR("&ZeVnLIqe-"), STR("日本語")},
        {STR("[Gmail]/&BB4EQgQ,BEAEMAQyBDsENQQ9BD0ESwQ1-"), STR("[Gmail]/Отправленные")},
        {STR("&2D3eAA-"), STR("😀")},
    };
    struct buf out;
    buf_init(&out, alloc_heap());
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        buf_clear(&out);
        CHECK(tmail_utf7_decode(names[i].wire, &out) && str_eq(buf_str(&out), names[i].text));
        buf_clear(&out);
        tmail_utf7_encode(names[i].text, &out);
        CHECK(str_eq(buf_str(&out), names[i].wire));
    }
    buf_drop(&out);
}

static void broken_names_are_not_decoded(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    CHECK(!tmail_utf7_decode(STR("&unclosed"), &out));
    CHECK(!tmail_utf7_decode(STR("&!!-"), &out));
    CHECK(!tmail_utf7_decode(STR("&AB-"), &out)); // bits left over
    CHECK(!tmail_utf7_decode(STR("&2D0-"), &out)); // half a surrogate pair
    CHECK(out.len == 0);
    buf_drop(&out);
}

static void base64_reads_back_what_it_writes(void) {
    static const struct {
        str bytes;
        str standard;
        str url;
    } cases[] = {
        {STR(""), STR(""), STR("")},
        {STR("f"), STR("Zg=="), STR("Zg")},
        {STR("fo"), STR("Zm8="), STR("Zm8")},
        {STR("foo"), STR("Zm9v"), STR("Zm9v")},
        {STR("foob"), STR("Zm9vYg=="), STR("Zm9vYg")},
        {STR("fooba"), STR("Zm9vYmE="), STR("Zm9vYmE")},
        {STR("foobar"), STR("Zm9vYmFy"), STR("Zm9vYmFy")},
        {STR("\xfb\xff\xbf"), STR("+/+/"), STR("-_-_")},
    };
    struct buf out;
    buf_init(&out, alloc_heap());
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        buf_clear(&out);
        tmail_base64_encode(tmail_base64_standard, cases[i].bytes, &out);
        CHECK(str_eq(buf_str(&out), cases[i].standard));
        buf_clear(&out);
        tmail_base64_encode(tmail_base64_url, cases[i].bytes, &out);
        CHECK(str_eq(buf_str(&out), cases[i].url));
        buf_clear(&out);
        CHECK(tmail_base64_decode(tmail_base64_standard, cases[i].standard, &out));
        CHECK(str_eq(buf_str(&out), cases[i].bytes));
        buf_clear(&out);
        CHECK(tmail_base64_decode(tmail_base64_url, cases[i].url, &out));
        CHECK(str_eq(buf_str(&out), cases[i].bytes));
    }
    buf_clear(&out);
    CHECK(!tmail_base64_decode(tmail_base64_standard, STR("Zg"), &out));   // no padding
    CHECK(!tmail_base64_decode(tmail_base64_standard, STR("Zh=="), &out)); // bits left over
    CHECK(!tmail_base64_decode(tmail_base64_standard, STR("Z==="), &out));
    CHECK(!tmail_base64_decode(tmail_base64_standard, STR("-_-_"), &out));
    CHECK(!tmail_base64_decode(tmail_base64_url, STR("Zg=="), &out));
    CHECK(!tmail_base64_decode(tmail_base64_url, STR("Z"), &out));
    CHECK(out.len == 0);
    buf_drop(&out);
}

int main(void) {
    size_t before = alloc_live();
    controls_and_bidi_overrides_are_dropped_but_line_breaks_and_tabs_stay();
    invisible_fillers_go_but_emoji_keep_their_joiners_and_selectors();
    one_line_collapses_whitespace_and_caps_the_length();
    halfwidth_sound_marks_take_the_column_they_are_drawn_in();
    wrap_breaks_at_spaces_by_columns_and_keeps_pieces_of_the_text();
    first_chars_stops_on_a_character_boundary();
    folder_names_decode_and_encode_both_ways();
    broken_names_are_not_decoded();
    base64_reads_back_what_it_writes();
    CHECK(alloc_live() == before);
    return check_end("text_test");
}
