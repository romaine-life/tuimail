// The letter being written, given to the cluster's tuimail as it is written, which has it for every PC and puts it in the
// mailbox's own Drafts, one message replaced as the letter grows (ix/tuimail's branch session, src/relay/drafts.rs).
//
// Only in a window whose mail is there (`settings reads mail service`). The save (saved.c) has the letter beside it on this
// PC's disk: what can't be given now is lost by nothing, and is given later. Nothing here sends.
//
// A letter has a key of its own from its first word until it is sent, put in Drafts by him or given up: the composer that
// had it is gone then, and the service is told it is over, so its own copy goes to Trash. A window that ends with a letter
// open says nothing of the kind, as the next one goes on with it. Each version says which one it was made from. Nobody
// else has the key, so one there that is newer is this window's own, whose answer was lost: it goes on from that. A letter
// that the service takes no more gets another key, so what stands there stays, beside this one.
//
// A letter begun in another window stands in Drafts there too. Opened here it stays that window's until something is written:
// then the service gives it over to a key of this window's, all at once (takes), and the other one's next version becomes a
// letter of its own. So of two that write in one letter neither loses a word. Closed as it was opened, it is let be.
//
// One job at a time asks. The next version waits two seconds, and longer the bigger the letter is.
#include "app.h"
#include "split.h"
#include "store.h"

#include <platform/core.h>
#include <platform/system.h>
#include <stdio.h>
#include <string.h>

#include "tuimail/calls.h"

enum : uint64_t { WRITING_PAUSE_MS = 2000, WRITING_AGAIN_MS = 15'000, WRITING_BYTES_A_MS = 200 };

struct tmail_app_give {
    struct platform_queue *q;
    uint64_t job;
    struct lang_line line;
    uint32_t id; // the letter's here
    char key[TMAIL_LETTER_KEY], takes[TMAIL_LETTER_KEY];
    uint32_t over;                       // the version it is made from
    bool end;                            // it is over; else draft is given
    const struct tmail_account *account; // the app's, which stands as long as it does
    struct buf account_id;
    struct tmail_draft draft;
    uint64_t print;
    size_t size;
    uint32_t version;
    bool refused;
};

void tmail_app_give_free(struct tmail_app_give *g) {
    if (g == nullptr) {
        return;
    }
    if (g->q != nullptr) {
        platform_queue_unref(g->q);
    }
    buf_drop(&g->account_id);
    if (!g->end) {
        tmail_draft_drop(&g->draft);
    }
    ALLOC_DROP(alloc_heap(), g, 1);
}

// An address that is half typed is left out, or the text couldn't be given until it is whole.
static void writing_addresses(struct buf *field) {
    struct tmail_addrs all;
    struct buf bad;
    buf_init(&bad, alloc_heap());
    if (!tmail_parse_addresses(buf_str(field), &all, &bad, alloc_heap())) {
        buf_clear(field);
    }
    tmail_addrs_drop(&all);
    buf_drop(&bad);
}

STATUS static enum status writing_ask(struct tmail_app_give *g, struct allocator *a, struct error *err) {
    const str account = buf_str(&g->account_id), key = str_from(g->key);
    if (g->end) {
        struct tmail_rec_end_draft_answer got = {};
        const enum status st = tmail_line_ask(&g->line, &tmail_rec_end_draft_call, a,
                              &(struct tmail_rec_end_draft_ask){.account = account, .key = g->takes[0] != '\0' ? str_from(g->takes) : key, .over = g->over}, &got, err);
        g->version = got.version;
        g->refused = got.refused.len > 0;
        return st;
    }
    writing_addresses(&g->draft.to);
    writing_addresses(&g->draft.cc);
    writing_addresses(&g->draft.bcc);
    struct buf message_id, pc;
    buf_init(&message_id, a);
    buf_init(&pc, a);
    platform_hostname(&pc);
    struct tmail_built built = {};
    if (tmail_new_message_id(buf_str(&g->account->email), &message_id, err) != status_ok ||
        tmail_build(&g->draft, g->account, buf_str(&message_id), platform_unix_ms() / 1000, true, &built, a, err) != status_ok) {
        return status_failed;
    }
    g->size = built.raw.len;
    struct tmail_rec_put_draft_answer got = {};
    const struct tmail_rec_put_draft_ask ask = {
        .account = account, .key = key, .over = g->over, .raw = buf_str(&built.raw), .pc = buf_str(&pc), .takes = str_from(g->takes)};
    const enum status st = tmail_line_ask(&g->line, &tmail_rec_put_draft_call, a, &ask, &got, err);
    g->version = got.version;
    g->refused = got.refused.len > 0;
    tmail_built_drop(&built);
    return st;
}

static void writing_run(void *arg) {
    struct tmail_app_give *g = arg;
    struct tmail_app_event *e = ALLOC_ZEROED(alloc_heap(), struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_given);
    e->job = g->job;
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct error err;
    e->ok = writing_ask(g, &arena.allocator, &err) == status_ok;
    alloc_arena_finish(&arena);
    struct platform_queue *q = g->q;
    g->q = nullptr;
    e->give = g;
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

static struct tmail_app_letter *writing_letter(struct tmail_app_writing *w, uint32_t id) {
    for (size_t i = 0; i < w->len; i++) {
        if (w->letters[i].id == id) {
            return &w->letters[i];
        }
    }
    return nullptr;
}

static void writing_forget(struct tmail_app_writing *w, struct tmail_app_letter *l) {
    buf_drop(&l->account);
    *l = w->letters[--w->len];
}

uint32_t tmail_app_writing_add(struct tmail_app *app, str account, const struct tmail_app_letter *is) {
    struct tmail_app_writing *w = &app->writing;
    if (w->len == TMAIL_LETTERS || str_from(is->key).len != sizeof is->key - 1) {
        return 0;
    }
    struct tmail_app_letter *l = &w->letters[w->len++];
    *l = *is;
    l->id = ++w->last;
    buf_init(&l->account, app->a);
    buf_put(&l->account, account);
    return l->id;
}

bool tmail_letter_key(char out[static TMAIL_LETTER_KEY], str key) {
    memset(out, 0, TMAIL_LETTER_KEY);
    for (size_t i = 0; i < key.len && i < TMAIL_LETTER_KEY - 1; i++) {
        out[i] = key.ptr[i];
    }
    return key.len < TMAIL_LETTER_KEY;
}

// A letter of the composer's under a key of its own.
static struct tmail_app_letter *writing_new(struct tmail_app *app, struct tmail_app_letter *is) {
    struct tmail_composer *c = app->composer;
    struct buf key;
    buf_init(&key, app->a);
    struct error err;
    c->letter = 0;
    if (tmail_random_hex(&key, &err) == status_ok && tmail_letter_key(is->key, buf_str(&key))) {
        c->letter = tmail_app_writing_add(app, buf_str(&app->accounts.items[c->account].id), is);
    }
    buf_drop(&key);
    return writing_letter(&app->writing, c->letter);
}

void tmail_app_writing_open(struct tmail_app *app, str key, uint32_t version) {
    struct tmail_app_letter is = {.version = version, .elsewhere = true};
    if (tmail_letter_key(is.takes, key)) {
        (void)writing_new(app, &is); // without a place it becomes a letter of its own, and that one stays
    }
}

void tmail_app_writing_leave(struct tmail_app *app) {
    struct tmail_app_letter *l = app->composer == nullptr ? nullptr : writing_letter(&app->writing, app->composer->letter);
    if (l != nullptr && l->elsewhere) {
        writing_forget(&app->writing, l);
    }
}

static void writing_start(struct tmail_app *app, const struct tmail_app_letter *l, struct tmail_app_give *g) {
    g->q = platform_queue_ref(app->events);
    g->job = tmail_app_job_id(app);
    g->line = app->store.line;
    g->id = l->id;
    memcpy(g->key, l->key, sizeof g->key);
    memcpy(g->takes, l->takes, sizeof g->takes);
    g->over = l->version;
    buf_init(&g->account_id, alloc_heap());
    buf_put(&g->account_id, buf_str(&l->account));
    app->writing.busy = tmail_app_job_start(app, g->job, writing_run, g);
    if (!app->writing.busy) {
        tmail_app_give_free(g);
        app->writing.at = platform_timer_ms() + WRITING_AGAIN_MS;
    }
}

void tmail_app_writing_turn(struct tmail_app *app) {
    struct tmail_app_writing *w = &app->writing;
    w->due = false;
    if (app->demo || app->away || app->accounts.len == 0 || w->busy || !tmail_store_at_service(&app->store)) {
        return;
    }
    struct tmail_composer *c = app->composer;
    size_t i = 0;
    while (i < w->len) {
        struct tmail_app_letter *l = &w->letters[i];
        l->over = l->over || c == nullptr || c->letter != l->id || c->account >= app->accounts.len ||
                  !str_eq(buf_str(&app->accounts.items[c->account].id), buf_str(&l->account)); // From is another now
        if (l->over && l->version == 0) {
            writing_forget(w, l); // the service never had it
        } else {
            i++;
        }
    }
    const bool now = platform_timer_ms() >= w->at;
    for (i = 0; i < w->len; i++) {
        if (w->letters[i].over) {
            w->due = !now;
            if (now) {
                struct tmail_app_give *g = ALLOC_ZEROED(alloc_heap(), struct tmail_app_give, 1);
                g->end = true;
                writing_start(app, &w->letters[i], g);
            }
            return;
        }
    }
    if (c == nullptr || c->sending || c->account >= app->accounts.len) {
        return;
    }
    struct tmail_app_letter *l = writing_letter(w, c->letter);
    if ((l == nullptr || l->takes[0] != '\0') && !tmail_composer_changed(c)) {
        return; // nothing is written yet
    }
    struct tmail_draft draft;
    tmail_composer_draft(c, &draft);
    const uint64_t print = tmail_draft_print(&draft);
    if ((l != nullptr && l->print == print) || !now) {
        w->due = !(l != nullptr && l->print == print);
        tmail_draft_drop(&draft);
        return;
    }
    if (l == nullptr) {
        l = writing_new(app, &(struct tmail_app_letter){});
    }
    if (l == nullptr) { // no key, or too many that couldn't be ended yet: the save has it
        tmail_draft_drop(&draft);
        w->at = platform_timer_ms() + WRITING_AGAIN_MS;
        return;
    }
    struct tmail_app_give *g = ALLOC_ZEROED(alloc_heap(), struct tmail_app_give, 1);
    g->account = &app->accounts.items[c->account].account;
    g->draft = draft; // moved
    g->print = print;
    writing_start(app, l, g);
}

void tmail_app_on_given(struct tmail_app *app, const struct tmail_app_event *e) {
    struct tmail_app_writing *w = &app->writing;
    const struct tmail_app_give *g = e->give;
    w->busy = false;
    w->at = platform_timer_ms() + (e->ok ? WRITING_PAUSE_MS + g->size / WRITING_BYTES_A_MS : WRITING_AGAIN_MS);
    struct tmail_app_letter *l = writing_letter(w, g->id);
    if (!e->ok || l == nullptr) {
        return;
    }
    if (g->refused && g->version > l->version) {
        l->version = g->version;
        memset(l->takes, 0, sizeof l->takes);
        w->at = platform_timer_ms();
        return;
    }
    if (g->refused && !g->end && l->takes[0] != '\0') {
        tmail_app_info(app, STR("It was written on in another window since: what you write is a letter of its own now"));
    }
    if (g->end || g->refused) {
        writing_forget(w, l); // refused: the composer's gets another key, from its next turn on
        return;
    }
    l->version = g->version;
    l->print = g->print;
    memset(l->takes, 0, sizeof l->takes);
}

uint64_t tmail_app_writing_due(const struct tmail_app *app) {
    return app->writing.due ? app->writing.at : UINT64_MAX;
}

void tmail_app_writing_drop(struct tmail_app *app) {
    while (app->writing.len > 0) {
        writing_forget(&app->writing, &app->writing.letters[0]);
    }
}
