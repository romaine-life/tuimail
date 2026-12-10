// secrets.rs's tests carried over. Where the Rust ran a password_command (its first line, once and
// kept, or for each OAuth2 login), the C refuses it (ORD-166) and the tests say so; a secret's
// Debug, which hid it, has no C counterpart. New: the keychain's own round trip and remembering
// into it, under a test's own entry, which a session with no credential store (Windows CI's session
// 0, Linux) skips.
#include "../src/tmail.h"

#include <stdio.h>

#include "platform.h"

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
    // Its refresh token has its own keychain entry, not the password's.
    struct buf key;
    buf_init(&key, heap());
    tmail_credentials_keychain_key(creds, &key);
    CHECK(str_eq(buf_str(&key), STR("me@outlook.com#refresh-token")));
    buf_drop(&key);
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

static void the_refresh_tokens_entry_is_apart_from_the_passwords(void) {
    struct buf key;
    buf_init(&key, heap());
    tmail_token_key(STR("me@example.org"), &key);
    CHECK(str_eq(buf_str(&key), STR("me@example.org#refresh-token")));
    buf_drop(&key);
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

// The keychain keeps a secret under an entry, gives it back, and forgets it; a sign-in's refresh
// token goes there only once a login with its access token worked, and a password never (ORD-362).
static void the_keychain_keeps_a_sign_in_that_worked(void) {
    CHECK(tmail_init_keychain() == platform_credential_store());
    char id[80];
    uint64_t r = 0;
    struct error e;
    CHECK(platform_random(&r, sizeof r, &e) == status_ok);
    int len = snprintf(id, sizeof id, "tuimail-c-test-%llx@example.org", (unsigned long long)r);
    str me = {id, (size_t)len};
    struct tmail_err err;
    struct buf secret;
    buf_init(&secret, heap());
    bool found = true;
    CHECK(tmail_keychain_get(me, &secret, &found, &err) == status_ok && !found);
    CHECK(tmail_keychain_delete(me, &err) == status_ok);
    if (tmail_keychain_set(me, STR("hunter2"), &err) != status_ok) {
        CHECK(err.class.kind == tmail_class_keychain);
        (void)printf("the_keychain_keeps_a_sign_in_that_worked: SKIPPED, no keychain in this session: %s\n",
                     err.e.text);
        buf_drop(&secret);
        return;
    }
    CHECK(tmail_keychain_get(me, &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("hunter2")));
    CHECK(tmail_keychain_delete(me, &err) == status_ok);
    buf_clear(&secret);
    CHECK(tmail_keychain_get(me, &secret, &found, &err) == status_ok && !found);

    struct tmail_account account;
    tmail_account_init(&account, heap());
    buf_drop(&account.email);
    buf_init(&account.email, heap());
    buf_put(&account.email, me);
    struct tmail_credentials *creds = tmail_credentials_new(&account, true);
    CHECK(!tmail_credentials_uses_keychain(creds)); // a password account
    tmail_credentials_set(creds, STR("typed"));
    CHECK(tmail_credentials_remember(creds, STR("typed"), &err) == status_ok);
    CHECK(tmail_keychain_get(me, &secret, &found, &err) == status_ok && !found);
    tmail_credentials_unref(creds);

    set(&account.host, "outlook.office365.com");
    account.auth = tmail_auth_oauth2;
    set(&account.oauth_client_id, "my-app");
    creds = tmail_credentials_new(&account, true);
    CHECK(tmail_credentials_uses_keychain(creds));
    struct buf key;
    buf_init(&key, heap());
    tmail_credentials_keychain_key(creds, &key);
    struct tmail_tokens t;
    tokens(&t, "at");
    tmail_credentials_set_tokens(creds, &t);
    CHECK(tmail_keychain_get(buf_str(&key), &secret, &found, &err) == status_ok && !found); // not before a login
    CHECK(tmail_credentials_remember(creds, STR("at"), &err) == status_ok);
    CHECK(tmail_keychain_get(buf_str(&key), &secret, &found, &err) == status_ok && found);
    CHECK(str_eq(buf_str(&secret), STR("rt")));
    tmail_credentials_unref(creds);
    decl_drop(&tmail_account_decl, &account);
    CHECK(tmail_keychain_delete(buf_str(&key), &err) == status_ok);
    buf_drop(&key);
    tmail_secret_drop(&secret);
}

int main(void) {
    size_t before = alloc_live();
    signing_in_gives_its_access_token_until_the_server_refuses_it();
    commands_are_refused_and_tests_passwords_kept();
    the_refresh_tokens_entry_is_apart_from_the_passwords();
    a_keeper_keeps_what_a_login_worked_with();
    the_keychain_keeps_a_sign_in_that_worked();
    CHECK(alloc_live() == before);
    return check_end("secrets");
}
