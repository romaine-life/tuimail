// The app (app.rs): the accounts, what the list, the reader and the sidebar show, and what keys do to them.
// Everything here runs on the UI's thread; what is told by tuimail's database and the layouts made in the
// background reach it as events on its queue (tmail_app_events), never by touching it. It asks no mail server: what
// it shows is the database's, and what he does is put there, for the one PC that fetches for the house to make on
// the servers (asked.c, fetch.h).
//
// Chunk 10a (ORD-362): the state, the list, the reader, the sidebar, flags,
// tags, moves and undo; 10b, the drawing (ui.c, ui_panes.c); 11a, answering AI agents' reads
// (app_agents.c). The composer, help, the rest of the agents' calls, signing in, links and
// attachments, notifications and the ? popup with its settings tab come in the rest of chunk 11.
// The setup form isn't ported yet.
#ifndef TMAIL_APP_H
#define TMAIL_APP_H

#include "buildinfo.h"
#include "fzt.h"
#include "language.h"
#include "tmail.h"
#include "tui_event.h"
#include "tui_textarea.h"
#include "tui_widgets.h"

#include "platform/thread.h"

// The longest prompt line.
#define TMAIL_MAX_PROMPT 4096
// Keys this close together are a paste from a terminal that doesn't bracket pastes.
#define TMAIL_PASTED_KEYS 3
// The most messages a list holds.
#define TMAIL_MAX_LISTED 20'000
// A message shown beside the list is marked read after this long (ms).
#define TMAIL_PREVIEW_READ_AFTER 1500u
// The message under the cursor shows beside the list once it rests this long (ms).
#define TMAIL_PREVIEW_AFTER 250u
// Older mail is asked for this close to the list's end.
#define TMAIL_NEAR_END 30
// How long the status line shows a note, and an error (ms).
#define TMAIL_STATUS_FOR 6000u
#define TMAIL_ERROR_FOR 12'000u
// A question takes no answer this soon after it opens (ms): a key meant for what was there.
#define TMAIL_CONFIRM_GRACE 300u
// An agent's question comes up on its own, maybe while keys are being pressed: it waits longer (ms).
#define TMAIL_AGENT_GRACE 1500u

// A message in a list: its account, folder and UID (the Rust's (usize, String, u32)).
struct tmail_key {
    size_t account;
    struct buf folder;
    uint32_t uid;
};
struct tmail_keys {
    struct allocator *a;
    struct tmail_key *items;
    size_t len;
    size_t cap;
};
void tmail_keys_drop(struct tmail_keys *list);
bool tmail_keys_has(const struct tmail_keys *list, size_t account, str folder, uint32_t uid);
// Adds a copy, unless it's there.
void tmail_keys_add(struct tmail_keys *list, size_t account, str folder, uint32_t uid, struct allocator *a);
// Takes it out; false when it wasn't there.
bool tmail_keys_take(struct tmail_keys *list, size_t account, str folder, uint32_t uid);
void tmail_keys_clear(struct tmail_keys *list);

// Messages and when something was done to them (the Rust's HashMap<key, Instant>).
struct tmail_key_at {
    struct tmail_key key;
    uint64_t at; // platform_timer_ms
};
struct tmail_keys_at {
    struct allocator *a;
    struct tmail_key_at *items;
    size_t len;
    size_t cap;
};
void tmail_keys_at_drop(struct tmail_keys_at *list);
// When it was, if it's there.
bool tmail_keys_at_find(const struct tmail_keys_at *list, size_t account, str folder, uint32_t uid, uint64_t *at);
void tmail_keys_at_put(struct tmail_keys_at *list, size_t account, str folder, uint32_t uid, uint64_t at,
                       struct allocator *a);

enum tmail_focus : uint8_t {
    tmail_focus_sidebar,
    tmail_focus_list,
    tmail_focus_reader,
};

// What the list shows: a folder, or every account's inbox together.
struct tmail_app_place {
    bool all_inboxes;
    size_t account;
    struct buf folder;
};

enum tmail_row_kind : uint8_t {
    tmail_row_all_inboxes,
    tmail_row_account,
    tmail_row_folder, // account's folder (its index in the account's folders), nested depth deep
    tmail_row_add,
};
struct tmail_row {
    enum tmail_row_kind kind;
    size_t account;
    size_t folder;
    size_t depth;
};
struct tmail_rows {
    struct allocator *a;
    struct tmail_row *items;
    size_t len;
    size_t cap;
};

// A message in the list, its account, and its place in its conversation (threads on).
struct tmail_item {
    size_t account;
    struct tmail_message message;
    struct buf tree; // the lines before it: ├─, └─ … (tmail_placed's)
    bool same_subject;
};
struct tmail_items {
    struct allocator *a;
    struct tmail_item *items;
    size_t len;
    size_t cap;
};
void tmail_item_drop(struct tmail_item *it);
void tmail_items_drop(struct tmail_items *list);

// The server's part of the search, an account's: its folder's whole messages, which the PC that fetches looks through.
enum tmail_searching_state : uint8_t {
    tmail_searching_none,
    tmail_searching_asked,
    tmail_searching_found, // uids
    tmail_searching_failed,
};
struct tmail_app_searching {
    enum tmail_searching_state state;
    uint32_t id;    // what is asked
    uint64_t at_ms; // since when
    bool begun;     // a PC has taken it
    bool told;      // that it waits, and why
    struct buf folder;
    struct tmail_u32s uids;
};

// An account and what the app knows of it.
struct tmail_app_account {
    struct tmail_account account;
    struct buf id;
    struct tmail_state state;
    struct tmail_folders folders;
    bool expanded;
    struct tmail_bufs syncing; // folders whose check, asked for by him, isn't made yet
    size_t waiting;            // changes not yet made on the server
    bool said_offline;         // why it is offline was said, and it has not been back since
    struct tmail_app_searching searching; // the search in effect, on its server
};
struct tmail_app_accounts {
    struct allocator *a;
    struct tmail_app_account *items;
    size_t len;
    size_t cap;
};
// The folder for role, if the account has one.
const struct tmail_folder *tmail_app_folder_for(const struct tmail_app_account *acc, enum tmail_folder_role role);
// Whether the account's folders are known: one the mail couldn't be asked about has none here, which says nothing of
// what it has on its server.
bool tmail_app_folders_known(const struct tmail_app_account *acc);
// The inbox's name: INBOX when it has none.
str tmail_app_inbox(const struct tmail_app_account *acc);

// The message being read.
struct tmail_app_reader {
    size_t account;
    uint64_t pending; // a layout being made: its number, when has_pending
    size_t scroll;
    uint64_t opened_at;
    struct buf folder;
    struct buf raw;
    struct buf error;
    struct tmail_body body;
    struct tmail_message message;
    struct tmail_parsed parsed;
    uint32_t uid;
    uint16_t width; // what body was laid out for
    bool has_raw;
    bool has_parsed;
    bool has_body;
    bool has_pending;
    bool has_error;
    bool plain; // the plain part (true) or the HTML, chosen with H, when has_plain
    bool has_plain;
    bool marked_read;
    bool has_archived; // a message from the archive (TMAIL_ARCHIVE_FOLDER), its number archived, with UID 0
    int64_t archived;
};

enum tmail_prompt_kind : uint8_t {
    tmail_prompt_search,
    tmail_prompt_archive_search, // words to find in the archive
    tmail_prompt_tag,    // a new tag for the app's tagging
    tmail_prompt_attach, // a file for the composer: its full path
};
struct tmail_prompt {
    enum tmail_prompt_kind kind;
    size_t account;
    struct tui_textarea input;
};
// The prompt's text, its lines joined; appended.
void tmail_prompt_text(const struct tmail_prompt *p, struct buf *out);

// --- The composer (composer.c: composer.rs) ------------------------------------------------------

enum tmail_field : uint8_t {
    tmail_field_from,
    tmail_field_to,
    tmail_field_cc,
    tmail_field_bcc,
    tmail_field_subject,
    tmail_field_files, // the attachments, only when there are some
    tmail_field_body,
};
enum : size_t { TMAIL_FIELDS = 7 };
// The label a field is drawn with: "Files" for the attachments, none for the text.
str tmail_field_label(enum tmail_field f);

// What the message is, for the composer's title and what happens once it's sent.
enum tmail_compose_kind : uint8_t {
    tmail_compose_new,
    tmail_compose_reply,
    tmail_compose_forward,
    tmail_compose_draft,
};

// A message kept on a server (app.rs's Kept): the account, folder, UIDVALIDITY and UID, when has.
struct tmail_kept {
    bool has;
    size_t account;
    struct buf folder;
    uint32_t uidvalidity;
    uint32_t uid;
};
void tmail_kept_set(struct tmail_kept *k, size_t account, str folder, uint32_t uidvalidity, uint32_t uid,
                    struct allocator *a);
void tmail_kept_drop(struct tmail_kept *k);

// A message asked for that nobody answered for, or that was refused for one before it, each time, the last one last.
struct tmail_try {
    size_t account;
    uint32_t id;
    bool draft;
};
struct tmail_tries {
    struct allocator *a;
    struct tmail_try *items;
    size_t len;
    size_t cap;
};
void tmail_tries_add(struct tmail_tries *t, struct tmail_try one, struct allocator *a);
void tmail_tries_drop(struct tmail_tries *t);

struct tmail_composer {
    struct allocator *a;
    size_t account; // the account it's from
    enum tmail_compose_kind kind;
    struct tui_textarea to;
    struct tui_textarea cc;
    struct tui_textarea bcc;
    struct tui_textarea subject;
    struct tui_textarea body;
    enum tmail_field field;
    struct tmail_draft_files files;
    size_t attachment; // the file the cursor is on, in the Files row
    struct buf in_reply_to;
    struct buf references;
    struct tmail_kept replying; // the message replied to, marked answered once this is sent
    struct tmail_kept draft_of; // the saved draft this replaces, deleted once this is sent or saved
    struct tmail_kept again;    // what wasn't done that this was opened from: given up once this is asked for
    struct tmail_tries tried;   // asked for before with no answer, so maybe on its way: home sees to it that one goes
    struct tmail_addrs suggestions; // for the word being typed in To, Cc or Bcc
    size_t suggestion;
    bool sending;   // sent or saved, being put with what is asked of the servers
    uint32_t letter; // the one the cluster's tuimail has of it (writing.c), by its id here; 0: none
    uint64_t start; // the fields as they started (tmail_draft_print), to tell whether they changed
};

// What a key in the composer asks the app to do.
enum tmail_composer_action : uint8_t {
    tmail_composer_none,
    tmail_composer_send,
    tmail_composer_save_draft,
    tmail_composer_close, // Esc: close, asking first if something was written
    tmail_composer_attach,
    tmail_composer_previous_account, // From: the account before, or after
    tmail_composer_next_account,
};

// A composer for draft, which it copies.
void tmail_composer_init(struct tmail_composer *c, size_t account, enum tmail_compose_kind kind,
                         const struct tmail_draft *draft, struct allocator *a);
void tmail_composer_drop(struct tmail_composer *c);
// The message as written so far. out is initialized here.
void tmail_composer_draft(const struct tmail_composer *c, struct tmail_draft *out);
// Whether anything was written since it opened.
bool tmail_composer_changed(const struct tmail_composer *c);
// The fields in order, the Files row only when there are files; how many.
size_t tmail_composer_fields(const struct tmail_composer *c, enum tmail_field out[static TMAIL_FIELDS]);
// The field being written in, or nullptr on From and Files.
struct tui_textarea *tmail_composer_input(struct tmail_composer *c);
// Adds text that came at once, pasted or typed fast, where the cursor is: in a one-line field, on one line; store completes
// addresses (nullptr: none are).
void tmail_composer_paste(struct tmail_composer *c, str pasted, struct tmail_store *store);
// A key; store completes addresses (nullptr: none are).
enum tmail_composer_action tmail_composer_on_key(struct tmail_composer *c, struct tui_key_event key,
                                                 struct tmail_store *store);

// Messages of one account and folder, with the UIDVALIDITY their UIDs were read under: what a
// choice made later (a tag) is for.
struct tmail_group {
    size_t account;
    struct buf folder;
    struct tmail_u32s uids;
    uint32_t uidvalidity;
};
struct tmail_groups {
    struct allocator *a;
    struct tmail_group *items;
    size_t len;
    size_t cap;
};
void tmail_groups_drop(struct tmail_groups *list);

enum tmail_picker_kind : uint8_t {
    tmail_picker_move_to, // where to move uids of account's folder: targets, in the items' order
    tmail_picker_changes, // changes to undo: ids, in the items' order
    tmail_picker_tag,     // a tag for groups (tags, in the items' order), or (the last item) a new one
    tmail_picker_links,       // the reader's links, in order: each one's site (hosts) and what it says (saids)
    tmail_picker_attachments, // the reader's message's attachments, in order
    tmail_picker_not_done,    // what a server refused: ids, each one's, and targets, their accounts, in order
    tmail_picker_archive,     // archived messages: ids, the archive's numbers, and targets, their accounts, in order
};
struct tmail_i64s {
    struct allocator *a;
    int64_t *items;
    size_t len;
    size_t cap;
};
struct tmail_picker {
    enum tmail_picker_kind kind;
    size_t account;
    struct buf folder;
    struct tmail_u32s uids;
    uint32_t uidvalidity;
    struct tmail_bufs targets;
    struct tmail_i64s ids;
    struct tmail_groups groups;
    struct tmail_bufs tags;
    struct buf title;
    struct tmail_bufs items;
    struct tmail_bufs hosts; // links': the site, from the whole URL
    struct tmail_bufs saids; // links': what each says in the message ("" for nothing)
    size_t selected;
};
void tmail_picker_drop(struct tmail_picker *p);

enum tmail_confirm_kind : uint8_t {
    tmail_confirm_delete_forever, // from Trash, or with no Trash
    tmail_confirm_delete,         // to Trash, with confirm_delete on
    tmail_confirm_agent,          // an agent's change (ask: its tmail_app_question's id)
    tmail_confirm_open_link,      // a list's unsubscribe page (url), U's or an agent's (asked_by)
    tmail_confirm_open_gmail,     // the message at hand in Gmail (url), as account
    tmail_confirm_send,           // the composer's message (print), to every one of recipients, with files
    tmail_confirm_close_composer, // something written: y keeps it in Drafts, n throws it away
    tmail_confirm_open_attachment, // a kind of file that asks first: the reader's attachment index, name
};
struct tmail_confirm {
    enum tmail_confirm_kind kind;
    uint64_t ask;
    size_t account;
    struct buf folder;
    uint32_t uidvalidity;
    uint32_t index; // an attachment's, among its message's
    struct tmail_u32s uids;
    struct buf url;
    struct buf name; // an attachment's, as listed
    struct buf asked_by; // the agent that asked, when asked
    bool asked;
    uint64_t print;           // what a send's y sends: tmail_app_send_print of the draft and account
    struct buf subject;       // a send's, trimmed
    struct tmail_bufs recipients; // a send's, Bcc too
    struct tmail_bufs files;      // a send's files, by name
};
// Changes' ids.
struct tmail_undoing {
    struct allocator *a;
    int64_t *items;
    size_t len;
    size_t cap;
};
struct tmail_confirms {
    struct allocator *a;
    struct tmail_confirm *items;
    size_t len;
    size_t cap;
};
void tmail_confirm_drop(struct tmail_confirm *c);

// An agent's change waiting for the user's y (app.rs's AgentAsk).
struct tmail_app_question {
    uint64_t id;
    struct buf who;          // the agent, as it calls itself
    struct buf what;         // what it would do: "move 3 messages to Trash"
    struct tmail_bufs which; // the messages: sender and subject, a line each (a few)
    bool undoable;           // z can undo it (an unsubscribe can't be)
    struct tmail_agent_request request;
    struct tmail_agent_reply *reply; // the app's reference
    uint64_t at;                     // platform_timer_ms when asked
};
struct tmail_app_questions {
    struct allocator *a;
    struct tmail_app_question *items;
    size_t len;
    size_t cap;
};
void tmail_app_question_drop(struct tmail_app_question *ask);

// Agents' changes in the last hour: when, how many messages, how many of them to Trash or Junk.
struct tmail_agent_spent {
    uint64_t at;
    size_t count;
    size_t trash;
};
// The letters the cluster's tuimail has as they are written, in a window whose mail is there (writing.c).
enum : size_t { TMAIL_LETTERS = 8, TMAIL_LETTER_KEY = 33 };
#define TMAIL_LETTER_FIRST 4'000'000'000U // the UID from which Drafts there lists such letters, no matter whose
struct tmail_app_letter {
    uint32_t id; // here: a composer's letter
    char key[TMAIL_LETTER_KEY];
    char takes[TMAIL_LETTER_KEY]; // the key it has there still: begun elsewhere, and not written on here yet; else empty
    bool elsewhere;               // begun in another window: closed as it was opened, it stays
    struct buf account; // its id
    uint32_t version;   // the last it has; 0: none yet
    uint64_t print;     // of that one (tmail_draft_print); 0: not known here
    bool over;          // sent, put in Drafts or given up, and it isn't told yet
};
struct tmail_app_writing {
    struct tmail_app_letter letters[TMAIL_LETTERS];
    size_t len;
    uint32_t last; // id given
    bool busy;     // a job asks
    uint64_t at;   // platform_timer_ms: nothing is asked before
    bool due;      // something waits for that
};
struct tmail_app_give;
void tmail_app_give_free(struct tmail_app_give *g); // nullptr: nothing
struct tmail_agent_spents {
    struct allocator *a;
    struct tmail_agent_spent *items;
    size_t len;
    size_t cap;
};

// An agent's read waiting for its message to download (app.rs's AgentRead): for its text
// (Wants::Text), or to save one of its attachments (save: Wants::Save, index, who).
struct tmail_app_agent_read {
    struct tmail_key key;
    size_t max;                      // the most of its text to give
    struct tmail_agent_reply *reply; // the app's reference
    uint64_t at;                     // platform_timer_ms when asked
    size_t index;
    struct buf who;
    bool save;
};
struct tmail_app_agent_reads {
    struct allocator *a;
    struct tmail_app_agent_read *items;
    size_t len;
    size_t cap;
};
// How long a download for agents counts as on its way (ms).
#define TMAIL_AGENT_DOWNLOAD_FOR_MS (6u * 60'000u)
// How long an agent's read waits for its message to download (ms).
#define TMAIL_AGENT_READ_WAIT_MS 60'000u

// One message of an agent's unsubscribe: its answer (the Rust's results[n]: id, then way and site
// once its message is read, then done and outcome), and the message, while it downloads.
struct tmail_app_unsub_result {
    struct buf id;
    const char *way; // "one-click", "email", "needs the user", "none"; nullptr until read
    struct buf site; // has_site: the site or the address's domain, else null
    bool has_site;
    bool done;
    struct buf outcome; // when has_outcome
    bool has_outcome;
    bool downloading;
    bool asked; // its list, with one click or by mail, of the PC that fetches
    struct tmail_key key;
};
struct tmail_app_unsub_results {
    struct allocator *a;
    struct tmail_app_unsub_result *items;
    size_t len;
    size_t cap;
};
// An agent's unsubscribe, let through: answered once every message's is done (AgentUnsubscribe).
struct tmail_app_unsubscribe {
    uint64_t batch;
    struct buf who;
    struct tmail_agent_reply *reply; // the app's reference
    struct tmail_app_unsub_results results;
    size_t left; // how many have no outcome yet
    uint64_t at;
};
struct tmail_app_unsubscribes {
    struct allocator *a;
    struct tmail_app_unsubscribe *items;
    size_t len;
    size_t cap;
};
void tmail_app_unsubscribe_drop(struct tmail_app_unsubscribe *u);

struct tmail_status {
    struct buf text;
    bool error;
    uint64_t at;
};

// What the app hears on its queue.
enum tmail_app_event_kind : uint8_t {
    tmail_app_news,     // tuimail's database told what changed there (asked.c)
    tmail_app_dealt,    // job: what he chose of E's list (deal), or why not (error)
    tmail_app_given,    // job: the letter being written was given to the cluster's tuimail (give), or it was told that one is over
    tmail_app_put,      // job: something to send or to put in a folder is asked for (ok: put), or why not (error)
    tmail_app_rendered, // generation, width: parsed and body (has_body: laid out)
    tmail_app_previews, // account (by id): folders, uids, previews
    tmail_app_failed,   // error
    tmail_app_agent,    // an agent's request, and its reply (the event's reference)
    tmail_app_agent_left, // an agent stopped waiting for its answer (tmail_agent_reply_gone says which)
    tmail_app_job_done, // job: a thread of the app's that's done, to join (an agent's read)
    tmail_app_drafted,      // job: a reply, forward or saved draft to write, for account (its id):
                            // draft (has_draft; else it couldn't be read), compose_kind, replying,
                            // draft_of
    tmail_app_sent,         // the demo's: the composer's message sent from account (its id): the copy for Sent
                            // (raw), to, replying, draft_of
    tmail_app_extracted,    // job: an attachment saved (ok; its path in raw) or why not (error), to
                            // open (open, confirmed: said yes to)
    tmail_app_agent_saved,  // an agent's attachment saved (ok; its path in raw, its name in name, n
                            // bytes) or why not (error), for who; reply: the event's reference
    tmail_app_quit,
    tmail_app_settings, // one was changed on another PC (saved.c)
    tmail_app_terminal, // terminal: what the terminal said, read together
    tmail_app_attached, // ok: a client of the world is attached to this tuimail's session (world.c)
    tmail_app_moving,   // raw: the world moves this tuimail onto the build whose ix.exe it is (world.c)
    tmail_app_sign_in_opened, // raw: the link a sign-in waits on, to open in the browser (app_sign_in.c)
    tmail_app_home,           // job: the mail asked for again (home), or why it still can't be (app_home.c)
    tmail_app_accounts,       // the accounts are here, or changed (tmail_accounts_await)
    tmail_app_signed_in,      // job: account (its id) signed in (ok: tokens, has_tokens) or why not (error)
    tmail_app_body_read,      // job: a message's bytes (raw) read beside the window (reading), or why not (error; app_body.c)
};
// --- The commands (palette.c, palette.rs's COMMANDS) -----------------------------------------------

// Where a command's keys do what it says.
enum tmail_where : uint8_t {
    tmail_where_main,              // anywhere but the composer
    tmail_where_pane,              // in the sidebar, the list or the message, whichever has the keys
    tmail_where_message,           // on a message: in the list or the message, with one there
    tmail_where_list,              // in the list
    tmail_where_reader,            // reading a message
    tmail_where_account,           // on an account in the sidebar
    tmail_where_account_or_folder, // on an account or one of its folders in the sidebar
    tmail_where_writing,           // writing a message
    tmail_where_from,              // writing, on the From line
    tmail_where_files,             // writing, on the Files line
    tmail_where_anywhere,          // anywhere: the palette's own
};
// What picking a command does.
enum tmail_command_run : uint8_t {
    tmail_command_keys,           // presses its keys
    tmail_command_search,         // opens the search box
    tmail_command_search_archive, // opens the search of the archive
    tmail_command_info,           // shows where this build came from
    tmail_command_palette,        // opens the palette: listed with the keys, not in the palette
};
struct tmail_command {
    str group; // the folder of the menu it's in
    str name;  // what it's found by, and its action in the menu: each is different
    str keys;  // its keys as the `?` list shows them; empty for the palette's own
    str what;
    enum tmail_where at;
    enum tmail_command_run run;
    struct tui_key_event presses[2]; // tmail_command_keys: what it presses
    size_t n;
};
// Every command, in the order the `?` list shows them.
extern const struct tmail_command tmail_commands[];
extern const size_t tmail_commands_len;

// The command named name, or nullptr.
const struct tmail_command *tmail_command_find(str name);

// --- The command palette (palette.c) ------------------------------------------------------------------

// What the palette's box shows.
enum tmail_palette_kind : uint8_t {
    tmail_palette_open,   // fzt's menu
    tmail_palette_failed, // why fzt refused the menu or a key: any key closes it
    tmail_palette_info,   // this build's repo, version and age, and where it runs: any key closes it
};
struct tmail_palette {
    enum tmail_palette_kind kind;
    struct fzt_host host;        // open
    struct fzt_host_frame frame; // open: what fzt last said to draw
    uint16_t width;              // open: the size fzt lays it out for, the rows' area
    uint16_t height;
    struct buf why; // failed
    struct buildinfo_lines info; // info
};

// --- The ? popup (app_help.c) -------------------------------------------------------------------------

// Its tabs: every key, and the settings.
enum tmail_help_tab : uint8_t {
    tmail_help_keys,
    tmail_help_settings,
};
// The settings tab's rows, the themes last.
enum : size_t {
    TMAIL_HELP_PREVIEW = 0,
    TMAIL_HELP_PREFER_PLAIN = 1,
    TMAIL_HELP_MARK_READ = 2,
    TMAIL_HELP_THREADS = 3,
    TMAIL_HELP_CONFIRM_DELETE = 4,
    TMAIL_HELP_CONFIRM_SEND = 5,
    TMAIL_HELP_NOTIFICATIONS = 6,
    TMAIL_HELP_AGENTS = 7,
    TMAIL_HELP_CONFIRM_AGENTS = 8,
    TMAIL_HELP_THEMES = 9,
    TMAIL_HELP_LAST = TMAIL_HELP_THEMES + TMAIL_THEME_COUNT - 1,
};
struct tmail_help {
    enum tmail_help_tab tab;
    size_t scroll;          // the keys tab's
    size_t selected;        // the settings tab's row
    size_t settings_scroll; // the settings tab's
};

// Events the terminal said, read together (a paste typed as keys comes at once).
struct tmail_tui_events {
    struct allocator *a;
    struct tui_event *items;
    size_t len;
    size_t cap;
};
struct tmail_app_event {
    enum tmail_app_event_kind kind;
    struct buf account;
    uint64_t generation;
    uint64_t job;
    uint16_t width;
    bool has_body;
    struct tmail_parsed parsed;
    struct tmail_body body;
    struct tmail_bufs folders;
    struct tmail_u32s uids;
    struct tmail_bufs previews;
    struct buf error;
    struct tmail_agent_request request;
    struct tmail_agent_reply *reply;
    uint64_t batch;
    size_t n;
    bool ok;
    bool mailed;
    bool all; // every attachment of the message: error says how it went, ok or not
    bool open;
    bool confirmed;
    bool has_draft;
    enum tmail_compose_kind compose_kind;
    struct buf raw;
    struct buf name;
    struct buf who;
    struct tmail_draft draft;
    struct tmail_kept replying;
    struct tmail_kept draft_of;
    struct tmail_addrs to;
    struct tmail_tui_events terminal;
    struct tmail_tokens tokens;
    bool has_tokens;
    struct tmail_app_putting *put; // when kind is tmail_app_put
    struct tmail_app_dealing *deal; // when kind is tmail_app_dealt
    struct tmail_app_give *give; // when kind is tmail_app_given
    char letter[TMAIL_LETTER_KEY]; // tmail_app_drafted: the open letter's key, and its version; empty: a message of a folder's
    uint32_t letter_version;
    struct tmail_home_ask *home; // the event's
    struct tmail_app_reading *reading; // when kind is tmail_app_body_read; the event's
};
// An event of kind, owning nothing more yet.
void tmail_app_event_init(struct tmail_app_event *e, enum tmail_app_event_kind kind);
void tmail_app_event_free(struct tmail_app_event *e);
// Puts e on the app's queue q, or frees it if the queue is closed.
void tmail_app_post(struct platform_queue *q, struct tmail_app_event *e);

struct tmail_rec_asked; // tuimail/records.h

// What is asked of the servers, as tests see it.
struct tmail_app_sent {
    void *self;
    void (*sent)(void *self, size_t account, const struct tmail_rec_asked *r);
};

// A reply, forward or draft to edit waiting for its message's text to download (app.rs's Pending).
enum tmail_pending_kind : uint8_t {
    tmail_pending_reply,
    tmail_pending_reply_all,
    tmail_pending_forward,
    tmail_pending_edit_draft,
};
struct tmail_app_pending {
    bool has;
    enum tmail_pending_kind kind;
    size_t account;
    struct buf folder;
    uint32_t uid;
};

// A thread making something in the background, by its number.
struct tmail_job {
    uint64_t id;
    struct platform_thread *thread;
};
struct tmail_jobs {
    struct allocator *a;
    struct tmail_job *items;
    size_t len;
    size_t cap;
};

// The messages being read beside the window (app_body.c). Each is its thread's event's to free.
struct tmail_app_readings {
    struct allocator *a;
    struct tmail_app_reading **items;
    size_t len;
    size_t cap;
};

struct tmail_app {
    struct allocator *a;
    struct tmail_store store;
    struct platform_queue *events; // of struct tmail_app_event *
    size_t selected;
    size_t list_scroll;
    size_t sidebar_selected;
    size_t sidebar_scroll;
    struct tmail_app_reader *reader;
    uint64_t renders;
    uint64_t moved_at; // the cursor moved, when has_moved_at
    struct tmail_prompt *prompt;
    struct tmail_composer *composer;  // the message being written
    struct tmail_app_pending pending; // a reply waiting for its message
    struct tmail_picker *picker;
    struct tmail_help help; // when has_help: the ? popup
    struct tmail_palette *palette; // the command palette, when it's open
    enum tui_notify_code *notify_code; // the run's backend's, set again with the setting (nullptr: none)
    struct tmail_confirm *confirm;
    uint64_t confirm_at;
    bool ask_send; // the keys being handled were read together: a letter they send is asked about, always
    bool types;    // what comes as a paste now is such keys (write_pasted)
    uint64_t next_job;
    struct tmail_app_sent sent;
    struct tmail_agent_listener *agents; // listening for AI agents
    struct tmail_app_questions agent_asks;  // agents' changes waiting for y, the oldest first
    uint64_t next_ask;
    struct tmail_agent_spents agent_spent;
    struct tmail_app_writing writing;
    struct tmail_app_agent_reads agent_reads;
    struct tmail_keys_at agent_downloads;   // messages downloading for agents, and since when
    struct tmail_agent_spents agent_fetched; // downloads for agents in the last hour (count: bytes)
    struct tmail_agent_spents archive_reads; // agents' reads of the archive in the last hour
    struct tmail_agent_spents agent_saves;   // attachments agents saved in the last hour
    struct tmail_app_unsubscribes agent_unsubscribes; // agents' unsubscribes on their way
    uint64_t next_unsubscribe;
    struct tmail_agent_spents agent_unsubscribed; // messages agents unsubscribed from, and when
    struct buf data_dir; // when has_data_dir
    struct tmail_app_accounts accounts;
    struct tmail_items items;
    struct buf listed;      // which place or search items is of
    struct buf list_why;    // when list_failed: why the database couldn't be asked for the list
    uint64_t list_tried;    // when it was asked last
    struct retry_stop *dealing;    // ends what is being done about one of E's list; nullptr: nothing is
    // The first rows of a long folder are read at once where the mail is at the service, the rest on a job (app_home.c).
    bool list_part;        // the rest is still to come
    bool list_part_failed; // it couldn't be read: asked again a little later
    uint64_t list_turn;    // how often the list was read: the rest is of that reading
    struct retry_stop *home_asked; // ends the ask for it under way, made again by itself (app_home.c); nullptr: none is
    struct tmail_app_readings readings;
    // Of a start whose database couldn't be asked (away), once it can: what else it reads first, on the asking job, then
    // what it lays over the mail (entry.c), and what a run begins (run.c). Each may be nullptr.
    bool (*home_first)(struct tmail_store *store, str dir, struct tmail_err *err);
    void (*home_back)(struct tmail_app *app);
    void (*home_begin)(struct tmail_app *app);
    // Adds the accounts there are, to a window that started without one (entry.c). nullptr: none are waited for.
    void (*home_accounts)(struct tmail_app *app);
    struct tmail_keys marked; // picked with Space
    struct tmail_keys meant;  // tmail_app_uidvalidity_saved's, a folder each: uid is the UIDVALIDITY
    struct buf search;        // the search in effect, when has_search
    struct tmail_groups tagging; // what a new tag being typed is for
    struct tmail_confirms deletes_waiting; // d's questions still to ask
    // What the mail stopped answering over, so it may have been kept or not.
    struct tmail_change unkept;           // the last change made: z looks whether it was, and undoes no other in its place
    struct tmail_undoing undoing;         // changes being undone, said as not undone: z undoes them, marked so or not
    struct tmail_jobs jobs; // layouts and previews made in the background
    struct tmail_app_place place;
    struct tmail_status status;
    struct tmail_notifier notifier;     // new mail and agents' doings to tell, on the tick
    struct tui_terminal *terminal;      // where notifications and the title go: the run's (nullptr: nowhere)
    struct tmail_release release;       // a new release waiting for a safe moment
    uint32_t title_unread;              // what the window's title says, when has_title_unread
    struct tmail_colors colors;
    struct tmail_change change;  // the change being made, kept once its key is done
    str who;                     // the agent whose change is being made; empty: his
    struct tmail_app_asks *asks; // what the database tells (asked.c); nullptr: nothing is followed
    struct tmail_settings settings;
    struct tmail_icons icons;
    uint16_t reader_width; // from the last frame
    uint16_t palette_width;  // the palette's rows' area in the last frame
    uint16_t palette_height;
    uint16_t reader_rows;
    uint16_t list_rows;
    bool has_data_dir;
    bool keychain;
    bool has_search;
    enum tmail_focus focus;
    bool older_came;       // older mail than the list holds has come to its folder
    bool wide;             // the message shows beside the list
    bool list_failed;      // the list is as it was read last, or empty: the database couldn't be asked
    bool away;             // it couldn't at the start: nothing is read yet, and keys only quit
    bool has_moved_at;
    bool has_change;
    bool change_unkept; // unkept is one
    bool has_status;
    bool pending_g;
    bool agents_failed; // listening for agents failed, and was said
    struct tmail_app_sign_in *signing_in; // a sign-in waiting in the browser (app_sign_in.c); nullptr: none
    bool has_help;
    bool restart; // quit for a new release: the run ends with TMAIL_RESTART_EXIT_CODE
    bool has_title_unread;
    bool quit;
    bool demo;
    struct tmail_saving *saving; // the save (saved.c); nullptr: none (the demo, the tests)
    // The settings changed on the settings tab, as the save keeps them (only those changed; nullptr:
    // none): what tmail_saved_fill writes, and what the settings in force are read from at a start.
    struct tmail_saved_settings *settings_kept;
};

// The app: settings and store are moved in; accounts are copied. With demo, nothing connects.
void tmail_app_init(struct tmail_app *app, struct allocator *a, struct tmail_store *store,
                    struct tmail_settings *settings, const struct tmail_account *accounts, size_t n, bool keychain,
                    const str *data_dir, bool demo);
// Stops hearing the database, waits for what runs in the background, frees everything.
void tmail_app_drop(struct tmail_app *app);
// Adds an account, its folders as the database has them. Its index.
size_t tmail_app_add_account(struct tmail_app *app, const struct tmail_account *account);

void tmail_app_info(struct tmail_app *app, str text);
void tmail_app_error(struct tmail_app *app, str text);
[[gnu::format(printf, 2, 3)]] void tmail_app_infof(struct tmail_app *app, const char *format, ...);
[[gnu::format(printf, 2, 3)]] void tmail_app_errorf(struct tmail_app *app, const char *format, ...);

// Once a frame is drawn: lays the message out again for a new width.
void tmail_app_after_draw(struct tmail_app *app);
// What a restart now would take away.
struct tmail_moment tmail_app_moment(const struct tmail_app *app);
// Quits for the waiting release once nothing would be lost and the window is out of sight. Said
// in the log only.
void tmail_app_restart_if_due(struct tmail_app *app);
// The run (run.c, App::run): takes the terminal, draws, and hands keys, events and the tick to the
// app until it quits; then gives the terminal back as it was. app->restart says whether it quit
// for a new release.
STATUS enum status tmail_run(struct tmail_app *app, struct error *err);

// --- The command palette (palette.c) ----------------------------------------------------------------

// Why the command can't run now (said in the menu and when picked), or "" when it can.
str tmail_command_unavailable(const struct tmail_app *app, const struct tmail_command *command);
// The menu for fzt: a folder for each group, the commands that can run first, the rest saying why
// not. JSON, which fzt reads as the YAML it is. Appended.
void tmail_palette_menu(const struct tmail_app *app, struct buf *out);
// A key press for fzt, if it's one fzt takes; tmail_fzt_key_drop gives it back.
bool tmail_fzt_key(struct tui_key_event key, struct fzt_key_event *out);
void tmail_fzt_key_drop(struct fzt_key_event *k);
// `/`, or `Ctrl-p` while writing: fzt's search over every command, those that can't run now saying
// why.
void tmail_app_open_palette(struct tmail_app *app);
// A key while it's open: fzt's, then the command picked runs.
void tmail_app_on_palette_key(struct tmail_app *app, struct tui_key_event key);
void tmail_app_palette_close(struct tmail_app *app);
// The info command: the panel with this build's repo, version and age, and where it runs.
void tmail_app_show_info(struct tmail_app *app);
// After a frame: the palette laid out again for a new size of its rows' area.
void tmail_app_palette_resize(struct tmail_app *app);

// --- The ? popup (app_help.c) ---------------------------------------------------------------------

// ? (the keys) or O (the settings) opens it on tab.
void tmail_app_open_help(struct tmail_app *app, enum tmail_help_tab tab);
// A key while it's open.
void tmail_app_on_help_key(struct tmail_app *app, struct tui_key_event key);
// Enter on the settings tab: turns the setting on row on or off, or picks the theme on it. Saved
// at once.
void tmail_app_change_setting(struct tmail_app *app, size_t row);

// --- Signing in (app_sign_in.c, app.rs's sign_in) ---------------------------------------------------

struct tmail_app_sign_in;
// Signs account i in again, in the browser: P, or Enter on an account that needs it.
void tmail_app_sign_in(struct tmail_app *app, size_t i);
// The browser opens on the provider's sign-in page; the link is copied too, for when it doesn't.
void tmail_app_on_sign_in_opened(struct tmail_app *app, str url);
// A sign-in finished: what it gave is kept in ix/secrets, and the account checked again.
void tmail_app_on_signed_in(struct tmail_app *app, struct tmail_app_event *e);

// --- The archive (app_archive.c) --------------------------------------------------------------------

// The reader shows the archive's copy: what changes mail says it can't, and does nothing.
bool tmail_app_reading_archive(struct tmail_app *app);
// The archive searched for query (tmail_store_search_archive): what it has comes as a picker.
void tmail_app_search_archive(struct tmail_app *app, str query);
// What a search of the archive for query found, as a picker (said when nothing).
void tmail_app_archive_found(struct tmail_app *app, str query, const struct tmail_founds *found);
// An archived message, account's number message, opened in the reader as its own: to read, reply to and forward.
void tmail_app_read_archived(struct tmail_app *app, str account, int64_t message);
// One of the archive's that was read beside the window (app_body.c): opened, or why not (bytes) said.
void tmail_app_archived_came(struct tmail_app *app, size_t i, int64_t message, enum tmail_answer answer, str bytes);

// The app is ending: a sign-in waiting in the browser gives up, so its thread can be joined; then
// it's freed.
void tmail_app_sign_in_stop(struct tmail_app *app);
// Goes on with a sign-in a release handed across for account i (saved.c, ORD-728), waiting for the
// browser until until_ms (Unix ms). k's sockets, now this process's, are the sign-in's from here,
// and closed when it can't go on (another under way, the demo, no OAuth2 for the account, the job
// not started): false then.
bool tmail_app_sign_in_resume(struct tmail_app *app, size_t i, const struct tmail_sign_in_kept *k,
                              int64_t until_ms);
// The listening sockets of a sign-in waiting in the browser, into out: how many (0 for none).
size_t tmail_app_sign_in_sockets(struct tmail_app *app, intptr_t out[static 2]);
// What the save keeps of a sign-in waiting in the browser, its strings copied from a; false for
// none.
struct tmail_app_sign_in_kept {
    str account; // its id
    struct tmail_sign_in_kept k;
    int64_t until_ms;
};
bool tmail_app_sign_in_kept(struct tmail_app *app, struct allocator *a, struct tmail_app_sign_in_kept *out);
void tmail_app_sign_in_free(struct tmail_app *app);

// --- The world (world.c, notify.rs's follow_moves and respawn_onto) ------------------------------

struct tmail_world_moves;
// Listens, on a thread of its own, for the world's move to this tuimail and for clients attaching
// to its session and leaving, when it runs in a pane of a world: they come to the app on q as
// tmail_app_moving and tmail_app_attached. Stopped, and freed, by tmail_world_stop. Called on the
// app's run thread: in the world's process it hears on the app's own World (lang_world_current),
// where a move carries the process and only clients are heard.
struct tmail_world_moves *tmail_world_follow(struct platform_queue *q);
// Stops hearing the world and waits for the thread. nullptr does nothing.
void tmail_world_stop(struct tmail_world_moves *m);
// Whether a record's session_attached says a client is attached (absent: one is).
bool tmail_world_attached_in(const struct lang_record *record);
// Starts this pane again as the app, its run typed (a TuimailWindow): a respawn of the caller's pane,
// which ends this process, so it returns only when the world refused. A pane runs the world's
// build's app, so the new build's tuimail is the move's to start.
STATUS enum status tmail_respawn_onto(struct error *err);

// The entry (entry.c, lib.rs's run): tuimail with its arguments; what it prints, and its exit code
// (0, 1 for an error said on stderr, TMAIL_RESTART_EXIT_CODE to restart onto a new release).
int tmail_main(const str *args, size_t count);
// What the arguments ask for.
enum tmail_entry : uint8_t {
    tmail_entry_run,           // none: tuimail itself
    tmail_entry_check,         // --check: where things are and what tuimail found
    tmail_entry_release_ready, // release-ready: at-update's word to the open tuimail
    tmail_entry_help,          // -h, --help
    tmail_entry_version,       // -V, --version
};
// false, with why appended to error, for an argument tuimail doesn't know.
bool tmail_entry_parse(const str *args, size_t n, enum tmail_entry *out, struct buf *error);
// tuimail's one copy in the world's process (FP-17), as spt's: the process's, not one-copy's lock,
// which a move's old build still holds while the new build starts tuimail in its pane (ORD-1037).
// False when it's already open here; let go when that run ends.
bool tmail_entry_world_claim(void);
void tmail_entry_world_let_go(void);
// tuimail --help, naming data_dir. Appended.
void tmail_help_text(str data_dir, struct buf *out);
// tuimail --check: where things are and what tuimail found. Appended.
void tmail_check_text(str data_dir, const struct tmail_account *accounts, size_t n, const struct tmail_bufs *warnings,
                      bool keychain, struct buf *out);
// What is due: the status line's expiry, the message under a resting cursor, what events left to it.
void tmail_app_on_tick(struct tmail_app *app);
// When on_tick has something to do next though no event comes (platform_timer_ms); UINT64_MAX: never.
uint64_t tmail_app_due(const struct tmail_app *app);
uint32_t tmail_app_unread_inboxes(const struct tmail_app *app);

// --- What is asked of the servers (asked.c) ---------------------------------------------------------
//
// He never waits for a server. What he does is a record of the database's (tuimail.asked, or a pending delete), shown
// at once, and made by the PC that fetches for the house, whichever that is, when it can: so it is made though this
// window or this PC is gone. What the servers have, and how what was asked went, the database tells every window.

// Starts hearing the database, on the threads that follow it; the demo has nothing to hear.
void tmail_app_follow(struct tmail_app *app);
void tmail_app_follow_end(struct tmail_app *app);
// The database told something: taken, all of it.
void tmail_app_on_news(struct tmail_app *app);
// The place or the list's scroll may be another: the page of it that is followed is this one's.
void tmail_app_follow_place(struct tmail_app *app);
// Asks account i's servers for r, its account, time and asker filled in here. How many of its messages (uids, or
// moved) were asked, from the first: all of them, or fewer with why on the status line. With no messages, 1 or 0.
size_t tmail_app_send(struct tmail_app *app, size_t i, struct tmail_rec_asked *r);
// Looks for new mail in folder, or in every folder of the account when it is empty.
void tmail_app_check(struct tmail_app *app, size_t i, str folder);
// --- A message's bytes (app_body.c) ---------------------------------------------------------------

enum tmail_body_at : uint8_t {
    tmail_body_here,   // they are in raw
    tmail_body_coming, // more than comes soon: they are read beside the window, and tmail_app_body_came follows
    tmail_body_none,   // home hasn't them
    tmail_body_unread, // they can't be read now: err
};
// The bytes of message (i, folder, uid), appended to raw. opened: only for him to read, so what is still coming is left as
// he opens another (tmail_app_bodies_left).
enum tmail_body_at tmail_app_body(struct tmail_app *app, size_t i, str folder, uint32_t uid, bool opened,
                                  struct buf *raw, struct tmail_err *err);
void tmail_app_bodies_left(struct tmail_app *app);
void tmail_app_bodies_stop(struct tmail_app *app); // the app ends: their threads do too
void tmail_app_reading_free(struct tmail_app_reading *r); // nullptr: nothing
// What the message he opened says when it can't be read; why follows.
#define TMAIL_UNREAD_NOW "This message can't be read now (Enter tries again): "
void tmail_app_on_body_read(struct tmail_app *app, struct tmail_app_event *e);

// Asks for a message whose text isn't here yet: tmail_app_body_came follows. False with why on the status line.
bool tmail_app_want_body(struct tmail_app *app, size_t i, str folder, uint32_t uid);
// No search is in effect any more, here or on the servers; the list is the caller's to read again.
void tmail_app_search_end(struct tmail_app *app);
// Asks for the search in effect on the server, in the folder on screen or in each account's inbox, in place of the last.
void tmail_app_search_server(struct tmail_app *app);
// That is over: what is asked of it is given up.
void tmail_app_search_server_end(struct tmail_app *app);
// How it is doing, for the list's title ("searching the server"), and with why it waits or what follows; nothing when
// it isn't, or is done.
void tmail_app_searching_said(const struct tmail_app *app, bool why, struct buf *out);
// Says on the status line, once, that it waits and why.
void tmail_app_searching_look(struct tmail_app *app);
uint64_t tmail_app_searching_due(const struct tmail_app *app); // as tmail_app_due
// Asks the list link names, once, to unsubscribe him, for message uid of folder: tmail_app_agent_clicked follows for
// batch's nth. False with why.
bool tmail_app_click(struct tmail_app *app, size_t i, str folder, uint32_t uid, str link, uint64_t batch, size_t n,
                     struct buf *why);
// It is here (bytes), gone, or can't be had (bytes says why).
void tmail_app_body_came(struct tmail_app *app, size_t i, str folder, uint32_t uid, enum tmail_answer answer,
                         str bytes);

// A message to send, or to put in a folder, being put on a thread of its own: its text first, then what is asked.
enum tmail_app_putting_kind : uint8_t {
    tmail_app_put_send,
    tmail_app_put_draft,
    tmail_app_put_unsubscribe, // an agent's, to a list: batch, n
};
struct tmail_app_putting {
    enum tmail_app_putting_kind kind;
    struct buf account; // its id
    struct buf from;    // a send's
    struct tmail_bufs rcpts;
    struct buf raw;    // with its Bcc, which the server isn't given
    struct buf folder; // where it is put, or a send's copy; empty: nowhere
    enum tmail_folder_role find; // none: folder is it; else the account's folder for this, found as it is put
    struct buf message_id;
    struct buf who;
    struct tmail_kept replying;
    struct tmail_kept draft_of;
    struct tmail_kept again;
    struct tmail_tries tried;
    struct tmail_addrs to; // a send's, as written, to remember
    uint64_t batch;
    size_t n;
    uint32_t id;  // once it is put, or, as that failed, once it may have been
    bool refused; // it wasn't: one asked for before stands. Its text is there, and goes with the next one put
};
struct tmail_app_putting *tmail_app_putting_new(const struct tmail_app *app, enum tmail_app_putting_kind kind, size_t i);
// Puts it, or a send's copy, in account i's folder for role.
void tmail_app_putting_in(struct tmail_app_putting *p, const struct tmail_app *app, size_t i,
                          enum tmail_folder_role role);
void tmail_app_putting_free(struct tmail_app_putting *p);
// Puts p, which it takes: a tmail_app_put event follows. False when it couldn't start.
bool tmail_app_put_start(struct tmail_app *app, struct tmail_app_putting *p);
void tmail_app_on_put(struct tmail_app *app, struct tmail_app_event *e);

// What of a message sent or saved is another account's of his than it: that one is marked answered, or deleted, by
// the window; done says what became of the message, and with it when the other can't be reached.
void tmail_app_put_elsewhere(struct tmail_app *app, size_t i, const struct tmail_kept *replying,
                             const struct tmail_kept *draft_of, str done);
// An agent's message to a list, sent or not (why).
void tmail_app_agent_mailed(struct tmail_app *app, uint64_t batch, size_t n, bool ok, str why);
// A list asked with one click, done or not (why).
void tmail_app_agent_clicked(struct tmail_app *app, uint64_t batch, size_t n, bool ok, str why);

// How many things a server refused, in every account, that he hasn't dealt with.
size_t tmail_app_not_done(const struct tmail_app *app);
// How many of his messages are still to be sent, or put in Drafts, in every account.
size_t tmail_app_to_go(const struct tmail_app *app);
// E: what is still to be sent, and what wasn't done and why. Enter opens the text of one that has one, to send or save
// it again; d takes one off. One still to be sent is taken back by either, its text kept.
void tmail_app_pick_not_done(struct tmail_app *app);
void tmail_app_not_done_open(struct tmail_app *app, const struct tmail_picker *p, bool dismiss);
// How that went: it is asked on a job, one at a time.
void tmail_app_on_dealt(struct tmail_app *app, struct tmail_app_event *e);
void tmail_app_dealing_free(struct tmail_app_dealing *d); // nullptr: nothing
// A message opened from one: what it answered and stood for, and what is given up once it is asked for again.
void tmail_app_not_done_of(struct tmail_app *app, size_t i, uint32_t id, struct tmail_composer *c);

// The account with this id; false when none.
bool tmail_app_account_index(const struct tmail_app *app, str id, size_t *out);

// Handles one event (and frees it).
void tmail_app_on_event(struct tmail_app *app, struct tmail_app_event *e);
// Handles every event waiting now; and waits up to ms for one, then handles it and what follows: the app's stopping
// spot for a move (ORD-1037), so what the save holds is written before it.
void tmail_app_drain(struct tmail_app *app);
bool tmail_app_wait_event(struct tmail_app *app, uint64_t ms);

// The account's name as the list and the sidebar show it: its address when its name is shared.
void tmail_app_account_name(const struct tmail_app *app, size_t i, struct buf *out);
// The folder's name as shown.
void tmail_app_folder_name(const struct tmail_app *app, size_t i, str folder, struct buf *out);
// Fills the list for the place, keeping the cursor on the same message.
void tmail_app_reload(struct tmail_app *app);
// The list read again when older mail has come and the cursor is near what it ends with.
void tmail_app_older_shown(struct tmail_app *app);
// The messages of the folder, or of the search in it or in them all (folder nullptr), from any thread.
STATUS enum status tmail_app_list_read(struct tmail_store *store, str id, const str *folder, const str *search, size_t most,
                                       struct tmail_messages *found, struct allocator *a, struct tmail_err *err);
// Which place or search the list is to be of.
void tmail_app_list_name(const struct tmail_app *app, struct buf *out);
// The list as h found it, in the place h asked about.
void tmail_app_list_show(struct tmail_app *app, struct tmail_home_ask *h);

// Asks for the mail again, on a job, when it couldn't be read: a while after the last try, one ask at a time.
void tmail_app_ask_home(struct tmail_app *app);
uint64_t tmail_app_home_due(const struct tmail_app *app); // as tmail_app_due
// The accounts came to a window that started without one, or its mail can be read at last: it takes them in, and begins
// with them as a start does. Nothing when it has some, or there are none yet.
void tmail_app_late_accounts(struct tmail_app *app);
// What that job brought: the start's reading when the app was away, the app then as a start leaves it, else the list.
void tmail_app_on_home(struct tmail_app *app, struct tmail_home_ask *h);
// What it found of account i.
struct tmail_messages *tmail_home_found(struct tmail_home_ask *h, size_t i);
void tmail_home_ask_free(struct tmail_home_ask *h);
// Shows place (moved in).
void tmail_app_open_place(struct tmail_app *app, struct tmail_app_place *place);
const struct tmail_item *tmail_app_selected_item(const struct tmail_app *app);
// Whether the message under the cursor shows beside the list.
bool tmail_app_preview_shown(const struct tmail_app *app);
void tmail_app_run_search(struct tmail_app *app, str query);
// Sets a flag on messages, here and on the server; false when none could be asked for.
bool tmail_app_set_flag(struct tmail_app *app, const struct tmail_key *keys, size_t n, enum tmail_flag_kind flag,
                        bool on);
// Both false, with why said and nothing changed, when what they need of the mail can't be read or kept now.
bool tmail_app_move_messages(struct tmail_app *app, size_t account, str folder, const uint32_t *uids, size_t n,
                             str to);
// uidvalidity: what the UIDs meant when he was asked, or the draft was opened.
bool tmail_app_delete_forever(struct tmail_app *app, size_t account, str folder, uint32_t uidvalidity,
                              const uint32_t *uids, size_t n);
// Asks c (moved in).
void tmail_app_ask(struct tmail_app *app, struct tmail_confirm *c);
// What a change did, as said: "3 messages marked read"; appended.
void tmail_app_describe(const struct tmail_app *app, const struct tmail_change *change, struct buf *out);

// Keys and the terminal.
void tmail_app_on_key(struct tmail_app *app, struct tui_key_event key);
// Events read at once: keys that came too fast to be typed are a paste.
void tmail_app_on_terminal_events(struct tmail_app *app, struct tui_event *events, size_t n);
void tmail_app_run_command(struct tmail_app *app, str name);
// The sidebar's rows; out is emptied first.
void tmail_app_sidebar_rows(const struct tmail_app *app, struct tmail_rows *out);

// A folder's name in the sidebar: the last part of its path, Inbox for the inbox. Appended.
void tmail_folder_label(const struct tmail_folder *f, struct buf *out);
// The folders the sidebar shows, in order: each one's index and depth. Parents that can't be
// opened and have no name of their own ([Gmail]) are left out, their children one level up.
struct tmail_folder_row {
    size_t index;
    size_t depth;
};
struct tmail_folder_rows {
    struct allocator *a;
    struct tmail_folder_row *items;
    size_t len;
    size_t cap;
};
void tmail_folder_rows(const struct tmail_folder *folders, size_t n, struct tmail_folder_rows *out,
                       struct allocator *a);
// "1 message", "3 messages": n and what, plural past one. Appended.
void tmail_plural(size_t n, str what, struct buf *out);

// The demo's account and its mail (demo.rs), the tests' offline app: --demo itself, and the demo's
// POP3 account, are dropped (ORD-362).
void tmail_demo_accounts(struct tmail_accounts *out, struct allocator *a);
void tmail_demo_fill(struct tmail_store *store, const struct tmail_account *account);

// --- Between the app's files ------------------------------------------------------------------------

void tmail_u32s_push(struct tmail_u32s *list, uint32_t v, struct allocator *a);
bool tmail_bufs_has(const struct tmail_bufs *list, str s);
// Takes the first that is s out, keeping the order.
void tmail_bufs_take(struct tmail_bufs *list, str s);
void tmail_i64s_drop(struct tmail_i64s *list);
void tmail_rows_drop(struct tmail_rows *list);
void tmail_folder_rows_drop(struct tmail_folder_rows *list);
void tmail_app_flags_copy(struct tmail_flags *dst, const struct tmail_flags *src, struct allocator *a);
void tmail_app_message_copy(struct tmail_message *dst, const struct tmail_message *src, struct allocator *a);
// Logs a failed write to the cache (logfile.rs's stored): the app goes on without it.
void tmail_app_stored(str op, enum status s, const struct tmail_err *err);

// Lays raw out width wide in the background: a rendered event with generation follows.
void tmail_app_start_render(struct tmail_app *app, uint64_t generation, uint16_t width, bool prefer_plain, str raw);
// Makes the list's previews of these messages (folders, uids and raws in step) in the background.
void tmail_app_make_previews(struct tmail_app *app, size_t i, const struct tmail_bufs *folders,
                             const struct tmail_u32s *uids, const struct tmail_bufs *raws);

struct tmail_prompt *tmail_app_prompt_new(struct tmail_app *app, enum tmail_prompt_kind kind, size_t account,
                                          str text);
void tmail_app_prompt_close(struct tmail_app *app);
void tmail_app_picker_close(struct tmail_app *app);
void tmail_app_confirm_close(struct tmail_app *app);
void tmail_app_reader_close(struct tmail_app *app);
void tmail_app_place_set(struct tmail_app *app, bool all_inboxes, size_t account, str folder);

// Counts a folder kept here again.
void tmail_app_refresh_counts(struct tmail_app *app, size_t i, str folder);
// Whether the list shows account i's folder.
bool tmail_app_shows(const struct tmail_app *app, size_t i, str folder);
// What folder's UIDs mean: the UIDVALIDITY the cache knows; 0 for local folders and new ones.
uint32_t tmail_app_uidvalidity(struct tmail_app *app, size_t account, str folder);
// The same; false when the mail can't be asked.
bool tmail_app_uidvalidity_read(struct tmail_app *app, size_t account, str folder, uint32_t *out);
// The same for the save, made at every turn: asked once a folder until the next sync.
uint32_t tmail_app_uidvalidity_saved(struct tmail_app *app, size_t account, str folder);
// Says that what he asked for wasn't done ("Not moved"), as the mail can't be reached.
void tmail_app_unreached(struct tmail_app *app, const char *not_done);
// Whether UIDs read in folder under uidvalidity still mean the same messages; if not, or it can't be asked, says so.
bool tmail_app_still_means(struct tmail_app *app, size_t account, str folder, uint32_t uidvalidity);

void tmail_app_sync_sidebar(struct tmail_app *app);
// Lays the reader's message out again (in the background).
void tmail_app_render(struct tmail_app *app);
// Shows the selected message; enter: opened (focus on it, marked read at once).
void tmail_app_open_selected(struct tmail_app *app, bool enter);
void tmail_app_mark_reader_read(struct tmail_app *app);
uint32_t tmail_app_unread_among(struct tmail_app *app, size_t account, str folder, const uint32_t *uids, size_t n);
// Messages moved or deleted: the folder's counts.
void tmail_app_note_removed(struct tmail_app *app, size_t account, str folder, size_t n, uint32_t unread);
void tmail_app_take_off_list(struct tmail_app *app, const struct tmail_key *keys, size_t n);

// --- Drawing (ui.c, ui_panes.c: ui/) -----------------------------------------------------------------

// The whole window into buf (its area): the panes, the status bar and the popups. Keeps what the
// next keys need of the layout (list_rows, reader_width, wide, the scrolls).
void tmail_ui_draw(struct tmail_app *app, struct tui_buffer *buf);

// text cut to width columns, with "…" if it was longer. Appended, as the rest.
void tmail_fit(str text, size_t width, struct buf *out);
// text cut in the middle to width columns, with "…": its start and its end stay (an address's name
// and its domain).
void tmail_fit_middle(str text, size_t width, struct buf *out);
// text cut to width columns from the left, with "…": what it ends with stays (a host's site).
void tmail_fit_end(str text, size_t width, struct buf *out);
// text cut or padded to exactly width columns.
void tmail_pad(str text, size_t width, struct buf *out);
// Key hints with the keys in backticks ("`Enter` open · `r` reply"): the keys bold in the accent
// color, what they do dim. The spans borrow hints.
void tmail_hint_spans(str hints, const struct tmail_colors *c, struct tui_line *out);

// One frame being drawn: the text its spans borrow is kept until it's done.
struct tmail_ui {
    struct tmail_app *app;
    struct tui_buffer *buf;
    struct allocator *a;
    struct tmail_bufs kept;
};
// As many of hints (separated by " · ") as fit in width, whole; cut with "…" if not even the first
// fits.
void tmail_hints_fitting(struct tmail_ui *u, str hints, size_t width, struct tui_line *out);
// A copy of s kept for the frame.
str tmail_ui_keep(struct tmail_ui *u, str s);
// b's text kept for the frame; b is dropped.
str tmail_ui_keep_buf(struct tmail_ui *u, struct buf *b);
struct tui_style tmail_ui_fg(struct tui_color c);
struct tui_style tmail_ui_bold(struct tui_color c);
// The row the cursor is on. What is dim elsewhere, or in a tag's color, is in the text's there: on that ground neither can be
// read.
void tmail_ui_mark_row(struct tui_line *line, const struct tmail_colors *c);
// A box with a round border, in the accent color when it has the keys.
struct tui_block tmail_ui_bordered(bool focused, const struct tmail_colors *c);
// A scrollbar on area's right border.
void tmail_ui_scrollbar(struct tmail_ui *u, struct tui_rect area, size_t max, size_t position);
struct tui_rect tmail_ui_centered(struct tui_rect area, uint16_t width, uint16_t height);
// text drawn in area, scrolled; text is dropped.
void tmail_ui_paragraph(struct tmail_ui *u, struct tui_text *text, struct tui_rect area, uint16_t scroll);
// A line of the n spans pushed onto text.
void tmail_ui_push(struct tui_text *text, struct allocator *a, const struct tui_span *spans, size_t n);
// The command palette's rows' area in a window of area: what fzt lays the menu out for.
struct tui_rect tmail_ui_palette_rows(const struct tmail_colors *c, struct tui_rect area);
// fzt's frame as the palette draws it in inner: the search line, then the rows.
void tmail_ui_palette_open(struct tmail_ui *u, const struct fzt_host_frame *fzt, struct tui_rect inner);
void tmail_ui_sidebar(struct tmail_ui *u, struct tui_rect area);
void tmail_ui_list(struct tmail_ui *u, struct tui_rect area);
void tmail_ui_reader(struct tmail_ui *u, struct tui_rect area);

// --- AI agents (app_agents.c) ------------------------------------------------------------------------

// Gives the cluster's tuimail what is written since the last turn, each time the loop comes round; when the next is due;
// what its job brought; one the save had, by its id here; and all let go.
void tmail_app_writing_turn(struct tmail_app *app);
uint64_t tmail_app_writing_due(const struct tmail_app *app);
void tmail_app_on_given(struct tmail_app *app, const struct tmail_app_event *e);
// key put in out; false: it is longer than a letter's.
bool tmail_letter_key(char out[static TMAIL_LETTER_KEY], str key);
// 0: no room, or no such key.
uint32_t tmail_app_writing_add(struct tmail_app *app, str account, const struct tmail_app_letter *is);
// The letter under key at version is written on in the composer that opened it; closed again unchanged, it is let be.
void tmail_app_writing_open(struct tmail_app *app, str key, uint32_t version);
void tmail_app_writing_leave(struct tmail_app *app);
void tmail_app_writing_drop(struct tmail_app *app);

// Listens for agents while the agents setting is on and there's a data folder, else stops.
void tmail_app_listen_for_agents(struct tmail_app *app);
// Whether agents are let in now: listening, and the setting on.
bool tmail_app_agents_allowed(struct tmail_app *app);
// Answers an agent's request, taking it and the reply reference: a change asked about is kept
// until the user answers.
void tmail_app_on_agent(struct tmail_app *app, struct tmail_agent_request *request, struct tmail_agent_reply *reply);
// Answers what nobody waits for any more, or the user didn't answer in time, and asks about the next
// change when nothing else is open.
void tmail_app_ask_agents(struct tmail_app *app);
uint64_t tmail_app_agents_due(const struct tmail_app *app); // as tmail_app_due
// The user's answer to an agent's change: made if yes (checked again: mail may have changed while
// it waited).
void tmail_app_agent_answer(struct tmail_app *app, uint64_t id, bool yes);
// Nothing is open that a question would cover, or take keys from.
bool tmail_app_nothing_open(const struct tmail_app *app);
// A message downloaded (or not) for agents' reads waiting on it: as tmail_app_body_came.
void tmail_app_agent_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid, enum tmail_answer answer,
                                str bytes);
// A thread of the app's own: run(arg) on it, which posts a tmail_app_job_done event naming id
// (tmail_app_job_done_post) when it's done, so it's joined. id from tmail_app_job_id. False when no
// thread could be started (arg is then still the caller's).
uint64_t tmail_app_job_id(struct tmail_app *app);
// An agent's attachment saved, or not: said, and answered.
void tmail_app_on_agent_saved(struct tmail_app *app, const struct tmail_app_event *e);
// The demo's copy of what was sent, in Sent (raw).
void tmail_app_keep_sent_copy(struct tmail_app *app, size_t i, str raw);
// U: the List-Unsubscribe link of the message being read: a web page opens in the browser once the
// user has seen where it goes.
void tmail_app_unsubscribe_here(struct tmail_app *app);
// Asks whether the message at hand is to be opened in Gmail, in the browser (tmail_gmail_page).
void tmail_app_open_in_gmail(struct tmail_app *app);
// Opens url, an http or https link, outside (a mailto: one writes mail, with the composer).
void tmail_app_open_link(struct tmail_app *app, str url);

// --- Writing (app_compose.c) ---------------------------------------------------------------------

// Opens the composer on draft (copied), from account, in place of any open.
void tmail_app_compose(struct tmail_app *app, size_t account, enum tmail_compose_kind kind,
                       const struct tmail_draft *draft);
void tmail_app_composer_close(struct tmail_app *app);
// c: a new message, from the account where you are.
void tmail_app_compose_new(struct tmail_app *app);
// r, a, f, and a draft opened: from the message, once its text is here.
void tmail_app_start_from(struct tmail_app *app, size_t account, str folder, uint32_t uid,
                          enum tmail_pending_kind kind);
// The same with its bytes, raw, read already.
void tmail_app_start_with(struct tmail_app *app, size_t i, str folder, uint32_t uid, str raw,
                          enum tmail_pending_kind kind);
void tmail_app_reply(struct tmail_app *app, enum tmail_pending_kind kind);
void tmail_app_pending_drop(struct tmail_app *app);
// A message's text downloaded (raw), or not (why): what a pending reply was waiting for.
void tmail_app_pending_downloaded(struct tmail_app *app, size_t i, str folder, uint32_t uid, bool found, str raw,
                                  str why);
void tmail_app_on_composer_key(struct tmail_app *app, struct tui_key_event key);
// What a send's y is for: the draft from account.
uint64_t tmail_app_send_print(const struct tmail_draft *draft, size_t account);
// Ctrl-s; confirmed (when has_confirmed) is what the user said yes to.
void tmail_app_send_message(struct tmail_app *app, bool has_confirmed, uint64_t confirmed);
// Ctrl-d: keeps what's written in Drafts and closes the composer.
void tmail_app_save_draft(struct tmail_app *app);
// The attach prompt's path.
void tmail_app_attach(struct tmail_app *app, str path);
// A paste into the composer: a file dropped on the window attaches it (outside the text).
void tmail_app_composer_paste(struct tmail_app *app, str pasted);

// o: the reader's links, to open or copy.
void tmail_app_pick_link(struct tmail_app *app);
// A and w: the reader's message's attachments, to open or save.
void tmail_app_pick_attachment(struct tmail_app *app);
// Enter, s, S or y (key) on the links or attachments picker p, taken from the app.
void tmail_app_picked(struct tmail_app *app, const struct tmail_picker *p, struct tui_key_event key);
// Saves attachment index of the reader's message, listed as listed, to the downloads folder; with
// open, into tuimail's own opened/ folder, then opens it (confirmed: said yes to).
void tmail_app_extract(struct tmail_app *app, uint32_t index, str listed, bool open, bool confirmed);
// Saves every attachment of the reader's message to the downloads folder, and says how many.
void tmail_app_extract_all(struct tmail_app *app);
void tmail_app_on_extracted(struct tmail_app *app, const struct tmail_app_event *e);
// Copies text to the clipboard, and says so.
void tmail_app_copy(struct tmail_app *app, str text);
void tmail_app_on_drafted(struct tmail_app *app, struct tmail_app_event *e);
void tmail_app_on_sent(struct tmail_app *app, struct tmail_app_event *e);
bool tmail_app_job_start(struct tmail_app *app, uint64_t id, void (*run)(void *arg), void *arg);
void tmail_app_job_done_post(struct platform_queue *q, uint64_t id);
// A folder's whole name, `Other Users/bob/Invoices` and not only `Invoices`: for questions, where
// whose folder it is matters. Appended.
void tmail_app_folder_path(const struct tmail_app *app, size_t i, str folder, struct buf *out);
// An agent's request from the queue: release_ready, else answered if agents are let in.
void tmail_app_on_agent_event(struct tmail_app *app, struct tmail_app_event *e);
// A folder of another user's, a shared or a public namespace (tmail_imap_foreign): agents see and
// change only the user's own.
bool tmail_app_foreign(const struct tmail_app *app, size_t i, str folder);
// The message an agent's id names, if it's still that one here (out's folder then owned by it).
// unreached (unless nullptr): whether that is as the mail can't be asked.
bool tmail_app_agent_key(struct tmail_app *app, str id, struct tmail_key *out, bool *unreached);
// An agent's id for a message, appended.
void tmail_app_agent_id(struct tmail_app *app, size_t i, str folder, uint32_t uid, struct buf *out);
// The account an agent names, by its name or address; false with why appended.
bool tmail_app_agent_account(const struct tmail_app *app, str name, size_t *out, struct buf *why);
// The folder of account i an agent names, by its role, server name or name: its server name
// appended to out; false with why appended.
bool tmail_app_agent_folder(const struct tmail_app *app, size_t i, str name, struct buf *out, struct buf *why);
// Whether folders (account and folder; uid unused), whose end here an agent's search came to, have mail on the
// server that isn't here yet.
bool tmail_app_older_coming(struct tmail_app *app, const struct tmail_keys *folders);

// --- The save (saved.c, ORD-707) ----------------------------------------------------------------
//
// Where the person was and what they were writing, kept by ix/save for a release or a crash
// (kb c-world-app-save-in-the-language), declared in gen/save/save.proto.

// Its name in the world's saves folder.
#define TMAIL_SAVE_APP "tuimail"

struct tmail_saving;
struct tmail_saved_save;
struct tmail_saved_settings;

// out from the app, all its own (strings, lists and submessages from a: lang_clear frees them).
void tmail_saved_fill(struct tmail_app *app, struct allocator *a, struct tmail_saved_save *out);
// Puts the app where s says, as far as what's here still holds it: an account or folder that is
// gone is all inboxes, a message that is gone none, and a reply's message that is gone isn't
// marked answered. Never fails.
void tmail_saved_restore(struct tmail_app *app, const struct tmail_saved_save *s);
// Opens the save (in the saves folder, or at path when it isn't empty) and restores what it
// holds; a save that can't be read is said and logged, and the app opens as it starts. Fails only
// when the file can't be opened (another tuimail holds it): the app then keeps none.
STATUS enum status tmail_saved_open(struct tmail_app *app, str path, struct error *err);
// A stopping spot: writes the save when it changed since the last one. A failure is said once.
void tmail_saved_checkpoint(struct tmail_app *app);
// A clean end: flushed and closed. With none open, nothing.
void tmail_saved_close(struct tmail_app *app);
// The agent listener a release handed across (ORD-728), now this process's and the caller's to
// listen on (tmail_agent_adopt) or close; -1 for none. Given once.
intptr_t tmail_saved_agents_taken(struct tmail_app *app);
// Takes the settings in force again, one having been changed on another PC while the window is open.
void tmail_saved_settings_again(struct tmail_app *app);
// A setting changed on the settings tab (the app's field already set), kept in the save from the
// next checkpoint, which this is. key is its name in Settings: preview, prefer_plain, mark_read,
// threads, confirm_delete, confirm_send, agents, confirm_agents; theme for the text.
void tmail_saved_set_bool(struct tmail_app *app, str key, bool value);
void tmail_saved_set_text(struct tmail_app *app, str key, str value);
void tmail_saved_set_notifications(struct tmail_app *app, enum tmail_notifications value);

#endif

// app_list.c: the list's cursor, what keys act on, and the keys' changes.
void tmail_app_account_tag(const struct tmail_app *app, size_t i, struct buf *out);
void tmail_app_select(struct tmail_app *app, size_t i);
bool tmail_app_role_of(const struct tmail_app *app, size_t account, str folder, enum tmail_folder_role *role);
// What a key acts on: the reader's message, else those marked (sorted), else the one selected.
void tmail_app_targets(const struct tmail_app *app, struct tmail_keys *out);
// keys by account and folder, in the order each first comes.
void tmail_app_grouped(const struct tmail_key *keys, size_t n, struct tmail_groups *out, struct allocator *a);
// Keeps the change the last key made in the store; false when there was none, or it failed (change_unkept).
bool tmail_app_keep_change(struct tmail_app *app, int64_t *id);
// False, with why said and nothing changed, when the messages can't be read now: z couldn't undo it.
bool tmail_app_change_flag(struct tmail_app *app, const struct tmail_key *keys, size_t n, enum tmail_flag_kind flag,
                           bool on);
void tmail_app_toggle_flag(struct tmail_app *app, enum tmail_flag_kind flag);
void tmail_app_pick_tag(struct tmail_app *app);
bool tmail_app_change_tag(struct tmail_app *app, const struct tmail_groups *groups, str tag, bool on, size_t *count);
void tmail_app_tag(struct tmail_app *app, const struct tmail_groups *groups, str tag, bool on);
// Undoes change; false (said why) when it can't be.
bool tmail_app_undo(struct tmail_app *app, const struct tmail_change *change);
void tmail_app_undo_last(struct tmail_app *app);
void tmail_app_pick_change(struct tmail_app *app);
void tmail_app_ask_next_delete(struct tmail_app *app);
void tmail_app_delete(struct tmail_app *app);
void tmail_app_move_to_role(struct tmail_app *app, enum tmail_folder_role role);
void tmail_app_pick_folder(struct tmail_app *app);
