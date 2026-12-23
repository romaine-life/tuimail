// What the store must never lose, on one database of the test's own: a folder kept here never gives a UID twice, a
// message is kept whole however big it is, the archive outlives its account, and, at night (store_night_test.c), the old
// cache (tuimail.db, made by the SQLite store before the records) is imported once, whole.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "archived.h"
#include "alone.h"
#include "check.h"
#include "platform.h"

#ifndef STORE_NIGHT
#define STORE_NIGHT false
#endif

static int64_t now_seconds(void) {
    return platform_unix_ms() / 1000;
}

static bool ok(enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "store: %s\n", err->e.text);
    }
    return s == status_ok;
}

static void a_change(struct tmail_change *c, int64_t at, const char *account) {
    tmail_change_init(c, alloc_heap());
    c->at = at;
    c->what = tmail_what_tag;
    c->on = true;
    buf_put(&c->tag, STR("work"));
    struct tmail_changed *m = DECL_PUSH(c->messages, alloc_heap());
    tmail_changed_init(m, alloc_heap());
    buf_put(&m->account, str_from(account));
    buf_put(&m->folder, STR("INBOX"));
    m->uidvalidity = 7;
    m->uid = 1;
    buf_put(&m->message_id, STR("a@b"));
}

static uint32_t add_local(struct tmail_store *s, const char *account, const char *folder_name, str raw) {
    struct tmail_err err;
    struct tmail_flags flags = {0};
    uint32_t uid = 0;
    CHECK(ok(tmail_store_add_local(s, str_from(account), str_from(folder_name), raw, &flags, &uid, &err), &err));
    return uid;
}

static void a_folder_kept_here_never_gives_a_uid_twice(struct tmail_store *s) {
    struct tmail_err err;
    str raw = STR("From: a@b.c\r\nMessage-ID: <x@y>\r\n\r\nhi\r\n");
    uint32_t one = add_local(s, "a", "Trash", raw);
    uint32_t two = add_local(s, "a", "Trash", raw);
    // The newest leaves: the next is still past it.
    struct tmail_moves moves = {0};
    CHECK(ok(tmail_store_move_local(s, STR("a"), STR("Trash"), &two, 1, STR("INBOX"), &moves, alloc_heap(), &err),
             &err));
    tmail_moves_drop(&moves);
    uint32_t three = add_local(s, "a", "Trash", raw);
    CHECK(one == 1 && two == 2 && three == 3);
    uint32_t gone[] = {one, three};
    CHECK(ok(tmail_store_remove(s, STR("a"), STR("Trash"), gone, 2, &err), &err));
    CHECK(add_local(s, "a", "Trash", raw) == 4);
    CHECK(ok(tmail_store_forget_account(s, STR("a"), &err), &err));
    CHECK(add_local(s, "a", "Trash", raw) == 1);
}

// The first completion of prefix: its name, or its address when address is set.
static bool first_is(struct tmail_store *s, const char *prefix, bool address, const char *want) {
    struct tmail_err err;
    struct tmail_addrs found = {0};
    CHECK(ok(tmail_store_complete(s, str_from(prefix), 5, &found, alloc_heap(), &err), &err));
    bool same = found.len > 0 &&
                str_eq(buf_str(address ? &found.items[0].addr : &found.items[0].name), str_from(want));
    tmail_addrs_drop(&found);
    return same;
}

// A message past one record is kept in parts, read back whole; one kept smaller after it
// leaves no part behind.
static void a_big_message_is_kept_in_parts_and_read_whole(struct tmail_store *s) {
    struct tmail_err err;
    struct buf big;
    buf_init(&big, alloc_heap());
    buf_put(&big, STR("Subject: big\r\n\r\n"));
    for (uint32_t i = 0; big.len < ((size_t)600 << 10U); i++) {
        buf_format(&big, "%08u some words to fill the message out past the house's limit\r\n", i);
    }
    CHECK(ok(tmail_store_save_body(s, STR("a"), STR("INBOX"), 9, buf_str(&big), &err), &err));
    struct buf got;
    buf_init(&got, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), buf_str(&big)));
    // A part another changed: the body isn't read, rather than read wrong.
    struct tmail_rec_body_part part;
    uint64_t version = 0;
    struct error e;
    str part_key = STR("1:a5:INBOX000000000900001");
    CHECK(tmail_rec_body_part_get(alone.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version != 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    struct tmail_rec_body_part changed = {.raw = STR("not the same")};
    CHECK(tmail_rec_body_part_put(alone.host, part_key, &changed, &version, nullptr, &e) == status_ok);
    buf_clear(&got);
    CHECK(ok(tmail_store_body(s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(!found && got.len == 0);
    // Kept small again: its parts go.
    CHECK(ok(tmail_store_save_body(s, STR("a"), STR("INBOX"), 9, STR("small"), &err), &err));
    CHECK(ok(tmail_store_body(s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), STR("small")));
    CHECK(tmail_rec_body_part_get(alone.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version == 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    // Removed with its message, parts and all.
    CHECK(ok(tmail_store_save_body(s, STR("a"), STR("INBOX"), 9, buf_str(&big), &err), &err));
    uint32_t nine = 9;
    CHECK(ok(tmail_store_remove(s, STR("a"), STR("INBOX"), &nine, 1, &err), &err));
    buf_clear(&got);
    CHECK(ok(tmail_store_body(s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(!found);
    CHECK(tmail_rec_body_part_get(alone.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version == 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    buf_drop(&got);
    buf_drop(&big);
}

// ---- the archive, as a wad seeds it ----------------------------------------------------------------
//
// genesis-wad's src/tuimail.c writes each archived message as these records: its key the store's (the archive's
// number its UID), its orders as store.c makes them (the same values here as genesis's test checks its own make).

#define ARCHIVE_ACCOUNT "you@example.org"
#define ARCHIVE_KEY "15:you@example.org15:" TMAIL_ARCHIVE_FOLDER "0000000042"
#define ARCHIVE_PLACE "ded6707b2e9ed207800000005c2ddd200000002a"
#define ARCHIVE_ORDER "184d74d18596df48800000005c2ddd200000002a"
#define ARCHIVE_DATE 1546509600 // 2019-01-03 10:00 UTC

// An account forgotten: its cache goes, its archive stays, read whole.
static void the_archive_is_kept_for_good(struct tmail_store *s) {
    struct tmail_err err;
    str raw = STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nSubject: Boat insurance\r\n\r\n"
                  "The boat is insured.\r\n");
    struct tmail_rec_message m = {
        .account = STR(ARCHIVE_ACCOUNT),
        .uid = 42,
        .message_id = STR("boat@example.org"),
        .date = ARCHIVE_DATE,
        .from_addr = STR("ann@example.org"),
        .to_list = STR("you@example.org"),
        .subject = STR("Boat insurance"),
    };
    // Its key and orders, as genesis's test has them.
    str folder = STR(TMAIL_ARCHIVE_FOLDER);
    struct buf key, place, order;
    buf_init(&key, alloc_heap());
    buf_init(&place, alloc_heap());
    buf_init(&order, alloc_heap());
    tmail_key(&key, m.account, &folder, &m.uid);
    tmail_orders(m.account, folder, m.date, m.uid, &place, &order);
    CHECK(str_eq(buf_str(&key), STR(ARCHIVE_KEY)) && str_eq(buf_str(&place), STR(ARCHIVE_PLACE)) &&
          str_eq(buf_str(&order), STR(ARCHIVE_ORDER)));
    buf_drop(&order);
    buf_drop(&place);
    buf_drop(&key);
    CHECK(archived_bring(s, m, raw));
    CHECK(add_local(s, ARCHIVE_ACCOUNT, "INBOX", raw) == 1);
    CHECK(ok(tmail_store_forget_account(s, STR(ARCHIVE_ACCOUNT), &err), &err));
    struct tmail_messages listed = {0};
    CHECK(ok(tmail_store_messages(s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 10, &listed, alloc_heap(), &err),
             &err));
    CHECK(listed.len == 1 && listed.items[0].uid == 42);
    tmail_messages_drop(&listed);
    struct buf got;
    buf_init(&got, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 42, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), raw));
    CHECK(ok(tmail_store_body(s, STR(ARCHIVE_ACCOUNT), STR("INBOX"), 1, &got, &found, &err), &err) && !found);
    buf_drop(&got);
}

// ---- the old cache: made by the SQLite store (tuimail before the records) with made-up mail ------
//
// old_store/tuimail.db was closed, so it's whole; old_store/wal.db was copied while open, the changes
// and addresses still in its log (wal.db-wal) alone. Both hold the same: accounts nelson@example.org
// (INBOX with 300 messages, Sent Items, Archive/2024, a folder kept here) and work@example.com.

static const unsigned char old_db[] = {
#embed "old_store/tuimail.db"
};
static const unsigned char wal_db[] = {
#embed "old_store/wal.db"
};
static const unsigned char wal_log[] = {
#embed "old_store/wal.db-wal"
};

#define OLD_A "nelson@example.org"
#define OLD_B "work@example.com"

// A new folder for an old cache, its path into db.
static void old_place(struct buf *dir, struct buf *db, const char *name) {
    struct buf temp;
    buf_init(&temp, alloc_heap());
    platform_temp_dir(&temp);
    struct buf leaf;
    buf_init(&leaf, alloc_heap());
    buf_format(&leaf, "tuimail-old-%s-%u", name, (unsigned)platform_process_id());
    buf_init(dir, alloc_heap());
    platform_path_join(dir, buf_str(&temp), buf_str(&leaf));
    struct error e;
    (void)platform_dir_remove_all(buf_str(dir), &e);
    CHECK(platform_dir_create_all(buf_str(dir), &e) == status_ok);
    buf_init(db, alloc_heap());
    platform_path_join(db, buf_str(dir), STR("tuimail.db"));
    buf_drop(&leaf);
    buf_drop(&temp);
}

static void old_write(str path, const char *suffix, const unsigned char *bytes, size_t n) {
    struct buf p;
    buf_init(&p, alloc_heap());
    buf_put(&p, path);
    buf_put(&p, str_from(suffix));
    struct error e;
    CHECK(platform_file_write(buf_str(&p), (str){(const char *)bytes, n}, &e) == status_ok);
    buf_drop(&p);
}

static bool old_there(str path, const char *suffix) {
    struct buf p;
    buf_init(&p, alloc_heap());
    buf_put(&p, path);
    buf_put(&p, str_from(suffix));
    bool there = platform_is_file(buf_str(&p));
    buf_drop(&p);
    return there;
}

// What the made-up cache holds, read back from the records.
static void old_cache_is_there(struct tmail_store *s) {
    struct tmail_err err;
    struct tmail_folders folders = {0};
    CHECK(ok(tmail_store_folders(s, STR(OLD_A), &folders, alloc_heap(), &err), &err));
    CHECK(folders.len == 3);
    if (folders.len == 3) {
        CHECK(str_eq(buf_str(&folders.items[0].name), STR("INBOX")) && folders.items[0].role == tmail_folder_inbox &&
              folders.items[0].has_delimiter && str_eq(buf_str(&folders.items[0].delimiter), STR("/")) &&
              folders.items[0].unread == 5 && folders.items[0].total == 300);
        CHECK(str_eq(buf_str(&folders.items[1].name), STR("Sent Items")) &&
              folders.items[1].role == tmail_folder_sent && !folders.items[1].has_delimiter);
        CHECK(str_eq(buf_str(&folders.items[2].name), STR("Archive/2024")) && !folders.items[2].selectable);
    }
    tmail_folders_drop(&folders);
    struct tmail_known known;
    CHECK(ok(tmail_store_known(s, STR(OLD_A), STR("INBOX"), &known, &err), &err));
    CHECK(known.uidvalidity == 7 && known.low == 1 && known.high == 300);
    // Every message, newest first, as the SQLite store kept them.
    struct tmail_messages list = {0};
    CHECK(ok(tmail_store_messages(s, STR(OLD_A), STR("INBOX"), 1000, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 300);
    if (list.len == 300) {
        CHECK(list.items[0].uid == 300 && str_eq(buf_str(&list.items[0].summary.subject), STR("Message 300")));
        CHECK(list.items[299].uid == 1 && str_eq(buf_str(&list.items[299].preview), STR("Preview of 1")));
        const struct tmail_message *m = &list.items[300 - 50];
        CHECK(m->uid == 50 && m->flags.flagged && m->flags.tags.len == 2 && m->size == 1050 &&
              str_eq(buf_str(&m->summary.from.addr), STR("s50@example.net")) &&
              str_eq(buf_str(&m->summary.in_reply_to), STR("m49@example.net")) &&
              m->summary.date == 1700000000 + 50 * 60);
        CHECK(!list.items[300 - 3].flags.seen && list.items[300 - 7].summary.attachments);
    }
    tmail_messages_drop(&list);
    uint32_t unread = 0;
    uint32_t total = 0;
    CHECK(ok(tmail_store_count(s, STR(OLD_A), STR("INBOX"), &unread, &total, &err), &err));
    CHECK(unread == 100 && total == 300);
    CHECK(ok(tmail_store_messages(s, STR(OLD_A), STR("Sent Items"), 10, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 2);
    CHECK(ok(tmail_store_messages(s, STR(OLD_B), STR("INBOX"), 10, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 1 && str_eq(buf_str(&list.items[0].summary.subject), STR("Work one")));
    tmail_messages_drop(&list);
    // The messages kept: one on its page, one over many overflow pages, the other account's.
    struct buf body;
    buf_init(&body, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(s, STR(OLD_A), STR("INBOX"), 1, &body, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&body), STR("Subject: Message 1\r\n\r\nhello\r\n")));
    struct buf want;
    buf_init(&want, alloc_heap());
    buf_put(&want, STR("Subject: Message 2\r\n\r\n"));
    for (uint32_t i = 0; i < 1500; i++) {
        buf_format(&want, "line %05u of the long message, with some words in it\r\n", i);
    }
    buf_clear(&body);
    CHECK(ok(tmail_store_body(s, STR(OLD_A), STR("INBOX"), 2, &body, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&body), buf_str(&want)));
    buf_clear(&body);
    CHECK(ok(tmail_store_body(s, STR(OLD_B), STR("INBOX"), 1, &body, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&body), STR("Subject: Work one\r\n\r\nwork\r\n")));
    buf_drop(&want);
    buf_drop(&body);
    // The deletes for good still to make.
    struct tmail_pending_deletes deletes = {0};
    CHECK(ok(tmail_store_pending_deletes(s, STR(OLD_A), &deletes, alloc_heap(), &err), &err));
    CHECK(deletes.len == 1 && deletes.items[0].uidvalidity == 7 && deletes.items[0].uids.len == 2 &&
          deletes.items[0].uids.items[0] == 299 && deletes.items[0].uids.items[1] == 300);
    tmail_pending_deletes_drop(&deletes);
    // The addresses, as written to and seen.
    CHECK(first_is(s, "riv", false, "Alice Rivera"));
    CHECK(first_is(s, "riv", true, "alice@example.com"));
    CHECK(first_is(s, "bo", false, "Bob"));
    // The changes still young: the oldest went; the move undone, by its agent.
    struct tmail_changes changes = {0};
    CHECK(ok(tmail_store_changes(s, 10, &changes, alloc_heap(), &err), &err));
    CHECK(changes.len == 3);
    if (changes.len == 3) {
        CHECK(changes.items[0].id == 4 && changes.items[0].what == tmail_what_seen &&
              str_eq(buf_str(&changes.items[0].messages.items[0].account), STR(OLD_B)));
        const struct tmail_change *move = &changes.items[1];
        CHECK(move->id == 3 && move->what == tmail_what_move && move->undone &&
              str_eq(buf_str(&move->who), STR("agent-x")) && move->messages.len == 1);
        if (move->messages.len == 1) {
            const struct tmail_changed *m = &move->messages.items[0];
            CHECK(m->uid == 5 && m->uidvalidity == 7 && str_eq(buf_str(&m->moved_to), STR("Archive/2024")) &&
                  m->moved_uidvalidity == 11 && m->moved_floor == 40 && m->size == 1005 &&
                  str_eq(buf_str(&m->message_id), STR("m5@example.net")));
        }
        CHECK(changes.items[2].id == 2 && changes.items[2].what == tmail_what_tag && changes.items[2].on &&
              str_eq(buf_str(&changes.items[2].tag), STR("work")));
    }
    tmail_changes_drop(&changes);
}

// What comes after it, as the old cache would have given it: the next id past the old cache's, and
// the folder kept here's next UID past the one it gave and took away.
static void old_cache_goes_on(struct tmail_store *s) {
    struct tmail_err err;
    struct tmail_change c;
    a_change(&c, now_seconds(), OLD_A);
    int64_t id = 0;
    CHECK(ok(tmail_store_add_change(s, &c, now_seconds(), &id, &err), &err));
    CHECK(id == 5);
    tmail_change_drop(&c);
    CHECK(add_local(s, OLD_A, "Local", STR("Subject: Local 4\r\n\r\nx\r\n")) == 4);
}

static void the_old_cache_is_imported_once_whole(struct tmail_store *s) {
    struct buf dir;
    struct buf db;
    old_place(&dir, &db, "whole");
    old_write(buf_str(&db), "", wal_db, sizeof wal_db);
    old_write(buf_str(&db), "-wal", wal_log, sizeof wal_log);
    struct tmail_err err;
    CHECK(ok(tmail_store_import_old(s, buf_str(&db), &err), &err));
    CHECK(!old_there(buf_str(&db), "") && !old_there(buf_str(&db), "-wal"));
    CHECK(old_there(buf_str(&db), ".imported") && old_there(buf_str(&db), ".imported-wal"));
    old_cache_is_there(s);
    // Imported again, from the closed file (a start cut short before its rename): what isn't there yet is put, nothing
    // twice, and nothing back over what changed since.
    struct buf closed;
    buf_init(&closed, alloc_heap());
    buf_put(&closed, buf_str(&db));
    buf_put(&closed, STR(".closed"));
    old_write(buf_str(&closed), "", old_db, sizeof old_db);
    uint32_t three = 3;
    CHECK(ok(tmail_store_remove(s, STR(OLD_A), STR("INBOX"), &three, 1, &err), &err));
    CHECK(ok(tmail_store_set_preview(s, STR(OLD_A), STR("INBOX"), 2, STR("changed since"), &err), &err));
    CHECK(ok(tmail_store_import(s, buf_str(&closed), &err), &err));
    old_cache_is_there(s);
    struct tmail_message m;
    bool found = false;
    CHECK(ok(tmail_store_message(s, STR(OLD_A), STR("INBOX"), 2, &m, &found, alloc_heap(), &err), &err));
    CHECK(found && str_eq(buf_str(&m.preview), STR("changed since")));
    if (found) {
        tmail_message_drop(&m);
    }
    // With nothing there, the next start does nothing.
    CHECK(ok(tmail_store_import_old(s, buf_str(&db), &err), &err));
    old_cache_goes_on(s);
    struct error e;
    (void)platform_dir_remove_all(buf_str(&dir), &e);
    buf_drop(&closed);
    buf_drop(&db);
    buf_drop(&dir);
}

static void an_old_cache_that_cant_be_read_is_left_for_the_next_start(struct tmail_store *s) {
    struct buf dir;
    struct buf db;
    old_place(&dir, &db, "damaged");
    // Its first pages, the rest cut off: the tables' pages are past its end.
    old_write(buf_str(&db), "", old_db, 4096 * 2);
    struct tmail_err err;
    CHECK(tmail_store_import_old(s, buf_str(&db), &err) == status_failed);
    CHECK(old_there(buf_str(&db), "") && !old_there(buf_str(&db), ".imported"));
    // Not SQLite's at all.
    old_write(buf_str(&db), "", (const unsigned char *)"not a database", 14);
    CHECK(tmail_store_import_old(s, buf_str(&db), &err) == status_failed);
    CHECK(old_there(buf_str(&db), ""));
    struct error e;
    (void)platform_dir_remove_all(buf_str(&dir), &e);
    buf_drop(&db);
    buf_drop(&dir);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    size_t before = alloc_live();
    struct tmail_store s;
    alone_store(&s);
    a_folder_kept_here_never_gives_a_uid_twice(&s);
    a_big_message_is_kept_in_parts_and_read_whole(&s);
    the_archive_is_kept_for_good(&s);
    if (STORE_NIGHT) {
        an_old_cache_that_cant_be_read_is_left_for_the_next_start(&s);
        the_old_cache_is_imported_once_whole(&s);
    }
    alone_end();
    CHECK(alloc_live() == before);
    return check_end("store_test");
}
