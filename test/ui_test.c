// ui/'s tests carried over (mod.rs, list.rs, reader.rs): the window drawn into a buffer, as the
// Rust's TestBackend, from an app on the demo's first account and mail, connecting nowhere.
#include "../src/app.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "sqlite_world.h"

// --- The app (app.rs's tests' app(), with_mail(), open_first()) --------------------------------------

static void app_new(struct tmail_app *app) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    tmail_app_init(app, a, &store, &settings, accounts.items, 1, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    app->icons = tmail_icons_plain;
    app->has_status = false;
    buf_clear(&app->status.text);
}

static void with_mail(struct tmail_app *app) {
    tmail_demo_fill(&app->store, &app->accounts.items[0].account);
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_app_account *acc = &app->accounts.items[i];
        struct tmail_folders folders = {0};
        struct tmail_err err;
        CHECK(tmail_store_folders(&app->store, buf_str(&acc->id), &folders, app->a, &err) == status_ok);
        tmail_folders_drop(&acc->folders);
        acc->folders = folders;
    }
    tmail_app_reload(app);
}

static void open_first(struct tmail_app *app) {
    app->focus = tmail_focus_list;
    app->selected = 0;
    tmail_app_open_selected(app, true);
    uint64_t until = platform_timer_ms() + 10'000;
    while (platform_timer_ms() < until) {
        const struct tmail_app_reader *r = app->reader;
        if (r != nullptr && !r->has_pending && (r->has_body || r->has_error)) {
            return;
        }
        (void)tmail_app_wait_event(app, 100);
    }
}

static void add_local(struct tmail_app *app, str raw) {
    struct tmail_flags flags = {0};
    uint32_t uid = 0;
    struct tmail_err err;
    CHECK(tmail_store_add_local(&app->store, buf_str(&app->accounts.items[0].id), STR("INBOX"), raw, &flags, &uid, &err) ==
          status_ok);
}

// --- The screen (ui::tests::drawn, screen) -------------------------------------------------------------

static void drawn(struct tmail_app *app, uint16_t width, uint16_t height, struct tui_buffer *out) {
    tui_buffer_init(out, alloc_heap(), tui_rect(0, 0, width, height));
    tmail_ui_draw(app, out);
}

// Each row's symbols, a line each.
static void screen(struct tmail_app *app, uint16_t width, uint16_t height, struct buf *out) {
    struct tui_buffer b;
    drawn(app, width, height, &b);
    buf_init(out, alloc_heap());
    for (uint16_t y = 0; y < height; y++) {
        for (uint16_t x = 0; x < width; x++) {
            buf_put(out, tui_cell_symbol(tui_buffer_cell(&b, x, y)));
        }
        buf_put_byte(out, '\n');
    }
    tui_buffer_drop(&b);
}

static bool has(const struct buf *shown, const char *text) {
    return str_find(buf_str(shown), str_from(text)) < shown->len;
}

// Line n of the screen.
static str line_of(const struct buf *shown, size_t n) {
    str rest = buf_str(shown);
    for (size_t i = 0; i < n; i++) {
        size_t end = str_find(rest, STR("\n"));
        rest = end < rest.len ? str_slice(rest, end + 1, rest.len - end - 1) : STR("");
    }
    return str_slice(rest, 0, str_find(rest, STR("\n")));
}

// The first line with text in it, or SIZE_MAX.
static size_t row_with(const struct buf *shown, const char *text) {
    size_t rows = 0;
    for (size_t i = 0; i < shown->len; i++) {
        rows += shown->ptr[i] == '\n' ? 1 : 0;
    }
    for (size_t y = 0; y < rows; y++) {
        str line = line_of(shown, y);
        if (str_find(line, str_from(text)) < line.len) {
            return y;
        }
    }
    return SIZE_MAX;
}

// The column where text (ASCII) starts in row y of b, or UINT16_MAX.
static uint16_t column_of(struct tui_buffer *b, uint16_t y, const char *text) {
    size_t n = strlen(text);
    for (uint16_t x = 0; x + n <= b->area.width; x++) {
        bool same = true;
        for (size_t i = 0; i < n && same; i++) {
            str symbol = tui_cell_symbol(tui_buffer_cell(b, (uint16_t)(x + i), y));
            same = symbol.len == 1 && symbol.ptr[0] == text[i];
        }
        if (same) {
            return x;
        }
    }
    return UINT16_MAX;
}

static bool fits(const char *text, size_t width, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_fit(str_from(text), width, &out);
    bool same = str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "fit(%s, %zu) = %.*s\n", text, width, (int)out.len, (const char *)out.ptr);
    }
    buf_drop(&out);
    return same;
}

static bool pads(const char *text, size_t width, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_pad(str_from(text), width, &out);
    bool same = str_eq(buf_str(&out), str_from(want));
    buf_drop(&out);
    return same;
}

// --- mod.rs -------------------------------------------------------------------------------------------

// With no account, the list says where one is added: accounts.toml, as the add-account form isn't
// ported (the Rust said to press +).
static void with_no_account_the_list_says_where_to_add_one(void) {
    struct allocator *a = alloc_heap();
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    struct tmail_app app;
    tmail_app_init(&app, a, &store, &settings, nullptr, 0, false, nullptr, true);
    app.icons = tmail_icons_plain;
    struct buf shown;
    screen(&app, 120, 20, &shown);
    CHECK(has(&shown, "No account yet: add one to accounts.toml (tuimail --check says where)."));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void text_is_cut_to_fit_with_an_ellipsis(void) {
    CHECK(fits("hello", 10, "hello"));
    CHECK(fits("hello world", 6, "hello…"));
    CHECK(fits("日本語テキスト", 5, "日本…"));
    CHECK(fits("abc", 0, ""));
    CHECK(pads("ab", 4, "ab  "));
    CHECK(pads("abcdef", 4, "abc…"));
}

static size_t cut_cols(void (*cut)(str, size_t, struct buf *), str text, size_t width) {
    struct buf out;
    buf_init(&out, alloc_heap());
    cut(text, width, &out);
    size_t cols = tmail_cols(buf_str(&out));
    buf_drop(&out);
    return cols;
}

static bool cut_is(void (*cut)(str, size_t, struct buf *), str text, size_t width, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    cut(text, width, &out);
    bool same = str_eq(buf_str(&out), str_from(want));
    buf_drop(&out);
    return same;
}

static void an_emoji_drawn_wide_is_cut_as_wide(void) {
    // A sign made an emoji by a variation selector: two columns, as drawn, though each of its
    // characters counts less.
    str warning = STR("⚠️ Your Gmail storage is almost full");
    // Halfwidth sound marks: no columns to unicode-width, one each as drawn.
    struct buf marks;
    buf_init(&marks, alloc_heap());
    buf_put(&marks, STR("Pay"));
    for (int i = 0; i < 12; i++) {
        buf_put(&marks, STR("ﾞ"));
    }
    buf_put(&marks, STR(" Security"));
    str texts[] = {warning, buf_str(&marks)};
    for (size_t t = 0; t < 2; t++) {
        for (size_t width = 1; width < 20; width++) {
            CHECK(cut_cols(tmail_fit, texts[t], width) <= width);
            CHECK(cut_cols(tmail_fit_end, texts[t], width) <= width);
            CHECK(cut_cols(tmail_fit_middle, texts[t], width) <= width);
            CHECK(cut_cols(tmail_pad, texts[t], width) == width);
        }
    }
    buf_drop(&marks);
    CHECK(cut_is(tmail_fit, warning, 6, "⚠️ Yo…"));
    CHECK(cut_is(tmail_fit, STR("👨‍👩‍👧 family"), 4, "👨‍👩‍👧 …"));
    CHECK(cut_is(tmail_fit_end, STR("full ⚠️"), 4, "… ⚠️"));
}

// The spans' text, joined.
static bool spans_are(const struct tui_line *line, const char *want) {
    struct buf joined;
    buf_init(&joined, alloc_heap());
    for (size_t i = 0; i < line->len; i++) {
        buf_put(&joined, line->spans[i].content);
    }
    bool same = str_eq(buf_str(&joined), str_from(want));
    if (!same) {
        fprintf(stderr, "spans: %.*s\n", (int)joined.len, (const char *)joined.ptr);
    }
    buf_drop(&joined);
    return same;
}

static bool hints_fit(struct tmail_app *app, size_t width, const char *want) {
    struct tmail_ui u = {.app = app, .a = app->a};
    struct tui_line line;
    tui_line_init(&line, app->a);
    tmail_hints_fitting(&u, STR(" `Enter` open · `r` reply · `f` forward"), width, &line);
    bool same = spans_are(&line, want);
    tui_line_drop(&line);
    tmail_bufs_drop(&u.kept);
    return same;
}

static void key_hints_show_their_keys_in_the_accent_color_and_fit_whole(void) {
    struct tmail_app app;
    app_new(&app);
    const struct tmail_colors *c = &app.colors;
    struct tui_line line;
    tui_line_init(&line, app.a);
    tmail_hint_spans(STR(" `Enter` open · `r` reply"), c, &line);
    static const char *const texts[] = {" ", "Enter", " open · ", "r", " reply"};
    CHECK(line.len == 5);
    for (size_t i = 0; i < line.len && i < 5; i++) {
        CHECK(str_eq(line.spans[i].content, str_from(texts[i])));
    }
    CHECK(line.len > 1 && line.spans[1].style.has_fg && tui_color_eq(line.spans[1].style.fg, c->accent));
    tui_line_drop(&line);
    CHECK(hints_fit(&app, 40, " Enter open · r reply · f forward"));
    CHECK(hints_fit(&app, 21, " Enter open · r reply"));
    CHECK(hints_fit(&app, 20, " Enter open"));
    CHECK(hints_fit(&app, 5, " Ent…"));
    tmail_app_drop(&app);
}

static void every_size_of_window_draws(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    static const uint16_t widths[] = {1, 20, 50, 69, 70, 99, 130, 200};
    static const uint16_t heights[] = {1, 3, 10, 30};
    struct buf shown;
    for (size_t w = 0; w < 8; w++) {
        for (size_t h = 0; h < 4; h++) {
            screen(&app, widths[w], heights[h], &shown);
            buf_drop(&shown);
        }
    }
    // The popups at every size too (the Rust draws help and the palette here, chunk 11's).
    app.focus = tmail_focus_list;
    tmail_app_on_key(&app, tui_key_new(tui_char('m'), 0));
    CHECK(app.picker != nullptr);
    tmail_app_run_command(&app, STR("search"));
    CHECK(app.prompt != nullptr);
    for (size_t w = 0; w < 8; w++) {
        for (size_t h = 0; h < 4; h++) {
            screen(&app, widths[w], heights[h], &shown);
            buf_drop(&shown);
        }
    }
    tmail_app_drop(&app);
}

// --- list.rs ------------------------------------------------------------------------------------------

// Two accounts at one provider (app.rs's accounts_at_one_provider_are_told_apart, with two IMAP
// accounts where the Rust's demo has a POP3 one, which the C hasn't).
static void accounts_at_one_provider_are_told_apart(void) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {0};
    tmail_demo_accounts(&accounts, a);
    tmail_demo_accounts(&accounts, a);
    // As the setup form used to name them: both after the domain.
    const char *const emails[] = {"sam@gmail.com", "sam.work@gmail.com"};
    for (size_t i = 0; i < 2; i++) {
        buf_clear(&accounts.items[i].name);
        buf_put(&accounts.items[i].name, STR("gmail.com"));
        buf_clear(&accounts.items[i].email);
        buf_put(&accounts.items[i].email, str_from(emails[i]));
    }
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    struct tmail_app app;
    tmail_app_init(&app, a, &store, &settings, accounts.items, 2, false, nullptr, true);
    tmail_accounts_drop(&accounts);
    app.icons = tmail_icons_plain;
    tmail_demo_fill(&app.store, &app.accounts.items[1].account);
    with_mail(&app);
    struct tmail_app_place place = {.all_inboxes = true};
    buf_init(&place.folder, app.a);
    tmail_app_open_place(&app, &place);
    struct buf name;
    buf_init(&name, a);
    tmail_app_account_name(&app, 0, &name);
    CHECK(str_eq(buf_str(&name), STR("sam@gmail.com")));
    buf_clear(&name);
    tmail_app_account_name(&app, 1, &name);
    CHECK(str_eq(buf_str(&name), STR("sam.work@gmail.com")));
    struct buf shown;
    screen(&app, 160, 30, &shown);
    CHECK(has(&shown, "sam@gmail.com"));
    CHECK(has(&shown, "sam.work@gmail.com"));
    CHECK(!has(&shown, "[gmail.com]"));
    buf_drop(&shown);

    // Unnamed, as the setup form makes them now: the address in the sidebar, what's before the @
    // in All inboxes' tags.
    for (size_t i = 0; i < app.accounts.len; i++) {
        buf_clear(&app.accounts.items[i].account.name);
    }
    buf_clear(&name);
    tmail_app_account_name(&app, 1, &name);
    CHECK(str_eq(buf_str(&name), STR("sam.work@gmail.com")));
    buf_clear(&name);
    tmail_app_account_tag(&app, 0, &name);
    CHECK(str_eq(buf_str(&name), STR("sam")));
    buf_clear(&name);
    tmail_app_account_tag(&app, 1, &name);
    CHECK(str_eq(buf_str(&name), STR("sam.work")));
    buf_drop(&name);
    screen(&app, 160, 30, &shown);
    CHECK(has(&shown, "[sam]"));
    CHECK(has(&shown, "[sam.work]"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void messages_show_newest_first_unread_in_bold(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    struct buf shown;
    screen(&app, 160, 30, &shown);
    CHECK(has(&shown, "Inbox · work"));
    size_t alice = row_with(&shown, "Lunch tomorrow?");
    size_t bob = row_with(&shown, "Quarterly numbers");
    CHECK(alice != SIZE_MAX && bob != SIZE_MAX && alice < bob); // newest first
    struct tui_buffer b;
    drawn(&app, 160, 30, &b);
    uint16_t x = column_of(&b, (uint16_t)alice, "Lunch");
    CHECK(x != UINT16_MAX && (tui_buffer_cell(&b, x, (uint16_t)alice)->modifier & TUI_BOLD) != 0); // unread
    tui_buffer_drop(&b);
    CHECK(has(&shown, "2 unread"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_conversation_is_drawn_as_a_tree_its_replies_by_their_text(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct buf shown;
    screen(&app, 160, 30, &shown);
    size_t root = row_with(&shown, "Design review notes · Notes");
    CHECK(root != SIZE_MAX && root > 0);
    if (root != SIZE_MAX && root > 0) {
        str next = line_of(&shown, root + 1);
        CHECK(str_find(next, STR("└─ Agreed on all three")) < next.len);
        str after = line_of(&shown, root + 2);
        CHECK(str_find(after, STR("  └─ Yes: one popup")) < after.len);
        // Second in the list: its newest message is the second newest.
        str before = line_of(&shown, root - 1);
        CHECK(str_find(before, STR("Release v0.1.0")) < before.len);
    }
    buf_drop(&shown);
    app.settings.threads = false;
    tmail_app_reload(&app);
    screen(&app, 160, 30, &shown);
    CHECK(!has(&shown, "└─"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void a_row_with_a_wide_emoji_keeps_its_dates_in_line(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    add_local(&app, STR("From: Google <no-reply@accounts.google.example>\r\nTo: me@example.org\r\n"
                        "Subject: ⚠️ Your Gmail storage is almost full, act now\r\n"
                        "Date: Mon, 1 Jan 2035 00:00:00 +0000\r\nMessage-ID: <w@x>\r\n\r\nhi\r\n"));
    tmail_app_reload(&app);
    static const uint16_t widths[] = {100, 120, 160};
    for (size_t w = 0; w < 3; w++) {
        // Every row's date ends in the same column, two before the list's border: the emoji's row
        // isn't a column longer.
        struct tui_buffer b;
        drawn(&app, widths[w], 30, &b);
        uint16_t right = 29;
        while (right < widths[w] && !str_eq(tui_cell_symbol(tui_buffer_cell(&b, right, 1)), STR("│"))) {
            right++;
        }
        CHECK(right < widths[w]); // the list's border
        for (uint16_t y = 1; y < 8 && right < widths[w]; y++) {
            str last = tui_cell_symbol(tui_buffer_cell(&b, (uint16_t)(right - 3), y));
            str gap = tui_cell_symbol(tui_buffer_cell(&b, (uint16_t)(right - 2), y));
            CHECK(!str_eq(last, STR(" ")) && str_eq(gap, STR(" ")));
        }
        tui_buffer_drop(&b);
        struct buf shown;
        screen(&app, widths[w], 30, &shown);
        CHECK(has(&shown, "Your Gmail"));
        buf_drop(&shown);
    }
    tmail_app_drop(&app);
}

static void tags_follow_the_subject_in_their_color(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct buf shown;
    screen(&app, 160, 30, &shown);
    size_t y = row_with(&shown, "Quarterly numbers #work");
    CHECK(y != SIZE_MAX);
    buf_drop(&shown);
    if (y != SIZE_MAX) {
        struct tui_buffer b;
        drawn(&app, 160, 30, &b);
        uint16_t x = column_of(&b, (uint16_t)y, "#work");
        CHECK(x != UINT16_MAX && tui_color_eq(tui_buffer_cell(&b, x, (uint16_t)y)->fg, app.colors.tag));
        tui_buffer_drop(&b);
    }
    // A narrow list keeps the subject, and cuts the tags.
    screen(&app, 70, 30, &shown);
    CHECK(has(&shown, "Quarterly"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

// --- reader.rs ----------------------------------------------------------------------------------------

// The reader on a message with these headers, at 160 columns.
static void reading(const char *headers, struct buf *shown) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct buf raw;
    buf_init(&raw, alloc_heap());
    buf_format(&raw,
               "%s\r\nTo: me@example.org\r\nSubject: Account review\r\nDate: Mon, 1 Jan 2035 00:00:00 +0000\r\n"
               "Message-ID: <x1@evil.example>\r\n\r\nhi\r\n",
               headers);
    add_local(&app, buf_str(&raw));
    buf_drop(&raw);
    tmail_app_reload(&app);
    app.focus = tmail_focus_list;
    screen(&app, 160, 40, shown);
    buf_drop(shown);
    open_first(&app);
    screen(&app, 160, 40, shown);
    tmail_app_drop(&app);
}

static bool from_row_has(const struct buf *shown, const char *text) {
    size_t y = row_with(shown, "From");
    if (y == SIZE_MAX) {
        return false;
    }
    str row = line_of(shown, y);
    return str_find(row, str_from(text)) < row.len;
}

static void a_long_sender_name_never_hides_the_address(void) {
    struct buf shown;
    reading("From: \"service@paypal.com <service@paypal.com> on behalf of PayPal Account Review Department, "
            "case 4471-2209-118\" <attacker@evil.example>",
            &shown);
    CHECK(from_row_has(&shown, "<attacker@evil.example>"));
    buf_drop(&shown);
    // A name that could pass for an address is quoted, as in To and Cc.
    reading("From: \"PayPal <service@paypal.com>\" <attacker2@evil.example>", &shown);
    CHECK(has(&shown, "\"PayPal <service@paypal.com>\" <attacker2@evil.example>"));
    buf_drop(&shown);
    // A long address keeps its domain.
    reading("From: <service@paypal.com.account-verification-secure-login-center-7781-and-some-more-padding.evil."
            "example>",
            &shown);
    CHECK(from_row_has(&shown, "evil.example"));
    buf_drop(&shown);
}

static void halfwidth_sound_marks_never_hide_the_address(void) {
    // No columns to unicode-width, one each as drawn: measured the first way, the name would push
    // the address out of the row.
    struct buf names[2];
    buf_init(&names[0], alloc_heap());
    buf_put(&names[0], STR("PayPal Security"));
    for (int i = 0; i < 6; i++) {
        buf_put_byte(&names[0], ' ');
        for (int k = 0; k < 10; k++) {
            buf_put(&names[0], STR("ﾞ"));
        }
    }
    buf_init(&names[1], alloc_heap());
    buf_put(&names[1], STR("PayPal Security "));
    for (int i = 0; i < 40; i++) {
        buf_put(&names[1], STR("ｶﾞ"));
    }
    for (size_t n = 0; n < 2; n++) {
        struct buf headers;
        buf_init(&headers, alloc_heap());
        buf_format(&headers, "From: \"%.*s\" <attacker@evil.example>", (int)names[n].len,
                   (const char *)names[n].ptr);
        buf_put_byte(&headers, 0);
        struct buf shown;
        reading((const char *)buf_str(&headers).ptr, &shown);
        CHECK(from_row_has(&shown, "<attacker@evil.example>"));
        buf_drop(&shown);
        buf_drop(&headers);
        buf_drop(&names[n]);
    }
}

static void every_reply_destination_is_shown(void) {
    struct buf headers;
    buf_init(&headers, alloc_heap());
    buf_put(&headers, STR("From: \"Alice Rivera\" <alice@example.com>\r\nReply-To: \"Alice Rivera\" "
                          "<alice@example.com>, <evil@evil.example>, \"Alice Rivera, Finance, "));
    for (int i = 0; i < 90; i++) {
        buf_put_byte(&headers, 'x');
    }
    buf_put(&headers, STR("\" <alice@example.com>"));
    buf_put_byte(&headers, 0);
    struct buf shown;
    reading((const char *)headers.ptr, &shown);
    size_t y = row_with(&shown, "Reply");
    CHECK(y != SIZE_MAX);
    if (y != SIZE_MAX) {
        str row = line_of(&shown, y);
        CHECK(str_find(row, STR("evil@evil.example")) < row.len);
    }
    buf_drop(&shown);
    buf_drop(&headers);
}

static void a_message_shows_its_headers_then_its_text(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    app.focus = tmail_focus_list;
    struct buf shown;
    screen(&app, 160, 40, &shown);
    buf_drop(&shown);
    open_first(&app);
    screen(&app, 160, 40, &shown);
    CHECK(has(&shown, "From  Alice Rivera <alice@example.com>"));
    CHECK(has(&shown, "To    Sam Taylor <me@example.org>"));
    CHECK(has(&shown, "Are we still on for noon?"));
    CHECK(has(&shown, "menu.pdf")); // the attachment
    buf_drop(&shown);
    // Narrow: the reader takes the window.
    screen(&app, 60, 30, &shown);
    CHECK(has(&shown, "Are we still on"));
    buf_drop(&shown);
    tmail_app_drop(&app);
}

static void tags_show_under_the_date(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    struct tmail_uid_flags set = {.uid = app.items.items[0].message.uid};
    tmail_bufs_push(&set.flags.tags, STR("travel"), app.a);
    tmail_bufs_push(&set.flags.tags, STR("work"), app.a);
    struct tmail_err err;
    CHECK(tmail_store_set_flags(&app.store, buf_str(&app.accounts.items[0].id), STR("INBOX"), &set, 1, &err) ==
          status_ok);
    tmail_flags_drop(&set.flags);
    tmail_app_reload(&app);
    open_first(&app);
    struct buf shown;
    screen(&app, 160, 40, &shown);
    size_t date = row_with(&shown, "Date  ");
    size_t tags = row_with(&shown, "Tags  #travel #work");
    CHECK(date != SIZE_MAX && tags == date + 1);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

// --- The ? popup (mod.rs's the_help_lists_the_keys_then_the_settings) -------------------------------

// Whether line holds words a then b, side by side.
static bool words_follow(str line, str a, str b) {
    str last = STR("");
    size_t i = 0;
    while (i < line.len) {
        while (i < line.len && line.ptr[i] == ' ') {
            i++;
        }
        size_t start = i;
        while (i < line.len && line.ptr[i] != ' ') {
            i++;
        }
        if (i == start) {
            break;
        }
        str word = str_slice(line, start, i - start);
        if (str_eq(last, a) && str_eq(word, b)) {
            return true;
        }
        last = word;
    }
    return false;
}

static void the_help_lists_the_keys_then_the_settings(void) {
    struct tmail_app app;
    app_new(&app);
    tmail_app_open_help(&app, tmail_help_keys);
    struct buf shown;
    screen(&app, 120, 40, &shown);
    CHECK(has(&shown, "reply to all"));
    str line = line_of(&shown, row_with(&shown, "check for mail"));
    CHECK(str_find(line, STR(" R ")) < line.len && str_find(line, STR("check every account now")) < line.len);
    line = line_of(&shown, row_with(&shown, "search here"));
    CHECK(words_follow(line, STR("/"), STR("search")));
    CHECK(!has(&shown, "Before sending"));
    buf_drop(&shown);
    tmail_app_open_help(&app, tmail_help_settings);
    screen(&app, 120, 40, &shown);
    CHECK(has(&shown, "Before sending"));
    CHECK(has(&shown, "Catppuccin Mocha"));
    line = line_of(&shown, row_with(&shown, "Catppuccin Mocha"));
    CHECK(str_find(line, STR("●")) == line.len);
    // The theme in use.
    line = line_of(&shown, row_with(&shown, "Terminal"));
    CHECK(str_find(line, STR("●")) < line.len);
    buf_drop(&shown);
    tmail_app_drop(&app);
}

// The settings tab's Enter changes the setting on its row; the demo keeps it for this run.
static void the_settings_tab_turns_a_setting_over_and_picks_a_theme(void) {
    struct tmail_app app;
    app_new(&app);
    CHECK(!app.has_data_dir);
    tmail_app_open_help(&app, tmail_help_settings);
    bool before = app.settings.confirm_send;
    struct tui_key_event down = tui_key_new(tui_key_code(tui_key_down), 0);
    struct tui_key_event enter = tui_key_new(tui_key_code(tui_key_enter), 0);
    for (size_t i = 0; i < TMAIL_HELP_CONFIRM_SEND; i++) {
        tmail_app_on_key(&app, down);
    }
    tmail_app_on_key(&app, enter);
    CHECK(app.settings.confirm_send == !before);
    struct buf shown;
    screen(&app, 120, 40, &shown);
    str line = line_of(&shown, row_with(&shown, "Before sending"));
    CHECK(str_find(line, before ? STR("[ ]") : STR("[✓]")) < line.len);
    buf_drop(&shown);
    // G goes to the last theme; Enter puts it on.
    tmail_app_on_key(&app, tui_key_new(tui_char('G'), 0));
    CHECK(app.help.selected == TMAIL_HELP_LAST);
    tmail_app_on_key(&app, enter);
    str last = tmail_theme_id(TMAIL_THEME_COUNT - 1);
    CHECK(str_eq(buf_str(&app.settings.theme), last));
    struct tmail_colors colors;
    tmail_colors_named(last, &colors);
    CHECK(tmail_colors_eq(&app.colors, &colors));
    tmail_colors_drop(&colors);
    // Esc closes it, and keys go to the panes again.
    tmail_app_on_key(&app, tui_key_new(tui_key_code(tui_key_esc), 0));
    CHECK(!app.has_help);
    tmail_app_drop(&app);
}

// --- The command palette (ui/palette.rs's the_palette_draws_fzts_rows_with_the_picked_one_lit) -------

static void the_palette_draws_fzts_rows_with_the_picked_one_lit(void) {
    struct tmail_app app;
    app_new(&app);
    with_mail(&app);
    tmail_app_on_key(&app, tui_key_new(tui_char('/'), 0));
    struct tui_buffer b;
    drawn(&app, 100, 30, &b);
    tui_buffer_drop(&b);
    tmail_app_after_draw(&app); // laid out for the window's palette
    const char *query = "reply";
    for (size_t i = 0; query[i] != 0; i++) {
        tmail_app_on_key(&app, tui_key_new(tui_char((unsigned char)query[i]), 0));
    }
    struct buf shown;
    screen(&app, 100, 30, &shown);
    CHECK(has(&shown, " Commands "));
    CHECK(has(&shown, " › reply"));
    size_t y = row_with(&shown, "reply to the sender");
    CHECK(y != SIZE_MAX);
    drawn(&app, 100, 30, &b);
    uint16_t x = column_of(&b, (uint16_t)y, "reply");
    CHECK(x != UINT16_MAX);
    const struct tui_cell *cell = tui_buffer_cell(&b, x, (uint16_t)y);
    CHECK(tui_color_eq(cell->fg, app.colors.accent)); // a matched letter is lit
    CHECK(tui_color_eq(cell->bg, app.colors.selected)); // the picked row
    tui_buffer_drop(&b);
    buf_drop(&shown);
    // Why fzt refused, until any key.
    tmail_app_palette_close(&app);
    struct tmail_palette *p = ALLOC_ZEROED(app.a, struct tmail_palette, 1);
    p->kind = tmail_palette_failed;
    buf_init(&p->why, app.a);
    buf_put(&p->why, STR("fzt: loading menu: bad"));
    app.palette = p;
    screen(&app, 100, 30, &shown);
    CHECK(has(&shown, "couldn't open") && has(&shown, "fzt: loading menu: bad"));
    buf_drop(&shown);
    tmail_app_on_key(&app, tui_key_new(tui_char('x'), 0));
    CHECK(app.palette == nullptr);
    tmail_app_drop(&app);
}

// ui/palette.rs's the_info_panel_names_the_repo_and_build, with buildinfo's lines for this build.
static void the_info_panel_names_the_repo_and_build(void) {
    struct tmail_app app;
    app_new(&app);
    tmail_app_show_info(&app);
    struct buf shown;
    screen(&app, 120, 30, &shown);
    CHECK(has(&shown, " tuimail ") && has(&shown, "any key closes"));
    str line = line_of(&shown, row_with(&shown, "Version"));
    CHECK(str_find(line, buildinfo_version()) < line.len);
    CHECK(row_with(&shown, "Repo") < row_with(&shown, "Checkout"));
    buf_drop(&shown);
    // Every size draws.
    for (uint16_t width = 1; width <= 201; width += 50) {
        screen(&app, width, (uint16_t)(width / 5 + 1), &shown);
        buf_drop(&shown);
    }
    tmail_app_drop(&app);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    // The themes' names are kept for the process's life (alloc_process): the settings tab reads them.
    (void)tmail_theme_name(0);
    size_t before = alloc_live();
    // SQLite starts in sqlite_world_memory, inside what's counted: what it keeps until it's shut
    // down (its cipher's VFS and lock, its page cache's start, its mutexes) goes back at the
    // sqlite3_shutdown below.
    sqlite_world_memory();
    with_no_account_the_list_says_where_to_add_one();
    text_is_cut_to_fit_with_an_ellipsis();
    an_emoji_drawn_wide_is_cut_as_wide();
    key_hints_show_their_keys_in_the_accent_color_and_fit_whole();
    every_size_of_window_draws();
    messages_show_newest_first_unread_in_bold();
    accounts_at_one_provider_are_told_apart();
    a_conversation_is_drawn_as_a_tree_its_replies_by_their_text();
    a_row_with_a_wide_emoji_keeps_its_dates_in_line();
    tags_follow_the_subject_in_their_color();
    a_long_sender_name_never_hides_the_address();
    halfwidth_sound_marks_never_hide_the_address();
    every_reply_destination_is_shown();
    a_message_shows_its_headers_then_its_text();
    tags_show_under_the_date();
    the_help_lists_the_keys_then_the_settings();
    the_palette_draws_fzts_rows_with_the_picked_one_lit();
    the_info_panel_names_the_repo_and_build();
    the_settings_tab_turns_a_setting_over_and_picks_a_theme();
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("ui_test");
}
