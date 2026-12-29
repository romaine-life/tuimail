// The letter being written, over a stand-in for the cluster's tuimail (src/writing.c): what is there is what he wrote last, one
// letter though an answer is lost on the way, and none once he has given it up; and the save goes on with it.
#include <base/codec.h>
#include <platform/core.h>
#include <platform/file.h>
#include <retry.h>
#include <stdatomic.h>
#include <test_harness.h>

#include "../src/app.h"

#include "save/save.h"
#include "tuimail/calls.h"

// The letters there, as the service's drafts.rs keeps them.
static struct {
    struct {
        char key[33];
        uint32_t version;
        bool over;
        struct buf raw;
    } of[4];
    size_t len;
    bool loses;       // the next answer
    atomic_uint puts; // versions taken
} there;

STATUS static enum status there_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                     const struct lang_asking *how, bool *stale, struct error *err) {
    (void)backend, (void)stale, (void)how;
    const bool put = str_eq(call->name, tmail_rec_put_draft_call.name);
    if (!put && !str_eq(call->name, tmail_rec_end_draft_call.name)) {
        return status_ok; // an empty mailbox
    }
    const struct tmail_rec_put_draft_ask *p = in;
    const struct tmail_rec_end_draft_ask *e = in;
    const str key = put ? p->key : e->key;
    const uint32_t over = put ? p->over : e->over;
    struct tmail_rec_put_draft_answer *said = out; // both are alike
    size_t i = 0;
    while (i < there.len && !str_eq(str_from(there.of[i].key), key)) {
        i++;
    }
    if (i == there.len) {
        EXPECT(put && i < 4);
        there.len++;
        memcpy(there.of[i].key, key.ptr, 32);
        buf_init(&there.of[i].raw, alloc_heap());
    }
    if (there.of[i].over || there.of[i].version != over) {
        said->version = there.of[i].version;
        said->refused = lang_str_copy(a, STR("no"));
        return status_ok;
    }
    if (put) {
        buf_clear(&there.of[i].raw);
        buf_put(&there.of[i].raw, p->raw);
        said->version = ++there.of[i].version;
        atomic_fetch_add(&there.puts, 1);
    } else {
        there.of[i].over = true;
    }
    if (there.loses) {
        there.loses = false;
        error_set(err, "made up: the answer is lost");
        return status_failed;
    }
    return status_ok;
}

static bool always(void) { return true; }

static bool has(size_t i, const char *text) {
    const str raw = buf_str(&there.of[i].raw);
    return str_find(raw, str_from(text)) < raw.len;
}

static void window_opens(struct tmail_app *w) {
    struct tmail_store store = {};
    struct tmail_err why;
    CHECK(tmail_store_open(&store, &why) == status_ok);
    struct tmail_settings settings;
    tmail_settings_init(&settings, alloc_heap());
    struct tmail_account me;
    tmail_account_init(&me, alloc_heap());
    buf_drop(&me.email);
    buf_init(&me.email, alloc_heap());
    buf_put(&me.email, STR("you@example.org"));
    tmail_app_init(w, alloc_heap(), &store, &settings, &me, 1, false, nullptr, false);
    decl_drop(&tmail_account_decl, &me);
}

// The loop's turns, its pauses left out, until x.
#define TURNS_UNTIL(x)                                                                                                 \
    do {                                                                                                               \
        for (int tries_ = 0; tries_ < 1000 && !(x); tries_++) {                                                        \
            w->writing.at = 0;                                                                                         \
            tmail_app_writing_turn(w);                                                                                 \
            (void)tmail_app_wait_event(w, 5);                                                                          \
        }                                                                                                              \
        CHECK(x);                                                                                                      \
    } while (0)

TEST(a_letter_is_there_as_he_wrote_it_last_and_once) {
    const struct lang_line line = {.here = there_here, .backend = &there};
    tmail_line_set(line);
    tmail_window_service_set(line, always);
    struct tmail_app *w = ALLOC_ZEROED(alloc_heap(), struct tmail_app, 1);
    window_opens(w);
    tmail_app_compose_new(w);
    tmail_app_writing_turn(w);
    CHECK(!w->writing.busy); // nothing is written yet
    tmail_composer_paste(w->composer, STR("ann@exa"), nullptr); // To, half typed: it holds up nothing
    TURNS_UNTIL(!w->writing.busy && there.len == 1 && w->writing.letters[0].version == 1);
    w->composer->field = tmail_field_body;
    tmail_composer_paste(w->composer, STR("The boat is at pier 1."), nullptr);
    there.loses = true;
    TURNS_UNTIL(!w->writing.busy && w->writing.letters[0].version >= 2);
    CHECK(there.len == 1 && has(0, "pier 1."));

    // The window ends, and the next goes on with that one.
    struct alloc_arena kept;
    alloc_arena_init(&kept, alloc_heap());
    struct tmail_saved_save saved = {};
    tmail_saved_fill(w, &kept.allocator, &saved);
    tmail_app_drop(w);
    ALLOC_DROP(alloc_heap(), w, 1);
    w = ALLOC_ZEROED(alloc_heap(), struct tmail_app, 1);
    window_opens(w);
    tmail_saved_restore(w, &saved);
    w->composer->field = tmail_field_body;
    tmail_composer_paste(w->composer, STR(" And at pier 2."), nullptr);
    const uint32_t before = atomic_load(&there.puts);
    TURNS_UNTIL(!w->writing.busy && atomic_load(&there.puts) > before);
    CHECK(there.len == 1 && !there.of[0].over && has(0, "pier 1.") && has(0, "pier 2."));

    // Given up: over there too, though that answer is lost.
    tmail_app_composer_close(w);
    there.loses = true;
    TURNS_UNTIL(!w->writing.busy && w->writing.len == 0);
    CHECK(there.len == 1 && there.of[0].over);
    tmail_app_drop(w);
    ALLOC_DROP(alloc_heap(), w, 1);
    alloc_arena_finish(&kept);
    buf_drop(&there.of[0].raw);
}
