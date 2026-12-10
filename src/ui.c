// Drawing (ui/mod.rs): the sidebar of accounts and folders, the message list, the message being
// read and the popups, laid out as tuigram's panes (round-bordered boxes, the one with the keys
// lit). The composer, setup, the palette and the ? popup are chunk 11 (ORD-362).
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

// --- The status bar ---------------------------------------------------------------------------------

// The keys that work where you are.
static str ui_hints(const struct tmail_app *app) {
    if (app->prompt != nullptr) {
        switch (app->prompt->kind) {
        case tmail_prompt_search:
            return STR("`Enter` search · `Esc` cancel · `Ctrl-u` clear");
        case tmail_prompt_tag:
            return STR("`Enter` tag · `Esc` cancel");
        }
    }
    if (app->picker != nullptr || app->confirm != nullptr) {
        return STR("");
    }
    switch (app->focus) {
    case tmail_focus_sidebar:
        return STR("`/` commands · `Enter` open · `j k` move · `Tab` messages · `c` write · `+` add account · `?` "
                   "help");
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
                   "links · `A` files · `H` html/text · `Esc` back");
    }
    return STR("");
}

// How the account on screen is doing: checking, offline, or waiting for its password. False when
// there's nothing to say.
static bool ui_connection(struct tmail_ui *u, struct tui_span *out) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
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
            buf_format(&text, " %.*s: password needed · P ", (int)name.len, (const char *)name.ptr);
            color = c->warning;
        } else if (a->state.kind == tmail_state_offline) {
            buf_format(&text, " %.*s %.*s offline ", (int)app->icons.offline.len, app->icons.offline.ptr,
                       (int)name.len, (const char *)name.ptr);
            color = c->red;
        } else if (a->syncing.len > 0) {
            buf_format(&text, " %.*s checking ", (int)app->icons.loading.len, app->icons.loading.ptr);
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
    case tmail_prompt_tag:
        buf_put(&label, STR(" New tag: one word, like work or receipts "));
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
    tui_textarea_set_cursor_style(input, tui_style_bg(tmail_ui_fg(c->bg), c->accent));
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
    }
    size_t widest = 0;
    for (size_t i = 0; i < picker->items.len; i++) {
        size_t w = tmail_cols(buf_str(&picker->items.items[i]));
        widest = w > widest ? w : widest;
    }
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
    struct tui_text text;
    tui_text_init(&text, u->a);
    for (size_t i = scroll; i < picker->items.len && i < scroll + rows; i++) {
        bool chosen = i == picker->selected;
        struct tui_style style = tmail_ui_fg(c->text);
        if (chosen) {
            style = tui_style_bg(style, c->selected);
        }
        struct buf item;
        buf_init(&item, u->a);
        tmail_fit(buf_str(&picker->items.items[i]), room, &item);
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
    case tmail_confirm_quit:
        title = STR(" Quit? ");
        tmail_plural(confirm->waiting, STR("change"), &text);
        buf_put(&text, STR(" haven't reached the server yet (it's offline or busy). Quit anyway, and they're "
                           "lost? Deletes for good are made at the next start."));
        hint = STR(" `y` quit · any other key stays ");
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
    case tmail_confirm_open_link: {
        title = STR(" Unsubscribe? ");
        str url = buf_str(&confirm->url);
        if (confirm->asked) {
            tmail_fit(buf_str(&confirm->asked_by), 40, &text);
            buf_put(&text, STR(" (an AI agent, as it calls itself) asked to unsubscribe you from a list that "
                               "unsubscribes on its web page.\n"));
        }
        struct buf host;
        buf_init(&host, u->a);
        tmail_link_host(url, &host);
        buf_put(&text, STR("Open the list's unsubscribe page on "));
        tmail_fit_middle(buf_str(&host), 50, &text);
        buf_put(&text, STR("?\n  "));
        tmail_fit_middle(url, 60, &text);
        buf_drop(&host);
        hint = STR(" `y` open · any other key cancels ");
        break;
    }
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
    ui_panes(&u, body);
    ui_status_bar(&u, status);
    if (app->picker != nullptr) {
        ui_picker(&u, body);
    }
    if (app->prompt != nullptr) {
        ui_prompt(&u, body);
    }
    if (app->confirm != nullptr) {
        ui_confirm(&u, area);
    }
    tmail_bufs_drop(&u.kept);
}
