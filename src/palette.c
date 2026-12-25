// The command palette (palette.rs): `/` (`Ctrl-p` while writing) opens fzt's search over every
// command tuimail has, and runs the one picked. tmail_commands is the one list of what tuimail's keys
// do: the palette's menu and the `?` list (ui.c) are both made from it. A command runs by pressing its
// keys where you are (tmail_app_run_command), so a key and its command can't do different things;
// where those keys would do something else or nothing, the command says why it can't run instead.
#include "app.h"

#include "decl.h"

#include <time.h>

#define CMD_KEY(c) {.code = {.key = tui_key_char, .ch = (c)}}
#define CMD_CTRL(c) {.code = {.key = tui_key_char, .ch = (c)}, .modifiers = TUI_KEY_CONTROL}

// Every command, in the order the `?` list shows them.
const struct tmail_command tmail_commands[] = {
    {.group = STR("mail"), .name = STR("search"), .keys = STR(""), .what = STR("search here and the server's folder; tag:work searches a tag"), .at = tmail_where_main, .run = tmail_command_search},
    {.group = STR("mail"), .name = STR("search the archive"), .keys = STR(""), .what = STR("every message kept for good, deleted ones too, but bulk mail; word* for a word's start"), .at = tmail_where_main, .run = tmail_command_search_archive},
    {.group = STR("mail"), .name = STR("write a message"), .keys = STR("c"), .what = STR("write a new message"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('c')}, .n = 1},
    {.group = STR("mail"), .name = STR("reply"), .keys = STR("r"), .what = STR("reply to the sender"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('r')}, .n = 1},
    {.group = STR("mail"), .name = STR("reply to all"), .keys = STR("a"), .what = STR("reply to everyone on the message"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('a')}, .n = 1},
    {.group = STR("mail"), .name = STR("forward"), .keys = STR("f"), .what = STR("forward the message"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('f')}, .n = 1},
    {.group = STR("mail"), .name = STR("delete"), .keys = STR("d"), .what = STR("to Trash; in Trash, for good"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('d')}, .n = 1},
    {.group = STR("mail"), .name = STR("archive"), .keys = STR("e"), .what = STR("move to Archive"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('e')}, .n = 1},
    {.group = STR("mail"), .name = STR("junk"), .keys = STR("!"), .what = STR("move to Junk"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('!')}, .n = 1},
    {.group = STR("mail"), .name = STR("move to a folder"), .keys = STR("m"), .what = STR("pick the folder to move to"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('m')}, .n = 1},
    {.group = STR("mail"), .name = STR("tag"), .keys = STR("t"), .what = STR("put a tag on or take it off"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('t')}, .n = 1},
    {.group = STR("mail"), .name = STR("star"), .keys = STR("s"), .what = STR("star or unstar"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('s')}, .n = 1},
    {.group = STR("mail"), .name = STR("read or unread"), .keys = STR("u"), .what = STR("mark read or unread"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('u')}, .n = 1},
    {.group = STR("mail"), .name = STR("mark"), .keys = STR("Space"), .what = STR("mark a message; actions take the marked"), .at = tmail_where_list, .run = tmail_command_keys, .presses = {CMD_KEY(' ')}, .n = 1},
    {.group = STR("mail"), .name = STR("mark all"), .keys = STR("*"), .what = STR("mark every message, or none"), .at = tmail_where_list, .run = tmail_command_keys, .presses = {CMD_KEY('*')}, .n = 1},
    {.group = STR("mail"), .name = STR("undo"), .keys = STR("z"), .what = STR("undo the last change"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('z')}, .n = 1},
    {.group = STR("mail"), .name = STR("changes"), .keys = STR("Z"), .what = STR("the changes made, to undo one"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('Z')}, .n = 1},
    {.group = STR("mail"), .name = STR("check for mail"), .keys = STR("R"), .what = STR("check every account now"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('R')}, .n = 1},
    {.group = STR("mail"), .name = STR("not done"), .keys = STR("E"), .what = STR("what waits to be sent, and what a server refused"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('E')}, .n = 1},
    {.group = STR("reading"), .name = STR("next message"), .keys = STR("J  n"), .what = STR("the next message in the list"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('J')}, .n = 1},
    {.group = STR("reading"), .name = STR("previous message"), .keys = STR("K  p"), .what = STR("the previous message in the list"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('K')}, .n = 1},
    {.group = STR("reading"), .name = STR("links"), .keys = STR("o"), .what = STR("the message's links: open, or y copy"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('o')}, .n = 1},
    {.group = STR("reading"), .name = STR("attachments"), .keys = STR("A  w"), .what = STR("its files: open, s save, or S save all"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('A')}, .n = 1},
    {.group = STR("reading"), .name = STR("open in Gmail"), .keys = STR("B"), .what = STR("see it in the browser: its pictures, yes or no to an invitation"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {CMD_KEY('B')}, .n = 1},
    {.group = STR("reading"), .name = STR("html or text"), .keys = STR("H"), .what = STR("show its HTML or its plain text"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('H')}, .n = 1},
    {.group = STR("reading"), .name = STR("unsubscribe"), .keys = STR("U"), .what = STR("unsubscribe from the mailing list"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('U')}, .n = 1},
    {.group = STR("moving around"), .name = STR("down"), .keys = STR("j  ↓"), .what = STR("the next row; a line down in a message"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_down}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("up"), .keys = STR("k  ↑"), .what = STR("the row above; a line up in a message"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_up}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("open"), .keys = STR("Enter  l  →"), .what = STR("open the folder, account or message"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_enter}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("back"), .keys = STR("Esc  h  ←"), .what = STR("end the search, unmark, or go back"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_esc}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("next pane"), .keys = STR("Tab"), .what = STR("folders → messages → message"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_tab}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("previous pane"), .keys = STR("Shift-Tab"), .what = STR("message → messages → folders"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_back_tab}, .modifiers = TUI_KEY_SHIFT}}, .n = 1},
    {.group = STR("moving around"), .name = STR("first"), .keys = STR("gg  Home"), .what = STR("the first row, or the message's top"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {CMD_KEY('g'), CMD_KEY('g')}, .n = 2},
    {.group = STR("moving around"), .name = STR("last"), .keys = STR("G  End"), .what = STR("the last row, or the message's end"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {CMD_KEY('G')}, .n = 1},
    {.group = STR("moving around"), .name = STR("half a page down"), .keys = STR("Ctrl-d"), .what = STR("half a page down"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {CMD_CTRL('d')}, .n = 1},
    {.group = STR("moving around"), .name = STR("half a page up"), .keys = STR("Ctrl-u"), .what = STR("half a page up"), .at = tmail_where_pane, .run = tmail_command_keys, .presses = {CMD_CTRL('u')}, .n = 1},
    {.group = STR("moving around"), .name = STR("page down"), .keys = STR("PgDn  Space"), .what = STR("a page down (Space: reading)"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_page_down}, .modifiers = 0}}, .n = 1},
    {.group = STR("moving around"), .name = STR("page up"), .keys = STR("PgUp  b"), .what = STR("a page up (b: reading)"), .at = tmail_where_message, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_page_up}, .modifiers = 0}}, .n = 1},
    {.group = STR("writing"), .name = STR("send"), .keys = STR("Ctrl-s"), .what = STR("send the message"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {CMD_CTRL('s')}, .n = 1},
    {.group = STR("writing"), .name = STR("save draft"), .keys = STR("Ctrl-d"), .what = STR("save in Drafts and close"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {CMD_CTRL('d')}, .n = 1},
    {.group = STR("writing"), .name = STR("attach a file"), .keys = STR("Ctrl-o"), .what = STR("attach a file; or drop it on the window"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {CMD_CTRL('o')}, .n = 1},
    {.group = STR("writing"), .name = STR("next field"), .keys = STR("Tab  ↓"), .what = STR("the next field; Tab takes a suggestion"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_tab}, .modifiers = 0}}, .n = 1},
    {.group = STR("writing"), .name = STR("previous field"), .keys = STR("Shift-Tab  ↑"), .what = STR("the field above"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_back_tab}, .modifiers = TUI_KEY_SHIFT}}, .n = 1},
    {.group = STR("writing"), .name = STR("next account"), .keys = STR("→ on From"), .what = STR("send from the next account"), .at = tmail_where_from, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_right}, .modifiers = 0}}, .n = 1},
    {.group = STR("writing"), .name = STR("previous account"), .keys = STR("← on From"), .what = STR("send from the account before"), .at = tmail_where_from, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_left}, .modifiers = 0}}, .n = 1},
    {.group = STR("writing"), .name = STR("take a file off"), .keys = STR("x on Files"), .what = STR("take the file picked off"), .at = tmail_where_files, .run = tmail_command_keys, .presses = {CMD_KEY('x')}, .n = 1},
    {.group = STR("writing"), .name = STR("close"), .keys = STR("Esc"), .what = STR("close; asks to save what's written"), .at = tmail_where_writing, .run = tmail_command_keys, .presses = {{.code = {.key = tui_key_esc}, .modifiers = 0}}, .n = 1},
    {.group = STR("accounts"), .name = STR("sign in"), .keys = STR("P"), .what = STR("sign the account in again, in the browser"), .at = tmail_where_account_or_folder, .run = tmail_command_keys, .presses = {CMD_KEY('P')}, .n = 1},
    {.group = STR("tuimail"), .name = STR("commands"), .keys = STR("/  Ctrl-p"), .what = STR("this: every command (Ctrl-p while writing)"), .at = tmail_where_anywhere, .run = tmail_command_palette},
    {.group = STR("tuimail"), .name = STR("keys"), .keys = STR("?"), .what = STR("every key"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('?')}, .n = 1},
    {.group = STR("tuimail"), .name = STR("settings"), .keys = STR("O"), .what = STR("settings and themes"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_KEY('O')}, .n = 1},
    {.group = STR("tuimail"), .name = STR("info"), .keys = STR(""), .what = STR("this build's repo, version and age, and where it runs"), .at = tmail_where_anywhere, .run = tmail_command_info},
    {.group = STR("tuimail"), .name = STR("quit"), .keys = STR("q  Ctrl-c"), .what = STR("quit tuimail"), .at = tmail_where_main, .run = tmail_command_keys, .presses = {CMD_CTRL('c')}, .n = 1},
};

const size_t tmail_commands_len = sizeof tmail_commands / sizeof tmail_commands[0];

const struct tmail_command *tmail_command_find(str name) {
    for (size_t i = 0; i < tmail_commands_len; i++) {
        if (str_eq(tmail_commands[i].name, name)) {
            return &tmail_commands[i];
        }
    }
    return nullptr;
}

// The kind of the sidebar's row under the cursor, when the sidebar has the keys and there's one.
static bool sidebar_row(const struct tmail_app *app, enum tmail_row_kind *kind) {
    if (app->focus != tmail_focus_sidebar) {
        return false;
    }
    struct tmail_rows rows = {0};
    tmail_app_sidebar_rows(app, &rows);
    bool found = app->sidebar_selected < rows.len;
    if (found) {
        *kind = rows.items[app->sidebar_selected].kind;
    }
    tmail_rows_drop(&rows);
    return found;
}

str tmail_command_unavailable(const struct tmail_app *app, const struct tmail_command *command) {
    const struct tmail_composer *writing = app->composer;
    enum tmail_where at = command->at;
    if (at == tmail_where_anywhere) {
        return STR("");
    }
    if (at == tmail_where_writing || at == tmail_where_from || at == tmail_where_files) {
        if (writing == nullptr) {
            return STR("only while writing a message");
        }
        if (at == tmail_where_from && writing->field != tmail_field_from) {
            return STR("go to the From line first");
        }
        if (at == tmail_where_files && (writing->field != tmail_field_files || writing->files.len == 0)) {
            return STR("go to a file on the Files line first");
        }
        return STR("");
    }
    if (writing != nullptr) {
        return STR("close the message you're writing first");
    }
    enum tmail_row_kind row = tmail_row_all_inboxes;
    if (at == tmail_where_message) {
        if (app->focus == tmail_focus_sidebar) {
            return STR("go to the messages first");
        }
        return app->items.len == 0 ? STR("there's no message here") : STR("");
    }
    if (at == tmail_where_list) {
        return app->focus != tmail_focus_list ? STR("go to the messages first") : STR("");
    }
    if (at == tmail_where_reader) {
        return app->focus != tmail_focus_reader || app->reader == nullptr ? STR("open a message first") : STR("");
    }
    if (at == tmail_where_account) {
        return sidebar_row(app, &row) && row == tmail_row_account ? STR("")
                                                                   : STR("pick an account in the sidebar first");
    }
    if (at == tmail_where_account_or_folder) {
        return sidebar_row(app, &row) && (row == tmail_row_account || row == tmail_row_folder)
                   ? STR("")
                   : STR("pick an account in the sidebar first");
    }
    // main and pane: anywhere but the composer.
    return STR("");
}

// One command's entry in the menu: its name, its keys and what it does, and why it can't run now.
static void menu_entry(struct decl_json_writer *w, const struct tmail_command *command, str why) {
    decl_json_object_begin(w);
    decl_json_key(w, STR("name"));
    decl_json_string(w, command->name);
    struct buf description;
    buf_init(&description, alloc_heap());
    if (command->keys.len > 0) {
        buf_put(&description, command->keys);
        buf_put(&description, STR("  ·  "));
    }
    buf_put(&description, command->what);
    if (why.len > 0) {
        buf_put(&description, STR(" (not now: "));
        buf_put(&description, why);
        buf_put_byte(&description, ')');
    }
    decl_json_key(w, STR("description"));
    decl_json_string(w, buf_str(&description));
    buf_drop(&description);
    decl_json_key(w, STR("action"));
    decl_json_string(w, command->name);
    decl_json_object_end(w);
}

// The groups, in the order the list first names them.
enum : size_t { MENU_GROUPS = 8 };

void tmail_palette_menu(const struct tmail_app *app, struct buf *out) {
    str groups[MENU_GROUPS];
    bool can[MENU_GROUPS] = {0};
    size_t n = 0;
    for (size_t i = 0; i < tmail_commands_len; i++) {
        const struct tmail_command *command = &tmail_commands[i];
        if (command->run == tmail_command_palette || command->run == tmail_command_info) {
            continue;
        }
        size_t at = 0;
        while (at < n && !str_eq(groups[at], command->group)) {
            at++;
        }
        if (at == n && n < MENU_GROUPS) {
            groups[n++] = command->group;
        }
        if (at < n && tmail_command_unavailable(app, command).len == 0) {
            can[at] = true;
        }
    }
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_array_begin(&w);
    // The groups with something to run come first; in each, what can run comes first.
    for (int pass = 0; pass < 2; pass++) {
        for (size_t g = 0; g < n; g++) {
            if (can[g] != (pass == 0)) {
                continue;
            }
            decl_json_object_begin(&w);
            decl_json_key(&w, STR("name"));
            decl_json_string(&w, groups[g]);
            decl_json_key(&w, STR("description"));
            decl_json_string(&w, STR(""));
            decl_json_key(&w, STR("children"));
            decl_json_array_begin(&w);
            for (int runs = 0; runs < 2; runs++) {
                for (size_t i = 0; i < tmail_commands_len; i++) {
                    const struct tmail_command *command = &tmail_commands[i];
                    if (command->run == tmail_command_palette || command->run == tmail_command_info ||
                        !str_eq(command->group, groups[g])) {
                        continue;
                    }
                    str why = tmail_command_unavailable(app, command);
                    if ((why.len == 0) == (runs == 0)) {
                        menu_entry(&w, command, why);
                    }
                }
            }
            decl_json_array_end(&w);
            decl_json_object_end(&w);
        }
    }
    decl_json_array_end(&w);
}

// The keys fzt takes by name.
static const struct {
    enum tui_key key;
    const char *name;
} fzt_named[] = {
    {tui_key_enter, "enter"},         {tui_key_esc, "esc"},     {tui_key_up, "up"},
    {tui_key_down, "down"},           {tui_key_left, "left"},   {tui_key_right, "right"},
    {tui_key_tab, "tab"},             {tui_key_back_tab, "backtab"}, {tui_key_backspace, "backspace"},
    {tui_key_delete, "delete"},       {tui_key_home, "home"},   {tui_key_end, "end"},
    {tui_key_page_up, "pgup"},        {tui_key_page_down, "pgdn"},
};

bool tmail_fzt_key(struct tui_key_event key, struct fzt_key_event *out) {
    *out = (struct fzt_key_event){.shift = (key.modifiers & TUI_KEY_SHIFT) != 0};
    if ((key.modifiers & TUI_KEY_CONTROL) != 0) {
        // Ctrl-c, as Esc, closes it; fzt takes no other Ctrl key.
        if (key.code.key != tui_key_char || key.code.ch != 'c') {
            return false;
        }
        fzt_set(&out->key, STR("esc"));
        return true;
    }
    if (key.code.key == tui_key_char) {
        fzt_set(&out->key, STR("char"));
        fzt_add_rune(&out->ch, key.code.ch);
        return true;
    }
    for (size_t i = 0; i < sizeof fzt_named / sizeof fzt_named[0]; i++) {
        if (fzt_named[i].key == key.code.key) {
            fzt_set(&out->key, str_from(fzt_named[i].name));
            return true;
        }
    }
    return false;
}

void tmail_fzt_key_drop(struct fzt_key_event *k) {
    fzt_text_drop(&k->key);
    fzt_text_drop(&k->ch);
}

void tmail_app_palette_close(struct tmail_app *app) {
    struct tmail_palette *p = app->palette;
    if (p == nullptr) {
        return;
    }
    if (p->kind == tmail_palette_open) {
        fzt_host_frame_drop(&p->frame);
        fzt_host_drop(&p->host);
    }
    if (p->kind == tmail_palette_info) {
        buildinfo_lines_drop(&p->info);
    }
    buf_drop(&p->why);
    ALLOC_DROP(app->a, p, 1);
    app->palette = nullptr;
}

// fzt refused the menu or a key: the palette says why, and the log what was being done.
static void palette_failed(struct tmail_app *app, str op, const struct error *err) {
    tmail_log_failed(op, TMAIL_NO_ACCOUNT, tmail_class_word(tmail_class_palette, STR("refused")));
    tmail_app_palette_close(app);
    struct tmail_palette *p = ALLOC_ZEROED(app->a, struct tmail_palette, 1);
    p->kind = tmail_palette_failed;
    buf_init(&p->why, app->a);
    buf_format(&p->why, "fzt: %s", err->text);
    app->palette = p;
}

void tmail_app_open_palette(struct tmail_app *app) {
    tmail_app_palette_close(app);
    struct buf menu;
    buf_init(&menu, app->a);
    tmail_palette_menu(app, &menu);
    struct fzt_host_options options = {.width = app->palette_width, .height = app->palette_height};
    fzt_set(&options.title, STR("tuimail"));
    fzt_set(&options.frontend, STR("tuimail"));
    // Info isn't in the menu: it's in fzt's `:` folder, with fzt's own (palette.rs's host_commands).
    for (size_t i = 0; i < tmail_commands_len; i++) {
        const struct tmail_command *command = &tmail_commands[i];
        if (command->run == tmail_command_info) {
            struct fzt_host_command *own = FZT_PUSH(&options.commands);
            *own = (struct fzt_host_command){0};
            fzt_set(&own->name, command->name);
            fzt_set(&own->description, command->what);
            fzt_set(&own->action, command->name);
        }
    }
    struct tmail_palette *p = ALLOC_ZEROED(app->a, struct tmail_palette, 1);
    p->kind = tmail_palette_open;
    buf_init(&p->why, app->a);
    p->width = app->palette_width;
    p->height = app->palette_height;
    struct error err;
    if (fzt_host_open(&p->host, buf_str(&menu), &options, tmail_version(), &p->frame, &err) != status_ok) {
        fzt_host_frame_drop(&p->frame);
        buf_drop(&p->why);
        ALLOC_DROP(app->a, p, 1);
        palette_failed(app, STR("opening the command palette"), &err);
    } else {
        app->palette = p;
    }
    fzt_host_options_drop(&options);
    buf_drop(&menu);
}

void tmail_app_show_info(struct tmail_app *app) {
    tmail_app_palette_close(app);
    struct tmail_palette *p = ALLOC_ZEROED(app->a, struct tmail_palette, 1);
    p->kind = tmail_palette_info;
    buf_init(&p->why, app->a);
    struct timespec now = {0};
    (void)timespec_get(&now, TIME_UTC);
    buildinfo_read(STR("ix/tuimail"), now, app->a, &p->info);
    app->palette = p;
}

void tmail_app_on_palette_key(struct tmail_app *app, struct tui_key_event key) {
    struct tmail_palette *p = app->palette;
    if (p->kind != tmail_palette_open) {
        // It says why fzt refused, or shows the info: any key closes it.
        tmail_app_palette_close(app);
        return;
    }
    struct fzt_key_event press;
    if (!tmail_fzt_key(key, &press)) {
        return;
    }
    struct error err;
    enum status s = fzt_host_key(&p->host, &press, &p->frame, &err);
    tmail_fzt_key_drop(&press);
    if (s != status_ok) {
        palette_failed(app, STR("using the command palette"), &err);
        return;
    }
    if (!p->frame.has_result) {
        return;
    }
    // `select` is a menu entry; `command` one from fzt's `:` folder: fzt's own (version, whoami)
    // answer nothing here, so only ours come.
    struct buf action;
    buf_init(&action, app->a);
    str kind = fzt_str(&p->frame.result.kind);
    bool run = str_eq(kind, STR("select")) || str_eq(kind, STR("command"));
    buf_put(&action, fzt_str(&p->frame.result.action));
    tmail_app_palette_close(app);
    if (run) {
        tmail_app_run_command(app, buf_str(&action));
    }
    buf_drop(&action);
}

void tmail_app_palette_resize(struct tmail_app *app) {
    struct tmail_palette *p = app->palette;
    if (p == nullptr || p->kind != tmail_palette_open ||
        (p->width == app->palette_width && p->height == app->palette_height)) {
        return;
    }
    p->width = app->palette_width;
    p->height = app->palette_height;
    fzt_host_resize(&p->host, p->width, p->height, &p->frame);
}
