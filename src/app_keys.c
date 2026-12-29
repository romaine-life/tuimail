// Keys (app.rs: on_terminal_events, on_key and each focus's keys, the prompt, the picker and the
// questions), the sidebar's rows, and the folders' names and order.
#include "app.h"
#include "split.h"

#include "base/utf8.h"

#include <stdlib.h>

#include "platform/core.h"

static bool ctrl_of(struct tui_key_event key) {
    return (key.modifiers & TUI_KEY_CONTROL) != 0;
}

static bool is_char(struct tui_key_event key, uint32_t ch) {
    return key.code.key == tui_key_char && key.code.ch == ch;
}

static bool same_code(struct tui_key_code x, struct tui_key_code y) {
    return x.key == y.key && x.ch == y.ch && x.number == y.number && x.media == y.media &&
           x.modifier == y.modifier;
}

// Characters in UTF-8 text.
static size_t keys_chars_in(str s) {
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        n += ((unsigned char)s.ptr[i] & 0xC0) != 0x80;
    }
    return n;
}

static void put_utf8(struct buf *out, uint32_t c) {
    char b[4];
    size_t n = 0;
    if (c < 0x80) {
        b[n++] = (char)c;
    } else if (c < 0x800) {
        b[n++] = (char)(0xC0 | (c >> 6));
        b[n++] = (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        b[n++] = (char)(0xE0 | (c >> 12));
        b[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[n++] = (char)(0x80 | (c & 0x3F));
    } else {
        b[n++] = (char)(0xF0 | (c >> 18));
        b[n++] = (char)(0x80 | ((c >> 12) & 0x3F));
        b[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[n++] = (char)(0x80 | (c & 0x3F));
    }
    buf_put(out, (str){b, n});
}

// --- The folders ----------------------------------------------------------------------------------

void tmail_folder_label(const struct tmail_folder *f, struct buf *out) {
    if (f->role == tmail_folder_inbox) {
        buf_put(out, STR("Inbox"));
        return;
    }
    str shown = buf_str(&f->shown);
    str d = buf_str(&f->delimiter);
    if (f->has_delimiter && d.len > 0) {
        // rsplit(d).next(): what follows the last d.
        for (size_t at = shown.len; at >= d.len; at--) {
            if (str_eq(str_slice(shown, at - d.len, d.len), d)) {
                buf_put(out, str_slice(shown, at, shown.len - at));
                return;
            }
        }
    }
    buf_put(out, shown);
}

struct folder_sort {
    size_t index;
    struct buf key; // shown, lower case
};

static int folder_sort_order(const void *x, const void *y) {
    const struct folder_sort *a = x;
    const struct folder_sort *b = y;
    int c = str_compare(buf_str(&a->key), buf_str(&b->key));
    if (c != 0) {
        return c;
    }
    return (a->index > b->index) - (a->index < b->index); // a stable sort
}

static size_t count_of(str text, str d) {
    size_t n = 0;
    for (size_t at = 0; at + d.len <= text.len;) {
        if (str_eq(str_slice(text, at, d.len), d)) {
            n++;
            at += d.len;
        } else {
            at++;
        }
    }
    return n;
}

void tmail_folder_rows(const struct tmail_folder *folders, size_t n, struct tmail_folder_rows *out,
                       struct allocator *a) {
    for (size_t i = 0; i < n; i++) {
        if (folders[i].role != tmail_folder_none) {
            *DECL_PUSH(*out, a) = (struct tmail_folder_row){.index = i, .depth = 0};
        }
    }
    struct folder_sort *rest = ALLOC_ZEROED(a, struct folder_sort, n + 1);
    size_t n_rest = 0;
    for (size_t i = 0; i < n; i++) {
        if (folders[i].role == tmail_folder_none) {
            rest[n_rest].index = i;
            buf_init(&rest[n_rest].key, a);
            tmail_to_lower(buf_str(&folders[i].shown), &rest[n_rest].key);
            n_rest++;
        }
    }
    if (n_rest > 0) {
        qsort(rest, n_rest, sizeof rest[0], folder_sort_order);
    }
    struct buf prefix;
    buf_init(&prefix, a);
    for (size_t r = 0; r < n_rest; r++) {
        const struct tmail_folder *folder = &folders[rest[r].index];
        str d = folder->has_delimiter ? buf_str(&folder->delimiter) : STR("");
        bool all_roles = true; // every child has a role
        if (d.len > 0) {
            buf_clear(&prefix);
            buf_put(&prefix, buf_str(&folder->name));
            buf_put(&prefix, d);
            for (size_t i = 0; i < n && all_roles; i++) {
                if (str_starts_with(buf_str(&folders[i].name), buf_str(&prefix))) {
                    all_roles = folders[i].role != tmail_folder_none;
                }
            }
        }
        if (!folder->selectable && all_roles) {
            continue;
        }
        size_t depth = d.len > 0 ? count_of(buf_str(&folder->name), d) : 0;
        *DECL_PUSH(*out, a) = (struct tmail_folder_row){.index = rest[r].index, .depth = depth < 6 ? depth : 6};
    }
    buf_drop(&prefix);
    for (size_t r = 0; r < n_rest; r++) {
        buf_drop(&rest[r].key);
    }
    ALLOC_DROP(a, rest, n + 1);
}

void tmail_plural(size_t n, str what, struct buf *out) {
    if (n == 1) {
        buf_format(out, "1 %.*s", (int)what.len, what.ptr);
    } else {
        buf_format(out, "%zu %.*ss", n, (int)what.len, what.ptr);
    }
}

// --- The sidebar ----------------------------------------------------------------------------------

void tmail_app_sidebar_rows(const struct tmail_app *app, struct tmail_rows *out) {
    out->len = 0;
    if (app->accounts.len > 1) {
        *DECL_PUSH(*out, app->a) = (struct tmail_row){.kind = tmail_row_all_inboxes};
    }
    struct tmail_folder_rows folders = {0};
    for (size_t i = 0; i < app->accounts.len; i++) {
        const struct tmail_app_account *acc = &app->accounts.items[i];
        *DECL_PUSH(*out, app->a) = (struct tmail_row){.kind = tmail_row_account, .account = i};
        if (!acc->expanded) {
            continue;
        }
        folders.len = 0;
        tmail_folder_rows(acc->folders.items, acc->folders.len, &folders, app->a);
        for (size_t k = 0; k < folders.len; k++) {
            *DECL_PUSH(*out, app->a) = (struct tmail_row){
                .kind = tmail_row_folder, .account = i, .folder = folders.items[k].index, .depth = folders.items[k].depth};
        }
    }
    tmail_folder_rows_drop(&folders);
}

void tmail_app_sync_sidebar(struct tmail_app *app) {
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    for (size_t r = 0; r < rows.len; r++) {
        const struct tmail_row *row = &rows.items[r];
        bool here = false;
        if (row->kind == tmail_row_all_inboxes) {
            here = app->place.all_inboxes;
        } else if (row->kind == tmail_row_folder && !app->place.all_inboxes) {
            here = row->account == app->place.account &&
                   str_eq(buf_str(&app->accounts.items[row->account].folders.items[row->folder].name),
                          buf_str(&app->place.folder));
        }
        if (here) {
            app->sidebar_selected = r;
            break;
        }
    }
    tmail_rows_drop(&rows);
}

static void open_folder_row(struct tmail_app *app, size_t i, size_t f) {
    const struct tmail_folder *folder = &app->accounts.items[i].folders.items[f];
    if (!folder->selectable) {
        return;
    }
    struct tmail_app_place place = {.account = i};
    buf_init(&place.folder, app->a);
    buf_put(&place.folder, buf_str(&folder->name));
    tmail_app_reader_close(app);
    tmail_app_open_place(app, &place);
    app->focus = tmail_focus_list;
}

static void on_sidebar_key(struct tmail_app *app, struct tui_key_event key) {
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    bool ctrl = ctrl_of(key);
    size_t last = rows.len > 0 ? rows.len - 1 : 0;
    size_t *at = &app->sidebar_selected;
    const struct tmail_row *row = *at < rows.len ? &rows.items[*at] : nullptr;
    enum tui_key k = key.code.key;
    if (is_char(key, 'j') || k == tui_key_down) {
        *at = *at + 1 < last ? *at + 1 : last;
    } else if (is_char(key, 'k') || k == tui_key_up) {
        *at = *at > 0 ? *at - 1 : 0;
    } else if (is_char(key, 'd') && ctrl) {
        *at = *at + 10 < last ? *at + 10 : last;
    } else if (is_char(key, 'u') && ctrl) {
        *at = *at > 10 ? *at - 10 : 0;
    } else if (is_char(key, 'g')) {
        app->pending_g = true;
    } else if (k == tui_key_home) {
        *at = 0;
    } else if (is_char(key, 'G') || k == tui_key_end) {
        *at = last;
    } else if (k == tui_key_enter || is_char(key, 'l') || k == tui_key_right || is_char(key, ' ')) {
        if (row == nullptr) {
            // nothing there
        } else if (row->kind == tmail_row_all_inboxes) {
            struct tmail_app_place place = {.all_inboxes = true};
            buf_init(&place.folder, app->a);
            tmail_app_open_place(app, &place);
            app->focus = tmail_focus_list;
        } else if (row->kind == tmail_row_account) {
            struct tmail_app_account *acc = &app->accounts.items[row->account];
            if (acc->state.kind == tmail_state_need_password && k == tui_key_enter) {
                // Accounts sign in here: the browser's sign-in, as P.
                tmail_app_sign_in(app, row->account);
            } else {
                acc->expanded = !acc->expanded;
            }
        } else if (row->kind == tmail_row_folder) {
            open_folder_row(app, row->account, row->folder);
        }
    } else if (k == tui_key_esc || is_char(key, 'h') || k == tui_key_left) {
        if (row != nullptr && row->kind == tmail_row_folder) {
            size_t i = row->account;
            app->accounts.items[i].expanded = false;
            tmail_app_sidebar_rows(app, &rows);
            *at = 0;
            for (size_t r = 0; r < rows.len; r++) {
                if (rows.items[r].kind == tmail_row_account && rows.items[r].account == i) {
                    *at = r;
                    break;
                }
            }
        }
    } else if (is_char(key, 'P')) {
        if (row != nullptr && (row->kind == tmail_row_account || row->kind == tmail_row_folder)) {
            tmail_app_sign_in(app, row->account);
        }
    }
    // x (removing an account) is chunk 11's.
    tmail_rows_drop(&rows);
}

// --- The list and the reader ----------------------------------------------------------------------

static void go_to(struct tmail_app *app, size_t i) {
    switch (app->focus) {
    case tmail_focus_sidebar: {
        struct tmail_rows rows = {0};
        tmail_app_sidebar_rows(app, &rows);
        size_t last = rows.len > 0 ? rows.len - 1 : 0;
        app->sidebar_selected = i < last ? i : last;
        tmail_rows_drop(&rows);
        break;
    }
    case tmail_focus_list:
        tmail_app_select(app, i);
        break;
    case tmail_focus_reader:
        if (app->reader != nullptr) {
            app->reader->scroll = i == 0 ? 0 : SIZE_MAX / 2;
        }
        break;
    }
}

// The keys that act on messages, in the list and the reader; false for any other.
static bool on_message_key(struct tmail_app *app, struct tui_key_event key) {
    if (ctrl_of(key)) {
        return false;
    }
    if (is_char(key, 'd') || key.code.key == tui_key_delete) {
        tmail_app_delete(app);
    } else if (is_char(key, 'e')) {
        tmail_app_move_to_role(app, tmail_folder_archive);
    } else if (is_char(key, '!')) {
        tmail_app_move_to_role(app, tmail_folder_junk);
    } else if (is_char(key, 'm')) {
        tmail_app_pick_folder(app);
    } else if (is_char(key, 't')) {
        tmail_app_pick_tag(app);
    } else if (is_char(key, 's')) {
        tmail_app_toggle_flag(app, tmail_flag_flagged);
    } else if (is_char(key, 'u')) {
        tmail_app_toggle_flag(app, tmail_flag_seen);
    } else if (is_char(key, 'r')) {
        tmail_app_reply(app, tmail_pending_reply);
    } else if (is_char(key, 'a')) {
        tmail_app_reply(app, tmail_pending_reply_all);
    } else if (is_char(key, 'f')) {
        tmail_app_reply(app, tmail_pending_forward);
    } else if (is_char(key, 'B')) {
        tmail_app_open_in_gmail(app);
    } else {
        return false;
    }
    return true;
}

static void on_list_key(struct tmail_app *app, struct tui_key_event key) {
    if (on_message_key(app, key)) {
        return;
    }
    bool ctrl = ctrl_of(key);
    size_t page = app->list_rows > 2 ? app->list_rows : 2;
    size_t s = app->selected;
    enum tui_key k = key.code.key;
    if (is_char(key, 'j') || k == tui_key_down) {
        tmail_app_select(app, s + 1);
    } else if (is_char(key, 'k') || k == tui_key_up) {
        tmail_app_select(app, s > 0 ? s - 1 : 0);
    } else if (is_char(key, 'd') && ctrl) {
        tmail_app_select(app, s + page / 2);
    } else if (is_char(key, 'u') && ctrl) {
        tmail_app_select(app, s > page / 2 ? s - page / 2 : 0);
    } else if (k == tui_key_page_down) {
        tmail_app_select(app, s + page);
    } else if (k == tui_key_page_up) {
        tmail_app_select(app, s > page ? s - page : 0);
    } else if (is_char(key, 'g')) {
        app->pending_g = true;
    } else if (k == tui_key_home) {
        go_to(app, 0);
    } else if (is_char(key, 'G') || k == tui_key_end) {
        go_to(app, SIZE_MAX);
    } else if (k == tui_key_enter || is_char(key, 'l') || k == tui_key_right) {
        tmail_app_open_selected(app, true);
    } else if (is_char(key, ' ')) {
        const struct tmail_item *it = tmail_app_selected_item(app);
        if (it != nullptr) {
            str folder = buf_str(&it->message.folder);
            if (!tmail_keys_take(&app->marked, it->account, folder, it->message.uid)) {
                tmail_keys_add(&app->marked, it->account, folder, it->message.uid, app->a);
            }
        }
        tmail_app_select(app, s + 1);
    } else if (is_char(key, '*')) {
        if (app->marked.len == app->items.len) {
            tmail_keys_clear(&app->marked);
        } else {
            for (size_t i = 0; i < app->items.len; i++) {
                const struct tmail_item *it = &app->items.items[i];
                tmail_keys_add(&app->marked, it->account, buf_str(&it->message.folder), it->message.uid, app->a);
            }
        }
    } else if (k == tui_key_esc && app->marked.len > 0) {
        tmail_keys_clear(&app->marked);
    } else if (k == tui_key_esc && app->has_search) {
        tmail_app_search_end(app);
        tmail_app_reload(app);
    } else if (k == tui_key_esc || is_char(key, 'h') || k == tui_key_left || k == tui_key_backspace) {
        app->focus = tmail_focus_sidebar;
    }
}

static void step_message(struct tmail_app *app, int by) {
    if ((by < 0 && app->selected == 0) || (by > 0 && app->selected + 1 >= app->items.len)) {
        return;
    }
    tmail_app_select(app, by < 0 ? app->selected - 1 : app->selected + 1);
    app->has_moved_at = false;
    tmail_app_open_selected(app, true);
}

static void on_reader_key(struct tmail_app *app, struct tui_key_event key) {
    if (on_message_key(app, key)) {
        return;
    }
    bool ctrl = ctrl_of(key);
    size_t page = app->reader_rows > 2 ? app->reader_rows : 2;
    struct tmail_app_reader *r = app->reader;
    if (r == nullptr) {
        app->focus = tmail_focus_list;
        return;
    }
    size_t *scroll = &r->scroll;
    enum tui_key k = key.code.key;
    if (is_char(key, 'j') || k == tui_key_down) {
        *scroll += 1;
    } else if (is_char(key, 'k') || k == tui_key_up) {
        *scroll = *scroll > 0 ? *scroll - 1 : 0;
    } else if (is_char(key, 'd') && ctrl) {
        *scroll += page / 2;
    } else if (is_char(key, 'u') && ctrl) {
        *scroll = *scroll > page / 2 ? *scroll - page / 2 : 0;
    } else if (is_char(key, ' ') || k == tui_key_page_down) {
        *scroll += page - 2;
    } else if (is_char(key, 'b') || k == tui_key_page_up) {
        *scroll = *scroll > page - 2 ? *scroll - (page - 2) : 0;
    } else if (is_char(key, 'g')) {
        app->pending_g = true;
    } else if (k == tui_key_home) {
        *scroll = 0;
    } else if (is_char(key, 'G') || k == tui_key_end) {
        *scroll = SIZE_MAX / 2;
    } else if (is_char(key, 'J') || is_char(key, 'n')) {
        step_message(app, 1);
    } else if (is_char(key, 'K') || is_char(key, 'p')) {
        step_message(app, -1);
    } else if (is_char(key, 'o')) {
        tmail_app_pick_link(app);
    } else if (is_char(key, 'U')) {
        tmail_app_unsubscribe_here(app);
    } else if (is_char(key, 'A') || is_char(key, 'w')) {
        tmail_app_pick_attachment(app);
    } else if (is_char(key, 'H')) {
        bool now_plain = r->has_plain ? r->plain : app->settings.prefer_plain;
        r->plain = !now_plain;
        r->has_plain = true;
        r->scroll = 0;
        tmail_app_render(app);
    } else if (k == tui_key_esc || is_char(key, 'h') || k == tui_key_left || k == tui_key_backspace ||
               is_char(key, 'q')) {
        app->focus = tmail_focus_list;
        if (!tmail_app_preview_shown(app)) {
            tmail_app_reader_close(app);
        }
    }
}

// --- The prompt -----------------------------------------------------------------------------------

void tmail_app_search_end(struct tmail_app *app) {
    app->has_search = false;
    buf_clear(&app->search);
    tmail_app_search_server_end(app);
}

void tmail_app_run_search(struct tmail_app *app, str query) {
    tmail_app_search_end(app);
    if (query.len == 0) {
        tmail_app_reload(app);
        return;
    }
    buf_put(&app->search, query);
    app->has_search = true;
    app->selected = 0;
    app->list_scroll = 0;
    app->focus = tmail_focus_list;
    if (!tmail_store_at_service(&app->store)) {
        tmail_app_reload(app);
    }
    tmail_app_search_server(app); // at the service it reads the list, once
}

static void prompt_enter(struct tmail_app *app) {
    struct tmail_prompt *p = app->prompt;
    enum tmail_prompt_kind kind = p->kind;
    struct buf text;
    buf_init(&text, app->a);
    tmail_prompt_text(p, &text);
    tmail_app_prompt_close(app);
    switch (kind) {
    case tmail_prompt_search:
        tmail_app_run_search(app, tmail_trim(buf_str(&text)));
        break;
    case tmail_prompt_archive_search:
        tmail_app_search_archive(app, tmail_trim(buf_str(&text)));
        break;
    case tmail_prompt_attach:
        tmail_app_attach(app, buf_str(&text));
        break;
    case tmail_prompt_tag: {
        struct tmail_groups groups = app->tagging;
        app->tagging = (struct tmail_groups){0};
        struct buf tag;
        buf_init(&tag, app->a);
        if (tmail_tag_normalize(buf_str(&text), &tag)) {
            tmail_app_tag(app, &groups, buf_str(&tag), true);
        } else if (tmail_trim(buf_str(&text)).len > 0) {
            tmail_app_errorf(app, "A tag is a word of letters, digits, - _ or . (at most %d characters)",
                             TMAIL_MAX_TAG);
        }
        buf_drop(&tag);
        tmail_groups_drop(&groups);
        break;
    }
    }
    buf_drop(&text);
}

static void on_prompt_key(struct tmail_app *app, struct tui_key_event key) {
    bool ctrl = ctrl_of(key);
    struct tmail_prompt *p = app->prompt;
    enum tui_key k = key.code.key;
    if (k == tui_key_esc) {
        tmail_app_prompt_close(app);
        return;
    }
    if (k == tui_key_enter) {
        prompt_enter(app);
        return;
    }
    if (is_char(key, 'u') && ctrl) {
        enum tmail_prompt_kind kind = p->kind;
        size_t account = p->account;
        tmail_app_prompt_close(app);
        app->prompt = tmail_app_prompt_new(app, kind, account, STR(""));
        return;
    }
    if (k == tui_key_char && !ctrl) {
        struct buf text;
        buf_init(&text, app->a);
        tmail_prompt_text(p, &text);
        bool full = keys_chars_in(buf_str(&text)) >= TMAIL_MAX_PROMPT;
        buf_drop(&text);
        if (tmail_is_hidden(key.code.ch) || full) {
            return;
        }
    }
    if ((is_char(key, 'm') || is_char(key, 'j')) && ctrl) {
        return;
    }
    (void)tui_textarea_input(&p->input, tui_input_from_key(key));
}

// --- The picker -----------------------------------------------------------------------------------

static void picker_enter(struct tmail_app *app, struct tmail_picker *p) {
    size_t n = p->selected;
    switch (p->kind) {
    case tmail_picker_move_to: {
        str folder = buf_str(&p->folder);
        if (!tmail_app_still_means(app, p->account, folder, p->uidvalidity) || n >= p->targets.len) {
            break;
        }
        str to = buf_str(&p->targets.items[n]);
        if (!tmail_app_move_messages(app, p->account, folder, p->uids.items, p->uids.len, to)) {
            break;
        }
        struct buf name;
        buf_init(&name, app->a);
        tmail_app_folder_name(app, p->account, to, &name);
        struct buf said;
        buf_init(&said, app->a);
        tmail_plural(p->uids.len, STR("message"), &said);
        tmail_app_infof(app, "%.*s moved to %.*s", (int)said.len, said.ptr, (int)name.len, name.ptr);
        buf_drop(&said);
        buf_drop(&name);
        break;
    }
    case tmail_picker_tag: {
        if (n >= p->tags.len) {
            tmail_groups_drop(&app->tagging);
            app->tagging = p->groups;
            p->groups = (struct tmail_groups){0};
            tmail_app_prompt_close(app);
            app->prompt = tmail_app_prompt_new(app, tmail_prompt_tag, 0, STR(""));
            break;
        }
        str tag = buf_str(&p->tags.items[n]);
        // On every one of them already: taken off; else put on.
        size_t count = 0;
        bool all = true;
        bool read = true;
        for (size_t g = 0; g < p->groups.len && all; g++) {
            const struct tmail_group *group = &p->groups.items[g];
            str id = buf_str(&app->accounts.items[group->account].id);
            for (size_t u = 0; u < group->uids.len && all; u++) {
                struct tmail_message m;
                bool found = false;
                struct tmail_err err;
                count++;
                read = tmail_store_message(&app->store, id, buf_str(&group->folder), group->uids.items[u], &m, &found,
                                           app->a, &err) == status_ok;
                if (!read || !found) {
                    all = false;
                    continue;
                }
                all = tmail_bufs_has(&m.flags.tags, tag);
                tmail_message_drop(&m);
            }
        }
        if (read) {
            tmail_app_tag(app, &p->groups, tag, !(all && count > 0));
        } else {
            tmail_app_unreached(app, "The tags stay as they are");
        }
        break;
    }
    case tmail_picker_links:
    case tmail_picker_attachments:
        break; // tmail_app_picked
    case tmail_picker_not_done:
        tmail_app_not_done_open(app, p, false);
        break;
    case tmail_picker_archive:
        if (n < p->ids.len && n < p->targets.len) {
            tmail_app_read_archived(app, buf_str(&p->targets.items[n]), p->ids.items[n]);
        }
        break;
    case tmail_picker_changes: {
        if (n >= p->ids.len) {
            break;
        }
        struct tmail_change change;
        bool found = false;
        struct tmail_err err;
        if (tmail_store_change(&app->store, p->ids.items[n], &change, &found, app->a, &err) != status_ok) {
            tmail_app_unreached(app, "Not undone");
        } else if (found) {
            (void)tmail_app_undo(app, &change);
            tmail_change_drop(&change);
        } else {
            tmail_app_error(app, STR("That change is no longer kept"));
        }
        break;
    }
    }
}

static void on_picker_key(struct tmail_app *app, struct tui_key_event key) {
    struct tmail_picker *p = app->picker;
    size_t last = p->items.len > 0 ? p->items.len - 1 : 0;
    enum tui_key k = key.code.key;
    if (k == tui_key_esc || is_char(key, 'q')) {
        tmail_app_picker_close(app);
    } else if (is_char(key, 'j') || k == tui_key_down) {
        p->selected = p->selected + 1 < last ? p->selected + 1 : last;
    } else if (is_char(key, 'k') || k == tui_key_up) {
        p->selected = p->selected > 0 ? p->selected - 1 : 0;
    } else if (is_char(key, 'g') || k == tui_key_home) {
        p->selected = 0;
    } else if (is_char(key, 'G') || k == tui_key_end) {
        p->selected = last;
    } else if (p->kind == tmail_picker_not_done && is_char(key, 'd')) {
        app->picker = nullptr;
        tmail_app_not_done_open(app, p, true);
        tmail_picker_drop(p);
        ALLOC_DROP(app->a, p, 1);
    } else if (k == tui_key_enter || is_char(key, 's') || is_char(key, 'y') ||
               (is_char(key, 'S') && p->kind == tmail_picker_attachments)) {
        app->picker = nullptr; // taken: what it does may open another
        if (p->kind == tmail_picker_links || p->kind == tmail_picker_attachments) {
            tmail_app_picked(app, p, key);
        } else if (k == tui_key_enter) {
            picker_enter(app, p);
        }
        tmail_picker_drop(p);
        ALLOC_DROP(app->a, p, 1);
    }
}

// --- Questions ------------------------------------------------------------------------------------

static void on_confirm_key(struct tmail_app *app, struct tui_key_event key) {
    uint64_t now = platform_timer_ms();
    struct tmail_confirm *c = app->confirm;
    // A question that comes up on its own (an agent's) waits longer.
    bool on_its_own = c->kind == tmail_confirm_agent || (c->kind == tmail_confirm_open_link && c->asked);
    bool early = now - app->confirm_at < (on_its_own ? TMAIL_AGENT_GRACE : TMAIL_CONFIRM_GRACE);
    app->confirm = nullptr;
    bool yes = is_char(key, 'y') && !early;
    bool deleting = c->kind == tmail_confirm_delete || c->kind == tmail_confirm_delete_forever;
    str folder = buf_str(&c->folder);
    if (yes) {
        switch (c->kind) {
        case tmail_confirm_delete_forever:
            if (tmail_app_still_means(app, c->account, folder, c->uidvalidity)) {
                (void)tmail_app_delete_forever(app, c->account, folder, c->uidvalidity, c->uids.items, c->uids.len);
            }
            break;
        case tmail_confirm_delete:
            if (tmail_app_still_means(app, c->account, folder, c->uidvalidity)) {
                const struct tmail_folder *trash =
                    tmail_app_folder_for(&app->accounts.items[c->account], tmail_folder_trash);
                if (trash != nullptr) {
                    struct buf to;
                    buf_init(&to, app->a);
                    buf_put(&to, buf_str(&trash->name));
                    (void)tmail_app_move_messages(app, c->account, folder, c->uids.items, c->uids.len, buf_str(&to));
                    buf_drop(&to);
                } else {
                    tmail_app_error(app, STR("Not deleted: the account has no Trash folder now"));
                }
            }
            break;
        case tmail_confirm_agent:
            tmail_app_agent_answer(app, c->ask, true);
            break;
        case tmail_confirm_open_link:
        case tmail_confirm_open_gmail:
            tmail_app_open_link(app, buf_str(&c->url));
            break;
        case tmail_confirm_send:
            tmail_app_send_message(app, true, c->print);
            break;
        case tmail_confirm_close_composer:
            tmail_app_save_draft(app);
            break;
        case tmail_confirm_open_attachment:
            tmail_app_extract(app, c->index, buf_str(&c->name), true, true);
            break;
        }
    } else if (early) {
        app->confirm = c; // a key too soon answers nothing
        return;
    } else if (c->kind == tmail_confirm_agent) {
        // Any key but y says no, once there's been time to read it: it comes up on its own, maybe
        // while keys are being pressed.
        tmail_app_agent_answer(app, c->ask, false);
    } else if (c->kind == tmail_confirm_close_composer && is_char(key, 'n')) {
        tmail_app_composer_close(app);
        tmail_app_info(app, STR("Discarded"));
    }
    tmail_confirm_drop(c);
    ALLOC_DROP(app->a, c, 1);
    if (deleting) {
        tmail_app_ask_next_delete(app);
    }
}

void tmail_app_unsubscribe_here(struct tmail_app *app) {
    const struct tmail_app_reader *r = app->reader;
    if (r == nullptr) {
        return;
    }
    if (!r->has_parsed || !r->parsed.has_unsubscribe) {
        tmail_app_info(app, STR("This message doesn't say how to unsubscribe"));
        return;
    }
    str link = buf_str(&r->parsed.unsubscribe);
    struct tmail_draft draft;
    if (tmail_mailto_draft(link, &draft, app->a)) {
        // An address gets a message to write.
        if (draft.subject.len == 0) {
            buf_put(&draft.subject, STR("unsubscribe"));
        }
        buf_clear(&draft.body);
        buf_put(&draft.body, STR("unsubscribe\n"));
        size_t account = r->account;
        tmail_app_pending_drop(app);
        tmail_app_compose(app, account, tmail_compose_new, &draft);
        tmail_draft_drop(&draft);
        return;
    }
    struct tmail_confirm c = {.kind = tmail_confirm_open_link};
    buf_init(&c.folder, app->a);
    buf_init(&c.url, app->a);
    buf_init(&c.asked_by, app->a);
    buf_put(&c.url, link);
    tmail_app_ask(app, &c);
}

// Gmail's page with the message at hand (tmail_gmail_page), and whose it is.
static bool gmail_page_here(const struct tmail_app *app, size_t *account, struct buf *out) {
    const struct tmail_app_reader *r = app->focus == tmail_focus_reader ? app->reader : nullptr;
    const struct tmail_item *it = r == nullptr ? tmail_app_selected_item(app) : nullptr;
    if (r == nullptr && it == nullptr) {
        return false;
    }
    *account = r != nullptr ? r->account : it->account;
    const struct tmail_message *m = r != nullptr ? &r->message : &it->message;
    return *account < app->accounts.len &&
           tmail_gmail_page(&app->accounts.items[*account].account, buf_str(&m->summary.message_id), out);
}

void tmail_app_open_in_gmail(struct tmail_app *app) {
    struct tmail_confirm c = {.kind = tmail_confirm_open_gmail};
    buf_init(&c.folder, app->a);
    buf_init(&c.url, app->a);
    if (gmail_page_here(app, &c.account, &c.url)) {
        tmail_app_ask(app, &c);
        return;
    }
    tmail_confirm_drop(&c);
    tmail_app_info(app, STR("Gmail can't show it: the account isn't Google's, or the message has no id to find it by"));
}

void tmail_app_open_link(struct tmail_app *app, str url) {
    if (!tmail_usable_link(url)) {
        tmail_app_error(app, STR("tuimail opens only http, https and mailto links"));
        return;
    }
    struct tmail_draft draft;
    if (tmail_mailto_draft(url, &draft, app->a)) {
        if (app->reader != nullptr) {
            size_t account = app->reader->account;
            tmail_app_pending_drop(app);
            tmail_app_compose(app, account, tmail_compose_new, &draft);
        }
        tmail_draft_drop(&draft);
        return;
    }
    struct buf said;
    buf_init(&said, app->a);
    if (app->demo) {
        tmail_one_line(url, 80, &said);
        tmail_app_infof(app, "Would open %.*s", (int)said.len, said.ptr);
    } else {
        struct error e;
        if (platform_open_outside(url, STR(""), STR(""), &e) == status_ok) {
            tmail_link_host(url, &said);
            tmail_app_infof(app, "Opened %.*s", (int)said.len, said.ptr);
        } else {
            str why = error_text(&e);
            tmail_app_errorf(app, "Couldn't open it: %.*s", (int)why.len, why.ptr);
        }
    }
    buf_drop(&said);
}

// --- Keys -----------------------------------------------------------------------------------------

static void handle_key(struct tmail_app *app, struct tui_key_event key) {
    if (key.kind == tui_key_release) {
        return;
    }
    bool ctrl = ctrl_of(key);
    if (ctrl && is_char(key, 'c') && app->composer == nullptr && app->confirm == nullptr) {
        app->quit = true;
        return;
    }
    if (app->confirm != nullptr) {
        on_confirm_key(app, key);
        return;
    }
    if (app->prompt != nullptr) {
        on_prompt_key(app, key);
        return;
    }
    if (app->picker != nullptr) {
        on_picker_key(app, key);
        return;
    }
    if (app->has_help) {
        tmail_app_on_help_key(app, key);
        return;
    }
    if (app->palette != nullptr) {
        tmail_app_on_palette_key(app, key);
        return;
    }
    if (app->composer != nullptr) {
        // `/` is text here: Ctrl-p opens the palette.
        if (ctrl && is_char(key, 'p')) {
            tmail_app_open_palette(app);
            return;
        }
        // Ctrl-c closes it as Esc does.
        tmail_app_on_composer_key(app, ctrl && is_char(key, 'c') ? tui_key_new(tui_key_code(tui_key_esc), 0) : key);
        return;
    }
    bool g = app->pending_g;
    app->pending_g = false;
    if (g && is_char(key, 'g')) {
        go_to(app, 0);
        return;
    }
    if (!ctrl) {
        if (is_char(key, 'q') && (app->focus != tmail_focus_reader || app->wide)) {
            app->quit = true;
            return;
        }
        if (is_char(key, 'R')) {
            for (size_t i = 0; i < app->accounts.len; i++) {
                tmail_app_check(app, i, STR(""));
            }
            if (!app->demo) {
                tmail_app_info(app, STR("Checking for mail…"));
            }
            return;
        }
        if (is_char(key, 'z')) {
            tmail_app_undo_last(app);
            return;
        }
        if (is_char(key, 'Z')) {
            tmail_app_pick_change(app);
            return;
        }
        if (is_char(key, 'E')) {
            tmail_app_pick_not_done(app);
            return;
        }
        if (is_char(key, 'c')) {
            tmail_app_compose_new(app);
            return;
        }
        if (is_char(key, '/')) {
            tmail_app_open_palette(app);
            return;
        }
        if (is_char(key, '?')) {
            tmail_app_open_help(app, tmail_help_keys);
            return;
        }
        if (is_char(key, 'O')) {
            tmail_app_open_help(app, tmail_help_settings);
            return;
        }
    }
    if (key.code.key == tui_key_tab) {
        app->focus = app->focus == tmail_focus_sidebar                          ? tmail_focus_list
                     : app->focus == tmail_focus_list && app->reader != nullptr ? tmail_focus_reader
                                                                                : tmail_focus_sidebar;
        return;
    }
    if (key.code.key == tui_key_back_tab) {
        app->focus = app->focus == tmail_focus_sidebar && app->reader != nullptr ? tmail_focus_reader
                     : app->focus == tmail_focus_list                            ? tmail_focus_sidebar
                                                                                 : tmail_focus_list;
        return;
    }
    switch (app->focus) {
    case tmail_focus_sidebar:
        on_sidebar_key(app, key);
        break;
    case tmail_focus_list:
        on_list_key(app, key);
        break;
    case tmail_focus_reader:
        on_reader_key(app, key);
        break;
    }
}

void tmail_app_on_key(struct tmail_app *app, struct tui_key_event key) {
    handle_key(app, key);
    int64_t id = 0;
    (void)tmail_app_keep_change(app, &id);
}

void tmail_app_run_command(struct tmail_app *app, str name) {
    const struct tmail_command *command = tmail_command_find(name);
    if (command == nullptr) {
        return;
    }
    str why = tmail_command_unavailable(app, command);
    if (why.len > 0) {
        tmail_app_errorf(app, "“%.*s” can't run now: %.*s", (int)command->name.len, command->name.ptr, (int)why.len,
                         why.ptr);
        return;
    }
    switch (command->run) {
    case tmail_command_search:
        tmail_app_prompt_close(app);
        app->prompt = tmail_app_prompt_new(app, tmail_prompt_search, 0, app->has_search ? buf_str(&app->search) : STR(""));
        break;
    case tmail_command_palette:
        tmail_app_open_palette(app);
        break;
    case tmail_command_keys:
        for (size_t i = 0; i < command->n; i++) {
            handle_key(app, command->presses[i]);
        }
        break;
    case tmail_command_info:
        tmail_app_show_info(app);
        break;
    case tmail_command_search_archive:
        tmail_app_prompt_close(app);
        app->prompt = tmail_app_prompt_new(app, tmail_prompt_archive_search, 0, STR(""));
        break;
    }
}

static void on_paste(struct tmail_app *app, str pasted) {
    if (app->confirm != nullptr) {
        tmail_app_info(app, STR("Answer the question first: y, or any other key"));
        return;
    }
    // Keys read together are a paste: what's typed into the palette fast comes this way too.
    if (app->palette != nullptr) {
        struct buf line;
        buf_init(&line, app->a);
        tmail_one_line(pasted, TMAIL_MAX_PROMPT, &line);
        str rest = buf_str(&line);
        size_t at = 0;
        while (at < rest.len && app->palette != nullptr) {
            uint32_t ch = utf8_next(rest, &at);
            tmail_app_on_palette_key(app, tui_key_new(tui_char(ch), 0));
        }
        buf_drop(&line);
        return;
    }
    pasted = utf8_prefix(pasted, (size_t)4 << 20);
    struct tmail_prompt *p = app->prompt;
    if (p == nullptr) {
        tmail_app_composer_paste(app, pasted);
        return;
    }
    struct buf text;
    buf_init(&text, app->a);
    tmail_prompt_text(p, &text);
    size_t have = keys_chars_in(buf_str(&text));
    size_t room = TMAIL_MAX_PROMPT > have ? TMAIL_MAX_PROMPT - have : 0;
    buf_clear(&text);
    tmail_one_line(pasted, room, &text);
    (void)tui_textarea_insert_str(&p->input, buf_str(&text));
    for (size_t b = 0; b < text.len; b++) {
        ((volatile char *)text.ptr)[b] = 0;
    }
    buf_drop(&text);
}

static void on_terminal(struct tmail_app *app, const struct tui_event *e) {
    if (e->kind == tui_event_key) {
        tmail_app_on_key(app, e->key);
    } else if (e->kind == tui_event_paste) {
        on_paste(app, buf_str(&e->paste));
    } else if (e->kind == tui_event_focus_gained) {
        // The terminal says whether it shows tuimail (release.c).
        app->release.shown = true;
    } else if (e->kind == tui_event_focus_lost) {
        app->release.shown = false;
    }
}

static bool typed(struct tui_key_event key) {
    return key.code.key == tui_key_char && (key.modifiers & (TUI_KEY_CONTROL | TUI_KEY_ALT)) == 0;
}

// Whether text goes somewhere now: a question, a picker or the help over it takes the keys itself.
static bool is_writing(const struct tmail_app *app) {
    return app->confirm == nullptr && app->picker == nullptr && !app->has_help &&
           (app->prompt != nullptr || app->composer != nullptr ||
            (app->palette != nullptr && app->palette->kind == tmail_palette_open));
}

static bool in_body(const struct tmail_app *app) {
    return app->composer != nullptr && app->composer->field == tmail_field_body && app->prompt == nullptr;
}

// A key that mends what's being written: done in its place among keys read together, unless it would do another
// thing where the letter is (take off a file, take another account).
static bool mends_text(const struct tmail_app *app, struct tui_key_event key) {
    if ((key.modifiers & (TUI_KEY_CONTROL | TUI_KEY_ALT)) != 0 || !is_writing(app)) {
        return false;
    }
    if (app->prompt == nullptr && app->palette == nullptr && app->composer != nullptr &&
        (app->composer->field == tmail_field_from || app->composer->field == tmail_field_files)) {
        return false;
    }
    enum tui_key k = key.code.key;
    return k == tui_key_backspace || k == tui_key_delete || k == tui_key_left || k == tui_key_right || k == tui_key_up ||
           k == tui_key_down || k == tui_key_home || k == tui_key_end;
}

// A Tab in one of a letter's one-line fields: on to the next, or the address offered.
static bool goes_on(const struct tmail_app *app, struct tui_key_event key) {
    return key.code.key == tui_key_tab && is_writing(app) && app->composer != nullptr && app->prompt == nullptr &&
           app->palette == nullptr && app->composer->field != tmail_field_body;
}

// The text so far, written as a paste.
static void write_pasted(struct tmail_app *app, struct tui_event *paste) {
    if (paste->paste.len > 0) {
        app->types = true;
        on_terminal(app, paste);
        app->types = false;
        buf_clear(&paste->paste);
    }
}

static void on_events(struct tmail_app *app, struct tui_event *events, size_t n) {
    // Nothing is read yet, nor where he was: only quitting means anything.
    for (size_t i = 0; app->away && i < n; i++) {
        const struct tui_key_event *k = &events[i].key;
        if (events[i].kind != tui_event_key || k->kind == tui_key_release) {
            continue;
        }
        app->quit = app->quit || is_char(*k, 'q') || (is_char(*k, 'c') && ctrl_of(*k));
    }
    if (app->away) {
        return;
    }
    size_t presses = 0;
    bool repeated = true;
    const struct tui_key_event *first = nullptr;
    const struct tui_key_event *last = nullptr;
    bool before_typed = true; // every press before the last is typed, or mends what is
    for (size_t i = 0; i < n; i++) {
        if (events[i].kind != tui_event_key || events[i].key.kind == tui_key_release) {
            continue;
        }
        const struct tui_key_event *k = &events[i].key;
        if (first == nullptr) {
            first = k;
        } else if (!same_code(k->code, last->code)) {
            repeated = false;
        }
        if (last != nullptr && !typed(*last) && !mends_text(app, *last) && !goes_on(app, *last)) {
            before_typed = false;
        }
        last = k;
        presses++;
    }
    app->ask_send = presses >= 2; // a paste may send so: only after a yes, whatever the setting says
    if (presses < 2 || repeated) {
        for (size_t i = 0; i < n; i++) {
            on_terminal(app, &events[i]);
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (events[i].kind != tui_event_key) {
            on_terminal(app, &events[i]);
        }
    }
    if (!is_writing(app)) {
        if (presses >= TMAIL_PASTED_KEYS) {
            tmail_app_info(app, STR("Pasted text goes where you write: press c, / or Tab first"));
            return;
        }
        for (size_t i = 0; i < n; i++) {
            if (events[i].kind == tui_event_key && events[i].key.kind != tui_key_release) {
                tmail_app_on_key(app, events[i].key);
            }
        }
        return;
    }
    bool submit = false;
    // A command is done only as the last key: anywhere else it may be a paste's.
    struct tui_key_event final = *last;
    bool chord = (final.modifiers & (TUI_KEY_CONTROL | TUI_KEY_ALT)) != 0 && final.code.key != tui_key_enter;
    bool command = chord || final.code.key == tui_key_esc || final.code.key == tui_key_back_tab;
    struct tui_event paste = {.kind = tui_event_paste};
    buf_init(&paste.paste, app->a);
    for (size_t i = 0; i < n; i++) {
        const struct tui_key_event *k = &events[i].key;
        if (events[i].kind != tui_event_key || k->kind == tui_key_release || (command && k == last)) {
            continue;
        }
        if (typed(*k)) {
            put_utf8(&paste.paste, k->code.ch);
        } else if (k->code.key == tui_key_enter && in_body(app)) {
            buf_put_byte(&paste.paste, '\n');
        } else if (goes_on(app, *k)) {
            write_pasted(app, &paste);
            tmail_app_on_key(app, *k);
        } else if (k->code.key == tui_key_enter || k->code.key == tui_key_tab) {
            submit = k == last && k->code.key == tui_key_enter && before_typed;
            buf_put_byte(&paste.paste, ' ');
        } else if (mends_text(app, *k)) {
            write_pasted(app, &paste);
            tmail_app_on_key(app, *k);
        }
    }
    write_pasted(app, &paste);
    tui_event_drop(&paste);
    if (submit) {
        tmail_app_on_key(app, final);
    } else if (command && is_writing(app)) {
        tmail_app_on_key(app, final);
    }
}

void tmail_app_on_terminal_events(struct tmail_app *app, struct tui_event *events, size_t n) {
    on_events(app, events, n);
    app->ask_send = false;
}
