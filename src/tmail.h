// tuimail's own: what the app uses beside the engine (include/tuimail.h). The Rust's private
// modules, ported as the plan on ORD-362 goes.
#ifndef TMAIL_H
#define TMAIL_H

#include "tuimail.h"

#include "authclient.h"
#include "decl.h"
#include "sqlite_world.h"
#include "tui.h"

// --- Sizes (size.c) -----------------------------------------------------------------------------

// a + b and a - b, a fault when they overflow: for the counter files' lengths and places.
size_t tmail_size_add(size_t a, size_t b);
size_t tmail_size_sub(size_t a, size_t b);

// --- Unicode's letters and case (unicode.c) -------------------------------------------------------

// Rust's char::is_alphanumeric: Unicode's Alphabetic or Numeric (Nd, Nl, No).
bool tmail_is_alphanumeric(uint32_t c);
// text in lower case, appended to out: Rust's str::to_lowercase (uniseg_lowercase). Text that
// isn't UTF-8 has its ASCII letters alone lowered.
void tmail_to_lower(str text, struct buf *out);

// --- HTML read into a tree (htmlparse.c) -----------------------------------------------------------
//
// HTML from mail, read as a browser's parser reads it (html5ever, under html2text) in the rules
// mail needs: character references, comments, raw text, void elements, the end tags a browser
// supplies (p, li, dt and dd, table rows and cells, headings) and text and elements outside a
// table's cells moved before it. Nesting past TMAIL_HTML_MAX_OPEN is added flat.

#define TMAIL_HTML_NONE SIZE_MAX
#define TMAIL_HTML_MAX_OPEN 2100

enum tmail_hkind : uint8_t {
    tmail_hkind_document,
    tmail_hkind_element,
    tmail_hkind_text,
};

struct tmail_hnode {
    size_t parent, first, last, next; // TMAIL_HTML_NONE for none
    size_t at, len;                   // an element's name (lower case) or a text's text, in strings
    size_t attrs, nattrs;             // its attributes, in attrs
    enum tmail_hkind kind;
};

struct tmail_hattr {
    size_t name_at, name_len, value_at, value_len;
};

struct tmail_hattrs {
    struct allocator *a;
    struct tmail_hattr *items;
    size_t len;
    size_t cap;
};

// Node 0 is the document.
struct tmail_html_tree {
    struct allocator *a;
    struct tmail_hnode *items;
    size_t len;
    size_t cap;
    struct tmail_hattrs attrs;
    struct buf strings;
};

// html as a tree. out must own nothing.
void tmail_html_parse(str html, struct tmail_html_tree *out, struct allocator *a);
void tmail_html_tree_drop(struct tmail_html_tree *t);
// An element's name or a text node's text.
str tmail_hnode_str(const struct tmail_html_tree *t, size_t node);
// Whether node is an element called name.
bool tmail_hnode_is(const struct tmail_html_tree *t, size_t node, str name);
// An attribute's value (the first by that name); false when it has none.
bool tmail_hnode_attr(const struct tmail_html_tree *t, size_t node, str name, str *value);
// Windows-1252's character for a byte from 0x80 to 0x9F (the byte itself where it has none), as
// HTML reads &#128; to &#159; and mail reads cp1252.
uint32_t tmail_cp1252_high(uint8_t b);

// --- HTML laid out as text (htmltext.c) -------------------------------------------------------------
//
// html2text's layout (rich() and plain(), without table borders, too narrow laid out anyway):
// paragraphs apart by an empty line, headings after #, quotes after "> ", lists after "* " or
// their numbers, tables in columns as wide as their text asks, words wrapped to the width.

enum tmail_html_mark : uint8_t {
    tmail_html_mark_link,
    tmail_html_mark_image,
    tmail_html_mark_strong,
    tmail_html_mark_emphasis,
    tmail_html_mark_code,
    tmail_html_mark_preformat,
    tmail_html_mark_strikeout,
};

// What marks a piece: one mark, and the marks it is inside (parent), outermost last.
struct tmail_html_tag {
    size_t parent; // TMAIL_HTML_NONE for none
    size_t url;    // a link's, in urls
    enum tmail_html_mark mark;
};

struct tmail_html_piece {
    struct buf text;
    size_t tag; // TMAIL_HTML_NONE for unmarked
};

struct tmail_html_line {
    struct allocator *a;
    struct tmail_html_piece *items;
    size_t len;
    size_t cap;
};

struct tmail_html_lines {
    struct allocator *a;
    struct tmail_html_line *items;
    size_t len;
    size_t cap;
};

struct tmail_html_tags {
    struct allocator *a;
    struct tmail_html_tag *items;
    size_t len;
    size_t cap;
};

struct tmail_html_text {
    struct tmail_html_lines lines;
    struct tmail_html_tags tags;
    struct tmail_bufs urls;
};
void tmail_html_text_drop(struct tmail_html_text *t);
// html laid out width columns wide, marked (rich(), with no footnotes). out must own nothing.
void tmail_html_rich(str html, size_t width, struct tmail_html_text *out, struct allocator *a);
// html as plain text width columns wide, marked in text (*em*, **strong**, `code`, [link][1] and
// its address at the end), each line ending in \n; appended.
void tmail_html_plain(str html, size_t width, struct buf *out);

// --- A message read (mime.c): mail-parser 0.11's reading, the parts tuimail uses ------------------

// What a part holds (mail-parser's PartType).
enum tmail_mime_kind : uint8_t {
    tmail_mime_kind_text,
    tmail_mime_kind_html,
    tmail_mime_kind_binary,
    tmail_mime_kind_inline_binary,
    tmail_mime_kind_message,
    tmail_mime_kind_multipart,
};

// One header: its name and where its value is in its message's raw bytes (up to the line break
// that ends it, folded lines and all).
struct tmail_mime_header {
    size_t name_at;
    size_t name_len;
    size_t value_at;
    size_t end;
};

struct tmail_mime_headers {
    struct allocator *a;
    struct tmail_mime_header *items;
    size_t len;
    size_t cap;
};

struct tmail_mime_part {
    struct tmail_mime_headers headers;
    size_t offset_header;
    size_t offset_body;
    size_t offset_end;
    enum tmail_mime_kind kind;
    bool encoding_problem;
    struct buf data; // text and HTML as UTF-8, other parts' bytes; nothing for the others
    size_t nested;   // a message part's message, by its place in tmail_mime's messages
};

struct tmail_mime_parts {
    struct allocator *a;
    struct tmail_mime_part *items;
    size_t len;
    size_t cap;
};

struct tmail_sizes {
    struct allocator *a;
    size_t *items;
    size_t len;
    size_t cap;
};

struct tmail_mime_message {
    str raw; // its bytes: the caller's, or a decoded part's (tmail_mime's own)
    struct tmail_mime_parts parts;
    struct tmail_sizes text_body;
    struct tmail_sizes html_body;
    struct tmail_sizes attachments;
};

struct tmail_mime_messages {
    struct allocator *a;
    struct tmail_mime_message *items;
    size_t len;
    size_t cap;
};

// A message and the messages inside it.
struct tmail_mime {
    struct allocator *a;
    size_t top; // the message read, by its place in messages
    struct tmail_mime_messages messages;
    struct tmail_bufs owned; // the bytes of messages that were encoded inside another
};

// Reads raw (which must outlive out) as mail-parser's parse, or parse_headers when headers_only;
// false (out owning nothing) when it isn't a message at all.
bool tmail_mime_parse(str raw, bool headers_only, struct tmail_mime *out, struct allocator *a);
void tmail_mime_drop(struct tmail_mime *m);
// A part's bytes (mail-parser's contents): a message part's are its message's, headers and all.
str tmail_mime_contents(const struct tmail_mime *doc, const struct tmail_mime_part *part);
// A part as text (text_contents): text and HTML, and other parts whose bytes are UTF-8.
bool tmail_mime_text_contents(const struct tmail_mime *doc, const struct tmail_mime_part *part, str *out);

// A part's last header of that name (mail-parser's header lookup), or nullptr. name is lower case.
const struct tmail_mime_header *tmail_mime_header(const struct tmail_mime_part *part, str raw, str name);
// The header's value as written, folding and all (mail-parser's header_raw).
str tmail_mime_header_raw(const struct tmail_mime_header *h, str raw);

// Unstructured text (Subject), RFC 2047 words decoded; false when it's empty.
bool tmail_mime_text(const struct tmail_mime_header *h, str raw, struct buf *out);

struct tmail_mime_addr {
    struct buf name;
    struct buf address;
    bool has_name;
    bool has_address;
};

struct tmail_mime_addrs {
    struct allocator *a;
    struct tmail_mime_addr *items;
    size_t len;
    size_t cap;
};

// Address lists (From, To, List-Unsubscribe), groups flattened; out must own nothing.
void tmail_mime_addresses(const struct tmail_mime_header *h, str raw, struct tmail_mime_addrs *out,
                          struct allocator *a);
void tmail_mime_addrs_drop(struct tmail_mime_addrs *list);
// Message ids (Message-ID, In-Reply-To, References) as written between brackets; appended.
void tmail_mime_ids(const struct tmail_mime_header *h, str raw, struct tmail_bufs *out, struct allocator *a);
// The Date as Unix seconds; false when it doesn't read as one.
bool tmail_mime_date(const struct tmail_mime_header *h, str raw, int64_t *out);

struct tmail_mime_attr {
    struct buf name;
    struct buf value;
};

struct tmail_mime_attrs {
    struct allocator *a;
    struct tmail_mime_attr *items;
    size_t len;
    size_t cap;
};

struct tmail_mime_ctype {
    struct buf type; // lower case, as are attribute names
    struct buf subtype;
    bool has_subtype;
    struct tmail_mime_attrs attrs;
};

// Content-Type or Content-Disposition; false (out owning nothing) when it doesn't read as one.
bool tmail_mime_content_type(const struct tmail_mime_header *h, str raw, struct tmail_mime_ctype *out,
                             struct allocator *a);
void tmail_mime_ctype_drop(struct tmail_mime_ctype *ct);
// An attribute's value (mail-parser's first of that name), or false.
bool tmail_mime_attr(const struct tmail_mime_ctype *ct, str name, str *value);

// Bytes as UTF-8, each invalid sequence one U+FFFD (Rust's from_utf8_lossy); appended.
void tmail_utf8_lossy(str bytes, struct buf *out);
// Bytes in the named charset as UTF-8 (mail-parser's charset_decoder, then lossy UTF-8); appended.
void tmail_mime_charset(str charset, bool has_charset, str bytes, struct buf *out);

// --- Messages read for the list and the reader (mail.c) -------------------------------------------
//
// Everything here is from a message's sender, so all of it is cleaned (tmail_clean) and capped
// before it's shown or stored.

#define TMAIL_MAX_SUBJECT 400
#define TMAIL_MAX_NAME 120
// The longest address SMTP carries (RFC 5321's path less its brackets).
#define TMAIL_MAX_ADDRESS 254
#define TMAIL_MAX_ADDRESSES 2000
// The most HTML laid out, and plain text shown, in characters: past it the rest is cut, and said so.
#define TMAIL_MAX_HTML (2 << 20)
#define TMAIL_MAX_TEXT (4 << 20)
// The deepest nesting of HTML laid out as such; deeper is shown as its text alone.
#define TMAIL_MAX_HTML_DEPTH 2000
// The longest link, and the most a message's text numbers.
#define TMAIL_MAX_LINK 4096
#define TMAIL_MAX_LINKS 1000
// List-Unsubscribe-Post's one click (RFC 8058).
#define TMAIL_ONE_CLICK "List-Unsubscribe=One-Click"

// A name and an address, as in From or To.
struct tmail_addr {
    struct buf name;
    struct buf addr;
};

struct tmail_addrs {
    struct allocator *a;
    struct tmail_addr *items;
    size_t len;
    size_t cap;
};
void tmail_addrs_drop(struct tmail_addrs *list);
// "Name <addr>", or the address alone; a name with a comma, @, brackets or the like is quoted, so it
// reads back as one name ("Doe, John" <john@x.y>). Appended.
void tmail_addr_display(const struct tmail_addr *x, struct buf *out);
// The name, else the address: what the list shows.
str tmail_addr_short(const struct tmail_addr *x);

// What the list needs of a message, from its headers.
struct tmail_summary {
    struct buf message_id; // without the angle brackets
    struct buf in_reply_to;
    struct buf references; // ids, separated by spaces, oldest first
    int64_t date;          // Unix seconds; 0 if the message has no date
    struct tmail_addr from;
    struct buf to; // "Name <addr>, …" lists
    struct buf cc;
    struct buf subject;
    bool attachments; // the message is multipart/mixed: it likely has attachments
};
void tmail_summary_init(struct tmail_summary *s, struct allocator *a);
void tmail_summary_drop(struct tmail_summary *s);
// The summary of a message from its headers (or the whole message); an empty one when it isn't a
// message. out is initialized here.
void tmail_summarize(str raw, struct tmail_summary *out, struct allocator *a);

struct tmail_attachment {
    uint32_t index;  // its place among the message's attachments (mail-parser's)
    struct buf name; // a file name safe to save under
    struct buf mime;
    size_t size;
};

struct tmail_attachments {
    struct allocator *a;
    struct tmail_attachment *items;
    size_t len;
    size_t cap;
};

// A whole message, parsed.
struct tmail_parsed {
    struct tmail_summary summary;
    struct tmail_addrs from;
    struct tmail_addrs reply_to;
    struct tmail_addrs to;
    struct tmail_addrs cc;
    struct buf text; // the plain-text bodies, joined
    bool has_text;
    bool flowed; // the text is format=flowed
    struct buf html;
    bool has_html;
    struct tmail_attachments attachments;
    struct buf unsubscribe; // List-Unsubscribe's first https or mailto link
    bool has_unsubscribe;
};
void tmail_parsed_init(struct tmail_parsed *p, struct allocator *a);
void tmail_parsed_drop(struct tmail_parsed *p);
// Parses a whole message; false when it isn't one at all. out is initialized here either way.
bool tmail_parse(str raw, struct tmail_parsed *out, struct allocator *a);

// How a message says it can be unsubscribed from: List-Unsubscribe's first https and mailto links
// (RFC 2369), and whether List-Unsubscribe-Post offers one click (RFC 8058). Only the head is read.
struct tmail_unsubscribe {
    struct buf https;
    bool has_https;
    struct buf mailto;
    bool has_mailto;
    bool one_click;
};
// out is initialized here.
void tmail_unsubscribe_of(str raw, struct tmail_unsubscribe *out, struct allocator *a);
void tmail_unsubscribe_drop(struct tmail_unsubscribe *u);

// The bytes of attachment index and its safe file name, appended; false when there's none.
bool tmail_attachment(str raw, uint32_t index, struct buf *name, struct buf *data);
// A file name from a sender made safe to save under: no folders, no control or bidi characters, no
// leading dot or trailing dot and space, nothing Windows reserves, at most 120 characters with the
// extension kept. Appended.
void tmail_safe_file_name(str name, struct buf *out);
// A message id tuimail keeps and sends back: no spaces, brackets or control characters.
bool tmail_valid_id(str id);
// The Bcc addresses of raw, kept as tmail_parse keeps To's; appended (none when it isn't a message).
void tmail_bcc_of(str raw, struct tmail_addrs *out, struct allocator *a);

// How a piece of a line is drawn.
enum tmail_role_kind : uint8_t {
    tmail_role_text,
    tmail_role_quote, // n: 1 for >, 2 for > >…
    tmail_role_link,  // n: the link's number, into the body's links
    tmail_role_bold,
    tmail_role_italic,
    tmail_role_code,
    tmail_role_note, // what tuimail adds: "[image: …]", "(no text)"
};

struct tmail_role {
    enum tmail_role_kind kind;
    size_t n;
};
bool tmail_role_eq(struct tmail_role x, struct tmail_role y);

struct tmail_seg {
    struct buf text;
    struct tmail_role role;
};

// One line: its pieces.
struct tmail_segs {
    struct allocator *a;
    struct tmail_seg *items;
    size_t len;
    size_t cap;
};

struct tmail_body_lines {
    struct allocator *a;
    struct tmail_segs *items;
    size_t len;
    size_t cap;
};

// A message's text, laid out for a width.
struct tmail_body {
    struct allocator *a;
    struct tmail_body_lines lines;
    struct tmail_bufs links; // in order, each once: o lists them
    bool from_html;
};
void tmail_body_init(struct tmail_body *b, struct allocator *a);
void tmail_body_drop(struct tmail_body *b);
// Line i's text, plain; appended.
void tmail_body_line(const struct tmail_body *b, size_t i, struct buf *out);
// What link n says in the message ("Try it"), appended: nothing when it says nothing or looks like
// an address, since the list shows the real one beside it and a link's text can claim any site.
void tmail_body_link_text(const struct tmail_body *b, size_t n, struct buf *out);

// The message's text laid out width columns wide: the plain part, or the HTML laid out when there's
// no plain one or prefer_plain is off. out is initialized here.
void tmail_render(const struct tmail_parsed *p, size_t width, bool prefer_plain, struct tmail_body *out,
                  struct allocator *a);
// Plain text: lines wrapped to width, quoted lines marked by depth, links found and numbered.
void tmail_render_text(str source, size_t width, bool flowed, struct tmail_body *out, struct allocator *a);
// HTML laid out (tmail_html_rich): links numbered, bold and italics kept, pictures as their alt text.
void tmail_render_html(str html, size_t width, struct tmail_body *out, struct allocator *a);
// Where the first http, https or mailto URL in text starts and ends; false when there's none.
bool tmail_find_url(str text, size_t *start, size_t *end);
// A link tuimail will offer to open: http, https or mailto, no spaces or control characters.
bool tmail_usable_link(str url);
// Whether HTML nests deeper than TMAIL_MAX_HTML_DEPTH, counted as a parser nests its tags.
bool tmail_too_deep(str html);
// The message's text as plain lines, for quoting in a reply or a forward; appended.
void tmail_plain_text(const struct tmail_parsed *p, struct buf *out);
// text quoted for a reply: each line after "> "; appended.
void tmail_quote(str text, struct buf *out);
// A date for the list: the time today, "Mon 14:02" this week, "3 Oct" this year, else 2025-10-03;
// in local time, nothing for no date. Appended.
void tmail_short_date(int64_t timestamp, int64_t now, struct buf *out);
// A date in full, for a message's header: "Sat 11 Oct 2026 10:42"; appended.
void tmail_long_date(int64_t timestamp, struct buf *out);
// A size as people say it: 980 B, 12 KB, 3.4 MB; appended.
void tmail_size_said(size_t bytes, struct buf *out);

// --- Writing messages (mimewrite.c): mail-builder 1.0.0's output -------------------------------
//
// Each header is "Name: " and its value folded at 78 columns, ending in CRLF, as mail-builder writes
// it, so what tuimail sends is what the Rust sent.

// Text (Subject): RFC 2047 words when it needs them.
void tmail_mw_text(str name, str text, struct buf *out);
// Raw text, only folded.
void tmail_mw_raw(str name, str raw, struct buf *out);
// Message ids, each in angle brackets.
void tmail_mw_ids(str name, const str *ids, size_t n, struct buf *out);
// A date in UTC: "Sun, 11 Oct 2026 10:42:00 +0000".
void tmail_mw_rfc822_date(int64_t date, struct buf *out);
void tmail_mw_date(str name, int64_t date, struct buf *out);
// One mailbox (list false: mail-builder's Address::Address), or a list of them (Address::List). A
// name is written when it isn't empty.
void tmail_mw_addresses(str name, const struct tmail_addr *addrs, size_t n, bool list, struct buf *out);
// Bytes as base64 in lines of 76, each ending in CRLF.
void tmail_mw_base64_lines(str bytes, struct buf *out);

// A part with a body: its Content-Type (with charset=utf-8 when text, mail-builder's text body),
// Content-Disposition when an attachment, and the body in 7bit, quoted-printable or base64.
struct tmail_mw_leaf {
    str content_type;
    str body;
    bool text;
    bool attachment;
    str filename;
};
void tmail_mw_leaf(const struct tmail_mw_leaf *part, struct buf *out);
// multipart/mixed of parts, between boundary's lines.
void tmail_mw_mixed(str boundary, const struct tmail_mw_leaf *parts, size_t n, struct buf *out);

// --- Writing mail (compose.c) ---------------------------------------------------------------------

// The biggest attachment, and all of a message's together.
#define TMAIL_MAX_ATTACHMENT ((uint64_t)40 << 20U)
#define TMAIL_MAX_TOTAL ((uint64_t)60 << 20U)

// A file to send with the message: on this computer (path, read when the message is built), or
// bytes already in hand (a forwarded message's attachments, a draft's, a snapshot's).
struct tmail_draft_file {
    bool on_disk;
    struct buf path;
    struct buf name;
    struct buf mime;
    struct buf bytes;
};
void tmail_draft_file_init(struct tmail_draft_file *f, struct allocator *a);
void tmail_draft_file_drop(struct tmail_draft_file *f);
// A file on this computer read now, once: what's sent, kept in Sent and shown is these bytes,
// whatever the path names later. Only a plain file under TMAIL_MAX_ATTACHMENT. out is initialized
// here.
STATUS enum status tmail_draft_file_snapshot(str path, struct tmail_draft_file *out, struct allocator *a,
                                             struct error *err);
// Its name (a file's made safe: tmail_safe_file_name), appended.
void tmail_draft_file_name(const struct tmail_draft_file *f, struct buf *out);
uint64_t tmail_draft_file_size(const struct tmail_draft_file *f);
// A file's type, by its extension.
str tmail_mime_of(str name);

struct tmail_draft_files {
    struct allocator *a;
    struct tmail_draft_file *items;
    size_t len;
    size_t cap;
};

// A message being written: plain data, edited by the composer.
struct tmail_draft {
    struct buf to;
    struct buf cc;
    struct buf bcc;
    struct buf subject;
    struct buf body;
    struct buf in_reply_to;
    struct buf references; // ids separated by spaces
    struct tmail_draft_files files;
};
void tmail_draft_init(struct tmail_draft *d, struct allocator *a);
void tmail_draft_drop(struct tmail_draft *d);
// A digest of everything the message says, to tell whether it changed between being shown and
// being sent.
uint64_t tmail_draft_print(const struct tmail_draft *d);

// A message ready to go: its bytes, and the envelope (who it's from and every recipient, To, Cc
// and Bcc, each once), and everyone it's to, for address completion later.
struct tmail_built {
    struct buf raw;
    struct buf from;
    struct tmail_bufs rcpts;
    struct tmail_addrs to;
};
void tmail_built_init(struct tmail_built *b, struct allocator *a);
void tmail_built_drop(struct tmail_built *b);

// Addresses as typed: "Name <addr>, addr; ...". Each must be an address: false at the first that
// isn't, with it on one line appended to bad. out is initialized here, and empty on false.
bool tmail_parse_addresses(str input, struct tmail_addrs *out, struct buf *bad, struct allocator *a);
// 128 random bits as hex, appended; fails when the system's generator does (then nothing is sent).
STATUS enum status tmail_random_hex(struct buf *out, struct error *err);
// A new Message-ID at the sender's domain (else tuimail.invalid), random; appended.
STATUS enum status tmail_new_message_id(str from, struct buf *out, struct error *err);
// The message draft describes, from account, dated date. With keep_bcc the Bcc header stays (the
// copy in Sent or Drafts); the one sent never has it. out is initialized here.
STATUS enum status tmail_build(const struct tmail_draft *draft, const struct tmail_account *account, str message_id,
                               int64_t date, bool keep_bcc, struct tmail_built *out, struct allocator *a,
                               struct error *err);
// "Re: subject" and "Fwd: subject", without piling them up; appended.
void tmail_reply_subject(str subject, struct buf *out);
void tmail_forward_subject(str subject, struct buf *out);
// The signature after "-- ", if the account has one; appended.
void tmail_signature(const struct tmail_account *account, struct buf *out);
// A reply to parsed: to its Reply-To or sender; with all, also to its other recipients, never to
// the account itself. out is initialized here.
void tmail_reply(const struct tmail_parsed *parsed, const struct tmail_account *account, bool all,
                 struct tmail_draft *out, struct allocator *a);
// A forward of parsed, its text below and its attachments (from raw) attached again.
void tmail_forward(const struct tmail_parsed *parsed, str raw, const struct tmail_account *account,
                   struct tmail_draft *out, struct allocator *a);
// A draft saved earlier, to write on: its fields, text and attachments.
void tmail_from_saved(const struct tmail_parsed *parsed, str raw, struct tmail_draft *out, struct allocator *a);

// --- The cache (store.c): tuimail.db -------------------------------------------------------------
//
// What tuimail keeps between runs, in tuimail.db (SQLite) in the data folder: each account's
// folders, the headers of their messages, the messages opened (so they read offline), for POP3
// accounts the mail itself, the addresses written to, and the changes made, to undo. It never leaves
// this computer. Its tables and columns are the Rust's, so either opens the other's cache. Every
// failure is classed as the store's, with SQLite's extended result code when it has one. Lists
// given to fill are emptied first, and take a when they have no allocator yet.

// Messages bigger than this aren't kept: they're fetched again to read.
#define TMAIL_MAX_KEPT_BODY ((size_t)25 << 20U)
// Changes are kept this long (seconds), and at most TMAIL_MAX_CHANGES.
#define TMAIL_KEEP_CHANGES_FOR ((int64_t)30 * 24 * 3600)
#define TMAIL_MAX_CHANGES 1000

// What a folder is for, from the server's SPECIAL-USE attributes or its name; in the sidebar's
// order. none is the Rust's None.
enum tmail_folder_role : uint8_t {
    tmail_folder_inbox,
    tmail_folder_drafts,
    tmail_folder_sent,
    tmail_folder_archive,
    tmail_folder_all,
    tmail_folder_flagged,
    tmail_folder_junk,
    tmail_folder_trash,
    tmail_folder_none,
};
// "inbox", "drafts" ...; empty for none.
str tmail_folder_role_name(enum tmail_folder_role role);
// A role from its name; none for any other.
enum tmail_folder_role tmail_folder_role_parse(str name);

struct tmail_folder {
    struct buf name;      // the name on the server (modified UTF-7 for IMAP), used in commands
    struct buf shown;     // the name as shown
    struct buf delimiter; // when has_delimiter
    bool has_delimiter;
    enum tmail_folder_role role;
    bool selectable;
    uint32_t unread;
    uint32_t total;
};
struct tmail_folders {
    struct allocator *a;
    struct tmail_folder *items;
    size_t len;
    size_t cap;
};
void tmail_folder_init(struct tmail_folder *f, struct allocator *a);
void tmail_folder_drop(struct tmail_folder *f);
void tmail_folders_drop(struct tmail_folders *list);
// Folders in the order the sidebar shows them: the inbox, then folders with a role in the role's
// order, then the rest by name (lower case); folders alike keep their order.
void tmail_sort_folders(struct tmail_folder *folders, size_t n);

// What's kept of a folder's state on the server, for the next sync: every message with a UID from
// low to high is in the cache.
struct tmail_known {
    uint32_t uidvalidity;
    uint32_t low;
    uint32_t high;
};

struct tmail_flags {
    struct tmail_bufs tags; // sorted
    bool seen;
    bool flagged;
    bool answered;
    bool draft;
};
void tmail_flags_drop(struct tmail_flags *f);

// A message's headers as fetched, to store.
struct tmail_header {
    struct tmail_summary summary;
    struct tmail_flags flags;
    uint32_t uid;
    uint32_t size;
};
void tmail_header_init(struct tmail_header *h, struct allocator *a);
void tmail_header_drop(struct tmail_header *h);

// A message in the list.
struct tmail_message {
    struct buf folder;
    struct tmail_summary summary;
    struct tmail_flags flags;
    struct buf preview; // the start of its text, once it's been downloaded
    uint32_t uid;
    uint32_t size;
};
struct tmail_messages {
    struct allocator *a;
    struct tmail_message *items;
    size_t len;
    size_t cap;
};
void tmail_message_drop(struct tmail_message *m);
void tmail_messages_drop(struct tmail_messages *list);

// New flags for a message cached.
struct tmail_uid_flags {
    uint32_t uid;
    struct tmail_flags flags;
};

struct tmail_u32s {
    struct allocator *a;
    uint32_t *items;
    size_t len;
    size_t cap;
};
void tmail_u32s_drop(struct tmail_u32s *list);

// A message moved between folders kept here: its UID before and after.
struct tmail_moved {
    uint32_t from;
    uint32_t to;
};
struct tmail_moves {
    struct allocator *a;
    struct tmail_moved *items;
    size_t len;
    size_t cap;
};
void tmail_moves_drop(struct tmail_moves *list);

// Deletes for good still to make in one folder under one UIDVALIDITY.
struct tmail_pending_delete {
    struct buf folder;
    uint32_t uidvalidity;
    struct tmail_u32s uids;
};
struct tmail_pending_deletes {
    struct allocator *a;
    struct tmail_pending_delete *items;
    size_t len;
    size_t cap;
};
void tmail_pending_deletes_drop(struct tmail_pending_deletes *list);

// What a change did.
enum tmail_what : uint8_t {
    tmail_what_seen,    // marked read (on) or unread
    tmail_what_flagged, // starred (on) or not
    tmail_what_tag,     // a tag put on (on) or taken off
    tmail_what_move,    // moved: each message says where to
};

// A message a change changed.
struct tmail_changed {
    struct buf account;
    struct buf folder;
    uint32_t uidvalidity; // what uid meant when it was changed
    uint32_t uid;
    struct buf message_id; // how a moved message is found again
    bool had;              // it had the flag or tag before
    // Moves: the folder it went to, and its UID there if known (folders kept here: never given to
    // another message there).
    struct buf moved_to;
    uint32_t new_uid;
    // Moves on the server: the folder's UIDVALIDITY and UIDNEXT just before (its UID there is at
    // least that), once the server has made the move (0 until then), and its size, to know it again.
    uint32_t moved_uidvalidity;
    uint32_t moved_floor;
    uint32_t size;
};
struct tmail_changed_list {
    struct allocator *a;
    struct tmail_changed *items;
    size_t len;
    size_t cap;
};
void tmail_changed_init(struct tmail_changed *c, struct allocator *a);
void tmail_changed_drop(struct tmail_changed *c);

// A change made to mail (a star, read or unread, a tag, a move), kept so it can be listed and
// undone.
struct tmail_change {
    int64_t id;     // 0 until it's kept
    int64_t at;     // Unix seconds
    struct buf who; // who made it: empty for you, else the program's name
    enum tmail_what what;
    bool on;
    struct buf tag; // tmail_what_tag's
    struct tmail_changed_list messages;
    bool undone;
};
struct tmail_changes {
    struct allocator *a;
    struct tmail_change *items;
    size_t len;
    size_t cap;
};
void tmail_change_init(struct tmail_change *c, struct allocator *a);
void tmail_change_drop(struct tmail_change *c);
void tmail_changes_drop(struct tmail_changes *list);

// What tmail_store_find keeps of what it finds, besides its words.
struct tmail_narrow {
    int64_t until; // only messages dated at or before this (Unix seconds), when has_until
    bool has_until;
    bool unread_only;
    bool starred_only;
};

struct tmail_store {
    sqlite3 *db;
};

// The cache at path, made if missing (readable by its owner alone), not through a link, its
// tables made or brought up to date, and changes past TMAIL_KEEP_CHANGES_FOR dropped.
STATUS enum status tmail_store_open(str path, struct tmail_store *out, struct tmail_err *err);
// A cache that lives only in memory: the demo's, and tests'.
void tmail_store_in_memory(struct tmail_store *out);
void tmail_store_close(struct tmail_store *s);
// The tables, as SQL; and what a cache made by an older tuimail lacks, added (for tests).
extern const char tmail_store_schema[];
STATUS enum status tmail_store_migrate(struct tmail_store *s, struct tmail_err *err);

// Folders.
STATUS enum status tmail_store_folders(struct tmail_store *s, str account, struct tmail_folders *out,
                                       struct allocator *a, struct tmail_err *err);
// Replaces the account's folder list; folders gone from the server go, with their messages.
STATUS enum status tmail_store_set_folders(struct tmail_store *s, str account, const struct tmail_folder *folders,
                                           size_t n, struct tmail_err *err);
STATUS enum status tmail_store_set_counts(struct tmail_store *s, str account, str folder, uint32_t unread,
                                          uint32_t total, struct tmail_err *err);
// A folder's unread and total messages from what's cached.
STATUS enum status tmail_store_count(struct tmail_store *s, str account, str folder, uint32_t *unread,
                                     uint32_t *total, struct tmail_err *err);
// Zeros for a folder not kept.
STATUS enum status tmail_store_known(struct tmail_store *s, str account, str folder, struct tmail_known *out,
                                     struct tmail_err *err);
STATUS enum status tmail_store_set_known(struct tmail_store *s, str account, str folder, struct tmail_known known,
                                         struct tmail_err *err);
// Forgets a folder's messages: its UIDs mean other messages now.
STATUS enum status tmail_store_reset_folder(struct tmail_store *s, str account, str folder, struct tmail_err *err);

// Messages. A folder's, newest first.
STATUS enum status tmail_store_messages(struct tmail_store *s, str account, str folder, size_t limit,
                                        struct tmail_messages *out, struct allocator *a, struct tmail_err *err);
// One message; *found false when it isn't cached (out then owns nothing).
STATUS enum status tmail_store_message(struct tmail_store *s, str account, str folder, uint32_t uid,
                                       struct tmail_message *out, bool *found, struct allocator *a,
                                       struct tmail_err *err);
// The account's messages whose sender, recipients, subject or text contain every word of query
// (and that have the tag of every tag: word), newest first; in *folder only if given.
STATUS enum status tmail_store_search(struct tmail_store *s, str account, const str *folder, str query, size_t limit,
                                      struct tmail_messages *out, struct allocator *a, struct tmail_err *err);
// The account's messages, newest first, in *folder only if given: with a query, those search
// finds (none if it has no words), else all of them; and only those narrow lets through.
STATUS enum status tmail_store_find(struct tmail_store *s, str account, const str *folder, const str *query,
                                    struct tmail_narrow narrow, size_t limit, struct tmail_messages *out,
                                    struct allocator *a, struct tmail_err *err);
// Adds fetched headers, or updates the flags of those already there.
STATUS enum status tmail_store_add_headers(struct tmail_store *s, str account, str folder,
                                           const struct tmail_header *headers, size_t n, struct tmail_err *err);
// Sets the flags of messages already cached.
STATUS enum status tmail_store_set_flags(struct tmail_store *s, str account, str folder,
                                         const struct tmail_uid_flags *flags, size_t n, struct tmail_err *err);
// Every tag on a cached message of these accounts, sorted, at most 500: the ones to offer.
STATUS enum status tmail_store_all_tags(struct tmail_store *s, const str *accounts, size_t n,
                                        struct tmail_bufs *out, struct allocator *a, struct tmail_err *err);
// The UIDs cached in folder from low to high.
STATUS enum status tmail_store_uids(struct tmail_store *s, str account, str folder, uint32_t low, uint32_t high,
                                    struct tmail_u32s *out, struct allocator *a, struct tmail_err *err);
STATUS enum status tmail_store_remove(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                      size_t n, struct tmail_err *err);
// A message kept, appended to out; *found false when it isn't.
STATUS enum status tmail_store_body(struct tmail_store *s, str account, str folder, uint32_t uid, struct buf *out,
                                    bool *found, struct tmail_err *err);
// Keeps a downloaded message, unless it's bigger than TMAIL_MAX_KEPT_BODY (then it's downloaded
// again to read). Its preview comes later (tmail_store_set_preview): making one may lay out HTML.
STATUS enum status tmail_store_save_body(struct tmail_store *s, str account, str folder, uint32_t uid, str raw,
                                         struct tmail_err *err);
// The start of a message's text, for the list.
STATUS enum status tmail_store_set_preview(struct tmail_store *s, str account, str folder, uint32_t uid,
                                           str preview, struct tmail_err *err);

// Folders kept here: POP3 mail, and its Sent, Drafts and Trash. Adds a whole message to one, under
// the next UID, never one the folder gave before; pop_id, if given, is remembered first.
STATUS enum status tmail_store_add_local(struct tmail_store *s, str account, str folder, str raw,
                                         const struct tmail_flags *flags, const str *pop_id, uint32_t *uid,
                                         struct tmail_err *err);
// Moves messages between folders kept here; the UIDs of those moved, before and after.
STATUS enum status tmail_store_move_local(struct tmail_store *s, str account, str from, const uint32_t *uids,
                                          size_t n, str to, struct tmail_moves *out, struct allocator *a,
                                          struct tmail_err *err);
// The POP3 ids of every message ever downloaded or skipped for the account.
STATUS enum status tmail_store_pop_seen(struct tmail_store *s, str account, struct tmail_bufs *out,
                                        struct allocator *a, struct tmail_err *err);
// Deletes for good on their way to the server, and those it has made.
STATUS enum status tmail_store_add_pending_deletes(struct tmail_store *s, str account, str folder,
                                                   uint32_t uidvalidity, const uint32_t *uids, size_t n,
                                                   struct tmail_err *err);
STATUS enum status tmail_store_done_deletes(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                            size_t n, struct tmail_err *err);
// The deletes still to make, by folder and UIDVALIDITY.
STATUS enum status tmail_store_pending_deletes(struct tmail_store *s, str account,
                                               struct tmail_pending_deletes *out, struct allocator *a,
                                               struct tmail_err *err);
// Remembers a POP3 id that wasn't downloaded; for many, in one write.
STATUS enum status tmail_store_pop_skip(struct tmail_store *s, str account, str pop_id, struct tmail_err *err);
STATUS enum status tmail_store_pop_skip_all(struct tmail_store *s, str account, const struct buf *pop_ids, size_t n,
                                            struct tmail_err *err);
// Marks these messages' POP3 ids to be deleted from the server at the next check; and lists them.
STATUS enum status tmail_store_mark_pop_removal(struct tmail_store *s, str account, str folder,
                                                const uint32_t *uids, size_t n, struct tmail_err *err);
STATUS enum status tmail_store_pop_removals(struct tmail_store *s, str account, struct tmail_bufs *out,
                                            struct allocator *a, struct tmail_err *err);
// Forgets POP3 ids the server no longer has (those not in keep).
STATUS enum status tmail_store_pop_forget(struct tmail_store *s, str account, const struct buf *keep, size_t n,
                                          struct tmail_err *err);
// Whether the account's mail has been checked before (an older cache counts if it remembers an
// id); and that it has.
STATUS enum status tmail_store_pop_checked(struct tmail_store *s, str account, bool *out, struct tmail_err *err);
STATUS enum status tmail_store_set_pop_checked(struct tmail_store *s, str account, struct tmail_err *err);

// Addresses, for completing To, Cc and Bcc. Remembers addresses written to (used) or seen; a name
// seen never replaces one known, nor does a name sent to an address already written to.
STATUS enum status tmail_store_remember(struct tmail_store *s, const struct tmail_addr *addrs, size_t n, bool used,
                                        int64_t now, struct tmail_err *err);
// Known addresses starting with prefix (or whose name has a word starting with it), the most
// written to first.
STATUS enum status tmail_store_complete(struct tmail_store *s, str prefix, size_t limit, struct tmail_addrs *out,
                                        struct allocator *a, struct tmail_err *err);

// Changes. Keeps one; its id. Those older than TMAIL_KEEP_CHANGES_FOR (from now), or past the
// newest TMAIL_MAX_CHANGES, go.
STATUS enum status tmail_store_add_change(struct tmail_store *s, const struct tmail_change *change, int64_t now,
                                          int64_t *id, struct tmail_err *err);
// The newest first, at most limit, none older than TMAIL_KEEP_CHANGES_FOR.
STATUS enum status tmail_store_changes(struct tmail_store *s, size_t limit, struct tmail_changes *out,
                                       struct allocator *a, struct tmail_err *err);
// The change with this id, if it's still kept (out then owns nothing when it isn't).
STATUS enum status tmail_store_change(struct tmail_store *s, int64_t id, struct tmail_change *out, bool *found,
                                      struct allocator *a, struct tmail_err *err);
// Where the server put messages a change moved: to's UIDVALIDITY and its UIDNEXT just before.
STATUS enum status tmail_store_set_moved(struct tmail_store *s, str account, str folder, uint32_t uidvalidity,
                                         const uint32_t *uids, size_t n, str to, uint32_t to_uidvalidity,
                                         uint32_t floor, struct tmail_err *err);
// Messages deleted for good: their Message-IDs go from the changes kept about them.
STATUS enum status tmail_store_forget_changed(struct tmail_store *s, str account, str folder, const uint32_t *uids,
                                              size_t n, struct tmail_err *err);
STATUS enum status tmail_store_set_undone(struct tmail_store *s, int64_t id, struct tmail_err *err);
// A cached message in folder with this Message-ID, the newest if several.
STATUS enum status tmail_store_message_with_id(struct tmail_store *s, str account, str folder, str message_id,
                                               struct tmail_message *out, bool *found, struct allocator *a,
                                               struct tmail_err *err);
// Forgets everything about an account: it was removed.
STATUS enum status tmail_store_forget_account(struct tmail_store *s, str account, struct tmail_err *err);

// The start of a message's text for the list: one line, signature and quotes left out; appended.
void tmail_preview(str text, struct buf *out);
// The preview of a whole message, appended (lays out HTML: not on a small stack).
void tmail_preview_of(str raw, struct buf *out);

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

// --- Settings (settings.c) ----------------------------------------------------------------------
//
// settings.toml in the data folder. Every setting may be missing, and takes its default.

// How new mail is announced (notify.rs's Notifications): auto, off, the bell, or a terminal's
// notification code. Inside the world it goes as Notify (ORD-362).
#define TMAIL_NOTIFICATIONS(X)                                                                                     \
    X(tmail_notifications_auto, "auto")                                                                            \
    X(tmail_notifications_off, "off")                                                                              \
    X(tmail_notifications_bell, "bell")                                                                            \
    X(tmail_notifications_osc9, "osc9")                                                                            \
    X(tmail_notifications_osc777, "osc777")                                                                        \
    X(tmail_notifications_osc99, "osc99")
DECL_CHOICE(tmail_notifications, TMAIL_NOTIFICATIONS);

// The most messages agents change in an hour by default (agent.rs's CHANGES_PER_HOUR).
#define TMAIL_CHANGES_PER_HOUR 300

// editor is read and kept, never used: Ctrl-e's outside editor is gone (ORD-362, ORD-166).
#define TMAIL_SETTINGS(X)                                                                                          \
    X(string, theme, "theme")                                                                                      \
    X(choice(tmail_icon_mode), icons, "icons")                                                                     \
    X(choice(tmail_notifications), notifications, "notifications")                                                \
    X(bool, preview, "preview")                                                                                    \
    X(bool, prefer_plain, "prefer_plain")                                                                          \
    X(bool, mark_read, "mark_read")                                                                                \
    X(bool, threads, "threads")                                                                                    \
    X(bool, confirm_delete, "confirm_delete")                                                                      \
    X(bool, confirm_send, "confirm_send")                                                                          \
    X(u32, check_minutes, "check_minutes")                                                                         \
    X(u32, fetch_count, "fetch_count")                                                                             \
    X(u16, sidebar_width, "sidebar_width")                                                                         \
    X(opt(string), downloads, "downloads")                                                                         \
    X(bool, agents, "agents")                                                                                      \
    X(bool, confirm_agents, "confirm_agents")                                                                      \
    X(usize, agent_changes_per_hour, "agent_changes_per_hour")                                                     \
    X(list(string), editor, "editor")                                                                              \
    X(string, session, "session")
DECL_RECORD(tmail_settings, TMAIL_SETTINGS);

// The defaults. out must own nothing.
void tmail_settings_init(struct tmail_settings *out, struct allocator *a);
bool tmail_settings_eq(const struct tmail_settings *x, const struct tmail_settings *y);
// The settings (defaults when there's no file), and the names in the file tuimail doesn't know,
// in the file's sorted order. out and unknown must own nothing.
STATUS enum status tmail_settings_load_checked(str path, struct tmail_settings *out, struct tmail_bufs *unknown,
                                               struct allocator *a, struct error *err);
// How often to look for new mail, in seconds: check_minutes from 1 to a day.
uint64_t tmail_settings_check_every(const struct tmail_settings *s);
// How many messages a folder starts with: 20 to 5000.
uint32_t tmail_settings_fetch_count(const struct tmail_settings *s);
// How many messages agents may change in an hour: 1 to 100,000.
size_t tmail_settings_agent_changes_per_hour(const struct tmail_settings *s);
// The sidebar's width: 16 to 50 columns.
uint16_t tmail_settings_sidebar_width(const struct tmail_settings *s);
// Where attachments go: the setting when it's a full path, else the Downloads folder in the home
// folder when there is one, else home. Appended; false when there's no home either.
bool tmail_settings_downloads(const struct tmail_settings *s, struct buf *out);
// Sets one setting in settings.toml as the file is now, keeping what else it holds, and reads the
// settings it then holds into out (which must own nothing). A file that doesn't read is left
// alone. value is taken (left empty).
STATUS enum status tmail_settings_save_one(str path, str key, struct decl_toml_value *value,
                                           struct tmail_settings *out, struct allocator *a, struct error *err);
// settings.toml in data_dir, appended to out.
void tmail_settings_path(str data_dir, struct buf *out);

// --- POP3 (pop3.c) ---------------------------------------------------------------------------------
//
// pop3.rs: a POP3 session over a connection (net.c) or a test's io, every answer read with a time
// limit and capped.

// The most messages a POP3 listing may name.
#define TMAIL_POP3_MAX_IDS 100'000u

// What a failed call was, beyond its class: what the worker must tell apart.
enum tmail_pop3_failure : uint8_t {
    tmail_pop3_failed,      // anything else
    tmail_pop3_too_big,     // "the message is too big": read to its end, the session still in step
    tmail_pop3_bad_message, // "a message has a line too long to read": the session must end
};

struct tmail_pop3 {
    struct tmail_reader reader;
    struct tmail_bufs capabilities; // what CAPA said, upper case
    struct tmail_conn *conn;        // the connection, when tmail_pop3_connect made it
    enum tmail_pop3_failure failure;
};

// A session on io (borrowed while it lives).
void tmail_pop3_init(struct tmail_pop3 *p, struct tmail_io io);
// Ends it without a word to the server, closing its connection if it has one.
void tmail_pop3_drop(struct tmail_pop3 *p);
// The server's first line, which must be +OK. A -ERR is "the POP3 server said: ..." (class
// server_refused); anything else "the server isn't speaking POP3" (protocol).
STATUS enum status tmail_pop3_greeting(struct tmail_pop3 *p, struct tmail_err *err);
// CAPA, remembered; servers that don't know it have none.
STATUS enum status tmail_pop3_capa(struct tmail_pop3 *p, struct tmail_err *err);
// Logs in with a password or, for tmail_auth_oauth2, a token. A -ERR is "the server refused the
// login: ..." (class login_refused), unless the server says it can't let anyone in now ([IN-USE],
// [LOGIN-DELAY], [SYS/...]): then it stays server_refused, and the password isn't forgotten.
STATUS enum status tmail_pop3_login(struct tmail_pop3 *p, str user, str secret, enum tmail_auth auth,
                                    struct tmail_err *err);

struct tmail_pop3_id {
    uint32_t n;
    struct buf id;
};
struct tmail_pop3_ids {
    struct allocator *a;
    struct tmail_pop3_id *items;
    size_t len;
    size_t cap;
};
void tmail_pop3_ids_drop(struct tmail_pop3_ids *ids);
// Each message's number and unique id (UIDL), appended: an id that isn't one RFC 1939 allows, or a
// number or id already listed, is left out; more than TMAIL_POP3_MAX_IDS fails.
STATUS enum status tmail_pop3_uidl(struct tmail_pop3 *p, struct tmail_pop3_ids *out, struct tmail_err *err);

struct tmail_pop3_size {
    uint32_t n;
    uint64_t size;
};
struct tmail_pop3_sizes {
    struct allocator *a;
    struct tmail_pop3_size *items;
    size_t len;
    size_t cap;
};
// Each message's number and size (LIST), appended.
STATUS enum status tmail_pop3_list(struct tmail_pop3 *p, struct tmail_pop3_sizes *out, struct tmail_err *err);
// Message n, whole, at most max bytes, its dot-stuffing taken out and its lines ending in CRLF,
// appended to out. One over max is read to its end and fails as tmail_pop3_too_big.
STATUS enum status tmail_pop3_retr(struct tmail_pop3 *p, uint32_t n, size_t max, struct buf *out,
                                   struct tmail_err *err);
// Asks for TLS (STLS); the caller then starts it on the connection. Anything the server sent along
// with its answer is refused: it can't be injected before TLS.
STATUS enum status tmail_pop3_stls(struct tmail_pop3 *p, struct tmail_err *err);
// Marks message n to be deleted when the session ends (tmail_pop3_quit).
STATUS enum status tmail_pop3_dele(struct tmail_pop3 *p, uint32_t n, struct tmail_err *err);
// Ends the session: messages marked with DELE go now. The session is still dropped after.
STATUS enum status tmail_pop3_quit(struct tmail_pop3 *p, struct tmail_err *err);
// Connects, starts TLS (STLS if asked), reads the capabilities and logs in: a session owning its
// connection. On failure *p owns nothing.
STATUS enum status tmail_pop3_connect(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                                      struct tmail_pop3 *p, struct tmail_err *err);

// --- SMTP (smtp.c) ---------------------------------------------------------------------------------
//
// smtp.rs: sending, over a connection (net.c) or a test's io. EHLO says [127.0.0.1], so no host
// name goes in Received headers; a login only where EHLO offers AUTH.

struct tmail_smtp {
    struct tmail_reader reader;
    struct tmail_bufs extensions; // what EHLO said after its first line, upper case
    struct tmail_conn *conn;      // the connection, when tmail_smtp_open made it
};

void tmail_smtp_init(struct tmail_smtp *s, struct tmail_io io);
void tmail_smtp_drop(struct tmail_smtp *s);
// The server's greeting, which must be 220.
STATUS enum status tmail_smtp_greeting(struct tmail_smtp *s, struct tmail_err *err);
// EHLO [127.0.0.1], its extensions remembered.
STATUS enum status tmail_smtp_ehlo(struct tmail_smtp *s, struct tmail_err *err);
// Logs in: XOAUTH2 for a token, else PLAIN if offered or LOGIN isn't, else LOGIN. A refusal is "the
// server refused the login: ..." (login_refused), but a 4xx "the server can't log in now: ..."
// (smtp, its code): the password isn't wrong.
STATUS enum status tmail_smtp_login(struct tmail_smtp *s, str user, str secret, enum tmail_auth auth,
                                    struct tmail_err *err);
// Sends message from from to every address in to; each must be an address, and the server must
// take every one.
STATUS enum status tmail_smtp_send_mail(struct tmail_smtp *s, str from, const str *to, size_t to_len, str message,
                                        struct tmail_err *err);
// QUIT, its answer not waited on past its time limit nor checked.
STATUS enum status tmail_smtp_quit(struct tmail_smtp *s, struct tmail_err *err);
// message with every line ending in CRLF, a dot doubled where one starts a line, and the ending
// ".\r\n", appended to out.
void tmail_smtp_dot_stuffed(str message, struct buf *out);
// Connects, greets, starts TLS if asked, and logs in if the server offers AUTH: a session owning its
// connection. On failure *s owns nothing.
STATUS enum status tmail_smtp_open(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                                   struct tmail_smtp *s, struct tmail_err *err);
// Opens a session and quits it: the add-account form's check.
STATUS enum status tmail_smtp_check(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                                    struct tmail_err *err);
// Opens a session, sends, and quits; once the server has taken the message a failed QUIT is
// ignored, or the user would send it again.
STATUS enum status tmail_smtp_send(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                                   str from, const str *to, size_t to_len, str message, struct tmail_err *err);

// --- IMAP (imap.c) ---------------------------------------------------------------------------------
//
// imap.rs, with a client of tuimail's own in place of async-imap 0.12: logging in, listing folders,
// and the handful of commands tuimail sends, written as async-imap wrote them (tags A0001 on,
// strings quoted). Every command has a time limit, every response a cap; a connection that misses
// either is given up. A failure classed server_refused is the Rust's Said: the server said no to
// the command (NO, BAD), or tuimail wouldn't send it, and the connection is still fine. Any other
// failure leaves the session out of step: it is dropped.

// How long a command may take.
#define TMAIL_IMAP_TIMEOUT_MS 60'000u
// The biggest message downloaded to read.
#define TMAIL_IMAP_MAX_MESSAGE ((uint32_t)60 << 20U)

// What the server can do, from CAPABILITY.
struct tmail_imap_caps {
    bool idle;
    bool move;
    bool uidplus;
};

struct tmail_imap {
    struct tmail_reader reader;
    struct tmail_conn *conn; // the connection, when tmail_imap_connect made it
    uint64_t sent;           // tagged commands sent: the next is A<sent + 1>
    struct tmail_imap_caps caps;
};

// A session on io (borrowed while it lives).
void tmail_imap_init(struct tmail_imap *im, struct tmail_io io);
// Ends it without a word to the server, closing its connection if it has one.
void tmail_imap_drop(struct tmail_imap *im);
// Whether a failure is one where the server said no (or tuimail wouldn't ask): the session is
// still fine.
bool tmail_imap_said(const struct tmail_err *err);

// The server's greeting; shown is host:port, for the errors. A BYE is "<shown> isn't taking
// connections".
STATUS enum status tmail_imap_greeting(struct tmail_imap *im, str shown, struct tmail_err *err);
// STARTTLS, asked for; the caller then starts TLS on the connection and calls tmail_imap_restart.
STATUS enum status tmail_imap_starttls(struct tmail_imap *im, struct tmail_err *err);
// A new client over io: what the server sent before is dropped, and tags start again.
void tmail_imap_restart(struct tmail_imap *im, struct tmail_io io);
// Logs in (LOGIN, or AUTHENTICATE XOAUTH2 for a token) and reads the capabilities. A NO that says
// the password is wrong is "the server refused the login: ..." (login_refused); one that says the
// server can't let anyone in now (tmail_imap_wrong_password false) stays server_refused.
STATUS enum status tmail_imap_login(struct tmail_imap *im, str shown, str user, str secret, enum tmail_auth auth,
                                    struct tmail_err *err);
// Whether a NO to a login says the password is wrong, not that the server can't let anyone in now
// (RFC 5530's UNAVAILABLE, INUSE, SERVERBUG, LIMIT, or too many connections).
bool tmail_imap_wrong_password(str words);
// Connects, starts TLS (STARTTLS if asked) and logs in: a session owning its connection, its
// capabilities in im->caps. On failure *im owns nothing.
STATUS enum status tmail_imap_connect(const struct tmail_endpoint *e, str user, str secret, enum tmail_auth auth,
                                      struct tmail_imap *im, struct tmail_err *err);
// LOGOUT, waited on at most 5 s, and the session dropped.
void tmail_imap_logout(struct tmail_imap *im);

// The account's folders (at most 2000), with what each is for: accounts.toml's names, then the
// server's SPECIAL-USE marks, then usual names; one folder per role. out is emptied first.
STATUS enum status tmail_imap_folders(struct tmail_imap *im, const struct tmail_account *account,
                                      struct tmail_folders *out, struct tmail_err *err);
// Where a folder's role came from, the surest first.
enum tmail_role_from : uint8_t {
    tmail_role_from_setting,   // accounts.toml names it
    tmail_role_from_attribute, // the server marks it (SPECIAL-USE)
    tmail_role_from_name,      // its name is one a role usually has
    tmail_role_from_none,      // it has no role
};
// A folder in another user's, a shared or a public namespace, by its name as shown: never the
// account's own, so never one an agent acts on, nor a role.
bool tmail_imap_foreign(str shown, const str *delimiter);
// A folder's role from its LIST attributes, else its name (at the top, or right under INBOX or
// [Gmail]); none for another's folder. *from says how it was found.
enum tmail_folder_role tmail_imap_role_of(str raw, str shown, const str *delimiter, const str *attributes,
                                          size_t n, enum tmail_role_from *from);
// Folders accounts.toml names take their role from there.
void tmail_imap_apply_overrides(struct tmail_folder *folders, enum tmail_role_from *said, size_t n,
                                const struct tmail_account *account);
// One folder per role: the surest, the first listed of equals.
void tmail_imap_dedupe_roles(struct tmail_folder *folders, const enum tmail_role_from *said, size_t n);

// A folder's unread and total counts, from STATUS.
STATUS enum status tmail_imap_status(struct tmail_imap *im, str folder, uint32_t *unread, uint32_t *total,
                                     struct tmail_err *err);
// A folder's UIDVALIDITY and UIDNEXT, from STATUS (0 for what it doesn't say).
STATUS enum status tmail_imap_uid_next(struct tmail_imap *im, str folder, uint32_t *uidvalidity, uint32_t *uidnext,
                                       struct tmail_err *err);

// What SELECT says about a folder.
struct tmail_imap_selected {
    uint32_t uidvalidity;
    uint32_t exists;
    // New keywords can be kept on its messages (PERMANENTFLAGS has \*, or wasn't said).
    bool new_keywords;
    struct tmail_bufs keywords; // the keywords it keeps, as PERMANENTFLAGS lists them
};
void tmail_imap_selected_drop(struct tmail_imap_selected *s);
// Whether the folder keeps keyword on its messages, rather than only until the connection ends.
bool tmail_imap_selected_keeps(const struct tmail_imap_selected *s, str keyword);
// SELECT, or EXAMINE (read-only). out is initialized here.
STATUS enum status tmail_imap_select(struct tmail_imap *im, str folder, struct tmail_imap_selected *out,
                                     struct tmail_err *err);
STATUS enum status tmail_imap_examine(struct tmail_imap *im, str folder, struct tmail_imap_selected *out,
                                      struct tmail_err *err);

// The UIDs criteria finds, sorted, each once. out is emptied first.
STATUS enum status tmail_imap_search(struct tmail_imap *im, str criteria, struct tmail_u32s *out,
                                     struct tmail_err *err);
// A message a move put somewhere: its Message-ID without brackets, and its size (0 if not known).
struct tmail_imap_moved {
    str id;
    uint32_t size;
};
// The messages a move put in the selected folder, found again: for each, the lowest UID from floor
// on (the folder's UIDNEXT just before the move) with its whole Message-ID and size, each UID taken
// once; sorted. out is emptied first.
STATUS enum status tmail_imap_find_moved(struct tmail_imap *im, const struct tmail_imap_moved *moved, size_t n,
                                         uint32_t floor, struct tmail_u32s *out, struct tmail_err *err);
// UIDs written as IMAP sets, "1:5,7,9:12", at most 400 UIDs each. out is emptied first.
void tmail_imap_uid_sets(const uint32_t *uids, size_t n, struct tmail_bufs *out);
// The UIDs in a set tmail_imap_uid_sets wrote, sorted. out is emptied first.
void tmail_imap_set_uids(str set, struct tmail_u32s *out);

struct tmail_headers {
    struct allocator *a;
    struct tmail_header *items;
    size_t len;
    size_t cap;
};
void tmail_headers_drop(struct tmail_headers *list);
// The list's headers for these messages: only those asked for, not those marked deleted. Appended.
STATUS enum status tmail_imap_headers(struct tmail_imap *im, const uint32_t *uids, size_t n,
                                      struct tmail_headers *out, struct tmail_err *err);
// The UIDs of the messages at places start to end in the folder, sorted. out is emptied first.
STATUS enum status tmail_imap_uids_at(struct tmail_imap *im, uint32_t start, uint32_t end, struct tmail_u32s *out,
                                      struct tmail_err *err);

struct tmail_uid_flags_list {
    struct allocator *a;
    struct tmail_uid_flags *items;
    size_t len;
    size_t cap;
};
void tmail_uid_flags_list_drop(struct tmail_uid_flags_list *list);
// The flags of every message with a UID from low to high, not marked deleted. Appended.
STATUS enum status tmail_imap_flags(struct tmail_imap *im, uint32_t low, uint32_t high,
                                    struct tmail_uid_flags_list *out, struct tmail_err *err);
// A whole message, without marking it read, appended to out; *found false if it's gone. One bigger
// than TMAIL_IMAP_MAX_MESSAGE is refused, by the size the server gives and by the bytes that come.
STATUS enum status tmail_imap_body(struct tmail_imap *im, uint32_t uid, struct buf *out, bool *found,
                                   struct tmail_err *err);

// Which flag a key changes (the relay's FlagKind: its order is the wire's).
enum tmail_flag_kind : uint8_t {
    tmail_flag_seen,
    tmail_flag_flagged,
    tmail_flag_answered,
};
STATUS enum status tmail_imap_set_flag(struct tmail_imap *im, const uint32_t *uids, size_t n,
                                       enum tmail_flag_kind flag, bool on, struct tmail_err *err);
// Puts keywords on messages, or takes them off: the spellings of a tag (tmail_tag_keywords).
STATUS enum status tmail_imap_set_keywords(struct tmail_imap *im, const uint32_t *uids, size_t n,
                                           const struct buf *keywords, size_t count, bool on, struct tmail_err *err);
// Moves messages to to: MOVE where the server has it, else a copy and a delete.
STATUS enum status tmail_imap_move_to(struct tmail_imap *im, const uint32_t *uids, size_t n, str to,
                                      struct tmail_err *err);
// Deletes messages for good; *all false if some stay marked deleted on the server (without
// UIDPLUS, while another program's deletes are pending there).
STATUS enum status tmail_imap_delete(struct tmail_imap *im, const uint32_t *uids, size_t n, bool *all,
                                     struct tmail_err *err);
// Adds a message to folder (Sent, Drafts), marked \Seen and \Draft as flags says.
STATUS enum status tmail_imap_append(struct tmail_imap *im, str folder, str raw, const struct tmail_flags *flags,
                                     struct tmail_err *err);
// Makes a folder (Sent or Drafts, where the server has none).
STATUS enum status tmail_imap_create(struct tmail_imap *im, str folder, struct tmail_err *err);
// SEARCH criteria for messages whose headers or text have every word of query (at most 8), and the
// tag of every tag: word. Words are quoted; CHARSET UTF-8 is asked for when needed. Appended;
// false when query has no words.
bool tmail_imap_search_criteria(str query, struct buf *out);
// Waits (IDLE) for the selected folder to change, at most limit_ms: *changed if it did.
STATUS enum status tmail_imap_idle(struct tmail_imap *im, uint64_t limit_ms, bool *changed, struct tmail_err *err);

// --- Signing in, its pieces (oauth.c) ------------------------------------------------------------------

// A form's or query's name and value.
struct tmail_oauth_param {
    str name;
    str value;
};
// s percent-encoded: all but letters, digits and -._~ as %XX. Appended.
void tmail_oauth_encode(str s, struct buf *out);
// params as a query string or form body, appended.
void tmail_oauth_form(const struct tmail_oauth_param *params, size_t n, struct buf *out);
// A query's names and values (at most 50 pairs), percent-decoded with + as a space; a pair that
// doesn't decode to UTF-8 is left out. Pushed onto names and values.
void tmail_oauth_parse_query(str query, struct tmail_bufs *names, struct tmail_bufs *values);
// 32 random bytes, base64url without padding: a PKCE verifier, or a state. Appended.
STATUS enum status tmail_oauth_random_token(struct buf *out, struct tmail_err *err);
// PKCE's S256 challenge for verifier, appended.
STATUS enum status tmail_oauth_challenge(str verifier, struct buf *out, struct tmail_err *err);
// Listeners on both loopback addresses at one port (never a port another program holds on [::1],
// where a browser may take localhost), or on 127.0.0.1 alone where there's no IPv6 loopback: how
// many in *count, listeners[0] 127.0.0.1's.
STATUS enum status tmail_oauth_loopback(uint16_t *port, struct platform_tcp_listener listeners[2], size_t *count,
                                        struct tmail_err *err);
// What a request to the listener was.
enum tmail_oauth_return : uint8_t {
    tmail_oauth_not_ours, // another state, none, or no code: answered and passed over
    tmail_oauth_code,     // the sign-in's return: text has the code
    tmail_oauth_refused,  // the provider's refusal: text says it
};
// Reads one request from the browser and answers it. Fails when it isn't a request, or takes too
// long or too much.
STATUS enum status tmail_oauth_callback(struct tmail_io io, str state, enum tmail_oauth_return *answer, struct buf *text,
                                        struct tmail_err *err);
// The code the browser brings back with the state, waiting at most ms; the listening ends after.
STATUS enum status tmail_sign_in_code(struct tmail_sign_in *s, uint64_t ms, struct buf *code, struct tmail_err *err);
uint16_t tmail_sign_in_port(const struct tmail_sign_in *s);
str tmail_sign_in_state(const struct tmail_sign_in *s);
// Tokens from the token endpoint's answer, checked: the provider's refusal is classed by its error
// code alone (sign_in_again for invalid_grant), never its words.
STATUS enum status tmail_oauth_tokens_from(enum tmail_provider provider, uint16_t status, str body,
                                           struct tmail_tokens *out, struct tmail_err *err);

// --- What a worker is asked and says (worker.c) ----------------------------------------------------
//
// The Rust's worker::Request and Event, as plain data: each a kind and the fields its kinds use,
// the rest left empty. They cross the relay to the session as they are (relay.c), so their kinds'
// order is the wire's.

// What the app asks an account's worker to do.
enum tmail_request_kind : uint8_t {
    tmail_request_folders,   // list the folders and their counts
    tmail_request_sync,      // what's new in folder, and its flags since known (count: at most)
    tmail_request_older,     // up to count messages older than UID below
    tmail_request_body,      // a message, by uid
    tmail_request_flag,      // flag on or off on uids
    tmail_request_move,      // uids to to
    tmail_request_delete,    // uids, for good
    tmail_request_append,    // raw added to folder (made first if it isn't there), answered by id
    tmail_request_headers,   // the list's headers for uids
    tmail_request_move_back, // moved (Message-ID, size) from floor on back to to: an undo
    tmail_request_tag,       // tag on or off on uids
    tmail_request_search,    // query in folder
    tmail_request_pop,       // POP3: new mail (ids not in seen), remove deleted; a first check takes count
};
// A Message-ID and size a move put somewhere (the Rust's (String, u32)).
struct tmail_moved_id {
    struct buf id;
    uint32_t size;
};
struct tmail_moved_ids {
    struct allocator *a;
    struct tmail_moved_id *items;
    size_t len;
    size_t cap;
};
// The requests on UIDs carry uidvalidity, what the UIDs meant when they were taken (0: not known,
// no check): under another, nothing is done to them.
struct tmail_request {
    enum tmail_request_kind kind;
    enum tmail_flag_kind flag;
    bool on;          // flag, tag
    bool retry;       // append: a connection lost on the way doesn't fail it; it's made once back
    bool first_check; // pop
    uint32_t count;   // sync, older, pop
    uint32_t below;   // older
    uint32_t uid;     // body
    uint32_t uidvalidity;
    uint32_t floor; // move_back
    uint64_t id;    // append
    struct tmail_known known; // sync
    struct buf folder;
    struct buf to;    // move, move_back
    struct buf raw;   // append
    struct buf tag;   // tag
    struct buf query; // search
    struct tmail_flags flags;      // append
    struct tmail_u32s uids;        // flag, move, delete, headers, tag
    struct tmail_moved_ids moved;  // move_back
    struct tmail_bufs seen;        // pop
    struct tmail_bufs remove;      // pop
};
void tmail_request_init(struct tmail_request *r, enum tmail_request_kind kind, struct allocator *a);
void tmail_request_drop(struct tmail_request *r);
void tmail_request_copy(struct tmail_request *dst, const struct tmail_request *src, struct allocator *a);
// Whether it changes mail on the server: such a request isn't dropped while the connection is
// down, but made once it's back.
bool tmail_request_changes(const struct tmail_request *r);
// What it was, for an error message: "listing folders", "checking for mail" ...
str tmail_request_what(const struct tmail_request *r);

// Whether the account can be reached.
enum tmail_state_kind : uint8_t {
    tmail_state_connecting,
    tmail_state_online,
    tmail_state_offline,       // why
    tmail_state_need_password, // none is known, or the server refused it (refused)
};
struct tmail_state {
    enum tmail_state_kind kind;
    bool refused;
    struct buf why;
};

// What a check found (the Rust's Synced).
struct tmail_synced {
    struct buf folder;
    uint32_t uidvalidity;
    bool reset; // the folder's UIDs changed meaning: what's cached must go
    bool checked; // flags were fetched for checked_low to checked_high
    uint32_t checked_low;
    uint32_t checked_high;
    uint32_t low; // what's cached now runs from low to high
    uint32_t high;
    uint32_t unread;
    uint32_t total;
    struct tmail_headers new_headers;
    // The flags of every message from known.low to known.high; cached ones not in it were deleted
    // elsewhere.
    struct tmail_uid_flags_list flags;
};

// What a POP3 check found (the Rust's Popped).
struct tmail_popped {
    struct tmail_bufs new_ids; // new messages: their POP3 ids, and their text in new_raws
    struct tmail_bufs new_raws;
    struct tmail_bufs skipped;   // not downloaded (too big, older than a first check's share)
    struct tmail_bufs on_server; // every id the server still has
    struct tmail_bufs deleted;   // ids deleted from the server
    bool more;                   // more new mail is waiting: check again
};

// What a download (or the archive) gave: the bytes, nothing (it's gone), or a failure's words.
enum tmail_answer : uint8_t {
    tmail_answer_found,
    tmail_answer_gone,
    tmail_answer_failed,
};

// What a worker tells the app.
enum tmail_event_kind : uint8_t {
    tmail_event_state,
    tmail_event_folders,
    tmail_event_synced,
    tmail_event_older,      // folder, headers, low
    tmail_event_body,       // folder, uid, answer and bytes (the message, or the error)
    tmail_event_searched,   // folder, query, headers
    tmail_event_done,       // folder: the server did what was asked (a move)
    tmail_event_moved,      // folder, uidvalidity, uids, to, to_uidvalidity, floor
    tmail_event_moved_back, // folder, to, uids (moved back), asked
    tmail_event_deleted,    // folder, uids, all
    tmail_event_waiting,    // count: changes not on the server yet
    tmail_event_appended,   // folder, id, failed and error
    tmail_event_headers,    // folder, headers
    tmail_event_failed,     // what, error
    tmail_event_changed,    // folder: IDLE saw it change
    tmail_event_popped,
};
struct tmail_event {
    enum tmail_event_kind kind;
    enum tmail_answer answer; // body
    bool all;                 // deleted
    bool failed;              // appended: error says why
    uint32_t low;             // older
    uint32_t uid;             // body
    uint32_t uidvalidity;     // moved
    uint32_t to_uidvalidity;  // moved
    uint32_t floor;           // moved
    uint64_t id;              // appended
    uint64_t count;           // waiting; moved_back: how many were asked
    struct buf folder;
    struct buf to;    // moved, moved_back
    struct buf query; // searched
    struct buf bytes; // body
    struct buf what;  // failed
    struct buf error; // appended, failed
    struct tmail_u32s uids;
    struct tmail_state state;
    struct tmail_folders folders;
    struct tmail_headers headers;
    struct tmail_synced synced;
    struct tmail_popped popped;
};
void tmail_event_init(struct tmail_event *e, enum tmail_event_kind kind, struct allocator *a);
void tmail_event_drop(struct tmail_event *e);

// --- The relay's wire (relay.c) ----------------------------------------------------------------------
//
// What a PC and tuimail's session (romaine-life/tuimail-session, on the home cluster) say to each
// other over one WebSocket at TMAIL_RELAY_PATH: binary frames, one ToSession or FromSession each,
// postcard-encoded byte for byte as the Rust's relay::encode and decode (the session reads them):
// unsigned numbers as LEB128 varints, signed ones zigzagged first, lengths and enum variants as
// varints, a bool and an Option's tag as one byte, structs and tuples their fields in order.

// Where the relay is answered.
#define TMAIL_RELAY_PATH "/relay"
// How often a PC sends its token again (ms): renewing more often than the minute romaine-auth
// keeps a token for means a fresh one always arrives first, and it keeps the connection from
// looking idle.
#define TMAIL_TOKEN_EVERY_MS 30'000u
// The biggest message either side takes: a POP3 check's download with room for its framing.
#define TMAIL_RELAY_MAX_MESSAGE ((size_t)300 << 20U)

// What a PC tells the session.
enum tmail_to_session_kind : uint8_t {
    tmail_to_session_token,          // text: a new token, before the last runs out
    tmail_to_session_open,           // starts this PC's worker for account
    tmail_to_session_close,          // stops it
    tmail_to_session_request,        // request: what the PC's worker would have run
    tmail_to_session_send,           // id, text (from), to, raw: a message, answered by sent
    tmail_to_session_credential,     // text: what account signs in with (a refresh token, a password)
    tmail_to_session_retry,          // the account's sign-in tried again after a refusal (R)
    tmail_to_session_search_archive, // id, text (the query): answered by found
    tmail_to_session_read_archived,  // id, message: answered by archived
};
struct tmail_to_session {
    enum tmail_to_session_kind kind;
    uint64_t id;
    int64_t message;
    struct buf account;
    struct buf text;
    struct buf raw;
    struct tmail_bufs to;
    struct tmail_request request;
};
void tmail_to_session_init(struct tmail_to_session *m, enum tmail_to_session_kind kind, struct allocator *a);
// Wipes text first: a credential's secret.
void tmail_to_session_drop(struct tmail_to_session *m);

// A message the session's archive found.
struct tmail_place {
    struct buf account;
    struct buf folder;
    bool still; // it's still there
};
struct tmail_places {
    struct allocator *a;
    struct tmail_place *items;
    size_t len;
    size_t cap;
};
struct tmail_found {
    int64_t id;   // the archive's own, which read_archived asks for
    int64_t date; // Unix seconds; 0 if it has no date
    struct buf sender;
    struct buf subject;
    struct tmail_places places; // where it is or was
};
struct tmail_founds {
    struct allocator *a;
    struct tmail_found *items;
    size_t len;
    size_t cap;
};
void tmail_found_init(struct tmail_found *f, struct allocator *a);
void tmail_founds_drop(struct tmail_founds *list);

// What the session tells a PC.
enum tmail_from_session_kind : uint8_t {
    tmail_from_session_accounts, // accounts: the ids it serves, sent first
    tmail_from_session_event,    // account, event: what its worker for this PC said
    tmail_from_session_sent,     // account, id, failed and error
    tmail_from_session_found,    // id, failed and error, else found
    tmail_from_session_archived, // id, answer and bytes (the message, or the error)
};
struct tmail_from_session {
    enum tmail_from_session_kind kind;
    enum tmail_answer answer;
    bool failed;
    uint64_t id;
    struct buf account;
    struct buf error;
    struct buf bytes;
    struct tmail_bufs accounts;
    struct tmail_founds found;
    struct tmail_event event;
};
void tmail_from_session_init(struct tmail_from_session *m, enum tmail_from_session_kind kind, struct allocator *a);
void tmail_from_session_drop(struct tmail_from_session *m);

// A message as its frame's bytes, appended.
void tmail_relay_encode_to(const struct tmail_to_session *m, struct buf *out);
void tmail_relay_encode_from(const struct tmail_from_session *m, struct buf *out);
// A frame read back, into a message this initializes (owning nothing on failure); false when it
// isn't one ("not a relay message"). Bytes after the message are passed over, as postcard's
// from_bytes does.
bool tmail_relay_decode_to(str frame, struct tmail_to_session *out, struct allocator *a);
bool tmail_relay_decode_from(str frame, struct tmail_from_session *out, struct allocator *a);

// --- Workers (worker.c) ------------------------------------------------------------------------------
//
// One per account: a thread holding its connection that runs requests in order and reports events
// (the Rust's worker::spawn). Through tuimail's session (relay_pc.c) a worker is a forwarder.

// Where a worker's events go: event(self, e) takes e (drops it when done). Called on the worker's
// threads, or the link's, never after the worker is stopped.
struct tmail_sink {
    void *self;
    void (*event)(void *self, struct tmail_event *e);
};

// A sink that can be shut: once closed, events are dropped, and a call under way has ended. Counted.
struct tmail_gate;
struct tmail_gate *tmail_gate_new(struct tmail_sink sink);
struct tmail_gate *tmail_gate_ref(struct tmail_gate *g);
void tmail_gate_unref(struct tmail_gate *g);
// Hands e to the sink, or drops it once the gate is closed.
void tmail_gate_emit(struct tmail_gate *g, struct tmail_event *e);
void tmail_gate_close(struct tmail_gate *g);

struct tmail_requests {
    struct allocator *a;
    struct tmail_request *items;
    size_t len;
    size_t cap;
};
void tmail_requests_drop(struct tmail_requests *list);

// first and what else waits in queue (struct tmail_request items), moved into out in the order to
// run them: a download asked for twice runs once, and a check asked for again runs once, last.
void tmail_batch(struct tmail_request *first, struct platform_queue *queue, struct tmail_requests *out);
// Tells the app r failed with error ("offline": it couldn't be tried), as the event it waits for
// when it waits for one (a download, an append), else as failed.
void tmail_report_failure(const struct tmail_request *r, str error, struct tmail_gate *gate);
// Whether a failure is the password's: none known, or the server refused it.
bool tmail_needs_password(const struct tmail_err *err);
// A failure while connecting, sorted for the app (out made by tmail_event_init): a password
// wanted or refused, else offline and why.
void tmail_login_failed(const struct tmail_err *err, struct tmail_state *out);
// Waits at most ms for every worker's threads to end (they end on their own once stopped): false
// when some are still running.
bool tmail_workers_wait(uint64_t ms);
// Logs in to IMAP with what creds gives, remembering it once it worked, forgetting it if refused.
STATUS enum status tmail_imap_login_with(struct tmail_credentials *creds, const struct tmail_endpoint *e,
                                         struct tmail_imap *im, struct tmail_err *err);
// Sends raw to the n addresses in to as from, through smtp with creds's login.
STATUS enum status tmail_send(struct tmail_credentials *creds, const struct tmail_endpoint *smtp, str from,
                              const str *to, size_t n, str raw, struct tmail_err *err);

struct tmail_session_link;
struct tmail_worker;
// Starts the account's worker. It holds creds (a reference of its own) and owns trust (freed once
// its threads end; nullptr for the system's).
STATUS enum status tmail_worker_spawn(struct tmail_credentials *creds, struct netclient_tls_trust *trust,
                                      struct tmail_sink sink, struct tmail_worker **out, struct tmail_err *err);
// A forwarder to the session's worker for account, through link (its reference taken); gate taken.
struct tmail_worker *tmail_worker_remote(struct tmail_credentials *creds, struct netclient_tls_trust *trust,
                                         struct tmail_gate *gate, struct tmail_session_link *link, str account);
bool tmail_worker_is_remote(const struct tmail_worker *w);
struct tmail_credentials *tmail_worker_credentials(struct tmail_worker *w);
const struct tmail_endpoint *tmail_worker_incoming(const struct tmail_worker *w);
const struct tmail_endpoint *tmail_worker_smtp(const struct tmail_worker *w);
// Asks for r (moved in).
void tmail_worker_ask(struct tmail_worker *w, struct tmail_request *r);
// Stops it: nothing more reaches its sink, its connections are shut, and its threads end on their
// own. Lets go of the caller's handle.
void tmail_worker_stop(struct tmail_worker *w);
// Sends a message as the account: through its SMTP server, or the session. Blocks until done.
STATUS enum status tmail_worker_send(struct tmail_worker *w, str from, const str *to, size_t n, str raw,
                                     struct tmail_err *err);
// A password typed in tuimail, used from now on (by the session, through it).
void tmail_worker_use_password(struct tmail_worker *w, str secret);
// A sign-in made here (tokens moved in): through the session only its refresh token goes.
void tmail_worker_use_tokens(struct tmail_worker *w, struct tmail_tokens *tokens);
// A refresh token kept from before the session: the session's to use. Nothing for a local worker.
void tmail_worker_give_sign_in(struct tmail_worker *w, str refresh);
// The user asks to sign in again (R).
void tmail_worker_retry(struct tmail_worker *w);

// --- The PC's side of the relay (relay_client.c, relay_pc.c) -------------------------------------

// Where the session is: https://host[:port], or http:// to this computer only.
struct tmail_relay_address {
    struct buf host;
    uint16_t port;
    bool tls;
};
// Reads url into out (initialized here; nothing owned on failure).
STATUS enum status tmail_relay_address_parse(str url, struct tmail_relay_address *out, struct tmail_err *err);
void tmail_relay_address_drop(struct tmail_relay_address *a);

// Where tokens for the session come from: get(self, cancel, out, err) appends one to out, given up
// once cancel (nullptr for none) ends. Called on the link's and the connection's threads.
struct tmail_token_source {
    void *self;
    enum status (*get)(void *self, struct netclient_cancel *cancel, struct buf *out, struct tmail_err *err);
};

// What a connection hears: message(self, m) takes m; ended(self) once, when it ends. Called on the
// connection's thread.
struct tmail_relay_sink {
    void *self;
    void (*message)(void *self, struct tmail_from_session *m);
    void (*ended)(void *self);
};

// One connection to the session (the Rust's client::connect): the token at the upgrade, renewed
// every TMAIL_TOKEN_EVERY_MS by the connection's own thread, which also sends and reads. cancel
// (nullptr for none) ends the connecting, and later the connection, at once.
struct tmail_relay;
STATUS enum status tmail_relay_connect(const struct tmail_relay_address *address, struct tmail_token_source tokens,
                                       struct netclient_cancel *cancel, struct tmail_relay_sink sink,
                                       struct tmail_relay **out, struct tmail_err *err);
// Sends m (dropped here); false once the connection has ended.
bool tmail_relay_send(struct tmail_relay *r, struct tmail_to_session *m);
// Ends the connection (with a close message when it's still up), waits for its thread, frees it.
void tmail_relay_close(struct tmail_relay *r);

// The connection to the session every account shares (the Rust's pc::Link), connecting again
// after it's lost. Counted: each remote worker holds a reference.
struct tmail_session_link *tmail_session_link_start(const struct tmail_relay_address *address,
                                                    struct tmail_token_source tokens);
struct tmail_session_link *tmail_session_link_ref(struct tmail_session_link *l);
void tmail_session_link_unref(struct tmail_session_link *l);
// Stops it: what it's waiting for is cancelled, and once its thread has ended (at once), nothing more
// reaches a sink. Lets go of the caller's reference.
void tmail_session_link_stop(struct tmail_session_link *l);
// The account's worker through the link.
struct tmail_worker *tmail_session_link_spawn(struct tmail_session_link *l, struct tmail_credentials *creds,
                                              struct netclient_tls_trust *trust, struct tmail_sink sink);
void tmail_session_link_request(struct tmail_session_link *l, str account, struct tmail_request *r);
STATUS enum status tmail_session_link_send(struct tmail_session_link *l, str account, str from, const str *to,
                                           size_t n, str raw, struct tmail_err *err);
void tmail_session_link_credential(struct tmail_session_link *l, str account, str secret);
void tmail_session_link_retry(struct tmail_session_link *l, str account);
void tmail_session_link_close(struct tmail_session_link *l, str account);
// Searches the session's archive: found filled, or *failed and error says why.
void tmail_session_link_search_archive(struct tmail_session_link *l, str query, struct tmail_founds *found,
                                       bool *failed, struct buf *error);
// An archived message: *answer found (bytes the message), gone, or failed (bytes the error).
void tmail_session_link_read_archived(struct tmail_session_link *l, int64_t message, enum tmail_answer *answer,
                                      struct buf *bytes);
// How long getting one token may take.
#define TMAIL_TOKEN_FOR_MS 30'000u

// Asks for a token OpenBao signs for a home service role: authclient_home_token's shape.
typedef enum status tmail_home_token_fn(struct netclient_cancel *cancel, str role, struct authclient_credentials *c,
                                        struct authclient_error *err);
struct tmail_home_asker {
    tmail_home_token_fn *ask;
};
// The machine's own sign-in, through ix/auth-client (authclient_home_token).
extern const struct tmail_home_asker tmail_home_auth_client;

// Tokens for the session on a home PC: OpenBao's for the role tuimail, from asker (on a PC,
// &tmail_home_auth_client, which reuses the token it was given while more than a minute of it is
// left), each within TMAIL_TOKEN_FOR_MS. The Rust ran `romaine-auth home-token --role tuimail`;
// the C asks ix/auth-client itself, as romaine-auth does, and starts nothing (ORD-362, ORD-404).
struct tmail_token_source tmail_home_tokens(const struct tmail_home_asker *asker);

// --- AI agents' way to the mail (agent.c) ---------------------------------------------------------------
//
// `tuimail mcp` (mcp.c), the MCP server an agent starts, asks the open tuimail over a socket in the
// data folder, and tuimail answers (the app's side: tmail_agent_sink). A request is one line of
// JSON, at most 64 KB, and so is its answer (at most 4 MB). The socket is in the private data
// folder, made only the user's, and each side talks only to a process of the same user
// (platform_unix_peer_is_me). Not as the Rust (ORD-362): the socket is ix/platform's AF_UNIX socket
// on Windows too, where the Rust used a named pipe named by the path.

#define TMAIL_AGENT_SOCKET "agent.sock"
#define TMAIL_AGENT_DEMO_SOCKET "demo-agent.sock"
// The most messages one call names, and a search returns.
#define TMAIL_AGENT_MAX_IDS 50u
#define TMAIL_AGENT_MAX_RESULTS 50u
// How much of a message's text is returned, unless asked for less; the most that is.
#define TMAIL_AGENT_TEXT_CHARS 8'000u
#define TMAIL_AGENT_MAX_TEXT_CHARS 20'000u
// The hourly limits (the changes' is TMAIL_CHANGES_PER_HOUR, the setting's default).
#define TMAIL_AGENT_TRASH_PER_HOUR 100u
#define TMAIL_AGENT_DOWNLOADS_PER_HOUR 200u
#define TMAIL_AGENT_DOWNLOAD_BYTES_PER_HOUR (512ull << 20)
#define TMAIL_AGENT_SAVES_PER_HOUR 50u
#define TMAIL_AGENT_UNSUBSCRIBES_PER_HOUR 200u
#define TMAIL_AGENT_ARCHIVE_READS_PER_HOUR 200u
// How long a change waits for the user's `y` (ms).
#define TMAIL_AGENT_ASK_FOR_MS (5u * 60'000u)
// The longest request read, and answer.
#define TMAIL_AGENT_MAX_REQUEST (64u << 10)
#define TMAIL_AGENT_MAX_ANSWER (4u << 20)
// How long `tuimail mcp` waits for an answer: a little longer than a change waits for the user.
#define TMAIL_AGENT_ANSWER_WITHIN_MS (5u * 60'000u + 30'000u)
// Why `tuimail mcp` gets no answer.
#define TMAIL_AGENT_NOT_LISTENING                                                                                  \
    "tuimail isn't open, or its AI agents setting is off. Ask the user to open tuimail and turn on AI agents in "  \
    "its settings (O)."

// The calls' arguments (the Rust's FolderArgs and the rest), read as serde read them: unknown
// fields refused.
#define TMAIL_AGENT_FOLDER_ARGS(X) X(string, account, "account")
DECL_RECORD(tmail_agent_folder_args, TMAIL_AGENT_FOLDER_ARGS);
#define TMAIL_AGENT_SEARCH_ARGS(X)                                                                                 \
    X(opt(string), account, "account", .flags = DECL_OMIT_EMPTY)                                                   \
    X(opt(string), folder, "folder", .flags = DECL_OMIT_EMPTY)                                                     \
    X(opt(string), query, "query", .flags = DECL_OMIT_EMPTY)                                                       \
    X(bool, unread_only, "unread_only", .flags = DECL_DEFAULT)                                                     \
    X(bool, starred_only, "starred_only", .flags = DECL_DEFAULT)                                                   \
    X(opt(usize), limit, "limit", .flags = DECL_OMIT_EMPTY)                                                        \
    X(opt(string), next, "next", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(tmail_agent_search_args, TMAIL_AGENT_SEARCH_ARGS);
#define TMAIL_AGENT_READ_ARGS(X)                                                                                   \
    X(string, id, "id")                                                                                            \
    X(opt(usize), max_chars, "max_chars", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(tmail_agent_read_args, TMAIL_AGENT_READ_ARGS);
#define TMAIL_AGENT_SAVE_ARGS(X)                                                                                   \
    X(string, id, "id")                                                                                            \
    X(usize, index, "index")
DECL_RECORD(tmail_agent_save_args, TMAIL_AGENT_SAVE_ARGS);
#define TMAIL_AGENT_READ_FLAG_ARGS(X)                                                                              \
    X(list(string), ids, "ids")                                                                                    \
    X(bool, read, "read")
DECL_RECORD(tmail_agent_read_flag_args, TMAIL_AGENT_READ_FLAG_ARGS);
#define TMAIL_AGENT_STAR_ARGS(X)                                                                                   \
    X(list(string), ids, "ids")                                                                                    \
    X(bool, starred, "starred")
DECL_RECORD(tmail_agent_star_args, TMAIL_AGENT_STAR_ARGS);
#define TMAIL_AGENT_TAG_ARGS(X)                                                                                    \
    X(list(string), ids, "ids")                                                                                    \
    X(string, tag, "tag")                                                                                          \
    X(bool, on, "on")
DECL_RECORD(tmail_agent_tag_args, TMAIL_AGENT_TAG_ARGS);
#define TMAIL_AGENT_MOVE_ARGS(X)                                                                                   \
    X(list(string), ids, "ids")                                                                                    \
    X(string, folder, "folder")
DECL_RECORD(tmail_agent_move_args, TMAIL_AGENT_MOVE_ARGS);
#define TMAIL_AGENT_SPAM_ARGS(X)                                                                                   \
    X(list(string), ids, "ids")                                                                                    \
    X(bool, spam, "spam")
DECL_RECORD(tmail_agent_spam_args, TMAIL_AGENT_SPAM_ARGS);
#define TMAIL_AGENT_IDS_ARGS(X) X(list(string), ids, "ids")
DECL_RECORD(tmail_agent_ids_args, TMAIL_AGENT_IDS_ARGS);
#define TMAIL_AGENT_ARCHIVE_SEARCH_ARGS(X)                                                                         \
    X(string, query, "query")                                                                                      \
    X(opt(usize), limit, "limit", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(tmail_agent_archive_search_args, TMAIL_AGENT_ARCHIVE_SEARCH_ARGS);
#define TMAIL_AGENT_CHANGES_ARGS(X) X(opt(usize), limit, "limit", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(tmail_agent_changes_args, TMAIL_AGENT_CHANGES_ARGS);
#define TMAIL_AGENT_UNDO_ARGS(X) X(i64, change, "change")
DECL_RECORD(tmail_agent_undo_args, TMAIL_AGENT_UNDO_ARGS);

// The calls, each by its name ("tool" in a request) and the kind of its arguments (none: no
// arguments, and none others either). release_ready isn't an agent's: `tuimail release-ready`
// (release.c), at-update's word that a new release is installed; `tuimail mcp` has no tool for it.
#define TMAIL_AGENT_TOOLS(X)                                                                                       \
    X(list_accounts, none)                                                                                         \
    X(list_folders, folder)                                                                                        \
    X(search_messages, search)                                                                                     \
    X(read_message, read)                                                                                          \
    X(mark_read, read_flag)                                                                                        \
    X(star, star)                                                                                                  \
    X(set_tag, tag)                                                                                                \
    X(move_messages, move)                                                                                         \
    X(mark_spam, spam)                                                                                             \
    X(move_to_trash, ids)                                                                                          \
    X(list_changes, changes)                                                                                       \
    X(undo_change, undo)                                                                                           \
    X(unsubscribe, ids)                                                                                            \
    X(search_archive, archive_search)                                                                              \
    X(read_archived, read)                                                                                         \
    X(save_attachment, save)                                                                                       \
    X(release_ready, none)

enum tmail_agent_tool : uint8_t {
#define TMAIL_AGENT_TOOL_ENUM_(name, kind) tmail_agent_##name,
    TMAIL_AGENT_TOOLS(TMAIL_AGENT_TOOL_ENUM_)
#undef TMAIL_AGENT_TOOL_ENUM_
};
#define TMAIL_AGENT_TOOL_COUNT ((size_t)tmail_agent_release_ready + 1)

// One call and its arguments: args.<its kind>, nothing for none.
struct tmail_agent_call {
    enum tmail_agent_tool tool;
    union {
        struct tmail_agent_folder_args folder;
        struct tmail_agent_search_args search;
        struct tmail_agent_read_args read;
        struct tmail_agent_read_flag_args read_flag;
        struct tmail_agent_star_args star;
        struct tmail_agent_tag_args tag;
        struct tmail_agent_move_args move;
        struct tmail_agent_spam_args spam;
        struct tmail_agent_ids_args ids;
        struct tmail_agent_changes_args changes;
        struct tmail_agent_undo_args undo;
        struct tmail_agent_archive_search_args archive_search;
        struct tmail_agent_save_args save;
    } args;
};

// What `tuimail mcp` asks, for the program named client (as it calls itself: shown to the user,
// never trusted).
// What a tool's arguments are: nothing, or one of the records above.
enum tmail_agent_takes : uint8_t {
    tmail_agent_takes_none,
    tmail_agent_takes_folder,
    tmail_agent_takes_search,
    tmail_agent_takes_read,
    tmail_agent_takes_read_flag,
    tmail_agent_takes_star,
    tmail_agent_takes_tag,
    tmail_agent_takes_move,
    tmail_agent_takes_spam,
    tmail_agent_takes_ids,
    tmail_agent_takes_changes,
    tmail_agent_takes_undo,
    tmail_agent_takes_archive_search,
    tmail_agent_takes_save,
};
#define TMAIL_AGENT_TAKES_COUNT ((size_t)tmail_agent_takes_save + 1)

static inline enum tmail_agent_takes tmail_agent_takes_of(enum tmail_agent_tool tool) {
    switch (tool) {
#define TMAIL_AGENT_TAKES_CASE_(name, kind)                                                                        \
    case tmail_agent_##name:                                                                                       \
        return tmail_agent_takes_##kind;
        TMAIL_AGENT_TOOLS(TMAIL_AGENT_TAKES_CASE_)
#undef TMAIL_AGENT_TAKES_CASE_
    }
    return tmail_agent_takes_none;
}

[[noreturn]] void tmail_agent_wrong_args(enum tmail_agent_tool tool, enum tmail_agent_takes asked);

// The call's arguments through the record its tool takes (kb c-world-zones-and-rules: tagged
// unions read only through accessors that check the tag); asking for another faults.
#define TMAIL_AGENT_ARGS_GET_(kind)                                                                                \
    static inline struct tmail_agent_##kind##_args *tmail_agent_##kind##_of(struct tmail_agent_call *c) {         \
        if (tmail_agent_takes_of(c->tool) != tmail_agent_takes_##kind) {                                              \
            tmail_agent_wrong_args(c->tool, tmail_agent_takes_##kind);                                             \
        }                                                                                                          \
        return &c->args.kind;                                                                                      \
    }
TMAIL_AGENT_ARGS_GET_(folder)
TMAIL_AGENT_ARGS_GET_(search)
TMAIL_AGENT_ARGS_GET_(read)
TMAIL_AGENT_ARGS_GET_(read_flag)
TMAIL_AGENT_ARGS_GET_(star)
TMAIL_AGENT_ARGS_GET_(tag)
TMAIL_AGENT_ARGS_GET_(move)
TMAIL_AGENT_ARGS_GET_(spam)
TMAIL_AGENT_ARGS_GET_(ids)
TMAIL_AGENT_ARGS_GET_(changes)
TMAIL_AGENT_ARGS_GET_(undo)
TMAIL_AGENT_ARGS_GET_(archive_search)
TMAIL_AGENT_ARGS_GET_(save)
#undef TMAIL_AGENT_ARGS_GET_

// Where the call's arguments are, whatever record its tool takes; nullptr when it takes none.
static inline void *tmail_agent_args_place(struct tmail_agent_call *c) {
    return tmail_agent_takes_of(c->tool) == tmail_agent_takes_none ? nullptr : (void *)&c->args;
}

struct tmail_agent_request {
    struct buf client;
    struct tmail_agent_call call;
};

str tmail_agent_tool_name(enum tmail_agent_tool tool);
// The tool a name is, if it is one.
bool tmail_agent_tool_of(str name, enum tmail_agent_tool *out);
// Whether it changes mail, or acts for the user (unsubscribing): checked, and asked about first.
bool tmail_agent_changes(enum tmail_agent_tool tool);
// A call with no arguments yet (a tool whose kind is none is whole).
void tmail_agent_call_init(struct tmail_agent_call *c, enum tmail_agent_tool tool);
void tmail_agent_call_drop(struct tmail_agent_call *c);
void tmail_agent_request_drop(struct tmail_agent_request *r);
// A tool's arguments alone (MCP's tools/call `arguments`, a JSON object), read as serde reads them:
// out is the whole call. err in serde's words.
STATUS enum status tmail_agent_args_read(enum tmail_agent_tool tool, str json, struct tmail_agent_call *out,
                                         struct allocator *a, struct error *err);
// A request's line as serde_json writes the Rust's Request ({"client":...,"call":{"tool":...,
// its arguments}}), without the newline, appended; and one read back, nothing unknown taken.
void tmail_agent_request_write(const struct tmail_agent_request *r, struct buf *out);
STATUS enum status tmail_agent_request_read(str json, struct tmail_agent_request *out, struct allocator *a,
                                            struct error *err);

// What an agent is called on the screen: as it calls itself, cleaned; appended.
void tmail_agent_shown_client(str client, struct buf *out);
// A message's id for agents: its account, folder, UIDVALIDITY and UID, so it means that message and
// no other (base64url), appended; and what one names (false for anything else).
void tmail_agent_handle(str account, str folder, uint32_t uidvalidity, uint32_t uid, struct buf *out);
bool tmail_agent_unhandle(str id, struct buf *account, struct buf *folder, uint32_t *uidvalidity, uint32_t *uid);
// Where a search's answer ended (its last message's date, account, folder and UID), appended; and
// what one holds.
void tmail_agent_place(int64_t date, str account, str folder, uint32_t uid, struct buf *out);
bool tmail_agent_unplace(str next, int64_t *date, struct buf *account, struct buf *folder, uint32_t *uid);
// An archived message's id, archive:<n>, appended; and its number (false unless one above 0).
void tmail_agent_archive_id(int64_t n, struct buf *out);
bool tmail_agent_archived_number(str id, int64_t *n);
// Where the socket is (the demo's for demo), appended.
void tmail_agent_socket(str data_dir, bool demo, struct buf *out);

// The answer to one request, which the app gives once. Counted: the app holds one reference, the
// connection another. Gone once the agent stopped waiting (it left, or its time ran out), so its
// question comes off the screen and a `y` can't make a change nobody waits for.
struct tmail_agent_reply;
// What was asked for (value: JSON text), or why not (a sentence).
void tmail_agent_answer_ok(struct tmail_agent_reply *r, str value);
void tmail_agent_answer_error(struct tmail_agent_reply *r, str why);
bool tmail_agent_reply_gone(struct tmail_agent_reply *r);
void tmail_agent_reply_unref(struct tmail_agent_reply *r);

// Where requests go (the Rust's AppEvent::Agent): ask(self, request, reply) takes both, on a
// connection's thread: the request is the sink's to drop (moved out of *request), and the reply's
// reference is the sink's to let go once it has answered or given up. The app answers on its own.
struct tmail_agent_sink {
    void *self;
    void (*ask)(void *self, struct tmail_agent_request *request, struct tmail_agent_reply *reply);
};

// tuimail listening for agents, a few connections at a time.
struct tmail_agent_listener;
// Listens at path. A socket left by a tuimail that's gone is removed; when another tuimail answers
// there, it fails with *held set (the Rust's Held: listen again once that one has ended).
STATUS enum status tmail_agent_listen(str path, struct tmail_agent_sink sink, struct tmail_agent_listener **out,
                                      bool *held, struct tmail_err *err);
// Stops: ends every connection open, waits for them, and removes the socket.
void tmail_agent_listener_stop(struct tmail_agent_listener *l);

// Asks under way together, so they can be stopped at once (`tuimail mcp` at its end).
struct tmail_agent_asks;
struct tmail_agent_asks *tmail_agent_asks_new(void);
// Ends every ask under way, and fails any made after.
void tmail_agent_asks_stop(struct tmail_agent_asks *a);
void tmail_agent_asks_free(struct tmail_agent_asks *a);

// Asks the tuimail listening at path (asks nullptr for none), waiting at most within_ms for its
// answer: status_ok when it answered, *ok saying whether with what was asked for (answer: its JSON)
// or a refusal (answer: why). Failed when it gave none: err's text is the agent's, its class the
// log's.
STATUS enum status tmail_agent_ask(str path, const struct tmail_agent_request *request, uint64_t within_ms,
                                   struct tmail_agent_asks *asks, bool *ok, struct buf *answer, struct tmail_err *err);

// --- `tuimail mcp` (mcp.c) ------------------------------------------------------------------------------

// What every agent is told about this server (Claude Code reads up to 2,048 characters of it).
// JSON text written again through decl's writer, keys in their order: false when it isn't JSON, or
// nests past serde_json's 128 levels.
bool tmail_json_rewrite(str json, enum decl_json_style style, struct buf *out);

// A yyjson value written through w, as tmail_json_rewrite writes it.
bool tmail_json_put(struct decl_json_writer *w, struct yyjson_val *v);

// What every agent is told about this server, and the tools it lists (tools/list's result, as
// the Rust's rmcp answers it).
str tmail_mcp_instructions(void);
str tmail_mcp_tools(void);

// Where MCP's lines come from and go: read as platform_tty_read_stdin reads (*got 0 at the end);
// write takes one line without its newline, from any thread, one at a time.
struct tmail_mcp_io {
    void *self;
    enum status (*read)(void *self, void *buffer, size_t cap, size_t *got, struct error *err);
    void (*write)(void *self, str line);
};

// Serves MCP until the input ends, each tool a request to the tuimail at socket, what fails to
// reach it logged once as "asking tuimail". Failed (class connection lost) when the input ends
// before the agent said who it is.
STATUS enum status tmail_mcp_serve(str socket, struct tmail_mcp_io io, struct tmail_err *err);
// `tuimail mcp [--demo]`: tmail_mcp_serve on stdin and stdout, joining tuimail.log (not for the
// demo's agents), what failed logged as "serving an agent".
// tuimail mcp [--demo]: serves MCP on stdin and stdout until the agent closes them, its failures
// logged to tuimail.log as "serving an agent" (not the demo's).
STATUS enum status tmail_mcp_run(str data_dir, bool demo, struct tmail_err *err);

// --- Links in mail (link.c) -----------------------------------------------------------------------

// %XX escapes decoded (RFC 3986), bytes that aren't UTF-8 as U+FFFD; appended (app.rs's
// percent_decoded).
void tmail_percent_decoded(str s, struct buf *out);
// A link's host, for saying where it goes: where a browser takes it (the URL Standard's reading,
// %XX decoded, NFKC and lower case as IDNA maps it, labels with letters outside ASCII as punycode,
// a long host's end kept); appended (app.rs's link_host).
void tmail_link_host(str url, struct buf *out);
// A mailto: link as a message to write: its addresses and subject; its body and any other header
// are left out, the sender wrote them. out is initialized (from a) only when it is one (app.rs's
// mailto_draft).
bool tmail_mailto_draft(str link, struct tmail_draft *out, struct allocator *a);

// --- Unsubscribing for an agent (unsubscribe.c) ---------------------------------------------------
//
// The way a message's List-Unsubscribe says (RFC 2369): one click where List-Unsubscribe-Post
// offers it (RFC 8058: a POST of TMAIL_ONE_CLICK to the https link, nothing else sent, nothing
// followed), else mail to its one address. A web page to open is left to the user, as is a link
// tuimail won't POST to. Everything here is the sender's: the link's host must be a name on the
// public internet, on port 443, the same site tmail_link_host shows; the address one address.
// DKIM isn't checked: a forged header gets at most one POST of TMAIL_ONE_CLICK, with nothing of
// the user's in it, to a public https site.

// How long a one-click unsubscribe may take, connecting included.
#define TMAIL_UNSUBSCRIBE_MS 30000

// Where a one-click POST goes: a host name and the path with its query.
struct tmail_unsub_target {
    struct buf host;
    struct buf path;
};
void tmail_unsub_target_drop(struct tmail_unsub_target *t);

enum tmail_unsub_kind : uint8_t {
    tmail_unsub_one_click,  // one POST to target
    tmail_unsub_email,      // a message to one address: draft, and address
    tmail_unsub_needs_user, // a web page, url, for the user to open
    tmail_unsub_refused,    // nothing tuimail sends to, and why
    tmail_unsub_unsaid,     // no List-Unsubscribe
};

// How a message can be unsubscribed from (unsubscribe.rs's Way).
struct tmail_unsub_way {
    enum tmail_unsub_kind kind;
    struct tmail_unsub_target target;
    struct tmail_draft draft;
    struct buf address;
    struct buf url;
    const char *why;
};
// How raw's head says to unsubscribe: one click if it offers it to a link tuimail POSTs to, else
// mail to one address, else a page for the user. out is initialized here, from a.
void tmail_unsub_way_of(str raw, struct tmail_unsub_way *out, struct allocator *a);
void tmail_unsub_way_drop(struct tmail_unsub_way *w);
// The https link as a place to POST to, if it's one: no user or password in it, port 443, a host
// name (not an address, nor this computer's) that is the site tmail_link_host names. The fragment
// is dropped, and bytes a request line can't carry are escaped. out is initialized only when it is.
bool tmail_one_click_target(str url, struct tmail_unsub_target *out, struct allocator *a);
// The message a mailto: link asks for: to its one address only, its subject (or "unsubscribe"),
// and "unsubscribe" as the text. A link naming more than one address, or none, gets none. draft
// and address are initialized only when it is one.
bool tmail_unsubscribe_email(str link, struct tmail_draft *draft, struct buf *address, struct allocator *a);
// The domain of an address, all that's said of it, in ASCII lower case; appended.
void tmail_unsubscribe_domain(str address, struct buf *out);
// Unsubscribes with one click: TMAIL_ONE_CLICK POSTed to target over TLS within
// TMAIL_UNSUBSCRIBE_MS. Done if the site answers 2xx; a redirect isn't followed.
STATUS enum status tmail_one_click(const struct tmail_unsub_target *target, struct tmail_err *err);

// --- A new release (release.c) --------------------------------------------------------------------------

// The exit code at-tmux starts a pane again on, at once (EX_TEMPFAIL).
#define TMAIL_RESTART_EXIT_CODE 75

// What the open tuimail knows about a waiting release.
struct tmail_release {
    bool ready;        // a new release is installed: restart at the next safe moment
    struct buf moving; // the world moves this tuimail onto another build: that build; empty for none
    bool shown;        // the terminal shows tuimail and has the focus, as far as it has said
    bool attached;     // a client of the world is attached to this tuimail's session, as far as it has said
};
// Not ready, shown and attached until told otherwise.
void tmail_release_init(struct tmail_release *r);
void tmail_release_drop(struct tmail_release *r);

// What a restart now would take away.
struct tmail_moment {
    bool shown;      // the window has the focus: someone may be reading
    bool writing;    // a message, an account, a prompt's line
    bool asked;      // a question waits for its answer
    bool unfinished; // changes or a draft not on the server, a sign-in, an agent's call
};
// Whether restarting now loses nothing and shows nobody a blink.
bool tmail_release_safe(struct tmail_moment now);
// `tuimail release-ready`: tells the tuimail open on data_dir and returns what to print. Never an
// error: at-update runs it after every install, with tuimail open or not, listening or not.
str tmail_release_tell(str data_dir);

#endif
