// tuimail's own: what the app uses beside the engine (include/tuimail.h). The Rust's private
// modules, ported as the plan on ORD-362 goes.
#ifndef TMAIL_H
#define TMAIL_H

#include "tuimail.h"

#include "decl.h"
#include "tui.h"

// --- Sizes (size.c) -----------------------------------------------------------------------------

// a + b and a - b, a fault when they overflow: for the counter files' lengths and places.
size_t tmail_size_add(size_t a, size_t b);
size_t tmail_size_sub(size_t a, size_t b);

// --- Unicode's letters and case (unicode.c) -------------------------------------------------------

// Rust's char::is_alphanumeric: Unicode's Alphabetic or Numeric (Nd, Nl, No).
bool tmail_is_alphanumeric(uint32_t c);
// text in lower case, by Unicode's simple mappings, appended to out (Rust's str::to_lowercase,
// without its final sigma and its few one-to-many mappings: a listed difference).
void tmail_to_lower(str text, struct buf *out);

// --- Base64 (base64.c) --------------------------------------------------------------------------

// Standard (RFC 4648 §4, with padding) or URL-safe without padding (§5, as OAuth's PKCE).
enum tmail_base64 : uint8_t {
    tmail_base64_standard,
    tmail_base64_url,
};
void tmail_base64_encode(enum tmail_base64 alphabet, str bytes, struct buf *out);
// Appends the bytes; false when text isn't base64 of that alphabet (padding as it requires),
// leaving out as it was.
bool tmail_base64_decode(enum tmail_base64 alphabet, str text, struct buf *out);

// --- IMAP's modified UTF-7 (utf7.c) -------------------------------------------------------------

// A folder name as text, appended to out; false, appending nothing, when it isn't valid modified
// UTF-7 (it is then shown as the server sent it).
bool tmail_utf7_decode(str name, struct buf *out);
// name in modified UTF-7, appended to out.
void tmail_utf7_encode(str name, struct buf *out);

// --- Tags (tags.c) ------------------------------------------------------------------------------
//
// Words put on messages to sort them, spelled as Thunderbird spells its keywords: lower case,
// modified UTF-7, its first five tags ($label1 ...) by their names.

#define TMAIL_MAX_TAG 40
#define TMAIL_MAX_TAGS 20

// A tag as typed, made one (trimmed, lower case, spaces as -), appended to out; false when it has
// anything but letters, digits, - _ and ., is too long, or is a keyword that isn't a tag.
bool tmail_tag_normalize(str typed, struct buf *out);
// The keyword that puts tag on a message, appended; false when it isn't an atom.
bool tmail_tag_keyword(str tag, struct buf *out);
// Every keyword that shows as tag: what takes it off a message, and what finds it. out is
// emptied first.
void tmail_tag_keywords(str tag, struct tmail_bufs *out);
// The tag a keyword from the server shows as, appended; false when it isn't one.
bool tmail_tag_from_keyword(str keyword, struct buf *out);
// A message's tags from its keywords: sorted, each once, at most TMAIL_MAX_TAGS. out is emptied
// first.
void tmail_tags_from_keywords(const str *keywords, size_t count, struct tmail_bufs *out);
// Sorts tags, drops repeats, keeps the first TMAIL_MAX_TAGS.
void tmail_tags_tidy(struct tmail_bufs *tags);
// Tags as the cache keeps them, separated by spaces, appended.
void tmail_tags_to_stored(const struct tmail_bufs *tags, struct buf *out);
// Tags read back from the cache, checked again. out is emptied first.
void tmail_tags_from_stored(str stored, struct tmail_bufs *out);
// Whether keyword can go in an IMAP command as it is: an atom, printable ASCII without (){%*"\],
// at most 200 bytes.
bool tmail_is_atom(str keyword);
// The tag a search word asks for (tag:work), appended; false when it asks for none.
bool tmail_tag_searched(str word, struct buf *out);

// --- Conversations (threads.c) --------------------------------------------------------------------

// Replies deeper than this are drawn at this depth.
#define TMAIL_MAX_DEPTH 6

// What threading reads of a message: mail.rs's Summary's headers.
struct tmail_thread_in {
    str message_id;  // without the angle brackets
    str in_reply_to;
    str references;  // ids separated by spaces, oldest first
    int64_t date;    // Unix seconds
    str subject;
};

// Where a message goes in the list.
struct tmail_placed {
    size_t index;      // its place in what was given
    struct buf tree;   // ├─ └─ │ and spaces, two columns a level; empty for a conversation's first
    bool same_subject; // it answers a message with the same subject
};

struct tmail_placed_list {
    struct allocator *a;
    struct tmail_placed *items;
    size_t len;
    size_t cap;
};
void tmail_placed_list_drop(struct tmail_placed_list *list);

// Where each message arrived: a number for its account and folder, and its UID there.
struct tmail_arrived {
    size_t place;
    uint32_t uid;
};

// messages as threads: each conversation in turn, newest first. arrived may be shorter than
// messages (none at all for arrange). out is emptied first.
void tmail_threads_arrange(const struct tmail_thread_in *messages, size_t count, const struct tmail_arrived *arrived,
                           size_t arrived_count, struct tmail_placed_list *out);
// A subject without the Re: and Fwd: put before it, in lower case, appended.
void tmail_base_subject(str subject, struct buf *out);

// --- Icons (icons.c) ----------------------------------------------------------------------------

#define TMAIL_ICON_MODE(X) X(tmail_icon_mode_auto, "auto") X(tmail_icon_mode_nerd, "nerd") X(tmail_icon_mode_plain, "plain")
DECL_CHOICE(tmail_icon_mode, TMAIL_ICON_MODE);

struct tmail_icons {
    str logo, account, inbox, sent, drafts, trash, junk, archive, all, folder, flagged, unread, replied, attachment,
        search, loading, offline, compose;
};
extern const struct tmail_icons tmail_icons_nerd;
extern const struct tmail_icons tmail_icons_plain;
// The mode a word names (any case, trimmed); false when none.
bool tmail_icon_mode_parse(str s, enum tmail_icon_mode *out);
// The icons for mode. Auto is plain: the C reads nothing of the terminal (ORD-362, ORD-166).
struct tmail_icons tmail_icons_pick(enum tmail_icon_mode mode);

// --- Themes (theme.c) ---------------------------------------------------------------------------

#define TMAIL_THEME_DEFAULT "terminal"
#define TMAIL_THEME_COUNT 10

// What the UI paints, by role.
struct tmail_colors {
    struct buf name;
    struct tui_color bg, panel, selected, border, dim, subtext, text, red, warning, ok, accent, flagged, quote,
        quote_deeper, link, tag;
};
void tmail_colors_drop(struct tmail_colors *c);
// The built-in theme called id, else the default one.
void tmail_colors_named(str id, struct tmail_colors *out);
bool tmail_colors_eq(const struct tmail_colors *a, const struct tmail_colors *b);
// A built-in theme's id and its file's text, by place (0 to TMAIL_THEME_COUNT - 1).
str tmail_theme_id(size_t i);
str tmail_theme_text(size_t i);
// A theme file read; false when it isn't one with the whole palette.
bool tmail_colors_parse(str text, struct tmail_colors *out);
// A built-in theme's name ("Catppuccin Mocha"), by place.
str tmail_theme_name(size_t i);

#endif
