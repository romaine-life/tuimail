// A message's bytes, for what the window does with them (tmail_app_body). Those that come soon are read on the window's
// thread. The rest of the time a message has files and the way from home is slow (away from home, a weak Wi-Fi): it is then
// read on a thread of its own, for as long as that takes, and comes as one that was downloaded does.
#include "app.h"

#include <platform/core.h>
#include <platform/thread.h>
#include <retry.h>

// The thread's until its event comes, but for what the window uses meanwhile: stop, wanted, and which message it is, which
// never changes.
struct tmail_app_reading {
    struct platform_queue *q;
    uint64_t job;
    struct retry_stop *stop;
    struct tmail_store store; // the thread's own, with no limit but its stop
    size_t account;
    struct buf id; // the account's
    struct buf folder;
    uint32_t uid;
    bool wanted; // the window's: for more than the message he has open, so it is read to its end
    bool found;
};

void tmail_app_reading_free(struct tmail_app_reading *r) {
    if (r == nullptr) {
        return;
    }
    platform_queue_unref(r->q);
    retry_stop_free(r->stop);
    buf_drop(&r->id);
    buf_drop(&r->folder);
    ALLOC_DROP(alloc_heap(), r, 1);
}

static void body_read_run(void *arg) {
    struct tmail_app_reading *r = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_body_read);
    e->job = r->job;
    e->reading = r;
    struct tmail_err err;
    e->ok = tmail_store_body(&r->store, buf_str(&r->id), buf_str(&r->folder), r->uid, &e->raw, &r->found, &err) ==
            status_ok;
    if (!e->ok) {
        tmail_one_line(tmail_err_text(&err), 300, &e->error);
    }
    struct platform_queue *q = platform_queue_ref(r->q);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

static struct tmail_app_reading *body_reading(struct tmail_app *app, size_t i, str folder, uint32_t uid) {
    for (size_t k = 0; k < app->readings.len; k++) {
        struct tmail_app_reading *r = app->readings.items[k];
        if (r->account == i && r->uid == uid && str_eq(buf_str(&r->folder), folder) && !retry_stopped(r->stop)) {
            return r;
        }
    }
    return nullptr;
}

STATUS static enum status body_read_start(struct tmail_app *app, size_t i, str folder, uint32_t uid, bool opened,
                                          struct tmail_err *err) {
    struct tmail_app_reading *r = ALLOC_ZEROED(alloc_heap(), struct tmail_app_reading, 1);
    r->q = platform_queue_ref(app->events);
    r->job = tmail_app_job_id(app);
    r->stop = retry_stop_new();
    r->store = (struct tmail_store){.line = app->store.line, .stop = r->stop};
    r->account = i;
    buf_init(&r->id, alloc_heap());
    buf_put(&r->id, buf_str(&app->accounts.items[i].id));
    buf_init(&r->folder, alloc_heap());
    buf_put(&r->folder, folder);
    r->uid = uid;
    r->wanted = !opened;
    if (!tmail_app_job_start(app, r->job, body_read_run, r)) {
        tmail_app_reading_free(r);
        struct error none;
        error_set(&none, "it couldn't be started");
        tmail_fail_from(err, TMAIL_CLASS(store), &none);
        return status_failed;
    }
    *DECL_PUSH(app->readings, app->a) = r;
    return status_ok;
}

// He has gone on from those that were only for him to read, of folder or (nullptr) of any.
static void bodies_left(struct tmail_app *app, const str *folder) {
    for (size_t k = 0; k < app->readings.len; k++) {
        struct tmail_app_reading *r = app->readings.items[k];
        if (!r->wanted && (folder == nullptr || str_eq(buf_str(&r->folder), *folder))) {
            retry_stop_now(r->stop); // its event frees it
        }
    }
}

enum tmail_body_at tmail_app_body(struct tmail_app *app, size_t i, str folder, uint32_t uid, bool opened,
                                  struct buf *raw, struct tmail_err *err) {
    struct tmail_app_reading *r = body_reading(app, i, folder, uid);
    if (r != nullptr) {
        r->wanted = r->wanted || !opened;
        return tmail_body_coming;
    }
    if (opened) {
        bodies_left(app, &folder); // of the archive's the last he picked opens: none has closed the one before
    }
    bool found = false;
    bool late = false;
    if (tmail_store_body_soon(&app->store, buf_str(&app->accounts.items[i].id), folder, uid, raw, &found, &late, err) !=
        status_ok) {
        return tmail_body_unread;
    }
    if (!late) {
        return found ? tmail_body_here : tmail_body_none;
    }
    return body_read_start(app, i, folder, uid, opened, err) == status_ok ? tmail_body_coming : tmail_body_unread;
}

void tmail_app_bodies_left(struct tmail_app *app) {
    bodies_left(app, nullptr);
}

void tmail_app_bodies_stop(struct tmail_app *app) {
    for (size_t k = 0; k < app->readings.len; k++) {
        retry_stop_now(app->readings.items[k]->stop); // its event frees it
    }
    if (app->readings.a != nullptr) {
        ALLOC_DROP(app->readings.a, app->readings.items, app->readings.cap);
    }
    app->readings = (struct tmail_app_readings){};
}

void tmail_app_on_body_read(struct tmail_app *app, struct tmail_app_event *e) {
    struct tmail_app_reading *r = e->reading;
    for (size_t k = 0; k < app->readings.len; k++) {
        if (app->readings.items[k] == r) {
            app->readings.items[k] = app->readings.items[--app->readings.len];
            break;
        }
    }
    if (retry_stopped(r->stop)) {
        return; // he went on to another
    }
    const str folder = buf_str(&r->folder);
    const enum tmail_answer answer = !e->ok ? tmail_answer_failed : r->found ? tmail_answer_found : tmail_answer_gone;
    const str bytes = e->ok ? buf_str(&e->raw) : buf_str(&e->error);
    if (str_eq(folder, STR(TMAIL_ARCHIVE_FOLDER))) {
        tmail_app_archived_came(app, r->account, r->uid, answer, bytes);
        return;
    }
    if (e->ok) {
        tmail_app_body_came(app, r->account, folder, r->uid, answer, bytes);
        return;
    }
    struct buf why;
    buf_init(&why, app->a);
    buf_format(&why, TMAIL_UNREAD_NOW "%.*s", (int)e->error.len, e->error.ptr);
    tmail_app_body_came(app, r->account, folder, r->uid, tmail_answer_failed, buf_str(&why));
    buf_drop(&why);
}
