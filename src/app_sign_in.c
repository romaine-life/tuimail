// Signing in with Microsoft or Google again (app.rs's sign_in, open_sign_in and on_signed_in;
// oauth.c). P, or Enter on an account that needs signing in, starts the browser's sign-in on a
// thread of the app's: the link comes back to open (and is copied, for when it doesn't), then the
// tokens once the browser returns, which go to the account's worker.
#include "app.h"

#include "platform.h"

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
};

static void sign_in_free(struct tmail_app_sign_in *j) {
    platform_queue_unref(j->q);
    platform_mutex_finish(&j->lock);
    buf_drop(&j->client_id);
    buf_drop(&j->client_secret);
    buf_drop(&j->email);
    buf_drop(&j->account);
    ALLOC_DROP(alloc_heap(), j, 1);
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
    if (tmail_sign_in_start(&client, buf_str(&j->email), &s, &err) == status_ok) {
        platform_mutex_lock(&j->lock);
        j->s = s;
        if (j->stopped) {
            tmail_sign_in_stop(s);
        }
        platform_mutex_unlock(&j->lock);
        struct tmail_app_event *opened = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
        tmail_app_event_init(opened, tmail_app_sign_in_opened);
        buf_put(&opened->raw, tmail_sign_in_url(s));
        tmail_app_post(j->q, opened);
        tmail_tokens_init(&e->tokens);
        e->has_tokens = true;
        ok = tmail_sign_in_finish(s, &e->tokens, &err) == status_ok;
        platform_mutex_lock(&j->lock);
        j->s = nullptr;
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
    struct allocator *a = alloc_heap();
    struct tmail_app_sign_in *j = ALLOC_ZEROED(a, struct tmail_app_sign_in, 1);
    platform_mutex_init(&j->lock);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->number = i + 1;
    j->provider = client.provider;
    buf_init(&j->client_id, a);
    buf_put(&j->client_id, client.id);
    buf_init(&j->client_secret, a);
    buf_put(&j->client_secret, client.secret);
    buf_init(&j->email, a);
    buf_put(&j->email, buf_str(&acc->account.email));
    buf_init(&j->account, a);
    buf_put(&j->account, buf_str(&acc->id));
    if (!tmail_app_job_start(app, j->job, sign_in_run, j)) {
        sign_in_free(j);
        tmail_app_error(app, STR("Couldn't start signing in"));
        return;
    }
    app->signing_in = j;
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
        if (acc->worker != nullptr && e->has_tokens) {
            tmail_worker_use_tokens(acc->worker, &e->tokens);
            e->has_tokens = false;
        }
        acc->state.kind = tmail_state_connecting;
        tmail_app_check(app, i, true);
        tmail_app_infof(app, "%.*s: signed in", (int)name.len, name.ptr);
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
