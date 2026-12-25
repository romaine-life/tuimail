// The three panes (ui/sidebar.rs, ui/list.rs, ui/reader.rs): every inbox, the accounts and their
// folders; the message list, a row per message, unread in bold with a dot, starred with a star;
// and the message being read, its headers, then its text, scrolled.
#include "app.h"

#include "tui_widgets.h"

#include "platform/core.h"

// The span's text kept for the frame.
static struct tui_span pane_span(struct tmail_ui *u, struct buf *text, struct tui_style style) {
    return tui_span_styled(tmail_ui_keep_buf(u, text), style);
}

static struct buf pane_buf(struct tmail_ui *u) {
    struct buf b;
    buf_init(&b, u->a);
    return b;
}

static void pane_spaces(struct buf *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        buf_put_byte(out, ' ');
    }
}

static size_t pane_sub(size_t a, size_t b) {
    return a > b ? a - b : 0;
}

// Words of any length on lines of at most width, each after lead: said whole, however narrow the pane.
static void pane_wrapped(struct tmail_ui *u, struct buf *said, size_t width, str lead, struct tui_style style,
                         struct tui_text *out) {
    struct tmail_strs lines = {0};
    tmail_wrap(tmail_ui_keep_buf(u, said), width > 10 ? width : 10, &lines);
    for (size_t i = 0; i < lines.len; i++) {
        struct tui_span spans[] = {tui_span(lead), tui_span_styled(lines.items[i], style)};
        tmail_ui_push(out, u->a, spans, 2);
    }
    tmail_strs_drop(&lines);
}

// Scrolled as little as keeps the cursor in view.
static size_t pane_scroll(size_t scroll, size_t selected, size_t height) {
    scroll = scroll < selected ? scroll : selected;
    if (selected >= scroll + height) {
        scroll = selected + 1 - height;
    }
    return scroll;
}

// --- The sidebar ------------------------------------------------------------------------------------

static str sidebar_icon(const struct tmail_icons *icons, enum tmail_folder_role role) {
    switch (role) {
    case tmail_folder_inbox:
        return icons->inbox;
    case tmail_folder_sent:
        return icons->sent;
    case tmail_folder_drafts:
        return icons->drafts;
    case tmail_folder_trash:
        return icons->trash;
    case tmail_folder_junk:
        return icons->junk;
    case tmail_folder_archive:
        return icons->archive;
    case tmail_folder_all:
        return icons->all;
    case tmail_folder_flagged:
        return icons->flagged;
    case tmail_folder_none:
        break;
    }
    return icons->folder;
}

static void sidebar_line(struct tmail_ui *u, const struct tmail_row *row, bool selected, bool focused, size_t width,
                         struct tui_text *out) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_icons *icons = &app->icons;
    size_t indent = 0;
    str icon = STR("");
    struct buf label = pane_buf(u);
    uint32_t count = 0;
    struct tui_style style = tmail_ui_fg(c->text);
    bool syncing = false;
    bool current = false;
    switch (row->kind) {
    case tmail_row_all_inboxes:
        icon = icons->all;
        buf_put(&label, STR("All inboxes"));
        count = tmail_app_unread_inboxes(app);
        current = app->place.all_inboxes;
        break;
    case tmail_row_account: {
        const struct tmail_app_account *a = &app->accounts.items[row->account];
        icon = icons->account;
        tmail_app_account_name(app, row->account, &label);
        if (a->state.kind == tmail_state_need_password) {
            buf_put(&label, STR(" (sign in)"));
        } else if (a->state.kind == tmail_state_offline) {
            buf_put(&label, STR(" (offline)"));
        }
        if (!a->expanded) {
            buf_put(&label, STR(" …"));
        }
        style = tmail_ui_bold(c->subtext);
        break;
    }
    case tmail_row_folder: {
        const struct tmail_app_account *a = &app->accounts.items[row->account];
        const struct tmail_folder *folder = &a->folders.items[row->folder];
        icon = sidebar_icon(icons, folder->role);
        // Unread counts, except where unread mail doesn't matter; Drafts counts what's in it.
        switch (folder->role) {
        case tmail_folder_drafts:
            count = folder->total;
            break;
        case tmail_folder_sent:
        case tmail_folder_trash:
        case tmail_folder_junk:
        case tmail_folder_all:
            break;
        case tmail_folder_inbox:
        case tmail_folder_archive:
        case tmail_folder_flagged:
        case tmail_folder_none:
            count = folder->unread;
            break;
        }
        style = tmail_ui_fg(folder->selectable ? c->text : c->dim);
        indent = 1 + row->depth;
        tmail_folder_label(folder, &label);
        current = !app->place.all_inboxes && app->place.account == row->account &&
                  str_eq(buf_str(&folder->name), buf_str(&app->place.folder));
        for (size_t i = 0; i < a->syncing.len; i++) {
            syncing = syncing || str_eq(buf_str(&a->syncing.items[i]), buf_str(&folder->name));
        }
        break;
    }
    case tmail_row_add:
        icon = STR("+");
        buf_put(&label, STR("Add an account"));
        style = tmail_ui_fg(c->dim);
        break;
    }
    if (current) {
        style = tui_style_add(tui_style_fg(style, c->accent), TUI_BOLD);
    } else if (count > 0 && (row->kind == tmail_row_folder || row->kind == tmail_row_all_inboxes)) {
        style = tui_style_add(style, TUI_BOLD);
    }
    struct buf right = pane_buf(u);
    if (syncing) {
        buf_put_byte(&right, ' ');
        buf_put(&right, icons->loading);
    } else if (count > 0) {
        buf_format(&right, " %u", count);
    }
    struct buf lead = pane_buf(u);
    pane_spaces(&lead, 2 * indent);
    buf_put(&lead, icon);
    buf_put_byte(&lead, ' ');
    // A column for the cursor's bar, one before the right edge.
    size_t room = pane_sub(width, 1 + tmail_cols(buf_str(&lead)) + tmail_cols(buf_str(&right)) + 1);
    struct buf cut = pane_buf(u);
    tmail_fit(buf_str(&label), room, &cut);
    buf_drop(&label);
    struct buf gap = pane_buf(u);
    pane_spaces(&gap, pane_sub(room, tmail_cols(buf_str(&cut))));
    struct tui_style side = tui_style_fg(tui_style_remove(style, TUI_BOLD), current ? c->accent : c->subtext);
    struct tui_span spans[] = {
        selected && focused ? tui_span_styled(STR("▌"), tmail_ui_fg(c->accent)) : tui_span(STR(" ")),
        pane_span(u, &lead, side),
        pane_span(u, &cut, style),
        pane_span(u, &gap, tui_style()),
        pane_span(u, &right, tmail_ui_fg(current ? c->accent : c->subtext)),
        tui_span(STR(" ")),
    };
    tmail_ui_push(out, u->a, spans, sizeof spans / sizeof spans[0]);
    if (selected) {
        tmail_ui_mark_row(&out->lines[out->len - 1], c);
    }
}

void tmail_ui_sidebar(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    bool focused = app->focus == tmail_focus_sidebar;
    struct buf logo = pane_buf(u);
    buf_put(&logo, app->icons.logo);
    buf_put(&logo, STR(" tuimail"));
    struct tui_title title = {0};
    tui_line_init(&title.line, u->a);
    tui_line_push(&title.line, tui_span(STR(" ")));
    tui_line_push(&title.line, pane_span(u, &logo, tmail_ui_bold(c->accent)));
    tui_line_push(&title.line, tui_span(STR(" ")));
    struct tui_block block = tmail_ui_bordered(focused, c);
    block.titles = &title;
    block.title_count = 1;
    struct tui_rect inner = tui_block_inner(&block, area);
    tui_block_render(&block, area, u->buf);
    tui_line_drop(&title.line);
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    size_t height = inner.height;
    size_t scroll = pane_scroll(app->sidebar_scroll, app->sidebar_selected, height);
    app->sidebar_scroll = scroll;
    struct tui_text text;
    tui_text_init(&text, u->a);
    for (size_t i = scroll; i < rows.len && i < scroll + height; i++) {
        sidebar_line(u, &rows.items[i], i == app->sidebar_selected, focused, inner.width, &text);
    }
    tmail_ui_paragraph(u, &text, inner, 0);
    tmail_ui_scrollbar(u, area, pane_sub(rows.len, height), scroll);
    ALLOC_DROP(rows.a, rows.items, rows.cap);
}

// --- The list ---------------------------------------------------------------------------------------

static void list_unread_text(uint32_t unread, size_t total, struct buf *out) {
    if (unread > 0) {
        buf_format(out, "%u unread · ", unread);
    }
    tmail_plural(total, STR("message"), out);
}

// The list's title (where it is) and what's on the right (how many).
static void list_titles(const struct tmail_app *app, struct buf *title, struct buf *right) {
    if (app->has_search) {
        buf_put(title, app->icons.search);
        buf_put(title, STR(" “"));
        buf_put(title, buf_str(&app->search));
        buf_put(title, STR("”"));
        tmail_plural(app->items.len, STR("message"), right);
        size_t before = right->len;
        tmail_app_searching_said(app, false, right);
        if (right->len > before) {
            buf_put(right, STR("…"));
        }
        return;
    }
    if (app->place.all_inboxes) {
        buf_put(title, STR("All inboxes"));
        list_unread_text(tmail_app_unread_inboxes(app), app->items.len, right);
        return;
    }
    size_t account = app->place.account;
    if (account >= app->accounts.len) {
        return;
    }
    str folder = buf_str(&app->place.folder);
    tmail_app_folder_name(app, account, folder, title);
    buf_put(title, STR(" · "));
    tmail_app_account_name(app, account, title);
    uint32_t unread = 0;
    size_t total = app->items.len;
    const struct tmail_folders *folders = &app->accounts.items[account].folders;
    for (size_t i = 0; i < folders->len; i++) {
        if (str_eq(buf_str(&folders->items[i].name), folder)) {
            unread = folders->items[i].unread;
            total = folders->items[i].total > total ? folders->items[i].total : total;
            break;
        }
    }
    list_unread_text(unread, total, right);
}

static str list_empty_text(const struct tmail_app *app) {
    if (app->list_failed || app->away) {
        return STR("The mail can't be read now. It's tried again by itself: ");
    }
    if (app->has_search) {
        return STR("Nothing found. Esc ends the search.");
    }
    if (app->accounts.len == 0) {
        // The add-account form isn't ported (ORD-362): accounts are added in the file.
        return STR("No account here yet: they come from ix's secret home/tuimail/accounts, and show as soon as this PC has it.");
    }
    bool checking = false;
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *a = &app->accounts.items[i];
        if (app->place.all_inboxes) {
            checking = checking || a->syncing.len > 0;
        } else if (i == app->place.account) {
            for (size_t k = 0; k < a->syncing.len; k++) {
                checking = checking || str_eq(buf_str(&a->syncing.items[k]), buf_str(&app->place.folder));
            }
        }
    }
    return checking ? STR("Checking for mail…") : STR("No messages here.");
}

// Who a row is from, or in Sent and Drafts who it's to.
static void list_who(const struct tmail_app *app, const struct tmail_item *item, struct buf *out) {
    const struct tmail_message *m = &item->message;
    enum tmail_folder_role role = tmail_folder_none;
    if (item->account < app->accounts.len) {
        const struct tmail_folders *folders = &app->accounts.items[item->account].folders;
        for (size_t i = 0; i < folders->len; i++) {
            if (str_eq(buf_str(&folders->items[i].name), buf_str(&m->folder))) {
                role = folders->items[i].role;
                break;
            }
        }
    }
    if (role != tmail_folder_sent && role != tmail_folder_drafts) {
        buf_put(out, tmail_addr_short(&m->summary.from));
        return;
    }
    str to = buf_str(&m->summary.to);
    to = tmail_trim(str_slice(to, 0, str_find(to, STR(","))));
    to = tmail_trim(str_slice(to, 0, str_find(to, STR("<"))));
    while (to.len > 0 && to.ptr[0] == '"') {
        to = str_slice(to, 1, to.len - 1);
    }
    while (to.len > 0 && to.ptr[to.len - 1] == '"') {
        to = str_slice(to, 0, to.len - 1);
    }
    buf_put(out, STR("To "));
    buf_put(out, to.len == 0 ? STR("?") : to);
}

static void list_row(struct tmail_ui *u, const struct tmail_item *item, bool selected, bool focused, size_t width,
                     int64_t now, struct tui_text *out) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_icons *icons = &app->icons;
    const struct tmail_message *m = &item->message;
    bool unread = !m->flags.seen;
    bool marked = tmail_keys_has(&app->marked, item->account, buf_str(&m->folder), m->uid);
    struct buf who = pane_buf(u);
    list_who(app, item, &who);
    struct buf date = pane_buf(u);
    tmail_short_date(m->summary.date, now, &date);
    struct tui_span mark = tui_span(STR("  "));
    if (marked) {
        mark = tui_span_styled(STR("✓ "), tmail_ui_bold(c->accent));
    } else if (unread) {
        struct buf b = pane_buf(u);
        buf_put(&b, icons->unread);
        buf_put_byte(&b, ' ');
        mark = pane_span(u, &b, tmail_ui_fg(c->accent));
    }
    struct tui_span flag = tui_span(STR("  "));
    if (m->flags.flagged || m->flags.answered) {
        struct buf b = pane_buf(u);
        buf_put(&b, m->flags.flagged ? icons->flagged : icons->replied);
        buf_put_byte(&b, ' ');
        flag = pane_span(u, &b, tmail_ui_fg(m->flags.flagged ? c->flagged : c->dim));
    }
    struct tui_span clip = tui_span(STR("  "));
    if (m->summary.attachments) {
        struct buf b = pane_buf(u);
        buf_put(&b, icons->attachment);
        buf_put_byte(&b, ' ');
        clip = pane_span(u, &b, tmail_ui_fg(c->subtext));
    }
    size_t fixed = 1 + 2 + 2 + 2 + 1 + 11;
    size_t rest = pane_sub(width, fixed);
    size_t who_width = rest / 3;
    who_width = who_width < 8 ? 8 : who_width > 26 ? 26 : who_width;
    who_width = who_width < rest ? who_width : rest;
    size_t text_width = pane_sub(rest, who_width + 1);
    struct tui_style shade = tmail_ui_fg(unread ? c->text : c->subtext);
    if (unread) {
        shade = tui_style_add(shade, TUI_BOLD);
    }
    // Search results from other folders say which.
    struct buf folder = pane_buf(u);
    if (app->has_search || (app->place.all_inboxes && app->accounts.len > 1)) {
        struct buf label = pane_buf(u);
        if (app->place.all_inboxes) {
            tmail_app_account_tag(app, item->account, &label);
        } else {
            tmail_app_folder_name(app, item->account, buf_str(&m->folder), &label);
        }
        buf_put_byte(&folder, '[');
        tmail_fit(buf_str(&label), 10, &folder);
        buf_put(&folder, STR("] "));
        buf_drop(&label);
    }
    // In a conversation, a reply's subject shows only if it's new.
    str subject = buf_str(&m->summary.subject);
    if (item->same_subject && m->preview.len > 0) {
        subject = STR("");
    } else if (subject.len == 0) {
        subject = STR("(no subject)");
    }
    struct buf tree_text = pane_buf(u);
    if (item->tree.len > 0) {
        buf_put(&tree_text, buf_str(&item->tree));
        buf_put_byte(&tree_text, ' ');
    }
    size_t tree_cols = tmail_cols(buf_str(&tree_text));
    struct buf tree = pane_buf(u);
    tmail_fit(buf_str(&tree_text), tree_cols < text_width / 2 ? tree_cols : text_width / 2, &tree);
    buf_drop(&tree_text);
    text_width = pane_sub(text_width, tmail_cols(buf_str(&tree)));
    size_t folder_cols = tmail_cols(buf_str(&folder));
    struct buf folder_cut = pane_buf(u);
    tmail_fit(buf_str(&folder), folder_cols < text_width ? folder_cols : text_width, &folder_cut);
    buf_drop(&folder);
    // Tags after the subject, in at most a third of its room.
    struct buf tag_text = pane_buf(u);
    for (size_t i = 0; i < m->flags.tags.len; i++) {
        buf_put(&tag_text, STR(" #"));
        buf_put(&tag_text, buf_str(&m->flags.tags.items[i]));
    }
    size_t room = pane_sub(text_width, tmail_cols(buf_str(&folder_cut)));
    size_t tag_cols = tmail_cols(buf_str(&tag_text));
    struct buf tags = pane_buf(u);
    tmail_fit(buf_str(&tag_text), tag_cols < room / 3 ? tag_cols : room / 3, &tags);
    buf_drop(&tag_text);
    struct buf subject_cut = pane_buf(u);
    tmail_fit(subject, pane_sub(room, tmail_cols(buf_str(&tags))), &subject_cut);
    size_t spare = pane_sub(room, tmail_cols(buf_str(&subject_cut)) + tmail_cols(buf_str(&tags)));
    struct buf preview = pane_buf(u);
    if (spare > 4 && m->preview.len > 0) {
        struct buf lead = pane_buf(u);
        if (subject_cut.len > 0 || tags.len > 0) {
            buf_put(&lead, STR(" · "));
        }
        buf_put(&lead, buf_str(&m->preview));
        tmail_fit(buf_str(&lead), spare, &preview);
        buf_drop(&lead);
        spare -= tmail_cols(buf_str(&preview));
    }
    struct buf padded_who = pane_buf(u);
    tmail_pad(buf_str(&who), who_width, &padded_who);
    buf_drop(&who);
    struct buf gap = pane_buf(u);
    pane_spaces(&gap, spare);
    // The date right-aligned in nine characters, as format!("{:>9}").
    struct buf date_cut = pane_buf(u);
    tmail_fit(buf_str(&date), 9, &date_cut);
    buf_drop(&date);
    size_t chars = 0;
    for (size_t at = 0; at < date_cut.len;) {
        (void)utf8_next(buf_str(&date_cut), &at);
        chars++;
    }
    struct buf date_text = pane_buf(u);
    buf_put_byte(&date_text, ' ');
    pane_spaces(&date_text, pane_sub(9, chars));
    buf_put(&date_text, buf_str(&date_cut));
    buf_put_byte(&date_text, ' ');
    buf_drop(&date_cut);
    struct tui_span spans[] = {
        selected && focused ? tui_span_styled(STR("▌"), tmail_ui_fg(c->accent)) : tui_span(STR(" ")),
        mark,
        flag,
        clip,
        pane_span(u, &padded_who, shade),
        tui_span(STR(" ")),
        pane_span(u, &tree, tmail_ui_fg(c->dim)),
        pane_span(u, &folder_cut, tmail_ui_fg(c->dim)),
        pane_span(u, &subject_cut, shade),
        pane_span(u, &tags, tmail_ui_fg(c->tag)),
        pane_span(u, &preview, tmail_ui_fg(c->dim)),
        pane_span(u, &gap, tui_style()),
        pane_span(u, &date_text, tmail_ui_fg(unread ? c->text : c->dim)),
    };
    tmail_ui_push(out, u->a, spans, sizeof spans / sizeof spans[0]);
    if (selected) {
        tmail_ui_mark_row(&out->lines[out->len - 1], c);
    } else if (marked) {
        out->lines[out->len - 1].style = tui_style_bg(tui_style(), c->panel);
    }
}

void tmail_ui_list(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    bool focused = app->focus == tmail_focus_list;
    struct buf title_text = pane_buf(u);
    struct buf right_text = pane_buf(u);
    list_titles(app, &title_text, &right_text);
    size_t width = pane_sub(area.width, 4);
    struct buf right = pane_buf(u);
    buf_put_byte(&right, ' ');
    tmail_fit(buf_str(&right_text), width / 2, &right);
    size_t right_cols = tmail_cols(buf_str(&right)) - 1;
    buf_put_byte(&right, ' ');
    struct buf title = pane_buf(u);
    buf_put_byte(&title, ' ');
    tmail_fit(buf_str(&title_text), pane_sub(width, right_cols + 2), &title);
    buf_put_byte(&title, ' ');
    buf_drop(&title_text);
    buf_drop(&right_text);
    struct tui_title titles[2] = {0};
    tui_line_init(&titles[0].line, u->a);
    tui_line_push(&titles[0].line, pane_span(u, &title, tmail_ui_bold(c->text)));
    tui_line_init(&titles[1].line, u->a);
    tui_line_push(&titles[1].line, pane_span(u, &right, tmail_ui_fg(c->subtext)));
    titles[1].line = tui_line_aligned(titles[1].line, tui_align_right);
    struct tui_block block = tmail_ui_bordered(focused, c);
    block.titles = titles;
    block.title_count = 2;
    struct tui_rect inner = tui_block_inner(&block, area);
    tui_block_render(&block, area, u->buf);
    tui_line_drop(&titles[0].line);
    tui_line_drop(&titles[1].line);
    size_t height = inner.height;
    app->list_rows = inner.height;
    struct tui_text text;
    tui_text_init(&text, u->a);
    if (app->items.len == 0) {
        struct buf empty = pane_buf(u);
        if (app->has_search && !app->list_failed) {
            tmail_app_searching_said(app, true, &empty);
        }
        if (empty.len == 0) {
            buf_put(&empty, list_empty_text(app));
        }
        if (app->list_failed || app->away) {
            buf_put(&empty, buf_str(&app->list_why));
        }
        tmail_ui_push(&text, u->a, nullptr, 0);
        pane_wrapped(u, &empty, pane_sub(inner.width, 2), STR("  "), tmail_ui_fg(c->dim), &text);
        tmail_ui_paragraph(u, &text, inner, 0);
        return;
    }
    size_t scroll = pane_scroll(app->list_scroll, app->selected, height);
    app->list_scroll = scroll;
    int64_t now = platform_unix_ms() / 1000;
    for (size_t i = scroll; i < app->items.len && i < scroll + height; i++) {
        list_row(u, &app->items.items[i], i == app->selected, focused, inner.width, now, &text);
    }
    tmail_ui_paragraph(u, &text, inner, 0);
    tmail_ui_scrollbar(u, area, pane_sub(app->items.len, height), scroll);
}

// --- The reader -------------------------------------------------------------------------------------

// A header's label, six wide.
static struct tui_span reader_label(struct tmail_ui *u, str name) {
    struct buf b = pane_buf(u);
    buf_put(&b, name);
    pane_spaces(&b, pane_sub(6, name.len));
    return pane_span(u, &b, tmail_ui_fg(u->app->colors.subtext));
}

// A sender as the reader shows it: the address always in full (cut in the middle, so its domain
// shows, if even it doesn't fit), then the name the sender chose in what room is left, quoted when
// it could pass for an address. A name can never push the address out of view.
static void reader_sender(struct tmail_ui *u, struct tui_span label, const struct tmail_addr *from, size_t room,
                          struct tui_text *out) {
    const struct tmail_colors *c = &u->app->colors;
    str name = buf_str(&from->name);
    str address = buf_str(&from->addr);
    bool named = name.len > 0 && !str_eq(name, address);
    if (!named) {
        struct buf cut = pane_buf(u);
        tmail_fit_middle(address, room, &cut);
        struct tui_span spans[] = {label, pane_span(u, &cut, tmail_ui_bold(c->text))};
        tmail_ui_push(out, u->a, spans, 2);
        return;
    }
    struct buf addr = pane_buf(u);
    buf_put_byte(&addr, '<');
    tmail_fit_middle(address, pane_sub(room, 2), &addr);
    buf_put_byte(&addr, '>');
    struct buf shown = pane_buf(u);
    tmail_addr_display(from, &shown);
    struct buf suffix = pane_buf(u);
    buf_put(&suffix, STR(" <"));
    buf_put(&suffix, address);
    buf_put_byte(&suffix, '>');
    str whole = buf_str(&shown);
    str shown_name = str_ends_with(whole, buf_str(&suffix)) ? str_slice(whole, 0, whole.len - suffix.len) : name;
    buf_drop(&suffix);
    size_t name_room = pane_sub(room, tmail_cols(buf_str(&addr)) + 1);
    struct tui_span spans[4] = {label};
    size_t n = 1;
    if (name_room >= 4) {
        struct buf cut = pane_buf(u);
        tmail_fit(shown_name, name_room, &cut);
        spans[n++] = pane_span(u, &cut, tmail_ui_bold(c->text));
        spans[n++] = tui_span(STR(" "));
    }
    buf_drop(&shown);
    spans[n++] = pane_span(u, &addr, tmail_ui_fg(c->text));
    tmail_ui_push(out, u->a, spans, n);
}

// A header's lines: list wrapped, at most most lines, then "and more (n lines)" if asked to.
static void reader_wrapped(struct tmail_ui *u, str name, str list, size_t width, size_t most, struct tui_style style,
                           bool say_more, struct tui_text *out) {
    if (list.len == 0) {
        return;
    }
    str kept = tmail_ui_keep(u, list);
    struct tmail_strs wrapped = {0};
    tmail_wrap(kept, width > 16 ? width - 6 : 10, &wrapped);
    for (size_t i = 0; i < wrapped.len && i < most; i++) {
        struct tui_span spans[] = {reader_label(u, i == 0 ? name : STR("")), tui_span_styled(wrapped.items[i], style)};
        tmail_ui_push(out, u->a, spans, 2);
    }
    if (say_more && wrapped.len > most) {
        struct buf more = pane_buf(u);
        buf_format(&more, "and more (%zu lines)", wrapped.len - most);
        struct tui_span spans[] = {reader_label(u, STR("")), pane_span(u, &more, tmail_ui_fg(u->app->colors.dim))};
        tmail_ui_push(out, u->a, spans, 2);
    }
    tmail_strs_drop(&wrapped);
}

static bool reader_lower_has(const struct tmail_bufs *seen, str addr) {
    for (size_t i = 0; i < seen->len; i++) {
        if (str_eq(buf_str(&seen->items[i]), addr)) {
            return true;
        }
    }
    return false;
}

static bool reader_from_them(const struct tmail_addr *froms, size_t n, str addr) {
    struct buf a = {0};
    buf_init(&a, alloc_heap());
    tmail_to_lower(addr, &a);
    bool theirs = false;
    for (size_t i = 0; i < n && !theirs; i++) {
        struct buf f;
        buf_init(&f, alloc_heap());
        tmail_to_lower(buf_str(&froms[i].addr), &f);
        theirs = str_eq(buf_str(&f), buf_str(&a));
        buf_drop(&f);
    }
    buf_drop(&a);
    return theirs;
}

// Where a reply goes when that isn't only the sender: every address, those that aren't the
// sender's first, without the names (which could pass for addresses, or push one out of view).
static void reader_reply(struct tmail_ui *u, const struct tmail_parsed *p, const struct tmail_addr *froms, size_t n,
                         size_t width, struct tui_text *out) {
    bool other = false;
    for (size_t i = 0; i < p->reply_to.len; i++) {
        other = other || !reader_from_them(froms, n, buf_str(&p->reply_to.items[i].addr));
    }
    if (!other) {
        return;
    }
    struct tmail_bufs seen = {0};
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < p->reply_to.len; i++) {
            str addr = buf_str(&p->reply_to.items[i].addr);
            if (reader_from_them(froms, n, addr) != (pass == 1)) {
                continue;
            }
            struct buf lower;
            buf_init(&lower, u->a);
            tmail_to_lower(addr, &lower);
            if (!reader_lower_has(&seen, buf_str(&lower))) {
                tmail_bufs_push(&seen, buf_str(&lower), u->a);
            }
            buf_drop(&lower);
        }
    }
    struct buf joined = pane_buf(u);
    for (size_t i = 0; i < seen.len; i++) {
        if (i > 0) {
            buf_put(&joined, STR(", "));
        }
        buf_put(&joined, buf_str(&seen.items[i]));
    }
    tmail_bufs_drop(&seen);
    reader_wrapped(u, STR("Reply"), buf_str(&joined), width, 4, tmail_ui_fg(u->app->colors.text), true, out);
    buf_drop(&joined);
}

static struct tui_style reader_role(const struct tmail_colors *c, struct tmail_role role) {
    switch (role.kind) {
    case tmail_role_text:
        break;
    case tmail_role_quote:
        return tmail_ui_fg(role.n % 2 == 1 ? c->quote : c->quote_deeper);
    case tmail_role_link:
        return tui_style_add(tmail_ui_fg(c->link), TUI_UNDERLINED);
    case tmail_role_bold:
        return tmail_ui_bold(c->text);
    case tmail_role_italic:
        return tui_style_add(tmail_ui_fg(c->text), TUI_ITALIC);
    case tmail_role_code:
        return tmail_ui_fg(c->ok);
    case tmail_role_note:
        return tmail_ui_fg(c->dim);
    }
    return tmail_ui_fg(c->text);
}

// What the text here leaves out, and the key that shows it.
static void reader_in_gmail(struct tmail_ui *u, const struct tmail_app_reader *reader, struct tui_text *out) {
    size_t pictures = reader->has_body ? reader->body.pictures : 0;
    bool event = false;
    for (size_t i = 0; reader->has_parsed && i < reader->parsed.attachments.len; i++) {
        str mime = buf_str(&reader->parsed.attachments.items[i].mime);
        event = event || str_eq(mime, STR("text/calendar")) || str_eq(mime, STR("application/ics"));
    }
    const struct tmail_app_accounts *accounts = &u->app->accounts;
    struct buf page = pane_buf(u);
    bool there = reader->account < accounts->len && tmail_gmail_page(&accounts->items[reader->account].account,
                                                                     buf_str(&reader->message.summary.message_id), &page);
    buf_drop(&page);
    if (!there || (pictures == 0 && !event)) {
        return;
    }
    struct buf said = pane_buf(u);
    buf_put(&said, STR("`B` shows "));
    if (pictures > 0) {
        tmail_plural(pictures, STR("picture"), &said);
    }
    if (event) {
        buf_put(&said, pictures > 0 ? STR(" and an invitation") : STR("an invitation"));
    }
    struct tui_line line;
    tui_line_init(&line, u->a);
    tui_line_push(&line, reader_label(u, STR("Gmail")));
    tmail_hint_spans(tmail_ui_keep_buf(u, &said), &u->app->colors, &line);
    tui_text_push_line(out, line);
}

static void reader_headers(struct tmail_ui *u, const struct tmail_app_reader *reader, size_t width,
                           struct tui_text *out) {
    const struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    const struct tmail_message *m = &reader->message;
    // The subject, wrapped.
    str subject = buf_str(&m->summary.subject);
    subject = tmail_ui_keep(u, subject.len == 0 ? STR("(no subject)") : subject);
    struct tmail_strs parts = {0};
    tmail_wrap(subject, width > 10 ? width : 10, &parts);
    for (size_t i = 0; i < parts.len; i++) {
        struct tui_span span = tui_span_styled(parts.items[i], tmail_ui_bold(c->text));
        tmail_ui_push(out, u->a, &span, 1);
    }
    tmail_strs_drop(&parts);
    tmail_ui_push(out, u->a, nullptr, 0);
    const struct tmail_parsed *parsed = reader->has_parsed ? &reader->parsed : nullptr;
    const struct tmail_addr *froms = &m->summary.from;
    size_t n_froms = 1;
    if (parsed != nullptr && parsed->from.len > 0) {
        froms = parsed->from.items;
        n_froms = parsed->from.len;
    }
    for (size_t i = 0; i < n_froms && i < 4; i++) {
        reader_sender(u, reader_label(u, i == 0 ? STR("From") : STR("")), &froms[i], pane_sub(width, 6), out);
    }
    if (n_froms > 4) {
        struct buf more = pane_buf(u);
        buf_format(&more, "and %zu more", n_froms - 4);
        struct tui_span spans[] = {reader_label(u, STR("")), pane_span(u, &more, tmail_ui_fg(c->dim))};
        tmail_ui_push(out, u->a, spans, 2);
    }
    reader_wrapped(u, STR("To"), buf_str(&m->summary.to), width, 4, tmail_ui_fg(c->text), true, out);
    reader_wrapped(u, STR("Cc"), buf_str(&m->summary.cc), width, 4, tmail_ui_fg(c->text), true, out);
    if (parsed != nullptr) {
        reader_reply(u, parsed, froms, n_froms, width, out);
    }
    struct buf date = pane_buf(u);
    tmail_long_date(m->summary.date, &date);
    if (date.len > 0) {
        struct tui_span spans[] = {reader_label(u, STR("Date")), pane_span(u, &date, tmail_ui_fg(c->text))};
        tmail_ui_push(out, u->a, spans, 2);
    } else {
        buf_drop(&date);
    }
    if (m->flags.tags.len > 0) {
        struct buf tags = pane_buf(u);
        for (size_t i = 0; i < m->flags.tags.len; i++) {
            if (i > 0) {
                buf_put_byte(&tags, ' ');
            }
            buf_put_byte(&tags, '#');
            buf_put(&tags, buf_str(&m->flags.tags.items[i]));
        }
        reader_wrapped(u, STR("Tags"), buf_str(&tags), width, 2, tmail_ui_fg(c->tag), false, out);
        buf_drop(&tags);
    }
    if (parsed != nullptr && parsed->attachments.len > 0) {
        struct buf files = pane_buf(u);
        buf_put(&files, app->icons.attachment);
        buf_put_byte(&files, ' ');
        for (size_t i = 0; i < parsed->attachments.len; i++) {
            const struct tmail_attachment *a = &parsed->attachments.items[i];
            if (i > 0) {
                buf_put(&files, STR(", "));
            }
            buf_put(&files, buf_str(&a->name));
            buf_put(&files, STR(" ("));
            tmail_size_said(a->size, &files);
            buf_put_byte(&files, ')');
        }
        reader_wrapped(u, STR("Files"), buf_str(&files), width, 3, tmail_ui_fg(c->subtext), false, out);
        buf_drop(&files);
    }
    reader_in_gmail(u, reader, out);
    struct buf rule = pane_buf(u);
    for (size_t i = 0; i < width; i++) {
        buf_put(&rule, STR("─"));
    }
    struct tui_span span = pane_span(u, &rule, tmail_ui_fg(c->border));
    tmail_ui_push(out, u->a, &span, 1);
}

static void reader_body(struct tmail_ui *u, const struct tmail_app_reader *reader, size_t width,
                        struct tui_text *out) {
    const struct tmail_colors *c = &u->app->colors;
    if (reader->has_error) {
        tmail_ui_push(out, u->a, nullptr, 0);
        struct buf why = pane_buf(u);
        buf_put(&why, buf_str(&reader->error));
        pane_wrapped(u, &why, width, STR(""), tmail_ui_fg(c->red), out);
        return;
    }
    if (!reader->has_body) {
        tmail_ui_push(out, u->a, nullptr, 0);
        struct buf b = pane_buf(u);
        buf_put(&b, u->app->icons.loading);
        buf_put(&b, STR(" Downloading…"));
        struct tui_span span = pane_span(u, &b, tmail_ui_fg(c->dim));
        tmail_ui_push(out, u->a, &span, 1);
        return;
    }
    const struct tmail_body *body = &reader->body;
    if (body->from_html) {
        struct buf note = pane_buf(u);
        tmail_fit(STR("HTML as text, nothing fetched · H plain text"), width, &note);
        struct tui_span span = pane_span(u, &note, tmail_ui_fg(c->dim));
        tmail_ui_push(out, u->a, &span, 1);
        tmail_ui_push(out, u->a, nullptr, 0);
    }
    for (size_t i = 0; i < body->lines.len; i++) {
        const struct tmail_segs *segs = &body->lines.items[i];
        struct tui_line line;
        tui_line_init(&line, u->a);
        for (size_t k = 0; k < segs->len; k++) {
            tui_line_push(&line, tui_span_styled(buf_str(&segs->items[k].text), reader_role(c, segs->items[k].role)));
        }
        tui_text_push_line(out, line);
    }
}

void tmail_ui_reader(struct tmail_ui *u, struct tui_rect area) {
    struct tmail_app *app = u->app;
    const struct tmail_colors *c = &app->colors;
    bool focused = app->focus == tmail_focus_reader;
    struct tui_block block = tmail_ui_bordered(focused, c);
    struct tui_title hint = {.has_position = true, .position = tui_title_bottom};
    tui_line_init(&hint.line, u->a);
    if (focused) {
        tmail_hint_spans(STR(" `o` links · `A` files · `J K` next/previous "), c, &hint.line);
        hint.line = tui_line_aligned(hint.line, tui_align_right);
        block.titles = &hint;
        block.title_count = 1;
    }
    struct tui_rect inner = tui_block_inner(&block, area);
    tui_block_render(&block, area, u->buf);
    tui_line_drop(&hint.line);
    // One column of margin each side.
    struct tui_rect text_area = tui_rect((uint16_t)(inner.x + 1), inner.y, (uint16_t)pane_sub(inner.width, 2),
                                         inner.height);
    uint16_t reader_width = (uint16_t)pane_sub(text_area.width, 1);
    app->reader_width = reader_width > 20 ? reader_width : 20;
    app->reader_rows = inner.height;
    struct tui_text text;
    tui_text_init(&text, u->a);
    if (app->reader == nullptr) {
        tmail_ui_push(&text, u->a, nullptr, 0);
        struct tui_span span =
            tui_span_styled(STR("  Enter opens the message under the cursor"), tmail_ui_fg(c->dim));
        tmail_ui_push(&text, u->a, &span, 1);
        tmail_ui_paragraph(u, &text, inner, 0);
        return;
    }
    size_t width = text_area.width;
    reader_headers(u, app->reader, width, &text);
    reader_body(u, app->reader, width, &text);
    size_t max = pane_sub(text.len, inner.height);
    app->reader->scroll = app->reader->scroll < max ? app->reader->scroll : max;
    size_t scroll = app->reader->scroll;
    // Lines wider than the pane (a long word, a table) are cut, not wrapped: the layout was made for
    // this width.
    tmail_ui_paragraph(u, &text, text_area, (uint16_t)scroll);
    tmail_ui_scrollbar(u, area, max, scroll);
}
