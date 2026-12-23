// How long one ask of the mail may hold the thread the window is drawn on (struct tmail_limit). The PC that keeps the
// mail can be connected and unable to answer (no majority, no leader yet), and an ask then lasts as long as the carrier
// waits. Past its time an ask ends as a failure, and the ones after it fail at once, until someone who asked off that
// thread (app_home.c) says that the mail answers again.
#include "tmail.h"

#include <platform/core.h>
#include <platform/thread.h>
#include <retry.h>

// An answer comes in milliseconds, over the house's network too.
#define LIMIT_MS 3000U

struct tmail_limit {
    struct platform_mutex lock; // guards what follows
    struct retry_stop *ask;     // ends the ask under way: a new one once used
    uint64_t until;             // when it is to end; 0: none is under way
    uint64_t number;            // of asks so far
    bool silent;                // one wasn't answered in its time, and nobody was since

    struct retry_ready *moved; // an ask began
    struct retry_stop *ends;   // the thread's
    struct platform_thread *thread;
};

struct limit_seen {
    struct tmail_limit *l;
    uint64_t number;
    uint64_t until;
};

static bool limit_begun(void *context) {
    struct limit_seen *s = context;
    platform_mutex_lock(&s->l->lock);
    s->number = s->l->number;
    s->until = s->l->until;
    platform_mutex_unlock(&s->l->lock);
    return s->until != 0;
}

static bool limit_past(void *context) {
    const struct limit_seen *s = context;
    platform_mutex_lock(&s->l->lock);
    bool past = s->l->until == 0 || s->l->number != s->number;
    platform_mutex_unlock(&s->l->lock);
    return past;
}

static void limit_run(void *arg) {
    struct tmail_limit *l = arg;
    struct limit_seen seen = {.l = l};
    struct error why;
    while (retry_ready_wait(l->moved, STR("an ask of the mail"), retry_no_limit, l->ends, limit_begun, &seen, &why) ==
           status_ok) {
        if (retry_ready_wait_until(l->moved, STR("the mail's answer"), seen.until, l->ends, limit_past, &seen, &why) ==
            status_ok) {
            continue;
        }
        platform_mutex_lock(&l->lock);
        if (!retry_stopped(l->ends) && l->until != 0 && l->number == seen.number) {
            l->until = 0;
            l->silent = true;
            retry_stop_now(l->ask);
        }
        platform_mutex_unlock(&l->lock);
    }
}

struct tmail_limit *tmail_limit_new(void) {
    struct tmail_limit *l = ALLOC_ZEROED(alloc_heap(), struct tmail_limit, 1);
    platform_mutex_init(&l->lock);
    l->ask = retry_stop_new();
    l->moved = retry_ready_new();
    l->ends = retry_stop_new();
    struct error err;
    if (platform_thread_start(limit_run, l, 0, "tuimail-limit", &l->thread, &err) != status_ok) {
        fault("tuimail: a thread didn't start: %s", err.text);
    }
    return l;
}

void tmail_limit_free(struct tmail_limit *l) {
    if (l == nullptr) {
        return;
    }
    retry_stop_now(l->ends);
    platform_thread_join(l->thread);
    retry_stop_free(l->ends);
    retry_ready_free(l->moved);
    retry_stop_free(l->ask);
    platform_mutex_finish(&l->lock);
    ALLOC_DROP(alloc_heap(), l, 1);
}

struct retry_stop *tmail_limit_begin(struct tmail_limit *l) {
    platform_mutex_lock(&l->lock);
    struct retry_stop *ask = l->silent ? nullptr : l->ask;
    if (ask != nullptr) {
        l->number++;
        l->until = platform_timer_ms() + LIMIT_MS;
    }
    platform_mutex_unlock(&l->lock);
    if (ask != nullptr) {
        retry_ready_tell(l->moved);
    }
    return ask;
}

bool tmail_limit_end(struct tmail_limit *l, bool answered) {
    platform_mutex_lock(&l->lock);
    l->until = 0;
    bool over = retry_stopped(l->ask);
    if (over) {
        retry_stop_free(l->ask);
        l->ask = retry_stop_new();
        l->silent = !answered; // it may have come as its time was up
    }
    platform_mutex_unlock(&l->lock);
    return over && !answered;
}

bool tmail_limit_silent(struct tmail_limit *l) {
    if (l == nullptr) {
        return false;
    }
    platform_mutex_lock(&l->lock);
    bool silent = l->silent;
    platform_mutex_unlock(&l->lock);
    return silent;
}

void tmail_limit_answers(struct tmail_limit *l) {
    if (l != nullptr) {
        platform_mutex_lock(&l->lock);
        l->silent = false;
        platform_mutex_unlock(&l->lock);
    }
}
