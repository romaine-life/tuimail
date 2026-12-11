// The world's moves (notify.rs's follow_moves and respawn_onto; ordos.md 5.2, tuimail's move =
// "message"). A tuimail in a pane of a world hears, on a thread of its own, the world's typed
// Moving for it, and restarts onto the new build at its next safe moment, as a ready release does;
// and whether a client is attached to its session: a session no client is attached to is out of
// sight, so a move reaching a tuimail nobody shows moves it at once (TUI-20).
#include "app.h"

#include "platform.h"

struct tmail_world_moves {
    struct platform_mutex lock;
    struct lang_world *world; // the subscription's, while it hears: closed to stop it
    // The app's own World in the world's process (ORD-1004), read on its run thread: the process is
    // no world's caller, so it is asked instead, and never closed here; its subscription is, while
    // it hears, to stop it.
    struct lang_world *app;
    struct lang_subscription *hearing; // app's, under lock
    bool stopped;
    struct platform_queue *q; // the app's, referenced
    struct platform_thread *thread;
};

// The world the calling process is in, found by its facts (lang_world_connect_caller).
STATUS static enum status connect_caller(struct lang_mine *mine, struct lang_world_error *werr) {
    *mine = (struct lang_mine){0};
    struct platform_caller_facts f;
    platform_caller_facts(alloc_heap(), &f);
    struct lang_caller_facts facts = {
        .tty = buf_str(&f.tty),
        .working_directory = buf_str(&f.working_directory),
        .parent_pids = {f.parent_pids.items, f.parent_pids.len},
        .pid = f.pid,
    };
    enum status s = lang_world_connect_caller(alloc_heap(), buf_str(&f.ix), &facts, mine, werr);
    platform_caller_facts_drop(&f);
    return s;
}

bool tmail_world_attached_in(const struct lang_record *record) {
    for (size_t i = 0; i < record->values.len; i++) {
        const struct lang_field_value *fv = &record->values.items[i];
        const enum lang_field *known = fv->field == nullptr ? nullptr : lang_field_ref_get_known(fv->field);
        if (known == nullptr || *known != lang_field_session_attached) {
            continue;
        }
        const int64_t *number = fv->value == nullptr ? nullptr : lang_value_get_number(fv->value);
        return number == nullptr || *number > 0;
    }
    return true;
}

// Whether a client of the world is attached to this tuimail's session, asked on a connection of its
// own (the one that hears moves is a subscription), or in the world's process on the app's World.
// One the world can't answer counts as attached, as tuimail took it before it asked (TUI-20).
static bool session_attached(struct lang_world *app) {
    struct lang_mine mine = {.world = app};
    struct lang_world_error werr;
    if (app == nullptr && connect_caller(&mine, &werr) != status_ok) {
        lang_mine_drop(&mine);
        return true;
    }
    struct lang_caller caller = {0};
    struct lang_target target = {0};
    lang_target_set_caller(&target, &caller);
    struct lang_field_ref field = {0};
    lang_field_ref_set_known(&field, lang_field_session_attached);
    struct lang_query query = {.target = &target, .fields = {&field, 1}};
    struct lang_record *record = nullptr;
    bool attached = true;
    if (lang_world_query(mine.world, &query, &record, &werr) == status_ok && record != nullptr) {
        attached = tmail_world_attached_in(record);
    }
    lang_free(alloc_heap(), &lang_record_desc, record);
    if (app == nullptr) {
        lang_mine_drop(&mine);
    }
    return attached;
}

static void post_attached(struct platform_queue *q, struct lang_world *app) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_attached);
    e->ok = session_attached(app);
    tmail_app_post(q, e);
}

static void post_moving(struct platform_queue *q, str exe) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_moving);
    buf_put(&e->raw, exe);
    tmail_app_post(q, e);
}

// It hears on one connection for the world's life: the sessions role carries it across its own
// move, so its end means the world is gone, which is logged once with what tuimail no longer hears.
// In the world's process it hears on the app's own World: a move there carries the whole process
// (the world holds its apps at their stopping spots), so a Moving is never this tuimail's to restart
// for, and only clients attaching and leaving are heard.
static void moves_run_in_process(struct tmail_world_moves *m) {
    int32_t kinds[] = {lang_event_client_attached, lang_event_client_detached};
    struct lang_subscribe subscribe = {.events = {kinds, 2}};
    struct lang_subscription *heard = nullptr;
    struct lang_world_error werr;
    platform_mutex_lock(&m->lock);
    bool go = !m->stopped;
    platform_mutex_unlock(&m->lock);
    if (!go) {
        return;
    }
    if (lang_world_subscribe(m->app, &subscribe, &heard, &werr) != status_ok) {
        tmail_log_warning(STR("the world refused to tell tuimail of its clients"), TMAIL_NO_ACCOUNT);
        return;
    }
    platform_mutex_lock(&m->lock);
    m->hearing = heard;
    if (m->stopped) {
        lang_subscription_close(heard);
    }
    platform_mutex_unlock(&m->lock);
    post_attached(m->q, m->app);
    struct lang_event *event = nullptr;
    while (lang_subscription_recv(heard, &event)) {
        post_attached(m->q, m->app);
        lang_free(alloc_heap(), &lang_event_desc, event);
        event = nullptr;
    }
    platform_mutex_lock(&m->lock);
    m->hearing = nullptr;
    platform_mutex_unlock(&m->lock);
    lang_subscription_free(heard);
}

static void moves_run(void *arg) {
    struct tmail_world_moves *m = arg;
    if (m->app != nullptr) {
        moves_run_in_process(m);
        return;
    }
    struct lang_mine mine;
    struct lang_world_error werr;
    if (connect_caller(&mine, &werr) != status_ok) {
        lang_mine_drop(&mine);
        tmail_log_note(STR("no world to hear: tuimail hears no move"), TMAIL_NO_ACCOUNT);
        return;
    }
    platform_mutex_lock(&m->lock);
    bool go = mine.has_pane && !m->stopped;
    if (go) {
        m->world = mine.world;
    }
    platform_mutex_unlock(&m->lock);
    if (!go) {
        lang_mine_drop(&mine);
        return;
    }
    int32_t kinds[] = {lang_event_moving, lang_event_client_attached, lang_event_client_detached};
    struct lang_subscribe subscribe = {.events = {kinds, 3}};
    struct lang_subscription *moves = nullptr;
    if (lang_world_subscribe(mine.world, &subscribe, &moves, &werr) != status_ok) {
        platform_mutex_lock(&m->lock);
        bool stopped = m->stopped;
        m->world = nullptr;
        platform_mutex_unlock(&m->lock);
        if (!stopped) {
            tmail_log_warning(STR("the world refused to tell tuimail of its moves: it hears no move"),
                              TMAIL_NO_ACCOUNT);
        }
        lang_mine_drop(&mine);
        return;
    }
    post_attached(m->q, nullptr);
    struct lang_event *event = nullptr;
    while (lang_subscription_recv(moves, &event)) {
        const struct lang_moving *moving = lang_event_get_moving(event);
        if (moving != nullptr && str_eq(moving->role, STR("tuimail"))) {
            post_moving(m->q, moving->exe);
        } else if (event->event_case == lang_event_is_client_attached ||
                   event->event_case == lang_event_is_client_detached) {
            post_attached(m->q, nullptr);
        }
        lang_free(alloc_heap(), &lang_event_desc, event);
        event = nullptr;
    }
    platform_mutex_lock(&m->lock);
    bool stopped = m->stopped;
    m->world = nullptr;
    platform_mutex_unlock(&m->lock);
    if (!stopped) {
        tmail_log_warning(
            STR("the world's connection ended, so its world is gone: tuimail no longer hears the world's moves"),
            TMAIL_NO_ACCOUNT);
    }
    lang_subscription_free(moves);
    lang_mine_drop(&mine);
}

struct tmail_world_moves *tmail_world_follow(struct platform_queue *q) {
    struct tmail_world_moves *m = ALLOC_ZEROED(alloc_heap(), struct tmail_world_moves, 1);
    platform_mutex_init(&m->lock);
    m->q = platform_queue_ref(q);
    m->app = lang_world_current();
    struct error err;
    if (platform_thread_start(moves_run, m, 0, "tuimail-moves", &m->thread, &err) != status_ok) {
        m->thread = nullptr;
        tmail_log_warning(STR("no thread to hear the world on: tuimail hears no move"), TMAIL_NO_ACCOUNT);
    }
    return m;
}

void tmail_world_stop(struct tmail_world_moves *m) {
    if (m == nullptr) {
        return;
    }
    platform_mutex_lock(&m->lock);
    m->stopped = true;
    if (m->hearing != nullptr) {
        lang_subscription_close(m->hearing);
    }
    if (m->world != nullptr) {
        // Its subscription ends, and so does the thread.
        lang_world_close(m->world);
    }
    platform_mutex_unlock(&m->lock);
    if (m->thread != nullptr) {
        platform_thread_join(m->thread);
    }
    platform_queue_unref(m->q);
    platform_mutex_finish(&m->lock);
    ALLOC_DROP(alloc_heap(), m, 1);
}

// The new build's tuimail, as this one started: with no arguments.
static void respawn_argv(str exe, struct lang_strs *argv) {
    lang_strs_push(alloc_heap(), argv, exe);
    lang_strs_push(alloc_heap(), argv, STR("tuimail"));
}

enum status tmail_respawn_onto(str exe, struct error *err) {
    struct lang_mine mine;
    struct lang_world_error werr;
    if (connect_caller(&mine, &werr) != status_ok) {
        error_set(err, "no world to start tuimail again in: %s", werr.text.text);
        lang_mine_drop(&mine);
        return status_failed;
    }
    struct lang_program program = {0};
    respawn_argv(exe, &program.argv);
    struct lang_caller caller = {0};
    struct lang_target target = {0};
    lang_target_set_caller(&target, &caller);
    struct lang_pane_respawn respawn = {.target = &target, .program = &program, .kill = true};
    enum status s = lang_world_pane_respawn(mine.world, &respawn, &werr);
    lang_strs_drop(alloc_heap(), &program.argv);
    lang_mine_drop(&mine);
    if (s != status_ok) {
        error_set(err, "the world didn't start tuimail again: %s", werr.text.text);
        return status_failed;
    }
    // The world is ending this process.
    struct platform_queue *never = platform_queue_new(alloc_heap(), sizeof(char));
    char nothing;
    (void)platform_queue_recv(never, &nothing);
    platform_queue_unref(never);
    return status_ok;
}
