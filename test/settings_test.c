// settings.rs's tests carried over.
#include "../src/tmail.h"

#include "platform.h"

#include "check.h"
#include "folder.h"

// A setting added to the record is written, so it's known (session, TUI-17): every key the
// settings write is one load_checked knows, and there are 18.
static void every_setting_is_known(void) {
    struct allocator *a = alloc_heap();
    struct tmail_settings all;
    tmail_settings_init(&all, a);
    all.downloads.some = true;
    buf_init(&all.downloads.value, a);
    buf_put(&all.downloads.value, STR("/x"));
    struct buf text;
    buf_init(&text, a);
    decl_toml_write(&tmail_settings_decl, &all, &text);
    struct decl_toml_value table = {0};
    struct error err;
    CHECK(decl_toml_parse(buf_str(&text), &table, a, &err) == status_ok);
    CHECK(table.keys.len == 18);

    struct buf dir;
    buf_init(&dir, a);
    test_folder(&dir, "known");
    struct buf file;
    buf_init(&file, a);
    tmail_settings_path(buf_str(&dir), &file);
    struct error werr;
    CHECK(platform_file_write(buf_str(&file), buf_str(&text), &werr) == status_ok);
    struct tmail_settings loaded;
    struct tmail_bufs unknown;
    CHECK(tmail_settings_load_checked(buf_str(&file), &loaded, &unknown, a, &err) == status_ok);
    CHECK(unknown.len == 0);
    CHECK(tmail_settings_eq(&loaded, &all));
    test_remove_folder(buf_str(&dir));

    decl_drop(&tmail_settings_decl, &loaded);
    tmail_bufs_drop(&unknown);
    buf_drop(&file);
    buf_drop(&dir);
    decl_toml_value_drop(&table);
    buf_drop(&text);
    decl_drop(&tmail_settings_decl, &all);
}

static void saving_one_setting_keeps_what_the_file_gained_since_start(void) {
    struct allocator *a = alloc_heap();
    struct buf dir;
    buf_init(&dir, a);
    test_folder(&dir, "save-one");
    struct buf file;
    buf_init(&file, a);
    tmail_settings_path(buf_str(&dir), &file);
    test_write(buf_str(&file), "mark_read = false\nmark_raed = 1\n");
    struct decl_toml_value value;
    bool yes = true;
    decl_toml_from(&decl_bool, &yes, &value, a);
    struct tmail_settings saved;
    struct error err;
    CHECK(tmail_settings_save_one(buf_str(&file), STR("prefer_plain"), &value, &saved, a, &err) == status_ok);
    CHECK(!saved.mark_read && saved.prefer_plain);
    // Written as the toml crate writes a Table: keys in byte order.
    struct buf got;
    buf_init(&got, a);
    CHECK(platform_file_read(buf_str(&file), &got, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("mark_raed = 1\nmark_read = false\nprefer_plain = true\n")));
    struct tmail_settings loaded;
    struct tmail_bufs unknown;
    CHECK(tmail_settings_load_checked(buf_str(&file), &loaded, &unknown, a, &err) == status_ok);
    CHECK(tmail_settings_eq(&loaded, &saved));
    // An unknown name stays to be reported.
    CHECK(unknown.len == 1 && str_eq(buf_str(&unknown.items[0]), STR("mark_raed")));

    // A file that doesn't read is left as it is.
    test_write(buf_str(&file), "mark_read = \"no\"");
    struct buf latte;
    buf_init(&latte, a);
    buf_put(&latte, STR("latte"));
    decl_toml_from(&decl_string, &latte, &value, a);
    struct tmail_settings refused;
    CHECK(tmail_settings_save_one(buf_str(&file), STR("theme"), &value, &refused, a, &err) == status_failed);
    buf_clear(&got);
    CHECK(platform_file_read(buf_str(&file), &got, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("mark_read = \"no\"")));
    // Nor is one that isn't TOML, and it says so.
    test_write(buf_str(&file), "mark_read = ");
    decl_toml_from(&decl_string, &latte, &value, a);
    CHECK(tmail_settings_save_one(buf_str(&file), STR("theme"), &value, &refused, a, &err) == status_failed);
    CHECK(test_has(error_text(&err), "is invalid, so it wasn't changed: "));
    // A missing file is made with the one setting.
    struct buf other;
    buf_init(&other, a);
    test_path(&other, buf_str(&dir), "other.toml");
    decl_toml_from(&decl_string, &latte, &value, a);
    CHECK(tmail_settings_save_one(buf_str(&other), STR("theme"), &value, &refused, a, &err) == status_ok);
    CHECK(str_eq(buf_str(&refused.theme), STR("latte")) && refused.preview);
    buf_clear(&got);
    CHECK(platform_file_read(buf_str(&other), &got, &err) == status_ok);
    CHECK(str_eq(buf_str(&got), STR("theme = \"latte\"\n")));
    test_remove_folder(buf_str(&dir));

    decl_drop(&tmail_settings_decl, &refused);
    buf_drop(&other);
    buf_drop(&latte);
    tmail_bufs_drop(&unknown);
    decl_drop(&tmail_settings_decl, &loaded);
    buf_drop(&got);
    decl_drop(&tmail_settings_decl, &saved);
    buf_drop(&file);
    buf_drop(&dir);
}

static void a_missing_file_means_defaults_and_odd_numbers_are_kept_in_range(void) {
    struct allocator *a = alloc_heap();
    struct buf dir;
    buf_init(&dir, a);
    test_folder(&dir, "settings");
    struct buf file;
    buf_init(&file, a);
    tmail_settings_path(buf_str(&dir), &file);
    struct tmail_settings loaded;
    struct tmail_settings defaults;
    tmail_settings_init(&defaults, a);
    struct tmail_bufs unknown;
    struct error err;
    CHECK(tmail_settings_load_checked(buf_str(&file), &loaded, &unknown, a, &err) == status_ok);
    CHECK(tmail_settings_eq(&loaded, &defaults));
    CHECK(str_eq(buf_str(&loaded.theme), STR("terminal")) && loaded.check_minutes == 5 && loaded.fetch_count == 300);
    CHECK(loaded.agent_changes_per_hour == 300 && loaded.confirm_agents && !loaded.agents);
    decl_drop(&tmail_settings_decl, &loaded);
    tmail_bufs_drop(&unknown);

    test_write(buf_str(&file), "check_minutes = 0\nfetch_count = 1\nsidebar_width = 999");
    CHECK(tmail_settings_load_checked(buf_str(&file), &loaded, &unknown, a, &err) == status_ok);
    CHECK(tmail_settings_check_every(&loaded) == 60);
    CHECK(tmail_settings_fetch_count(&loaded) == 20);
    CHECK(tmail_settings_sidebar_width(&loaded) == 50);
    CHECK(tmail_settings_agent_changes_per_hour(&loaded) == 300);
    decl_drop(&tmail_settings_decl, &loaded);
    tmail_bufs_drop(&unknown);

    // A file that isn't settings says which.
    test_write(buf_str(&file), "preview = 3");
    CHECK(tmail_settings_load_checked(buf_str(&file), &loaded, &unknown, a, &err) == status_failed);
    CHECK(test_has(error_text(&err), "settings.toml is invalid: "));
    test_remove_folder(buf_str(&dir));

    decl_drop(&tmail_settings_decl, &defaults);
    buf_drop(&file);
    buf_drop(&dir);
}

static void downloads_go_to_the_setting_when_it_is_a_full_path(void) {
    struct allocator *a = alloc_heap();
    struct tmail_settings s;
    tmail_settings_init(&s, a);
    struct buf out;
    buf_init(&out, a);
    struct buf home;
    buf_init(&home, a);
    if (platform_home(&home)) {
        CHECK(tmail_settings_downloads(&s, &out));
        CHECK(platform_path_is_absolute(buf_str(&out)));
        s.downloads.some = true;
        buf_init(&s.downloads.value, a);
        buf_put(&s.downloads.value, STR("relative"));
        buf_clear(&out);
        CHECK(tmail_settings_downloads(&s, &out));
        CHECK(!str_eq(buf_str(&out), STR("relative")));
        buf_clear(&s.downloads.value);
        platform_path_join(&s.downloads.value, buf_str(&home), STR("mail-files"));
        buf_clear(&out);
        CHECK(tmail_settings_downloads(&s, &out));
        CHECK(str_eq(buf_str(&out), buf_str(&s.downloads.value)));
    }
    buf_drop(&home);
    buf_drop(&out);
    decl_drop(&tmail_settings_decl, &s);
}

int main(void) {
    size_t before = alloc_live();
    every_setting_is_known();
    saving_one_setting_keeps_what_the_file_gained_since_start();
    a_missing_file_means_defaults_and_odd_numbers_are_kept_in_range();
    downloads_go_to_the_setting_when_it_is_a_full_path();
    CHECK(alloc_live() == before);
    return check_end("settings_test");
}
