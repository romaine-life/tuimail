// lib.rs's arguments, --check and --help.
#include "../src/app.h"

#include "check.h"

static bool parses(const char *const *words, size_t n, enum tmail_entry want) {
    str args[3];
    for (size_t i = 0; i < n; i++) {
        args[i] = str_from(words[i]);
    }
    enum tmail_entry got;
    struct buf error;
    buf_init(&error, alloc_heap());
    bool ok = tmail_entry_parse(args, n, &got, &error);
    buf_drop(&error);
    return ok && got == want;
}

static bool refused(const char *const *words, size_t n, const char *says) {
    str args[3];
    for (size_t i = 0; i < n; i++) {
        args[i] = str_from(words[i]);
    }
    enum tmail_entry got;
    struct buf error;
    buf_init(&error, alloc_heap());
    bool ok = !tmail_entry_parse(args, n, &got, &error) && str_eq(buf_str(&error), str_from(says));
    buf_drop(&error);
    return ok;
}

static void arguments_name_what_runs(void) {
    CHECK(parses(nullptr, 0, tmail_entry_run));
    CHECK(parses((const char *const[]){"--check"}, 1, tmail_entry_check));
    CHECK(parses((const char *const[]){"mcp"}, 1, tmail_entry_mcp));
    CHECK(parses((const char *const[]){"mcp", "--demo"}, 2, tmail_entry_mcp_demo));
    CHECK(parses((const char *const[]){"release-ready"}, 1, tmail_entry_release_ready));
    CHECK(parses((const char *const[]){"-h"}, 1, tmail_entry_help));
    CHECK(parses((const char *const[]){"--help"}, 1, tmail_entry_help));
    CHECK(parses((const char *const[]){"-V"}, 1, tmail_entry_version));
    CHECK(parses((const char *const[]){"--version"}, 1, tmail_entry_version));
    // What follows an option is let be, as the Rust's start did.
    CHECK(parses((const char *const[]){"--check", "x"}, 2, tmail_entry_check));
    CHECK(refused((const char *const[]){"--demo"}, 1, "unknown argument \"--demo\"; see tuimail --help"));
    CHECK(refused((const char *const[]){"mcp", "x"}, 2, "unknown argument \"x\"; see tuimail --help"));
    CHECK(refused((const char *const[]){"release-ready", "now"}, 2, "unknown argument \"now\"; see tuimail --help"));
    // Cleaned: an argument can't write to the terminal.
    CHECK(refused((const char *const[]){"a\x07[2J\x7f" "b"}, 1, "unknown argument \"a[2Jb\"; see tuimail --help"));
}

static void help_says_where_things_are(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_help_text(STR("/home/n/.local/share/tuimail"), &out);
    CHECK(str_starts_with(buf_str(&out), STR("tuimail ")));
    CHECK(str_find(buf_str(&out), STR("Usage: tuimail [-h | --help] [-V | --version] [--check]\n")) < out.len);
    CHECK(str_find(buf_str(&out), STR("tuimail release-ready tells")) < out.len);
    CHECK(str_find(buf_str(&out), STR("tuimail.log there says what failed")) < out.len);
    buf_drop(&out);
}

static void check_says_what_tuimail_found(void) {
    struct allocator *a = alloc_heap();
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    struct tmail_account acc;
    struct error err;
    CHECK(decl_json_read(&tmail_account_decl,
                         STR("{\"email\":\"me@outlook.com\",\"host\":\"outlook.office365.com\",\"smtp_host\":"
                             "\"smtp.office365.com\",\"smtp_security\":\"starttls\",\"auth\":\"oauth2\"}"),
                         &acc, a, &err) == status_ok);
    struct tmail_bufs warnings = {0};
    tmail_bufs_push(&warnings, STR("accounts.toml: account 2 has no email"), a);
    struct buf out;
    buf_init(&out, a);
    tmail_check_text(STR("/d"), &settings, &acc, 1, &warnings, true, &out);
    CHECK(str_starts_with(buf_str(&out), STR("tuimail ")));
    CHECK(str_find(buf_str(&out), STR("\ndata folder  ")) < out.len);
    CHECK(str_find(buf_str(&out), STR("\nkeychain     the system's\n")) < out.len);
    CHECK(str_find(buf_str(&out), STR("\naccount 1    me@outlook.com <me@outlook.com>\n             IMAP "
                                      "outlook.office365.com:993 (Tls), sending smtp.office365.com:")) < out.len);
    CHECK(str_find(buf_str(&out), STR("(Starttls), password: ")) < out.len);
    CHECK(str_find(buf_str(&out), STR("\nwarning      accounts.toml: account 2 has no email\n")) < out.len);
    CHECK(str_find(buf_str(&out), STR("session")) == out.len); // none set
    buf_clear(&out);
    buf_init(&settings.session, a);
    buf_put(&settings.session, STR("ftp://x"));
    tmail_check_text(STR("/d"), &settings, nullptr, 0, &(struct tmail_bufs){0}, false, &out);
    CHECK(str_find(buf_str(&out), STR("\nsession      ftp://x (can't be used, so accounts connect nowhere: ")) < out.len);
    CHECK(str_find(buf_str(&out), STR("\naccounts     none yet")) < out.len);
    CHECK(str_find(buf_str(&out), STR("\nkeychain     none")) < out.len);
    buf_drop(&out);
    tmail_bufs_drop(&warnings);
    decl_drop(&tmail_account_decl, &acc);
    decl_drop(&tmail_settings_decl, &settings);
}

// In the world's process tuimail's one copy is the process's: a second run says it's already open,
// and once the first ends the next opens. one-copy's lock, which a move's old build still holds,
// doesn't stop it (ORD-1037).
static void in_the_world_one_copy_is_the_process(void) {
    CHECK(tmail_entry_world_claim());
    CHECK(!tmail_entry_world_claim());
    tmail_entry_world_let_go();
    CHECK(tmail_entry_world_claim());
    tmail_entry_world_let_go();
}

int main(void) {
    size_t before = alloc_live();
    arguments_name_what_runs();
    help_says_where_things_are();
    check_says_what_tuimail_found();
    in_the_world_one_copy_is_the_process();
    CHECK(alloc_live() == before);
    return check_end("entry_test");
}
