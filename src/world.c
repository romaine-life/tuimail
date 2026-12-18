// The world's moves (notify.rs's follow_moves and respawn_onto; ordos.md 5.2, tuimail's move =
// "message"). A tuimail in a pane of a world hears, on a thread of its own, the world's typed
// Moving for it, and restarts onto the new build at its next safe moment, as a ready release does;
// and whether a client is attached to its session: a session no client is attached to is out of
// sight, so a move reaching a tuimail nobody shows moves it at once (TUI-20).
#include "app.h"

#include "platform.h"

#include <sessions/calls.h>
#include <sessions/door.h>

struct tmail_world_moves {
    struct platform_mutex lock;
    // The app's own World (ORD-1004), read on its run thread, never closed here; its subscription is, while it
    // hears, to stop it. nullptr outside ix, where tuimail hears nothing.
    struct lang_world *app;
    // Its run's line to the core, which its calls go through, and its pane (has_pane false for none).
    struct sessions_door_line *line;
    bool has_pane;
    uint32_t pane;
    struct lang_subscription *hearing; // app's, under lock
    bool stopped;
    struct platform_queue *q; // the app's, referenced
    struct platform_thread *thread;
};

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

// Whether a client of the world is attached to this tuimail's session, by a call on the core through the run's line.
// One the world can't answer counts as attached, as tuimail took it before it asked (TUI-20).
static bool session_attached(const struct tmail_world_moves *m) {
    if (!m->has_pane) {
        return true;
    }
    struct lang_pane_id me = {.id = m->pane};
    struct lang_target target = {.target.pane = &me, .target_case = lang_target_is_pane};
    struct lang_field_ref field = {0};
    lang_field_ref_set_known(&field, lang_field_session_attached);
    struct lang_record *record = nullptr;
    struct sessions_call_error werr;
    bool attached = true;
    if (sessions_call_record(m->line, &target, &field, 1, alloc_heap(), &record, &werr) == status_ok &&
        record != nullptr) {
        attached = tmail_world_attached_in(record);
    }
    lang_free(alloc_heap(), &lang_record_desc, record);
    return attached;
}

static void post_attached(const struct tmail_world_moves *m) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_attached);
    e->ok = session_attached(m);
    tmail_app_post(m->q, e);
}

// It hears on the app's own World (the events come on its stream: requests answers a subscription off the queue, no
// command): a move carries the whole process (the world holds its apps at their stopping spots), so a Moving is never
// this tuimail's to restart for, and only clients attaching and leaving are heard.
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
    post_attached(m);
    struct lang_event *event = nullptr;
    while (lang_subscription_recv(heard, &event)) {
        post_attached(m);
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
    if (m->app == nullptr || m->line == nullptr) {
        tmail_log_note(STR("no world to hear: tuimail hears no move"), TMAIL_NO_ACCOUNT);
        return;
    }
    moves_run_in_process(m);
}

struct tmail_world_moves *tmail_world_follow(struct platform_queue *q) {
    struct tmail_world_moves *m = ALLOC_ZEROED(alloc_heap(), struct tmail_world_moves, 1);
    platform_mutex_init(&m->lock);
    m->q = platform_queue_ref(q);
    m->app = lang_world_current();
    m->line = sessions_core_line_current();
    const struct lang_app_caller *caller = m->app != nullptr ? lang_world_app_caller(m->app) : nullptr;
    if (caller != nullptr && caller->has_pane) {
        m->has_pane = true;
        m->pane = caller->pane;
    }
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
    // Its pane's program ended and started again on the new build's words, by a call on the core (pane respawn -k's
    // work) through the run's line.
    const struct lang_world *app = lang_world_current();
    const struct lang_app_caller *caller = app != nullptr ? lang_world_app_caller(app) : nullptr;
    if (caller == nullptr || !caller->has_pane) {
        error_set(err, "no world to start tuimail again in: it runs in no pane of one");
        return status_failed;
    }
    struct lang_program program = {0};
    respawn_argv(exe, &program.argv);
    struct sessions_call_error werr;
    enum status s = sessions_call_pane_respawn(sessions_core_line_current(), caller->pane, &program, false, &werr);
    lang_strs_drop(alloc_heap(), &program.argv);
    if (s != status_ok) {
        error_set(err, "the world didn't start tuimail again: %s", werr.error.text);
        return status_failed;
    }
    // The world is ending this run.
    struct platform_queue *never = platform_queue_new(alloc_heap(), sizeof(char));
    char nothing;
    (void)platform_queue_recv(never, &nothing);
    platform_queue_unref(never);
    return status_ok;
}
