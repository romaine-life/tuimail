// tuimail: email in your terminal. This header is its engine, as the Rust's lib.rs made it public:
// text from other people made safe (text.c), the log (logfile.c), and, as the port goes on
// (ORD-362), accounts, secrets, sign-in, IMAP, TLS and HTTP, reading and writing mail
// and the store. The app's own parts are src/tmail.h's; the app, as ix/ix's table runs it in the
// world's one process (kb c-world-is-one-process), is tmail_world_run below.
#ifndef TMAIL_ENGINE_H
#define TMAIL_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"
#include "base/utf8.h"
#include "decl.h"
#include "language.h"
#include "language/line.h"
#include "netclient.h"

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
// cleaned before it is shown or copied. Text is UTF-8, read with ix/base (base/utf8.h): a byte that isn't
// is read as U+FFFD.

// Rust's char::is_control: C0, DEL and C1.
bool tmail_is_control(uint32_t c);
// Rust's char::is_whitespace (Unicode's White_Space): base's utf8_is_space.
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
// text without the whitespace (Rust's char::is_whitespace) at either end: str::trim.
str tmail_trim(str text);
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
    tmail_class_store,           // tuimail's records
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
// Puts context before err's text, "context: text", as anyhow's context shows; the class stays.
void tmail_err_context(struct tmail_err *err, str context);

// The IMAP response code (RFC 5530's and the like) in a server's words, when it is a known one;
// empty otherwise. Compared, never copied: what's logged is one of these, never the words.
str tmail_imap_code(str words);
// The provider's OAuth error when it's a known one (RFC 6749's and Google's), else "unknown".
str tmail_oauth_error(str error);
// A source file as a crash names it, without the folders it was built in.
void tmail_source_file(str file, struct buf *out);

// Starts the log in data_dir for good (a command typed beside the open mail is a run of the same process), saying so ("start version=... accounts=n"). A failure means it can't
// be written, which the app says on the screen.
STATUS enum status tmail_log_open(str data_dir, size_t accounts, struct error *err);
// Starts the log without a word: for a command that runs beside the open tuimail.
STATUS enum status tmail_log_join(str data_dir, struct error *err);
// An event of static words, and its account if it has one.
void tmail_log_note(str text, size_t account);
// tmail_log_note at warn: something refused or left out.
void tmail_log_warning(str text, size_t account);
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

// --- The data folder and its files (config.c) --------------------------------------------------------
//
// The cache, the log and the agents' socket live in one folder: platform's local app
// data folder for tuimail (%LOCALAPPDATA%\tuimail on Windows, $XDG_DATA_HOME/tuimail or
// ~/.local/share/tuimail on Linux, ~/Library/Application Support/tuimail on macOS). The Rust's
// TM_DATA_DIR and its .env in debug builds are gone: the world has no override variables (ORD-166).

// The data folder's path, appended to out; an error when there's no home folder to put it in.
STATUS enum status tmail_data_dir(struct buf *out, struct error *err);
// Makes dir, or checks the one there, so only its user can reach it (platform_private_dir), and
// appends its path to out, with links resolved on Unix.
STATUS enum status tmail_make_private_dir(str dir, struct buf *out, struct error *err);
// The data folder, made private: the Rust's Config::load.
STATUS enum status tmail_config_load(struct buf *data_dir, struct error *err);
// The bytes of path if it is a plain file of at most cap bytes, appended to out; never more than
// cap read. *missing says the file isn't there (err is then set too).
STATUS enum status tmail_read_capped(str path, uint64_t cap, struct buf *out, bool *missing, struct error *err);
// Whether path names a file on another machine: \\server\share\... or //server/share/...
bool tmail_on_another_machine(str path);
// Whether path may not be on this computer's own drives: on Windows any path that starts with a
// separator (the NT spellings reach the network too); elsewhere tmail_on_another_machine.
bool tmail_maybe_remote(str path);
// A path as it can be printed (it may come from a file), appended to out: tmail_clean's.
void tmail_shown(str path, struct buf *out);

// --- Files saved from mail and opened (tools.c) -------------------------------------------------------

// Whether a file called name opens without asking: pictures, sound, video, PDF and plain text.
bool tmail_safe_to_open(str name);
// Saves bytes as name in dir (made if missing), under a name not taken yet ("x (1).pdf"), readable
// only by you, marked as from the internet; its path appended to saved.
STATUS enum status tmail_save_new(str dir, str name, str bytes, struct buf *saved, struct error *err);
// Marks a downloaded file as from the internet, as browsers do (Windows' Zone.Identifier), so the
// system's own checks apply when it's opened. Best effort.
void tmail_mark_downloaded(str path);

// --- Accounts (account.c) ----------------------------------------------------------------------------
//
// An accounts.toml's text, one [[account]] table each, kept by ix/secrets as home/tuimail/accounts (a
// birth brings it from the wad). Passwords are never in it; a sign-in's refresh token is ix/secrets'
// tuimail/refresh-token/<id>.

#define TMAIL_PROTOCOL(X) X(tmail_protocol_imap, "imap") X(tmail_protocol_pop3, "pop3")
DECL_CHOICE(tmail_protocol, TMAIL_PROTOCOL);

// How a connection is protected: TLS from the start, STARTTLS before anything is sent, or nothing
// (only to a server on this computer, like a bridge).
#define TMAIL_SECURITY(X) X(tmail_security_tls, "tls") X(tmail_security_starttls, "starttls") X(tmail_security_none, "none")
DECL_CHOICE(tmail_security, TMAIL_SECURITY);

// A password (or app password), or OAuth2's XOAUTH2 with a token from signing in with Microsoft or
// Google.
#define TMAIL_AUTH(X) X(tmail_auth_password, "password") X(tmail_auth_oauth2, "oauth2")
DECL_CHOICE(tmail_auth, TMAIL_AUTH);

// Where the password comes from. command (password_command) is refused: no program of the user's
// is run (ORD-362, ORD-166).
#define TMAIL_PASSWORD_FROM(X)                                                                                     \
    X(tmail_password_keychain, "keychain") X(tmail_password_ask, "ask") X(tmail_password_command, "command")
DECL_CHOICE(tmail_password_from, TMAIL_PASSWORD_FROM);

#define TMAIL_ACCOUNT(X)                                                                                           \
    X(string, name, "name")                                                                                        \
    X(string, email, "email")                                                                                      \
    X(string, display_name, "display_name")                                                                        \
    X(choice(tmail_protocol), protocol, "protocol")                                                                \
    X(string, host, "host")                                                                                        \
    X(opt(u16), port, "port")                                                                                      \
    X(choice(tmail_security), security, "security")                                                                \
    X(string, username, "username")                                                                                \
    X(choice(tmail_auth), auth, "auth")                                                                            \
    X(choice(tmail_password_from), password, "password")                                                           \
    X(list(string), password_command, "password_command")                                                          \
    X(string, oauth_client_id, "oauth_client_id", .flags = DECL_OMIT_EMPTY)                                        \
    X(string, oauth_client_secret, "oauth_client_secret", .flags = DECL_OMIT_EMPTY)                                \
    X(string, smtp_host, "smtp_host")                                                                              \
    X(opt(u16), smtp_port, "smtp_port")                                                                            \
    X(choice(tmail_security), smtp_security, "smtp_security")                                                      \
    X(string, smtp_username, "smtp_username")                                                                      \
    X(opt(bool), save_sent, "save_sent")                                                                           \
    X(opt(string), certificate, "certificate")                                                                     \
    X(string, signature, "signature")                                                                              \
    X(bool, leave_on_server, "leave_on_server")                                                                    \
    X(string, sent_folder, "sent_folder")                                                                          \
    X(string, drafts_folder, "drafts_folder")                                                                      \
    X(string, trash_folder, "trash_folder")                                                                        \
    X(string, archive_folder, "archive_folder")                                                                    \
    X(string, junk_folder, "junk_folder")
DECL_RECORD(tmail_account, TMAIL_ACCOUNT);

struct tmail_accounts {
    struct allocator *a;
    struct tmail_account *items;
    size_t len;
    size_t cap;
};
void tmail_accounts_drop(struct tmail_accounts *list);

// An account with accounts.toml's defaults (IMAP over TLS, auth = "password", leave_on_server: the
// file's, though POP3 and passwords are refused, tmail_account_problem). out must own nothing.
void tmail_account_init(struct tmail_account *out, struct allocator *a);
// A copy of src that owns its own strings. dst must own nothing.
void tmail_account_copy(struct tmail_account *dst, const struct tmail_account *src, struct allocator *a);
bool tmail_account_eq(const struct tmail_account *x, const struct tmail_account *y);
// The key the cache and the keychain know it by: its address, trimmed, in lower case. Appended.
void tmail_account_id(const struct tmail_account *account, struct buf *out);
// The sidebar's name for it: name, else the address, on one line. Appended.
void tmail_account_shown_name(const struct tmail_account *account, struct buf *out);
// A shorter name: name, else the address before its @. Appended.
void tmail_account_short_name(const struct tmail_account *account, struct buf *out);
// The login name: username, else the address.
str tmail_account_username(const struct tmail_account *account);
// The SMTP login name: smtp_username, else tmail_account_username.
str tmail_account_smtp_username(const struct tmail_account *account);
// The port, or the usual one for the protocol and security.
uint16_t tmail_account_port(const struct tmail_account *account);
uint16_t tmail_account_smtp_port(const struct tmail_account *account);
// Whether sent mail is copied to Sent: the setting, else not for servers that do it themselves.
bool tmail_account_save_sent(const struct tmail_account *account);
// What's wrong with it, as one line appended to out; false when nothing is.
bool tmail_account_problem(const struct tmail_account *account, struct buf *out);
// Whether host is this computer.
bool tmail_is_local(str host);
// A host name or IP address: letters, digits, . - : [ ] and _.
bool tmail_valid_host(str host);
// An address mail can go to: something@domain, without spaces, controls, hidden characters or the
// characters protocols and headers read differently (< > , ; " \ ( ) [ ] :).
bool tmail_valid_address(str addr);
// The accounts ix/secrets keeps (home/tuimail/accounts, an accounts.toml's text; none when it keeps
// none), and warnings: keys tuimail doesn't know, accounts it can't use, an address twice. out and
// warnings must own nothing.
STATUS enum status tmail_accounts_load(struct tmail_accounts *out, struct tmail_bufs *warnings, struct allocator *a,
                                       struct error *err);

// The usual servers of a mail provider, and what to know before logging in.
struct tmail_server {
    str host;
    uint16_t port;
    enum tmail_security security;
};
struct tmail_preset {
    struct tmail_server imap, smtp;
    str note;
};
// The servers for an address at a provider tuimail knows, by its domain; false for others.
bool tmail_preset(str email, struct tmail_preset *out);
// An IMAP account for email signing in with OAuth2, with its provider's servers, or a guess (imap.
// and smtp. before its domain); gives the note to show. out must own nothing.
str tmail_account_guess(str email, struct tmail_account *out, struct allocator *a);

// --- Signing in with Microsoft or Google (oauth.c) -----------------------------------------------------

enum tmail_provider : uint8_t {
    tmail_provider_none,
    tmail_provider_microsoft,
    tmail_provider_google,
};
// The apps tuimail signs in as: none built in, so an account names its own (oauth_client_id).
#define TMAIL_MICROSOFT_CLIENT_ID ""
#define TMAIL_GOOGLE_CLIENT_ID ""
#define TMAIL_GOOGLE_CLIENT_SECRET ""
// "Microsoft" or "Google".
str tmail_provider_name(enum tmail_provider provider);
// The sending servers its tokens go to, and no other: how many, in hosts.
size_t tmail_provider_smtp_hosts(enum tmail_provider provider, const str **hosts);
// The provider whose sign-in an account's servers take, by its incoming server.
enum tmail_provider tmail_oauth_provider_for(const struct tmail_account *account);
// An app registered with a provider: pieces of the account, or the built-in strings.
struct tmail_oauth_client {
    enum tmail_provider provider;
    str id;
    str secret;
};
// The app an account signs in as: its own, else tuimail's; false when there's neither or its
// servers aren't Microsoft's or Google's.
bool tmail_oauth_client_for(const struct tmail_account *account, struct tmail_oauth_client *out);
// Whether the account signs in with OAuth2 here (not through a password_command's token).
bool tmail_oauth_built_in(const struct tmail_account *account);

// How long the browser has to come back from the provider's sign-in page.
#define TMAIL_SIGN_IN_FOR_MS 300'000u
// The token endpoint's time limit (http.c caps what's read).
#define TMAIL_OAUTH_HTTP_MS 30'000u
// The longest code or token taken.
#define TMAIL_MAX_TOKEN (16u << 10)
// An access token is renewed this long before it runs out.
#define TMAIL_TOKEN_EARLY_MS 120'000u

// What a sign-in or a refresh gives: the access token, a refresh token if one came (always after a
// sign-in; sometimes after a refresh, then replacing the old one; empty when none), and when the
// access token should be renewed (platform_timer_ms's clock). Owned; wiped when dropped.
struct tmail_tokens {
    struct buf access;
    struct buf refresh;
    uint64_t renew_at_ms;
};
void tmail_tokens_init(struct tmail_tokens *t);
void tmail_tokens_drop(struct tmail_tokens *t);
// Whether the access token is still to be used.
bool tmail_tokens_fresh(const struct tmail_tokens *t);

// A sign-in under way: the browser is to open its url, then tmail_sign_in_finish waits for it to
// come back. PKCE (RFC 7636, S256) and a random state; the listener is on both loopback addresses
// at one port (127.0.0.1 alone where there's no IPv6 loopback), takes only a request with the
// state, answers with a page that loads nothing, and stops after TMAIL_SIGN_IN_FOR_MS.
struct tmail_sign_in;
// Starts listening for the browser's return, and makes the link to the provider's sign-in page
// (email filled in). The client's strings are copied.
STATUS enum status tmail_sign_in_start(const struct tmail_oauth_client *client, str email, struct tmail_sign_in **out,
                                       struct tmail_err *err);
// The link that opens the provider's sign-in page.
str tmail_sign_in_url(const struct tmail_sign_in *s);
// Waits for the browser to come back (at most TMAIL_SIGN_IN_FOR_MS), then trades its code for
// tokens, which must include a refresh token. Called once.
STATUS enum status tmail_sign_in_finish(struct tmail_sign_in *s, struct tmail_tokens *out, struct tmail_err *err);
// Gives the sign-in up from another thread: a wait in tmail_sign_in_finish ends at once, failing.
void tmail_sign_in_stop(struct tmail_sign_in *s);
void tmail_sign_in_free(struct tmail_sign_in *s);
// A new access token for refresh. A provider that takes the sign-in back (invalid_grant) fails with
// class sign_in_again, "sign in again: ...".
STATUS enum status tmail_oauth_refresh(const struct tmail_oauth_client *client, str refresh, struct tmail_tokens *out,
                                       struct tmail_err *err);

// --- Passwords and tokens (secrets.c) ------------------------------------------------------------
//
// For accounts that sign in with Microsoft or Google here, the refresh token, kept by ix/secrets
// (tuimail/refresh-token/<the account's id>: the same on every PC, sealed by the PC's chip), and
// access tokens got with it, in memory. The tests' passwords are in memory. Never written to a file
// by tuimail, never on a command line, never in a message or log. A password_command is never run
// (ORD-166): such an account is refused.

// The sign-in kept for the account id (its refresh token), appended to secret; *found false when
// none is kept.
STATUS enum status tmail_kept_token_get(str id, struct buf *secret, bool *found, struct tmail_err *err);
STATUS enum status tmail_kept_token_set(str id, str secret, struct tmail_err *err);
// Removing what isn't there is no failure.
STATUS enum status tmail_kept_token_remove(str id, struct tmail_err *err);
// The name in ix/secrets of the sign-in of the account id, appended.
void tmail_sign_in_name(str id, struct buf *out);
// Whether tuimail's declared secrets hold to ix/secrets' list (secrets_check): for its tests.
STATUS enum status tmail_secrets_check(struct error *err);
// The accounts' secret's name in ix/secrets ("home/tuimail/accounts").
str tmail_accounts_secret_name(void);
// told, for ix's life, on the thread that made the change: the accounts were changed, or a sign-in came from another
// PC. Once asked for, tuimail's secrets are kept on this PC, though no window of it was ever open here.
void tmail_secrets_watch(void (*told)(void *ctx), void *ctx);
// Whether this PC has the accounts. Asking is their use here (ix/secrets' secrets_used), upon which home sends them.
bool tmail_accounts_here(void);
// came is told each time the accounts are changed or come from another PC, on the thread that took them in: it only hands
// that on. One waits at a time, the open mail app; with nullptr none does, and none is being told once this returns.
void tmail_accounts_await(void (*came)(void *ctx), void *ctx);
// The accounts' text, appended; *found false when ix/secrets keeps none.
STATUS enum status tmail_accounts_text(struct buf *text, bool *found, struct error *err);
// The key of tuimail's old session's store (ix/secrets' services/tuimail/key), for a copy of it laid for ix's start alone
// (session.c).
#define TMAIL_SESSION_KEY ((size_t)32)
STATUS enum status tmail_session_key(uint8_t key[static TMAIL_SESSION_KEY], struct error *err);
// Wipes a buffer that held a secret, then frees it.
void tmail_secret_drop(struct buf *secret);

// An account's password, shared by its connections (the Rust's Credentials, an Arc): found once,
// asked for again when the server refuses it. Counted: each holder takes a reference.
struct tmail_credentials;
// For a copy of account; keychain: its sign-in is kept (ix/secrets' tmail_kept_token_*), as the app's
// are and the tests' not.
struct tmail_credentials *tmail_credentials_new(const struct tmail_account *account, bool keychain);
struct tmail_credentials *tmail_credentials_ref(struct tmail_credentials *c);
void tmail_credentials_unref(struct tmail_credentials *c);
// Its place in accounts.toml, counted from 1, which is all the log calls it. Before it is shared.
void tmail_credentials_numbered(struct tmail_credentials *c, size_t number);
size_t tmail_credentials_number(const struct tmail_credentials *c);
const struct tmail_account *tmail_credentials_account(const struct tmail_credentials *c);
// Whether its password would come from a command (password = "command", or OAuth2 that doesn't
// sign in here): never run in this tuimail (ORD-166).
bool tmail_credentials_uses_command(const struct tmail_credentials *c);
// Whether it signs in with Microsoft or Google here: its "password" is an access token.
bool tmail_credentials_signs_in(const struct tmail_credentials *c);
// Whether the keychain keeps its sign-in's refresh token.
bool tmail_credentials_uses_keychain(const struct tmail_credentials *c);
// What to log in with, appended to secret: the access token while it lasts, else one refreshed (one
// refresh at a time); the tests' password set in memory. Fails with class need_password ("the
// password is needed") when the user must sign in again.
STATUS enum status tmail_credentials_get(struct tmail_credentials *c, struct buf *secret, struct tmail_err *err);
// Uses the tokens of a sign-in from now on; tokens is moved in and left empty.
void tmail_credentials_set_tokens(struct tmail_credentials *c, struct tmail_tokens *tokens);
// Tests only (GreenMail, the stand-in servers): logs in with the password secret from now on.
// Passwords are dropped for users (ORD-362).
void tmail_credentials_set(struct tmail_credentials *c, str secret);
// The user asks to try again (R): a sign-in is refreshed again after a refusal.
void tmail_credentials_retry(struct tmail_credentials *c);
// The server refused used: forgotten, and not read from the keychain again, so the user signs in
// again. Only if it's still the one in use: a sign-in made while that login was out stays.
void tmail_credentials_refused(struct tmail_credentials *c, str used);
// Keeps the refresh token that came with the access token used in the keychain once the server
// took it.
STATUS enum status tmail_credentials_remember(struct tmail_credentials *c, str used, struct tmail_err *err);

// --- Connections to mail servers (net.c) -----------------------------------------------------------
//
// TCP, then TLS (ix/netclient's stream on mbedTLS, checked against what the OS trusts and an
// account's own certificate), from the start or after STARTTLS. Nothing private is sent before TLS
// is up, except to a server on this computer when an account says security = "none". Every wait
// has a limit and every line a cap: a server can't make tuimail wait or hold more.

// How long a connection, or the TLS handshake, may take.
#define TMAIL_CONNECT_MS 20'000u

// Something bytes are read from and written to: a connection, or a test's stand-in.
struct tmail_io {
    void *self;
    // Up to cap bytes within ms (0: no limit); *got == 0 at the end.
    STATUS enum status (*read)(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got, struct tmail_err *err);
    // All of bytes within ms (0: no limit).
    STATUS enum status (*write)(void *self, str bytes, uint64_t ms, struct tmail_err *err);
};

// An io read through a buffer (tokio's BufReader, 8 KiB).
struct tmail_reader {
    struct tmail_io io;
    char *buf;
    size_t at;  // the next unread byte
    size_t len; // bytes held
};
void tmail_reader_init(struct tmail_reader *r, struct tmail_io io);
void tmail_reader_drop(struct tmail_reader *r);
// Whether bytes read are waiting in the buffer: what came along with an answer.
bool tmail_reader_buffered(const struct tmail_reader *r);
// Writes all of bytes, within ms.
STATUS enum status tmail_reader_write(struct tmail_reader *r, str bytes, uint64_t ms, struct tmail_err *err);
// Why a line wasn't read.
enum tmail_line_failure : uint8_t {
    tmail_line_timed_out, // the time ran out first (err's class timeout; its text the caller's to word)
    tmail_line_too_long,  // "the server sent a line too long"
    tmail_line_closed,    // "the server closed the connection"
    tmail_line_other,     // reading failed otherwise, in err
};
// One line ending in \n (CRLF or LF), at most max bytes with its line break, appended to line
// without it; the whole line within ms (0: no limit). A longer line or the connection ending first
// fails: a server can't make tuimail hold more.
STATUS enum status tmail_read_line(struct tmail_reader *r, size_t max, uint64_t ms, struct buf *line,
                                   enum tmail_line_failure *why, struct tmail_err *err);
// Exactly n bytes (an IMAP literal), appended to out, all within ms (0: no limit); fails as
// tmail_read_line does when the time runs out or the connection ends first.
STATUS enum status tmail_read_exact(struct tmail_reader *r, size_t n, uint64_t ms, struct buf *out,
                                    enum tmail_line_failure *why, struct tmail_err *err);

// A username and password (or token) that can go in a login command: nothing that ends a line, a
// string (NUL) or one of XOAUTH2's fields (\x01).
STATUS enum status tmail_check_login(str user, str secret, struct tmail_err *err);

struct tmail_conn;
// Where to connect and how to check the server. trust is the caller's (tmail_tls_trust).
struct tmail_endpoint {
    str host;
    str at; // the address to dial, looked up before; empty: host's
    uint16_t port;
    enum tmail_security security;
    const struct netclient_tls_trust *trust;
    // Told of a connection to it as it is up, before TLS, and as it is about to close: whoever ends it from another
    // thread (tmail_conn_shutdown) can from its first moment. nullptr: nobody is.
    void (*using)(void *ctx, struct tmail_conn *conn, bool up);
    // Told how many bytes each read from it brought, on whatever thread reads. nullptr: nobody is.
    void (*came)(void *ctx, size_t bytes);
    void *ctx;
};
// host:port as shown in messages, appended.
void tmail_endpoint_shown(const struct tmail_endpoint *e, struct buf *out);

// The TLS settings for an account: the system's trusted certificates, and if certificate names a PEM
// file (empty for none), the certificates in it too, also accepted as the server's own when it's the
// very one presented (pinned), for servers like Proton Mail Bridge that make their own. Freed with
// netclient_tls_trust_free.
STATUS enum status tmail_tls_trust(str certificate, struct netclient_tls_trust **out, struct tmail_err *err);

// A connection (struct tmail_conn) is encrypted or (only to this computer) not.
// What a connection is for, which says the doors it may go through (doors.h): a server on this computer through
// the local door alone, any other through the door for its purpose and port.
enum tmail_way : uint8_t {
    tmail_way_imap,
    tmail_way_smtp,
    tmail_way_token,
    tmail_way_unsubscribe,
};
// Opens the TCP connection, and for tmail_security_tls the TLS session on it. STARTTLS endpoints
// come back plain: the protocol asks for TLS first (tmail_start_tls).
// Another server than the way's doors reach is refused.
STATUS enum status tmail_connect(const struct tmail_endpoint *e, enum tmail_way way, struct tmail_conn **out,
                                 struct tmail_err *err);
// TLS over the plain connection c, the server checked as e->host; refused on one already encrypted.
STATUS enum status tmail_start_tls(struct tmail_conn *c, const struct tmail_endpoint *e, struct tmail_err *err);
// The connection as an io, borrowed while it lives.
struct tmail_io tmail_conn_io(struct tmail_conn *c);
// Ends the connection both ways from any thread, so a read waiting on it ends; still closed after.
void tmail_conn_shutdown(struct tmail_conn *c);
void tmail_conn_close(struct tmail_conn *c);

// --- HTTP/1.1 over a connection (http.c) -----------------------------------------------------------
//
// POSTs of a form over a connection made by tmail_connect (TLS, the system's roots): sign-in's
// token requests and one-click unsubscribes. One request a connection, closed after, nothing
// followed (no redirects); the time limit is the caller's, and what's read is capped.

// The most of an answer read.
#define TMAIL_HTTP_MAX_RESPONSE (256u << 10)
// The most of an answer's head read, when only its status is wanted.
#define TMAIL_HTTP_MAX_HEAD (16u << 10)

// POSTs a form and reads the answer: its status, and its body appended to body, at most
// TMAIL_HTTP_MAX_RESPONSE; every read within ms.
STATUS enum status tmail_http_post_form(struct tmail_io io, str host, str path, str accept, str form, uint64_t ms,
                                        uint16_t *status, struct buf *body, struct tmail_err *err);
// POSTs a form and reads only the answer's head, at most TMAIL_HTTP_MAX_HEAD: its status is all
// that's wanted.
STATUS enum status tmail_http_post_for_status(struct tmail_io io, str host, str path, str form, uint64_t ms,
                                              uint16_t *status, struct tmail_err *err);
// An HTTP/1.1 answer's status and body (by its length, its chunks, or all that came), the body
// appended.
STATUS enum status tmail_http_parse_response(str answer, uint16_t *status, struct buf *body, struct tmail_err *err);
// A form's POST, head and body, appended to out; refused when host, path or accept could end a line.
STATUS enum status tmail_http_request(str host, str path, str accept, str form, struct buf *out,
                                      struct tmail_err *err);

// --- The app ------------------------------------------------------------------------------------

// tuimail, the world's app: ix/ix's app table runs it on a thread of ix.exe's own, and it draws in
// the native pane it was started in (tui_init_native). args are the count words after its name; the
// exit code. With no command it opens the mail app, one copy per person: a second says "tuimail is
// already open" and ends 1, never ending the process. --check and the commands run beside it.
int tmail_world_run(const str *args, size_t count);
// tuimail's typed entry (kb ix-names-concepts-not-words): run, a TuimailWindow, is the mail app in the pane of its
// window, the system session's mail, as the world starts it there, and a relaunch, a move, the session set and its own
// start again (tmail_respawn_onto) bring it back: tmail_world_run with no words, never parsing any. 2 for a run that
// isn't tuimail's.
int tmail_world_typed_run(const struct lang_app_run *run);

// The line tuimail's calls of its database go over (gen/tuimail/calls.proto, tuimail_database.h), set as ix starts;
// before that, each fails, saying so.
void tmail_line_set(struct lang_line line);
// A window opened while on says so reads, changes and sends the mail over service, the cluster's tuimail; an agent's
// unsubscribe goes over the line above, as the job does (src/split.c). Once, as ix starts.
void tmail_window_service_set(struct lang_line service, bool (*on)(void));
// The one job that asks the mail servers for the whole house (src/fetch.h), told to ix/house's backend as ix starts: it
// runs on one PC at a time, while the backend gives it to that one. IT IS OFF: src/here.c gives it no servers.
STATUS enum status tmail_job_here(struct error *err);
// Holds the mail as ix has it against what the cluster's tuimail, at the end of cluster, answers to the same calls: each
// hour, on the PC that fetches the mail alone. It only reads, and says counts in ix.log (src/compare.c).
void tmail_compare_start(struct lang_line cluster);
// A trial of the mail window with nobody at the PC (src/trial.c), while until, in seconds since 1970, isn't past: over his, the cluster's tuimail,
// where it reads, or over made_up, one with a made-up mailbox, where it changes mail too. ix.log gets counts and times. Once, as ix starts.
void tmail_trial_start(struct lang_line his, struct lang_line made_up, uint32_t (*until)(bool *made_up));
// What lies on the house's log from before the database, put in it once for all PCs, and left where it is: on every PC,
// once its member has what the PCs share. One that fails is run again later. Not on the member's thread.
STATUS enum status tmail_bring_before(struct error *err);
// The mail archive a birth or a release brought, from its files in born (<house>\\born, ix/wad's wad_born.h), put in the
// database with its words where it isn't in it yet: *brought how many records. A file goes once all of it is in; one
// that fails, or was cut off, is run again. Lays out HTML: not on a small stack.
STATUS enum status tmail_born(str born, size_t *brought, struct error *err);

// tuimail's MCP server, over HTTP (Model Context Protocol's Streamable HTTP): one message an agent
// POSTs to ix's port (/claude/mcp/tuimail), answered by a call. It keeps no session: every message
// stands alone. Each tool asks the open tuimail, which checks it, asks the user unless told not to
// and makes it as the user's keys would, so a call takes as long as the user does, up to 5.5
// minutes. From any thread, several at once.
enum tmail_mcp_answer : uint8_t {
    tmail_mcp_replied,    // 200, application/json: out
    tmail_mcp_accepted,   // 202, no body: a notification, which needs nothing back
    tmail_mcp_unreadable, // 400: not one JSON-RPC message
};
// body is the POST's, client what the agent is called, shown to the user (never trusted).
enum tmail_mcp_answer tmail_mcp_message(str body, str client, struct buf *out);

#endif
