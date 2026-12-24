// A birth's mail comes into tuimail's database whole: made-up letters, short ones and ones in many parts, loaded as a
// birth's files, half of them first, as a load that was cut off left it, then all of them given again: what was in stays
// and is put no second time, and every letter reads back byte for byte.
#include <platform/file.h>
#include <stdio.h>
#include <test_harness.h>
#include <wad.h>
#include <wad_born.h>

#include "alone.h"
#include "archived.h"

enum : uint32_t { BORN_LETTERS = 24 };
#define BORN_ACCOUNT "you@example.org"

static void born_letter(uint32_t i, struct buf *raw) {
    buf_format(raw, "From: sender%u@example.org\r\nTo: you@example.org\r\nSubject: Letter %u\r\nMessage-ID: <%u@example.org>\r\n\r\n", i, i, i);
    size_t want = i % 4 == 3 ? 2 * (size_t)TMAIL_BODY_PART + 1000 * (size_t)i : 1000 + 100 * (size_t)i;
    for (uint32_t line = 0; raw->len < want; line++) {
        buf_format(raw, "line %u of letter %u, which nobody wrote\r\n", line, i);
    }
}

// The first letters as a birth's files in born.
static void born_files(str born, uint32_t count) {
    static const char *const types[] = {WAD_BORN_TUIMAIL_MESSAGE, WAD_BORN_TUIMAIL_BODY, WAD_BORN_TUIMAIL_BODY_PART};
    struct buf files[3];
    for (size_t i = 0; i < 3; i++) {
        buf_init(&files[i], alloc_heap());
        wad_records_write(STR("tuimail"), 1, STR(""), &files[i]);
    }
    for (uint32_t i = 0; i < count; i++) {
        struct alloc_arena arena;
        alloc_arena_init(&arena, alloc_heap());
        struct buf raw;
        buf_init(&raw, &arena.allocator);
        born_letter(i, &raw);
        const struct tmail_rec_message m = {.account = STR(BORN_ACCOUNT),
                                            .uid = i + 1,
                                            .date = 1400000000 + (int64_t)i * 3600,
                                            .from_addr = STR("sender@example.org"),
                                            .to_list = STR("you@example.org"),
                                            .subject = STR("A letter")};
        struct archived_rows r;
        archived_rows(&arena.allocator, m, buf_str(&raw), &r);
        wad_record_write(r.message.key, 1, r.message.bytes, &files[0]);
        wad_record_write(r.body.key, 1, r.body.bytes, &files[1]);
        for (size_t n = 0; n < r.parts_len; n++) {
            wad_record_write(r.parts[n].key, 1, r.parts[n].bytes, &files[2]);
        }
        alloc_arena_finish(&arena);
    }
    for (size_t i = 0; i < 3; i++) {
        struct buf path;
        buf_init(&path, alloc_heap());
        platform_path_join(&path, born, str_from(types[i]));
        struct error err;
        CHECK(platform_file_write(buf_str(&path), buf_str(&files[i]), &err) == status_ok);
        buf_drop(&path);
        buf_drop(&files[i]);
    }
}

TEST(a_births_mail_cut_off_and_given_again_is_all_there) {
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    struct tmail_store s;
    alone_store(&s);
    struct error err;
    struct buf born;
    buf_init(&born, alloc_heap());
    platform_path_join(&born, buf_str(&alone.own), STR("births"));
    CHECK(platform_dir_create_all(buf_str(&born), &err) == status_ok);
    size_t half = 0, rest = 0, more = 0;
    born_files(buf_str(&born), BORN_LETTERS / 2);
    CHECK(tmail_born_over(&s.line, buf_str(&born), &half, &err) == status_ok);
    born_files(buf_str(&born), BORN_LETTERS);
    CHECK(tmail_born_over(&s.line, buf_str(&born), &rest, &err) == status_ok);
    born_files(buf_str(&born), BORN_LETTERS);
    CHECK(tmail_born_over(&s.line, buf_str(&born), &more, &err) == status_ok);
    printf("%zu records put, then %zu, then %zu\n", half, rest, more);
    CHECK(half > 0 && rest > 0 && more == 0);
    for (uint32_t i = 0; i < BORN_LETTERS; i++) {
        struct buf want, got;
        buf_init(&want, alloc_heap());
        buf_init(&got, alloc_heap());
        born_letter(i, &want);
        bool found = false;
        struct tmail_err terr;
        CHECK(tmail_store_body(&s, STR(BORN_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), i + 1, &got, &found, &terr) == status_ok);
        CHECK(found && str_eq(buf_str(&got), buf_str(&want)));
        buf_drop(&got);
        buf_drop(&want);
    }
    buf_drop(&born);
    alone_end();
}
