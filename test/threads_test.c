// threads.rs's tests carried over.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"

// What answers walks up before it takes a message as answering: threads.rs's MAX_CHAIN.
enum : size_t { threads_test_max_chain = 1000 };

static struct tmail_thread_in summary(const char *id, const char *reply_to, const char *refs, int64_t date,
                                      const char *subject) {
    return (struct tmail_thread_in){
        .message_id = str_from(id),
        .in_reply_to = str_from(reply_to),
        .references = str_from(refs),
        .date = date,
        .subject = str_from(subject),
    };
}

struct placing {
    size_t index;
    const char *tree;
};

static bool order_is(const struct tmail_thread_in *list, size_t count, const struct placing *want, size_t want_count) {
    struct tmail_placed_list placed = {0};
    tmail_threads_arrange(list, count, nullptr, 0, &placed);
    bool same = placed.len == want_count;
    for (size_t i = 0; same && i < want_count; i++) {
        same = placed.items[i].index == want[i].index && str_eq(buf_str(&placed.items[i].tree), str_from(want[i].tree));
    }
    if (!same) {
        for (size_t i = 0; i < placed.len; i++) {
            fprintf(stderr, " (%zu, \"%.*s\")", placed.items[i].index, (int)placed.items[i].tree.len,
                    placed.items[i].tree.ptr);
        }
        fprintf(stderr, "\n");
    }
    tmail_placed_list_drop(&placed);
    return same;
}

static void replies_go_under_what_they_answer_and_the_newest_conversation_first(void) {
    const struct tmail_thread_in list[] = {
        summary("a", "", "", 10, "Plan"),         summary("x", "", "", 30, "Lunch"),
        summary("b", "a", "a", 20, "Re: Plan"),   summary("c", "a", "a", 40, "Re: Plan"),
        summary("d", "b", "a b", 50, "Re: Re: Plan"),
    };
    const struct placing want[] = {{0, ""}, {2, "├─"}, {4, "│ └─"}, {3, "└─"}, {1, ""}};
    CHECK(order_is(list, 5, want, 5));
}

static void a_later_copy_of_a_message_id_doesnt_take_its_replies(void) {
    // The genuine message came first (UID 1); a sender's copy of its Message-ID, dated later, is
    // listed before it.
    const struct tmail_thread_in list[] = {
        summary("a", "", "", 90, "Forged"),
        summary("r", "a", "a", 20, "Re: Plan"),
        summary("a", "", "", 10, "Plan"),
    };
    const struct tmail_arrived arrived[] = {{0, 5}, {0, 2}, {0, 1}};
    struct tmail_placed_list placed = {0};
    tmail_threads_arrange(list, 3, arrived, 3, &placed);
    size_t reply = 0;
    for (size_t i = 0; i < placed.len; i++) {
        if (placed.items[i].index == 1) {
            reply = i;
        }
    }
    CHECK(reply > 0 && placed.items[reply - 1].index == 2); // under the first
    tmail_placed_list_drop(&placed);
}

static void a_missing_message_is_skipped_to_the_one_before(void) {
    // d answers b, which isn't here: under a.
    const struct tmail_thread_in list[] = {
        summary("a", "", "", 10, "Plan"),
        summary("d", "b", "a b", 50, "Re: Plan"),
    };
    const struct placing want[] = {{0, ""}, {1, "└─"}};
    CHECK(order_is(list, 2, want, 2));
}

static void loops_copies_and_messages_without_ids_stand_alone(void) {
    const struct tmail_thread_in list[] = {
        summary("a", "b", "b", 10, "A"),
        summary("b", "a", "a", 20, "B"),
        summary("a", "", "", 30, "A again"),
        summary("", "a", "a", 5, "No id"),
    };
    // a answers b, so b can't answer a; the copy of a, newest, stands alone; the message with no
    // id still answers a.
    const struct placing want[] = {{2, ""}, {1, ""}, {0, "└─"}, {3, "  └─"}};
    CHECK(order_is(list, 4, want, 4));
}

static size_t chars_of(str s) {
    size_t n = 0;
    size_t at = 0;
    while (at < s.len) {
        (void)tmail_utf8_next(s, &at);
        n++;
    }
    return n;
}

static void deep_conversations_stay_on_the_screen(void) {
    char ids[50][8];
    struct tmail_thread_in list[50];
    for (size_t i = 0; i < 50; i++) {
        snprintf(ids[i], sizeof ids[i], "m%zu", i);
        list[i] = summary(ids[i], i == 0 ? "" : ids[i - 1], i == 0 ? "" : ids[i - 1], (int64_t)i, "Long");
    }
    struct tmail_placed_list placed = {0};
    tmail_threads_arrange(list, 50, nullptr, 0, &placed);
    CHECK(placed.len == 50);
    for (size_t i = 0; i < placed.len; i++) {
        CHECK(chars_of(buf_str(&placed.items[i].tree)) <= (size_t)2 * TMAIL_MAX_DEPTH);
    }
    tmail_placed_list_drop(&placed);
}

static void a_full_list_is_threaded_at_once(void) {
    // Every message answers the one before, with a hundred references: as many as a folder lists.
    enum : size_t { count = 20000 };
    struct buf *ids = ALLOC_ZEROED(alloc_heap(), struct buf, count);
    struct buf *refs = ALLOC_ZEROED(alloc_heap(), struct buf, count);
    struct tmail_thread_in *list = ALLOC_ZEROED(alloc_heap(), struct tmail_thread_in, count);
    char name[16];
    for (size_t i = 0; i < count; i++) {
        buf_init(&ids[i], alloc_heap());
        int len = snprintf(name, sizeof name, "m%zu", i);
        buf_put(&ids[i], (str){name, (size_t)len});
    }
    for (size_t i = 0; i < count; i++) {
        buf_init(&refs[i], alloc_heap());
        size_t from = i < 100 ? 0 : i - 100;
        for (size_t j = from; j < i; j++) {
            if (j > from) {
                buf_put_byte(&refs[i], ' ');
            }
            buf_put(&refs[i], buf_str(&ids[j]));
        }
        list[i] = (struct tmail_thread_in){
            .message_id = buf_str(&ids[i]),
            .in_reply_to = i == 0 ? STR("") : buf_str(&ids[i - 1]),
            .references = buf_str(&refs[i]),
            .date = (int64_t)i,
            .subject = STR("Long"),
        };
    }
    struct tmail_placed_list placed = {0};
    tmail_threads_arrange(list, count, nullptr, 0, &placed);
    CHECK(placed.len == count);
    size_t roots = 0;
    for (size_t i = 0; i < placed.len; i++) {
        roots += placed.items[i].tree.len == 0 ? 1 : 0;
    }
    CHECK(roots >= count / (threads_test_max_chain + 1)); // a new one every thousand
    tmail_placed_list_drop(&placed);
    for (size_t i = 0; i < count; i++) {
        buf_drop(&ids[i]);
        buf_drop(&refs[i]);
    }
    ALLOC_DROP(alloc_heap(), list, count);
    ALLOC_DROP(alloc_heap(), refs, count);
    ALLOC_DROP(alloc_heap(), ids, count);
}

static void a_reply_with_the_same_subject_needs_none(void) {
    const struct tmail_thread_in list[] = {
        summary("a", "", "", 10, "Plan"),
        summary("b", "a", "a", 20, "RE: Fwd:  plan"),
        summary("c", "a", "a", 30, "Re: Change of plan"),
    };
    struct tmail_placed_list placed = {0};
    tmail_threads_arrange(list, 3, nullptr, 0, &placed);
    CHECK(placed.len == 3);
    if (placed.len == 3) {
        CHECK(!placed.items[0].same_subject);
        CHECK(placed.items[1].same_subject);
        CHECK(!placed.items[2].same_subject);
    }
    tmail_placed_list_drop(&placed);
}

int main(void) {
    size_t before = alloc_live();
    replies_go_under_what_they_answer_and_the_newest_conversation_first();
    a_later_copy_of_a_message_id_doesnt_take_its_replies();
    a_missing_message_is_skipped_to_the_one_before();
    loops_copies_and_messages_without_ids_stand_alone();
    deep_conversations_stay_on_the_screen();
    a_full_list_is_threaded_at_once();
    a_reply_with_the_same_subject_needs_none();
    CHECK(alloc_live() == before);
    return check_end("threads_test");
}
