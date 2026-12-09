// logfile.rs's tests carried over. The Rust ran each log test in a child process, since its log was
// the process's for good; here the log closes (tmail_log_close), so each opens and closes it in a
// folder of its own. The crash test, which needs the panic hook, comes with the app (ORD-362), and
// the class_of tests, which sort Rust error types, have no C counterpart: a failure carries its
// class (struct tmail_err).
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "logline.h"
#include "platform.h"

#include "check.h"

// Everything that must stay out of the log.
static const str private_words[] = {
    STR("private.person@example.org"), STR("Merger talks"), STR("Clients/Acme"), STR("ya29.access-token"),
    STR("1//refresh-token"),
};

static bool has(str hay, str needle) {
    for (size_t at = 0; at + needle.len <= hay.len; at++) {
        if (str_eq(str_slice(hay, at, needle.len), needle)) {
            return true;
        }
    }
    return false;
}

static void folder(struct buf *dir, const char *name) {
    platform_temp_dir(dir);
    char leaf[96];
    uint64_t r = 0;
    struct error random_err;
    CHECK(platform_random(&r, sizeof r, &random_err) == status_ok);
    int len = snprintf(leaf, sizeof leaf, "tuimail-%s-%u-%llx", name, platform_process_id(), (unsigned long long)r);
    struct buf joined;
    buf_init(&joined, alloc_heap());
    platform_path_join(&joined, buf_str(dir), (str){leaf, (size_t)len});
    buf_clear(dir);
    buf_put(dir, buf_str(&joined));
    buf_drop(&joined);
    struct error err;
    CHECK(platform_dir_create_all(buf_str(dir), &err) == status_ok);
}

static void read_log(str dir, struct buf *out) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, dir, STR(TMAIL_LOG_FILE));
    struct error err;
    if (platform_file_read(buf_str(&path), out, &err) != status_ok) {
        buf_clear(out);
    }
    buf_drop(&path);
}

static void remove_folder(str dir) {
    struct error err;
    CHECK(platform_dir_remove_all(dir, &err) == status_ok);
}

// The log's lines from their level on ("error failed op=..."), each checked to be the standard
// line: events[i] points into log.
static size_t events_of(str log, str *events, size_t cap) {
    size_t n = 0;
    size_t at = 0;
    while (at < log.len) {
        size_t end = at;
        while (end < log.len && log.ptr[end] != '\n') {
            end++;
        }
        str line = str_slice(log, at, end - at);
        at = end + 1;
        if (line.len > 0 && line.ptr[line.len - 1] == '\r') {
            line.len--;
        }
        if (line.len == 0) {
            continue;
        }
        struct logline_entry entry = {0};
        struct error err;
        CHECK(logline_parse(line, &entry, &err) == status_ok);
        logline_entry_drop(&entry);
        size_t spaces = 0;
        size_t from = 0;
        while (from < line.len && spaces < 2) {
            spaces += line.ptr[from] == ' ' ? 1 : 0;
            from++;
        }
        if (n < cap) {
            events[n] = str_slice(line, from, line.len - from);
        }
        n++;
    }
    return n;
}

static void nothing_private_passes_in_any_error_a_server_can_word(void) {
    struct buf words;
    buf_init(&words, alloc_heap());
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        buf_put(&words, private_words[i]);
        buf_put_byte(&words, ' ');
    }
    struct buf said;
    buf_init(&said, alloc_heap());
    buf_put(&said, STR("[AUTHENTICATIONFAILED] "));
    buf_put(&said, buf_str(&words));
    CHECK(str_eq(tmail_imap_code(buf_str(&said)), STR("AUTHENTICATIONFAILED")));
    buf_clear(&said);
    buf_put(&said, STR("[trycreate] "));
    buf_put(&said, buf_str(&words));
    CHECK(str_eq(tmail_imap_code(buf_str(&said)), STR("TRYCREATE")));
    buf_clear(&said);
    buf_put(&said, STR("SELECT: no response: "));
    buf_put(&said, buf_str(&words));
    CHECK(tmail_imap_code(buf_str(&said)).len == 0);
    const struct tmail_class classes[] = {
        TMAIL_CLASS(other),
        tmail_class_word(tmail_class_login_refused, tmail_imap_code(STR("[AUTHENTICATIONFAILED] x"))),
        TMAIL_CLASS(server_refused),
        TMAIL_CLASS(login_refused),
        TMAIL_CLASS(sign_in_again),
        tmail_class_word(tmail_class_io, STR("Other")),
        TMAIL_CLASS(keychain),
        TMAIL_CLASS(timeout),
        TMAIL_CLASS(connection_lost),
        TMAIL_CLASS(protocol),
        tmail_class_word(tmail_class_tls, STR("certificate")),
        TMAIL_CLASS(store),
    };
    struct buf line;
    buf_init(&line, alloc_heap());
    for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++) {
        struct tmail_err err;
        tmail_fail(&err, classes[i], "%.*s", (int)words.len, words.ptr);
        CHECK(has(tmail_err_text(&err), STR("Merger talks")));
        buf_clear(&line);
        tmail_log_failure_line(STR("checking for mail"), 1, err.class, &line);
        for (size_t w = 0; w < sizeof private_words / sizeof private_words[0]; w++) {
            CHECK(!has(buf_str(&line), private_words[w]));
        }
    }
    buf_clear(&line);
    tmail_log_failure_line(STR("logging in"), 1, classes[1], &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=\"logging in\" account=1 class=login-refused "
                                     "code=AUTHENTICATIONFAILED")));
    buf_clear(&line);
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, tmail_class_word(tmail_class_tls, STR("certificate")), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=tls kind=certificate")));
    buf_clear(&line);
    // A SQLite failure is only its code.
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, tmail_class_number(tmail_class_store, 1), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=store sqlite=1")));
    buf_clear(&line);
    tmail_log_failure_line(STR("x"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(need_password), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=x class=need-password")));
    buf_drop(&line);
    buf_drop(&said);
    buf_drop(&words);
}

static void an_unknown_provider_error_is_not_passed_on(void) {
    CHECK(str_eq(tmail_oauth_error(STR("invalid_client")), STR("invalid_client")));
    CHECK(str_eq(tmail_oauth_error(STR("private.person@example.org")), STR("unknown")));
}

static void each_event_is_a_standard_line_with_its_level_and_fields(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    folder(&dir, "events");
    struct error err;
    CHECK(tmail_log_open(buf_str(&dir), 2, &err) == status_ok);
    tmail_log_failed(STR("logging in"), 2, tmail_class_number(tmail_class_smtp, 535));
    struct tmail_link link = tmail_link_new(3);
    tmail_link_failed(&link, STR("checking for mail"), TMAIL_CLASS(timeout));
    tmail_link_back(&link);
    tmail_log_warning(STR("left out: the account isn't usable"), 1);
    tmail_log_counted(STR("archived"), 1, 4, 5, 0);
    struct tmail_class io = tmail_class_word(tmail_class_io, STR("Other"));
    io.has_number = true;
    io.number = 5;
    tmail_log_failed(STR("reading"), TMAIL_NO_ACCOUNT, io);
    tmail_log_stopped();
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[16];
    size_t n = events_of(buf_str(&log), events, 16);
    CHECK(n == 8);
    if (n == 8) {
        struct buf start;
        buf_init(&start, alloc_heap());
        buf_put(&start, STR("info start version="));
        buf_put(&start, tmail_version());
        buf_put(&start, STR(" accounts=2"));
        CHECK(str_eq(events[0], buf_str(&start)));
        buf_drop(&start);
        CHECK(str_eq(events[1], STR("error failed op=\"logging in\" account=2 class=smtp code=535")));
        CHECK(str_eq(events[2], STR("error failed op=\"checking for mail\" account=3 class=timeout")));
        CHECK(str_eq(events[3], STR("info recovered account=3")));
        CHECK(str_eq(events[4], STR("warn left out: the account isn't usable account=1")));
        CHECK(str_eq(events[5], STR("info archived account=1 kept=4 placed=5 gone=0")));
        CHECK(str_eq(events[6], STR("error failed op=reading class=io kind=Other os=5")));
        CHECK(str_eq(events[7], STR("info stop")));
    }
    buf_drop(&log);
    remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void a_full_log_rolls_and_the_new_one_starts_small(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    folder(&dir, "rolls");
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, buf_str(&dir), STR(TMAIL_LOG_FILE));
    struct buf full;
    buf_init(&full, alloc_heap());
    for (uint64_t i = 0; i < LOGLINE_LIMIT + 1; i++) {
        buf_put_byte(&full, 'x');
    }
    struct platform_file file;
    struct error err;
    CHECK(platform_file_open(buf_str(&path), platform_open_create, &file, &err) == status_ok);
    CHECK(platform_file_write_all(file, buf_str(&full), &err) == status_ok);
    platform_file_close(&file);
    buf_drop(&full);
    CHECK(tmail_log_open(buf_str(&dir), 1, &err) == status_ok);
    tmail_log_close();
    uint64_t size = 0;
    CHECK(platform_file_size(buf_str(&path), &size, &err) == status_ok && size < 200);
    struct buf old;
    buf_init(&old, alloc_heap());
    platform_path_join(&old, buf_str(&dir), STR(TMAIL_LOG_OLD_FILE));
    CHECK(platform_file_size(buf_str(&old), &size, &err) == status_ok && size == LOGLINE_LIMIT + 1);
    buf_drop(&old);
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4];
    CHECK(events_of(buf_str(&log), events, 4) == 1);
    buf_drop(&log);
    buf_drop(&path);
    remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void a_repeating_failure_is_written_once_until_it_changes_or_ends(void) {
    struct buf line;
    buf_init(&line, alloc_heap());
    tmail_log_failure_line(STR("logging in"), 2, TMAIL_CLASS(timeout), &line);
    CHECK(str_eq(buf_str(&line), STR("error failed op=\"logging in\" account=2 class=timeout")));
    buf_drop(&line);
    struct tmail_link link = tmail_link_new(2);
    tmail_link_failed(&link, STR("logging in"), TMAIL_CLASS(timeout));
    CHECK(link.down && link.class.kind == tmail_class_timeout);
    tmail_link_failed(&link, STR("logging in"), TMAIL_CLASS(timeout));
    tmail_link_failed(&link, STR("logging in"), TMAIL_CLASS(keychain));
    CHECK(link.down && link.class.kind == tmail_class_keychain);
    tmail_link_back(&link);
    CHECK(!link.down);
}

static void joining_says_nothing_and_later_lines_are_written(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    folder(&dir, "join");
    struct error err;
    CHECK(tmail_log_join(buf_str(&dir), &err) == status_ok);
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, buf_str(&dir), STR(TMAIL_LOG_FILE));
    uint64_t size = 1;
    CHECK(platform_file_size(buf_str(&path), &size, &err) == status_ok && size == 0);
    buf_drop(&path);
    tmail_log_failed(STR("x"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4];
    CHECK(events_of(buf_str(&log), events, 4) == 1);
    CHECK(str_eq(events[0], STR("error failed op=x class=other")));
    buf_drop(&log);
    remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void a_panic_in_a_dependency_is_placed_without_the_builds_folders(void) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_source_file(STR("C:\\Users\\me\\.cargo\\registry\\src\\index.crates.io-1\\html2text-0.17\\src\\lib.rs"), &out);
    CHECK(str_eq(buf_str(&out), STR("html2text-0.17/src/lib.rs")));
    buf_clear(&out);
    tmail_source_file(STR("src/app.rs"), &out);
    CHECK(str_eq(buf_str(&out), STR("src/app.rs")));
    buf_drop(&out);
}

static void a_crash_says_where_and_never_what(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    folder(&dir, "crash");
    struct error err;
    CHECK(tmail_log_open(buf_str(&dir), 2, &err) == status_ok);
    tmail_log_crashed(STR("src\\mail.c"), 12, 5, true);
    tmail_log_crashed(STR("src/app.c"), 40, 1, false);
    tmail_log_close();
    struct buf log;
    buf_init(&log, alloc_heap());
    read_log(buf_str(&dir), &log);
    str events[4];
    CHECK(events_of(buf_str(&log), events, 4) == 3);
    CHECK(str_eq(events[1], STR("error contained-panic at=src/mail.c:12:5")));
    CHECK(str_eq(events[2], STR("error crash at=src/app.c:40:1")));
    buf_drop(&log);
    remove_folder(buf_str(&dir));
    buf_drop(&dir);
}

static void the_demo_and_tests_write_nowhere_unless_opened(void) {
    // Nothing open: these go nowhere, and nothing fails.
    tmail_log_stopped();
    tmail_log_failed(STR("x"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
}

int main(void) {
    size_t before = alloc_live();
    the_demo_and_tests_write_nowhere_unless_opened();
    nothing_private_passes_in_any_error_a_server_can_word();
    an_unknown_provider_error_is_not_passed_on();
    each_event_is_a_standard_line_with_its_level_and_fields();
    a_full_log_rolls_and_the_new_one_starts_small();
    a_repeating_failure_is_written_once_until_it_changes_or_ends();
    joining_says_nothing_and_later_lines_are_written();
    a_panic_in_a_dependency_is_placed_without_the_builds_folders();
    a_crash_says_where_and_never_what();
    CHECK(alloc_live() == before);
    return check_end("logfile_test");
}
