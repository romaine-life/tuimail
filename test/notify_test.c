// notify.rs's tests carried over: mail arriving together makes one notification, spaced out, and
// the terminal's code from the setting and TERM. The codes themselves are ix/tui's, tested there.
#include "../src/tmail.h"

#include "check.h"

static bool alert_is(struct tmail_notifier *n, uint64_t now, const char *title, const char *body) {
    struct buf t;
    struct buf b;
    buf_init(&t, alloc_heap());
    buf_init(&b, alloc_heap());
    bool due = tmail_notifier_due(n, now, &t, &b);
    bool ok = due && str_eq(buf_str(&t), str_from(title)) && str_eq(buf_str(&b), str_from(body));
    buf_drop(&b);
    buf_drop(&t);
    return ok;
}

static bool nothing_due(struct tmail_notifier *n, uint64_t now) {
    struct buf t;
    struct buf b;
    buf_init(&t, alloc_heap());
    buf_init(&b, alloc_heap());
    bool due = tmail_notifier_due(n, now, &t, &b);
    buf_drop(&b);
    buf_drop(&t);
    return !due;
}

static void mail_arriving_together_makes_one_notification_spaced_out(void) {
    struct tmail_notifier n;
    tmail_notifier_init(&n, alloc_heap());
    uint64_t now = 1'000'000;
    tmail_notifier_add(&n, STR(""), STR("Alice"), STR("Lunch?"));
    CHECK(alert_is(&n, now, "Alice", "Lunch?"));
    CHECK(nothing_due(&n, now)); // nothing left
    tmail_notifier_add(&n, STR(""), STR("Bob"), STR("one"));
    tmail_notifier_add(&n, STR(""), STR("Carol"), STR("two"));
    tmail_notifier_add(&n, STR(""), STR("Bob"), STR("three"));
    CHECK(nothing_due(&n, now + 1'000)); // too soon
    CHECK(alert_is(&n, now + TMAIL_NOTIFY_GAP_MS, "3 new messages", "Bob, Carol"));
    tmail_notifier_add(&n, STR("Work"), STR("Dana"), STR("Q3"));
    CHECK(alert_is(&n, now + (uint64_t)2 * TMAIL_NOTIFY_GAP_MS, "Dana · Work", "Q3"));
    // On one line, without control characters, and cut.
    tmail_notifier_add(&n, STR(""), STR("  Eve\x01]0;\x7fx\n\t "),
                       STR("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                           "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    struct buf t;
    struct buf b;
    buf_init(&t, alloc_heap());
    buf_init(&b, alloc_heap());
    CHECK(tmail_notifier_due(&n, now + (uint64_t)3 * TMAIL_NOTIFY_GAP_MS, &t, &b));
    CHECK(str_eq(buf_str(&t), STR("Eve]0;x")));
    CHECK(str_ends_with(buf_str(&b), STR("a…")) && tmail_first_chars(buf_str(&b), 151).len == b.len &&
          tmail_first_chars(buf_str(&b), 149).len < b.len);
    buf_drop(&b);
    buf_drop(&t);
    tmail_notifier_add(&n, STR(""), STR("Left"), STR("over"));
    tmail_notifier_drop(&n);
}

static void the_terminal_is_recognized_from_its_term(void) {
    CHECK(tmail_notify_code(tmail_notifications_auto, STR("xterm-kitty")) == tui_notify_osc99);
    CHECK(tmail_notify_code(tmail_notifications_auto, STR("foot-extra")) == tui_notify_osc99);
    CHECK(tmail_notify_code(tmail_notifications_auto, STR("xterm-256color")) == tui_notify_bell);
    CHECK(tmail_notify_code(tmail_notifications_auto, STR("")) == tui_notify_bell);
    // A setting wins.
    CHECK(tmail_notify_code(tmail_notifications_off, STR("xterm-kitty")) == tui_notify_off);
    CHECK(tmail_notify_code(tmail_notifications_osc777, STR("")) == tui_notify_osc777);
    CHECK(tmail_notify_code(tmail_notifications_osc9, STR("")) == tui_notify_osc9);
}

int main(void) {
    size_t before = alloc_live();
    mail_arriving_together_makes_one_notification_spaced_out();
    the_terminal_is_recognized_from_its_term();
    CHECK(alloc_live() == before);
    return check_end("notify_test");
}
