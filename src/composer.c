// The composer (composer.rs): the fields of a message being written, edited in place (tui's
// textarea, ratatui-textarea's port), with addresses completed from those you've written to or
// heard from.
#include "app.h"

#include "decl.h"
#include "tmail.h"
#include "tui_event.h"
#include "tui_textarea.h"

// The longest field, and the longest text, in characters.
enum : size_t {
    COMPOSER_MAX_FIELD = 10'000,
    COMPOSER_MAX_BODY = 2'000'000,
    COMPOSER_SUGGESTIONS = 6,
};

str tmail_field_label(enum tmail_field f) {
    switch (f) {
    case tmail_field_from:
        return STR("From");
    case tmail_field_to:
        return STR("To");
    case tmail_field_cc:
        return STR("Cc");
    case tmail_field_bcc:
        return STR("Bcc");
    case tmail_field_subject:
        return STR("Subject");
    case tmail_field_files:
        return STR("Files");
    case tmail_field_body:
        return STR("");
    }
    return STR("");
}

void tmail_kept_drop(struct tmail_kept *k) {
    if (k->has) {
        buf_drop(&k->folder);
    }
    *k = (struct tmail_kept){0};
}

void tmail_kept_set(struct tmail_kept *k, size_t account, str folder, uint32_t uidvalidity, uint32_t uid,
                    struct allocator *a) {
    tmail_kept_drop(k);
    k->has = true;
    k->account = account;
    buf_init(&k->folder, a);
    buf_put(&k->folder, folder);
    k->uidvalidity = uidvalidity;
    k->uid = uid;
}

// A one-line field: line breaks are spaces, the cursor at its end, no line style.
static void composer_line(struct tui_textarea *t, str text, struct allocator *a) {
    struct buf one;
    buf_init(&one, a);
    for (size_t i = 0; i < text.len; i++) {
        char c = text.ptr[i];
        buf_put_byte(&one, c == '\r' || c == '\n' ? ' ' : c);
    }
    str line = buf_str(&one);
    tui_textarea_init(t, a, &line, 1);
    buf_drop(&one);
    tui_textarea_move_cursor(t, TUI_MOVE(end));
    tui_textarea_set_cursor_line_style(t, tui_style());
}

// a and b the same but for ASCII letters' case (str::eq_ignore_ascii_case).
static bool composer_same_ascii(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        char x = a.ptr[i];
        char y = b.ptr[i];
        x = x >= 'A' && x <= 'Z' ? (char)(x - 'A' + 'a') : x;
        y = y >= 'A' && y <= 'Z' ? (char)(y - 'A' + 'a') : y;
        if (x != y) {
            return false;
        }
    }
    return true;
}

// text without its leading white space.
static str composer_trim_start(str text) {
    size_t at = 0;
    while (at < text.len) {
        size_t before = at;
        if (!tmail_is_whitespace(tmail_utf8_next(text, &at))) {
            return str_slice(text, before, text.len - before);
        }
    }
    return str_slice(text, text.len, 0);
}

static void composer_value(const struct tui_textarea *t, struct buf *out) {
    tui_textarea_text(t, out, STR("\n"));
}

static size_t composer_chars(const struct tui_textarea *t) {
    size_t n = 0;
    for (size_t row = 0; row < tui_textarea_line_count(t); row++) {
        str line = tui_textarea_line(t, row);
        size_t at = 0;
        while (at < line.len) {
            (void)tmail_utf8_next(line, &at);
            n++;
        }
    }
    return n + tui_textarea_line_count(t) - 1;
}

static size_t composer_bytes(const struct tui_textarea *t) {
    size_t n = 0;
    for (size_t row = 0; row < tui_textarea_line_count(t); row++) {
        n += tui_textarea_line(t, row).len;
    }
    return n + tui_textarea_line_count(t) - 1;
}

static void composer_file_copy(struct tmail_draft_file *dst, const struct tmail_draft_file *src, struct allocator *a) {
    tmail_draft_file_init(dst, a);
    dst->on_disk = src->on_disk;
    buf_put(&dst->path, buf_str(&src->path));
    buf_put(&dst->name, buf_str(&src->name));
    buf_put(&dst->mime, buf_str(&src->mime));
    buf_put(&dst->bytes, buf_str(&src->bytes));
}

void tmail_composer_init(struct tmail_composer *c, size_t account, enum tmail_compose_kind kind,
                         const struct tmail_draft *draft, struct allocator *a) {
    *c = (struct tmail_composer){.a = a, .account = account, .kind = kind};
    // The text, a line for each line.
    str body = buf_str(&draft->body);
    size_t count = 1;
    for (size_t i = 0; i < body.len; i++) {
        count += body.ptr[i] == '\n' ? 1U : 0U;
    }
    str *lines = ALLOC(a, str, count);
    size_t n = 0;
    size_t from = 0;
    for (size_t i = 0; i <= body.len; i++) {
        if (i == body.len || body.ptr[i] == '\n') {
            lines[n++] = str_slice(body, from, i - from);
            from = i + 1;
        }
    }
    tui_textarea_init(&c->body, a, lines, count);
    ALLOC_DROP(a, lines, count);
    tui_textarea_set_cursor_line_style(&c->body, tui_style());
    tui_textarea_set_wrap_mode(&c->body, tui_wrap_word_or_glyph);
    c->field = tmail_trim(buf_str(&draft->to)).len == 0 ? tmail_field_to : tmail_field_body;
    composer_line(&c->to, buf_str(&draft->to), a);
    composer_line(&c->cc, buf_str(&draft->cc), a);
    composer_line(&c->bcc, buf_str(&draft->bcc), a);
    composer_line(&c->subject, buf_str(&draft->subject), a);
    c->files = (struct tmail_draft_files){.a = a};
    for (size_t i = 0; i < draft->files.len; i++) {
        composer_file_copy(DECL_PUSH(c->files, a), &draft->files.items[i], a);
    }
    buf_init(&c->in_reply_to, a);
    buf_init(&c->references, a);
    buf_put(&c->in_reply_to, buf_str(&draft->in_reply_to));
    buf_put(&c->references, buf_str(&draft->references));
    c->suggestions = (struct tmail_addrs){.a = a};
    struct tmail_draft start;
    tmail_composer_draft(c, &start);
    c->start = tmail_draft_print(&start);
    tmail_draft_drop(&start);
}

void tmail_composer_drop(struct tmail_composer *c) {
    tui_textarea_drop(&c->to);
    tui_textarea_drop(&c->cc);
    tui_textarea_drop(&c->bcc);
    tui_textarea_drop(&c->subject);
    tui_textarea_drop(&c->body);
    for (size_t i = 0; i < c->files.len; i++) {
        tmail_draft_file_drop(&c->files.items[i]);
    }
    if (c->files.cap > 0) {
        ALLOC_DROP(c->files.a, c->files.items, c->files.cap);
    }
    buf_drop(&c->in_reply_to);
    buf_drop(&c->references);
    tmail_kept_drop(&c->replying);
    tmail_kept_drop(&c->draft_of);
    tmail_addrs_drop(&c->suggestions);
    *c = (struct tmail_composer){0};
}

void tmail_composer_draft(const struct tmail_composer *c, struct tmail_draft *out) {
    tmail_draft_init(out, c->a);
    composer_value(&c->to, &out->to);
    composer_value(&c->cc, &out->cc);
    composer_value(&c->bcc, &out->bcc);
    composer_value(&c->subject, &out->subject);
    composer_value(&c->body, &out->body);
    buf_put(&out->in_reply_to, buf_str(&c->in_reply_to));
    buf_put(&out->references, buf_str(&c->references));
    for (size_t i = 0; i < c->files.len; i++) {
        composer_file_copy(DECL_PUSH(out->files, c->a), &c->files.items[i], c->a);
    }
}

bool tmail_composer_changed(const struct tmail_composer *c) {
    struct tmail_draft now;
    tmail_composer_draft(c, &now);
    bool changed = tmail_draft_print(&now) != c->start;
    tmail_draft_drop(&now);
    return changed;
}

size_t tmail_composer_fields(const struct tmail_composer *c, enum tmail_field out[static TMAIL_FIELDS]) {
    size_t n = 0;
    out[n++] = tmail_field_from;
    out[n++] = tmail_field_to;
    out[n++] = tmail_field_cc;
    out[n++] = tmail_field_bcc;
    out[n++] = tmail_field_subject;
    if (c->files.len > 0) {
        out[n++] = tmail_field_files;
    }
    out[n++] = tmail_field_body;
    return n;
}

static void composer_clear_suggestions(struct tmail_composer *c) {
    for (size_t i = 0; i < c->suggestions.len; i++) {
        buf_drop(&c->suggestions.items[i].name);
        buf_drop(&c->suggestions.items[i].addr);
    }
    c->suggestions.len = 0;
}

static void composer_step(struct tmail_composer *c, bool back) {
    enum tmail_field fields[TMAIL_FIELDS];
    size_t n = tmail_composer_fields(c, fields);
    size_t at = 0;
    while (at < n && fields[at] != c->field) {
        at++;
    }
    if (at == n) {
        at = 0;
    }
    c->field = fields[back ? (at + n - 1) % n : (at + 1) % n];
    composer_clear_suggestions(c);
}

struct tui_textarea *tmail_composer_input(struct tmail_composer *c) {
    switch (c->field) {
    case tmail_field_to:
        return &c->to;
    case tmail_field_cc:
        return &c->cc;
    case tmail_field_bcc:
        return &c->bcc;
    case tmail_field_subject:
        return &c->subject;
    case tmail_field_body:
        return &c->body;
    case tmail_field_from:
    case tmail_field_files:
        return nullptr;
    }
    return nullptr;
}

static bool composer_is_address(const struct tmail_composer *c) {
    return c->field == tmail_field_to || c->field == tmail_field_cc || c->field == tmail_field_bcc;
}

// Where the word being typed in an address field starts: after the last comma or semicolon.
static size_t composer_word_start(str text) {
    size_t at = text.len;
    while (at > 0 && text.ptr[at - 1] != ',' && text.ptr[at - 1] != ';') {
        at--;
    }
    return at;
}

// Looks up addresses for the word being typed.
static void composer_suggest(struct tmail_composer *c, struct tmail_store *store) {
    composer_clear_suggestions(c);
    c->suggestion = 0;
    struct tui_textarea *input = tmail_composer_input(c);
    if (input == nullptr || store == nullptr) {
        return;
    }
    struct buf text;
    buf_init(&text, c->a);
    composer_value(input, &text);
    str all = buf_str(&text);
    size_t start = composer_word_start(all);
    str word = tmail_trim(str_slice(all, start, all.len - start));
    if (word.len > 0 && str_find(word, STR("<")) >= word.len) {
        struct tmail_addrs found = {.a = c->a};
        struct tmail_err err = {0};
        if (tmail_store_complete(store, word, COMPOSER_SUGGESTIONS, &found, c->a, &err) == status_ok) {
            tmail_addrs_drop(&c->suggestions);
            c->suggestions = found;
        } else {
            tmail_addrs_drop(&found);
        }
    }
    // An address typed out in full needs no suggestion.
    if (c->suggestions.len == 1 && composer_same_ascii(buf_str(&c->suggestions.items[0].addr), word)) {
        composer_clear_suggestions(c);
    }
    buf_drop(&text);
}

// Puts the chosen suggestion in place of the word being typed.
static void composer_accept(struct tmail_composer *c) {
    struct tui_textarea *input = tmail_composer_input(c);
    if (c->suggestion >= c->suggestions.len || input == nullptr) {
        return;
    }
    struct buf text;
    buf_init(&text, c->a);
    composer_value(input, &text);
    str all = buf_str(&text);
    struct buf replaced;
    buf_init(&replaced, c->a);
    size_t start = composer_word_start(all);
    if (start > 0) {
        struct buf keep;
        buf_init(&keep, c->a);
        buf_put(&keep, str_slice(all, 0, start));
        buf_put(&keep, STR(" "));
        buf_put(&replaced, composer_trim_start(buf_str(&keep)));
        buf_drop(&keep);
    }
    tmail_addr_display(&c->suggestions.items[c->suggestion], &replaced);
    buf_put(&replaced, STR(", "));
    tui_textarea_drop(input);
    composer_line(input, buf_str(&replaced), c->a);
    composer_clear_suggestions(c);
    buf_drop(&replaced);
    buf_drop(&text);
}

void tmail_composer_paste(struct tmail_composer *c, str pasted) {
    bool is_body = c->field == tmail_field_body;
    struct tui_textarea *input = tmail_composer_input(c);
    if (input == nullptr) {
        return;
    }
    size_t max = is_body ? COMPOSER_MAX_BODY : COMPOSER_MAX_FIELD;
    size_t have = composer_chars(input);
    size_t room = have >= max ? 0 : max - have;
    str cut = tmail_first_chars(pasted, room);
    struct buf cleaned;
    buf_init(&cleaned, c->a);
    if (is_body) {
        struct buf clean;
        buf_init(&clean, c->a);
        tmail_clean(cut, &clean);
        str s = buf_str(&clean);
        for (size_t i = 0; i < s.len; i++) {
            if (s.ptr[i] == '\r') {
                buf_put_byte(&cleaned, '\n');
                if (i + 1 < s.len && s.ptr[i + 1] == '\n') {
                    i++;
                }
            } else {
                buf_put_byte(&cleaned, s.ptr[i]);
            }
        }
        buf_drop(&clean);
    } else {
        tmail_one_line(cut, room, &cleaned);
    }
    (void)tui_textarea_insert_str(input, buf_str(&cleaned));
    buf_drop(&cleaned);
}

static bool composer_is_char(struct tui_key_event key, uint32_t ch) {
    return key.code.key == tui_key_char && key.code.ch == ch;
}

static bool composer_is(struct tui_key_event key, enum tui_key code) {
    return key.code.key == code;
}

// Suggestions take the arrows, Ctrl-n and Ctrl-p, Tab, Enter and Esc while they show: true when
// the key was theirs.
static bool composer_on_suggestions(struct tmail_composer *c, struct tui_key_event key, bool ctrl) {
    size_t n = c->suggestions.len;
    if (composer_is(key, tui_key_down) || (ctrl && composer_is_char(key, 'n'))) {
        c->suggestion = (c->suggestion + 1) % n;
    } else if (composer_is(key, tui_key_up) || (ctrl && composer_is_char(key, 'p'))) {
        c->suggestion = c->suggestion == 0 ? n - 1 : c->suggestion - 1;
    } else if (composer_is(key, tui_key_tab) || composer_is(key, tui_key_enter)) {
        composer_accept(c);
    } else if (composer_is(key, tui_key_esc)) {
        composer_clear_suggestions(c);
    } else {
        return false;
    }
    return true;
}

static void composer_on_files(struct tmail_composer *c, struct tui_key_event key) {
    if (composer_is(key, tui_key_left) || composer_is_char(key, 'h')) {
        c->attachment = c->attachment == 0 ? 0 : c->attachment - 1;
    } else if (composer_is(key, tui_key_right) || composer_is_char(key, 'l')) {
        size_t last = c->files.len == 0 ? 0 : c->files.len - 1;
        c->attachment = c->attachment + 1 < last ? c->attachment + 1 : last;
    } else if (composer_is_char(key, 'x') || composer_is(key, tui_key_delete) || composer_is(key, tui_key_backspace)) {
        if (c->attachment < c->files.len) {
            tmail_draft_file_drop(&c->files.items[c->attachment]);
            for (size_t i = c->attachment; i + 1 < c->files.len; i++) {
                c->files.items[i] = c->files.items[i + 1];
            }
            c->files.len--;
        }
        size_t last = c->files.len == 0 ? 0 : c->files.len - 1;
        c->attachment = c->attachment < last ? c->attachment : last;
        if (c->files.len == 0) {
            c->field = tmail_field_body;
        }
    } else if (composer_is(key, tui_key_up)) {
        composer_step(c, true);
    } else if (composer_is(key, tui_key_down) || composer_is(key, tui_key_enter)) {
        composer_step(c, false);
    }
}

enum tmail_composer_action tmail_composer_on_key(struct tmail_composer *c, struct tui_key_event key,
                                                 struct tmail_store *store) {
    bool ctrl = (key.modifiers & TUI_KEY_CONTROL) != 0;
    if (c->sending) {
        return tmail_composer_none;
    }
    if (c->suggestions.len > 0 && composer_on_suggestions(c, key, ctrl)) {
        return tmail_composer_none;
    }
    if (ctrl && composer_is_char(key, 's')) {
        return tmail_composer_send;
    }
    if (ctrl && composer_is_char(key, 'd')) {
        return tmail_composer_save_draft;
    }
    if (ctrl && (composer_is_char(key, 'o') || (composer_is_char(key, 'a') && c->field != tmail_field_body))) {
        return tmail_composer_attach;
    }
    if (composer_is(key, tui_key_esc)) {
        return tmail_composer_close;
    }
    if (composer_is(key, tui_key_tab) || composer_is(key, tui_key_back_tab)) {
        composer_step(c, composer_is(key, tui_key_back_tab));
        return tmail_composer_none;
    }
    switch (c->field) {
    case tmail_field_from:
        if (composer_is(key, tui_key_left) || composer_is_char(key, 'h')) {
            return tmail_composer_previous_account;
        }
        if (composer_is(key, tui_key_right) || composer_is_char(key, 'l') || composer_is_char(key, ' ')) {
            return tmail_composer_next_account;
        }
        if (composer_is(key, tui_key_down) || composer_is(key, tui_key_enter)) {
            composer_step(c, false);
        }
        return tmail_composer_none;
    case tmail_field_files:
        composer_on_files(c, key);
        return tmail_composer_none;
    case tmail_field_body: {
        if (composer_is(key, tui_key_up) && tui_textarea_cursor(&c->body).row == 0) {
            composer_step(c, true);
            return tmail_composer_none;
        }
        bool long_one = composer_bytes(&c->body) >= COMPOSER_MAX_BODY;
        if (!(long_one && (composer_is(key, tui_key_char) || composer_is(key, tui_key_enter)))) {
            (void)tui_textarea_input(&c->body, tui_input_from_key(key));
        }
        return tmail_composer_none;
    }
    case tmail_field_to:
    case tmail_field_cc:
    case tmail_field_bcc:
    case tmail_field_subject:
        break;
    }
    if (composer_is(key, tui_key_enter) || composer_is(key, tui_key_down)) {
        composer_step(c, false);
        return tmail_composer_none;
    }
    if (composer_is(key, tui_key_up)) {
        composer_step(c, true);
        return tmail_composer_none;
    }
    struct tui_textarea *input = tmail_composer_input(c);
    bool full = composer_chars(input) >= COMPOSER_MAX_FIELD && composer_is(key, tui_key_char);
    // Ctrl-m and Ctrl-j would add a line break to a one-line field.
    bool line_break = ctrl && (composer_is_char(key, 'm') || composer_is_char(key, 'j'));
    if (!full && !line_break) {
        (void)tui_textarea_input(input, tui_input_from_key(key));
    }
    if (composer_is_address(c)) {
        composer_suggest(c, store);
    }
    return tmail_composer_none;
}
