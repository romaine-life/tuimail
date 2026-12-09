// tags.rs's tests carried over.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"

// before, the right-to-left override, after: made at run time, since a literal holding it is what
// clang-tidy's misleading-bidirectional check refuses.
static void with_rlo(struct buf *out, str before, str after) {
    buf_init(out, alloc_heap());
    buf_put(out, before);
    tmail_utf8_put(out, 0x202E);
    buf_put(out, after);
}

static bool normalized_is(str typed, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    bool ok = tmail_tag_normalize(typed, &out);
    bool same = want == nullptr ? !ok : ok && str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "normalize \"%.*s\": %s \"%.*s\"\n", (int)typed.len, typed.ptr, ok ? "got" : "refused",
                (int)out.len, out.ptr);
    }
    buf_drop(&out);
    return same;
}

static bool from_keyword_is(str keyword, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    bool ok = tmail_tag_from_keyword(keyword, &out);
    bool same = want == nullptr ? !ok : ok && str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "from_keyword \"%.*s\": %s \"%.*s\"\n", (int)keyword.len, keyword.ptr, ok ? "got" : "refused",
                (int)out.len, out.ptr);
    }
    buf_drop(&out);
    return same;
}

static bool bufs_are(const struct tmail_bufs *list, const str *want, size_t count) {
    bool same = list->len == count;
    for (size_t i = 0; same && i < count; i++) {
        same = str_eq(buf_str(&list->items[i]), want[i]);
    }
    return same;
}

static void typed_tags_are_made_one_spelling_or_refused(void) {
    CHECK(normalized_is(STR("Work"), "work"));
    CHECK(normalized_is(STR("  to read "), "to-read"));
    CHECK(normalized_is(STR("Công_việc"), "công_việc"));
    CHECK(normalized_is(STR("v1.2"), "v1.2"));
    CHECK(normalized_is(STR(""), nullptr));
    CHECK(normalized_is(STR("a b(c)"), nullptr));
    CHECK(normalized_is(STR("$label1"), nullptr));
    CHECK(normalized_is(STR("Junk"), nullptr));
    CHECK(normalized_is(STR("tab\there"), "tab-here"));
    struct buf rlo;
    with_rlo(&rlo, STR("new"), STR("line"));
    CHECK(normalized_is(buf_str(&rlo), nullptr));
    buf_drop(&rlo);
    char xs[TMAIL_MAX_TAG + 2] = {0};
    for (size_t i = 0; i < TMAIL_MAX_TAG; i++) {
        xs[i] = 'x';
    }
    CHECK(normalized_is(str_from(xs), xs));
    xs[TMAIL_MAX_TAG] = 'x';
    CHECK(normalized_is(str_from(xs), nullptr)); // too long
}

static void tags_and_keywords_go_both_ways_as_thunderbird_spells_them(void) {
    static const struct {
        str tag;
        str keyword;
    } pairs[] = {
        {STR("work"), STR("$label2")},
        {STR("receipts"), STR("receipts")},
        {STR("công_việc"), STR("c&APQ-ng_vi&Hsc-c")},
    };
    struct buf out;
    buf_init(&out, alloc_heap());
    for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
        buf_clear(&out);
        CHECK(tmail_tag_keyword(pairs[i].tag, &out) && str_eq(buf_str(&out), pairs[i].keyword));
        buf_clear(&out);
        CHECK(tmail_tag_from_keyword(pairs[i].keyword, &out) && str_eq(buf_str(&out), pairs[i].tag));
    }
    buf_drop(&out);
    struct tmail_bufs all = {0};
    tmail_tag_keywords(STR("work"), &all);
    CHECK(bufs_are(&all, (str[]){STR("$label2"), STR("work")}, 2));
    tmail_tag_keywords(STR("receipts"), &all);
    CHECK(bufs_are(&all, (str[]){STR("receipts")}, 1));
    tmail_bufs_drop(&all);
}

static void keywords_that_arent_tags_are_not_shown(void) {
    static const str keywords[] = {
        STR("$Junk"),   STR("$NotJunk"),  STR("NonJunk"), STR("junk"), STR("$Forwarded"),
        STR("$MDNSent"), STR("\\Seen"),   STR("\\seen"),  STR("has space"), STR("two/parts"),
        STR("&Jjo-"),   STR(""),
        // É, shown as é but written back as another keyword: it could never be taken off.
        STR("&AMk-"),
        // "work" and a Hangul filler: looks like work.
        STR("work&MWQ-"),
    };
    for (size_t i = 0; i < sizeof keywords / sizeof keywords[0]; i++) {
        CHECK(from_keyword_is(keywords[i], nullptr));
    }
    CHECK(normalized_is(STR("work\u3164"), nullptr));
    CHECK(from_keyword_is(STR("&AOk-"), "é"));
    CHECK(from_keyword_is(STR("$LABEL1"), "important"));
    // Set with capitals by another program: shown, in lower case.
    CHECK(from_keyword_is(STR("Work"), "work"));
}

static void a_message_shows_its_tags_sorted_once_and_not_too_many(void) {
    char names[50][4];
    str keywords[54] = {STR("work"), STR("$label2"), STR("$Junk"), STR("alpha")};
    for (size_t i = 0; i < 50; i++) {
        snprintf(names[i], sizeof names[i], "t%02zu", i);
        keywords[4 + i] = str_from(names[i]);
    }
    struct tmail_bufs tags = {0};
    tmail_tags_from_keywords(keywords, 54, &tags);
    CHECK(tags.len == TMAIL_MAX_TAGS);
    CHECK(str_eq(buf_str(&tags.items[0]), STR("alpha")));
    CHECK(str_eq(buf_str(&tags.items[1]), STR("t00")));
    for (size_t i = 0; i < tags.len; i++) {
        CHECK(!str_eq(buf_str(&tags.items[i]), STR("work"))); // past the cap
    }
    tmail_tags_from_keywords((str[]){STR("work"), STR("$label2")}, 2, &tags);
    CHECK(bufs_are(&tags, (str[]){STR("work")}, 1));
    tmail_bufs_drop(&tags);
}

static void stored_tags_are_checked_again(void) {
    struct tmail_bufs tags = {0};
    tmail_bufs_push(&tags, STR("a"), alloc_heap());
    tmail_bufs_push(&tags, STR("b"), alloc_heap());
    struct buf stored;
    buf_init(&stored, alloc_heap());
    tmail_tags_to_stored(&tags, &stored);
    struct tmail_bufs back = {0};
    tmail_tags_from_stored(buf_str(&stored), &back);
    CHECK(bufs_are(&back, (str[]){STR("a"), STR("b")}, 2));
    // The escape character is put in at run time: no literal here writes escape codes.
    struct buf words;
    buf_init(&words, alloc_heap());
    buf_put(&words, STR("b a a Bad $x "));
    buf_put_byte(&words, (char)27);
    buf_put(&words, STR("[31m ok"));
    tmail_tags_from_stored(buf_str(&words), &back);
    buf_drop(&words);
    CHECK(bufs_are(&back, (str[]){STR("a"), STR("b"), STR("ok")}, 3));
    tmail_tags_from_stored(STR(""), &back);
    CHECK(back.len == 0);
    tmail_bufs_drop(&back);
    buf_drop(&stored);
    tmail_bufs_drop(&tags);
}

static void only_atoms_go_in_commands(void) {
    CHECK(tmail_is_atom(STR("$label1")));
    CHECK(tmail_is_atom(STR("c&AfQ-ng")));
    static const str bad[] = {STR(""),   STR("a b"), STR("a)"), STR("a*"),     STR("a\""),
                              STR("a\\"), STR("a]"), STR("é"),  STR("a\r\n")};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!tmail_is_atom(bad[i]));
    }
}

static bool searched_is(str word, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    bool ok = tmail_tag_searched(word, &out);
    bool same = want == nullptr ? !ok : ok && str_eq(buf_str(&out), str_from(want));
    buf_drop(&out);
    return same;
}

static void a_search_word_can_ask_for_a_tag(void) {
    CHECK(searched_is(STR("tag:Work"), "work"));
    CHECK(searched_is(STR("TAG:work"), "work"));
    CHECK(searched_is(STR("tag:"), nullptr));
    CHECK(searched_is(STR("tags"), nullptr));
    CHECK(searched_is(STR("work"), nullptr));
    CHECK(searched_is(STR("tàg:x"), nullptr));
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    size_t before = alloc_live();
    typed_tags_are_made_one_spelling_or_refused();
    tags_and_keywords_go_both_ways_as_thunderbird_spells_them();
    keywords_that_arent_tags_are_not_shown();
    a_message_shows_its_tags_sorted_once_and_not_too_many();
    stored_tags_are_checked_again();
    only_atoms_go_in_commands();
    a_search_word_can_ask_for_a_tag();
    CHECK(alloc_live() == before);
    return check_end("tags_test");
}
