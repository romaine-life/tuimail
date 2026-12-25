// secrets.rs, ported for accounts that sign in with Microsoft or Google here (oauth.c): the refresh
// token kept by ix/secrets, and access tokens got with it, in memory.
//
// Not as the Rust (ORD-362, ORD-166): passwords are dropped. None is kept in the keychain, asked
// for or got from password_command; accounts.toml's check refuses such accounts before they get
// here. A password set in memory (tmail_credentials_set) is for the tests alone, which log in to
// GreenMail and the stand-in servers with IMAP LOGIN and SMTP AUTH PLAIN.
// The refresh tokens are ix/secrets' tuimail/refresh-token/<id> (tmail_secret_refresh_token, tmail.h),
// where Windows' Credential Manager kept them before; ix/secrets keeps them the same on every PC.
#include <mbedtls/platform_util.h>
#include <stdatomic.h>
#include <string.h>

#include "tmail.h"

#include "secrets/declare.h"

#include <platform/core.h>
#include <platform/secret.h>
#include <platform/system.h>
#include <platform/thread.h>

#define SECRETS_PIECE(s) (int)(s).len, (s).ptr

void tmail_secret_drop(struct buf *secret) {
    if (secret->ptr != nullptr) {
        mbedtls_platform_zeroize(secret->ptr, secret->cap);
    }
    buf_drop(secret);
}

// The secrets tuimail uses, from ix/secrets (its list, src/list.c, says where each comes from): the
// accounts (an accounts.toml's text, which a birth brings from the wad) and each account's sign-in,
// by the account's id (tmail_account_id), which tuimail keeps; and the key of its old session's store, for
// a copy of it laid for ix's start alone (session.c).
#define TMAIL_SECRETS(ONE, EACH)                                                                               \
    ONE(accounts, "home/tuimail/accounts")                                                                     \
    ONE(session_key, "services/tuimail/key")                                                                   \
    EACH(refresh_token, "tuimail/refresh-token/")
SECRETS_DECLARE(tmail, "tuimail", TMAIL_SECRETS);

enum status tmail_secrets_check(struct error *err) {
    return secrets_check(tmail_secrets, err);
}

str tmail_accounts_secret_name(void) {
    return tmail_secret_accounts.name;
}

bool tmail_accounts_here(void) {
    struct secrets_version version;
    return secrets_has(tmail_secret_accounts, &version);
}

static struct {
    struct platform_mutex lock; // held while told, so that nobody is being told once none waits
    bool watching;              // ix/secrets tells for ix's life, so it is asked once
    void (*came)(void *ctx);
    void *ctx;
} secrets_awaited = {.lock = PLATFORM_MUTEX_INIT};

static void secrets_accounts_changed(void *ctx, const struct secrets_change *change) {
    (void)ctx;
    if (!str_eq(change->name, tmail_secret_accounts.name)) {
        return;
    }
    platform_mutex_lock(&secrets_awaited.lock);
    if (secrets_awaited.came != nullptr) {
        secrets_awaited.came(secrets_awaited.ctx);
    }
    platform_mutex_unlock(&secrets_awaited.lock);
}

void tmail_accounts_await(void (*came)(void *ctx), void *ctx) {
    platform_mutex_lock(&secrets_awaited.lock);
    secrets_awaited.came = came;
    secrets_awaited.ctx = ctx;
    const bool watch = came != nullptr && !secrets_awaited.watching;
    secrets_awaited.watching = secrets_awaited.watching || watch;
    platform_mutex_unlock(&secrets_awaited.lock);
    if (watch) {
        secrets_watch_app(tmail_secrets, secrets_accounts_changed, nullptr);
    }
}

void tmail_sign_in_name(str id, struct buf *out) {
    buf_put(out, tmail_secret_refresh_token.start);
    buf_put(out, id);
}

// Whether there is one. Home gives a PC an app's secrets only once the app has used one there, and a moment later, one
// after the other: a sign-in that isn't here yet is asked of home. It waits for home, so never on the window's thread.
static bool secrets_token_kept(str id) {
    struct secrets_version version;
    if (secrets_has_each(tmail_secret_refresh_token, id, &version)) {
        return true;
    }
    struct buf name;
    buf_init(&name, alloc_heap());
    tmail_sign_in_name(id, &name);
    const struct secrets_one one = {tmail_secret_refresh_token.app, buf_str(&name)};
    struct error none;
    // A longer name is kept by its sum (secrets.h): it comes by itself, a moment later.
    bool kept = name.len < SECRETS_NAME && secrets_same(one, &none) == status_ok && secrets_has(one, &version);
    buf_drop(&name);
    return kept;
}

enum status tmail_accounts_text(struct buf *text, bool *found, struct error *err) {
    *found = false;
    if (!tmail_accounts_here()) {
        return status_ok;
    }
    struct secrets_value value;
    enum status st = secrets_read(tmail_secret_accounts, &value, err);
    if (st == status_ok) {
        buf_put(text, buf_str(&value.text));
        *found = true;
    }
    secrets_value_drop(&value);
    return st;
}

static struct {
    void (*told)(void *ctx);
    void *ctx;
} secrets_watched;

static void secrets_moved(void *ctx, const struct secrets_change *change) {
    (void)ctx;
    // A sign-in kept here is the job's own, renewed, or the window's, which asks for the account itself.
    if (!change->here || str_eq(change->name, tmail_secret_accounts.name)) {
        secrets_watched.told(secrets_watched.ctx);
    }
}

void tmail_secrets_watch(void (*told)(void *ctx), void *ctx) {
    secrets_watched.told = told;
    secrets_watched.ctx = ctx;
    secrets_watch_app(tmail_secrets, secrets_moved, nullptr);
}

enum status tmail_session_key(uint8_t key[static TMAIL_SESSION_KEY], struct error *err) {
    struct secrets_value value;
    enum status st = secrets_read(tmail_secret_session_key, &value, err);
    struct buf bytes;
    buf_init(&bytes, platform_secret_heap());
    if (st == status_ok && (!hex_decode(&bytes, tmail_trim(buf_str(&value.text))) || bytes.len != TMAIL_SESSION_KEY)) {
        error_set(err, "services/tuimail/key isn't 64 hex digits, as the session's key is");
        st = status_failed;
    }
    if (st == status_ok) {
        memcpy(key, bytes.ptr, TMAIL_SESSION_KEY);
    }
    tmail_secret_drop(&bytes);
    secrets_value_drop(&value);
    return st;
}

// --- Sign-ins kept (ix/secrets) -------------------------------------------------------------------

static void secrets_kept_failed(struct tmail_err *err, const char *what, const struct error *e) {
    tmail_fail(err, TMAIL_CLASS(keychain), "%s: %s", what, e->text);
}

enum status tmail_kept_token_get(str id, struct buf *secret, bool *found, struct tmail_err *err) {
    *found = false;
    if (!secrets_token_kept(id)) {
        return status_ok;
    }
    struct secrets_value value;
    struct error e;
    enum status st = secrets_read_each(tmail_secret_refresh_token, id, &value, &e);
    if (st == status_ok) {
        buf_put(secret, buf_str(&value.text));
        *found = true;
    } else {
        secrets_kept_failed(err, "cannot read the sign-in kept", &e);
    }
    secrets_value_drop(&value);
    return st;
}

enum status tmail_kept_token_set(str id, str secret, struct tmail_err *err) {
    struct error e;
    enum status st = secrets_write_each(tmail_secret_refresh_token, id, secret, 0, &e);
    if (st != status_ok) {
        secrets_kept_failed(err, "cannot keep the sign-in", &e);
    }
    return st;
}

enum status tmail_kept_token_remove(str id, struct tmail_err *err) {
    struct secrets_version version;
    if (!secrets_has_each(tmail_secret_refresh_token, id, &version)) {
        return status_ok;
    }
    struct error e;
    enum status st = secrets_remove_each(tmail_secret_refresh_token, id, &e);
    if (st != status_ok) {
        secrets_kept_failed(err, "cannot remove the sign-in kept", &e);
    }
    return st;
}

// --- The one carry-over from Windows' Credential Manager ---------------------------------------------
//
// Before ix/secrets, a sign-in's refresh token was in Credential Manager as "<id>#refresh-token.tuimail"
// (the keyring crate's "<user>.<service>" for the user "<id>#refresh-token"). The first start where
// ix/secrets has none for an account reads that entry once and keeps it in ix/secrets; the save then
// lists the account as carried (saved.c), so the entry is never read again. The entry is left where
// it is. The token is never logged or shown.
enum status tmail_kept_token_carry(str id, tmail_credential_read_fn *read, bool *carried, struct tmail_err *err) {
    *carried = false;
    struct secrets_version version;
    if (secrets_has_each(tmail_secret_refresh_token, id, &version)) {
        return status_ok;
    }
    struct buf target;
    buf_init(&target, alloc_heap());
    buf_put(&target, id);
    buf_put(&target, STR("#refresh-token.tuimail"));
    struct buf token;
    buf_init(&token, platform_secret_heap());
    bool found = false;
    struct error e;
    enum status st = read(buf_str(&target), &token, &found, &e);
    buf_drop(&target);
    if (st != status_ok) {
        secrets_kept_failed(err, "cannot read the sign-in Credential Manager kept", &e);
    } else if (found && token.len > 0) {
        st = tmail_kept_token_set(id, buf_str(&token), err);
        *carried = st == status_ok;
    }
    tmail_secret_drop(&token);
    return st;
}

// --- Tokens ------------------------------------------------------------------------------------------

void tmail_tokens_init(struct tmail_tokens *t) {
    buf_init(&t->access, platform_secret_heap());
    buf_init(&t->refresh, platform_secret_heap());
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
    // The tests' password, in memory.
    struct platform_mutex secret_lock;
    bool has_secret;
    struct buf secret;
    // The server refused the login: its refresh token isn't read from the keychain again until the
    // user signs in again, so it isn't tried again and again.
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
    return c->keychain && c->account.password == tmail_password_keychain && tmail_credentials_signs_in(c);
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
    buf_init(&refresh, platform_secret_heap());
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
        bool found = false;
        st = tmail_kept_token_get(buf_str(&c->id), &refresh, &found, err);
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
        tmail_fail(err, TMAIL_CLASS(other), "password_command isn't supported in this tuimail (ORD-166)");
        return status_failed;
    }
    // The tests' password, if they set one (ORD-362).
    platform_mutex_lock(&c->secret_lock);
    if (c->has_secret) {
        buf_put(secret, buf_str(&c->secret));
        platform_mutex_unlock(&c->secret_lock);
        return status_ok;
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
    if (!tmail_credentials_uses_keychain(c)) {
        return status_ok;
    }
    // What to keep: the refresh token that came with the access token the server took, and nothing
    // a login hasn't used. A password never (ORD-362).
    struct buf kept;
    buf_init(&kept, platform_secret_heap());
    bool have = false;
    if (tmail_credentials_signs_in(c)) {
        platform_mutex_lock(&c->tokens_lock);
        if (c->has_tokens && str_eq(buf_str(&c->tokens.access), used) && c->tokens.refresh.len > 0) {
            buf_put(&kept, buf_str(&c->tokens.refresh));
            have = true;
        }
        platform_mutex_unlock(&c->tokens_lock);
    }
    enum status st = status_ok;
    if (have) {
        struct buf there;
        buf_init(&there, platform_secret_heap());
        bool found = false;
        struct tmail_err ignored;
        bool same = tmail_kept_token_get(buf_str(&c->id), &there, &found, &ignored) == status_ok && found &&
                    str_eq(buf_str(&there), buf_str(&kept));
        if (!same) {
            st = tmail_kept_token_set(buf_str(&c->id), buf_str(&kept), err);
        }
        tmail_secret_drop(&there);
    }
    tmail_secret_drop(&kept);
    return st;
}
