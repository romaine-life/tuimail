// Drawing (ui/mod.rs): the sidebar of accounts and folders, the message list, the message being
// read and the popups, laid out as tuigram's panes (round-bordered boxes, the one with the keys
// lit). The composer, the ? popup, the palette and setup are chunk 11 (ORD-362).
#include "app.h"

#include "decl.h"
#include "tui_widgets.h"
#include "uniseg.h"

// Below this width one pane shows at a time.
static constexpr uint16_t UI_NARROW = 70;
// From this width (beside the sidebar), the message shows beside the list.
static constexpr uint16_t UI_WIDE = 100;

// --- Cutting text to columns ------------------------------------------------------------------------

void tmail_fit(str text, size_t width, struct buf *out) {
    if (tmail_cols(text) <= width) {
        buf_put(out, text);
        return;
    }
    if (width == 0) {
        return;
    }
    // By what shows as one character, measured as it's drawn (tmail_cols).
    size_t used = 0;
    struct uniseg_graphemes g = uniseg_graphemes_new(text);
    while (uniseg_graphemes_next(&g)) {
        str one = uniseg_graphemes_str(&g);
        size_t w = tmail_cols(one);
        if (used + w > width - 1) {
            break;
        }
        used += w;
        buf_put(out, one);
    }
    buf_put(out, STR("…"));
}

void tmail_fit_end(str text, size_t width, struct buf *out) {
    if (tmail_cols(text) <= width) {
        buf_put(out, text);
        return;
    }
    if (width == 0) {
        return;
    }
    struct tmail_strs pieces = {0};
    struct uniseg_graphemes g = uniseg_graphemes_new(text);
    while (uniseg_graphemes_next(&g)) {
        *DECL_PUSH(pieces, alloc_heap()) = uniseg_graphemes_str(&g);
    }
    size_t used = 0;
    size_t from = pieces.len;
    while (from > 0) {
        size_t w = tmail_cols(pieces.items[from - 1]);
        if (used + w > width - 1) {
            break;
        }
        used += w;
        from--;
    }
    buf_put(out, STR("…"));
    for (size_t i = from; i < pieces.len; i++) {
        buf_put(out, pieces.items[i]);
    }
    tmail_strs_drop(&pieces);
}

void tmail_fit_middle(str text, size_t width, struct buf *out) {
    if (tmail_cols(text) <= width) {
        buf_put(out, text);
        return;
    }
    if (width < 3) {
        tmail_fit(text, width, out);
        return;
    }
    struct buf tail;
    buf_init(&tail, alloc_heap());
    tmail_fit_end(text, (width - 1) / 2 + 1, &tail);
    struct buf head;
    buf_init(&head, alloc_heap());
    tmail_fit(text, width - tmail_cols(buf_str(&tail)) + 1, &head);
    str h = buf_str(&head);
    while (str_ends_with(h, STR("…"))) {
        h = str_slice(h, 0, h.len - STR("…").len);
    }
    buf_put(out, h);
    buf_put(out, buf_str(&tail));
    buf_drop(&head);
    buf_drop(&tail);
}

void tmail_pad(str text, size_t width, struct buf *out) {
    size_t before = out->len;
    tmail_fit(text, width, out);
    size_t used = tmail_cols(str_slice(buf_str(out), before, out->len - before));
    for (size_t i = used; i < width; i++) {
        buf_put_byte(out, ' ');
    }
}

// --- What every pane draws with ---------------------------------------------------------------------

str tmail_ui_keep(struct tmail_ui *u, str s) {
    if (s.len == 0) {
        return STR("");
    }
    tmail_bufs_push(&u->kept, s, u->a);
    return buf_str(&u->kept.items[u->kept.len - 1]);
}

str tmail_ui_keep_buf(struct tmail_ui *u, struct buf *b) {
    str s = tmail_ui_keep(u, buf_str(b));
    buf_drop(b);
    return s;
}

struct tui_style tmail_ui_fg(struct tui_color c) {
    return tui_style_fg(tui_style(), c);
}

struct tui_style tmail_ui_bold(struct tui_color c) {
    return tui_style_add(tmail_ui_fg(c), TUI_BOLD);
}

// Marked by the accent color behind it. The terminal's own background is no color to write in (as one it is its text's), so
// there the two are turned round.
static struct tui_style ui_on_accent(const struct tmail_colors *c) {
    return c->bg.kind == tui_color_reset ? tui_style_add(tui_style_bg(tmail_ui_fg(c->accent), c->bg), TUI_REVERSED)
                                         : tui_style_bg(tmail_ui_fg(c->bg), c->accent);
}

void tmail_ui_mark_row(struct tui_line *line, const struct tmail_colors *c) {
    line->style = tui_style_bg(tui_style(), c->selected);
    for (size_t i = 0; i < line->len; i++) {
        struct tui_style *s = &line->spans[i].style;
        if (tui_color_eq(s->fg, c->dim) || tui_color_eq(s->fg, c->tag)) {
            *s = tui_style_fg(*s, c->text);
        }
    }
}

// A box with a round border all round, as tuigram's panes; the border of what has the keys is in
// the accent color.
struct tui_block tmail_ui_bordered(bool focused, const struct tmail_colors *c) {
    struct tui_block b = tui_block_bordered();
    b.border_set = tui_border_set_of(tui_border_rounded);
    b.border_style = tmail_ui_fg(focused ? c->accent : c->border);
    return b;
}

// Key hints with the keys in backticks, like "`Enter` open · `r` reply", as tuigram writes them:
// the keys stand out in the accent color, and what they do is dim. The spans borrow hints.
void tmail_hint_spans(str hints, const struct tmail_colors *c, struct tui_line *out) {
    struct tui_style key = tmail_ui_bold(c->accent);
    struct tui_style text = tmail_ui_fg(c->dim);
    size_t part = 0;
    size_t start = 0;
    for (size_t i = 0; i <= hints.len; i++) {
        if (i < hints.len && hints.ptr[i] != '`') {
            continue;
        }
        if (i > start) {
            tui_line_push(out, tui_span_styled(str_slice(hints, start, i - start), part % 2 == 1 ? key : text));
        }
        part++;
        start = i + 1;
    }
}

// The first n of items joined with " · ", with (keep_ticks) or without the backticks.
static void hints_joined(const struct tmail_strs *items, size_t n, bool keep_ticks, struct buf *out) {
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            buf_put(out, STR(" · "));
        }
        str item = items->items[i];
        for (size_t k = 0; k < item.len; k++) {
            if (keep_ticks || item.ptr[k] != '`') {
                buf_put(out, str_slice(item, k, 1));
            }
        }
    }
}

// The columns of text without its backticks.
static size_t cols_without_ticks(str text) {
    struct buf plain;
    buf_init(&plain, alloc_heap());
    for (size_t i = 0; i < text.len; i++) {
        if (text.ptr[i] != '`') {
            buf_put(&plain, str_slice(text, i, 1));
        }
    }
    size_t cols = tmail_cols(buf_str(&plain));
    buf_drop(&plain);
    return cols;
}

static size_t hints_shown(const struct tmail_strs *items, size_t n) {
    struct buf plain;
    buf_init(&plain, alloc_heap());
    hints_joined(items, n, false, &plain);
    size_t cols = tmail_cols(buf_str(&plain));
    buf_drop(&plain);
    return cols;
}

void tmail_hints_fitting(struct tmail_ui *u, str hints, size_t width, struct tui_line *out) {
    const struct tmail_colors *c = &u->app->colors;
    struct tmail_strs items = {0};
    str rest = hints;
    for (;;) {
        size_t at = str_find(rest, STR(" · "));
        *DECL_PUSH(items, u->a) = str_slice(rest, 0, at);
        if (at >= rest.len) {
            break;
        }
        rest = str_slice(rest, at + STR(" · ").len, rest.len - at - STR(" · ").len);
    }
    size_t n = items.len;
    while (n > 1 && hints_shown(&items, n) > width) {
        n--;
    }
    struct buf joined;
    buf_init(&joined, u->a);
    if (hints_shown(&items, n) > width) {
        struct buf plain;
        buf_init(&plain, u->a);
        hints_joined(&items, n, false, &plain);
        tmail_fit(buf_str(&plain), width, &joined);
        buf_drop(&plain);
        tui_line_push(out, tui_span_styled(tmail_ui_keep_buf(u, &joined), tmail_ui_fg(c->dim)));
    } else {
        hints_joined(&items, n, true, &joined);
        tmail_hint_spans(tmail_ui_keep_buf(u, &joined), c, out);
    }
    tmail_strs_drop(&items);
}

// A vertical scrollbar along the right edge of area (inside its border).
void tmail_ui_scrollbar(struct tmail_ui *u, struct tui_rect area, size_t max, size_t position) {
    if (max == 0) {
        return;
    }
    struct tui_scrollbar s = tui_scrollbar(tui_scrollbar_vertical_right);
    s.begin_symbol = nullptr;
    s.end_symbol = nullptr;
    // The border stays as the track; the thumb is drawn on it.
    s.thumb_symbol = "┃";
    s.track_symbol = nullptr;
    s.thumb_style = tmail_ui_fg(u->app->colors.dim);
    struct tui_scrollbar_state state = {.content_length = max, .position = position};
    tui_scrollbar_render(&s, tui_rect_inner(area, (struct tui_margin){.horizontal = 0, .vertical = 1}), u->buf, &state);
}

// A box in the middle of area.
struct tui_rect tmail_ui_centered(struct tui_rect area, uint16_t width, uint16_t height) {
    width = width < area.width ? width : area.width;
    height = height < area.height ? height : area.height;
    return tui_rect((uint16_t)(area.x + (area.width - width) / 2), (uint16_t)(area.y + (area.height - height) / 2),
                    width, height);
}

// Draws text (dropped after) in area, scrolled down scroll lines.
void tmail_ui_paragraph(struct tmail_ui *u, struct tui_text *text, struct tui_rect area, uint16_t scroll) {
    struct tui_paragraph p = tui_paragraph(text);
    p.scroll_y = scroll;
    tui_paragraph_render(&p, area, u->buf);
    tui_text_drop(text);
}

// A line of the given spans, pushed onto text.
void tmail_ui_push(struct tui_text *text, struct allocator *a, const struct tui_span *spans, size_t n) {
    struct tui_line line;
    tui_line_init(&line, a);
    for (size_t i = 0; i < n; i++) {
        tui_line_push(&line, spans[i]);
    }
    tui_text_push_line(text, line);
}

// A title: a line of the given spans at the top (or bottom), on the left (or right).
static struct tui_title ui_title(struct allocator *a, const struct tui_span *spans, size_t n, bool bottom, bool right) {
    struct tui_title t = {.has_position = bottom, .position = bottom ? tui_title_bottom : tui_title_top};
    tui_line_init(&t.line, a);
    for (size_t i = 0; i < n; i++) {
        tui_line_push(&t.line, spans[i]);
    }
    if (right) {
        t.line = tui_line_aligned(t.line, tui_align_right);
    }
    return t;
}

// --- The panes --------------------------------------------------------------------------------------

// The sidebar, the list and the reader, as many as fit.
static void ui_panes(struct tmail_ui *u, struct tui_rect body) {
    struct tmail_app *app = u->app;
    if (body.width < UI_NARROW) {
        app->wide = false;
        if (app->focus == tmail_focus_reader && app->reader != nullptr) {
            tmail_ui_reader(u, body);
        } else if (app->focus == tmail_focus_sidebar) {
            tmail_ui_sidebar(u, body);
        } else {
            tmail_ui_list(u, body);
        }
        return;
    }
    uint16_t side = tmail_settings_sidebar_width(&app->settings);
    if (side > body.width / 3) {
        side = (uint16_t)(body.width / 3);
    }
    tmail_ui_sidebar(u, tui_rect(body.x, body.y, side, body.height));
    struct tui_rect rest = tui_rect((uint16_t)(body.x + side), body.y, (uint16_t)(body.width - side), body.height);
    bool wide = rest.width >= UI_WIDE;
    app->wide = wide;
    if (wide && app->settings.preview) {
        uint16_t list_width = rest.width / 2 > 40 ? (uint16_t)(rest.width / 2) : 40;
        tmail_ui_list(u, tui_rect(rest.x, rest.y, list_width, rest.height));
        tmail_ui_reader(u, tui_rect((uint16_t)(rest.x + list_width), rest.y, (uint16_t)(rest.width - list_width),
                                    rest.height));
    } else if (app->focus == tmail_focus_reader && app->reader != nullptr) {
        tmail_ui_reader(u, rest);
    } else {
        tmail_ui_list(u, rest);
    }
}

// --- The composer (ui/composer.rs) ------------------------------------------------------------------
//
// From, To, Cc, Bcc and Subject on a row each, the files to send, then the text; addresses offered
// under the field being typed.

enum : uint16_t { UI_LABEL = 9 }; // the labels' column

// One line of spans in area, over style.
static void ui_line_at(struct tmail_ui *u, const struct tui_span *spans, size_t n, struct tui_rect area,
                       struct tui_style style) {
    struct tui_text text;
    tui_text_init(&text, u->a);
    tmail_ui_push(&text, u->a, spans, n);
    struct tui_paragraph p = tui_paragraph(&text);
    p.style = style;
    tui_paragraph_render(&p, area, u->buf);
    tui_text_drop(&text);
}

static struct tui_textarea *ui_composer_input(struct tmail_composer *m, enum tmail_field f) {
    switch (f) {
    case tmail_field_to:
        return &m->to;
    case tmail_field_cc:
        return &m->cc;
    case tmail_field_bcc:
        return &m->bcc;
    case tmail_field_subject:
        return &m->subject;
    case tmail_field_body:
        return &m->body;
    case tmail_field_from:
    case tmail_field_files:
        return nullptr;
    }
    return nullptr;
}

static void ui_composer_from(struct tmail_ui *u, struct tui_rect value, bool focused, struct tui_style bg) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_composer *m = app->composer;
    struct buf from;
    buf_init(&from, u->a);
    if (m->account < app->accounts.len) {
        const struct tmail_account *account = &app->accounts.items[m->account].account;
        str name = tmail_trim(buf_str(&account->display_name));
        if (name.len == 0) {
            buf_put(&from, buf_str(&account->email));
        } else {
            buf_format(&from, "%.*s <%.*s>", (int)name.len, name.ptr, (int)account->email.len, account->email.ptr);
        }
    }
    struct buf fitted;
    buf_init(&fitted, u->a);
    tmail_fit(buf_str(&from), value.width, &fitted);
    buf_drop(&from);
    struct tui_span spans[2] = {
        tui_span_styled(tmail_ui_keep_buf(u, &fitted), tmail_ui_fg(c->text)),
        tui_span_styled(app->accounts.len > 1 && focused ? STR("  ← → another account") : STR(""),
                        tmail_ui_fg(c->dim)),
    };
    ui_line_at(u, spans, 2, value, bg);
}

static void ui_composer_files(struct tmail_ui *u, struct tui_rect value, bool focused, struct tui_style bg) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_composer *m = app->composer;
    size_t n = m->files.len * 2 + 1;
    struct tui_span *spans = ALLOC(u->a, struct tui_span, n);
    size_t used = 0;
    for (size_t i = 0; i < m->files.len; i++) {
        const struct tmail_draft_file *f = &m->files.items[i];
        struct buf name;
        struct buf size;
        struct buf chip;
        buf_init(&name, u->a);
        buf_init(&size, u->a);
        buf_init(&chip, u->a);
        tmail_draft_file_name(f, &name);
        tmail_size_said((size_t)tmail_draft_file_size(f), &size);
        buf_format(&chip, " %.*s %.*s (%.*s) ", (int)app->icons.attachment.len, app->icons.attachment.ptr,
                   (int)name.len, name.ptr, (int)size.len, size.ptr);
        buf_drop(&name);
        buf_drop(&size);
        bool chosen = focused && i == m->attachment;
        struct tui_style style =
            chosen ? ui_on_accent(c) : tmail_ui_fg(c->text);
        spans[used++] = tui_span_styled(tmail_ui_keep_buf(u, &chip), style);
        spans[used++] = tui_span(STR(" "));
    }
    if (focused) {
        spans[used++] = tui_span_styled(STR("x takes one off"), tmail_ui_fg(c->dim));
    }
    ui_line_at(u, spans, used, value, bg);
    ALLOC_DROP(u->a, spans, n);
}

// The addresses offered for the word being typed, under its field (row).
static void ui_composer_suggestions(struct tmail_ui *u, struct tui_rect area, struct tui_rect row) {
    const struct tmail_colors *c = &u->app->colors;
    const struct tmail_composer *m = u->app->composer;
    size_t widest = 0;
    struct buf shown;
    buf_init(&shown, u->a);
    for (size_t i = 0; i < m->suggestions.len; i++) {
        buf_clear(&shown);
        tmail_addr_display(&m->suggestions.items[i], &shown);
        size_t cols = tmail_cols(buf_str(&shown));
        widest = cols > widest ? cols : widest;
    }
    size_t width = widest + 4 < row.width ? widest + 4 : row.width;
    width = width > 10 ? width : 10;
    size_t below = (size_t)row.y + 1;
    size_t height = m->suggestions.len + 2;
    size_t room = area.height > below ? area.height - below : 0;
    height = height < room ? height : room;
    // Kept inside what's drawn on.
    struct tui_rect whole = u->buf->area;
    size_t right = (size_t)whole.x + whole.width;
    width = (size_t)row.x + width <= right ? width : (row.x < right ? right - row.x : 0);
    size_t bottom = (size_t)whole.y + whole.height;
    height = below + height <= bottom ? height : (below < bottom ? bottom - below : 0);
    if (width == 0 || height == 0) {
        buf_drop(&shown);
        return;
    }
    struct tui_rect popup = tui_rect(row.x, (uint16_t)below, (uint16_t)width, (uint16_t)height);
    tui_clear_render(popup, u->buf);
    struct tui_block block = tmail_ui_bordered(true, c);
    block.style = tui_style_bg(tui_style(), c->panel);
    struct tui_rect inner = tui_block_inner(&block, popup);
    tui_block_render(&block, popup, u->buf);
    struct tui_text lines;
    tui_text_init(&lines, u->a);
    for (size_t i = 0; i < m->suggestions.len; i++) {
        buf_clear(&shown);
        buf_put_byte(&shown, ' ');
        tmail_addr_display(&m->suggestions.items[i], &shown);
        struct buf fitted;
        buf_init(&fitted, u->a);
        tmail_fit(buf_str(&shown), inner.width, &fitted);
        struct tui_style style = i == m->suggestion ? tui_style_bg(tmail_ui_fg(c->text), c->selected)
                                                    : tmail_ui_fg(c->text);
        struct tui_span span = tui_span_styled(tmail_ui_keep_buf(u, &fitted), style);
        tmail_ui_push(&lines, u->a, &span, 1);
    }
    buf_drop(&shown);
    tmail_ui_paragraph(u, &lines, inner, 0);
}

static void ui_composer(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    struct tmail_composer *m = app->composer;
    str kind = STR("New message ");
    switch (m->kind) {
    case tmail_compose_new:
        break;
    case tmail_compose_reply:
        kind = STR("Reply ");
        break;
    case tmail_compose_forward:
        kind = STR("Forward ");
        break;
    case tmail_compose_draft:
        kind = STR("Draft ");
        break;
    }
    // Ctrl-e's editor isn't ported (ORD-362).
    str hint = m->sending ? STR(" Sending… ") : STR(" `Ctrl-s` send · `Ctrl-d` save draft · `Ctrl-o` attach · `Esc` close ");
    struct tui_block block = tmail_ui_bordered(true, c);
    struct buf title;
    buf_init(&title, u->a);
    buf_format(&title, " %.*s %.*s", (int)app->icons.compose.len, app->icons.compose.ptr, (int)kind.len, kind.ptr);
    struct tui_span title_span = tui_span_styled(tmail_ui_keep_buf(u, &title), tmail_ui_bold(c->text));
    struct tui_title titles[2];
    titles[0] = ui_title(u->a, &title_span, 1, false, false);
    struct tui_line hints;
    tui_line_init(&hints, u->a);
    tmail_hint_spans(hint, c, &hints);
    titles[1] = ui_title(u->a, hints.spans, hints.len, true, true);
    tui_line_drop(&hints);
    block.titles = titles;
    block.title_count = 2;
    struct tui_rect inner = tui_rect_inner(tui_block_inner(&block, area), (struct tui_margin){.horizontal = 1});
    tui_block_render(&block, area, u->buf);
    tui_line_drop(&titles[0].line);
    tui_line_drop(&titles[1].line);

    enum tmail_field fields[TMAIL_FIELDS];
    size_t n = tmail_composer_fields(m, fields);
    size_t y = inner.y;
    size_t bottom = (size_t)inner.y + inner.height;
    bool has_typing = false;
    struct tui_rect typing = {0};
    for (size_t k = 0; k < n && fields[k] != tmail_field_body && y < bottom; k++) {
        enum tmail_field f = fields[k];
        bool focused = m->field == f;
        struct tui_style label = focused ? tmail_ui_bold(c->accent) : tmail_ui_fg(c->subtext);
        uint16_t label_width = UI_LABEL < inner.width ? UI_LABEL : inner.width;
        struct tui_span label_span = tui_span_styled(tmail_field_label(f), label);
        ui_line_at(u, &label_span, 1, tui_rect(inner.x, (uint16_t)y, label_width, 1), tui_style());
        struct tui_rect value =
            tui_rect((uint16_t)(inner.x + label_width), (uint16_t)y, (uint16_t)(inner.width - label_width), 1);
        struct tui_style bg = tui_style_bg(tui_style(), focused ? c->selected : c->bg);
        struct tui_textarea *input = ui_composer_input(m, f);
        if (f == tmail_field_from) {
            ui_composer_from(u, value, focused, bg);
        } else if (f == tmail_field_files) {
            ui_composer_files(u, value, focused, bg);
        } else if (input != nullptr) {
            tui_textarea_set_style(input, tui_style_bg(tmail_ui_fg(c->text), focused ? c->selected : c->bg));
            tui_textarea_set_cursor_style(input, focused && !m->sending
                                                     ? ui_on_accent(c)
                                                     : tui_style_bg(tmail_ui_fg(c->text), focused ? c->selected : c->bg));
            tui_textarea_render(input, value, u->buf);
        }
        if (focused) {
            has_typing = true;
            typing = value;
        }
        y++;
    }
    // A rule, then the text.
    if (y < bottom) {
        struct buf rule;
        buf_init(&rule, u->a);
        for (size_t k = 0; k < inner.width; k++) {
            buf_put(&rule, STR("─"));
        }
        struct tui_span rule_span = tui_span_styled(tmail_ui_keep_buf(u, &rule), tmail_ui_fg(c->border));
        ui_line_at(u, &rule_span, 1, tui_rect(inner.x, (uint16_t)y, inner.width, 1), tui_style());
        y++;
    }
    struct tui_rect body = tui_rect(inner.x, (uint16_t)y, inner.width, (uint16_t)(bottom > y ? bottom - y : 0));
    bool focused = m->field == tmail_field_body;
    tui_textarea_set_style(&m->body, tui_style_bg(tmail_ui_fg(c->text), c->bg));
    tui_textarea_set_cursor_style(&m->body, focused && !m->sending ? ui_on_accent(c)
                                                                   : tui_style_bg(tmail_ui_fg(c->text), c->bg));
    if (body.height > 0) {
        tui_textarea_render(&m->body, body, u->buf);
    }
    if (m->suggestions.len > 0 && has_typing) {
        ui_composer_suggestions(u, area, typing);
    }
}

// --- The status bar ---------------------------------------------------------------------------------

// The keys that work where you are.
static str ui_hints(const struct tmail_app *app) {
    if (app->prompt != nullptr) {
        switch (app->prompt->kind) {
        case tmail_prompt_search:
        case tmail_prompt_archive_search:
            return STR("`Enter` search · `Esc` cancel · `Ctrl-u` clear");
        case tmail_prompt_tag:
            return STR("`Enter` tag · `Esc` cancel");
        case tmail_prompt_attach:
            return STR("`Enter` attach · `Esc` cancel");
        }
    }
    if (app->picker != nullptr || app->has_help || app->confirm != nullptr || app->palette != nullptr) {
        return STR("");
    }
    if (app->away) {
        return STR("`q` quit");
    }
    if (app->composer != nullptr) {
        // Ctrl-e's editor is dropped (ORD-362).
        return STR("`Ctrl-p` commands · `Tab` next field · `Ctrl-s` send · `Ctrl-d` save draft · `Ctrl-o` attach · `Esc` close");
    }
    switch (app->focus) {
    case tmail_focus_sidebar:
        return STR("`/` commands · `Enter` open · `j k` move · `Tab` messages · `c` write · `?` help");
    case tmail_focus_list:
        if (app->marked.len > 0) {
            return STR("`/` commands · `Space` mark · `d` delete · `e` archive · `m` move · `t` tag · `u` "
                       "read/unread · `s` star · `Esc` unmark");
        }
        if (app->has_search) {
            return STR("`/` commands · `Enter` open · `Esc` end search · `r` reply · `d` delete · `?` help");
        }
        return STR("`/` commands · `Enter` open · `c` write · `r` reply · `a` all · `f` forward · `d` delete · `e` "
                   "archive · `s` star · `t` tag · `?` help");
    case tmail_focus_reader:
        return STR("`/` commands · `j k` scroll · `J K` next/previous · `r` reply · `a` all · `f` forward · `o` "
                   "links · `A` files · `B` in Gmail · `H` html/text · `Esc` back");
    }
    return STR("");
}

// How the account on screen is doing: checking, offline, or waiting for its password. False when
// there's nothing to say.
static bool ui_connection(struct tmail_ui *u, struct tui_span *out) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    if (app->list_failed) {
        struct buf text;
        buf_init(&text, u->a);
        buf_format(&text, " %.*s can't reach the mail ", (int)app->icons.offline.len, app->icons.offline.ptr);
        *out = tui_span_styled(tmail_ui_keep_buf(u, &text), tmail_ui_fg(c->red));
        return true;
    }
    size_t not_done = tmail_app_not_done(app);
    if (not_done > 0) {
        struct buf text;
        buf_init(&text, u->a);
        buf_format(&text, " %zu not done · E ", not_done);
        *out = tui_span_styled(tmail_ui_keep_buf(u, &text), tmail_ui_fg(c->red));
        return true;
    }
    size_t to_go = tmail_app_to_go(app);
    if (to_go > 0) {
        struct buf text;
        buf_init(&text, u->a);
        buf_put_byte(&text, ' ');
        tmail_plural(to_go, STR("message"), &text);
        buf_put(&text, STR(" to be sent · E "));
        *out = tui_span_styled(tmail_ui_keep_buf(u, &text), tmail_ui_fg(c->warning));
        return true;
    }
    size_t first = app->place.all_inboxes ? 0 : app->place.account;
    size_t end = app->place.all_inboxes ? app->accounts.len : app->place.account + 1;
    for (size_t i = first; i < end && i < app->accounts.len; i++) {
        const struct tmail_app_account *a = &app->accounts.items[i];
        struct buf shown;
        buf_init(&shown, u->a);
        tmail_account_shown_name(&a->account, &shown);
        struct buf name;
        buf_init(&name, u->a);
        tmail_fit(buf_str(&shown), 24, &name);
        buf_drop(&shown);
        struct buf text;
        buf_init(&text, u->a);
        struct tui_color color = c->dim;
        if (a->state.kind == tmail_state_need_password) {
            buf_format(&text, " %.*s: sign in · P ", (int)name.len, (const char *)name.ptr);
            color = c->warning;
        } else if (a->state.kind == tmail_state_offline) {
            buf_format(&text, " %.*s %.*s offline ", (int)app->icons.offline.len, app->icons.offline.ptr,
                       (int)name.len, (const char *)name.ptr);
            color = c->red;
        } else if (a->syncing.len > 0) {
            buf_format(&text, " %.*s checking ", (int)app->icons.loading.len, app->icons.loading.ptr);
        } else if (a->waiting > 0) {
            buf_put_byte(&text, ' ');
            tmail_plural(a->waiting, STR("change"), &text);
            buf_put(&text, a->waiting == 1 ? STR(" waits ") : STR(" wait "));
        }
        buf_drop(&name);
        if (text.len > 0) {
            *out = tui_span_styled(tmail_ui_keep_buf(u, &text), tmail_ui_fg(color));
            return true;
        }
        buf_drop(&text);
    }
    if (app->demo) {
        *out = tui_span_styled(STR(" demo "), tmail_ui_fg(c->dim));
        return true;
    }
    return false;
}

// A message, or the keys for where you are; on the right, how the account shown is doing.
static void ui_status_bar(struct tmail_ui *u, struct tui_rect area) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    size_t width = area.width;
    struct tui_span right = {0};
    bool has_right = ui_connection(u, &right);
    size_t right_width = has_right ? tmail_cols(right.content) : 0;
    size_t room = width > right_width ? width - right_width : 0;
    struct tui_line line;
    tui_line_init(&line, u->a);
    struct buf text;
    buf_init(&text, u->a);
    if (app->has_status && app->prompt == nullptr) {
        struct buf said;
        buf_init(&said, u->a);
        buf_put_byte(&said, ' ');
        buf_put(&said, buf_str(&app->status.text));
        tmail_fit(buf_str(&said), room, &text);
        buf_drop(&said);
        tui_line_push(&line, tui_span_styled(tmail_ui_keep_buf(u, &text),
                                             tmail_ui_fg(app->status.error ? c->red : c->ok)));
    } else {
        buf_put_byte(&text, ' ');
        buf_put(&text, ui_hints(app));
        tmail_hints_fitting(u, tmail_ui_keep_buf(u, &text), room, &line);
    }
    size_t used = 0;
    for (size_t i = 0; i < line.len; i++) {
        used += tmail_cols(line.spans[i].content);
    }
    struct buf gap;
    buf_init(&gap, u->a);
    for (size_t i = used; i < room; i++) {
        buf_put_byte(&gap, ' ');
    }
    tui_line_push(&line, tui_span(tmail_ui_keep_buf(u, &gap)));
    if (has_right) {
        tui_line_push(&line, right);
    }
    struct tui_text t;
    tui_text_init(&t, u->a);
    tui_text_push_line(&t, line);
    struct tui_paragraph p = tui_paragraph(&t);
    p.style = tui_style_bg(tui_style(), c->bg);
    tui_paragraph_render(&p, area, u->buf);
    tui_text_drop(&t);
}

// --- Popups -----------------------------------------------------------------------------------------

// A popup's box: cleared, bordered in the accent color, its title bold, on the panel's color. Its
// titles are dropped by ui_popup_end.
struct ui_popup {
    struct tui_title titles[2];
    size_t n;
    struct tui_block block;
};

static void ui_popup_start(struct tmail_ui *u, struct ui_popup *p, str title, str hint) {
    const struct tmail_colors *c = &u->app->colors;
    *p = (struct ui_popup){.block = tmail_ui_bordered(true, c)};
    struct tui_span t = tui_span_styled(title, tmail_ui_bold(c->text));
    p->titles[p->n++] = ui_title(u->a, &t, 1, false, false);
    if (hint.len > 0) {
        struct tui_line spans;
        tui_line_init(&spans, u->a);
        tmail_hint_spans(hint, c, &spans);
        p->titles[p->n++] = ui_title(u->a, spans.spans, spans.len, true, true);
        tui_line_drop(&spans);
    }
    p->block.titles = p->titles;
    p->block.title_count = p->n;
    p->block.style = tui_style_bg(tui_style(), c->panel);
}

static struct tui_rect ui_popup_draw(struct tmail_ui *u, struct ui_popup *p, struct tui_rect rect) {
    tui_clear_render(rect, u->buf);
    struct tui_rect inner = tui_block_inner(&p->block, rect);
    tui_block_render(&p->block, rect, u->buf);
    for (size_t i = 0; i < p->n; i++) {
        tui_line_drop(&p->titles[i].line);
    }
    return inner;
}

// The one-line prompt, in a box over the bottom of the window.
static void ui_prompt(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    struct buf label;
    buf_init(&label, u->a);
    switch (app->prompt->kind) {
    case tmail_prompt_search:
        buf_format(&label, " %.*s Search ", (int)app->icons.search.len, app->icons.search.ptr);
        break;
    case tmail_prompt_archive_search:
        buf_format(&label, " %.*s Search the archive ", (int)app->icons.search.len, app->icons.search.ptr);
        break;
    case tmail_prompt_tag:
        buf_put(&label, STR(" New tag: one word, like work or receipts "));
        break;
    case tmail_prompt_attach:
        buf_put(&label, STR(" Attach a file: its full path, or drop it here "));
        break;
    }
    uint16_t width = area.width < 80 ? area.width : 80;
    struct tui_rect rect = tui_rect((uint16_t)(area.x + (area.width - width) / 2),
                                    (uint16_t)(area.y + (area.height > 4 ? area.height - 4 : 0)), width,
                                    area.height < 3 ? area.height : 3);
    struct ui_popup p;
    ui_popup_start(u, &p, tmail_ui_keep_buf(u, &label), STR(""));
    struct tui_rect inner = ui_popup_draw(u, &p, rect);
    struct tui_textarea *input = &app->prompt->input;
    tui_textarea_set_style(input, tui_style_bg(tmail_ui_fg(c->text), c->panel));
    tui_textarea_set_cursor_style(input, ui_on_accent(c));
    tui_textarea_render(input, tui_rect_inner(inner, (struct tui_margin){.horizontal = 1, .vertical = 0}), u->buf);
}

// A list to pick from: folders to move to, tags, changes to undo.
static void ui_picker(struct tmail_ui *u, struct tui_rect area) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_picker *picker = app->picker;
    str hint = STR("");
    switch (picker->kind) {
    case tmail_picker_move_to:
        hint = STR(" `Enter` move here · `Esc` cancel ");
        break;
    case tmail_picker_tag:
        hint = STR(" `Enter` put on or take off · `Esc` cancel ");
        break;
    case tmail_picker_changes:
        hint = STR(" `Enter` undo · `Esc` close ");
        break;
    case tmail_picker_not_done:
        hint = STR(" `Enter` its text, or all of why · `d` take it back, or off · `Esc` close ");
        break;
    case tmail_picker_archive:
        hint = STR(" `Enter` read · `Esc` close ");
        break;
    case tmail_picker_links:
        hint = STR(" `Enter` open · `y` copy · `Esc` close ");
        break;
    case tmail_picker_attachments:
        hint = STR(" `Enter` open · `s` save to Downloads · `S` save all · `Esc` close ");
        break;
    }
    // Links in columns: the site (from the whole URL, never from what the link says), what it says,
    // then the URL.
    bool columns = picker->kind == tmail_picker_links && picker->hosts.len == picker->items.len &&
                   picker->saids.len == picker->items.len;
    size_t hosts = 0;
    size_t saids = 0;
    for (size_t i = 0; columns && i < picker->items.len; i++) {
        size_t h = tmail_cols(buf_str(&picker->hosts.items[i]));
        size_t s = tmail_cols(buf_str(&picker->saids.items[i]));
        hosts = h > hosts ? h : hosts;
        saids = s > saids ? s : saids;
    }
    size_t widest = 0;
    for (size_t i = 0; i < picker->items.len; i++) {
        size_t w = tmail_cols(buf_str(&picker->items.items[i]));
        widest = w > widest ? w : widest;
    }
    widest += (hosts > 0 ? hosts + 2 : 0) + (saids > 0 ? saids + 2 : 0);
    size_t hint_cols = cols_without_ticks(hint);
    size_t width = widest + 6;
    size_t title_cols = tmail_cols(buf_str(&picker->title)) + 4;
    width = title_cols > width ? title_cols : width;
    width = hint_cols + 4 > width ? hint_cols + 4 : width;
    size_t most = area.width > 4 ? area.width - 4u : 0;
    width = width < most ? width : most;
    size_t height = (uint16_t)(picker->items.len + 2);
    size_t tallest = area.height > 2 ? area.height - 2u : 0;
    height = height < tallest ? height : tallest;
    height = height > 3 ? height : 3;
    struct tui_rect rect = tmail_ui_centered(area, (uint16_t)width, (uint16_t)height);
    struct ui_popup p;
    ui_popup_start(u, &p, buf_str(&picker->title), hint);
    struct tui_rect inner = ui_popup_draw(u, &p, rect);
    size_t rows = inner.height;
    size_t keep = rows > 0 ? rows - 1 : 0;
    size_t scroll = picker->selected > keep ? picker->selected - keep : 0;
    size_t room = inner.width > 2 ? inner.width - 2u : 0;
    size_t host_width = hosts < room / 3 ? hosts : room / 3;
    size_t said_width = saids < room / 3 ? saids : room / 3;
    struct tui_text text;
    tui_text_init(&text, u->a);
    for (size_t i = scroll; i < picker->items.len && i < scroll + rows; i++) {
        bool chosen = i == picker->selected;
        struct tui_style style = tmail_ui_fg(c->text);
        if (chosen) {
            style = tui_style_bg(style, c->selected);
        }
        str shown = buf_str(&picker->items.items[i]);
        struct buf row;
        buf_init(&row, u->a);
        if (columns) {
            struct buf host;
            buf_init(&host, u->a);
            tmail_fit_end(buf_str(&picker->hosts.items[i]), host_width, &host);
            tmail_pad(buf_str(&host), host_width, &row);
            buf_put(&row, STR("  "));
            if (said_width > 0) {
                tmail_pad(buf_str(&picker->saids.items[i]), said_width, &row);
                buf_put(&row, STR("  "));
            }
            buf_put(&row, shown);
            buf_drop(&host);
            shown = buf_str(&row);
        } else if (picker->kind == tmail_picker_links && tmail_cols(shown) > room) {
            // A link is cut from the left: its site stays in view.
            tmail_link_host(shown, &row);
            buf_put(&row, STR("  "));
            buf_put(&row, shown);
            shown = buf_str(&row);
        }
        struct buf item;
        buf_init(&item, u->a);
        tmail_fit(shown, room, &item);
        buf_drop(&row);
        buf_put_byte(&item, ' ');
        struct buf padded;
        buf_init(&padded, u->a);
        tmail_pad(buf_str(&item), room + 1, &padded);
        buf_drop(&item);
        struct tui_span spans[] = {
            tui_span_styled(chosen ? STR("▌") : STR(" "), tmail_ui_fg(c->accent)),
            tui_span_styled(tmail_ui_keep_buf(u, &padded), style),
        };
        tmail_ui_push(&text, u->a, spans, 2);
    }
    tmail_ui_paragraph(u, &text, inner, 0);
    tmail_ui_scrollbar(u, rect, picker->items.len > rows ? picker->items.len - rows : 0, scroll);
}

// The question waiting for y, in a popup in the middle.
static void ui_confirm(struct tmail_ui *u, struct tui_rect area) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_confirm *confirm = app->confirm;
    str title = STR("");
    str hint = STR("");
    struct buf text;
    buf_init(&text, u->a);
    switch (confirm->kind) {
    case tmail_confirm_delete_forever:
        title = STR(" Delete for good? ");
        tmail_plural(confirm->uids.len, STR("message"), &text);
        buf_put(&text, STR(" will be deleted from the server. This can't be undone."));
        hint = STR(" `y` delete · any other key keeps them ");
        break;
    case tmail_confirm_delete:
        title = STR(" Move to Trash? ");
        tmail_plural(confirm->uids.len, STR("message"), &text);
        buf_put(&text, STR(" will go to Trash."));
        hint = STR(" `y` move · any other key keeps them ");
        break;
    case tmail_confirm_agent: {
        const struct tmail_app_question *ask = nullptr;
        for (size_t k = 0; k < app->agent_asks.len && ask == nullptr; k++) {
            if (app->agent_asks.items[k].id == confirm->ask) {
                ask = &app->agent_asks.items[k];
            }
        }
        if (ask == nullptr) {
            buf_drop(&text);
            return;
        }
        title = STR(" An AI agent asks ");
        // Who asks is what it calls itself: said as such.
        tmail_fit(buf_str(&ask->who), 40, &text);
        buf_put(&text, STR(" (an AI agent, as it calls itself) wants to "));
        buf_put(&text, buf_str(&ask->what));
        buf_put_byte(&text, ':');
        for (size_t k = 0; k < ask->which.len; k++) {
            buf_put(&text, STR("\n  "));
            tmail_fit(buf_str(&ask->which.items[k]), 70, &text);
        }
        buf_put(&text, ask->undoable ? STR("\nYou can undo it later with z.")
                                     : STR("\nThis can't be undone: each list is told by its own link or address."));
        hint = STR(" `y` let it · any other key says no ");
        break;
    }
    case tmail_confirm_open_link:
    case tmail_confirm_open_gmail: {
        bool gmail = confirm->kind == tmail_confirm_open_gmail;
        title = gmail ? STR(" Open in Gmail? ") : STR(" Unsubscribe? ");
        str url = buf_str(&confirm->url);
        if (confirm->asked) {
            tmail_fit(buf_str(&confirm->asked_by), 40, &text);
            buf_put(&text, STR(" (an AI agent, as it calls itself) asked to unsubscribe you from a list that "
                               "unsubscribes on its web page.\n"));
        }
        struct buf host;
        buf_init(&host, u->a);
        tmail_link_host(url, &host);
        buf_put(&text, gmail ? STR("Open this message in the browser, on ") : STR("Open the list's unsubscribe page on "));
        tmail_fit_middle(buf_str(&host), 50, &text);
        buf_put(&text, STR("?\n  "));
        if (gmail && confirm->account < app->accounts.len) {
            buf_put(&text, STR("as "));
            tmail_fit_middle(tmail_account_username(&app->accounts.items[confirm->account].account), 57, &text);
            buf_put(&text, STR("\n  "));
        }
        tmail_fit_middle(url, 60, &text);
        buf_drop(&host);
        hint = STR(" `y` open · any other key cancels ");
        break;
    }
    case tmail_confirm_send: {
        // Every address it goes to (Bcc too) and every file, as asked about: what y sends.
        title = STR(" Send? ");
        size_t n = confirm->recipients.len;
        if (confirm->subject.len == 0) {
            buf_put(&text, STR("It has no subject. Send it to "));
            tmail_plural(n, STR("recipient"), &text);
            buf_put(&text, STR(" anyway?"));
        } else {
            buf_put(&text, STR("Send “"));
            tmail_fit(buf_str(&confirm->subject), 50, &text);
            buf_put(&text, STR("” to "));
            tmail_plural(n, STR("recipient"), &text);
            buf_put_byte(&text, '?');
        }
        enum : size_t { SHOWN = 8, FILES_SHOWN = 4 };
        for (size_t k = 0; k < n && k < SHOWN; k++) {
            buf_put(&text, STR("\n  "));
            tmail_fit_middle(buf_str(&confirm->recipients.items[k]), 60, &text);
        }
        if (n > SHOWN) {
            buf_format(&text, "\n  and %zu more", n - SHOWN);
        }
        size_t files = confirm->files.len;
        if (files > 0) {
            buf_put_byte(&text, '\n');
            tmail_plural(files, STR("file"), &text);
            buf_put_byte(&text, ':');
            for (size_t k = 0; k < files && k < FILES_SHOWN; k++) {
                buf_put(&text, STR("\n  "));
                tmail_fit_middle(buf_str(&confirm->files.items[k]), 60, &text);
            }
            if (files > FILES_SHOWN) {
                buf_format(&text, "\n  and %zu more", files - FILES_SHOWN);
            }
        }
        hint = STR(" `y` send · any other key keeps writing ");
        break;
    }
    case tmail_confirm_close_composer:
        title = STR(" Close the message? ");
        buf_put(&text, STR("Keep it in Drafts to finish later, or throw it away."));
        hint = STR(" `y` save draft · `n` discard · any other key keeps writing ");
        break;
    case tmail_confirm_open_attachment:
        title = STR(" Open this file? ");
        buf_put(&text, STR("“"));
        tmail_fit(buf_str(&confirm->name), 60, &text);
        buf_put(&text, STR("” is a kind of file that can run things on your computer. Open it only if you "
                           "trust the sender."));
        hint = STR(" `y` open · any other key cancels ");
        break;
    }
    str said = tmail_ui_keep_buf(u, &text);
    size_t width = tmail_cols(said);
    size_t hint_width = cols_without_ticks(hint);
    width = hint_width > width ? hint_width : width;
    width = tmail_cols(title) > width ? tmail_cols(title) : width;
    width += 6;
    width = width < 70 ? width : 70;
    width = width < area.width ? width : area.width;
    // Wrapped by the columns drawn.
    struct tmail_strs wrapped = {0};
    tmail_wrap(said, width > 4 ? width - 4 : 0, &wrapped);
    size_t height = wrapped.len + 4;
    height = height < area.height ? height : area.height;
    struct tui_rect popup = tmail_ui_centered(area, (uint16_t)width, (uint16_t)height);
    struct ui_popup p;
    ui_popup_start(u, &p, title, hint);
    struct tui_rect inner = ui_popup_draw(u, &p, popup);
    struct tui_text lines;
    tui_text_init(&lines, u->a);
    tmail_ui_push(&lines, u->a, nullptr, 0);
    for (size_t i = 0; i < wrapped.len; i++) {
        struct buf line;
        buf_init(&line, u->a);
        buf_put_byte(&line, ' ');
        buf_put(&line, wrapped.items[i]);
        struct tui_span span = tui_span_styled(tmail_ui_keep_buf(u, &line), tmail_ui_fg(c->text));
        tmail_ui_push(&lines, u->a, &span, 1);
    }
    tmail_strs_drop(&wrapped);
    tmail_ui_paragraph(u, &lines, inner, 0);
}

// --- The ? popup -------------------------------------------------------------------------------------

// Every command's keys, name (what the palette finds it by) and what it does, from the palette's
// list: one with no key of its own is `/`.
static void ui_key_lines(struct tmail_ui *u, struct tui_text *out) {
    const struct tmail_colors *c = &u->app->colors;
    size_t key_width = 0;
    size_t name_width = 0;
    for (size_t i = 0; i < tmail_commands_len; i++) {
        str keys = tmail_commands[i].keys.len == 0 ? STR("/") : tmail_commands[i].keys;
        size_t k = tmail_cols(keys);
        size_t n = tmail_cols(tmail_commands[i].name);
        key_width = k > key_width ? k : key_width;
        name_width = n > name_width ? n : name_width;
    }
    for (size_t i = 0; i < tmail_commands_len; i++) {
        const struct tmail_command *command = &tmail_commands[i];
        struct buf keys;
        buf_init(&keys, u->a);
        buf_put_byte(&keys, ' ');
        tmail_pad(command->keys.len == 0 ? STR("/") : command->keys, key_width, &keys);
        buf_put(&keys, STR("  "));
        struct buf name;
        buf_init(&name, u->a);
        tmail_pad(command->name, name_width, &name);
        struct buf what;
        buf_init(&what, u->a);
        buf_put(&what, STR("  "));
        buf_put(&what, command->what);
        struct tui_span spans[3] = {
            tui_span_styled(tmail_ui_keep_buf(u, &keys), tmail_ui_fg(c->accent)),
            tui_span_styled(tmail_ui_keep_buf(u, &name), tmail_ui_fg(c->text)),
            tui_span_styled(tmail_ui_keep_buf(u, &what), tmail_ui_fg(c->dim)),
        };
        tmail_ui_push(out, u->a, spans, 3);
    }
}

// A settings row: the bar when it's the one selected (then on the selected color, and *cursor is
// its line), its mark and its label.
static void ui_setting(struct tmail_ui *u, struct tui_text *out, size_t row, str mark, str label, size_t *cursor) {
    const struct tmail_colors *c = &u->app->colors;
    bool chosen = row == u->app->help.selected;
    struct tui_span spans[3] = {
        chosen ? tui_span_styled(STR("▌"), tmail_ui_fg(c->accent)) : tui_span(STR(" ")),
        tui_span_styled(mark, tmail_ui_fg(c->accent)),
        tui_span_styled(label, tmail_ui_fg(c->text)),
    };
    if (chosen) {
        *cursor = out->len;
    }
    tmail_ui_push(out, u->a, spans, 3);
    if (chosen) {
        tmail_ui_mark_row(&out->lines[out->len - 1], c);
    }
}

static void ui_setting_heading(struct tmail_ui *u, struct tui_text *out, str text) {
    struct tui_span span = tui_span_styled(text, tmail_ui_bold(u->app->colors.dim));
    tmail_ui_push(out, u->a, &span, 1);
}

static str ui_check(bool on) {
    return on ? STR(" [✓] ") : STR(" [ ] ");
}

// The settings tab; *cursor is the selected row's line.
static void ui_settings_lines(struct tmail_ui *u, struct tui_text *out, size_t *cursor) {
    const struct tmail_settings *s = &u->app->settings;
    *cursor = 0;
    ui_setting_heading(u, out, STR(" Reading"));
    ui_setting(u, out, TMAIL_HELP_PREVIEW, ui_check(s->preview), STR("Show the message beside the list (wide windows)"),
               cursor);
    ui_setting(u, out, TMAIL_HELP_PREFER_PLAIN, ui_check(s->prefer_plain),
               STR("Show plain text rather than HTML when a message has both"), cursor);
    ui_setting(u, out, TMAIL_HELP_MARK_READ, ui_check(s->mark_read), STR("Mark messages read when they're shown"),
               cursor);
    ui_setting(u, out, TMAIL_HELP_THREADS, ui_check(s->threads), STR("Group conversations (threads)"), cursor);
    tmail_ui_push(out, u->a, nullptr, 0);
    ui_setting_heading(u, out, STR(" Asking first"));
    ui_setting(u, out, TMAIL_HELP_CONFIRM_DELETE, ui_check(s->confirm_delete), STR("Before moving mail to Trash"),
               cursor);
    ui_setting(u, out, TMAIL_HELP_CONFIRM_SEND, ui_check(s->confirm_send), STR("Before sending"), cursor);
    tmail_ui_push(out, u->a, nullptr, 0);
    ui_setting_heading(u, out, STR(" New mail"));
    ui_setting(u, out, TMAIL_HELP_NOTIFICATIONS, ui_check(s->notifications != tmail_notifications_off),
               STR("Notifications (through the terminal)"), cursor);
    tmail_ui_push(out, u->a, nullptr, 0);
    ui_setting_heading(u, out, STR(" AI agents"));
    ui_setting(u, out, TMAIL_HELP_AGENTS, ui_check(s->agents),
               STR("Let AI agents read and sort your mail"), cursor);
    ui_setting(u, out, TMAIL_HELP_CONFIRM_AGENTS, ui_check(s->confirm_agents),
               STR("Ask before each change an agent makes"), cursor);
    tmail_ui_push(out, u->a, nullptr, 0);
    ui_setting_heading(u, out, STR(" Theme"));
    for (size_t i = 0; i < TMAIL_THEME_COUNT; i++) {
        str mark = str_eq(tmail_theme_id(i), buf_str(&s->theme)) ? STR(" ● ") : STR(" ○ ");
        ui_setting(u, out, TMAIL_HELP_THEMES + i, mark, tmail_theme_name(i), cursor);
    }
}

static size_t ui_widest(const struct tui_text *text) {
    size_t widest = 0;
    for (size_t i = 0; i < text->len; i++) {
        size_t w = tui_line_width(&text->lines[i]);
        widest = w > widest ? w : widest;
    }
    return widest;
}

// The ? popup: a Keys and a Settings tab, the settings' scroll following the row selected.
static void ui_help(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    struct tmail_help *menu = &app->help;
    struct tui_text keys;
    tui_text_init(&keys, u->a);
    ui_key_lines(u, &keys);
    struct tui_text settings;
    tui_text_init(&settings, u->a);
    size_t cursor = 0;
    ui_settings_lines(u, &settings, &cursor);
    size_t width = ui_widest(&keys) > ui_widest(&settings) ? ui_widest(&keys) : ui_widest(&settings);
    width += 3;
    width = width < area.width ? width : area.width;
    size_t height = (keys.len > settings.len ? keys.len : settings.len) + 2;
    height = height < area.height ? height : area.height;
    struct tui_rect popup = tmail_ui_centered(area, (uint16_t)width, (uint16_t)height);
    struct tui_style active = tui_style_add(ui_on_accent(c), TUI_BOLD);
    struct tui_style idle = tmail_ui_fg(c->dim);
    struct tui_span tabs[5] = {
        tui_span(STR(" ")),
        tui_span_styled(STR(" Keys "), menu->tab == tmail_help_keys ? active : idle),
        tui_span(STR(" ")),
        tui_span_styled(STR(" Settings "), menu->tab == tmail_help_settings ? active : idle),
        tui_span(STR(" ")),
    };
    str hint = menu->tab == tmail_help_keys          ? STR(" `j k` scroll · `Tab` settings · `Esc` close ")
               : menu->selected >= TMAIL_HELP_THEMES ? STR(" `Enter` use · `Tab` keys · `Esc` close ")
                                                     : STR(" `Enter` on/off · `Tab` keys · `Esc` close ");
    struct ui_popup p;
    ui_popup_start(u, &p, STR(""), hint);
    tui_line_drop(&p.titles[0].line);
    p.titles[0] = ui_title(u->a, tabs, 5, false, false);
    struct tui_rect inner = ui_popup_draw(u, &p, popup);
    size_t rows = inner.height;
    struct tui_text *lines = &keys;
    size_t *scroll = &menu->scroll;
    if (menu->tab == tmail_help_settings) {
        lines = &settings;
        scroll = &menu->settings_scroll;
        size_t above = cursor > 0 ? cursor - 1 : 0;
        *scroll = *scroll < above ? *scroll : above;
        size_t cursor_end = menu->selected == TMAIL_HELP_LAST ? settings.len - 1 : cursor;
        if (cursor_end >= *scroll + rows) {
            *scroll = cursor_end + 1 - rows;
        }
    }
    size_t max = lines->len > rows ? lines->len - rows : 0;
    *scroll = *scroll < max ? *scroll : max;
    size_t at = *scroll;
    tui_text_drop(lines == &keys ? &settings : &keys);
    tmail_ui_paragraph(u, lines, inner, (uint16_t)at);
    tmail_ui_scrollbar(u, popup, max, at);
}

// --- The command palette (ui/palette.rs) ---------------------------------------------------------------

// The palette's box in a window of area.
static struct tui_rect ui_palette_box(struct tui_rect area) {
    uint16_t width = area.width > 4 ? (uint16_t)(area.width - 4) : 0;
    uint16_t height = area.height > 2 ? (uint16_t)(area.height - 2) : 0;
    return tmail_ui_centered(area, width < 100 ? width : 100, height < 26 ? height : 26);
}

// The rows' part of the box: below its border, the search line and a blank line.
struct tui_rect tmail_ui_palette_rows(const struct tmail_colors *c, struct tui_rect area) {
    struct tui_block block = tmail_ui_bordered(true, c);
    struct tui_rect inner = tui_block_inner(&block, ui_palette_box(area));
    uint16_t below = inner.height < 2 ? inner.height : 2;
    inner.y = (uint16_t)(inner.y + below);
    inner.height = (uint16_t)(inner.height - below);
    return inner;
}

static bool ui_has_index(const struct fzt_indexes *indices, size_t i) {
    for (size_t k = 0; indices != nullptr && k < indices->len; k++) {
        if (indices->items[k] == i) {
            return true;
        }
    }
    return false;
}

// text (kept) as spans onto line, a span a character, the characters at indices (fzt's matches) lit.
static void ui_lit(struct tui_line *line, str text, const struct fzt_indexes *indices, struct tui_style style,
                   struct tui_style matched) {
    size_t at = 0;
    for (size_t i = 0; at < text.len; i++) {
        size_t start = at;
        (void)utf8_next(text, &at);
        tui_line_push(line, tui_span_styled(str_slice(text, start, at - start), ui_has_index(indices, i) ? matched : style));
    }
}

// fzt's menu: its search line, then the rows it says to draw, the picked one on the selected color.
void tmail_ui_palette_open(struct tmail_ui *u, const struct fzt_host_frame *fzt, struct tui_rect inner) {
    const struct tmail_colors *c = &u->app->colors;
    size_t width = inner.width;
    struct tui_style dim = tmail_ui_fg(c->dim);
    const struct fzt_prompt_state *prompt = &fzt->prompt;
    struct tui_text text;
    tui_text_init(&text, u->a);
    struct tui_line search;
    tui_line_init(&search, u->a);
    tui_line_push(&search, tui_span_styled(STR(" › "), tmail_ui_fg(c->accent)));
    for (size_t i = 0; i < prompt->scope_path.len; i++) {
        struct buf scope;
        buf_init(&scope, u->a);
        buf_put(&scope, fzt_str(&prompt->scope_path.items[i]));
        buf_put(&scope, STR(" › "));
        tui_line_push(&search, tui_span_styled(tmail_ui_keep_buf(u, &scope), dim));
    }
    str query = fzt_str(&prompt->query);
    if (query.len == 0) {
        str hint = fzt_str(&prompt->hint);
        tui_line_push(&search, tui_span_styled(hint.len == 0 ? STR("type to find a command") : tmail_ui_keep(u, hint), dim));
    } else {
        tui_line_push(&search, tui_span(tmail_ui_keep(u, query)));
        tui_line_push(&search, tui_span_styled(tmail_ui_keep(u, fzt_str(&prompt->ghost)), dim));
    }
    tui_text_push_line(&text, search);
    tmail_ui_paragraph(u, &text, tui_rect(inner.x, inner.y, inner.width, inner.height < 1 ? inner.height : 1), 0);

    uint16_t below = inner.height < 2 ? inner.height : 2;
    struct tui_rect rows = tui_rect(inner.x, (uint16_t)(inner.y + below), inner.width, (uint16_t)(inner.height - below));
    const struct fzt_visible_rows *visible = &fzt->rows;
    size_t name_width = 0;
    size_t selected = 0;
    for (size_t i = 0; i < visible->len; i++) {
        const struct fzt_visible_row *row = &visible->items[i];
        size_t depth = row->depth > 0 ? (size_t)row->depth : 0;
        size_t w = depth * 2 + 2 + tmail_cols(fzt_str(&row->name));
        name_width = w > name_width ? w : name_width;
        if (row->is_selected && selected == 0) {
            selected = i;
        }
    }
    name_width = (name_width < width / 2 ? name_width : width / 2) + 2;
    size_t height = rows.height;
    size_t skip = selected + 1 > height ? selected + 1 - height : 0;
    struct tui_style matched = tmail_ui_bold(c->accent);
    tui_text_init(&text, u->a);
    for (size_t i = skip; i < visible->len && i < skip + height; i++) {
        const struct fzt_visible_row *row = &visible->items[i];
        size_t depth = row->depth > 0 ? (size_t)row->depth : 0;
        struct buf lead;
        buf_init(&lead, u->a);
        buf_put_byte(&lead, ' ');
        for (size_t d = 0; d < depth; d++) {
            buf_put(&lead, STR("  "));
        }
        buf_put(&lead, row->is_folder ? STR("▸ ") : STR("  "));
        size_t lead_cols = tmail_cols(buf_str(&lead));
        size_t room = name_width > lead_cols ? name_width - lead_cols : 0;
        struct buf name;
        buf_init(&name, u->a);
        tmail_pad(fzt_str(&row->name), room, &name);
        struct buf description;
        buf_init(&description, u->a);
        tmail_fit(fzt_str(&row->description), width > name_width + 1 ? width - name_width - 1 : 0, &description);
        // What the query matched, as fzt scores it: the C fzt's rows don't carry it (ORD-362).
        struct fzt_index_lists found = {0};
        if (query.len > 0) {
            struct fzt_strings fields = {0};
            fzt_strings_push(&fields, fzt_str(&row->name));
            fzt_strings_push(&fields, fzt_str(&row->description));
            struct fzt_score score;
            if (!fzt_score_item(&fields, query, nullptr, nullptr, &score, &found)) {
                fzt_index_lists_drop(&found);
                found = (struct fzt_index_lists){0};
            }
            fzt_strings_drop(&fields);
        }
        struct tui_line line;
        tui_line_init(&line, u->a);
        tui_line_push(&line, tui_span(tmail_ui_keep_buf(u, &lead)));
        ui_lit(&line, tmail_ui_keep_buf(u, &name), found.len > 0 ? &found.items[0] : nullptr, tmail_ui_fg(c->text),
               matched);
        ui_lit(&line, tmail_ui_keep_buf(u, &description), found.len > 1 ? &found.items[1] : nullptr, dim, matched);
        fzt_index_lists_drop(&found);
        if (row->is_selected) {
            tmail_ui_mark_row(&line, c);
        }
        tui_text_push_line(&text, line);
    }
    tmail_ui_paragraph(u, &text, rows, 0);
}

// The info panel's lines: each label dim, padded, then its value cut to fit.
static void ui_info(struct tmail_ui *u, const struct buildinfo_lines *info, struct tui_rect inner) {
    const struct tmail_colors *c = &u->app->colors;
    size_t label_width = 0;
    for (size_t i = 0; i < info->len; i++) {
        size_t w = tmail_cols(info->line[i].label);
        label_width = w > label_width ? w : label_width;
    }
    label_width += 2;
    size_t room = inner.width > label_width + 1 ? inner.width - label_width - 1 : 0;
    struct tui_text text;
    tui_text_init(&text, u->a);
    for (size_t i = 0; i < info->len; i++) {
        struct buf label;
        buf_init(&label, u->a);
        buf_put_byte(&label, ' ');
        tmail_pad(info->line[i].label, label_width, &label);
        struct buf value;
        buf_init(&value, u->a);
        tmail_fit(info->line[i].value, room, &value);
        struct tui_span spans[2] = {
            tui_span_styled(tmail_ui_keep_buf(u, &label), tmail_ui_fg(c->dim)),
            tui_span_styled(tmail_ui_keep_buf(u, &value), tmail_ui_fg(c->text)),
        };
        tmail_ui_push(&text, u->a, spans, 2);
    }
    tmail_ui_paragraph(u, &text, inner, 0);
}

// The palette's box over the window: fzt's menu, the info panel, or why fzt refused it.
static void ui_palette(struct tmail_ui *u, struct tui_rect window) {
    const struct tmail_palette *palette = u->app->palette;
    const struct tmail_colors *c = &u->app->colors;
    struct tui_rect popup = ui_palette_box(window);
    bool open = palette->kind == tmail_palette_open;
    bool info = palette->kind == tmail_palette_info;
    str hint = open ? STR(" `Enter` run · `→` into a folder · `←` out · `Esc` close ") : STR(" any key closes ");
    struct ui_popup p;
    ui_popup_start(u, &p, STR(""), hint);
    tui_line_drop(&p.titles[0].line);
    struct tui_span title = tui_span_styled(info ? STR(" tuimail ") : STR(" Commands "), tmail_ui_fg(c->accent));
    p.titles[0] = ui_title(u->a, &title, 1, false, false);
    p.block.style = tui_style_fg(p.block.style, c->text);
    struct tui_rect inner = ui_popup_draw(u, &p, popup);
    if (open) {
        tmail_ui_palette_open(u, &palette->frame, inner);
        return;
    }
    if (info) {
        ui_info(u, &palette->info, inner);
        return;
    }
    struct buf text;
    buf_init(&text, u->a);
    buf_put(&text, STR("The command palette couldn't open.\n\n"));
    buf_put(&text, buf_str(&palette->why));
    buf_put(&text, STR("\n\nEvery command still has its key: ? lists them."));
    struct tmail_strs wrapped = {0};
    tmail_wrap(tmail_ui_keep_buf(u, &text), inner.width, &wrapped);
    struct tui_text lines;
    tui_text_init(&lines, u->a);
    for (size_t i = 0; i < wrapped.len; i++) {
        struct tui_span span = tui_span(wrapped.items[i]);
        tmail_ui_push(&lines, u->a, &span, 1);
    }
    tmail_strs_drop(&wrapped);
    tmail_ui_paragraph(u, &lines, inner, 0);
}

void tmail_ui_draw(struct tmail_app *app, struct tui_buffer *buf) {
    struct tmail_ui u = {.app = app, .buf = buf, .a = app->a};
    const struct tmail_colors *c = &app->colors;
    struct tui_rect area = buf->area;
    struct tui_block back = tui_block();
    back.style = tui_style_fg(tui_style_bg(tui_style(), c->bg), c->text);
    tui_block_render(&back, area, buf);
    uint16_t status_height = area.height < 1 ? area.height : 1;
    struct tui_rect body = tui_rect(area.x, area.y, area.width, (uint16_t)(area.height - status_height));
    struct tui_rect status = tui_rect(area.x, (uint16_t)(area.y + body.height), area.width, status_height);
    if (app->composer != nullptr) {
        ui_composer(&u, body);
    } else {
        ui_panes(&u, body);
    }
    ui_status_bar(&u, status);
    if (app->picker != nullptr) {
        ui_picker(&u, body);
    }
    if (app->prompt != nullptr) {
        ui_prompt(&u, body);
    }
    if (app->has_help) {
        ui_help(&u, area);
    }
    struct tui_rect rows = tmail_ui_palette_rows(c, area);
    app->palette_width = rows.width;
    app->palette_height = rows.height;
    if (app->palette != nullptr) {
        ui_palette(&u, area);
    }
    if (app->confirm != nullptr) {
        ui_confirm(&u, area);
    }
    tmail_bufs_drop(&u.kept);
}
