// The run (app.rs's App::run and lib.rs's terminal half of start): the terminal taken over, then
// one loop over what the terminal says, the app's events and what the app does by itself when its time
// comes (tmail_app_due); between them it sleeps. The terminal is read on a thread of its own (the Rust's
// EventStream), which puts what it reads on the app's queue, so one blocking wait serves both.
#include "app.h"

#include <stdatomic.h>

#include "language.h"
#include "language/settings_in_force.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/thread.h"
#include "tui_event.h"
#include "tui_native.h"
#include "tui_term.h"

// How soon after an event tmail_app_on_tick looks at what it left, and how often at most: several that come together
// are told as one.
#define TICK_MS 250u

// Set when the run ends: the reader stops at its next wake.
static atomic_bool run_reader_stop;

static struct tmail_app_event *run_event_new(enum tmail_app_event_kind kind) {
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, kind);
    return e;
}

// The terminal's events onto the app's queue: whatever else is already waiting is read with each,
// so a paste that comes as keystrokes arrives at once. A terminal that can't be read quits the app,
// as the Rust's stream ending did.
static void run_reader(void *arg) {
    struct platform_queue *q = arg;
    for (;;) {
        bool ready = false;
        struct error err;
        if (tui_event_poll(UINT64_MAX, &ready, &err) != status_ok) {
            tmail_app_post(q, run_event_new(tmail_app_quit)); // the pane has closed
            break;
        }
        if (atomic_load(&run_reader_stop)) {
            break;
        }
        if (!ready) {
            continue;
        }
        struct tmail_app_event *e = run_event_new(tmail_app_terminal);
        e->terminal.a = alloc_heap();
        bool ended = false;
        do {
            struct tui_event *ev = DECL_PUSH(e->terminal, alloc_heap());
            // Counted until the app has acted on it: a move waits for it (tui_event_read_handing).
            if (tui_event_read_handing(ev, &err) != status_ok) {
                e->terminal.len--;
                ended = true;
                break;
            }
        } while (e->terminal.len < TMAIL_MAX_PROMPT && tui_event_poll(0, &ready, &err) == status_ok && ready);
        if (e->terminal.len > 0) {
            tmail_app_post(q, e);
        } else {
            tmail_app_event_free(e);
        }
        if (ended) {
            tmail_app_post(q, run_event_new(tmail_app_quit));
            break;
        }
    }
}

// The terminal as it was: the modes off, raw mode off and the alternate screen left; a native pane
// hung up.
static void run_restore(bool native) {
    struct error err;
    if (!native) {
        (void)tui_term_execute(tui_cmd_disable_focus_change, &err);
        (void)tui_term_execute(tui_cmd_disable_bracketed_paste, &err);
    }
    tui_restore();
}

STATUS static enum status run_draw(struct tmail_app *app, struct tui_terminal *t, struct error *err) {
    struct tui_frame frame;
    if (tui_terminal_begin(t, &frame, err) != status_ok) {
        return status_failed;
    }
    tmail_ui_draw(app, frame.buffer);
    return tui_terminal_end(t, &frame, err);
}

// What closing tuimail's pane does now: nothing while it asks something, Esc to what else is over the list, else Ctrl-c,
// which asks first about what hasn't reached the server or a message being written.
static void run_say_close(const struct tmail_app *app) {
    struct tui_key_event key = tui_key_new(tui_char('c'), TUI_KEY_CONTROL);
    if (app->confirm != nullptr) {
        key = tui_key_new(tui_key_code(tui_key_null), 0);
    } else if (app->prompt != nullptr || app->picker != nullptr || app->has_help || app->palette != nullptr) {
        key = tui_key_new(tui_key_code(tui_key_esc), 0);
    }
    tui_event_close_key(key);
}

// What a run begins once the mail can be read: at its start, or as the database can be asked at last.
static void run_begin(struct tmail_app *app) {
    tmail_app_listen_for_agents(app);
    tmail_app_follow(app);
}

static void run_settings_changed(void *events) {
    tmail_app_post(events, run_event_new(tmail_app_settings));
}

STATUS static enum status run_loop(struct tmail_app *app, struct tui_terminal *t, struct error *err) {
    app->home_begin = run_begin;
    if (!app->away && app->accounts.len > 0) { // else it begins with them (app_home.c)
        run_begin(app);
    }
    uint64_t tick = platform_timer_ms() + TICK_MS;
    for (;;) {
        if (run_draw(app, t, err) != status_ok) {
            return status_failed;
        }
        tmail_app_after_draw(app);
        run_say_close(app);
        // Written only when where the person is changed (saved.c), before the wait, which is a move's stopping spot.
        tmail_saved_checkpoint(app);
        tmail_app_writing_turn(app);
        // Every event comes back through here, so the first safe moment after release-ready is
        // seen as it comes.
        tmail_app_restart_if_due(app);
        if (app->quit) {
            return status_ok;
        }
        uint64_t now = platform_timer_ms();
        bool came = tmail_app_wait_event(app, tick > now ? tick - now : 0);
        now = platform_timer_ms();
        if (came && tick > now + TICK_MS) {
            tick = now + TICK_MS;
        }
        if (now >= tick) {
            tmail_app_on_tick(app);
            tick = tmail_app_due(app);
            tick = tick > now + TICK_MS ? tick : now + TICK_MS;
        }
    }
}

enum status tmail_run(struct tmail_app *app, struct error *err) {
    struct tui_terminal terminal;
    struct tui_escape_backend backend;
    // A native pane in a world (kb c-world-native-panes-now), else the terminal.
    if (tui_init_native(&terminal, &backend, app->a, err) != status_ok) {
        tui_restore();
        return status_failed;
    }
    bool native = terminal.backend != &backend.base;
    // A pasted path arrives as one event instead of keystrokes; the terminal says when its window
    // loses and gets the focus: a waiting release restarts only out of sight (release.c). A native
    // pane's pastes and focus come as messages already.
    if (!native && (tui_term_execute(tui_cmd_enable_bracketed_paste, err) != status_ok ||
                    tui_term_execute(tui_cmd_enable_focus_change, err) != status_ok)) {
        run_restore(native);
        tui_terminal_drop(&terminal);
        tui_escape_backend_drop(&backend);
        return status_failed;
    }
    struct buf term;
    buf_init(&term, app->a);
    (void)platform_env(platform_env_term, &term);
    backend.notify = tmail_notify_code(app->settings.notifications, buf_str(&term));
    buf_drop(&term);
    app->terminal = &terminal;
    app->notify_code = &backend.notify;
    atomic_store(&run_reader_stop, false);
    struct platform_thread *reader = nullptr;
    struct error why;
    if (platform_thread_start(run_reader, app->events, 0, "tuimail-keys", &reader, &why) != status_ok) {
        error_set(err, "couldn't read the terminal: %s", why.text);
        app->terminal = nullptr;
        app->notify_code = nullptr;
        run_restore(native);
        tui_terminal_drop(&terminal);
        tui_escape_backend_drop(&backend);
        return status_failed;
    }
    struct lang_settings_watch watch = {.name = "tuimail", .told = run_settings_changed, .ctx = app->events};
    lang_settings_watch(&watch);
    enum status s = run_loop(app, &terminal, err);
    lang_settings_unwatch(&watch);
    // The title from before tuimail's.
    (void)tui_terminal_title(&terminal, STR(""), &why);
    app->terminal = nullptr;
    app->notify_code = nullptr;
    atomic_store(&run_reader_stop, true);
    tui_event_wake();
    platform_thread_join(reader);
    run_restore(native);
    tui_terminal_drop(&terminal);
    tui_escape_backend_drop(&backend);
    tui_event_close();
    return s;
}
