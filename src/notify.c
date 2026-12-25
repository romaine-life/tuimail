// Notifications (notify.rs, from tuigram): new mail in an inbox while tuimail runs, and what
// agents do and ask, told as one notification at most every TMAIL_NOTIFY_GAP_MS. They reach the
// terminal through ix/tui's backend (tui_terminal_notify): the escape backend writes the bell or a
// terminal's code, and the native one sends a message.
#include "tmail.h"

#include "base/utf8.h"

void tmail_notifier_init(struct tmail_notifier *n, struct allocator *a) {
    *n = (struct tmail_notifier){.pending = {.a = a}};
}

static void notes_clear(struct tmail_notes *notes) {
    for (size_t k = 0; k < notes->len; k++) {
        buf_drop(&notes->items[k].account);
        buf_drop(&notes->items[k].from);
        buf_drop(&notes->items[k].subject);
    }
    notes->len = 0;
}

void tmail_notifier_drop(struct tmail_notifier *n) {
    notes_clear(&n->pending);
    if (n->pending.a != nullptr) {
        ALLOC_DROP(n->pending.a, n->pending.items, n->pending.cap);
    }
    n->pending = (struct tmail_notes){0};
}

void tmail_notifier_add(struct tmail_notifier *n, str account, str from, str subject) {
    struct allocator *a = n->pending.a;
    struct tmail_note *note = DECL_PUSH(n->pending, a);
    buf_init(&note->account, a);
    buf_init(&note->from, a);
    buf_init(&note->subject, a);
    buf_put(&note->account, account);
    buf_put(&note->from, from);
    buf_put(&note->subject, subject);
}

// text on one line, without control characters (notify.rs's plain): cleaned, and its runs of
// whitespace one space.
static void plain(str text, struct buf *out) {
    struct buf clean;
    buf_init(&clean, out->a);
    tmail_clean(text, &clean);
    str s = buf_str(&clean);
    size_t at = 0;
    bool space = false;
    size_t start = out->len;
    while (at < s.len) {
        uint32_t c = utf8_next(s, &at);
        if (tmail_is_whitespace(c)) {
            space = true;
            continue;
        }
        if (space && out->len > start) {
            buf_put_byte(out, ' ');
        }
        space = false;
        utf8_encode(out, c);
    }
    buf_drop(&clean);
}

// At most max characters of text, ending with … if cut; appended to out.
static void cut(str text, size_t max, struct buf *out) {
    str first = utf8_prefix(text, max);
    if (first.len == text.len) {
        buf_put(out, text);
        return;
    }
    buf_put(out, utf8_prefix(text, max - 1));
    buf_put(out, STR("…"));
}

// title and body plain, cut, and appended.
static void alert_part(str text, size_t max, struct buf *out) {
    struct buf p;
    buf_init(&p, out->a);
    plain(text, &p);
    cut(buf_str(&p), max, out);
    buf_drop(&p);
}

uint64_t tmail_notifier_when(const struct tmail_notifier *n) {
    if (n->pending.len == 0) {
        return UINT64_MAX;
    }
    return n->has_sent ? n->last_sent + TMAIL_NOTIFY_GAP_MS : 0;
}

bool tmail_notifier_due(struct tmail_notifier *n, uint64_t now, struct buf *title, struct buf *body) {
    if (now < tmail_notifier_when(n)) {
        return false;
    }
    struct allocator *a = title->a;
    struct buf t;
    struct buf b;
    buf_init(&t, a);
    buf_init(&b, a);
    if (n->pending.len == 1) {
        const struct tmail_note *note = &n->pending.items[0];
        buf_put(&t, buf_str(&note->from));
        if (note->account.len > 0) {
            buf_put(&t, STR(" · "));
            buf_put(&t, buf_str(&note->account));
        }
        buf_put(&b, buf_str(&note->subject));
    } else {
        buf_format(&t, "%zu new messages", n->pending.len);
        // Each sender once, in the order they came.
        for (size_t k = 0; k < n->pending.len; k++) {
            str from = buf_str(&n->pending.items[k].from);
            bool seen = false;
            for (size_t j = 0; j < k && !seen; j++) {
                seen = str_eq(buf_str(&n->pending.items[j].from), from);
            }
            if (!seen) {
                if (b.len > 0) {
                    buf_put(&b, STR(", "));
                }
                buf_put(&b, from);
            }
        }
    }
    alert_part(buf_str(&t), TMAIL_NOTIFY_MAX_TITLE, title);
    alert_part(buf_str(&b), TMAIL_NOTIFY_MAX_BODY, body);
    buf_drop(&b);
    buf_drop(&t);
    notes_clear(&n->pending);
    n->last_sent = now;
    n->has_sent = true;
    return true;
}

enum tui_notify_code tmail_notify_code(enum tmail_notifications setting, str term) {
    switch (setting) {
    case tmail_notifications_off:
        return tui_notify_off;
    case tmail_notifications_bell:
        return tui_notify_bell;
    case tmail_notifications_osc9:
        return tui_notify_osc9;
    case tmail_notifications_osc777:
        return tui_notify_osc777;
    case tmail_notifications_osc99:
        return tui_notify_osc99;
    case tmail_notifications_auto:
        break;
    }
    // detect: the Rust read kitty's, Konsole's, Ghostty's, WezTerm's, Windows Terminal's and
    // iTerm2's own variables too, which ix/platform doesn't read (ORD-362): from TERM, kitty and foot
    // take OSC 99, and the rest the bell.
    if (str_eq(term, STR("xterm-kitty")) || str_starts_with(term, STR("foot"))) {
        return tui_notify_osc99;
    }
    return tui_notify_bell;
}
