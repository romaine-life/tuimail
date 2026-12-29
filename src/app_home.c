// The mail asked for again by itself, once it couldn't be: on a job, never on the thread that draws, as an ask of a PC
// that is connected and can't answer lasts long. One at a time, and what it brings is taken in as an event.
#include "app.h"

#include <retry.h>

#include "platform/core.h"

// What is asked of one account.
struct home_account {
    struct buf id;
    bool wants_folders;
    struct tmail_folders folders;
    bool wants_list;
    bool has_folder; // else the search is over all of them
    struct buf folder;
    struct tmail_messages found;
};

struct tmail_home_ask {
    struct platform_queue *q;
    uint64_t job;
    struct tmail_store store; // the job's own, with no limit but its stop
    struct retry_stop *stop;
    uint64_t turn; // the rest of the list that was read then; 0: the list, which couldn't be read
    bool opening; // the start's reading, which couldn't be made then
    bool (*first)(struct tmail_store *store, str dir, struct tmail_err *err);
    struct buf dir;
    struct buf name; // which list it is
    bool has_search;
    struct buf search;
    struct home_account *of; // n of them
    size_t n;
    bool failed;
    struct tmail_err why;
};

void tmail_home_ask_free(struct tmail_home_ask *h) {
    struct allocator *a = alloc_heap();
    for (size_t i = 0; i < h->n; i++) {
        buf_drop(&h->of[i].id);
        buf_drop(&h->of[i].folder);
        tmail_folders_drop(&h->of[i].folders);
        tmail_messages_drop(&h->of[i].found);
    }
    ALLOC_DROP(a, h->of, h->n + 1);
    buf_drop(&h->dir);
    buf_drop(&h->name);
    buf_drop(&h->search);
    retry_stop_free(h->stop);
    platform_queue_unref(h->q);
    ALLOC_DROP(a, h, 1);
}

// The first that fails ends it: the others would wait as long, for the same.
static bool home_ask(struct tmail_home_ask *h) {
    if (h->opening) {
        if (tmail_store_open(&h->store, &h->why) != status_ok) {
            return false;
        }
        struct tmail_err err;
        if (h->first != nullptr) {
            (void)h->first(&h->store, buf_str(&h->dir), &err); // tried again at the next start, and logged
        }
    }
    for (size_t i = 0; i < h->n; i++) {
        struct home_account *of = &h->of[i];
        str id = buf_str(&of->id);
        if (of->wants_folders &&
            tmail_store_folders(&h->store, id, &of->folders, alloc_heap(), &h->why) != status_ok) {
            return false;
        }
        str folder = buf_str(&of->folder);
        str search = buf_str(&h->search);
        if (of->wants_list && tmail_app_list_read(&h->store, id, of->has_folder ? &folder : nullptr,
                                                  h->has_search ? &search : nullptr, TMAIL_MAX_LISTED, &of->found, alloc_heap(),
                                                  &h->why) != status_ok) {
            return false;
        }
    }
    return true;
}

static void home_run(void *arg) {
    struct tmail_home_ask *h = arg;
    h->failed = !home_ask(h);
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_home);
    e->job = h->job;
    e->home = h;
    struct platform_queue *q = platform_queue_ref(h->q);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

// How long after a try that failed the database is asked again.
#define HOME_AGAIN_MS 3000U

uint64_t tmail_app_home_due(const struct tmail_app *app) {
    if (app->home_asked == nullptr && app->list_part && !app->list_part_failed) {
        return 0;
    }
    if (app->home_asked != nullptr || !(app->away || app->list_part || app->list_failed || tmail_limit_silent(app->store.limit))) {
        return UINT64_MAX;
    }
    return platform_timer_ms() - app->list_tried < HOME_AGAIN_MS ? app->list_tried + HOME_AGAIN_MS : 0;
}

void tmail_app_ask_home(struct tmail_app *app) {
    if (platform_timer_ms() < tmail_app_home_due(app)) {
        return;
    }
    struct allocator *a = alloc_heap();
    struct tmail_home_ask *h = ALLOC_ZEROED(a, struct tmail_home_ask, 1);
    h->q = platform_queue_ref(app->events);
    h->job = tmail_app_job_id(app);
    h->stop = retry_stop_new();
    h->store = (struct tmail_store){.line = app->store.line, .stop = h->stop};
    h->opening = app->away;
    h->turn = app->list_part ? app->list_turn : 0;
    h->first = app->has_data_dir ? app->home_first : nullptr;
    buf_init(&h->dir, a);
    buf_put(&h->dir, buf_str(&app->data_dir));
    buf_init(&h->name, a);
    tmail_app_list_name(app, &h->name);
    h->has_search = app->has_search;
    buf_init(&h->search, a);
    buf_put(&h->search, buf_str(&app->search));
    h->n = app->accounts.len;
    h->of = ALLOC_ZEROED(a, struct home_account, h->n + 1);
    for (size_t i = 0; i < h->n; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        struct home_account *of = &h->of[i];
        buf_init(&of->id, a);
        buf_put(&of->id, buf_str(&acc->id));
        of->wants_folders = acc->folders.len == 0;
        // Of a start that waited, the list is what the restore makes of the place.
        of->wants_list = !h->opening && (app->place.all_inboxes || app->place.account == i);
        of->has_folder = app->place.all_inboxes || !app->has_search;
        buf_init(&of->folder, a);
        buf_put(&of->folder, app->place.all_inboxes ? tmail_app_inbox(acc) : buf_str(&app->place.folder));
    }
    if (!tmail_app_job_start(app, h->job, home_run, h)) {
        tmail_home_ask_free(h);
        app->list_tried = platform_timer_ms();
        app->list_part_failed = app->list_part;
        return;
    }
    app->home_asked = h->stop;
}

// The folders of the accounts that had none, and whether the accounts are still those asked about.
static bool home_folders(struct tmail_app *app, struct tmail_home_ask *h) {
    bool same = h->n == app->accounts.len;
    for (size_t i = 0; i < h->n && i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        if (!str_eq(buf_str(&acc->id), buf_str(&h->of[i].id))) {
            same = false;
        } else if (h->of[i].wants_folders && acc->folders.len == 0) {
            tmail_folders_drop(&acc->folders);
            acc->folders = h->of[i].folders; // moved
            h->of[i].folders = (struct tmail_folders){0};
        }
    }
    return same;
}

struct tmail_messages *tmail_home_found(struct tmail_home_ask *h, size_t i) {
    return &h->of[i].found;
}

// The mail can be read: the first account's inbox, then what was saved laid over it, and what a run begins. Without an
// account only the list is read. What was saved waits for one then: laid over nothing it would be lost, a message being
// written too, as the next save is without it.
static void home_ready(struct tmail_app *app) {
    const bool any = app->accounts.len > 0;
    if (any) {
        tmail_app_place_set(app, false, 0, tmail_app_inbox(&app->accounts.items[0]));
        tmail_app_sync_sidebar(app);
    }
    tmail_app_reload(app);
    if (any && app->home_back != nullptr) {
        app->home_back(app);
    }
    if (any && app->home_begin != nullptr) {
        app->home_begin(app);
    }
}

void tmail_app_late_accounts(struct tmail_app *app) {
    if (app->away || app->accounts.len > 0 || app->home_accounts == nullptr) {
        return;
    }
    app->home_accounts(app);
    if (app->accounts.len > 0) {
        tmail_log_note(STR("the accounts came after the start"), TMAIL_NO_ACCOUNT);
        home_ready(app);
    }
}

void tmail_app_on_home(struct tmail_app *app, struct tmail_home_ask *h) {
    app->home_asked = nullptr;
    app->list_tried = platform_timer_ms();
    if (h->failed) {
        if (app->away || app->list_failed) {
            buf_clear(&app->list_why);
            tmail_one_line(tmail_err_text(&h->why), 300, &app->list_why);
        }
        app->list_part_failed = app->list_part;
        return;
    }
    tmail_limit_answers(app->store.limit);
    bool same = home_folders(app, h);
    if (h->opening) {
        app->away = false;
        app->store.away = false;
        app->list_failed = false;
        home_ready(app);
        tmail_app_late_accounts(app); // they may have come meanwhile
        return;
    }
    if (h->turn != 0 && !app->list_failed) {
        // Read again since, the first rows are newer than these: the rest is asked for once more, if it is still wanted.
        if (same && h->turn == app->list_turn) {
            tmail_app_list_show(app, h);
        }
        return;
    }
    // He may be elsewhere by now, or have read the list himself.
    struct buf name;
    buf_init(&name, app->a);
    tmail_app_list_name(app, &name);
    same = same && app->list_failed && str_eq(buf_str(&name), buf_str(&h->name));
    buf_drop(&name);
    if (same) {
        tmail_app_list_show(app, h);
    } else {
        tmail_app_reload(app);
    }
}
