// A trial of the mail window over the cluster's tuimail, on the PC and until the time the house's settings say (`settings set ix.mail_trial_until`):
// the window's own code (app.c, ui.c, asked.c), given keys by this file and drawn into cells nobody sees, for a PC nobody sits at. A window that
// somebody opens there meanwhile has its mail where it always has.
//
// Over his mail it opens letters that are here, searches, and goes back and forth between the cluster's tuimail and ix; it marks nothing read. Once on a
// PC, however often a trial is set there, it asks for a star, which the service is to refuse, and looks that none came of it. Over the made-up service (ix.mail_trial_made_up), with
// a made-up mailbox behind it and changes on, it changes mail and undoes it, and writes a letter: nothing of that reaches ix's own database.
//
// ix.log gets counts and times alone, and what the window says of the star. It goes with the comparison (compare.c), when the windows are over.
#include <base/codec.h>
#include <retry.h>
#include <stdatomic.h>
#include <string.h>

#include "app.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/thread.h"
#include "split.h"
#include "store.h"
#include "tui_event.h"

#include "tuimail/calls.h"

#define TRIAL_ACCOUNT "trial@example.org" // the made-up mailbox
#define TRIAL_WORD "invoice"              // looked for in his mail: common, and no secret
enum : uint64_t {
    trial_look_ms = 15'000,    // how often it is asked whether there is a trial
    trial_every_ms = 300'000,  // from one round's end to the next
    trial_wait_ms = 30'000,    // for a letter, or for a change to be made
    trial_draft_ms = 150'000,  // the service waits a minute before it puts one in Drafts
    trial_quiet_ms = 20'000,   // after the refused star: does anything ask again
};
enum : size_t { trial_letters = 5, trial_attached = 3, trial_rows = 200 };

// The service, and how often a change was asked of it.
struct trial_line {
    struct lang_line to;
    atomic_uint changes;
};

struct trial {
    struct trial_line his, made_up;
    struct lang_line his_split, made_up_split;
    uint32_t (*until)(bool *made_up);
    struct retry_stop *stop;
    struct tui_buffer cells;
    uint32_t round;
};

STATUS static enum status trial_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                     const struct lang_asking *how, bool *stale, struct error *err) {
    struct trial_line *l = backend;
    if (call->changes) {
        atomic_fetch_add(&l->changes, 1);
    }
    return lang_line_ask(&l->to, call, a, in, out, how, stale, err);
}

STATUS static enum status trial_follow(void *backend, str follow, struct retry_stop *stop, struct buf *told, struct error *err) {
    struct trial_line *l = backend;
    struct lang_made_of made;
    lang_made_of_init(&made);
    buf_put(&made.follow, follow);
    uint64_t number = 0;
    const enum status st = lang_line_follow(&l->to, &made, false, stop, &number, err);
    lang_made_of_drop(&made);
    if (st == status_ok) {
        lang_line_told_put(number, told);
    }
    return st;
}

// In ix's place behind the made-up service: nothing waits there, and nothing is taken.
STATUS static enum status trial_no_ix(void *backend, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                      const struct lang_asking *how, bool *stale, struct error *err) {
    (void)backend, (void)a, (void)in, (void)out, (void)stale;
    if (!str_eq(call->name, tmail_rec_asks_call.name) && !str_eq(call->name, tmail_rec_accounts_call.name) &&
        !(str_eq(call->name, tmail_rec_edit_changes_call.name))) {
        error_set(err, "the trial has no mail in ix");
        return status_failed;
    }
    if (how->made_of != nullptr) {
        how->made_of->looks = 1;
        how->made_of->number = 1;
        buf_put(&how->made_of->follow, STR("1"));
    }
    return status_ok;
}

static bool trial_never(void *ctx) {
    (void)ctx;
    return false;
}

STATUS static enum status trial_no_news(void *backend, str follow, struct retry_stop *stop, struct buf *told, struct error *err) {
    (void)backend, (void)follow, (void)told;
    struct retry_ready *none = retry_ready_new();
    const enum status st = retry_ready_wait(none, STR("news of no mail"), retry_no_limit, stop, trial_never, nullptr, err);
    retry_ready_free(none);
    return st;
}

static bool trial_on(const struct trial *t, bool *made_up) {
    return (int64_t)t->until(made_up) * 1000 > platform_unix_ms();
}

// ---- a window

// The loop of run.c, without a terminal, until done says so. The ms it took; UINT64_MAX: it wasn't within most_ms.
typedef bool trial_done_fn(struct tmail_app *app, void *ctx);

static uint64_t trial_turns(struct trial *t, struct tmail_app *app, trial_done_fn *done, void *ctx, uint64_t most_ms) {
    const uint64_t began = platform_timer_ms();
    for (;;) {
        tui_buffer_reset(&t->cells);
        tmail_ui_draw(app, &t->cells);
        tmail_app_after_draw(app);
        tmail_app_writing_turn(app);
        const uint64_t took = platform_timer_ms() - began;
        if (done(app, ctx)) {
            return took;
        }
        if (took >= most_ms) {
            return UINT64_MAX;
        }
        (void)tmail_app_wait_event(app, 100);
        tmail_app_on_tick(app);
    }
}

static bool trial_no(struct tmail_app *app, void *ctx) {
    (void)app, (void)ctx;
    return false;
}

static void trial_press(struct tmail_app *app, uint32_t ch) { tmail_app_on_key(app, tui_key_new(tui_char(ch), 0)); }

// A window over line, its accounts the made-up one or the PC's. nullptr: why is said.
static struct tmail_app *trial_opens(const struct lang_line *line, bool made_up, struct tmail_limit *limit, struct error *err) {
    struct allocator *a = alloc_heap();
    struct tmail_accounts accounts = {};
    if (made_up) {
        struct tmail_account *me = DECL_PUSH(accounts, a);
        tmail_account_init(me, a);
        buf_drop(&me->email);
        buf_init(&me->email, a);
        buf_put(&me->email, STR(TRIAL_ACCOUNT));
    } else {
        struct tmail_bufs warnings = {};
        if (tmail_accounts_load(&accounts, &warnings, a, err) != status_ok) {
            return nullptr;
        }
        tmail_bufs_drop(&warnings);
    }
    if (accounts.len == 0) {
        error_set(err, "this PC has no accounts");
        return nullptr;
    }
    struct tmail_store store = {.limit = limit};
    struct tmail_err why;
    if (tmail_store_open_on(&store, *line, &why) != status_ok) {
        const str text = tmail_err_text(&why);
        error_set(err, "%.*s", (int)text.len, text.ptr);
        tmail_accounts_drop(&accounts);
        return nullptr;
    }
    struct tmail_settings settings;
    tmail_settings_init(&settings, a);
    settings.mark_read = false;
    settings.agents = false;
    settings.confirm_delete = false;
    settings.notifications = tmail_notifications_off;
    struct tmail_app *app = ALLOC_ZEROED(a, struct tmail_app, 1);
    tmail_app_init(app, a, &store, &settings, accounts.items, accounts.len, false, nullptr, false);
    tmail_accounts_drop(&accounts);
    tmail_app_follow(app);
    return app;
}

static void trial_closes(struct tmail_app *app) {
    tmail_app_drop(app);
    ALLOC_DROP(alloc_heap(), app, 1);
}

// ---- over his mail

// Added up in a round, for the line in ix.log.
struct trial_look {
    uint64_t open_ms, folder_ms, whole_ms, letter_ms, search_ms; // the longest of each; whole: with the rows past the first
    size_t accounts, folders, rows, letters, unread_now, attachments, attachment_bytes, attachments_differ, found, archive_found;
    uint32_t rows_print; // of which messages the inbox lists
    size_t failed;
};

static void trial_most(uint64_t *most, uint64_t ms) {
    if (ms > *most) {
        *most = ms;
    }
}

static bool trial_read(struct tmail_app *app, void *ctx) {
    (void)ctx;
    return app->reader == nullptr || app->reader->has_body || app->reader->has_error;
}

static bool trial_all_connected(struct tmail_app *app, void *ctx) {
    (void)ctx;
    for (size_t i = 0; i < app->accounts.len; i++) {
        if (app->accounts.items[i].state.kind == tmail_state_connecting) {
            return false;
        }
    }
    return true;
}

static bool trial_whole(struct tmail_app *app, void *ctx) {
    (void)ctx;
    return !app->list_part;
}

// The letter under the cursor opened as Enter does, and its attachments held against those of ix's copy.
static void trial_letter(struct trial *t, struct tmail_app *app, struct trial_look *l, bool *attached) {
    tmail_app_open_selected(app, true);
    const uint64_t ms = trial_turns(t, app, trial_read, nullptr, trial_wait_ms);
    const struct tmail_app_reader *r = app->reader;
    *attached = false;
    if (ms == UINT64_MAX || r == nullptr || !r->has_body) {
        l->unread_now++;
        return;
    }
    l->letters++;
    trial_most(&l->letter_ms, ms);
    if (r->parsed.attachments.len == 0) {
        return;
    }
    *attached = true;
    struct tmail_store ix = {.line = tmail_line()};
    struct buf raw;
    buf_init(&raw, alloc_heap());
    bool found = false;
    struct tmail_err err;
    const bool has = tmail_store_body(&ix, buf_str(&app->accounts.items[r->account].id), buf_str(&r->folder), r->uid, &raw, &found, &err) == status_ok && found;
    for (size_t i = 0; i < r->parsed.attachments.len; i++) {
        struct buf name, here, there;
        buf_init(&name, alloc_heap());
        buf_init(&here, alloc_heap());
        buf_init(&there, alloc_heap());
        const uint32_t index = r->parsed.attachments.items[i].index;
        if (tmail_attachment(buf_str(&r->raw), index, &name, &there)) {
            l->attachments++;
            l->attachment_bytes += there.len;
            buf_clear(&name);
            l->attachments_differ += has && (!tmail_attachment(buf_str(&raw), index, &name, &here) || !str_eq(buf_str(&here), buf_str(&there)));
        }
        buf_drop(&there);
        buf_drop(&here);
        buf_drop(&name);
    }
    buf_drop(&raw);
}

static bool trial_has_body(struct tmail_app *app, const struct tmail_item *it, struct buf *raw) {
    bool found = false;
    struct tmail_err err;
    return tmail_store_body(&app->store, buf_str(&app->accounts.items[it->account].id), buf_str(&it->message.folder), it->message.uid, raw, &found, &err) ==
               status_ok &&
           found;
}

static void trial_reads(struct trial *t, struct tmail_app *app, struct trial_look *l) {
    if (trial_turns(t, app, trial_all_connected, nullptr, trial_wait_ms) == UINT64_MAX) {
        l->failed++;
    }
    l->accounts = app->accounts.len;
    l->rows = app->items.len;
    uint64_t print = TMAIL_HASH_START;
    for (size_t i = 0; i < app->items.len && i < trial_rows; i++) {
        print = tmail_hash(print, (str){(const char *)&app->items.items[i].message.uid, sizeof(uint32_t)});
    }
    l->rows_print = (uint32_t)(print ^ print >> 32U);
    size_t opened = 0, attached = 0;
    for (size_t i = 0; i < app->items.len && i < trial_rows && (opened < trial_letters || attached < trial_attached); i++) {
        const struct tmail_item *it = &app->items.items[i];
        if (opened >= trial_letters && !it->message.summary.attachments) {
            continue;
        }
        struct buf raw;
        buf_init(&raw, alloc_heap());
        const bool has = trial_has_body(app, it, &raw); // one that isn't would be downloaded for it
        buf_drop(&raw);
        if (!has) {
            continue;
        }
        app->selected = i;
        app->focus = tmail_focus_list;
        bool with = false;
        trial_letter(t, app, l, &with);
        opened++;
        attached += with;
        tmail_app_reader_close(app);
    }
    app->focus = tmail_focus_list;

    // Each folder, as he goes through them.
    for (size_t i = 0; i < app->accounts.len; i++) {
        for (size_t k = 0; k < app->accounts.items[i].folders.len; k++) {
            struct tmail_app_place place = {.account = i};
            buf_init(&place.folder, app->a);
            buf_put(&place.folder, buf_str(&app->accounts.items[i].folders.items[k].name));
            const uint64_t began = platform_timer_ms();
            tmail_app_open_place(app, &place);
            tui_buffer_reset(&t->cells);
            tmail_ui_draw(app, &t->cells);
            trial_most(&l->folder_ms, platform_timer_ms() - began);
            l->folders++;
            l->failed += app->list_failed;
            (void)trial_turns(t, app, trial_whole, nullptr, trial_wait_ms);
            trial_most(&l->whole_ms, platform_timer_ms() - began);
            l->failed += app->list_part;
        }
    }

    // The words looked for in what is kept, and in the archive.
    const str query = STR(TRIAL_WORD);
    for (size_t i = 0; i < app->accounts.len; i++) {
        struct tmail_messages found = {};
        struct tmail_err err;
        const uint64_t began = platform_timer_ms();
        if (tmail_app_list_read(&app->store, buf_str(&app->accounts.items[i].id), nullptr, &query, TMAIL_MAX_LISTED, &found, alloc_heap(), &err) == status_ok) {
            l->found += found.len;
        } else {
            l->failed++;
        }
        trial_most(&l->search_ms, platform_timer_ms() - began);
        tmail_messages_drop(&found);
    }
    struct tmail_founds found = {};
    struct tmail_err err;
    if (tmail_store_search_archive(&app->store, query, 50, &found, app->a, &err) == status_ok) {
        l->archive_found = found.len;
    } else {
        l->failed++;
    }
    tmail_founds_drop(&found);
}

static void trial_say(const char *message, str where, const struct buf *counts) {
    platform_log_fields(logline_level_info, str_from(message), (struct platform_log_field[]){{STR("where"), where, true}, {STR("counts"), buf_str(counts), true}}, 2);
}

// What a search found of an account is held against what the other place finds: the rows that one alone has, and why, in counts.
static bool trial_same(const struct tmail_message *a, const struct tmail_message *b) {
    return a->uid == b->uid && str_eq(buf_str(&a->folder), buf_str(&b->folder));
}

static bool trial_holds(const struct buf *text) {
    struct buf low;
    buf_init(&low, alloc_heap());
    for (size_t i = 0; i < text->len; i++) {
        const char c = text->ptr[i];
        buf_put_byte(&low, (uint8_t)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    }
    const bool is = str_find(buf_str(&low), STR(TRIAL_WORD)) < low.len;
    buf_drop(&low);
    return is;
}

static void trial_only(const struct trial *t, str account, const struct tmail_messages *has, const struct tmail_messages *other, bool at_service, struct buf *said) {
    size_t alone = 0, not_there = 0, by_preview = 0, by_header = 0, other_preview = 0;
    struct tmail_store store = {.line = at_service ? tmail_line() : t->his.to};
    for (size_t i = 0; i < has->len; i++) {
        const struct tmail_message *m = &has->items[i];
        bool both = false;
        for (size_t k = 0; k < other->len && !both; k++) {
            both = trial_same(m, &other->items[k]);
        }
        if (both) {
            continue;
        }
        alone++;
        const struct tmail_summary *s = &m->summary;
        const bool header = trial_holds(&s->subject) || trial_holds(&s->from.name) || trial_holds(&s->from.addr) || trial_holds(&s->to) || trial_holds(&s->cc);
        by_header += header;
        by_preview += !header && trial_holds(&m->preview);
        struct tmail_message there;
        bool found = false;
        struct tmail_err err;
        if (tmail_store_message(&store, account, buf_str(&m->folder), m->uid, &there, &found, alloc_heap(), &err) != status_ok || !found) {
            not_there++;
            continue;
        }
        other_preview += !str_eq(buf_str(&there.preview), buf_str(&m->preview));
        tmail_message_drop(&there);
    }
    buf_format(said, "; %s alone %zu: the word in a header %zu, in the preview alone %zu; at the other place not there %zu, with another preview %zu",
               at_service ? "the service" : "ix", alone, by_header, by_preview, not_there, other_preview);
}

static void trial_differ(const struct trial *t, const struct tmail_app *app) {
    const str query = STR(TRIAL_WORD);
    for (size_t i = 0; i < app->accounts.len; i++) {
        const str id = buf_str(&app->accounts.items[i].id);
        struct tmail_store places[2] = {{.line = t->his.to}, {.line = tmail_line()}};
        struct tmail_messages found[2] = {};
        struct tmail_err err;
        bool read = true;
        for (size_t k = 0; k < 2; k++) {
            read = tmail_app_list_read(&places[k], id, nullptr, &query, TMAIL_MAX_LISTED, &found[k], alloc_heap(), &err) == status_ok && read;
        }
        struct buf said;
        buf_init(&said, alloc_heap());
        buf_format(&said, "account %zu: the service %zu, ix %zu", i + 1, found[0].len, found[1].len);
        if (read) {
            trial_only(t, id, &found[0], &found[1], true, &said);
            trial_only(t, id, &found[1], &found[0], false, &said);
        } else {
            buf_put(&said, STR("; not both could be read"));
        }
        trial_say("tuimail: what a search found at one place alone", STR("both"), &said);
        buf_drop(&said);
        for (size_t k = 0; k < 2; k++) {
            tmail_messages_drop(&found[k]);
        }
    }
}

static void trial_failed(str where, const struct error *err) {
    platform_log_fields(logline_level_warn, STR("tuimail: the trial's window couldn't open"),
                        (struct platform_log_field[]){{STR("where"), where, true}, {STR("why"), error_text(err), true}}, 2);
}

static void trial_window(struct trial *t, const struct lang_line *line, str where) {
    struct tmail_limit *limit = tmail_limit_new();
    struct trial_look l = {};
    struct error err;
    const uint64_t began = platform_timer_ms();
    struct tmail_app *app = trial_opens(line, false, limit, &err);
    if (app == nullptr) {
        trial_failed(where, &err);
        tmail_limit_free(limit);
        return;
    }
    l.open_ms = platform_timer_ms() - began;
    trial_reads(t, app, &l);
    trial_closes(app);
    tmail_limit_free(limit);
    struct buf said;
    buf_init(&said, alloc_heap());
    buf_format(&said,
               "round %u, accounts %zu, open %llu ms, inbox rows %zu print %08x, letters %zu in %llu ms at most, not readable %zu, attachments %zu of %zu bytes, "
               "unlike ix's %zu, folders %zu in %llu ms at most, whole in %llu ms, found %zu in %llu ms at most, in the archive %zu, failed %zu",
               t->round, l.accounts, (unsigned long long)l.open_ms, l.rows, l.rows_print, l.letters, (unsigned long long)l.letter_ms, l.unread_now, l.attachments,
               l.attachment_bytes, l.attachments_differ, l.folders, (unsigned long long)l.folder_ms, (unsigned long long)l.whole_ms, l.found, (unsigned long long)l.search_ms, l.archive_found,
               l.failed);
    trial_say("tuimail: the trial's window read the mail", where, &said);
    buf_drop(&said);
}

// ---- the star that is to be refused, once

// Kept in tuimail's folder, so a restart of ix asks for none again: the trial's end, the account's place, the UID and the folder, in words.
struct trial_star {
    uint64_t until, account, uid;
    struct buf folder;
};

STATUS static enum status trial_star_path(struct buf *out, struct error *err) {
    if (tmail_data_dir(out, err) != status_ok || platform_dir_create_all(buf_str(out), err) != status_ok) { // none where no mail was read yet
        return status_failed;
    }
    buf_put(out, STR("/trial.star"));
    return status_ok;
}

static bool trial_star_recall(struct trial_star *s) {
    struct buf path, text;
    buf_init(&path, alloc_heap());
    buf_init(&text, alloc_heap());
    struct error err;
    bool is = trial_star_path(&path, &err) == status_ok && platform_file_read(buf_str(&path), &text, &err) == status_ok;
    str rest = buf_str(&text);
    uint64_t *const numbers[] = {&s->until, &s->account, &s->uid};
    for (size_t i = 0; is && i < 3; i++) {
        const size_t end = str_find(rest, STR(" "));
        is = end < rest.len && decimal_parse_u64(str_slice(rest, 0, end), UINT64_MAX, numbers[i]);
        rest = is ? str_slice(rest, end + 1, rest.len - end - 1) : rest;
    }
    if (is) {
        buf_put(&s->folder, rest);
    }
    buf_drop(&text);
    buf_drop(&path);
    return is;
}

STATUS static enum status trial_star_keep(const struct trial_star *s, struct error *err) {
    struct buf path, text;
    buf_init(&path, alloc_heap());
    buf_init(&text, alloc_heap());
    buf_format(&text, "%llu %llu %llu %.*s", (unsigned long long)s->until, (unsigned long long)s->account, (unsigned long long)s->uid, (int)s->folder.len, s->folder.ptr);
    const enum status st = trial_star_path(&path, err) == status_ok ? platform_file_replace_unsynced(buf_str(&path), buf_str(&text), err) : status_failed;
    buf_drop(&text);
    buf_drop(&path);
    return st;
}

static const char *trial_starred(struct lang_line line, str account, str folder, uint32_t uid) {
    struct tmail_store store = {.line = line};
    struct tmail_message m;
    bool found = false;
    struct tmail_err err;
    if (tmail_store_message(&store, account, folder, uid, &m, &found, alloc_heap(), &err) != status_ok) {
        return "not known";
    }
    if (!found) {
        return "gone";
    }
    const bool is = m.flags.flagged;
    tmail_message_drop(&m);
    return is ? "yes" : "no";
}

static bool trial_checked(struct tmail_app *app, void *ctx) {
    return app->accounts.items[*(const size_t *)ctx].syncing.len == 0;
}

// The star of the letter at place at, set and taken off again, or only taken off, and what the mail server has of it after each.
static void trial_star_turned(struct trial *t, struct tmail_app *app, const struct trial_star *s, size_t at, bool sets, struct buf *said) {
    app->selected = at;
    app->focus = tmail_focus_list;
    app->has_status = false;
    size_t account = (size_t)s->account;
    const str id = buf_str(&app->accounts.items[account].id);
    for (size_t on = sets ? 0 : 1; on < 2; on++) {
        const uint32_t before = atomic_load(&t->his.changes);
        trial_press(app, 's');
        const str status = app->has_status ? buf_str(&app->status.text) : (str){};
        // What it says begins so when it is no: nothing of a letter is in that.
        buf_format(said, "%s: it says \"%.*s\"", on == 0 ? "on" : " off", str_starts_with(status, STR("Not")) ? (int)status.len : 0, status.ptr);
        (void)trial_turns(t, app, trial_no, nullptr, trial_quiet_ms);
        buf_format(said, ", asked %u", atomic_load(&t->his.changes) - before);
        tmail_app_check(app, account, buf_str(&s->folder)); // ix asks the mail server, so what ix has then is the server's
        const uint64_t ms = trial_turns(t, app, trial_checked, &account, trial_wait_ms);
        (void)trial_turns(t, app, trial_no, nullptr, trial_quiet_ms);
        buf_format(said, ", waiting %zu; a star at the service: %s, in ix: %s, which had %s the mail server", (size_t)app->accounts.items[account].waiting,
                   trial_starred(t->his.to, id, buf_str(&s->folder), (uint32_t)s->uid), trial_starred(tmail_line(), id, buf_str(&s->folder), (uint32_t)s->uid),
                   ms == UINT64_MAX ? "not yet asked" : "asked");
    }
}

static void trial_star(struct trial *t, struct tmail_app *app, uint64_t until) {
    struct trial_star s = {.until = until};
    buf_init(&s.folder, alloc_heap());
    size_t at = SIZE_MAX;
    for (size_t i = 0; i < app->items.len && i < trial_rows && at == SIZE_MAX; i++) {
        const struct tmail_item *it = &app->items.items[i];
        struct buf raw;
        buf_init(&raw, alloc_heap());
        if (!it->message.flags.flagged && trial_has_body(app, it, &raw) && tmail_bulk(buf_str(&raw))) {
            at = i;
        }
        buf_drop(&raw);
    }
    struct buf said;
    buf_init(&said, alloc_heap());
    struct error err;
    if (at == SIZE_MAX) {
        buf_put(&said, STR("no bulk mail without a star"));
    } else {
        s.account = app->items.items[at].account;
        s.uid = app->items.items[at].message.uid;
        buf_put(&s.folder, buf_str(&app->items.items[at].message.folder));
    }
    if (at != SIZE_MAX && trial_star_keep(&s, &err) != status_ok) { // it could be asked for again after a restart
        buf_format(&said, "none, as that can't be kept: %s", err.text);
    } else if (at != SIZE_MAX) {
        trial_star_turned(t, app, &s, at, true, &said);
    }
    trial_say("tuimail: the trial's window asked for a star", STR("the cluster's tuimail"), &said);
    buf_drop(&said);
    buf_drop(&s.folder);
}

static bool trial_searched(struct tmail_app *app, void *ctx) {
    (void)ctx;
    struct buf said;
    buf_init(&said, alloc_heap());
    tmail_app_searching_said(app, false, &said);
    const bool done = said.len == 0;
    buf_drop(&said);
    return done;
}

static void trial_once(struct trial *t, uint64_t until) {
    struct trial_star was = {};
    buf_init(&was.folder, alloc_heap());
    const bool done = trial_star_recall(&was); // whatever trial that was in
    struct tmail_limit *limit = tmail_limit_new();
    struct error err;
    struct tmail_app *app = trial_opens(&t->his_split, false, limit, &err);
    if (app == nullptr) {
        trial_failed(STR("the cluster's tuimail"), &err);
    } else if (done) { // only looked at again
        struct buf said;
        buf_init(&said, alloc_heap());
        if (was.account < app->accounts.len) {
            const str id = buf_str(&app->accounts.items[was.account].id);
            buf_format(&said, "at the service: %s, in ix: %s", trial_starred(t->his.to, id, buf_str(&was.folder), (uint32_t)was.uid),
                       trial_starred(tmail_line(), id, buf_str(&was.folder), (uint32_t)was.uid));
        }
        // One that a restart of ix left there.
        for (size_t i = 0; i < app->items.len; i++) {
            const struct tmail_item *it = &app->items.items[i];
            if (it->account == was.account && it->message.uid == was.uid && it->message.flags.flagged && str_eq(buf_str(&it->message.folder), buf_str(&was.folder))) {
                buf_put(&said, STR(";"));
                trial_star_turned(t, app, &was, i, false, &said);
                break;
            }
        }
        trial_say("tuimail: whether the letter of the trial's star has one", STR("both"), &said);
        buf_drop(&said);
        trial_differ(t, app);
    } else {
        // The search as he makes it: what is kept, then the server's own answer, by ix.
        const size_t rows = app->items.len;
        tmail_app_run_search(app, STR(TRIAL_WORD));
        const size_t at_once = app->items.len;
        const uint64_t ms = trial_turns(t, app, trial_searched, nullptr, trial_wait_ms);
        struct buf said;
        buf_init(&said, alloc_heap());
        buf_format(&said, "at once %zu, with the servers' %zu, their answer %s %llu ms", at_once, app->items.len, ms == UINT64_MAX ? "not within" : "in",
                   (unsigned long long)(ms == UINT64_MAX ? trial_wait_ms : ms));
        tmail_app_search_end(app);
        tmail_app_reload(app);
        trial_differ(t, app);
        buf_format(&said, "; the list after it %s", app->items.len == rows ? "as before" : "another");
        trial_say("tuimail: the trial's window searched", STR("the cluster's tuimail"), &said);
        buf_drop(&said);
        trial_star(t, app, until);
    }
    if (app != nullptr) {
        trial_closes(app);
    }
    tmail_limit_free(limit);
    buf_drop(&was.folder);
}

// ---- over the made-up mailbox, changes on

// What a step waits for of the letter it is about, asked of the service itself.
struct trial_step {
    struct trial *t;
    str folder;
    uint32_t uid;
    enum : uint8_t { trial_is_starred, trial_is_not_starred, trial_is_read, trial_is_unread, trial_is_tagged, trial_is_not_tagged, trial_is_gone, trial_is_there,
                     trial_drafts, trial_no_drafts } what;
    uint32_t trash; // how many it had
};

static uint32_t trial_total(struct tmail_app *app, enum tmail_folder_role role) {
    const struct tmail_folder *f = tmail_app_folder_for(&app->accounts.items[0], role);
    uint32_t unread = 0, total = 0;
    struct tmail_err err;
    return f != nullptr && tmail_store_count(&app->store, buf_str(&app->accounts.items[0].id), buf_str(&f->name), &unread, &total, &err) == status_ok ? total
                                                                                                                                              : UINT32_MAX;
}

static bool trial_made(struct tmail_app *app, void *ctx) {
    const struct trial_step *s = ctx;
    if (s->what == trial_drafts || s->what == trial_no_drafts) {
        // The service has it as it is now, or knows that it is over.
        const struct tmail_app_writing *w = &app->writing;
        return !w->busy && (s->what == trial_no_drafts ? w->len == 0 : w->len == 1 && w->letters[0].version > s->uid);
    }
    if (app->accounts.items[0].waiting > 0) { // not yet made at the mail server
        return false;
    }
    if (s->what == trial_is_gone || s->what == trial_is_there) {
        return trial_total(app, tmail_folder_inbox) == s->uid && trial_total(app, tmail_folder_trash) == s->trash;
    }
    struct tmail_store store = {.line = s->t->made_up.to};
    struct tmail_message m;
    bool found = false;
    struct tmail_err err;
    if (tmail_store_message(&store, STR(TRIAL_ACCOUNT), s->folder, s->uid, &m, &found, alloc_heap(), &err) != status_ok || !found) {
        return false;
    }
    bool is = false;
    switch (s->what) {
    case trial_is_starred: is = m.flags.flagged; break;
    case trial_is_not_starred: is = !m.flags.flagged; break;
    case trial_is_read: is = m.flags.seen; break;
    case trial_is_unread: is = !m.flags.seen; break;
    case trial_is_tagged: is = m.flags.tags.len > 0; break;
    case trial_is_not_tagged: is = m.flags.tags.len == 0; break;
    case trial_is_gone:
    case trial_is_there:
    case trial_drafts:
    case trial_no_drafts: break; // answered above
    }
    tmail_message_drop(&m);
    return is;
}

static void trial_tags(struct tmail_app *app, bool on) {
    struct tmail_keys targets = {};
    tmail_app_targets(app, &targets);
    struct tmail_groups groups = {};
    tmail_app_grouped(targets.items, targets.len, &groups, app->a);
    for (size_t g = 0; g < groups.len; g++) { // as tmail_app_pick_tag has it
        (void)tmail_app_uidvalidity_read(app, groups.items[g].account, buf_str(&groups.items[g].folder), &groups.items[g].uidvalidity);
    }
    tmail_app_tag(app, &groups, STR("trial"), on);
    tmail_groups_drop(&groups);
    tmail_keys_drop(&targets);
}

// Its steps, one after the other; the first that wasn't made ends it.
static void trial_changes(struct trial *t, struct tmail_app *app, struct buf *said) {
    if (trial_turns(t, app, trial_all_connected, nullptr, trial_wait_ms) == UINT64_MAX || app->items.len == 0) {
        buf_put(said, STR("no mail to change"));
        return;
    }
    app->selected = 0;
    app->focus = tmail_focus_list;
    struct buf folder;
    buf_init(&folder, alloc_heap());
    buf_put(&folder, buf_str(&app->items.items[0].message.folder));
    const uint32_t uid = app->items.items[0].message.uid, inbox = trial_total(app, tmail_folder_inbox), trash = trial_total(app, tmail_folder_trash);
    const bool was_read = app->items.items[0].message.flags.seen;
    static const char *const names[] = {"star", "star undone", "read", "read undone", "tag", "tag undone", "to Trash", "back from Trash",
                                        "letter in Drafts", "letter's next version", "letter given up"};
    uint64_t most = 0;
    size_t made = 0;
    for (; made < sizeof names / sizeof names[0]; made++) {
        struct trial_step s = {.t = t, .folder = buf_str(&folder), .uid = uid, .trash = trash};
        switch (made) {
        case 0: trial_press(app, 's'); s.what = trial_is_starred; break;
        case 1: trial_press(app, 'z'); s.what = trial_is_not_starred; break;
        case 2: trial_press(app, 'u'); s.what = was_read ? trial_is_unread : trial_is_read; break;
        case 3: trial_press(app, 'z'); s.what = was_read ? trial_is_read : trial_is_unread; break;
        case 4: trial_tags(app, true); s.what = trial_is_tagged; break;
        case 5: trial_press(app, 'z'); s.what = trial_is_not_tagged; break;
        case 6: trial_press(app, 'd'); s.what = trial_is_gone; s.uid = inbox - 1; s.trash = trash + 1; break;
        case 7: trial_press(app, 'z'); s.what = trial_is_there; s.uid = inbox; break;
        case 8:
            tmail_app_compose_new(app);
            app->composer->field = tmail_field_body;
            tmail_composer_paste(app->composer, STR("The boat is at pier 1."), nullptr);
            s.what = trial_drafts;
            s.uid = 0;
            break;
        case 9:
            (void)trial_turns(t, app, trial_no, nullptr, trial_draft_ms / 2); // the service waits a minute before it puts it in Drafts
            s.uid = app->writing.len == 1 ? app->writing.letters[0].version : UINT32_MAX;
            tmail_composer_paste(app->composer, STR(" And then at pier 2."), nullptr);
            s.what = trial_drafts;
            break;
        default:
            (void)trial_turns(t, app, trial_no, nullptr, trial_draft_ms / 2); // and this one in the first's place
            tmail_app_composer_close(app);
            s.what = trial_no_drafts;
            break;
        }
        struct buf no; // what it says at once: gone from its status line before the wait is over
        buf_init(&no, alloc_heap());
        if (app->has_status && app->status.error) {
            buf_put(&no, buf_str(&app->status.text));
        }
        const uint64_t ms = trial_turns(t, app, trial_made, &s, trial_wait_ms);
        if (ms == UINT64_MAX) {
            buf_format(said, "it said \"%.*s\"; ", (int)no.len, no.ptr); // the mailbox is made up, and so is what is said of it
        }
        buf_drop(&no);
        if (ms == UINT64_MAX) {
            break;
        }
        if (made < 8) {
            trial_most(&most, ms);
        }
    }
    const size_t all = sizeof names / sizeof names[0];
    buf_format(said, "round %u, steps made %zu of %zu%s%s, a change within %llu ms", t->round, made, all, made < all ? ", not made: " : "", made < all ? names[made] : "",
               (unsigned long long)most);
    if (app->composer != nullptr) {
        tmail_app_composer_close(app);
        (void)trial_turns(t, app, trial_no, nullptr, trial_quiet_ms);
    }
    buf_drop(&folder);
}

// ---- one letter in two windows

static bool trial_given(struct tmail_app *app, void *ctx) {
    const struct tmail_app_writing *w = &app->writing;
    const uint32_t *past = ctx;
    return !w->busy && w->len == 1 && w->letters[0].takes[0] == '\0' && w->letters[0].version > *past;
}

static bool trial_writes(struct tmail_app *app, void *ctx) {
    (void)ctx;
    return app->composer != nullptr;
}

static bool trial_listed(struct tmail_app *app, void *ctx) {
    (void)ctx;
    return app->items.len == 1 && app->items.items[0].message.uid >= TMAIL_LETTER_FIRST;
}

// How many letters are open at the service, and in how many of them the words stand.
static size_t trial_open_with(struct trial *t, struct tmail_app *app, const char *words, size_t *with) {
    const struct tmail_folder *drafts = tmail_app_folder_for(&app->accounts.items[0], tmail_folder_drafts);
    struct tmail_store store = {.line = t->made_up.to};
    struct tmail_messages all = {};
    struct tmail_err why;
    size_t open = 0;
    *with = 0;
    if (drafts != nullptr && tmail_store_messages(&store, STR(TRIAL_ACCOUNT), buf_str(&drafts->name), trial_rows, &all, alloc_heap(), &why) == status_ok) {
        for (size_t i = 0; i < all.len; i++) {
            struct alloc_arena arena;
            alloc_arena_init(&arena, alloc_heap());
            struct tmail_rec_draft_answer got = {};
            struct error err;
            if (tmail_line_ask(&t->made_up.to, &tmail_rec_draft_call, &arena.allocator, &(struct tmail_rec_draft_ask){.account = STR(TRIAL_ACCOUNT), .uid = all.items[i].uid},
                               &got, &err) == status_ok && got.drafts.len == 1) {
                open++;
                *with += str_find(got.drafts.items[0].raw, str_from(words)) < got.drafts.items[0].raw.len;
            }
            alloc_arena_finish(&arena);
        }
    }
    tmail_messages_drop(&all);
    return open;
}

// One writes, the other finds it in Drafts and writes on, then the first does too: neither loses a word.
static void trial_two(struct trial *t, struct tmail_app *one, struct tmail_app *two, struct buf *said) {
    uint32_t past = 0;
    size_t with = 0, open = 0;
    if (trial_turns(t, one, trial_all_connected, nullptr, trial_wait_ms) == UINT64_MAX || trial_turns(t, two, trial_all_connected, nullptr, trial_wait_ms) == UINT64_MAX) {
        buf_put(said, STR("the mail can't be reached"));
        return;
    }
    const struct tmail_folder *drafts = tmail_app_folder_for(&two->accounts.items[0], tmail_folder_drafts);
    if (drafts == nullptr) {
        buf_put(said, STR("no Drafts"));
        return;
    }
    struct tmail_app_place place = {.account = 0};
    buf_init(&place.folder, two->a);
    buf_put(&place.folder, buf_str(&drafts->name));
    tmail_app_open_place(two, &place);
    buf_format(said, "Drafts has %zu; ", two->items.len);
    tmail_app_compose_new(one);
    one->composer->field = tmail_field_body;
    tmail_composer_paste(one->composer, STR("The boat is at pier 1."), nullptr);
    const uint64_t given = trial_turns(t, one, trial_given, &past, trial_wait_ms);
    const uint64_t shown = trial_turns(t, two, trial_listed, nullptr, trial_wait_ms);
    buf_format(said, "given %s, shown in the other window %s after %llu ms; ", given == UINT64_MAX ? "no" : "yes", shown == UINT64_MAX ? "no" : "yes", (unsigned long long)shown);
    if (given == UINT64_MAX || shown == UINT64_MAX) {
        return;
    }
    // Opened and closed again: it is the first window's still.
    two->selected = 0;
    tmail_app_open_selected(two, true);
    bool opened = trial_turns(t, two, trial_writes, nullptr, trial_wait_ms) != UINT64_MAX;
    tmail_app_on_composer_key(two, tui_key_new((struct tui_key_code){.key = tui_key_esc}, 0));
    (void)trial_turns(t, two, trial_no, nullptr, 3000);
    open = trial_open_with(t, two, "pier 1.", &with);
    buf_format(said, "opened there %s and closed: %zu open, %zu with its words; ", opened ? "yes" : "no", open, with);
    tmail_app_open_selected(two, true);
    opened = trial_turns(t, two, trial_writes, nullptr, trial_wait_ms) != UINT64_MAX;
    if (!opened) {
        return;
    }
    two->composer->field = tmail_field_body;
    tmail_composer_paste(two->composer, STR("Two was here."), nullptr);
    past = one->writing.letters[0].version;
    const bool taken = trial_turns(t, two, trial_given, &past, trial_wait_ms) != UINT64_MAX;
    open = trial_open_with(t, two, "Two was here.", &with);
    buf_format(said, "written on there %s: %zu open, %zu with those words; ", taken ? "yes" : "no", open, with);
    tmail_composer_paste(one->composer, STR(" One was here."), nullptr);
    past = 0;
    (void)trial_turns(t, one, trial_no, nullptr, 8000); // the refusal, then its own letter
    open = trial_open_with(t, one, "One was here.", &with);
    size_t with_two = 0;
    (void)trial_open_with(t, one, "Two was here.", &with_two);
    buf_format(said, "then in the first: %zu open, %zu with the first's words, %zu with the second's; ", open, with, with_two);
    tmail_app_composer_close(one);
    tmail_app_composer_close(two);
    (void)trial_turns(t, one, trial_no, nullptr, 8000);
    (void)trial_turns(t, two, trial_no, nullptr, 8000);
    open = trial_open_with(t, one, "pier", &with);
    buf_format(said, "both given up: %zu open", open);
}

// ---- letters sent, by the service of the made-up mailbox: its sending server is made up too

struct trial_sending {
    uint32_t sent; // how many Sent is to have
};

static bool trial_sent(struct tmail_app *app, void *ctx) {
    const struct trial_sending *s = ctx;
    return app->composer == nullptr && app->accounts.items[0].waiting == 0 && trial_total(app, tmail_folder_sent) >= s->sent;
}

static void trial_sends(struct trial *t, struct tmail_app *app, struct buf *said) {
    const uint32_t before = trial_total(app, tmail_folder_sent);
    size_t sent = 0;
    uint64_t most = 0;
    for (; sent < 3; sent++) {
        tmail_app_compose_new(app);
        struct tmail_composer *c = app->composer;
        c->field = tmail_field_to;
        tmail_composer_paste(c, STR("ann@example.org"), nullptr);
        c->field = tmail_field_subject;
        tmail_composer_paste(c, STR("The boat"), nullptr);
        c->field = tmail_field_body;
        tmail_composer_paste(c, STR("It is at pier 3."), nullptr);
        struct tmail_draft draft;
        tmail_composer_draft(c, &draft);
        const uint64_t print = tmail_app_send_print(&draft, c->account);
        tmail_draft_drop(&draft);
        tmail_app_send_message(app, true, print);
        struct trial_sending to = {.sent = before + (uint32_t)sent + 1};
        const uint64_t ms = trial_turns(t, app, trial_sent, &to, 2 * trial_wait_ms);
        if (ms == UINT64_MAX) {
            const str status = app->has_status ? buf_str(&app->status.text) : (str){}; // of a made-up letter
            buf_format(said, "it said \"%.*s\"; ", (int)status.len, status.ptr);
            break;
        }
        trial_most(&most, ms);
    }
    if (app->composer != nullptr) {
        tmail_app_composer_close(app);
    }
    (void)trial_turns(t, app, trial_no, nullptr, trial_quiet_ms / 4);
    buf_format(said, "round %u: %zu of 3 sent, in Sent within %llu ms, Sent has %u more, not done %zu", t->round, sent, (unsigned long long)most,
               (unsigned)(trial_total(app, tmail_folder_sent) - before), tmail_app_not_done(app));
}

static void trial_made_up(struct trial *t) {
    struct tmail_limit *limit = tmail_limit_new();
    struct error err;
    struct tmail_app *app = trial_opens(&t->made_up_split, true, limit, &err);
    if (app == nullptr) {
        trial_failed(STR("the made-up service"), &err);
    } else {
        struct buf said;
        buf_init(&said, alloc_heap());
        trial_changes(t, app, &said);
        trial_say("tuimail: the trial's window changed made-up mail", STR("the made-up service"), &said);
        buf_clear(&said);
        trial_sends(t, app, &said);
        trial_say("tuimail: the trial's window sent made-up letters", STR("the made-up service"), &said);
        buf_clear(&said);
        struct tmail_limit *other = tmail_limit_new();
        struct tmail_app *two = trial_opens(&t->made_up_split, true, other, &err);
        if (two != nullptr) {
            trial_two(t, app, two, &said);
            trial_say("tuimail: one letter in two of the trial's windows", STR("the made-up service"), &said);
            trial_closes(two);
        }
        tmail_limit_free(other);
        buf_drop(&said);
        trial_closes(app);
    }
    tmail_limit_free(limit);
}

static void trial_run(void *arg) {
    struct trial *t = arg;
    tui_buffer_init(&t->cells, alloc_heap(), tui_rect(0, 0, 160, 48));
    uint64_t wait = trial_look_ms;
    while (retry_pause(t->stop, wait)) {
        wait = trial_look_ms;
        bool made_up = false;
        if (!trial_on(t, &made_up)) {
            continue;
        }
        t->round++;
        if (made_up) {
            trial_made_up(t);
            continue;
        }
        const uint64_t until = t->until(&made_up);
        trial_window(t, &t->his_split, STR("the cluster's tuimail"));
        const struct lang_line ix = tmail_line();
        trial_window(t, &ix, STR("ix"));
        if (trial_on(t, &made_up)) {
            trial_once(t, until);
        }
        wait = trial_every_ms;
    }
}

void tmail_trial_start(struct lang_line his, struct lang_line made_up, uint32_t (*until)(bool *made_up)) {
    struct trial *t = ALLOC_ZEROED(alloc_process(), struct trial, 1); // the process's: never let go
    t->his.to = his;
    t->made_up.to = made_up;
    t->until = until;
    t->stop = retry_stop_new();
    t->his_split = tmail_split_line((struct lang_line){.here = trial_here, .follow_here = trial_follow, .backend = &t->his}, tmail_line(), false);
    t->made_up_split = tmail_split_line((struct lang_line){.here = trial_here, .follow_here = trial_follow, .backend = &t->made_up},
                                        (struct lang_line){.here = trial_no_ix, .follow_here = trial_no_news, .backend = t}, true);
    struct platform_thread *thread = nullptr;
    struct error err;
    if (platform_thread_start(trial_run, t, 0, "tuimail's trial", &thread, &err) == status_ok) {
        platform_thread_detach(thread);
    }
}
