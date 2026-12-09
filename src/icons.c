// The icons the UI draws (icons.rs, ported). Plain Unicode symbols come from whatever fallback
// fonts the system has; Nerd Font icons from a font that has them. The Rust's auto mode guessed
// the terminal from TERM_PROGRAM and the like; the C reads nothing of the terminal, so auto is
// plain and nerd is the settings' (ORD-362, ORD-166).
#include "tmail.h"

DECL_DESCRIBE_CHOICE(tmail_icon_mode, TMAIL_ICON_MODE);

// Font Awesome's, as every Nerd Font has them.
const struct tmail_icons tmail_icons_nerd = {
    .logo = STR(""),
    .account = STR(""),
    .inbox = STR(""),
    .sent = STR(""),
    .drafts = STR(""),
    .trash = STR(""),
    .junk = STR(""),
    .archive = STR(""),
    .all = STR(""),
    .folder = STR(""),
    .flagged = STR(""),
    .unread = STR(""),
    .replied = STR(""),
    .attachment = STR(""),
    .search = STR(""),
    .loading = STR(""),
    .offline = STR(""),
    .compose = STR(""),
};

const struct tmail_icons tmail_icons_plain = {
    .logo = STR("✉"),
    .account = STR("@"),
    .inbox = STR("↓"),
    .sent = STR("↑"),
    .drafts = STR("✎"),
    .trash = STR("✗"),
    .junk = STR("⊘"),
    .archive = STR("▣"),
    .all = STR("≡"),
    .folder = STR("▸"),
    .flagged = STR("★"),
    .unread = STR("●"),
    .replied = STR("↩"),
    .attachment = STR("+"),
    .search = STR("⌕"),
    .loading = STR("⋯"),
    .offline = STR("!"),
    .compose = STR("✎"),
};

static bool icons_word_is(str s, str word) {
    if (s.len != word.len) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != word.ptr[i]) {
            return false;
        }
    }
    return true;
}

bool tmail_icon_mode_parse(str s, enum tmail_icon_mode *out) {
    size_t start = 0;
    size_t end = s.len;
    while (start < end) {
        size_t at = start;
        if (!tmail_is_whitespace(tmail_utf8_next(s, &at))) {
            break;
        }
        start = at;
    }
    while (end > start) {
        size_t back = end - 1;
        while (back > start && ((unsigned char)s.ptr[back] & 0xC0U) == 0x80U) {
            back--;
        }
        size_t at = back;
        if (!tmail_is_whitespace(tmail_utf8_next(s, &at))) {
            break;
        }
        end = back;
    }
    str word = str_slice(s, start, end - start);
    if (icons_word_is(word, STR("auto"))) {
        *out = tmail_icon_mode_auto;
    } else if (icons_word_is(word, STR("nerd"))) {
        *out = tmail_icon_mode_nerd;
    } else if (icons_word_is(word, STR("plain"))) {
        *out = tmail_icon_mode_plain;
    } else {
        return false;
    }
    return true;
}

struct tmail_icons tmail_icons_pick(enum tmail_icon_mode mode) {
    switch (mode) {
    case tmail_icon_mode_nerd:
        return tmail_icons_nerd;
    case tmail_icon_mode_auto:
    case tmail_icon_mode_plain:
        return tmail_icons_plain;
    }
    return tmail_icons_plain;
}
