// store.rs's tests carried over: tuimail.db in memory.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "sqlite_world.h"

static int64_t now_seconds(void) {
    return platform_unix_ms() / 1000;
}

static bool ok(enum status s, const struct tmail_err *err) {
    if (s != status_ok) {
        fprintf(stderr, "store: %s\n", err->e.text);
    }
    return s == status_ok;
}

static void header(struct tmail_header *h, uint32_t uid, const char *subject, int64_t date) {
    tmail_header_init(h, alloc_heap());
    h->uid = uid;
    h->size = 100;
    h->summary.date = date;
    buf_put(&h->summary.subject, str_from(subject));
    buf_put(&h->summary.from.name, STR("Alice"));
    buf_put(&h->summary.from.addr, STR("alice@example.com"));
    buf_put(&h->summary.to, STR("me@example.org"));
}

static void tagged(struct tmail_header *h, uint32_t uid, const char *subject, const char *const *tags, size_t n) {
    header(h, uid, subject, uid);
    for (size_t i = 0; i < n; i++) {
        tmail_bufs_push(&h->flags.tags, str_from(tags[i]), alloc_heap());
    }
}

static void folder(struct tmail_folder *f, const char *name, enum tmail_folder_role role) {
    tmail_folder_init(f, alloc_heap());
    buf_put(&f->name, str_from(name));
    buf_put(&f->shown, str_from(name));
    buf_put(&f->delimiter, STR("/"));
    f->has_delimiter = true;
    f->role = role;
}

// The tags of a message, joined by spaces ("" for none, "?" when it isn't there).
static bool tags_are(struct tmail_store *s, uint32_t uid, const char *want) {
    struct tmail_err err;
    struct tmail_message m;
    bool found = false;
    struct buf got;
    buf_init(&got, alloc_heap());
    if (ok(tmail_store_message(s, STR("a"), STR("INBOX"), uid, &m, &found, alloc_heap(), &err), &err) && found) {
        for (size_t i = 0; i < m.flags.tags.len; i++) {
            if (i > 0) {
                buf_put_byte(&got, ' ');
            }
            buf_put(&got, buf_str(&m.flags.tags.items[i]));
        }
        tmail_message_drop(&m);
    } else {
        buf_put(&got, STR("?"));
    }
    bool same = str_eq(buf_str(&got), str_from(want));
    if (!same) {
        fprintf(stderr, "tags of %u: \"%.*s\"\n", uid, (int)got.len, got.ptr);
    }
    buf_drop(&got);
    return same;
}

// The UIDs search finds in INBOX, joined by spaces.
static bool found_is(struct tmail_store *s, const char *query, const char *want) {
    struct tmail_err err;
    struct tmail_messages found = {0};
    struct buf got;
    buf_init(&got, alloc_heap());
    str folder_name = STR("INBOX");
    if (ok(tmail_store_search(s, STR("a"), &folder_name, str_from(query), 50, &found, alloc_heap(), &err), &err)) {
        for (size_t i = 0; i < found.len; i++) {
            buf_format(&got, "%s%u", i > 0 ? " " : "", found.items[i].uid);
        }
    }
    tmail_messages_drop(&found);
    bool same = str_eq(buf_str(&got), str_from(want));
    if (!same) {
        fprintf(stderr, "search \"%s\": \"%.*s\"\n", query, (int)got.len, got.ptr);
    }
    buf_drop(&got);
    return same;
}

static void tags_are_kept_with_the_flags_and_found_by_tag_words(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    struct tmail_header h[3];
    static const char *const march[] = {"receipts", "work"};
    static const char *const april[] = {"receipts"};
    tagged(&h[0], 1, "Invoice March", march, 2);
    tagged(&h[1], 2, "Invoice April", april, 1);
    tagged(&h[2], 3, "Lunch", nullptr, 0);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("INBOX"), h, 3, &err), &err));
    for (size_t i = 0; i < 3; i++) {
        tmail_header_drop(&h[i]);
    }
    CHECK(tags_are(&s, 1, "receipts work"));
    CHECK(found_is(&s, "tag:receipts", "2 1"));
    CHECK(found_is(&s, "tag:receipts march", "1"));
    CHECK(found_is(&s, "tag:work tag:receipts", "1"));
    CHECK(found_is(&s, "tag:rec", "")); // whole tags only
    // The next check's flags replace them.
    struct tmail_uid_flags flags = {.uid = 1};
    tmail_bufs_push(&flags.flags.tags, STR("later"), alloc_heap());
    CHECK(ok(tmail_store_set_flags(&s, STR("a"), STR("INBOX"), &flags, 1, &err), &err));
    tmail_flags_drop(&flags.flags);
    CHECK(tags_are(&s, 1, "later"));
    tagged(&h[0], 1, "Invoice March", nullptr, 0);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("INBOX"), h, 1, &err), &err));
    tmail_header_drop(&h[0]);
    CHECK(tags_are(&s, 1, ""));
    struct tmail_bufs all = {0};
    str account = STR("a");
    CHECK(ok(tmail_store_all_tags(&s, &account, 1, &all, alloc_heap(), &err), &err));
    CHECK(all.len == 1 && str_eq(buf_str(&all.items[0]), STR("receipts")));
    account = STR("b");
    CHECK(ok(tmail_store_all_tags(&s, &account, 1, &all, alloc_heap(), &err), &err));
    CHECK(all.len == 0); // another account's are its own
    tmail_bufs_drop(&all);
    // Read back checked: a cache changed by hand shows no bad tag. The escape is made at run time.
    struct buf bad;
    buf_init(&bad, alloc_heap());
    buf_put(&bad, STR("ok Bad "));
    buf_put_byte(&bad, 0x1B);
    buf_put_byte(&bad, 'x');
    sqlite3_stmt *st = nullptr;
    CHECK(sqlite3_prepare_v2(s.db, "UPDATE messages SET tags = ?1 WHERE uid = 3", -1, &st, nullptr) == SQLITE_OK);
    CHECK(sqlite3_bind_text(st, 1, bad.ptr, (int)bad.len, SQLITE_STATIC) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    buf_drop(&bad);
    CHECK(tags_are(&s, 3, "ok"));
    tmail_store_close(&s);
}

static void a_cache_made_before_tags_gets_them(void) {
    struct tmail_store s = {0};
    CHECK(sqlite3_open_v2(":memory:", &s.db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
    // The schema without the tags column.
    str schema = str_from(tmail_store_schema);
    str column = STR("    tags TEXT NOT NULL DEFAULT '',\n");
    size_t at = 0;
    while (at + column.len <= schema.len && !str_eq(str_slice(schema, at, column.len), column)) {
        at++;
    }
    CHECK(at + column.len <= schema.len);
    struct buf old;
    buf_init(&old, alloc_heap());
    buf_put(&old, str_slice(schema, 0, at));
    buf_put(&old, str_slice(schema, at + column.len, schema.len - at - column.len));
    buf_put_byte(&old, 0);
    CHECK(sqlite3_exec(s.db, old.ptr, nullptr, nullptr, nullptr) == SQLITE_OK);
    buf_drop(&old);
    struct tmail_err err;
    CHECK(ok(tmail_store_migrate(&s, &err), &err));
    CHECK(ok(tmail_store_migrate(&s, &err), &err));
    struct tmail_header h;
    static const char *const work[] = {"work"};
    tagged(&h, 1, "Hi", work, 1);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("INBOX"), &h, 1, &err), &err));
    tmail_header_drop(&h);
    CHECK(tags_are(&s, 1, "work"));
    tmail_store_close(&s);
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

static bool change_found(struct tmail_store *s, int64_t id, struct tmail_change *out) {
    struct tmail_err err;
    bool found = false;
    CHECK(ok(tmail_store_change(s, id, out, &found, alloc_heap(), &err), &err));
    return found;
}

static size_t changes_kept(struct tmail_store *s, size_t limit) {
    struct tmail_err err;
    struct tmail_changes list = {0};
    CHECK(ok(tmail_store_changes(s, limit, &list, alloc_heap(), &err), &err));
    size_t n = list.len;
    tmail_changes_drop(&list);
    return n;
}

static void changes_are_kept_newest_first_for_a_while(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    int64_t day = (int64_t)24 * 3600;
    int64_t now = now_seconds();
    struct tmail_change c;
    a_change(&c, now - 40 * day, "a");
    int64_t old = 0;
    CHECK(ok(tmail_store_add_change(&s, &c, now - 40 * day, &old, &err), &err));
    tmail_change_drop(&c);
    // Kept while no newer change came, but not shown.
    struct tmail_change got;
    CHECK(!change_found(&s, old, &got));
    CHECK(changes_kept(&s, 10) == 0);
    struct tmail_change moved;
    a_change(&moved, now, "a");
    moved.what = tmail_what_move;
    moved.on = false;
    buf_clear(&moved.tag);
    buf_put(&moved.messages.items[0].moved_to, STR("Trash"));
    int64_t id = 0;
    CHECK(ok(tmail_store_add_change(&s, &moved, now, &id, &err), &err));
    struct tmail_changes list = {0};
    CHECK(ok(tmail_store_changes(&s, 10, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 1); // the 40-day-old one went
    CHECK(!change_found(&s, old, &got));
    if (list.len == 1) {
        const struct tmail_change *c0 = &list.items[0];
        CHECK(c0->id == id && c0->at == now && c0->who.len == 0 && c0->what == tmail_what_move && !c0->on &&
              !c0->undone && c0->messages.len == 1);
        if (c0->messages.len == 1) {
            const struct tmail_changed *m = &c0->messages.items[0];
            CHECK(str_eq(buf_str(&m->account), STR("a")) && str_eq(buf_str(&m->folder), STR("INBOX")) &&
                  m->uidvalidity == 7 && m->uid == 1 && str_eq(buf_str(&m->message_id), STR("a@b")) && !m->had &&
                  str_eq(buf_str(&m->moved_to), STR("Trash")) && m->new_uid == 0 && m->moved_uidvalidity == 0 &&
                  m->moved_floor == 0 && m->size == 0);
        }
    }
    tmail_changes_drop(&list);
    tmail_change_drop(&moved);
    CHECK(ok(tmail_store_set_undone(&s, id, &err), &err));
    if (change_found(&s, id, &got)) {
        CHECK(got.undone);
        tmail_change_drop(&got);
    } else {
        CHECK(false);
    }
    // Where the server put it, once it says.
    uint32_t uid = 1;
    CHECK(ok(tmail_store_set_moved(&s, STR("a"), STR("INBOX"), 7, &uid, 1, STR("Trash"), 9, 120, &err), &err));
    if (change_found(&s, id, &got)) {
        CHECK(got.messages.len == 1 && got.messages.items[0].moved_uidvalidity == 9 &&
              got.messages.items[0].moved_floor == 120);
        tmail_change_drop(&got);
    } else {
        CHECK(false);
    }
    for (int64_t i = 0; i < TMAIL_MAX_CHANGES + 5; i++) {
        a_change(&c, now - 1000 + i, "b");
        int64_t ignored = 0;
        CHECK(ok(tmail_store_add_change(&s, &c, now, &ignored, &err), &err));
        tmail_change_drop(&c);
    }
    CHECK(changes_kept(&s, 5000) == TMAIL_MAX_CHANGES);
    CHECK(ok(tmail_store_forget_account(&s, STR("b"), &err), &err));
    CHECK(changes_kept(&s, 5000) == 0);
    tmail_store_close(&s);
}

static uint32_t add_local(struct tmail_store *s, const char *account, const char *folder_name, str raw,
                          const char *pop_id) {
    struct tmail_err err;
    struct tmail_flags flags = {0};
    str id = pop_id != nullptr ? str_from(pop_id) : STR("");
    uint32_t uid = 0;
    CHECK(ok(tmail_store_add_local(s, str_from(account), str_from(folder_name), raw, &flags,
                                   pop_id != nullptr ? &id : nullptr, &uid, &err),
             &err));
    return uid;
}

static void a_folder_kept_here_never_gives_a_uid_twice(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    str raw = STR("From: a@b.c\r\nMessage-ID: <x@y>\r\n\r\nhi\r\n");
    uint32_t one = add_local(&s, "a", "Trash", raw, nullptr);
    uint32_t two = add_local(&s, "a", "Trash", raw, nullptr);
    // The newest leaves: the next is still past it.
    struct tmail_moves moves = {0};
    CHECK(ok(tmail_store_move_local(&s, STR("a"), STR("Trash"), &two, 1, STR("INBOX"), &moves, alloc_heap(), &err),
             &err));
    tmail_moves_drop(&moves);
    uint32_t three = add_local(&s, "a", "Trash", raw, nullptr);
    CHECK(one == 1 && two == 2 && three == 3);
    uint32_t gone[] = {one, three};
    CHECK(ok(tmail_store_remove(&s, STR("a"), STR("Trash"), gone, 2, &err), &err));
    CHECK(add_local(&s, "a", "Trash", raw, nullptr) == 4);
    CHECK(ok(tmail_store_forget_account(&s, STR("a"), &err), &err));
    CHECK(add_local(&s, "a", "Trash", raw, nullptr) == 1);
    tmail_store_close(&s);
}

static void folders_are_kept_in_the_sidebars_order_and_gone_ones_removed(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    struct tmail_folder f[4];
    folder(&f[0], "Work", tmail_folder_none);
    folder(&f[1], "Trash", tmail_folder_trash);
    folder(&f[2], "INBOX", tmail_folder_inbox);
    folder(&f[3], "Sent", tmail_folder_sent);
    CHECK(ok(tmail_store_set_folders(&s, STR("a"), f, 4, &err), &err));
    struct tmail_header h;
    header(&h, 1, "x", 1);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("Work"), &h, 1, &err), &err));
    tmail_header_drop(&h);
    struct tmail_folders got = {0};
    CHECK(ok(tmail_store_folders(&s, STR("a"), &got, alloc_heap(), &err), &err));
    static const char *const order[] = {"INBOX", "Sent", "Trash", "Work"};
    CHECK(got.len == 4);
    for (size_t i = 0; i < got.len && i < 4; i++) {
        CHECK(str_eq(buf_str(&got.items[i].name), str_from(order[i])));
    }
    CHECK(ok(tmail_store_set_folders(&s, STR("a"), &f[2], 1, &err), &err));
    CHECK(ok(tmail_store_folders(&s, STR("a"), &got, alloc_heap(), &err), &err));
    CHECK(got.len == 1);
    tmail_folders_drop(&got);
    struct tmail_messages list = {0};
    CHECK(ok(tmail_store_messages(&s, STR("a"), STR("Work"), 10, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 0); // its mail went too
    tmail_messages_drop(&list);
    for (size_t i = 0; i < 4; i++) {
        tmail_folder_drop(&f[i]);
    }
    tmail_store_close(&s);
}

static void messages_come_newest_first_and_flags_update_in_place(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    struct tmail_header h[2];
    header(&h[0], 1, "old", 100);
    header(&h[1], 2, "new", 200);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("INBOX"), h, 2, &err), &err));
    tmail_header_drop(&h[0]);
    tmail_header_drop(&h[1]);
    struct tmail_messages list = {0};
    CHECK(ok(tmail_store_messages(&s, STR("a"), STR("INBOX"), 10, &list, alloc_heap(), &err), &err));
    CHECK(list.len == 2 && str_eq(buf_str(&list.items[0].summary.subject), STR("new")));
    tmail_messages_drop(&list);
    struct tmail_uid_flags flags = {.uid = 1, .flags = {.seen = true, .flagged = true}};
    CHECK(ok(tmail_store_set_flags(&s, STR("a"), STR("INBOX"), &flags, 1, &err), &err));
    struct tmail_message old;
    bool found = false;
    CHECK(ok(tmail_store_message(&s, STR("a"), STR("INBOX"), 1, &old, &found, alloc_heap(), &err), &err));
    CHECK(found);
    if (found) {
        CHECK(old.flags.seen && old.flags.flagged);
        tmail_message_drop(&old);
    }
    uint32_t unread = 0;
    uint32_t total = 0;
    CHECK(ok(tmail_store_count(&s, STR("a"), STR("INBOX"), &unread, &total, &err), &err));
    CHECK(unread == 1 && total == 2);
    uint32_t one = 1;
    CHECK(ok(tmail_store_remove(&s, STR("a"), STR("INBOX"), &one, 1, &err), &err));
    struct tmail_u32s uids = {0};
    CHECK(ok(tmail_store_uids(&s, STR("a"), STR("INBOX"), 0, 10, &uids, alloc_heap(), &err), &err));
    CHECK(uids.len == 1 && uids.items[0] == 2);
    tmail_u32s_drop(&uids);
    tmail_store_close(&s);
}

static size_t searched(struct tmail_store *s, const char *folder_name, const char *query) {
    struct tmail_err err;
    struct tmail_messages found = {0};
    str f = folder_name != nullptr ? str_from(folder_name) : STR("");
    CHECK(ok(tmail_store_search(s, STR("a"), folder_name != nullptr ? &f : nullptr, str_from(query), 10, &found,
                                alloc_heap(), &err),
             &err));
    size_t n = found.len;
    tmail_messages_drop(&found);
    return n;
}

static void bodies_give_a_preview_and_search_finds_words_anywhere(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    struct tmail_header h;
    header(&h, 5, "Quarterly report", 1);
    CHECK(ok(tmail_store_add_headers(&s, STR("a"), STR("INBOX"), &h, 1, &err), &err));
    tmail_header_drop(&h);
    str raw = STR("From: alice@example.com\r\nSubject: Quarterly report\r\n\r\n"
                  "Hi,\r\n\r\nthe numbers are in.\r\n> old quote\r\n-- \r\nAlice\r\n");
    CHECK(ok(tmail_store_save_body(&s, STR("a"), STR("INBOX"), 5, raw, &err), &err));
    struct buf preview;
    buf_init(&preview, alloc_heap());
    tmail_preview_of(raw, &preview);
    CHECK(ok(tmail_store_set_preview(&s, STR("a"), STR("INBOX"), 5, buf_str(&preview), &err), &err));
    buf_drop(&preview);
    struct tmail_message m;
    bool found = false;
    CHECK(ok(tmail_store_message(&s, STR("a"), STR("INBOX"), 5, &m, &found, alloc_heap(), &err), &err));
    CHECK(found);
    if (found) {
        CHECK(str_eq(buf_str(&m.preview), STR("Hi, the numbers are in.")));
        tmail_message_drop(&m);
    }
    struct buf body;
    buf_init(&body, alloc_heap());
    CHECK(ok(tmail_store_body(&s, STR("a"), STR("INBOX"), 5, &body, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&body), raw));
    buf_drop(&body);
    CHECK(searched(&s, nullptr, "quarterly numbers") == 1);
    CHECK(searched(&s, nullptr, "quarterly missing") == 0);
    CHECK(searched(&s, "Sent", "quarterly") == 0);
    CHECK(searched(&s, nullptr, "%") == 0); // % is a letter
    tmail_store_close(&s);
}

static void local_folders_number_their_mail_and_remember_pop_ids(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    str raw = STR("From: bob@example.org\r\nSubject: hi\r\n\r\nyo\r\n");
    uint32_t one = add_local(&s, "p", "INBOX", raw, "uidl-1");
    uint32_t two = add_local(&s, "p", "INBOX", raw, "uidl-2");
    CHECK(one == 1 && two == 2);
    struct tmail_bufs seen = {0};
    CHECK(ok(tmail_store_pop_seen(&s, STR("p"), &seen, alloc_heap(), &err), &err));
    CHECK(seen.len == 2);
    struct tmail_moves moves = {0};
    CHECK(ok(tmail_store_move_local(&s, STR("p"), STR("INBOX"), &one, 1, STR("Trash"), &moves, alloc_heap(), &err),
             &err));
    CHECK(moves.len == 1 && moves.items[0].from == 1 && moves.items[0].to == 1);
    tmail_moves_drop(&moves);
    CHECK(ok(tmail_store_mark_pop_removal(&s, STR("p"), STR("Trash"), &one, 1, &err), &err));
    struct tmail_bufs removals = {0};
    CHECK(ok(tmail_store_pop_removals(&s, STR("p"), &removals, alloc_heap(), &err), &err));
    CHECK(removals.len == 1 && str_eq(buf_str(&removals.items[0]), STR("uidl-1")));
    tmail_bufs_drop(&removals);
    struct buf keep;
    buf_init(&keep, alloc_heap());
    buf_put(&keep, STR("uidl-2"));
    CHECK(ok(tmail_store_pop_forget(&s, STR("p"), &keep, 1, &err), &err));
    buf_drop(&keep);
    CHECK(ok(tmail_store_pop_seen(&s, STR("p"), &seen, alloc_heap(), &err), &err));
    CHECK(seen.len == 1 && str_eq(buf_str(&seen.items[0]), STR("uidl-2")));
    // Checked once, the account stays checked when the server empties.
    CHECK(ok(tmail_store_set_pop_checked(&s, STR("p"), &err), &err));
    CHECK(ok(tmail_store_pop_forget(&s, STR("p"), nullptr, 0, &err), &err));
    CHECK(ok(tmail_store_pop_seen(&s, STR("p"), &seen, alloc_heap(), &err), &err));
    CHECK(seen.len == 0);
    tmail_bufs_drop(&seen);
    bool checked = false;
    CHECK(ok(tmail_store_pop_checked(&s, STR("p"), &checked, &err), &err));
    CHECK(checked);
    CHECK(ok(tmail_store_pop_checked(&s, STR("q"), &checked, &err), &err));
    CHECK(!checked);
    tmail_store_close(&s);
}

static void addr(struct tmail_addr *x, const char *name, const char *address) {
    buf_init(&x->name, alloc_heap());
    buf_init(&x->addr, alloc_heap());
    buf_put(&x->name, str_from(name));
    buf_put(&x->addr, str_from(address));
}

static void addr_drop(struct tmail_addr *x) {
    buf_drop(&x->name);
    buf_drop(&x->addr);
}

static void remember(struct tmail_store *s, const char *name, const char *address, bool used, int64_t now) {
    struct tmail_err err;
    struct tmail_addr x;
    addr(&x, name, address);
    CHECK(ok(tmail_store_remember(s, &x, 1, used, now, &err), &err));
    addr_drop(&x);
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

static size_t completions(struct tmail_store *s, const char *prefix) {
    struct tmail_err err;
    struct tmail_addrs found = {0};
    CHECK(ok(tmail_store_complete(s, str_from(prefix), 5, &found, alloc_heap(), &err), &err));
    size_t n = found.len;
    tmail_addrs_drop(&found);
    return n;
}

static void addresses_complete_by_address_or_name(void) {
    struct tmail_store s;
    tmail_store_in_memory(&s);
    struct tmail_err err;
    struct tmail_addr both[2];
    addr(&both[0], "Alice Rivera", "Alice@Example.com");
    addr(&both[1], "Bob", "bob@example.org");
    CHECK(ok(tmail_store_remember(&s, both, 2, false, 1, &err), &err));
    CHECK(ok(tmail_store_remember(&s, both, 1, true, 2, &err), &err));
    addr_drop(&both[0]);
    addr_drop(&both[1]);
    // A name seen in mail doesn't replace the one known.
    remember(&s, "evil@x.org, Bob", "bob@example.org", false, 3);
    CHECK(first_is(&s, "bob", false, "Bob"));
    // Nor a name sent on: Alice, written to, keeps hers when a reply-all carries another sender's name
    // for her.
    remember(&s, "A. R. (old)", "alice@example.com", true, 4);
    CHECK(first_is(&s, "riv", false, "Alice Rivera"));
    CHECK(completions(&s, "riv") == 1);
    CHECK(first_is(&s, "riv", true, "alice@example.com"));
    CHECK(first_is(&s, "b", true, "bob@example.org"));
    CHECK(completions(&s, "") == 0);
    tmail_store_close(&s);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    sqlite_world_memory();
    size_t before = alloc_live();
    tags_are_kept_with_the_flags_and_found_by_tag_words();
    a_cache_made_before_tags_gets_them();
    changes_are_kept_newest_first_for_a_while();
    a_folder_kept_here_never_gives_a_uid_twice();
    folders_are_kept_in_the_sidebars_order_and_gone_ones_removed();
    messages_come_newest_first_and_flags_update_in_place();
    bodies_give_a_preview_and_search_finds_words_anywhere();
    local_folders_number_their_mail_and_remember_pop_ids();
    addresses_complete_by_address_or_name();
    // SQLite keeps some of what it grabs (its page cache's start, its mutexes) until it's shut down.
    CHECK(sqlite3_shutdown() == SQLITE_OK);
    CHECK(alloc_live() == before);
    return check_end("store_test");
}
