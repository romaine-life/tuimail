// The command palette's list (palette.rs's COMMANDS): the one list of what tuimail's keys do. The
// `?` list is made from it (ui.c), and the palette's menu will be. A command runs by pressing its keys
// where you are, so a key and its command can't do different things.
#include "app.h"

#define CMD_KEY(c) {.code = {.key = tui_key_char, .ch = (c)}}
#define CMD_CTRL(c) {.code = {.key = tui_key_char, .ch = (c)}, .modifiers = TUI_KEY_CONTROL}

// Every command, in the order the `?` list shows them.
const struct tmail_command tmail_commands[] = {
    {.group = STR("mail"), .name = STR("search"), .keys = STR(""), .what = STR("search here and the server's folder; tag:work searches a tag"), .at = tmail_where_main, .run = tmail_command_search},
    {.group = STR("mail"), .name = STR("search the archive"), .keys = STR(""), .what = STR("every message the session keeps, deleted ones too; \"a phrase\", OR, subject:word"), .at = tmail_where_main, .run = tmail_command_search_archive},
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
    {.group = STR("reading"), .name = STR("next message"), .keys = STR("J  n"), .what = STR("the next message in the list"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('J')}, .n = 1},
    {.group = STR("reading"), .name = STR("previous message"), .keys = STR("K  p"), .what = STR("the previous message in the list"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('K')}, .n = 1},
    {.group = STR("reading"), .name = STR("links"), .keys = STR("o"), .what = STR("the message's links: open, or y copy"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('o')}, .n = 1},
    {.group = STR("reading"), .name = STR("attachments"), .keys = STR("A  w"), .what = STR("its files: open, or s save"), .at = tmail_where_reader, .run = tmail_command_keys, .presses = {CMD_KEY('A')}, .n = 1},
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
