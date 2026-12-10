// The demo's made-up accounts and mail, kept in memory (demo.rs: accounts, fill). Its run, the
// real UI on them, is chunk 11's.
#include "app.h"

#include "platform/core.h"

// A string field's text: a default left it owning nothing.
static void set(struct buf *field, const char *text, struct allocator *a) {
    if (field->a == nullptr) {
        buf_init(field, a);
    }
    buf_clear(field);
    buf_put(field, str_from(text));
}

void tmail_demo_accounts(struct tmail_accounts *out, struct allocator *a) {
    struct tmail_account *work = DECL_PUSH(*out, a);
    tmail_account_init(work, a);
    set(&work->name, "work", a);
    set(&work->email, "me@example.org", a);
    set(&work->display_name, "Sam Taylor", a);
    set(&work->host, "imap.example.org", a);
    set(&work->smtp_host, "smtp.example.org", a);
    set(&work->signature, "Sam", a);
    struct tmail_account *home = DECL_PUSH(*out, a);
    tmail_account_init(home, a);
    set(&home->name, "home", a);
    set(&home->email, "sam@home.example", a);
    set(&home->display_name, "Sam Taylor", a);
    home->protocol = tmail_protocol_pop3;
    set(&home->host, "pop.home.example", a);
    set(&home->smtp_host, "smtp.home.example", a);
}

static constexpr int64_t MINUTE = 60;
static constexpr int64_t HOUR = 3600;
static constexpr int64_t DAY = 24 * HOUR;

enum demo_kind : uint8_t { demo_plain, demo_html, demo_reply, demo_files };

struct demo_file {
    const char *name;
    const char *mime;
    size_t size;
};

struct demo_flags {
    bool seen, flagged, answered, draft;
    const char *tag; // or nullptr
};

struct demo_message {
    enum demo_kind kind;
    const char *from;
    const char *subject;
    int64_t ago;
    const char *body;
    int64_t answers[2]; // reply: those it answers, oldest first (0: none)
    struct demo_file files[2];
    struct demo_flags flags;
};

static const char me[] = "Sam Taylor <me@example.org>";

#define READ {.seen = true}
#define ANSWERED {.seen = true, .answered = true}
#define STARRED {.seen = true, .flagged = true}

static const struct demo_message inbox[] = {
    {demo_files, "Alice Rivera <alice@example.com>", "Lunch tomorrow?", 25 * MINUTE,
     "Hi Sam,\n\nAre we still on for noon? The new ramen place on 5th Street opened last week, and the menu "
     "looks great: it's attached, and here:\nhttps://ramen.example.com/menu\n\nThey don't take bookings, so I'd get "
     "there ten minutes early.\n\n> Should we invite Bob?\n>\n>> Lunch tomorrow? I found a new place.\n\nSure, ask "
     "him. I'll tell him it's a numbers-free lunch.\n\nAlice",
     {0}, {{"menu.pdf", "application/pdf", 184'320}}, {0}},
    {demo_html, "GitHub <notifications@github.example>", "[tuimail] Release v0.1.0 (#12)", 2 * HOUR,
     "<p><b>erictran308</b> published a release.</p><h2>tuimail 0.1.0</h2><ul><li>IMAP and POP3</li><li>Sending "
     "with SMTP</li><li>Themes</li></ul><p><a href=\"https://github.example/erictran308/tuimail/releases\">View it "
     "on GitHub</a></p><img src=\"https://github.example/beacon.gif\" alt=\"\">",
     {0}, {{0}}, {0}},
    {demo_plain, "Bob Stone <bob@example.org>", "Quarterly numbers", DAY + 3 * HOUR,
     "Sam,\n\nThe numbers for Q3 are in: revenue up 12%, costs flat.\nFull sheet on the drive.\n\nOn Monday, Sam "
     "Taylor wrote:\n> Any news on Q3?\n\n-- \nBob",
     {0}, {{0}}, {.seen = true, .flagged = true, .tag = "work"}},
    {demo_plain, "Priya Nair <priya@example.net>", "Re: Trip to Tokyo", 3 * DAY,
     "Booked! Friday the 14th, back on the 21st.\n\n> Which dates work for you?\n>> Any week in November.\n", {0},
     {{0}}, {.seen = true, .answered = true, .tag = "travel"}},
    {demo_html, "Terminal Weekly <hello@terminal-weekly.example>", "10 TUI apps worth trying this fall", 6 * DAY,
     "<h1>Terminal Weekly</h1><p>This week: <em>ten</em> apps that live in your terminal.</p><ol><li><a "
     "href=\"https://tuigram.example\">tuigram</a>: Telegram</li><li><a "
     "href=\"https://tuitube.example\">tuitube</a>: YouTube</li><li><a href=\"https://tuimail.example\">tuimail</a>: "
     "your mail</li></ol><p><code>cargo install tuimail</code></p>",
     {0}, {{0}}, {.seen = true, .tag = "newsletter"}},
    {demo_plain, "Maya Chen <maya@example.com>", "Design review notes", 12 * DAY,
     "Notes from today:\n\n1. Rounded corners everywhere\n2. Keys in the accent color\n3. Fewer popups\n\nMaya", {0},
     {{0}}, READ},
    {demo_reply, "Leo Park <leo@example.com>", "Re: Design review notes", 4 * DAY,
     "Agreed on all three. Can confirmations keep their popup?\n\nLeo", {12 * DAY}, {{0}}, READ},
    {demo_reply, "Maya Chen <maya@example.com>", "Re: Design review notes", 3 * HOUR,
     "Yes: one popup, for questions only.\n\nMaya", {12 * DAY, 4 * DAY}, {{0}}, READ},
    {demo_files, "Leo Park <leo@example.com>", "Photos from the hike", 40 * DAY,
     "Two of the best ones. The sunrise was worth the 5 am start.", {0},
     {{"sunrise.jpg", "image/jpeg", 1'258'291}, {"summit.jpg", "image/jpeg", 1'048'576}}, READ},
    // Older mail, so the inbox looks lived in.
    {demo_plain, "Kai Müller <kai@example.de>", "Re: Faster search (#42)", 13 * DAY,
     "Merged, thanks! Search over 50k messages went from 900 ms to 40 ms.\n\nKai", {0}, {{0}}, ANSWERED},
    {demo_plain, "Nora Ali <nora@example.com>", "Book club: chapter 7", 15 * DAY,
     "We meet Thursday at 7. Bring your favorite line from chapter 7.\n\nNora", {0}, {{0}}, READ},
    {demo_files, "Skyway Air <no-reply@skyway.example>", "Your flight to Tokyo is booked", 17 * DAY,
     "Booking SKY4K2. Friday 14 November, 10:40, seat 23A.\nYour itinerary is attached.", {0},
     {{"itinerary.pdf", "application/pdf", 98'304}}, STARRED},
    {demo_plain, "Tom Becker <tom@example.org>", "Coffee next week?", 20 * DAY,
     "Free Tuesday or Wednesday morning? The usual place.\n\nTom", {0}, {{0}}, ANSWERED},
    {demo_files, "Calendar <calendar@example.org>", "Invitation: Sprint planning, Mon 10:00", 22 * DAY,
     "Maya Chen invites you to Sprint planning, Monday 10:00 to 11:00.", {0},
     {{"invite.ics", "text/calendar", 2'048}}, READ},
    {demo_files, "Hana Sato <hana@example.jp>", "Slides from the offsite", 25 * DAY,
     "Here are the slides, and the notes from the afternoon.\n\nHana", {0},
     {{"offsite.pdf", "application/pdf", 1'572'864}}, READ},
    {demo_files, "Cloudbox Billing <billing@cloudbox.example>", "Your invoice for September", 29 * DAY,
     "Your invoice for September is attached: 12.00 USD, paid by card.", {0},
     {{"invoice-2026-09.pdf", "application/pdf", 65'536}}, READ},
    {demo_plain, "Omar Haddad <omar@example.com>", "Welcome to the team!", 33 * DAY,
     "Welcome aboard, Sam! Your desk is by the window. Lunch is on us Friday.\n\nOmar", {0}, {{0}}, STARRED},
    {demo_plain, "Rust Digest <news@rust-digest.example>", "This month in Rust: async closures", 36 * DAY,
     "Async closures are stable, and cargo builds got faster again.", {0}, {{0}}, READ},
    {demo_plain, "Ivy Brooks <ivy@example.com>", "Re: Your conference talk", 45 * DAY,
     "The talk is in! Room B, Saturday at 2. Slides due a week before.\n\nIvy", {0}, {{0}}, ANSWERED},
    {demo_plain, "Jonas Weber <jonas@example.de>", "Moving the standup to 9:30", 52 * DAY,
     "From Monday the standup is at 9:30, same room.\n\nJonas", {0}, {{0}}, READ},
};

// text with each \n made \r\n, appended.
static void crlf(str text, struct buf *out) {
    for (size_t i = 0; i < text.len; i++) {
        if (text.ptr[i] == '\n') {
            buf_put_byte(out, '\r');
        }
        buf_put_byte(out, text.ptr[i]);
    }
}

// A message's head down to its Content-Type, the In-Reply-To and References of a reply before it.
static void head(const struct demo_message *m, const char *to, int64_t now, struct buf *out) {
    buf_format(out, "From: %s\r\nTo: %s\r\nSubject: %s\r\nDate: ", m->from, to, m->subject);
    tmail_mw_rfc822_date(now - m->ago, out);
    buf_format(out, "\r\nMessage-ID: <%lld.demo@example.org>\r\n", (long long)m->ago);
    if (m->kind == demo_reply) {
        size_t n = m->answers[1] != 0 ? 2 : 1;
        buf_format(out, "In-Reply-To: <%lld.demo@example.org>\r\nReferences: ", (long long)m->answers[n - 1]);
        for (size_t i = 0; i < n; i++) {
            buf_format(out, "%s<%lld.demo@example.org>", i > 0 ? " " : "", (long long)m->answers[i]);
        }
        buf_put(out, STR("\r\n"));
    }
}

static void raw_of(const struct demo_message *m, const char *to, int64_t now, struct buf *out) {
    head(m, to, now, out);
    str body = str_from(m->body);
    switch (m->kind) {
    case demo_plain:
    case demo_reply:
        buf_put(out, STR("Content-Type: text/plain; charset=utf-8\r\n\r\n"));
        crlf(body, out);
        break;
    case demo_html:
        buf_put(out, STR("Content-Type: text/html; charset=utf-8\r\n\r\n"));
        buf_put(out, body);
        break;
    case demo_files:
        buf_put(out, STR("Content-Type: multipart/mixed; boundary=\"demo\"\r\n\r\n"));
        buf_put(out, STR("--demo\r\nContent-Type: text/plain; charset=utf-8\r\n\r\n"));
        crlf(body, out);
        buf_put(out, STR("\r\n"));
        for (size_t f = 0; f < 2 && m->files[f].name != nullptr; f++) {
            const struct demo_file *file = &m->files[f];
            buf_format(out,
                       "--demo\r\nContent-Type: %s; name=\"%s\"\r\nContent-Disposition: attachment; "
                       "filename=\"%s\"\r\nContent-Transfer-Encoding: base64\r\n\r\n",
                       file->mime, file->name, file->name);
            // size zero bytes, in base64's lines of 76.
            size_t encoded = file->size / 3 * 4;
            for (size_t at = 0; at < encoded; at += 76) {
                if (at > 0) {
                    buf_put(out, STR("\r\n"));
                }
                for (size_t c = at; c < encoded && c < at + 76; c++) {
                    buf_put_byte(out, 'A');
                }
            }
            buf_put(out, STR("\r\n"));
        }
        buf_put(out, STR("--demo--\r\n"));
        break;
    }
}

static void add(struct tmail_store *store, str account, const char *folder, const struct demo_message *m,
                const char *to, int64_t now, struct allocator *a) {
    struct buf raw;
    buf_init(&raw, a);
    raw_of(m, to, now, &raw);
    struct tmail_flags flags = {.seen = m->flags.seen,
                                .flagged = m->flags.flagged,
                                .answered = m->flags.answered,
                                .draft = m->flags.draft};
    if (m->flags.tag != nullptr) {
        tmail_bufs_push(&flags.tags, str_from(m->flags.tag), a);
    }
    uint32_t uid = 0;
    struct tmail_err err;
    (void)tmail_store_add_local(store, account, str_from(folder), buf_str(&raw), &flags, nullptr, &uid, &err);
    tmail_flags_drop(&flags);
    buf_drop(&raw);
}

// The list's previews of the demo's mail, made here: it's made up, so it lays out quickly and safely
// without a thread of its own.
static void previews(struct tmail_store *store, str account, struct allocator *a) {
    static const char *const folders[] = {"INBOX", "Drafts", "Sent", "Archive", "Projects/Website"};
    struct buf raw;
    buf_init(&raw, a);
    struct buf preview;
    buf_init(&preview, a);
    for (size_t f = 0; f < sizeof folders / sizeof folders[0]; f++) {
        str folder = str_from(folders[f]);
        struct tmail_messages messages = {0};
        struct tmail_err err;
        if (tmail_store_messages(store, account, folder, 100, &messages, a, &err) != status_ok) {
            tmail_messages_drop(&messages);
            continue;
        }
        for (size_t k = 0; k < messages.len; k++) {
            bool found = false;
            buf_clear(&raw);
            if (tmail_store_body(store, account, folder, messages.items[k].uid, &raw, &found, &err) == status_ok &&
                found) {
                buf_clear(&preview);
                tmail_preview_of(buf_str(&raw), &preview);
                (void)tmail_store_set_preview(store, account, folder, messages.items[k].uid, buf_str(&preview),
                                              &err);
            }
        }
        tmail_messages_drop(&messages);
    }
    buf_drop(&preview);
    buf_drop(&raw);
}

static void counts(struct tmail_store *store, str account, const char *const *folders, size_t n) {
    for (size_t f = 0; f < n; f++) {
        uint32_t unread = 0;
        uint32_t total = 0;
        struct tmail_err err;
        str folder = str_from(folders[f]);
        if (tmail_store_count(store, account, folder, &unread, &total, &err) == status_ok) {
            (void)tmail_store_set_counts(store, account, folder, unread, total, &err);
        }
    }
}

void tmail_demo_fill(struct tmail_store *store, const struct tmail_account *accounts, size_t n) {
    struct allocator *a = alloc_heap();
    int64_t now = (int64_t)(platform_unix_ms() / 1000);
    struct buf work;
    buf_init(&work, a);
    tmail_account_id(&accounts[0], &work);
    static const struct {
        const char *name;
        enum tmail_folder_role role;
    } work_folders[] = {
        {"INBOX", tmail_folder_inbox}, {"Drafts", tmail_folder_drafts}, {"Sent", tmail_folder_sent},
        {"Archive", tmail_folder_archive}, {"Junk", tmail_folder_junk}, {"Trash", tmail_folder_trash},
        {"Projects", tmail_folder_none}, {"Projects/Website", tmail_folder_none},
    };
    struct tmail_folders folders = {0};
    for (size_t f = 0; f < sizeof work_folders / sizeof work_folders[0]; f++) {
        struct tmail_folder *folder = DECL_PUSH(folders, a);
        buf_init(&folder->name, a);
        buf_put(&folder->name, str_from(work_folders[f].name));
        buf_init(&folder->shown, a);
        buf_put(&folder->shown, str_from(work_folders[f].name));
        buf_init(&folder->delimiter, a);
        buf_put(&folder->delimiter, STR("/"));
        folder->has_delimiter = true;
        folder->role = work_folders[f].role;
        folder->selectable = true;
    }
    struct tmail_err err;
    (void)tmail_store_set_folders(store, buf_str(&work), folders.items, folders.len, &err);
    tmail_folders_drop(&folders);
    for (size_t k = 0; k < sizeof inbox / sizeof inbox[0]; k++) {
        add(store, buf_str(&work), "INBOX", &inbox[k], me, now, a);
    }
    previews(store, buf_str(&work), a);
    const struct demo_message sent = {demo_plain, me, "Trip to Tokyo", 4 * DAY, "Which dates work for you?\n", {0},
                                      {{0}}, READ};
    add(store, buf_str(&work), "Sent", &sent, "Priya Nair <priya@example.net>", now, a);
    const struct demo_message draft = {demo_plain, me, "Ideas for the offsite", 5 * HOUR,
                                       "A few ideas:\n\n- a hike\n- ", {0}, {{0}}, {.seen = true, .draft = true}};
    add(store, buf_str(&work), "Drafts", &draft, "Maya Chen <maya@example.com>", now, a);
    const struct demo_message website = {demo_plain, "Dana Lee <dana@example.com>", "New landing page", 9 * DAY,
                                         "Draft is up for review.", {0}, {{0}}, READ};
    add(store, buf_str(&work), "Projects/Website", &website, me, now, a);
    if (n > 1) {
        struct buf home;
        buf_init(&home, a);
        tmail_account_id(&accounts[1], &home);
        struct tmail_folders local = {0};
        tmail_local_folders(&local, a);
        (void)tmail_store_set_folders(store, buf_str(&home), local.items, local.len, &err);
        tmail_folders_drop(&local);
        static const char to[] = "Sam Taylor <sam@home.example>";
        const struct demo_message mom = {demo_plain, "Mom <mom@family.example>", "Call me when you land", 5 * HOUR,
                                         "Safe travels! Call me when you land.\n\nLove, Mom", {0}, {{0}}, {0}};
        add(store, buf_str(&home), "INBOX", &mom, to, now, a);
        const struct demo_message bank = {
            demo_html, "Example Bank <statements@bank.example>", "Your statement is ready", 2 * DAY,
            "<p>Your October statement is ready.</p><p><a href=\"https://bank.example/statements\">Sign in to see "
            "it</a></p>",
            {0}, {{0}}, {.seen = true, .tag = "bills"}};
        add(store, buf_str(&home), "INBOX", &bank, to, now, a);
        previews(store, buf_str(&home), a);
        static const char *const home_folders[] = {"INBOX", "Drafts", "Sent", "Archive", "Trash"};
        counts(store, buf_str(&home), home_folders, sizeof home_folders / sizeof home_folders[0]);
        buf_drop(&home);
    }
    static const char *const all[] = {"INBOX", "Drafts", "Sent", "Archive", "Junk", "Trash", "Projects",
                                      "Projects/Website"};
    counts(store, buf_str(&work), all, sizeof all / sizeof all[0]);
    static const char *const people[][2] = {
        {"Alice Rivera", "alice@example.com"}, {"Bob Stone", "bob@example.org"}, {"Priya Nair", "priya@example.net"},
        {"Maya Chen", "maya@example.com"},     {"Leo Park", "leo@example.com"},
    };
    struct tmail_addr addrs[5];
    for (size_t p = 0; p < 5; p++) {
        buf_init(&addrs[p].name, a);
        buf_put(&addrs[p].name, str_from(people[p][0]));
        buf_init(&addrs[p].addr, a);
        buf_put(&addrs[p].addr, str_from(people[p][1]));
    }
    (void)tmail_store_remember(store, addrs, 5, false, now, &err);
    for (size_t p = 0; p < 5; p++) {
        buf_drop(&addrs[p].name);
        buf_drop(&addrs[p].addr);
    }
    buf_drop(&work);
}
