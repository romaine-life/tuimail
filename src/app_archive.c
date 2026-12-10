// The session's archive, searched from the app (app.rs's search_archive, on_archive_found,
// read_archived, on_archived_read and reading_archive). The palette's "search the archive" asks for
// words; what the archive has comes as a picker, and the one picked opens in the reader as its own,
// in no folder: it can be read, replied to and forwarded, and nothing that changes mail touches it.
// Only a tuimail that goes through its session has an archive (app->link).
#include "app.h"

#include "platform/core.h"

#define ARCHIVE_NOT_HERE "The archive is the session's, and this tuimail doesn't go through it (the session setting)"

bool tmail_app_reading_archive(struct tmail_app *app) {
    bool archived = app->focus == tmail_focus_reader && app->reader != nullptr && app->reader->has_archived;
    if (archived) {
        tmail_app_info(app, STR("This is the archive's copy: it's kept as it was, and can't be changed"));
    }
    return archived;
}

// --- The search, on a thread of its own ---------------------------------------------------------------

struct archive_job {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_session_link *link; // the job's reference
    struct buf query;
    int64_t message; // read: the archive's number
};

static void archive_job_free(struct archive_job *j) {
    tmail_session_link_unref(j->link);
    platform_queue_unref(j->q);
    buf_drop(&j->query);
    ALLOC_DROP(alloc_heap(), j, 1);
}

static void archive_search_run(void *arg) {
    struct archive_job *j = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_archive_found);
    e->job = j->job;
    buf_put(&e->raw, buf_str(&j->query));
    e->found = (struct tmail_founds){.a = alloc_heap()};
    bool failed = false;
    tmail_session_link_search_archive(j->link, buf_str(&j->query), &e->found, &failed, &e->error);
    e->ok = !failed;
    struct platform_queue *q = platform_queue_ref(j->q);
    archive_job_free(j);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

static void archive_read_run(void *arg) {
    struct archive_job *j = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_archived_read);
    e->job = j->job;
    e->archived = j->message;
    enum tmail_answer answer = tmail_answer_failed;
    tmail_session_link_read_archived(j->link, j->message, &answer, &e->raw);
    e->ok = answer == tmail_answer_found;
    e->n = answer == tmail_answer_gone ? 1 : 0;
    struct platform_queue *q = platform_queue_ref(j->q);
    archive_job_free(j);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

static void archive_start(struct tmail_app *app, str query, int64_t message, void (*run)(void *)) {
    struct allocator *a = alloc_heap();
    struct archive_job *j = ALLOC_ZEROED(a, struct archive_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    j->link = tmail_session_link_ref(app->link);
    buf_init(&j->query, a);
    buf_put(&j->query, query);
    j->message = message;
    if (!tmail_app_job_start(app, j->job, run, j)) {
        archive_job_free(j);
        tmail_app_error(app, STR("The archive couldn't be asked"));
    }
}

void tmail_app_search_archive(struct tmail_app *app, str query) {
    if (query.len == 0) {
        return;
    }
    if (app->link == nullptr) {
        tmail_app_error(app, STR(ARCHIVE_NOT_HERE));
        return;
    }
    tmail_app_info(app, STR("Searching the archive…"));
    archive_start(app, query, 0, archive_search_run);
}

void tmail_app_read_archived(struct tmail_app *app, int64_t message) {
    if (app->link == nullptr) {
        tmail_app_error(app, STR(ARCHIVE_NOT_HERE));
        return;
    }
    archive_start(app, STR(""), message, archive_read_run);
}

// --- What came back ---------------------------------------------------------------------------------

// A folder's name as shown, from its name on the server (shown_folder).
static void archive_shown_folder(str folder, struct buf *out) {
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    if (!tmail_utf7_decode(folder, &decoded)) {
        buf_clear(&decoded);
        buf_put(&decoded, folder);
    }
    buf_put(out, buf_str(&decoded));
    buf_drop(&decoded);
}

// "2019-01-03  Ann Lee  Boat insurance  (Work · Inbox)": the first place it is or was, ", deleted
// there" if it's gone from it.
static void archive_row(const struct tmail_app *app, const struct tmail_found *f, struct buf *out) {
    if (f->date > 0) {
        tmail_day_date(f->date, out);
    }
    if (f->date <= 0 || out->len == 0) {
        buf_put(out, STR("no date"));
    }
    buf_put(out, STR("  "));
    tmail_one_line(buf_str(&f->sender), 40, out);
    buf_put(out, STR("  "));
    buf_put(out, buf_str(&f->subject));
    buf_put(out, STR("  ("));
    if (f->places.len > 0) {
        const struct tmail_place *place = &f->places.items[0];
        str account = buf_str(&place->account);
        bool named = false;
        for (size_t i = 0; i < app->accounts.len && !named; i++) {
            if (str_eq(buf_str(&app->accounts.items[i].id), account)) {
                tmail_account_shown_name(&app->accounts.items[i].account, out);
                named = true;
            }
        }
        if (!named) {
            buf_put(out, account);
        }
        buf_put(out, STR(" · "));
        archive_shown_folder(buf_str(&place->folder), out);
        if (!place->still) {
            buf_put(out, STR(", deleted there"));
        }
    }
    buf_put_byte(out, ')');
}

void tmail_app_on_archive_found(struct tmail_app *app, const struct tmail_app_event *e) {
    if (!e->ok) {
        tmail_app_errorf(app, "The archive: %.*s", (int)e->error.len, e->error.ptr);
        return;
    }
    struct buf said;
    buf_init(&said, app->a);
    if (e->found.len == 0) {
        buf_put(&said, STR("The archive has nothing for "));
        tmail_one_line(buf_str(&e->raw), 60, &said);
        tmail_app_info(app, buf_str(&said));
        buf_drop(&said);
        return;
    }
    tmail_app_picker_close(app);
    struct tmail_picker *p = ALLOC_ZEROED(app->a, struct tmail_picker, 1);
    p->kind = tmail_picker_archive;
    buf_init(&p->folder, app->a);
    buf_init(&p->title, app->a);
    buf_put(&p->title, STR(" The archive: "));
    tmail_one_line(buf_str(&e->raw), 40, &p->title);
    buf_put_byte(&p->title, ' ');
    for (size_t i = 0; i < e->found.len; i++) {
        buf_clear(&said);
        archive_row(app, &e->found.items[i], &said);
        tmail_bufs_push(&p->items, buf_str(&said), app->a);
        *DECL_PUSH(p->ids, app->a) = e->found.items[i].id;
    }
    buf_drop(&said);
    app->picker = p;
}

void tmail_app_on_archived_read(struct tmail_app *app, const struct tmail_app_event *e) {
    if (!e->ok) {
        if (e->n == 1) {
            tmail_app_error(app, STR("The archive has no such message"));
        } else {
            tmail_app_errorf(app, "The archive: %.*s", (int)e->raw.len, e->raw.ptr);
        }
        return;
    }
    if (app->accounts.len == 0) {
        return;
    }
    tmail_app_reader_close(app);
    struct tmail_app_reader *r = ALLOC_ZEROED(app->a, struct tmail_app_reader, 1);
    buf_init(&r->folder, app->a);
    buf_put(&r->folder, STR(TMAIL_ARCHIVED_FOLDER));
    buf_init(&r->raw, app->a);
    buf_put(&r->raw, buf_str(&e->raw));
    r->has_raw = true;
    buf_init(&r->error, app->a);
    buf_init(&r->message.folder, app->a);
    buf_put(&r->message.folder, STR(TMAIL_ARCHIVED_FOLDER));
    buf_init(&r->message.preview, app->a);
    tmail_summarize(buf_str(&e->raw), &r->message.summary, app->a);
    r->message.flags.seen = true;
    r->message.size = (uint32_t)(e->raw.len < UINT32_MAX ? e->raw.len : UINT32_MAX);
    r->has_archived = true;
    r->archived = e->archived;
    r->opened_at = platform_timer_ms();
    r->marked_read = true;
    app->reader = r;
    app->focus = tmail_focus_reader;
    tmail_app_render(app);
}
