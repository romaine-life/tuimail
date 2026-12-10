// tools.rs's test carried over: saved files never overwrite, and only risky types ask.
#include "../src/tmail.h"

#include "check.h"
#include "platform.h"

static void saved_files_never_overwrite_and_only_risky_types_ask(void) {
    struct allocator *a = alloc_heap();
    struct buf tmp;
    buf_init(&tmp, a);
    platform_temp_dir(&tmp);
    struct buf name;
    buf_init(&name, a);
    buf_format(&name, "tuimail-save-%u", (unsigned)platform_process_id());
    struct buf dir;
    buf_init(&dir, a);
    platform_path_join(&dir, buf_str(&tmp), buf_str(&name));
    struct buf one;
    struct buf two;
    buf_init(&one, a);
    buf_init(&two, a);
    struct error err;
    CHECK(tmail_save_new(buf_str(&dir), STR("report.pdf"), STR("one"), &one, &err) == status_ok);
    CHECK(tmail_save_new(buf_str(&dir), STR("report.pdf"), STR("two"), &two, &err) == status_ok);
    CHECK(str_eq(platform_path_file_name(buf_str(&one)), STR("report.pdf")));
    CHECK(str_eq(platform_path_file_name(buf_str(&two)), STR("report (1).pdf")));
    struct buf read;
    buf_init(&read, a);
    CHECK(platform_file_read(buf_str(&one), &read, &err) == status_ok && str_eq(buf_str(&read), STR("one")));
    // A name with no extension, or only a dot at its start, is numbered at its end.
    struct buf three;
    buf_init(&three, a);
    CHECK(tmail_save_new(buf_str(&dir), STR(".profile"), STR(""), &three, &err) == status_ok);
    buf_clear(&three);
    CHECK(tmail_save_new(buf_str(&dir), STR(".profile"), STR(""), &three, &err) == status_ok);
    CHECK(str_eq(platform_path_file_name(buf_str(&three)), STR(".profile (1)")));
    struct buf none;
    buf_init(&none, a);
    CHECK(tmail_save_new(STR("relative"), STR("x"), STR(""), &none, &err) != status_ok);
    CHECK(none.len == 0);
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    CHECK(tmail_safe_to_open(STR("photo.JPG")));
    CHECK(!tmail_safe_to_open(STR("invoice.pdf.exe")));
    CHECK(!tmail_safe_to_open(STR("macro.docm")));
    const char *const asks[] = {"sheet.csv", "letter.docx", "files.zip", "invite.ics", "notes.md"};
    for (size_t k = 0; k < sizeof asks / sizeof asks[0]; k++) {
        CHECK(!tmail_safe_to_open(str_from(asks[k])));
    }
    CHECK(!tmail_safe_to_open(STR("noext")));
    CHECK(!tmail_safe_to_open(STR(".pdf")));
    buf_drop(&none);
    buf_drop(&three);
    buf_drop(&read);
    buf_drop(&two);
    buf_drop(&one);
    buf_drop(&dir);
    buf_drop(&name);
    buf_drop(&tmp);
}

int main(void) {
    size_t before = alloc_live();
    saved_files_never_overwrite_and_only_risky_types_ask();
    CHECK(alloc_live() == before);
    return check_end("tools_test");
}
