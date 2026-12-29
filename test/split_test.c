// The window's line while its mail is at the cluster's tuimail and sending is ix's (src/split.c): a letter that waits to be
// sent and a move that waits at the service can have the same number at their own places, and never take each other's.
#include "../src/split.h"

#include <platform/core.h>
#include <platform/thread.h>
#include <retry.h>
#include <test_harness.h>

#include "tuimail/calls.h"

// A place that is asked: what waits there is one row, numbered 1 at both.
struct place {
    const char *kind;
    uint32_t taken; // the number that was taken back here
    uint32_t asked;
    uint32_t removed;
    struct platform_mutex lock;
    uint64_t number;
    struct retry_ready *told;
};

STATUS static enum status place_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                     const struct lang_asking *how, bool *stale, struct error *err) {
    (void)stale, (void)err;
    struct place *p = backend;
    if (str_eq(call->name, STR("Asks"))) {
        struct tmail_rec_asks_answer *got = out;
        struct tmail_rec_asked *r = lang_list_push(a, &tmail_rec_asked_desc, &got->asked);
        r->id = 1;
        r->kind = lang_str_copy(a, str_from(p->kind));
    } else if (str_eq(call->name, STR("Ask"))) {
        p->asked++;
        ((struct tmail_rec_ask_answer *)out)->id = 1;
    } else if (str_eq(call->name, STR("Remove"))) {
        p->removed++;
    } else if (str_eq(call->name, STR("SetAsked"))) {
        p->taken = ((const struct tmail_rec_set_asked_ask *)in)->id;
    }
    if (how->made_of != nullptr) {
        how->made_of->looks = 1;
        how->made_of->number = p->number;
        buf_format(&how->made_of->follow, "%llu", (unsigned long long)p->number);
    }
    return status_ok;
}

static bool place_moved(void *ctx) {
    struct place *p = ctx;
    platform_mutex_lock(&p->lock);
    const bool moved = p->number > 1;
    platform_mutex_unlock(&p->lock);
    return moved;
}

STATUS static enum status place_follow(void *backend, str follow, struct retry_stop *stop, struct buf *told, struct error *err) {
    (void)follow;
    struct place *p = backend;
    if (retry_ready_wait(p->told, STR("news"), retry_no_limit, stop, place_moved, p, err) != status_ok) {
        return status_failed;
    }
    lang_line_told_put(p->number, told);
    return status_ok;
}

static void place_begin(struct place *p, const char *kind) {
    *p = (struct place){.kind = kind, .number = 1, .told = retry_ready_new()};
    platform_mutex_init(&p->lock);
}

static void place_end(struct place *p) {
    retry_ready_free(p->told);
    platform_mutex_finish(&p->lock);
}

static struct lang_line place_line(struct place *p) {
    return (struct lang_line){.here = place_here, .follow_here = place_follow, .backend = p};
}

static void must(enum status st, const struct error *err) {
    if (st != status_ok) {
        fault("the line: %s", err->text);
    }
}

TEST(a_letter_to_be_sent_and_a_move_are_never_taken_for_each_other) {
    struct place service, ix;
    place_begin(&service, "move");
    place_begin(&ix, "send");
    const struct lang_line line = tmail_split_line(place_line(&service), place_line(&ix), true);
    struct error err;
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct allocator *a = &arena.allocator;
    struct tmail_rec_asked move = {.kind = STR("move")}, send = {.kind = STR("send")};
    struct tmail_rec_ask_answer moved = {}, sent = {};
    must(lang_line_call(&line, &tmail_rec_ask_call, a, &(struct tmail_rec_ask_ask){.asked = &move}, &moved, nullptr, &err), &err);
    must(lang_line_call(&line, &tmail_rec_ask_call, a, &(struct tmail_rec_ask_ask){.asked = &send}, &sent, nullptr, &err), &err);
    CHECK(service.asked == 1 && ix.asked == 1);
    CHECK(moved.id != sent.id);
    // Both are listed, under the numbers they were given.
    struct tmail_rec_asks_answer all = {};
    must(lang_line_call(&line, &tmail_rec_asks_call, a, &(struct tmail_rec_asks_ask){}, &all, nullptr, &err), &err);
    CHECK_EQ(all.asked.len, 2U);
    for (size_t i = 0; i < all.asked.len; i++) {
        const bool is_send = str_eq(all.asked.items[i].kind, STR("send"));
        CHECK_EQ(all.asked.items[i].id, is_send ? sent.id : moved.id);
    }
    // The move taken back: the letter still waits.
    struct tmail_rec_set_asked_answer set = {};
    must(lang_line_call(&line, &tmail_rec_set_asked_call, a, &(struct tmail_rec_set_asked_ask){.id = moved.id, .taken_back = true}, &set, nullptr,
                        &err),
         &err);
    CHECK(service.taken == 1 && ix.taken == 0);
    // What a window notes as it moves a letter fails at neither, or no letter could be moved; and ix's lists aren't touched.
    const uint32_t uid = 1;
    const struct lang_u32s uids = {(uint32_t *)&uid, 1}; // only read
    struct tmail_rec_set_deletes_answer waited = {};
    must(lang_line_call(&line, &tmail_rec_set_deletes_call, a, &(struct tmail_rec_set_deletes_ask){.uids = uids, .done = true}, &waited, nullptr, &err), &err);
    struct tmail_rec_remove_answer removed = {};
    must(lang_line_call(&line, &tmail_rec_remove_call, a, &(struct tmail_rec_remove_ask){.folder = STR("INBOX"), .uids = uids}, &removed, nullptr, &err), &err);
    CHECK_EQ(ix.removed, 0U);
    // A delete for good is nobody's.
    struct tmail_rec_set_deletes_answer gone = {};
    CHECK(lang_line_call(&line, &tmail_rec_set_deletes_call, a, &(struct tmail_rec_set_deletes_ask){}, &gone, nullptr, &err) == status_failed);
    alloc_arena_finish(&arena);
    place_end(&service);
    place_end(&ix);
}

TEST(news_at_either_place_ends_the_wait_and_a_stop_does) {
    for (int turn = 0; turn < 3; turn++) {
        struct place at[2];
        place_begin(&at[0], "move");
        place_begin(&at[1], "send");
        const struct lang_line line = tmail_split_line(place_line(&at[0]), place_line(&at[1]), true);
        struct error err;
        struct tmail_rec_asks_answer all = {};
        struct lang_made_of made;
        lang_made_of_init(&made);
        must(lang_line_ask(&line, &tmail_rec_asks_call, alloc_heap(), &(struct tmail_rec_asks_ask){}, &all, &(struct lang_asking){.made_of = &made},
                           nullptr, &err),
             &err);
        lang_clear(alloc_heap(), &tmail_rec_asks_answer_desc, &all);
        struct retry_stop *stop = retry_stop_new();
        if (turn < 2) {
            platform_mutex_lock(&at[turn].lock);
            at[turn].number = 2;
            platform_mutex_unlock(&at[turn].lock);
            retry_ready_tell(at[turn].told);
        } else {
            retry_stop_now(stop);
        }
        uint64_t number = 0;
        CHECK_EQ(lang_line_follow(&line, &made, false, stop, &number, &err) == status_ok, turn < 2);
        retry_stop_free(stop);
        lang_made_of_drop(&made);
        place_end(&at[0]);
        place_end(&at[1]);
    }
}
