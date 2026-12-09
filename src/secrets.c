// secrets.rs, ported: passwords kept in the system's keychain or typed in tuimail and kept in
// memory; for accounts that sign in with Microsoft or Google here (oauth.c), the refresh token
// instead, in the keychain, and access tokens got with it, in memory.
//
// Not as the Rust (ORD-362, ORD-166): password_command is never run, so an account whose password
// would come from a command fails at once (accounts.toml's check refuses it before it gets here).
// The keychain is Windows' Credential Manager through ix/platform, under the names the keyring
// crate gave its entries; Linux has none yet, as the Rust without a Secret Service.
#include <mbedtls/platform_util.h>
#include <stdatomic.h>

#include "tmail.h"

#include <platform/core.h>
#include <platform/system.h>
#include <platform/thread.h>

#define SECRETS_PIECE(s) (int)(s).len, (s).ptr

void tmail_secret_drop(struct buf *secret) {
    if (secret->ptr != nullptr) {
        mbedtls_platform_zeroize(secret->ptr, secret->cap);
    }
    buf_drop(secret);
}

// --- The keychain ----------------------------------------------------------------------------------

bool tmail_init_keychain(void) {
    return platform_credential_store();
}

void tmail_token_key(str id, struct buf *out) {
    buf_put(out, id);
    buf_put(out, STR("#refresh-token"));
}

// The credential's name for id: the keyring crate's "<user>.<service>".
static void secrets_target(str id, struct buf *out) {
    buf_put(out, id);
    buf_put(out, STR("." TMAIL_KEYCHAIN_SERVICE));
}

static void secrets_keychain_failed(struct tmail_err *err, const char *what, const struct error *e) {
    tmail_fail(err, TMAIL_CLASS(keychain), "%s: %s", what, e->text);
}

enum status tmail_keychain_get(str id, struct buf *secret, bool *found, struct tmail_err *err) {
    struct buf target;
    buf_init(&target, alloc_heap());
    secrets_target(id, &target);
    struct error e;
    enum status st = platform_credential_read(buf_str(&target), secret, found, &e);
    buf_drop(&target);
    if (st != status_ok) {
        secrets_keychain_failed(err, "cannot read the keychain", &e);
    }
    return st;
}

enum status tmail_keychain_set(str id, str secret, struct tmail_err *err) {
    struct buf target;
    buf_init(&target, alloc_heap());
    secrets_target(id, &target);
    struct error e;
    enum status st = platform_credential_write(buf_str(&target), id, secret, &e);
    buf_drop(&target);
    if (st != status_ok) {
        secrets_keychain_failed(err, "cannot save the password in the keychain", &e);
    }
    return st;
}

enum status tmail_keychain_delete(str id, struct tmail_err *err) {
    struct buf target;
    buf_init(&target, alloc_heap());
    secrets_target(id, &target);
    struct error e;
    enum status st = platform_credential_delete(buf_str(&target), &e);
    buf_drop(&target);
    if (st != status_ok) {
        secrets_keychain_failed(err, "cannot remove the password from the keychain", &e);
    }
    return st;
}

// --- Tokens ------------------------------------------------------------------------------------------

void tmail_tokens_init(struct tmail_tokens *t) {
    buf_init(&t->access, alloc_heap());
    buf_init(&t->refresh, alloc_heap());
    t->renew_at_ms = 0;
}

void tmail_tokens_drop(struct tmail_tokens *t) {
    tmail_secret_drop(&t->access);
    tmail_secret_drop(&t->refresh);
    t->renew_at_ms = 0;
}

bool tmail_tokens_fresh(const struct tmail_tokens *t) {
    return platform_timer_ms() < t->renew_at_ms;
}

// --- Credentials ---------------------------------------------------------------------------------

struct tmail_credentials {
    _Atomic size_t refs;
    struct tmail_account account;
    struct buf id;
    // Its place in accounts.toml, which is all the log calls it.
    size_t number;
    // The keychain can be used.
    bool keychain;
    // Where a login's password or refresh token is kept once it worked, instead of the keychain.
    bool has_keeper;
    struct tmail_keeper keeper;
    // The password in memory, held across a keychain read so it's read once.
    struct platform_mutex secret_lock;
    bool has_secret;
    struct buf secret;
    // The server refused the password the keychain gave: it isn't read from there again until a
    // new one is typed, so a wrong password isn't tried again and again (which can lock the
    // account).
    atomic_bool keychain_refused;
    // Signing in here: the tokens got, held only a moment (never while a refresh is out), with how
    // many sign-ins set them, so a refresh that ends after a sign-in doesn't replace its tokens.
    struct platform_mutex tokens_lock;
    uint64_t signed_in;
    bool has_tokens;
    struct tmail_tokens tokens;
    // Held while refreshing: one refresh at a time.
    struct platform_mutex refreshing;
};

struct tmail_credentials *tmail_credentials_new(const struct tmail_account *account, bool keychain) {
    struct tmail_credentials *c = ALLOC(alloc_heap(), struct tmail_credentials, 1);
    atomic_init(&c->refs, 1);
    tmail_account_copy(&c->account, account, alloc_heap());
    buf_init(&c->id, alloc_heap());
    tmail_account_id(&c->account, &c->id);
    c->number = 0;
    c->keychain = keychain;
    c->has_keeper = false;
    c->keeper = (struct tmail_keeper){0};
    platform_mutex_init(&c->secret_lock);
    c->has_secret = false;
    buf_init(&c->secret, alloc_heap());
    atomic_init(&c->keychain_refused, false);
    platform_mutex_init(&c->tokens_lock);
    c->signed_in = 0;
    c->has_tokens = false;
    tmail_tokens_init(&c->tokens);
    platform_mutex_init(&c->refreshing);
    return c;
}

struct tmail_credentials *tmail_credentials_ref(struct tmail_credentials *c) {
    atomic_fetch_add(&c->refs, 1);
    return c;
}

void tmail_credentials_unref(struct tmail_credentials *c) {
    if (c == nullptr || atomic_fetch_sub(&c->refs, 1) != 1) {
        return;
    }
    decl_drop(&tmail_account_decl, &c->account);
    buf_drop(&c->id);
    platform_mutex_finish(&c->secret_lock);
    tmail_secret_drop(&c->secret);
    platform_mutex_finish(&c->tokens_lock);
    tmail_tokens_drop(&c->tokens);
    platform_mutex_finish(&c->refreshing);
    ALLOC_DROP(alloc_heap(), c, 1);
}

void tmail_credentials_keeping(struct tmail_credentials *c, struct tmail_keeper keeper) {
    c->keeper = keeper;
    c->has_keeper = true;
    c->keychain = false;
}

void tmail_credentials_numbered(struct tmail_credentials *c, size_t number) {
    c->number = number;
}

size_t tmail_credentials_number(const struct tmail_credentials *c) {
    return c->number;
}

const struct tmail_account *tmail_credentials_account(const struct tmail_credentials *c) {
    return &c->account;
}

bool tmail_credentials_signs_in(const struct tmail_credentials *c) {
    return tmail_oauth_built_in(&c->account);
}

bool tmail_credentials_uses_command(const struct tmail_credentials *c) {
    return c->account.password == tmail_password_command ||
           (c->account.auth == tmail_auth_oauth2 && !tmail_credentials_signs_in(c));
}

bool tmail_credentials_uses_keychain(const struct tmail_credentials *c) {
    return c->keychain && c->account.password == tmail_password_keychain && !tmail_credentials_uses_command(c);
}

void tmail_credentials_keychain_key(const struct tmail_credentials *c, struct buf *out) {
    if (tmail_credentials_signs_in(c)) {
        tmail_token_key(buf_str(&c->id), out);
    } else {
        buf_put(out, buf_str(&c->id));
    }
}

static bool secrets_is_refused(struct tmail_credentials *c) {
    return atomic_load(&c->keychain_refused);
}

static void secrets_set_refused(struct tmail_credentials *c, bool refused) {
    atomic_store(&c->keychain_refused, refused);
}

STATUS static enum status secrets_need_password(struct tmail_err *err) {
    tmail_fail(err, TMAIL_CLASS(need_password), "the password is needed");
    return status_failed;
}

// An access token: the one in memory while it lasts, else a new one for the refresh token (in
// memory, else the keychain's). need_password if there's none, or the provider took it back: the
// user signs in again.
STATUS static enum status secrets_access_token(struct tmail_credentials *c, struct buf *secret, struct tmail_err *err) {
    if (secrets_is_refused(c)) {
        return secrets_need_password(err);
    }
    // One refresh at a time: the account's connections wait for it rather than each making its own.
    platform_mutex_lock(&c->refreshing);
    // Again: the refresh waited for may have found the sign-in taken back, and the revoked token
    // mustn't be tried once more.
    if (secrets_is_refused(c)) {
        platform_mutex_unlock(&c->refreshing);
        return secrets_need_password(err);
    }
    struct buf refresh;
    buf_init(&refresh, alloc_heap());
    platform_mutex_lock(&c->tokens_lock);
    if (c->has_tokens && tmail_tokens_fresh(&c->tokens)) {
        buf_put(secret, buf_str(&c->tokens.access));
        platform_mutex_unlock(&c->tokens_lock);
        platform_mutex_unlock(&c->refreshing);
        buf_drop(&refresh);
        return status_ok;
    }
    uint64_t signed_in = c->signed_in;
    bool has_refresh = c->has_tokens && c->tokens.refresh.len > 0;
    if (has_refresh) {
        buf_put(&refresh, buf_str(&c->tokens.refresh));
    }
    platform_mutex_unlock(&c->tokens_lock);

    enum status st = status_ok;
    if (!has_refresh && tmail_credentials_uses_keychain(c)) {
        struct buf key;
        buf_init(&key, alloc_heap());
        tmail_credentials_keychain_key(c, &key);
        bool found = false;
        st = tmail_keychain_get(buf_str(&key), &refresh, &found, err);
        buf_drop(&key);
        if (st == status_ok && !found) {
            st = secrets_need_password(err);
        }
    } else if (!has_refresh) {
        st = secrets_need_password(err);
    }
    struct tmail_oauth_client client;
    if (st == status_ok && !tmail_oauth_client_for(&c->account, &client)) {
        tmail_fail(err, TMAIL_CLASS(other), "this account can't sign in: see OAuth2 in tuimail's README");
        st = status_failed;
    }
    if (st != status_ok) {
        tmail_secret_drop(&refresh);
        platform_mutex_unlock(&c->refreshing);
        return status_failed;
    }
    struct tmail_tokens got;
    tmail_tokens_init(&got);
    struct tmail_err refresh_err;
    enum status refreshed = tmail_oauth_refresh(&client, buf_str(&refresh), &got, &refresh_err);

    platform_mutex_lock(&c->tokens_lock);
    if (c->signed_in != signed_in) {
        // Signed in again while this was out: those tokens stay.
        if (c->has_tokens) {
            buf_put(secret, buf_str(&c->tokens.access));
            st = status_ok;
        } else {
            st = secrets_need_password(err);
        }
    } else if (refreshed == status_ok) {
        // Not every refresh brings a new refresh token.
        if (got.refresh.len == 0) {
            buf_put(&got.refresh, buf_str(&refresh));
        }
        buf_put(secret, buf_str(&got.access));
        tmail_tokens_drop(&c->tokens);
        c->tokens = got;
        tmail_tokens_init(&got);
        c->has_tokens = true;
        st = status_ok;
    } else if (refresh_err.class.kind == tmail_class_sign_in_again) {
        tmail_tokens_drop(&c->tokens);
        tmail_tokens_init(&c->tokens);
        c->has_tokens = false;
        secrets_set_refused(c, true);
        st = secrets_need_password(err);
    } else {
        *err = refresh_err;
        st = status_failed;
    }
    platform_mutex_unlock(&c->tokens_lock);
    tmail_tokens_drop(&got);
    tmail_secret_drop(&refresh);
    platform_mutex_unlock(&c->refreshing);
    return st;
}

enum status tmail_credentials_get(struct tmail_credentials *c, struct buf *secret, struct tmail_err *err) {
    if (tmail_credentials_signs_in(c)) {
        return secrets_access_token(c, secret, err);
    }
    if (tmail_credentials_uses_command(c)) {
        tmail_fail(err, TMAIL_CLASS(other),
                   "password_command isn't supported in this tuimail (ORD-166): use password = \"keychain\" or "
                   "\"ask\"");
        return status_failed;
    }
    platform_mutex_lock(&c->secret_lock);
    if (c->has_secret) {
        buf_put(secret, buf_str(&c->secret));
        platform_mutex_unlock(&c->secret_lock);
        return status_ok;
    }
    if (tmail_credentials_uses_keychain(c) && !secrets_is_refused(c)) {
        bool found = false;
        if (tmail_keychain_get(buf_str(&c->id), &c->secret, &found, err) != status_ok) {
            buf_clear(&c->secret);
            platform_mutex_unlock(&c->secret_lock);
            return status_failed;
        }
        if (found) {
            c->has_secret = true;
            buf_put(secret, buf_str(&c->secret));
            platform_mutex_unlock(&c->secret_lock);
            return status_ok;
        }
    }
    platform_mutex_unlock(&c->secret_lock);
    return secrets_need_password(err);
}

void tmail_credentials_set_tokens(struct tmail_credentials *c, struct tmail_tokens *tokens) {
    platform_mutex_lock(&c->tokens_lock);
    c->signed_in++;
    tmail_tokens_drop(&c->tokens);
    c->tokens = *tokens;
    c->has_tokens = true;
    tmail_tokens_init(tokens);
    secrets_set_refused(c, false);
    platform_mutex_unlock(&c->tokens_lock);
}

void tmail_credentials_set(struct tmail_credentials *c, str secret) {
    platform_mutex_lock(&c->secret_lock);
    tmail_secret_drop(&c->secret);
    buf_init(&c->secret, alloc_heap());
    buf_put(&c->secret, secret);
    c->has_secret = true;
    secrets_set_refused(c, false);
    platform_mutex_unlock(&c->secret_lock);
}

void tmail_credentials_retry(struct tmail_credentials *c) {
    if (tmail_credentials_uses_command(c) || tmail_credentials_signs_in(c)) {
        secrets_set_refused(c, false);
    }
}

void tmail_credentials_refused(struct tmail_credentials *c, str used) {
    if (tmail_credentials_signs_in(c)) {
        platform_mutex_lock(&c->tokens_lock);
        if (!c->has_tokens || str_eq(buf_str(&c->tokens.access), used)) {
            tmail_tokens_drop(&c->tokens);
            tmail_tokens_init(&c->tokens);
            c->has_tokens = false;
            secrets_set_refused(c, true);
        }
        platform_mutex_unlock(&c->tokens_lock);
        return;
    }
    platform_mutex_lock(&c->secret_lock);
    if (!c->has_secret || str_eq(buf_str(&c->secret), used)) {
        tmail_secret_drop(&c->secret);
        buf_init(&c->secret, alloc_heap());
        c->has_secret = false;
        secrets_set_refused(c, true);
    }
    platform_mutex_unlock(&c->secret_lock);
}

enum status tmail_credentials_remember(struct tmail_credentials *c, str used, struct tmail_err *err) {
    if (!tmail_credentials_uses_keychain(c) && !c->has_keeper) {
        return status_ok;
    }
    // What to keep: the refresh token that came with the access token the server took, or the
    // password it took, and nothing a login hasn't used.
    struct buf kept;
    buf_init(&kept, alloc_heap());
    bool have = false;
    if (tmail_credentials_signs_in(c)) {
        platform_mutex_lock(&c->tokens_lock);
        if (c->has_tokens && str_eq(buf_str(&c->tokens.access), used) && c->tokens.refresh.len > 0) {
            buf_put(&kept, buf_str(&c->tokens.refresh));
            have = true;
        }
        platform_mutex_unlock(&c->tokens_lock);
    } else {
        platform_mutex_lock(&c->secret_lock);
        if (c->has_secret && str_eq(buf_str(&c->secret), used)) {
            buf_put(&kept, buf_str(&c->secret));
            have = true;
        }
        platform_mutex_unlock(&c->secret_lock);
    }
    enum status st = status_ok;
    if (have && c->has_keeper) {
        st = c->keeper.keep(c->keeper.self, buf_str(&kept), err);
    } else if (have) {
        struct buf key;
        buf_init(&key, alloc_heap());
        tmail_credentials_keychain_key(c, &key);
        struct buf there;
        buf_init(&there, alloc_heap());
        bool found = false;
        struct tmail_err ignored;
        bool same = tmail_keychain_get(buf_str(&key), &there, &found, &ignored) == status_ok && found &&
                    str_eq(buf_str(&there), buf_str(&kept));
        if (!same) {
            st = tmail_keychain_set(buf_str(&key), buf_str(&kept), err);
        }
        tmail_secret_drop(&there);
        buf_drop(&key);
    }
    tmail_secret_drop(&kept);
    return st;
}
