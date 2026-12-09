// The log (logfile.rs, ported): tuimail.log in the data folder, in the house's one line, written by
// ix/logline. Other readers may see it, so it holds static words and numbers only: an error's own
// text is never read, only its class (struct tmail_class), and a server's codes only when found in a
// closed list. An account is its place in accounts.toml, never its name or address.
//
// Not as the Rust: the file isn't made 0600 and opened without following a link here, since ix/platform
// opens files with the process's umask; it lives in the data folder, which is this user's alone
// (ORD-362 lists it).
#include "tmail.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>

#include "buildinfo.h"
#include "logline.h"
#include "platform.h"

static struct logline_logger log_file;
// 0: nowhere; 1: the file; 2: stdout.
static atomic_int log_where;

// --- Classes ------------------------------------------------------------------------------------

struct tmail_class tmail_class_word(enum tmail_class_kind kind, str word) {
    return (struct tmail_class){.kind = kind, .word = word};
}

struct tmail_class tmail_class_number(enum tmail_class_kind kind, int64_t number) {
    return (struct tmail_class){.kind = kind, .has_number = true, .number = number};
}

bool tmail_class_eq(struct tmail_class a, struct tmail_class b) {
    return a.kind == b.kind && str_eq(a.word, b.word) && a.has_number == b.has_number &&
           (!a.has_number || a.number == b.number);
}

void tmail_fail(struct tmail_err *err, struct tmail_class class, const char *format, ...) {
    err->class = class;
    va_list args;
    va_start(args, format);
    vsnprintf(err->e.text, sizeof err->e.text, format, args);
    va_end(args);
}

void tmail_fail_from(struct tmail_err *err, struct tmail_class class, const struct error *e) {
    err->class = class;
    err->e = *e;
}

str tmail_err_text(const struct tmail_err *err) {
    return str_from(err->e.text);
}

void tmail_err_context(struct tmail_err *err, str context) {
    struct error cause = err->e;
    error_set(&err->e, "%.*s: %s", (int)context.len, context.ptr, cause.text);
}

// RFC 5530's response codes and the like. Compared with the server's words, so what's logged is
// one of these, never the words.
static const str log_imap_codes[] = {
    STR("ALERT"),          STR("ALREADYEXISTS"),   STR("AUTHENTICATIONFAILED"), STR("AUTHORIZATIONFAILED"),
    STR("CANNOT"),         STR("CLIENTBUG"),       STR("CONTACTADMIN"),         STR("CORRUPTION"),
    STR("EXPIRED"),        STR("EXPUNGEISSUED"),   STR("INUSE"),                STR("LIMIT"),
    STR("NONEXISTENT"),    STR("NOPERM"),          STR("OVERQUOTA"),            STR("PRIVACYREQUIRED"),
    STR("SERVERBUG"),      STR("THROTTLED"),       STR("TRYCREATE"),            STR("UNAVAILABLE"),
};

// RFC 6749's token errors and Google's own.
static const str log_oauth_errors[] = {
    STR("access_denied"),   STR("admin_policy_enforced"),   STR("invalid_client"),
    STR("invalid_grant"),   STR("invalid_request"),         STR("invalid_scope"),
    STR("org_internal"),    STR("server_error"),            STR("temporarily_unavailable"),
    STR("unauthorized_client"), STR("unsupported_grant_type"),
};

static char log_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

// Whether "[code]" is in words, ASCII letters compared in upper case.
static bool log_has_code(str words, str code) {
    size_t need = code.len + 2;
    if (words.len < need) {
        return false;
    }
    for (size_t at = 0; at + need <= words.len; at++) {
        if (words.ptr[at] != '[' || words.ptr[at + need - 1] != ']') {
            continue;
        }
        bool same = true;
        for (size_t i = 0; same && i < code.len; i++) {
            same = log_upper(words.ptr[at + 1 + i]) == code.ptr[i];
        }
        if (same) {
            return true;
        }
    }
    return false;
}

str tmail_imap_code(str words) {
    for (size_t i = 0; i < sizeof log_imap_codes / sizeof log_imap_codes[0]; i++) {
        if (log_has_code(words, log_imap_codes[i])) {
            return log_imap_codes[i];
        }
    }
    return STR("");
}

str tmail_oauth_error(str error) {
    for (size_t i = 0; i < sizeof log_oauth_errors / sizeof log_oauth_errors[0]; i++) {
        if (str_eq(log_oauth_errors[i], error)) {
            return log_oauth_errors[i];
        }
    }
    return STR("unknown");
}

void tmail_source_file(str file, struct buf *out) {
    struct buf slashed;
    buf_init(&slashed, alloc_heap());
    for (size_t i = 0; i < file.len; i++) {
        buf_put_byte(&slashed, file.ptr[i] == '\\' ? '/' : file.ptr[i]);
    }
    str s = buf_str(&slashed);
    // In a dependency, from the folder after the registry's: mail-parser-0.11.0/src/lib.rs.
    static const str registry = STR("/registry/src/");
    size_t found = SIZE_MAX;
    for (size_t at = 0; at + registry.len <= s.len; at++) {
        if (str_eq(str_slice(s, at, registry.len), registry)) {
            found = at;
        }
    }
    str shown = s;
    if (found != SIZE_MAX) {
        size_t rest = found + registry.len;
        for (size_t i = rest; i < s.len; i++) {
            if (s.ptr[i] == '/') {
                shown = str_slice(s, i + 1, s.len - i - 1);
                break;
            }
        }
    }
    buf_put(out, shown);
    buf_drop(&slashed);
}

str tmail_version(void) {
    str tag = buildinfo_tag();
    return tag.len > 0 ? tag : STR("0.2.24-dev");
}

// --- Lines --------------------------------------------------------------------------------------

// A line's fields, their numbers written into the line's own room.
struct log_fields {
    struct logline_field items[8];
    size_t count;
    char numbers[8][24];
};

static void log_word(struct log_fields *f, str key, str word) {
    f->items[f->count] = (struct logline_field){key, word};
    f->count++;
}

static void log_number(struct log_fields *f, str key, int64_t n) {
    char *room = f->numbers[f->count];
    int len = snprintf(room, sizeof f->numbers[0], "%lld", (long long)n);
    f->items[f->count] = (struct logline_field){key, {room, (size_t)len}};
    f->count++;
}

static void log_account(struct log_fields *f, size_t account) {
    if (account != TMAIL_NO_ACCOUNT) {
        log_number(f, STR("account"), (int64_t)account);
    }
}

// The class's fields: class, then its kind, code or number.
static void log_class(struct log_fields *f, struct tmail_class c) {
    str key = STR("");
    str name = STR("other");
    switch (c.kind) {
    case tmail_class_timeout:
        name = STR("timeout");
        break;
    case tmail_class_connection_lost:
        name = STR("connection-lost");
        break;
    case tmail_class_io:
        name = STR("io");
        key = STR("kind");
        break;
    case tmail_class_tls:
        name = STR("tls");
        key = STR("kind");
        break;
    case tmail_class_login_refused:
        name = STR("login-refused");
        key = STR("code");
        break;
    case tmail_class_need_password:
        name = STR("need-password");
        break;
    case tmail_class_sign_in_again:
        name = STR("sign-in-again");
        break;
    case tmail_class_sign_in_refused:
        name = STR("sign-in-refused");
        key = STR("code");
        break;
    case tmail_class_http:
        name = STR("http");
        key = STR("status");
        break;
    case tmail_class_server_refused:
        name = STR("server-refused");
        key = STR("code");
        break;
    case tmail_class_smtp:
        name = STR("smtp");
        key = STR("code");
        break;
    case tmail_class_protocol:
        name = STR("protocol");
        break;
    case tmail_class_agent:
        name = STR("agent");
        key = STR("kind");
        break;
    case tmail_class_keychain:
        name = STR("keychain");
        break;
    case tmail_class_palette:
        name = STR("palette");
        key = STR("kind");
        break;
    case tmail_class_store:
        name = STR("store");
        key = STR("sqlite");
        break;
    case tmail_class_other:
        name = STR("other");
        break;
    }
    log_word(f, STR("class"), name);
    if (c.kind == tmail_class_io) {
        // An I/O error always says its kind; then the OS's code, if any.
        log_word(f, STR("kind"), c.word.len > 0 ? c.word : STR("Other"));
        if (c.has_number) {
            log_number(f, STR("os"), c.number);
        }
        return;
    }
    if (key.len == 0) {
        return;
    }
    if (c.word.len > 0) {
        log_word(f, key, c.word);
    } else if (c.has_number) {
        log_number(f, key, c.number);
    }
}

static void log_failure(struct log_fields *f, str op, size_t account, struct tmail_class class) {
    log_word(f, STR("op"), op);
    log_account(f, account);
    log_class(f, class);
}

// One line: to stdout for the session, else to the log once it's opened, else nowhere.
static void log_write(enum logline_level level, str event, const struct log_fields *f) {
    switch (atomic_load(&log_where)) {
    case 1:
        logline_log(&log_file, level, event, f->items, f->count);
        return;
    case 2: {
        struct buf line;
        buf_init(&line, alloc_heap());
        logline_format(&line, logline_now(), platform_process_id(), level, event, f->items, f->count);
        buf_put_byte(&line, '\n');
        struct error err;
        // A line that can't be written is skipped, as logline skips one.
        (void)platform_stdout_write(buf_str(&line), &err);
        buf_drop(&line);
        return;
    }
    default:
        return;
    }
}

// Makes the log in data_dir if it's not there, and has logline add to it from now on.
STATUS static enum status log_start(str data_dir, struct error *err) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, data_dir, STR(TMAIL_LOG_FILE));
    struct platform_file file;
    if (platform_file_open(buf_str(&path), platform_open_append, &file, err) != status_ok) {
        buf_drop(&path);
        return status_failed;
    }
    platform_file_close(&file);
    int expected = 0;
    if (atomic_compare_exchange_strong(&log_where, &expected, -1)) {
        logline_logger_open(&log_file, buf_str(&path));
        atomic_store(&log_where, 1);
    }
    buf_drop(&path);
    return status_ok;
}

enum status tmail_log_open(str data_dir, size_t accounts, struct error *err) {
    if (log_start(data_dir, err) != status_ok) {
        return status_failed;
    }
    struct log_fields f = {0};
    log_word(&f, STR("version"), tmail_version());
    log_number(&f, STR("accounts"), (int64_t)accounts);
    log_write(logline_level_info, STR("start"), &f);
    return status_ok;
}

enum status tmail_log_join(str data_dir, struct error *err) {
    return log_start(data_dir, err);
}

void tmail_log_to_stdout(size_t accounts) {
    atomic_store(&log_where, 2);
    struct log_fields f = {0};
    log_word(&f, STR("mode"), STR("session"));
    log_word(&f, STR("version"), tmail_version());
    log_number(&f, STR("accounts"), (int64_t)accounts);
    log_write(logline_level_info, STR("start"), &f);
}

void tmail_log_close(void) {
    int was = atomic_exchange(&log_where, 0);
    if (was == 1) {
        logline_close(&log_file);
    }
}

void tmail_log_note(str text, size_t account) {
    struct log_fields f = {0};
    log_account(&f, account);
    log_write(logline_level_info, text, &f);
}

void tmail_log_warning(str text, size_t account) {
    struct log_fields f = {0};
    log_account(&f, account);
    log_write(logline_level_warn, text, &f);
}

void tmail_log_counted(str text, size_t account, size_t kept, size_t placed, size_t gone) {
    struct log_fields f = {0};
    log_number(&f, STR("account"), (int64_t)account);
    log_number(&f, STR("kept"), (int64_t)kept);
    log_number(&f, STR("placed"), (int64_t)placed);
    log_number(&f, STR("gone"), (int64_t)gone);
    log_write(logline_level_info, text, &f);
}

void tmail_log_stopped(void) {
    struct log_fields f = {0};
    log_write(logline_level_info, STR("stop"), &f);
}

void tmail_log_failed(str op, size_t account, struct tmail_class class) {
    struct log_fields f = {0};
    log_failure(&f, op, account, class);
    log_write(logline_level_error, STR("failed"), &f);
}

void tmail_log_crashed(str file, uint32_t line, uint32_t column, bool contained) {
    struct buf at;
    buf_init(&at, alloc_heap());
    tmail_source_file(file, &at);
    char place[32];
    int len = snprintf(place, sizeof place, ":%u:%u", line, column);
    buf_put(&at, (str){place, (size_t)len});
    struct log_fields f = {0};
    log_word(&f, STR("at"), buf_str(&at));
    log_write(logline_level_error, contained ? STR("contained-panic") : STR("crash"), &f);
    buf_drop(&at);
}

void tmail_log_failure_line(str op, size_t account, struct tmail_class class, struct buf *out) {
    struct log_fields f = {0};
    log_failure(&f, op, account, class);
    struct buf line;
    buf_init(&line, alloc_heap());
    logline_format(&line, (struct logline_time){0}, 1, logline_level_error, STR("failed"), f.items, f.count);
    // Past "<time> pid=1 ": the level, the event and the fields.
    str s = buf_str(&line);
    size_t spaces = 0;
    size_t at = 0;
    while (at < s.len && spaces < 2) {
        if (s.ptr[at] == ' ') {
            spaces++;
        }
        at++;
    }
    buf_put(out, str_slice(s, at, s.len - at));
    buf_drop(&line);
}

// --- Links --------------------------------------------------------------------------------------

struct tmail_link tmail_link_new(size_t account) {
    return (struct tmail_link){.account = account};
}

void tmail_link_failed(struct tmail_link *link, str op, struct tmail_class class) {
    if (link->down && tmail_class_eq(link->class, class)) {
        return;
    }
    link->down = true;
    link->class = class;
    tmail_log_failed(op, link->account, class);
}

void tmail_link_back(struct tmail_link *link) {
    if (link->down) {
        link->down = false;
        struct log_fields f = {0};
        log_account(&f, link->account);
        log_write(logline_level_info, STR("recovered"), &f);
    }
}
