// account.rs's tests carried over. Where the Rust ran an account's password_command, the C refuses
// it (ORD-166), and the tests say so.
#include "../src/tmail.h"

#include "platform.h"

#include "check.h"
#include "folder.h"

static struct allocator *heap(void) {
    return alloc_heap();
}

static void set(struct buf *field, const char *text) {
    buf_drop(field);
    buf_init(field, heap());
    buf_put(field, str_from(text));
}

static bool problem_has(const struct tmail_account *account, const char *words) {
    struct buf problem;
    buf_init(&problem, heap());
    bool has = tmail_account_problem(account, &problem) && test_has(buf_str(&problem), words);
    buf_drop(&problem);
    return has;
}

static bool no_problem(const struct tmail_account *account) {
    struct buf problem;
    buf_init(&problem, heap());
    bool none = !tmail_account_problem(account, &problem);
    if (!none) {
        fprintf(stderr, "problem: %.*s\n", (int)problem.len, problem.ptr);
    }
    buf_drop(&problem);
    return none;
}

// One more word of the account's password_command.
static void push_word(struct tmail_account *account, const char *word) {
    struct buf *b = DECL_PUSH(account->password_command, heap());
    buf_init(b, heap());
    buf_put(b, str_from(word));
}

static void drop(struct tmail_account *account) {
    decl_drop(&tmail_account_decl, account);
}

static void copy(struct tmail_account *dst, const struct tmail_account *src) {
    tmail_account_copy(dst, src, heap());
}

static void known_providers_get_their_servers_and_others_a_guess(void) {
    struct tmail_account gmail;
    str note = tmail_account_guess(STR("me@gmail.com"), &gmail, heap());
    CHECK(str_eq(buf_str(&gmail.host), STR("imap.gmail.com")));
    CHECK(tmail_account_port(&gmail) == 993 && gmail.security == tmail_security_tls);
    CHECK(str_eq(buf_str(&gmail.smtp_host), STR("smtp.gmail.com")));
    CHECK(!tmail_account_save_sent(&gmail)); // Gmail saves sent mail itself
    CHECK(test_has(note, "signs in with Google"));
    CHECK(gmail.protocol == tmail_protocol_imap && gmail.auth == tmail_auth_oauth2);

    struct tmail_account other;
    note = tmail_account_guess(STR("me@example.org"), &other, heap());
    CHECK(str_eq(buf_str(&other.host), STR("imap.example.org")));
    CHECK(str_eq(buf_str(&other.smtp_host), STR("smtp.example.org")));
    CHECK(tmail_account_save_sent(&other));
    CHECK(test_has(note, "guess"));

    struct tmail_account outlook;
    (void)tmail_account_guess(STR("me@outlook.com"), &outlook, heap());
    CHECK(outlook.auth == tmail_auth_oauth2);
    CHECK(tmail_account_smtp_port(&outlook) == 587);

    // Proton's bridge keeps sent mail itself too (its preset went with app passwords, ORD-362).
    struct tmail_account proton;
    (void)tmail_account_guess(STR("me@proton.me"), &proton, heap());
    set(&proton.smtp_host, "127.0.0.1");
    proton.smtp_port.some = true;
    proton.smtp_port.value = 1025;
    CHECK(!tmail_account_save_sent(&proton));
    struct tmail_preset preset;
    CHECK(!tmail_preset(STR("nobody"), &preset));
    CHECK(tmail_preset(STR("x@ Hotmail.com "), &preset) && str_eq(preset.smtp.host, STR("smtp-mail.outlook.com")));
    // Only the providers tuimail signs in with (ORD-362).
    CHECK(!tmail_preset(STR("x@gmx.de"), &preset));

    drop(&proton);
    drop(&outlook);
    drop(&other);
    drop(&gmail);
}

static void default_ports_follow_the_protocol_and_security(void) {
    struct tmail_account a;
    tmail_account_init(&a, heap());
    set(&a.email, "a@b.c");
    CHECK(tmail_account_port(&a) == 993);
    a.security = tmail_security_starttls;
    CHECK(tmail_account_port(&a) == 143);
    a.security = tmail_security_tls;
    CHECK(tmail_account_smtp_port(&a) == 465);
    a.smtp_security = tmail_security_starttls;
    CHECK(tmail_account_smtp_port(&a) == 587);
    a.port.some = true;
    a.port.value = 2993;
    CHECK(tmail_account_port(&a) == 2993);
    CHECK(str_eq(tmail_account_username(&a), STR("a@b.c")));
    set(&a.username, "alice");
    CHECK(str_eq(tmail_account_username(&a), STR("alice")) && str_eq(tmail_account_smtp_username(&a), STR("alice")));
    // Names for the sidebar.
    struct buf name;
    buf_init(&name, heap());
    set(&a.email, " Me@Example.org ");
    tmail_account_short_name(&a, &name);
    CHECK(str_eq(buf_str(&name), STR("Me")));
    buf_clear(&name);
    tmail_account_id(&a, &name);
    CHECK(str_eq(buf_str(&name), STR("me@example.org")));
    set(&a.name, "Work\nmail");
    buf_clear(&name);
    tmail_account_short_name(&a, &name);
    CHECK(str_eq(buf_str(&name), STR("Work mail")));
    buf_drop(&name);
    drop(&a);
}

static void signing_in_needs_microsoft_or_google_and_an_app_to_sign_in_as(void) {
    struct tmail_account outlook;
    (void)tmail_account_guess(STR("me@outlook.com"), &outlook, heap());
    CHECK(outlook.auth == tmail_auth_oauth2);
    struct tmail_account own;
    copy(&own, &outlook);
    set(&own.oauth_client_id, "my-app");
    CHECK(no_problem(&own));
    CHECK(problem_has(&outlook, "oauth_client_id"));
    struct tmail_account elsewhere;
    copy(&elsewhere, &own);
    set(&elsewhere.host, "imap.example.org");
    CHECK(problem_has(&elsewhere, "password_command"));
    // With a command, it's the command's token in the Rust; no command is run here (ORD-166).
    struct tmail_account command;
    copy(&command, &elsewhere);
    push_word(&command, "/usr/bin/oama");
    push_word(&command, "access");
    CHECK(problem_has(&command, "ORD-166"));
    // The app's keys are written only when set.
    struct buf text;
    buf_init(&text, heap());
    decl_toml_write(&tmail_account_decl, &outlook, &text);
    CHECK(!test_has(buf_str(&text), "oauth_client"));
    buf_clear(&text);
    decl_toml_write(&tmail_account_decl, &own, &text);
    CHECK(test_has(buf_str(&text), "oauth_client_id = \"my-app\""));
    // Google's app, by its incoming server, whatever its case and final dot.
    struct tmail_account google;
    copy(&google, &own);
    set(&google.host, "IMAP.Gmail.com.");
    struct tmail_oauth_client client;
    CHECK(tmail_oauth_provider_for(&google) == tmail_provider_google);
    CHECK(tmail_oauth_client_for(&google, &client) && str_eq(client.id, STR("my-app")));
    CHECK(problem_has(&google, "signing in with Google sends mail through smtp.gmail.com only"));
    buf_drop(&text);
    drop(&google);
    drop(&command);
    drop(&elsewhere);
    drop(&own);
    drop(&outlook);
}

static void accounts_that_could_leak_or_inject_are_refused(void) {
    // Signing in with Google, the one way besides Microsoft left (ORD-362).
    struct tmail_account good;
    (void)tmail_account_guess(STR("me@gmail.com"), &good, heap());
    set(&good.oauth_client_id, "my-app");
    CHECK(no_problem(&good));
    struct tmail_account plain;
    copy(&plain, &good);
    plain.security = tmail_security_none;
    CHECK(problem_has(&plain, "this computer"));
    struct tmail_account local;
    copy(&local, &good);
    set(&local.host, "127.0.0.1");
    local.security = tmail_security_none;
    CHECK(!problem_has(&local, "this computer"));
    struct tmail_account injected;
    copy(&injected, &good);
    set(&injected.host, "imap.gmail.com\r\nA1 LOGOUT");
    CHECK(!no_problem(&injected));
    struct tmail_account user;
    copy(&user, &good);
    set(&user.username, "me\r\nA2 DELETE INBOX");
    CHECK(!no_problem(&user));
    struct tmail_account command;
    copy(&command, &good);
    command.password = tmail_password_command;
    push_word(&command, "pass");
    CHECK(problem_has(&command, "ORD-166"));
    struct tmail_account cert;
    copy(&cert, &good);
    cert.certificate.some = true;
    set(&cert.certificate.value, "bridge.pem");
    CHECK(problem_has(&cert, "certificate must be a full path"));
    // Signing in with Microsoft: its token goes to Microsoft's servers only.
    struct tmail_account outlook;
    copy(&outlook, &good);
    set(&outlook.email, "me@outlook.com");
    set(&outlook.host, "outlook.office365.com");
    set(&outlook.smtp_host, "smtp.office365.com");
    outlook.auth = tmail_auth_oauth2;
    set(&outlook.oauth_client_id, "my-app");
    CHECK(no_problem(&outlook));
    struct tmail_account elsewhere;
    copy(&elsewhere, &outlook);
    set(&elsewhere.smtp_host, "smtp.example.org");
    CHECK(problem_has(&elsewhere, "smtp.office365.com"));
    CHECK(!tmail_valid_address(STR("a b@c.d")));
    CHECK(!tmail_valid_address(STR("<a@c.d>")));
    CHECK(tmail_valid_address(STR("a.b+tag@c.d")));
    static const str bad[] = {STR("x\"@a.example"), STR("a(b)@c.d"),    STR("a\\b@c.d"),
                              STR("a@b@c.d"),       STR("a@[1.2.3.4]"), STR("a:b@c.d")};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!tmail_valid_address(bad[i]));
    }
    drop(&elsewhere);
    drop(&outlook);
    drop(&cert);
    drop(&command);
    drop(&user);
    drop(&injected);
    drop(&local);
    drop(&plain);
    drop(&good);
}

static void accounts_round_trip_through_the_file_and_unknown_keys_are_reported(void) {
    struct buf dir;
    buf_init(&dir, heap());
    test_folder(&dir, "accounts");
    struct buf file;
    buf_init(&file, heap());
    tmail_accounts_path(buf_str(&dir), &file);
    struct tmail_accounts accounts;
    struct tmail_bufs warnings;
    struct error err;
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 0);
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    struct tmail_account work;
    (void)tmail_account_guess(STR("Me@Gmail.com"), &work, heap());
    set(&work.name, "Work");
    set(&work.oauth_client_id, "my-app");
    CHECK(tmail_account_save(buf_str(&file), &work, &err) == status_ok);
    struct tmail_account home;
    (void)tmail_account_guess(STR("me@outlook.com"), &home, heap());
    set(&home.oauth_client_id, "my-app");
    CHECK(tmail_account_save(buf_str(&file), &home, &err) == status_ok);
    set(&work.signature, "Me");
    CHECK(tmail_account_save(buf_str(&file), &work, &err) == status_ok);
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 2 && warnings.len == 0);
    CHECK(accounts.len == 2 && tmail_account_eq(&accounts.items[0], &work) &&
          tmail_account_eq(&accounts.items[1], &home));
    struct buf id;
    buf_init(&id, heap());
    if (accounts.len > 0) {
        tmail_account_id(&accounts.items[0], &id);
    }
    CHECK(str_eq(buf_str(&id), STR("me@gmail.com")));
    buf_drop(&id);
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    // The file as tuimail writes it.
    struct buf text;
    buf_init(&text, heap());
    CHECK(platform_file_read(buf_str(&file), &text, &err) == status_ok);
    CHECK(str_starts_with(buf_str(&text),
                          STR("# tuimail's accounts. Passwords aren't kept here: see `password` in\n"
                              "# tuimail's README. Edit while tuimail isn't running.\n\n"
                              "[[account]]\nname = \"Work\"\nemail = \"Me@Gmail.com\"\ndisplay_name = \"\"\n"
                              "protocol = \"imap\"\nhost = \"imap.gmail.com\"\nport = 993\nsecurity = \"tls\"\n"
                              "username = \"\"\nauth = \"oauth2\"\npassword = \"keychain\"\npassword_command = []\n"
                              "oauth_client_id = \"my-app\"\n"
                              "smtp_host = \"smtp.gmail.com\"\nsmtp_port = 465\nsmtp_security = \"tls\"\n"
                              "smtp_username = \"\"\nsignature = \"Me\"\nleave_on_server = true\n")));

    CHECK(tmail_account_remove(buf_str(&file), STR("me@outlook.com"), &err) == status_ok);
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 1 && tmail_account_eq(&accounts.items[0], &work));
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    buf_clear(&text);
    CHECK(platform_file_read(buf_str(&file), &text, &err) == status_ok);
    // Usable accounts sign in with Microsoft or Google (ORD-362).
#define OUTLOOK                                                                                                    \
    "host = \"outlook.office365.com\"\nsmtp_host = \"smtp-mail.outlook.com\"\nauth = \"oauth2\"\n"                \
    "oauth_client_id = \"a\"\n"
    buf_put(&text, STR("\n[[account]]\nemail = \"x@outlook.com\"\n" OUTLOOK "pasword = \"oops\"\n"));
    CHECK(platform_file_write(buf_str(&file), buf_str(&text), &err) == status_ok);
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 2);
    CHECK(warnings.len == 1 &&
          str_eq(buf_str(&warnings.items[0]), STR("accounts.toml: tuimail doesn't know pasword")));
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    // Accounts that can't be used, and an address twice.
    buf_put(&text, STR("\n[[account]]\nemail = \"X@Outlook.com\"\n" OUTLOOK "\n[[account]]\nemail = \"nobody\"\n" OUTLOOK));
    CHECK(platform_file_write(buf_str(&file), buf_str(&text), &err) == status_ok);
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 2 && warnings.len == 3);
    if (warnings.len == 3) {
        CHECK(str_eq(buf_str(&warnings.items[1]), STR("X@Outlook.com is in accounts.toml twice; the first is used")));
        CHECK(str_eq(buf_str(&warnings.items[2]),
                     STR("the account nobody can't be used: its email address isn't one")));
    }
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    // POP3 and passwords are dropped (ORD-362): such an account is refused, saying so.
    buf_put(&text, STR("\n[[account]]\nemail = \"pop@outlook.com\"\nprotocol = \"pop3\"\n" OUTLOOK
                       "\n[[account]]\nemail = \"me@example.org\"\nhost = \"imap.example.org\"\n"
                       "smtp_host = \"smtp.example.org\"\n"));
#undef OUTLOOK
    CHECK(platform_file_write(buf_str(&file), buf_str(&text), &err) == status_ok);
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_ok);
    CHECK(accounts.len == 2 && warnings.len == 5);
    if (warnings.len == 5) {
        CHECK(str_eq(buf_str(&warnings.items[3]), STR("the account pop@outlook.com can't be used: POP3 isn't "
                                                      "supported: tuimail reads mail over IMAP only (protocol = "
                                                      "\"imap\")")));
        CHECK(str_eq(buf_str(&warnings.items[4]), STR("the account me@example.org can't be used: tuimail signs in "
                                                      "with Microsoft or Google only (auth = \"oauth2\"): passwords "
                                                      "and app passwords aren't supported")));
    }
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);

    // A file that isn't TOML is left alone.
    CHECK(platform_file_write(buf_str(&file), STR("[[account]\n"), &err) == status_ok);
    CHECK(tmail_account_save(buf_str(&file), &work, &err) == status_failed);
    CHECK(test_has(error_text(&err), "accounts.toml is invalid, so it wasn't changed: "));
    CHECK(tmail_accounts_load(buf_str(&file), &accounts, &warnings, heap(), &err) == status_failed);
    test_remove_folder(buf_str(&dir));

    buf_drop(&text);
    drop(&home);
    drop(&work);
    buf_drop(&file);
    buf_drop(&dir);
}

int main(void) {
    size_t before = alloc_live();
    known_providers_get_their_servers_and_others_a_guess();
    default_ports_follow_the_protocol_and_security();
    signing_in_needs_microsoft_or_google_and_an_app_to_sign_in_as();
    accounts_that_could_leak_or_inject_are_refused();
    accounts_round_trip_through_the_file_and_unknown_keys_are_reported();
    CHECK(alloc_live() == before);
    return check_end("account_test");
}
