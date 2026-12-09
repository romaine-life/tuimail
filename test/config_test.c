// config.rs's tests carried over. a_data_folder_on_another_machine_is_refused went with TM_DATA_DIR
// (ORD-166). Of a_data_folder_others_could_swap_out_is_refused, what platform can see is kept: a
// folder others can reach, and what made one is.
#include "../src/tmail.h"

#include "platform.h"

#include "check.h"
#include "folder.h"

static void small_files_are_read_whole_and_nothing_else(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "capped");
    struct buf small;
    buf_init(&small, alloc_heap());
    test_path(&small, buf_str(&dir), "small");
    test_write(buf_str(&small), "12345");
    struct buf got;
    buf_init(&got, alloc_heap());
    bool missing = false;
    struct error err;
    CHECK(tmail_read_capped(buf_str(&small), 5, &got, &missing, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("12345")));
    buf_clear(&got);
    CHECK(tmail_read_capped(buf_str(&small), 4, &got, &missing, &err) == status_failed);
    CHECK(!missing && got.len == 0);
    CHECK(tmail_read_capped(buf_str(&dir), 1 << 20, &got, &missing, &err) == status_failed);
    CHECK(!missing);
    // A missing file says so, and isn't an error tuimail stops for.
    struct buf none;
    buf_init(&none, alloc_heap());
    test_path(&none, buf_str(&dir), "none");
    CHECK(tmail_read_small(buf_str(&none), &got, &missing, &err) == status_failed);
    CHECK(missing);
    // tuimail's files are text.
    test_write(buf_str(&small), "ok\xC3");
    CHECK(tmail_read_small(buf_str(&small), &got, &missing, &err) == status_failed);
    CHECK(str_eq(error_text(&err), STR("incomplete utf-8 byte sequence from index 2")));
    test_write(buf_str(&small), "ok\xFFok");
    CHECK(tmail_read_small(buf_str(&small), &got, &missing, &err) == status_failed);
    CHECK(str_eq(error_text(&err), STR("invalid utf-8 sequence of 1 bytes from index 2")));
    test_write(buf_str(&small), "\xE2\x82\xAC\xED\xA0\x80");
    CHECK(tmail_read_small(buf_str(&small), &got, &missing, &err) == status_failed);
    CHECK(str_eq(error_text(&err), STR("invalid utf-8 sequence of 1 bytes from index 3")));
    CHECK(got.len == 0);
    test_remove_folder(buf_str(&dir));
    buf_drop(&none);
    buf_drop(&got);
    buf_drop(&small);
    buf_drop(&dir);
}

static void nt_spellings_of_a_share_count_as_maybe_remote_on_windows(void) {
    static const str shares[] = {
        STR("\\??\\UNC\\evil.example\\s\\subscriptions.csv"),
        STR("\\\\?\\UNC\\evil.example\\s\\x.csv"),
        STR("\\\\evil.example\\s\\x.csv"),
        STR("/?" "?/UNC/evil.example/s/x.csv"),
    };
#ifdef _WIN32
    bool windows = true;
#else
    bool windows = false;
#endif
    for (size_t i = 0; i < sizeof shares / sizeof shares[0]; i++) {
        CHECK(!windows || tmail_maybe_remote(shares[i]));
    }
    CHECK(!tmail_maybe_remote(STR("C:\\Users\\me\\x.csv")));
    CHECK(!tmail_on_another_machine(STR("\\??\\UNC\\h\\s\\x.csv")));
    CHECK(tmail_maybe_remote(STR("\\??\\UNC\\h\\s\\x.csv")) == windows);
    CHECK(tmail_on_another_machine(STR("//evil.example/s/tt")));
    CHECK(tmail_on_another_machine(STR("\\\\evil.example\\s\\tt")));
    CHECK(tmail_maybe_remote(STR("//evil.example/s/tt")));
}

static void a_private_folder_is_made_and_one_others_can_reach_refused(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "place");
    struct buf want;
    buf_init(&want, alloc_heap());
    test_path(&want, buf_str(&dir), "made");
    struct buf made;
    buf_init(&made, alloc_heap());
    struct error err;
    CHECK(tmail_make_private_dir(buf_str(&want), &made, &err) == status_ok);
    CHECK(platform_is_dir(buf_str(&made)));
    CHECK(str_eq(platform_path_file_name(buf_str(&made)), STR("made")));
    // Again: the folder that's there is checked and kept.
    buf_clear(&made);
    CHECK(tmail_make_private_dir(buf_str(&want), &made, &err) == status_ok);
#ifndef _WIN32
    // A folder that's someone else's (the system's here).
    buf_clear(&made);
    CHECK(tmail_make_private_dir(STR("/usr/share"), &made, &err) == status_failed);
    CHECK(test_has(error_text(&err), "no place for your data"));
    CHECK(tmail_make_private_dir(STR("/"), &made, &err) == status_failed);
    CHECK(test_has(error_text(&err), "isn't a folder tuimail can use"));
#endif
    // The data folder is tuimail's folder in a full path.
    struct buf data;
    buf_init(&data, alloc_heap());
    if (tmail_data_dir(&data, &err) == status_ok) {
        CHECK(platform_path_is_absolute(buf_str(&data)));
        CHECK(str_eq(platform_path_file_name(buf_str(&data)), STR("tuimail")));
    }
    test_remove_folder(buf_str(&dir));
    buf_drop(&data);
    buf_drop(&made);
    buf_drop(&want);
    buf_drop(&dir);
}

static void a_private_file_is_written_whole_and_replaces_the_old(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "private");
    struct buf file;
    buf_init(&file, alloc_heap());
    test_path(&file, buf_str(&dir), "settings.toml");
    struct error err;
    CHECK(tmail_write_private(buf_str(&file), STR("one\n"), &err) == status_ok);
    CHECK(tmail_write_private(buf_str(&file), STR("two\n"), &err) == status_ok);
    struct buf got;
    buf_init(&got, alloc_heap());
    CHECK(platform_file_read(buf_str(&file), &got, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("two\n")));
    // Nothing is left beside it.
    struct platform_buf_list names;
    platform_buf_list_init(&names, alloc_heap());
    CHECK(platform_dir_list(buf_str(&dir), &names, &err) == status_ok);
    CHECK(names.len == 1);
    platform_buf_list_drop(&names);
    test_remove_folder(buf_str(&dir));
    buf_drop(&got);
    buf_drop(&file);
    buf_drop(&dir);
}

static void paths_are_printed_without_control_characters(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    // An OSC that would set the window's title: ESC ] 0 ; x BEL.
    char path[] = "/tmp/a.]0;x.b";
    path[6] = 0x1b;
    path[11] = 0x07;
    tmail_shown((str){path, sizeof path - 1}, &out);
    CHECK(str_eq(buf_str(&out), STR("/tmp/a]0;xb")));
    buf_drop(&out);
}

int main(void) {
    size_t before = alloc_live();
    small_files_are_read_whole_and_nothing_else();
    nt_spellings_of_a_share_count_as_maybe_remote_on_windows();
    a_private_folder_is_made_and_one_others_can_reach_refused();
    a_private_file_is_written_whole_and_replaces_the_old();
    paths_are_printed_without_control_characters();
    CHECK(alloc_live() == before);
    return check_end("config_test");
}
