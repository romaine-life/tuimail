// Signing in with Microsoft or Google again (app.rs's sign_in, open_sign_in and on_signed_in;
// oauth.c). P, or Enter on an account that needs signing in, starts the browser's sign-in on a
// thread of the app's: the link comes back to open (and is copied, for when it doesn't), then the
// tokens once the browser returns, whose lasting one is kept in ix/secrets for the PC that fetches.
//
// While it waits, the save keeps it (saved.c, ORD-728): its listener's sockets go to the next build
// across a release, with the state and PKCE verifier the code is traded with, and the next
// tuimail goes on waiting for the same browser (tmail_app_sign_in_resume).
#include "app.h"

#include "platform/clipboard.h"
#include "platform/core.h"
#include "platform/process.h"
#include "platform/thread.h"
#include "platform/hand.h"

// A sign-in under way. The app owns it until the signed-in event comes back (or the app ends); the
// thread stops touching it once it has posted that event.
struct tmail_app_sign_in {
    struct platform_mutex lock;
    struct tmail_sign_in *s; // while it waits for the browser
    bool stopped;            // the app is ending: give up
    struct platform_queue *q;
    uint64_t job;
    size_t number; // the account's place in accounts.toml, for the log
    enum tmail_provider provider;
    struct buf client_id;
    struct buf client_secret;
    struct buf email;
    struct buf account; // its id
    // What the save keeps while it waits for the browser (under lock), and what a resumed one goes
    // on with: the state, the verifier, where the browser comes back to, the listener's sockets at
    // port, and when it's given up (Unix ms).
    bool waiting;
    bool resumed;
    struct buf state;
    struct buf verifier;
    struct buf redirect;
    uint16_t port;
    intptr_t sockets[2];
    size_t sockets_len;
    int64_t until_ms;
};

static void sign_in_free(struct tmail_app_sign_in *j) {
    platform_queue_unref(j->q);
    platform_mutex_finish(&j->lock);
    buf_drop(&j->client_id);
    tmail_secret_drop(&j->client_secret);
    buf_drop(&j->email);
    buf_drop(&j->account);
    buf_drop(&j->state);
    tmail_secret_drop(&j->verifier);
    buf_drop(&j->redirect);
    ALLOC_DROP(alloc_heap(), j, 1);
}

// What the save keeps of s, copied into j as it starts waiting; under j's lock.
static void sign_in_keep(struct tmail_app_sign_in *j, struct tmail_sign_in *s) {
    struct tmail_sign_in_kept k;
    tmail_sign_in_keep(s, &k);
    if (!j->resumed) {
        buf_put(&j->state, k.state);
        buf_put(&j->verifier, k.verifier);
        buf_put(&j->redirect, k.redirect);
        j->until_ms = platform_unix_ms() + (int64_t)TMAIL_SIGN_IN_FOR_MS;
    }
    j->port = k.port;
    j->sockets_len = k.sockets_len;
    for (size_t i = 0; i < k.sockets_len; i++) {
        j->sockets[i] = k.sockets[i];
    }
    j->waiting = k.sockets_len > 0;
}

static void sign_in_run(void *arg) {
    struct tmail_app_sign_in *j = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_signed_in);
    buf_put(&e->account, buf_str(&j->account));
    struct tmail_oauth_client client = {
        .provider = j->provider, .id = buf_str(&j->client_id), .secret = buf_str(&j->client_secret)};
    struct tmail_sign_in *s = nullptr;
    struct tmail_err err;
    bool ok = false;
    enum status started = status_failed;
    if (j->resumed) {
        int64_t left = j->until_ms - platform_unix_ms();
        struct tmail_sign_in_kept k = {.state = buf_str(&j->state),
                                       .verifier = buf_str(&j->verifier),
                                       .redirect = buf_str(&j->redirect),
                                       .port = j->port,
                                       .sockets = {j->sockets[0], j->sockets[1]},
                                       .sockets_len = j->sockets_len,
                                       .wait_ms = left > 0 ? (uint64_t)left : 1};
        started = tmail_sign_in_resume(&client, &k, &s, &err);
    } else {
        started = tmail_sign_in_start(&client, buf_str(&j->email), &s, &err);
    }
    if (started == status_ok) {
        platform_mutex_lock(&j->lock);
        j->s = s;
        if (j->stopped) {
            tmail_sign_in_stop(s);
        }
        sign_in_keep(j, s);
        platform_mutex_unlock(&j->lock);
        // A resumed one's link is open in the browser already.
        if (!j->resumed) {
            struct tmail_app_event *opened = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
            tmail_app_event_init(opened, tmail_app_sign_in_opened);
            buf_put(&opened->raw, tmail_sign_in_url(s));
            tmail_app_post(j->q, opened);
        }
        tmail_tokens_init(&e->tokens);
        e->has_tokens = true;
        ok = tmail_sign_in_finish(s, &e->tokens, &err) == status_ok;
        platform_mutex_lock(&j->lock);
        j->s = nullptr;
        j->waiting = false;
        platform_mutex_unlock(&j->lock);
        tmail_sign_in_free(s);
    }
    platform_mutex_lock(&j->lock);
    bool stopped = j->stopped;
    platform_mutex_unlock(&j->lock);
    if (!ok) {
        if (e->has_tokens) {
            tmail_tokens_drop(&e->tokens);
            e->has_tokens = false;
        }
        if (!stopped) {
            tmail_log_failed(STR("signing in"), j->number, err.class);
        }
        tmail_one_line(tmail_err_text(&err), 300, &e->error);
    }
    e->ok = ok;
    struct platform_queue *q = platform_queue_ref(j->q);
    uint64_t job = j->job;
    // From here the app may free j.
    tmail_app_post(q, e);
    tmail_app_job_done_post(q, job);
    platform_queue_unref(q);
}

// A sign-in job for account i with client, not yet started.
static struct tmail_app_sign_in *sign_in_new(struct tmail_app *app, size_t i, const struct tmail_oauth_client *client) {
    const struct tmail_app_account *acc = &app->accounts.items[i];
    struct allocator *a = alloc_heap();
    struct tmail_app_sign_in *j = ALLOC_ZEROED(a, struct tmail_app_sign_in, 1);
    platform_mutex_init(&j->lock);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->number = i + 1;
    j->provider = client->provider;
    buf_init(&j->client_id, a);
    buf_put(&j->client_id, client->id);
    buf_init(&j->client_secret, a);
    buf_put(&j->client_secret, client->secret);
    buf_init(&j->email, a);
    buf_put(&j->email, buf_str(&acc->account.email));
    buf_init(&j->account, a);
    buf_put(&j->account, buf_str(&acc->id));
    buf_init(&j->state, a);
    buf_init(&j->verifier, a);
    buf_init(&j->redirect, a);
    return j;
}

void tmail_app_sign_in(struct tmail_app *app, size_t i) {
    if (app->signing_in != nullptr) {
        tmail_app_info(app, STR("A sign-in is waiting in your browser"));
        return;
    }
    const struct tmail_app_account *acc = &app->accounts.items[i];
    struct tmail_oauth_client client;
    if (!tmail_oauth_client_for(&acc->account, &client)) {
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_account_name(app, i, &name);
        tmail_app_errorf(app, "%.*s can't sign in: see OAuth2 in tuimail's README", (int)name.len, name.ptr);
        buf_drop(&name);
        return;
    }
    // Made-up accounts: nothing is listened for or sent.
    if (app->demo) {
        tmail_app_info(app, STR("The demo doesn't sign in"));
        return;
    }
    struct tmail_app_sign_in *j = sign_in_new(app, i, &client);
    if (!tmail_app_job_start(app, j->job, sign_in_run, j)) {
        sign_in_free(j);
        tmail_app_error(app, STR("Couldn't start signing in"));
        return;
    }
    app->signing_in = j;
}

bool tmail_app_sign_in_resume(struct tmail_app *app, size_t i, const struct tmail_sign_in_kept *k,
                              int64_t until_ms) {
    struct tmail_oauth_client client;
    bool can = app->signing_in == nullptr && !app->demo && i < app->accounts.len && k->sockets_len > 0 &&
               k->sockets_len <= 2 && tmail_oauth_client_for(&app->accounts.items[i].account, &client);
    struct tmail_app_sign_in *j = nullptr;
    if (can) {
        j = sign_in_new(app, i, &client);
        j->resumed = true;
        buf_put(&j->state, k->state);
        buf_put(&j->verifier, k->verifier);
        buf_put(&j->redirect, k->redirect);
        j->port = k->port;
        j->sockets_len = k->sockets_len;
        for (size_t n = 0; n < k->sockets_len; n++) {
            j->sockets[n] = k->sockets[n];
        }
        j->until_ms = until_ms;
        can = tmail_app_job_start(app, j->job, sign_in_run, j);
    }
    if (!can) {
        if (j != nullptr) {
            sign_in_free(j);
        }
        for (size_t n = 0; n < k->sockets_len && n < 2; n++) {
            platform_handle_close((struct platform_handle){platform_handle_socket, k->sockets[n]});
        }
        return false;
    }
    app->signing_in = j;
    return true;
}

size_t tmail_app_sign_in_sockets(struct tmail_app *app, intptr_t out[static 2]) {
    struct tmail_app_sign_in *j = app->signing_in;
    if (j == nullptr) {
        return 0;
    }
    platform_mutex_lock(&j->lock);
    size_t n = j->waiting ? j->sockets_len : 0;
    for (size_t i = 0; i < n; i++) {
        out[i] = j->sockets[i];
    }
    platform_mutex_unlock(&j->lock);
    return n;
}

bool tmail_app_sign_in_kept(struct tmail_app *app, struct allocator *a, struct tmail_app_sign_in_kept *out) {
    struct tmail_app_sign_in *j = app->signing_in;
    *out = (struct tmail_app_sign_in_kept){0};
    if (j == nullptr) {
        return false;
    }
    platform_mutex_lock(&j->lock);
    bool waiting = j->waiting;
    if (waiting) {
        out->account = lang_str_copy(a, buf_str(&j->account));
        out->k.state = lang_str_copy(a, buf_str(&j->state));
        out->k.verifier = lang_str_copy(a, buf_str(&j->verifier));
        out->k.redirect = lang_str_copy(a, buf_str(&j->redirect));
        out->k.port = j->port;
        out->k.sockets_len = j->sockets_len;
        for (size_t i = 0; i < j->sockets_len; i++) {
            out->k.sockets[i] = j->sockets[i];
        }
        out->until_ms = j->until_ms;
    }
    platform_mutex_unlock(&j->lock);
    return waiting;
}

void tmail_app_on_sign_in_opened(struct tmail_app *app, str url) {
    if (app->demo) {
        return;
    }
    struct error err;
    bool opened = platform_open_outside(url, STR(""), STR(""), &err) == status_ok;
    // Copied quietly: the status line says what to do.
    (void)platform_clipboard_set_text(url, &err);
    tmail_app_info(app, opened ? STR("Sign in in your browser (the link is copied, if it didn't open)")
                               : STR("Paste the copied link in your browser to sign in"));
}

void tmail_app_on_signed_in(struct tmail_app *app, struct tmail_app_event *e) {
    if (app->signing_in != nullptr) {
        sign_in_free(app->signing_in);
        app->signing_in = nullptr;
    }
    size_t i = 0;
    if (!tmail_app_account_index(app, buf_str(&e->account), &i)) {
        return;
    }
    struct buf name;
    buf_init(&name, app->a);
    tmail_app_account_name(app, i, &name);
    struct tmail_app_account *acc = &app->accounts.items[i];
    if (e->ok) {
        struct tmail_err err;
        if (!app->demo && e->has_tokens &&
            tmail_kept_token_set(buf_str(&acc->id), buf_str(&e->tokens.refresh), &err) != status_ok) {
            str why = tmail_err_text(&err);
            tmail_app_errorf(app, "%.*s: %.*s", (int)name.len, name.ptr, (int)why.len, why.ptr);
        } else {
            acc->state.kind = tmail_state_connecting;
            tmail_app_infof(app, "%.*s: signed in", (int)name.len, name.ptr);
            tmail_app_check(app, i, STR("")); // it is tried again at once
        }
    } else {
        tmail_app_errorf(app, "%.*s: %.*s", (int)name.len, name.ptr, (int)e->error.len, e->error.ptr);
    }
    buf_drop(&name);
}

void tmail_app_sign_in_stop(struct tmail_app *app) {
    struct tmail_app_sign_in *j = app->signing_in;
    if (j == nullptr) {
        return;
    }
    platform_mutex_lock(&j->lock);
    j->stopped = true;
    if (j->s != nullptr) {
        tmail_sign_in_stop(j->s);
    }
    platform_mutex_unlock(&j->lock);
}

void tmail_app_sign_in_free(struct tmail_app *app) {
    if (app->signing_in != nullptr) {
        sign_in_free(app->signing_in);
        app->signing_in = nullptr;
    }
}
