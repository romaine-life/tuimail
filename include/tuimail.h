// tuimail: email in your terminal. This header is its engine, as the Rust's lib.rs made it public
// for tuimail's session (romaine-life/tuimail-session, outside the world, TUI-21): text from other
// people made safe (text.c), the log (logfile.c), and, as the port goes on (ORD-362), accounts,
// secrets, sign-in, the workers, IMAP, TLS and HTTP, reading and writing mail, the store and the
// relay's wire. The app itself is src/tmail.h's.
#ifndef TMAIL_ENGINE_H
#define TMAIL_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"

// --- Lists of pieces ------------------------------------------------------------------------------

// A list of str, each a piece of some text the caller owns (DECL_PUSH adds to it).
struct tmail_strs {
    struct allocator *a;
    str *items;
    size_t len;
    size_t cap;
};
void tmail_strs_drop(struct tmail_strs *list);

// A list of owned strings: the Rust's Vec<String>.
struct tmail_bufs {
    struct allocator *a;
    struct buf *items;
    size_t len;
    size_t cap;
};
void tmail_bufs_drop(struct tmail_bufs *list);
// Appends a copy of s, from the list's allocator (a when it has none yet).
void tmail_bufs_push(struct tmail_bufs *list, str s, struct allocator *a);

// --- Text from other people (text.c) ----------------------------------------------------------------
//
// Everything in a message (names, subjects, bodies, file names) comes from its sender, so it is
// cleaned before it is shown or copied. Text is UTF-8; a byte that isn't is read as U+FFFD.

// The next character of s at *at, moving *at past it.
uint32_t tmail_utf8_next(str s, size_t *at);
// Appends c as UTF-8.
void tmail_utf8_put(struct buf *out, uint32_t c);
// Rust's char::is_control: C0, DEL and C1.
bool tmail_is_control(uint32_t c);
// Rust's char::is_whitespace (Unicode's White_Space).
bool tmail_is_whitespace(uint32_t c);
// A character left out of text from mail: controls other than line breaks and tabs, bidi
// overrides and isolates and marks, invisible fillers and zero-width characters (not joiners or
// variation selectors, which emoji need), the line and paragraph separators, and kitty's image
// placeholder.
bool tmail_is_hidden(uint32_t c);
// text without the characters tmail_is_hidden leaves out, appended to out.
void tmail_clean(str text, struct buf *out);
// text cleaned, on one line (every run of whitespace one space), and at most max characters,
// ending with "…" if cut; appended to out.
void tmail_one_line(str text, size_t max, struct buf *out);
// The first n characters of text.
str tmail_first_chars(str text, size_t n);
// The columns text takes on screen, as ix/tui draws it: by grapheme, a halfwidth sound mark as the
// column it takes, a grapheme with a control character as none.
size_t tmail_cols(str text);
// text wrapped to width columns at spaces, a word longer than a line cut where it has to be: the
// pieces of text itself, each line break kept, without the spaces a line ends at. out is emptied
// first.
void tmail_wrap(str text, size_t width, struct tmail_strs *out);

// --- The log (logfile.c) ----------------------------------------------------------------------------
//
// tuimail.log in the data folder: what failed, on which account, and of what kind. Other readers
// may see it, so it holds no mail: an error's own text is never written, only its class (static
// words and numbers). An account is its place in accounts.toml, from 1. Each line is logline's;
// nothing is written until tmail_log_open, tmail_log_join or tmail_log_to_stdout.

#define TMAIL_LOG_FILE "tuimail.log"
// Where logline moves the log past 1 MiB.
#define TMAIL_LOG_OLD_FILE "tuimail.log.old"
// No account: the Rust's None.
#define TMAIL_NO_ACCOUNT SIZE_MAX

// What sort of failure it was.
enum tmail_class_kind : uint8_t {
    tmail_class_timeout,
    tmail_class_connection_lost,
    tmail_class_io,              // word: the kind (Rust's io::ErrorKind's name); number: the OS's code, if any
    tmail_class_tls,             // word: certificate or handshake
    tmail_class_login_refused,   // word: the IMAP response code, if one of the known ones
    tmail_class_need_password,
    tmail_class_sign_in_again,   // the refresh token is no good any more
    tmail_class_sign_in_refused, // word: the provider's error, if one of the known ones, else unknown
    tmail_class_http,            // number: the status
    tmail_class_server_refused,  // word: as login_refused
    tmail_class_smtp,            // number: the reply's code
    tmail_class_protocol,        // the server isn't speaking its protocol
    tmail_class_agent,           // word: not-listening, not-yours or too-long
    tmail_class_keychain,
    tmail_class_palette,         // word: refused
    tmail_class_store,           // number: SQLite's extended result code, if any
    tmail_class_other,
};

// A class: its kind, and a static word or a number where its kind has one. Never text from
// outside: word is always one of this program's own.
struct tmail_class {
    int64_t number;
    str word;
    enum tmail_class_kind kind;
    bool has_number;
};
#define TMAIL_CLASS(k) ((struct tmail_class){.kind = tmail_class_##k})
struct tmail_class tmail_class_word(enum tmail_class_kind kind, str word);
struct tmail_class tmail_class_number(enum tmail_class_kind kind, int64_t number);
bool tmail_class_eq(struct tmail_class a, struct tmail_class b);

// An error whose text is for the screen and whose class is for the log: what tuimail's own
// failing calls fill in.
struct tmail_err {
    struct tmail_class class;
    struct error e;
};
// Sets both.
[[gnu::format(printf, 3, 4)]] void tmail_fail(struct tmail_err *err, struct tmail_class class, const char *format,
                                               ...);
// A failure another component reported in e, classed as other.
void tmail_fail_from(struct tmail_err *err, struct tmail_class class, const struct error *e);
str tmail_err_text(const struct tmail_err *err);

// The IMAP response code (RFC 5530's and the like) in a server's words, when it is a known one;
// empty otherwise. Compared, never copied: what's logged is one of these, never the words.
str tmail_imap_code(str words);
// The provider's OAuth error when it's a known one (RFC 6749's and Google's), else "unknown".
str tmail_oauth_error(str error);
// A source file as a crash names it, without the folders it was built in.
void tmail_source_file(str file, struct buf *out);

// Starts the log in data_dir, saying so ("start version=... accounts=n"). A failure means it can't
// be written, which the app says on the screen.
STATUS enum status tmail_log_open(str data_dir, size_t accounts, struct error *err);
// Starts the log without a word: for `tuimail mcp`, which agents start often.
STATUS enum status tmail_log_join(str data_dir, struct error *err);
// Starts the log on stdout, saying so: for the session, whose pod's output is its log.
void tmail_log_to_stdout(size_t accounts);
// Writes nothing more (tests, and the process's end).
void tmail_log_close(void);
// An event of static words, and its account if it has one.
void tmail_log_note(str text, size_t account);
// tmail_log_note at warn: something refused or left out.
void tmail_log_warning(str text, size_t account);
// What an account's archive pass did.
void tmail_log_counted(str text, size_t account, size_t kept, size_t placed, size_t gone);
void tmail_log_stopped(void);
// That op failed, by its class.
void tmail_log_failed(str op, size_t account, struct tmail_class class);
// Where a crash happened, never its message: "crash", or "contained-panic" when caught.
void tmail_log_crashed(str file, uint32_t line, uint32_t column, bool contained);
// The words of the line a failure would make, without the time and pid: for tests.
void tmail_log_failure_line(str op, size_t account, struct tmail_class class, struct buf *out);

// One connection, and its account if it has one: a failure that keeps coming back is written once,
// and when it ends.
struct tmail_link {
    size_t account;
    bool down;
    struct tmail_class class;
};
struct tmail_link tmail_link_new(size_t account);
void tmail_link_failed(struct tmail_link *link, str op, struct tmail_class class);
void tmail_link_back(struct tmail_link *link);

// This build's version: the release tag, or Cargo's version with -dev for a local build.
str tmail_version(void);

#endif
