// The archive, searched from the app (app.rs's search_archive, on_archive_found, read_archived,
// on_archived_read and reading_archive): every message tuimail's session kept for good, but its bulk
// mail, which a wad seeds as tuimail's own records (tmail.h's TMAIL_ARCHIVE_FOLDER). The palette's
// "search the archive" asks for words; what the archive has comes as a picker, and the one picked opens
// in the reader as its own: it can be read, replied to and forwarded, and nothing that changes mail
// touches it. Both are reads of this PC's member of the house, as the folders' are. Its words, by which
// it's searched as the session's index searched it, and what its record lacks, are made here once it's
// in, a message at a time. Where: on the PC whose house member holds the archive's records, read here
// (today every whole member holds every type); once ix/house declares which PCs keep which types
// (placement, piece 4), the pass is to start only where tuimail.body is kept.
#include "app.h"

#include "platform/core.h"

// The most a search shows.
#define ARCHIVE_MOST 200u
// The most messages, and of their bytes, whose words one job makes (at least one message).
#define ARCHIVE_WORDS_AT_ONCE 32u
#define ARCHIVE_WORDS_BYTES ((size_t)16 << 20)

bool tmail_app_reading_archive(struct tmail_app *app) {
    bool archived = app->focus == tmail_focus_reader && app->reader != nullptr && app->reader->has_archived;
    if (archived) {
        tmail_app_info(app, STR("This is the archive's copy: it's kept as it was, and can't be changed"));
    }
    return archived;
}

// The account's name as shown, or its id when tuimail no longer has it (its archive stays).
static void archive_account_shown(const struct tmail_app *app, str account, struct buf *out) {
    for (size_t i = 0; i < app->accounts.len; i++) {
        if (str_eq(buf_str(&app->accounts.items[i].id), account)) {
            tmail_account_shown_name(&app->accounts.items[i].account, out);
            return;
        }
    }
    buf_put(out, account);
}

// A folder's name as shown, from its name on the server (shown_folder).
static void archive_shown_folder(str folder, struct buf *out) {
    if (!tmail_utf7_decode(folder, out)) {
        buf_put(out, folder);
    }
}

// "2019-01-03  Ann Lee  Boat insurance  (Work · Inbox)": the first place it is or was, ", deleted there" if it's gone
// from it (the session's own row); the account alone when it has no place.
static void archive_row(const struct tmail_app *app, const struct tmail_found *f, struct buf *out) {
    if (f->date > 0) {
        tmail_day_date(f->date, out);
    }
    if (f->date <= 0 || out->len == 0) {
        buf_put(out, STR("no date"));
    }
    buf_put(out, STR("  "));
    tmail_one_line(buf_str(&f->sender), 40, out);
    buf_put(out, STR("  "));
    buf_put(out, buf_str(&f->subject));
    buf_put(out, STR("  ("));
    if (f->places.len == 0) {
        archive_account_shown(app, buf_str(&f->account), out);
    } else {
        const struct tmail_place *place = &f->places.items[0];
        archive_account_shown(app, buf_str(&place->account), out);
        buf_put(out, STR(" \xC2\xB7 "));
        archive_shown_folder(buf_str(&place->folder), out);
        if (!place->still) {
            buf_put(out, STR(", deleted there"));
        }
    }
    buf_put_byte(out, ')');
}

void tmail_app_archive_found(struct tmail_app *app, str query, const struct tmail_founds *found) {
    struct buf said;
    buf_init(&said, app->a);
    if (found->len == 0) {
        buf_put(&said, STR("The archive has nothing for "));
        tmail_one_line(query, 60, &said);
        tmail_app_info(app, buf_str(&said));
        buf_drop(&said);
        return;
    }
    tmail_app_picker_close(app);
    struct tmail_picker *p = ALLOC_ZEROED(app->a, struct tmail_picker, 1);
    p->kind = tmail_picker_archive;
    buf_init(&p->folder, app->a);
    buf_init(&p->title, app->a);
    buf_put(&p->title, STR(" The archive: "));
    tmail_one_line(query, 40, &p->title);
    buf_put_byte(&p->title, ' ');
    for (size_t i = 0; i < found->len; i++) {
        buf_clear(&said);
        archive_row(app, &found->items[i], &said);
        tmail_bufs_push(&p->items, buf_str(&said), app->a);
        *DECL_PUSH(p->ids, app->a) = found->items[i].id;
        tmail_bufs_push(&p->targets, buf_str(&found->items[i].account), app->a);
    }
    buf_drop(&said);
    app->picker = p;
}

void tmail_app_search_archive(struct tmail_app *app, str query) {
    if (query.len == 0) {
        return;
    }
    struct tmail_founds found = {.a = app->a};
    struct tmail_err err;
    if (tmail_store_search_archive(&app->store, query, ARCHIVE_MOST, &found, app->a, &err) != status_ok) {
        tmail_app_errorf(app, "The archive: %s", err.e.text);
        return;
    }
    tmail_app_archive_found(app, query, &found);
    tmail_founds_drop(&found);
}

void tmail_app_read_archived(struct tmail_app *app, str account, int64_t message) {
    if (app->accounts.len == 0) {
        return;
    }
    struct buf raw;
    buf_init(&raw, app->a);
    bool found = false;
    struct tmail_err err;
    if (message <= 0 || message > UINT32_MAX ||
        tmail_store_body(&app->store, account, STR(TMAIL_ARCHIVE_FOLDER), (uint32_t)message, &raw, &found, &err) !=
            status_ok) {
        if (message > 0 && message <= UINT32_MAX) {
            tmail_app_errorf(app, "The archive: %s", err.e.text);
        } else {
            tmail_app_error(app, STR("The archive has no such message"));
        }
        buf_drop(&raw);
        return;
    }
    if (!found) {
        tmail_app_error(app, STR("The archive has no such message"));
        buf_drop(&raw);
        return;
    }
    size_t index = 0;
    (void)tmail_app_account_index(app, account, &index);
    tmail_app_reader_close(app);
    struct tmail_app_reader *r = ALLOC_ZEROED(app->a, struct tmail_app_reader, 1);
    r->account = index;
    buf_init(&r->folder, app->a);
    buf_put(&r->folder, STR(TMAIL_ARCHIVE_FOLDER));
    buf_init(&r->raw, app->a);
    buf_put(&r->raw, buf_str(&raw));
    r->has_raw = true;
    buf_init(&r->error, app->a);
    buf_init(&r->message.folder, app->a);
    buf_put(&r->message.folder, STR(TMAIL_ARCHIVE_FOLDER));
    buf_init(&r->message.preview, app->a);
    tmail_summarize(buf_str(&raw), &r->message.summary, app->a);
    r->message.flags.seen = true;
    r->message.size = (uint32_t)(raw.len < UINT32_MAX ? raw.len : UINT32_MAX);
    r->has_archived = true;
    r->archived = message;
    r->opened_at = platform_timer_ms();
    r->marked_read = true;
    app->reader = r;
    app->focus = tmail_focus_reader;
    buf_drop(&raw);
    tmail_app_render(app);
}

void tmail_app_word_archive(struct tmail_app *app) {
    if (app->wording.job != 0 || app->wording.done) {
        return;
    }
    struct tmail_u32s uids = {.a = alloc_heap()};
    struct tmail_bufs raws = {.a = alloc_heap()};
    struct tmail_u32s made = {.a = alloc_heap()};
    while (app->wording.account < app->accounts.len && made.len == 0) {
        str account = buf_str(&app->accounts.items[app->wording.account].id);
        struct tmail_err err;
        uids.len = 0;
        if (tmail_store_archive_unworded(&app->store, account, ARCHIVE_WORDS_AT_ONCE, &uids, &err) != status_ok) {
            tmail_app_stored(STR("archive_unworded"), status_failed, &err);
            break;
        }
        size_t bytes = 0;
        struct buf raw;
        buf_init(&raw, alloc_heap());
        for (size_t n = 0; n < uids.len && (made.len == 0 || bytes < ARCHIVE_WORDS_BYTES); n++) {
            bool found = false;
            buf_clear(&raw);
            if (tmail_store_body(&app->store, account, STR(TMAIL_ARCHIVE_FOLDER), uids.items[n], &raw, &found, &err) !=
                status_ok) {
                tmail_app_stored(STR("archive_body"), status_failed, &err);
                break;
            }
            // One whose body doesn't read whole has no words to make: its record's are what it has.
            tmail_u32s_push(&made, uids.items[n], alloc_heap());
            tmail_bufs_push(&raws, found ? buf_str(&raw) : STR(""), alloc_heap());
            bytes += raw.len;
        }
        buf_drop(&raw);
        if (made.len == 0) {
            if (uids.len > 0) {
                break; // a body that didn't read: tried again at the next start
            }
            app->wording.account++;
        }
    }
    if (made.len > 0) {
        app->wording.job = tmail_app_make_archive_words(app, buf_str(&app->accounts.items[app->wording.account].id),
                                                        &made, &raws);
    }
    // Done: every account's are made, or one couldn't be read or begun (tried again at the next start).
    app->wording.done = app->wording.job == 0;
    tmail_u32s_drop(&uids);
    tmail_u32s_drop(&made);
    tmail_bufs_drop(&raws);
}
