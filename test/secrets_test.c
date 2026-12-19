// secrets.rs's tests carried over. Where the Rust ran a password_command (its first line, once and
// kept, or for each OAuth2 login), the C refuses it (ORD-166) and the tests say so; a secret's
// Debug, which hid it, has no C counterpart. New: ix/secrets' round trip and remembering
// into it, and the accounts read from it, on a saves folder of the test's own.
#include "../src/tmail.h"

#include <stdio.h>

#include "platform.h"
#include "platform/system.h"

#include <string.h>

#include "secrets/declare.h"

// The accounts' secret, as tuimail declares it (src/secrets.c), to put made-up accounts there.
#define TEST_SECRETS(ONE, EACH) ONE(accounts, "home/tuimail/accounts")
SECRETS_DECLARE(test, "tuimail", TEST_SECRETS);

#include "check.h"

static struct allocator *heap(void) {
    return alloc_heap();
}

static void set(struct buf *field, const char *text) {
    buf_drop(field);
    buf_init(field, heap());
    buf_put(field, str_from(text));
}

// One more word of the account's password_command.
static void push_word(struct tmail_account *account, const char *word) {
    struct buf *b = DECL_PUSH(account->password_command, heap());
    buf_init(b, heap());
    buf_put(b, str_from(word));
}

static bool need_password(struct tmail_credentials *c) {
    struct buf secret;
    buf_init(&secret, heap());
    struct tmail_err err;
    bool need = tmail_credentials_get(c, &secret, &err) == status_failed &&
                err.class.kind == tmail_class_need_password && secret.len == 0;
    buf_drop(&secret);
    return need;
}

// The password get gives is want.
static bool gives(struct tmail_credentials *c, const char *want) {
    struct buf secret;
    buf_init(&secret, heap());
    struct tmail_err err;
    bool same = tmail_credentials_get(c, &secret, &err) == status_ok && str_eq(buf_str(&secret), str_from(want));
    buf_drop(&secret);
    return same;
}

static void tokens(struct tmail_tokens *t, const char *access) {
    tmail_tokens_init(t);
    buf_put(&t->access, str_from(access));
    buf_put(&t->refresh, STR("rt"));
    t->renew_at_ms = platform_timer_ms() + 600'000;
}

static void signing_in_gives_its_access_token_until_the_server_refuses_it(void) {
    struct tmail_account account;
    tmail_account_init(&account, heap());
    set(&account.email, "me@outlook.com");
    set(&account.host, "outlook.office365.com");
    account.auth = tmail_auth_oauth2;
    set(&account.oauth_client_id, "my-app");
    struct tmail_credentials *creds = tmail_credentials_new(&account, false);
    decl_drop(&tmail_account_decl, &account);
    CHECK(tmail_credentials_signs_in(creds));
    CHECK(need_password(creds)); // not signed in yet
    struct tmail_tokens t;
    tokens(&t, "at");
    tmail_credentials_set_tokens(creds, &t);
    CHECK(t.access.len == 0);
    CHECK(gives(creds, "at"));
    // A sign-in while that login was out: the refusal of the old token doesn't throw the new one
    // away.
    tokens(&t, "at-2");
    tmail_credentials_set_tokens(creds, &t);
    tmail_credentials_refused(creds, STR("at"));
    CHECK(gives(creds, "at-2"));
    // Refused: forgotten, and the user signs in again.
    tmail_credentials_refused(creds, STR("at-2"));
    CHECK(need_password(creds));
    tmail_credentials_retry(creds);
    CHECK(need_password(creds)); // nothing to refresh with
    tmail_credentials_unref(creds);
}

// password = "command", and OAuth2 at other servers (whose token a command printed), are refused
// rather than run; passwords are the tests' alone (ORD-362): never the keychain's, kept as set.
static void commands_are_refused_and_tests_passwords_kept(void) {
    struct tmail_account account;
    tmail_account_init(&account, heap());
    set(&account.email, "me@example.org");
    account.auth = tmail_auth_oauth2;
    push_word(&account, "/bin/echo");
    push_word(&account, "token-1");
    struct tmail_credentials *creds = tmail_credentials_new(&account, false);
    CHECK(tmail_credentials_uses_command(creds) && !tmail_credentials_signs_in(creds));
    struct buf secret;
    buf_init(&secret, heap());
    struct tmail_err err;
    CHECK(tmail_credentials_get(creds, &secret, &err) == status_failed && secret.len == 0);
    CHECK(err.class.kind == tmail_class_other && str_find(tmail_err_text(&err), STR("ORD-166")) < tmail_err_text(&err).len);
    tmail_credentials_unref(creds);
    decl_drop(&tmail_account_decl, &account);

    tmail_account_init(&account, heap());
    set(&account.email, "me@example.org");
    account.password = tmail_password_command;
    creds = tmail_credentials_new(&account, true);
    CHECK(tmail_credentials_uses_command(creds) && !tmail_credentials_uses_keychain(creds));
    CHECK(tmail_credentials_get(creds, &secret, &err) == status_failed && err.class.kind == tmail_class_other);
    tmail_credentials_unref(creds);
    decl_drop(&tmail_account_decl, &account);

    tmail_account_init(&account, heap());
    set(&account.email, "me@example.org");
    creds = tmail_credentials_new(&account, true);
    CHECK(!tmail_credentials_uses_keychain(creds)); // password = "keychain", but no sign-in
    CHECK(need_password(creds));
    tmail_credentials_set(creds, STR("typed"));
    CHECK(gives(creds, "typed"));
    // Typed again while the login with the first was out: kept.
    tmail_credentials_set(creds, STR("typed again"));
    tmail_credentials_refused(creds, STR("typed"));
    CHECK(gives(creds, "typed again"));
    tmail_credentials_refused(creds, STR("typed again"));
    CHECK(need_password(creds));
    tmail_credentials_unref(creds);
    decl_drop(&tmail_account_decl, &account);
    buf_drop(&secret);
}

struct kept {
    int calls;
    struct buf secret;
};

STATUS static enum status keep(void *self, str secret, struct tmail_err *err) {
    (void)err;
    struct kept *k = self;
    k->calls++;
    buf_clear(&k->secret);
    buf_put(&k->secret, secret);
    return status_ok;
}

// With a keeper (the session's store), what a login worked with goes there, never the keychain,
// and only what that login used: a sign-in's refresh token, never a password (ORD-362).
static void a_keeper_keeps_what_a_login_worked_with(void) {
    struct tmail_account account;
    tmail_account_init(&account, heap());
    set(&account.email, "me@example.org");
    struct tmail_credentials *creds = tmail_credentials_new(&account, true);
    decl_drop(&tmail_account_decl, &account);
    struct kept k = {0};
    buf_init(&k.secret, heap());
    tmail_credentials_keeping(creds, (struct tmail_keeper){.keep = keep, .self = &k});
    CHECK(!tmail_credentials_uses_keychain(creds));
    struct tmail_err err;
    tmail_credentials_set(creds, STR("typed"));
    CHECK(tmail_credentials_remember(creds, STR("typed"), &err) == status_ok && k.calls == 0);
    tmail_credentials_unref(creds);

    // Signing in, the refresh token that came with the access token the server took.
    tmail_account_init(&account, heap());
    set(&account.email, "me@gmail.com");
    set(&account.host, "imap.gmail.com");
    account.auth = tmail_auth_oauth2;
    creds = tmail_credentials_new(&account, false);
    decl_drop(&tmail_account_decl, &account);
    tmail_credentials_keeping(creds, (struct tmail_keeper){.keep = keep, .self = &k});
    struct tmail_tokens t;
    tokens(&t, "at");
    tmail_credentials_set_tokens(creds, &t);
    CHECK(tmail_credentials_remember(creds, STR("other"), &err) == status_ok && k.calls == 0);
    CHECK(tmail_credentials_remember(creds, STR("at"), &err) == status_ok && k.calls == 1);
    CHECK(str_eq(buf_str(&k.secret), STR("rt")));
    tmail_credentials_unref(creds);
    buf_drop(&k.secret);
}

// tuimail's secrets are on ix/secrets' list, each readable by tuimail.
static void the_declaration_holds_to_ix_secrets_list(void) {
    struct error e;
    CHECK(tmail_secrets_check(&e) == status_ok);
}

// The accounts come from ix/secrets: none when it keeps none, else an accounts.toml's text read.
static void the_accounts_come_from_ix_secrets(void) {
    struct tmail_accounts accounts;
    struct tmail_bufs warnings;
    struct error e;
    CHECK(tmail_accounts_load(&accounts, &warnings, heap(), &e) == status_ok && accounts.len == 0);
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);
    CHECK(secrets_write(test_secret_accounts,
                        STR("[[account]]\nemail = \"Me@Outlook.com\"\nhost = \"outlook.office365.com\"\n"
                            "auth = \"oauth2\"\noauth_client_id = \"my-app\"\nsmtp_host = \"smtp.office365.com\"\n"
                            "smtp_security = \"starttls\"\nwhat = 1\n"),
                        0, &e) == status_ok);
    CHECK(tmail_accounts_load(&accounts, &warnings, heap(), &e) == status_ok && accounts.len == 1);
    CHECK(accounts.len == 1 && str_eq(buf_str(&accounts.items[0].email), STR("Me@Outlook.com")));
    CHECK(warnings.len == 1 && str_find(buf_str(&warnings.items[0]), STR("what")) < warnings.items[0].len);
    tmail_accounts_drop(&accounts);
    tmail_bufs_drop(&warnings);
    CHECK(secrets_write(test_secret_accounts, STR("[[account]\n"), 0, &e) == status_ok);
    CHECK(tmail_accounts_load(&accounts, &warnings, heap(), &e) == status_failed);
    CHECK(str_find(str_from(e.text), STR("home/tuimail/accounts")) < strlen(e.text));
    CHECK(secrets_remove(test_secret_accounts, &e) == status_ok);
}

// ix/secrets keeps a sign-in under the account's id, gives it back, and forgets it; a sign-in's
// refresh token goes there only once a login with its access token worked, and a password never
// (ORD-362).
static void ix_secrets_keeps_a_sign_in_that_worked(void) {
    str me = STR("tuimail-c-test@example.org");
    struct tmail_err err;
    struct buf secret;
    buf_init(&secret, heap());
    bool found = true;
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && !found);
    CHECK(tmail_kept_token_remove(me, &err) == status_ok);
    CHECK(tmail_kept_token_set(me, STR("hunter2"), &err) == status_ok);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("hunter2")));
    CHECK(tmail_kept_token_remove(me, &err) == status_ok);
    buf_clear(&secret);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && !found);

    struct tmail_account account;
    tmail_account_init(&account, heap());
    buf_drop(&account.email);
    buf_init(&account.email, heap());
    buf_put(&account.email, me);
    struct tmail_credentials *creds = tmail_credentials_new(&account, true);
    CHECK(!tmail_credentials_uses_keychain(creds)); // a password account
    tmail_credentials_set(creds, STR("typed"));
    CHECK(tmail_credentials_remember(creds, STR("typed"), &err) == status_ok);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && !found);
    tmail_credentials_unref(creds);

    set(&account.host, "outlook.office365.com");
    account.auth = tmail_auth_oauth2;
    set(&account.oauth_client_id, "my-app");
    creds = tmail_credentials_new(&account, true);
    CHECK(tmail_credentials_uses_keychain(creds));
    struct tmail_tokens t;
    tokens(&t, "at");
    tmail_credentials_set_tokens(creds, &t);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && !found); // not before a login
    CHECK(tmail_credentials_remember(creds, STR("at"), &err) == status_ok);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("rt")));
    tmail_credentials_unref(creds);
    decl_drop(&tmail_account_decl, &account);
    CHECK(tmail_kept_token_remove(me, &err) == status_ok);
    tmail_secret_drop(&secret);
}

// An account whose address is 80 bytes, far over the 42 a 64-byte secret's name left after
// tuimail/refresh-token/: its sign-in is kept once a login with it worked, read back by its id (the
// address in lower case), and forgotten. The address and token are made up.
static void a_long_address_keeps_its_sign_in(void) {
    struct buf address, id;
    buf_init(&address, heap());
    buf_init(&id, heap());
    buf_put(&address, STR("Long.Made-Up.Account."));
    while (address.len < 80 - 12) {
        buf_put_byte(&address, 'x');
    }
    buf_put(&address, STR("@example.org"));
    CHECK(address.len == 80);
    struct tmail_account account;
    tmail_account_init(&account, heap());
    buf_drop(&account.email);
    buf_init(&account.email, heap());
    buf_put(&account.email, buf_str(&address));
    set(&account.host, "outlook.office365.com");
    account.auth = tmail_auth_oauth2;
    set(&account.oauth_client_id, "my-app");
    tmail_account_id(&account, &id);
    CHECK(id.len == 80 && str_starts_with(buf_str(&id), STR("long.made-up.account.")));

    struct tmail_err err;
    struct buf secret;
    buf_init(&secret, heap());
    bool found = true;
    CHECK(tmail_kept_token_get(buf_str(&id), &secret, &found, &err) == status_ok && !found);
    struct tmail_credentials *creds = tmail_credentials_new(&account, true);
    CHECK(tmail_credentials_uses_keychain(creds));
    struct tmail_tokens t;
    tokens(&t, "at");
    tmail_credentials_set_tokens(creds, &t);
    CHECK(tmail_credentials_remember(creds, STR("at"), &err) == status_ok);
    tmail_credentials_unref(creds);
    CHECK(tmail_kept_token_get(buf_str(&id), &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("rt")));
    // Kept under its whole name, as any other account's.
    struct buf name;
    buf_init(&name, heap());
    buf_put(&name, STR("tuimail/refresh-token/"));
    buf_put(&name, buf_str(&id));
    struct secrets_version version;
    CHECK(secrets_look(buf_str(&name), &version) && version.number == 1);
    CHECK(tmail_kept_token_remove(buf_str(&id), &err) == status_ok);
    found = true;
    CHECK(tmail_kept_token_get(buf_str(&id), &secret, &found, &err) == status_ok && !found);
    CHECK(!secrets_look(buf_str(&name), &version));
    decl_drop(&tmail_account_decl, &account);
    tmail_secret_drop(&secret);
    buf_drop(&name);
    buf_drop(&id);
    buf_drop(&address);
}

// A stand-in for Credential Manager, in memory: one made-up entry, and how often it was read. The
// PC's own credential store is never touched.
static struct {
    const char *target;
    const char *token;
    int reads;
} stand_in;

STATUS static enum status stand_in_read(str target, struct buf *secret, bool *found, struct error *err) {
    (void)err;
    stand_in.reads++;
    *found = stand_in.target != nullptr && str_eq(target, str_from(stand_in.target));
    if (*found) {
        buf_put(secret, str_from(stand_in.token));
    }
    return status_ok;
}

// A sign-in Credential Manager kept before ix/secrets is carried into ix/secrets, read under its old
// name; one ix/secrets keeps already is never replaced from it, and the entry isn't read then.
static void a_credential_manager_sign_in_is_carried_once(void) {
    str me = STR("carry@example.org");
    stand_in.target = "carry@example.org#refresh-token.tuimail";
    stand_in.token = "made-up-refresh-token";
    stand_in.reads = 0;
    struct tmail_err err;
    bool carried = false;
    CHECK(tmail_kept_token_carry(STR("other@example.org"), stand_in_read, &carried, &err) == status_ok && !carried);
    CHECK(tmail_kept_token_carry(me, stand_in_read, &carried, &err) == status_ok && carried);
    CHECK(stand_in.reads == 2);
    struct buf secret;
    buf_init(&secret, heap());
    bool found = false;
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("made-up-refresh-token")));
    CHECK(tmail_kept_token_set(me, STR("a-newer-made-up-one"), &err) == status_ok);
    CHECK(tmail_kept_token_carry(me, stand_in_read, &carried, &err) == status_ok && !carried);
    CHECK(stand_in.reads == 2);
    buf_clear(&secret);
    CHECK(tmail_kept_token_get(me, &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("a-newer-made-up-one")));
    CHECK(tmail_kept_token_remove(me, &err) == status_ok);
    tmail_secret_drop(&secret);
}

int main(void) {
    size_t before = alloc_live();
    signing_in_gives_its_access_token_until_the_server_refuses_it();
    commands_are_refused_and_tests_passwords_kept();
    a_keeper_keeps_what_a_login_worked_with();
    CHECK(alloc_live() == before);
    // ix/secrets on a saves folder of the test's own, the PC's chip left alone.
    platform_saves_dir_for_test();
    secrets_for_test();
    the_declaration_holds_to_ix_secrets_list();
    the_accounts_come_from_ix_secrets();
    ix_secrets_keeps_a_sign_in_that_worked();
    a_long_address_keeps_its_sign_in();
    a_credential_manager_sign_in_is_carried_once();
    secrets_for_test();
    return check_end("secrets");
}
