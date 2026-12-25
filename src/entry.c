// The entry (lib.rs's run and start): what the arguments ask for, `--check`, `--help`, and tuimail
// itself. main.c is this repo's program; in the world the tuimail role calls tmail_main.
#include "app.h"

#include <mbedtls/platform_util.h>
#include <one_copy.h>
#include <stdatomic.h>

#include "bring.h"
#include "language.h"
#include "platform/file.h"
#include "platform/tty.h"

static atomic_bool start_world_open;

bool tmail_entry_world_claim(void) {
    return !atomic_exchange(&start_world_open, true);
}

void tmail_entry_world_let_go(void) {
    atomic_store(&start_world_open, false);
}

// How Rust's Debug wrote an account's Security, which --check prints.
static str security_shown(enum tmail_security s) {
    switch (s) {
    case tmail_security_tls:
        return STR("Tls");
    case tmail_security_starttls:
        return STR("Starttls");
    case tmail_security_none:
        return STR("None");
    }
    return STR("Tls");
}

// Writes to stdout, through platform, which writes to the stream the command's starter handed it
// (the shell's view, a pipe) or the process's own (kb c-world-shell-children-and-move). A reader
// that stops early (`tuimail --help | head -1`) is fine.
static void print(str text) {
    struct error ignored;
    (void)platform_stdout_write(text, &ignored);
}

static void print_error(str text) {
    struct buf line;
    buf_init(&line, alloc_heap());
    buf_format(&line, "Error: %.*s\n", (int)text.len, text.ptr);
    struct error ignored;
    (void)platform_stderr_write(buf_str(&line), &ignored);
    buf_drop(&line);
}

bool tmail_entry_parse(const str *args, size_t n, enum tmail_entry *out, struct buf *error) {
    *out = tmail_entry_run;
    if (n == 0) {
        return true;
    }
    str first = args[0];
    size_t bad = n; // the argument tuimail doesn't know, when below n
    if (str_eq(first, STR("--check"))) {
        *out = tmail_entry_check;
    } else if (str_eq(first, STR("release-ready"))) {
        // at-update's, after it installs a release: the open tuimail is told, and restarts onto
        // it when that loses nothing.
        *out = tmail_entry_release_ready;
        if (n >= 2) {
            bad = 1;
        }
    } else if (str_eq(first, STR("archive")) && n >= 2) {
        *out = tmail_entry_archive;
        bad = n > 2 ? 2 : n;
    } else if (str_eq(first, STR("-h")) || str_eq(first, STR("--help"))) {
        *out = tmail_entry_help;
    } else if (str_eq(first, STR("-V")) || str_eq(first, STR("--version"))) {
        *out = tmail_entry_version;
    } else {
        bad = 0; // the Rust's --demo too (ORD-362)
    }
    if (bad >= n) {
        return true;
    }
    struct buf shown;
    buf_init(&shown, error->a);
    tmail_clean(args[bad], &shown);
    buf_format(error, "unknown argument \"%.*s\"; see tuimail --help", (int)shown.len, shown.ptr);
    buf_drop(&shown);
    return false;
}

void tmail_help_text(str data_dir, struct buf *out) {
    str version = tmail_version();
    buf_format(out, "tuimail %.*s\n", (int)version.len, version.ptr);
    buf_put(out, STR("Email in your terminal: IMAP to read, SMTP to send, with arrow keys or\n"
                     "vim keys.\n"
                     "\n"
                     "Usage: tuimail [-h | --help] [-V | --version] [--check]\n"
                     "       tuimail release-ready\n"
                     "       tuimail archive <a copy of the old session's session.db>\n"
                     "\n"
                     "Inside the app, ? lists the keys and q quits. Accounts are ix's\n"
                     "secret home/tuimail/accounts (an accounts.toml's text); --check says what\n"
                     "tuimail found.\n"
                     "\n"
                     "AI agents (Claude Code in ix) read and sort your mail through the\n"
                     "tuimail you have open, once AI agents is on in its settings. Agents can\n"
                     "mark, star, tag, move and move to Trash; each change shows, can be undone\n"
                     "with z, and asks you first unless you turn that off. Nothing is deleted\n"
                     "or sent.\n"
                     "\n"
                     "tuimail release-ready tells the tuimail you have open that a new release\n"
                     "is installed: it restarts onto it once nothing is being written or on\n"
                     "its way and its window isn't the one in front. The installer runs it.\n"
                     "\n"
                     "tuimail archive puts the mail your old session kept, but its bulk mail,\n"
                     "in the archive here. It only reads the copy, and what is here already\n"
                     "stays as it is, so it can be run again.\n"
                     "\n"
                     "Sign-ins are kept by ix's secrets, the same on each PC, and the\n"
                     "settings changed with ? in tuimail's save. A cache of your mail is\n"
                     "kept only on this computer, in:\n"));
    struct buf shown;
    buf_init(&shown, out->a);
    tmail_shown(data_dir, &shown);
    buf_format(out, "  %.*s\n", (int)shown.len, shown.ptr);
    buf_drop(&shown);
    buf_put(out, STR("tuimail.log there says what failed and when, with no mail in it, and\n"
                     "calls accounts by the numbers --check gives them.\n"));
}

// An account's password line, as --check says it.
static void check_password(const struct tmail_account *a, struct buf *out) {
    enum tmail_provider p = tmail_oauth_provider_for(a);
    if (p != tmail_provider_none && tmail_oauth_built_in(a)) {
        str name = tmail_provider_name(p);
        if (a->password == tmail_password_keychain) {
            buf_format(out, "signs in with %.*s (kept in ix's secrets)", (int)name.len, name.ptr);
        } else {
            buf_format(out, "signs in with %.*s (each start)", (int)name.len, name.ptr);
        }
        return;
    }
    if (a->auth == tmail_auth_oauth2) {
        buf_put(out, STR("OAuth2 token from password_command"));
        return;
    }
    switch (a->password) {
    case tmail_password_keychain:
        buf_put(out, STR("keychain"));
        break;
    case tmail_password_ask:
        buf_put(out, STR("asked"));
        break;
    case tmail_password_command:
        buf_put(out, STR("password_command"));
        break;
    }
}

void tmail_check_text(str data_dir, const struct tmail_account *accounts, size_t n, const struct tmail_bufs *warnings,
                      bool keychain, struct buf *out) {
    struct allocator *a = out->a;
    str version = tmail_version();
    struct buf dir;
    buf_init(&dir, a);
    tmail_shown(data_dir, &dir);
    struct buf log_path;
    buf_init(&log_path, a);
    platform_path_join(&log_path, data_dir, STR(TMAIL_LOG_FILE));
    struct buf log;
    buf_init(&log, a);
    tmail_shown(buf_str(&log_path), &log);
    buf_format(out, "tuimail %.*s\ndata folder  %.*s\nlog          %.*s\nsign-ins     %s\n", (int)version.len,
               version.ptr, (int)dir.len, dir.ptr, (int)log.len, log.ptr,
               keychain ? "ix's secrets" : "none: accounts sign in again at each start");
    buf_drop(&log);
    buf_drop(&log_path);
    buf_drop(&dir);
    if (n == 0) {
        buf_put(out, STR("accounts     none yet: ix has no home/tuimail/accounts, or it has none\n"));
    }
    for (size_t i = 0; i < n; i++) {
        const struct tmail_account *acc = &accounts[i];
        struct buf name;
        buf_init(&name, a);
        tmail_account_shown_name(acc, &name);
        struct buf email;
        buf_init(&email, a);
        tmail_one_line(buf_str(&acc->email), 80, &email);
        struct buf host;
        buf_init(&host, a);
        tmail_one_line(buf_str(&acc->host), 80, &host);
        struct buf smtp_host;
        buf_init(&smtp_host, a);
        tmail_one_line(buf_str(&acc->smtp_host), 80, &smtp_host);
        struct buf password;
        buf_init(&password, a);
        check_password(acc, &password);
        str security = security_shown(acc->security);
        str smtp_security = security_shown(acc->smtp_security);
        buf_format(out,
                   "account %-4zu %.*s <%.*s>\n             %s %.*s:%u (%.*s), sending %.*s:%u (%.*s), password: "
                   "%.*s\n",
                   i + 1, (int)name.len, name.ptr, (int)email.len, email.ptr,
                   acc->protocol == tmail_protocol_pop3 ? "POP3" : "IMAP", (int)host.len, host.ptr,
                   (unsigned)tmail_account_port(acc), (int)security.len, security.ptr, (int)smtp_host.len,
                   smtp_host.ptr, (unsigned)tmail_account_smtp_port(acc), (int)smtp_security.len, smtp_security.ptr,
                   (int)password.len, password.ptr);
        buf_drop(&password);
        buf_drop(&smtp_host);
        buf_drop(&host);
        buf_drop(&email);
        buf_drop(&name);
    }
    for (size_t i = 0; i < warnings->len; i++) {
        buf_format(out, "warning      %.*s\n", (int)warnings->items[i].len, warnings->items[i].ptr);
    }
}

// The old session's archive, from a copy of its store (session.c).
static int run_archive(str path) {
    uint8_t key[TMAIL_SESSION_KEY];
    struct tmail_session_brought got = {0};
    struct error err;
    enum status s = tmail_session_key(key, &err);
    if (s == status_ok) {
        const struct lang_line line = tmail_line();
        s = tmail_session_bring(&line, path, key, print, &got, &err);
    }
    mbedtls_platform_zeroize(key, sizeof key);
    struct buf said;
    buf_init(&said, alloc_heap());
    buf_format(&said,
               "%zu messages read: %zu for the archive (%zu records new here, one for each account a message is in), "
               "%zu bulk mail and %zu in no account left in the store; %s\n",
               got.read, got.kept, got.put, got.bulk, got.unplaced,
               got.logged ? "with its log" : "no log (session.db-wal) was beside it");
    if (got.read > 0) {
        print(buf_str(&said));
    }
    buf_drop(&said);
    if (s != status_ok) {
        print_error(str_from(err.text));
        return 1;
    }
    return 0;
}

// The commands that never take the terminal: help, the version and release-ready.
static int run_command(enum tmail_entry entry) {
    struct allocator *a = alloc_heap();
    if (entry == tmail_entry_version) {
        str version = tmail_version();
        struct buf line;
        buf_init(&line, a);
        buf_format(&line, "tuimail %.*s\n", (int)version.len, version.ptr);
        print(buf_str(&line));
        buf_drop(&line);
        return 0;
    }
    struct buf data_dir;
    buf_init(&data_dir, a);
    struct error err;
    // Help only names the folder; the others use it.
    enum status s = entry == tmail_entry_help ? tmail_data_dir(&data_dir, &err) : tmail_config_load(&data_dir, &err);
    if (s != status_ok) {
        print_error(str_from(err.text));
        buf_drop(&data_dir);
        return 1;
    }
    if (entry == tmail_entry_help) {
        struct buf out;
        buf_init(&out, a);
        tmail_help_text(buf_str(&data_dir), &out);
        print(buf_str(&out));
        buf_drop(&out);
    } else {
        print(tmail_release_tell(buf_str(&data_dir)));
    }
    buf_drop(&data_dir);
    return 0;
}

// The cache kept before the records, read in once; one that can't be is tried again next start.
static bool start_import(struct tmail_store *store, str dir, struct tmail_err *err) {
    struct buf old;
    buf_init(&old, alloc_heap());
    platform_path_join(&old, dir, STR("tuimail.db"));
    bool ok = tmail_store_import_old(store, buf_str(&old), err) == status_ok;
    buf_drop(&old);
    if (!ok) {
        tmail_log_failed(STR("importing the old cache"), TMAIL_NO_ACCOUNT, err->class);
    }
    return ok;
}

// Where the person was and what they were writing before a release or a crash (saved.c).
static void start_restore(struct tmail_app *app) {
    struct error unsaved;
    if (tmail_saved_open(app, STR(""), &unsaved) != status_ok) {
        tmail_log_failed(STR("opening the save"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
        tmail_app_error(app, STR("Another tuimail holds the save: where you are won't be kept"));
    }
}

static void start_accounts_came(void *events) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_accounts);
    tmail_app_post(events, e);
}

// The accounts there are now, for a window that started without one: a PC where tuimail wasn't used before gets them
// from home a moment after its first window looked for them, or once home can be reached.
static void start_accounts(struct tmail_app *app) {
    struct tmail_accounts came;
    struct tmail_bufs warnings;
    struct error err;
    if (tmail_accounts_load(&came, &warnings, app->a, &err) != status_ok) {
        tmail_app_error(app, str_from(err.text));
        return;
    }
    for (size_t i = 0; i < came.len; i++) {
        (void)tmail_app_add_account(app, &came.items[i]);
    }
    if (warnings.len > 0) {
        tmail_app_error(app, buf_str(&warnings.items[0]));
    }
    tmail_bufs_drop(&warnings);
    tmail_accounts_drop(&came);
}

// tuimail itself, on the terminal: settings are moved in.
static int start_app(const struct buf *data_dir, struct tmail_settings *settings, const struct tmail_accounts *accounts,
                     const struct tmail_bufs *warnings, bool keychain) {
    struct allocator *a = alloc_heap();
    str dir = buf_str(data_dir);
    struct error err;
    struct buf unlogged;
    buf_init(&unlogged, a);
    if (tmail_log_open(dir, accounts->len, &err) != status_ok) {
        buf_format(&unlogged, "%s: %s", TMAIL_LOG_FILE, err.text);
    }
    // The cache is tuimail's database, asked over ix's line to it (tmail_line_set).
    struct tmail_limit *limit = tmail_limit_new();
    struct tmail_store store = {.limit = limit};
    struct tmail_err terr;
    // One that can't be asked yet (a PC just started, home away) is waited for in the window, which says so.
    const bool away = tmail_store_open(&store, &terr) != status_ok;
    if (away) {
        tmail_log_failed(STR("opening the cache"), TMAIL_NO_ACCOUNT, terr.class);
    }
    struct tmail_err imported;
    store.limit = nullptr; // the old cache is many asks, each as long as it takes
    bool import_failed = !away && !start_import(&store, dir, &imported);
    store.limit = limit;
    // Piped, or from a script: there'd be nothing to draw on. In the world's process it draws in its
    // pane, which has no terminal (tui_init_native says where).
    if (lang_world_current() == nullptr && (!platform_tty_is_terminal() || !platform_tty_stdout_is_terminal())) {
        print_error(STR("tuimail needs a terminal to run in (tuimail --help says more)"));
        tmail_limit_free(limit);
        decl_drop(&tmail_settings_decl, settings);
        buf_drop(&unlogged);
        return 1;
    }
    struct tmail_app app;
    tmail_app_init(&app, a, &store, settings, accounts->items, accounts->len, keychain, &dir, false);
    // What was saved is laid over the mail only once it is there.
    app.home_first = start_import;
    app.home_back = start_restore;
    app.home_accounts = start_accounts;
    if (away) {
        tmail_one_line(tmail_err_text(&terr), 300, &app.list_why);
    } else if (accounts->len > 0) {
        start_restore(&app);
    }
    if (accounts->len == 0) {
        tmail_accounts_await(start_accounts_came, app.events);
        if (tmail_accounts_here()) { // they came as this began
            start_accounts_came(app.events);
        }
    }
    // What can't be said before the app is up: the first of them, as an error.
    struct buf note;
    buf_init(&note, a);
    if (warnings->len > 0) {
        buf_put(&note, buf_str(&warnings->items[0]));
    } else if (unlogged.len > 0) {
        buf_put(&note, buf_str(&unlogged));
    }
    if (note.len == 0 && import_failed) {
        buf_format(&note, "%.*s: it's tried again at the next start", (int)tmail_err_text(&imported).len,
                   tmail_err_text(&imported).ptr);
    }
    if (note.len > 0) {
        tmail_app_error(&app, buf_str(&note));
    }
    buf_drop(&note);
    buf_drop(&unlogged);
    // When it runs in a pane of a world, the world's move to it restarts it too.
    struct tmail_world_moves *moves = tmail_world_follow(app.events);
    enum status s = tmail_run(&app, &err);
    tmail_world_stop(moves);
    bool restart = app.restart;
    struct buf moving;
    buf_init(&moving, a);
    buf_put(&moving, buf_str(&app.release.moving));
    tmail_accounts_await(nullptr, nullptr); // before what it is told on goes
    tmail_app_drop(&app);
    tmail_limit_free(limit);
    if (s != status_ok) {
        tmail_log_failed(STR("running"), TMAIL_NO_ACCOUNT, TMAIL_CLASS(other));
    }
    tmail_log_stopped();
    if (s != status_ok) {
        print_error(str_from(err.text));
        buf_drop(&moving);
        return 1;
    }
    if (restart && moving.len > 0) {
        // The world's move: this pane starts tuimail again (the move brings the new build's).
        enum status r = tmail_respawn_onto(&err);
        buf_drop(&moving);
        if (r != status_ok) {
            print_error(str_from(err.text));
            return 1;
        }
        return 0;
    }
    buf_drop(&moving);
    // at-tmux starts the pane again on this code, on the new release.
    return restart ? TMAIL_RESTART_EXIT_CODE : 0;
}

// What can fail does so before the terminal is taken over, so errors print as normal text. The
// exit code: 0, 1 for an error (said on stderr), TMAIL_RESTART_EXIT_CODE to restart onto a new
// release.
// The one copy let go: one-copy's lock, or in the world the process's.
static void start_release(bool held, bool world_held, struct one_copy_lock *lock) {
    if (held) {
        one_copy_drop(lock);
    }
    if (world_held) {
        tmail_entry_world_let_go();
    }
}

static int start(bool check) {
    struct allocator *a = alloc_heap();
    struct buf data_dir;
    buf_init(&data_dir, a);
    struct error err;
    if (tmail_config_load(&data_dir, &err) != status_ok) {
        print_error(str_from(err.text));
        buf_drop(&data_dir);
        return 1;
    }
    // One mail app at a time (FP-17): a second one says "tuimail is already open" and ends 1
    // before it reads or opens anything but its folder, never ending the process, which in the
    // world is every app's (kb c-world-is-one-process). --check and the commands run beside it.
    // Let go when the app closes, so the world's next run opens. In the world's process the one copy
    // is the process's, as spt's is: a move's new build starts it while the old build, which would
    // still hold one-copy's lock, hasn't ended (ORD-1037).
    struct one_copy_lock lock;
    bool held = false;
    bool world_held = false;
    if (!check && lang_world_current() != nullptr) {
        if (!tmail_entry_world_claim()) {
            struct error ignored;
            (void)platform_stderr_write(STR("tuimail is already open\n"), &ignored);
            buf_drop(&data_dir);
            return 1;
        }
        world_held = true;
    } else if (!check) {
        if (!one_copy_claim_or_say(STR("tuimail"), (struct one_copy_place){.folder = buf_str(&data_dir)}, &lock)) {
            buf_drop(&data_dir);
            return 1;
        }
        held = true;
    }
    // The settings' defaults; those changed on the settings tab come with the save (saved.c).
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    struct tmail_accounts accounts = {0};
    struct tmail_bufs warnings = {0};
    if (tmail_accounts_load(&accounts, &warnings, a, &err) != status_ok) {
        print_error(str_from(err.text));
        decl_drop(&tmail_settings_decl, &settings);
        buf_drop(&data_dir);
        start_release(held, world_held, &lock);
        return 1;
    }
    // Sign-ins are kept by ix/secrets, which is always there.
    bool keychain = true;
    int code = 0;
    if (check) {
        struct buf out;
        buf_init(&out, a);
        tmail_check_text(buf_str(&data_dir), accounts.items, accounts.len, &warnings, keychain, &out);
        print(buf_str(&out));
        buf_drop(&out);
        decl_drop(&tmail_settings_decl, &settings);
    } else {
        code = start_app(&data_dir, &settings, &accounts, &warnings, keychain);
    }
    tmail_bufs_drop(&warnings);
    tmail_accounts_drop(&accounts);
    buf_drop(&data_dir);
    start_release(held, world_held, &lock);
    return code;
}

int tmail_main(const str *args, size_t count) {
    struct allocator *a = alloc_heap();
    enum tmail_entry entry;
    struct buf error;
    buf_init(&error, a);
    if (!tmail_entry_parse(args, count, &entry, &error)) {
        print_error(buf_str(&error));
        buf_drop(&error);
        return 1;
    }
    buf_drop(&error);
    int code = 0;
    switch (entry) {
    case tmail_entry_run:
        code = start(false);
        break;
    case tmail_entry_check:
        code = start(true);
        break;
    case tmail_entry_archive:
        code = run_archive(args[1]);
        break;
    case tmail_entry_help:
    case tmail_entry_version:
    case tmail_entry_release_ready:
        code = run_command(entry);
        break;
    }
    return code;
}

int tmail_world_run(const str *args, size_t count) {
    return tmail_main(args, count);
}

int tmail_world_typed_run(const struct lang_app_run *run) {
    if (lang_app_run_get_tuimail_window(run) == nullptr) {
        print_error(STR("not a run of tuimail's"));
        return 2;
    }
    return start(false);
}
