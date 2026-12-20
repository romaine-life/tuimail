// store.rs's tests carried over, on a house of the test's own; and the old cache (tuimail.db, made by the
// SQLite store before the records) imported once.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "platform.h"
#include "records/records.h"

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
    tmail_store_alone(&s);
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
    // Read back checked: a record changed by another shows no bad tag. The escape is made at run time.
    struct buf bad;
    buf_init(&bad, alloc_heap());
    buf_put(&bad, STR("ok Bad "));
    buf_put_byte(&bad, 0x1B);
    buf_put_byte(&bad, 'x');
    str key = STR("1:a5:INBOX0000000003");
    struct tmail_rec_message r;
    uint64_t version = 0;
    struct error e;
    CHECK(tmail_rec_message_get(s.host, alloc_heap(), key, &r, &version, &e) == status_ok && version != 0);
    str kept = r.tags;
    r.tags = buf_str(&bad);
    CHECK(tmail_rec_message_put(s.host, key, &r, &version, nullptr, &e) == status_ok);
    r.tags = kept;
    tmail_rec_message_clear(alloc_heap(), &r);
    buf_drop(&bad);
    CHECK(tags_are(&s, 3, "ok"));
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
    tmail_store_alone(&s);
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

static uint32_t add_local(struct tmail_store *s, const char *account, const char *folder_name, str raw) {
    struct tmail_err err;
    struct tmail_flags flags = {0};
    uint32_t uid = 0;
    CHECK(ok(tmail_store_add_local(s, str_from(account), str_from(folder_name), raw, &flags, &uid, &err), &err));
    return uid;
}

static void a_folder_kept_here_never_gives_a_uid_twice(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    str raw = STR("From: a@b.c\r\nMessage-ID: <x@y>\r\n\r\nhi\r\n");
    uint32_t one = add_local(&s, "a", "Trash", raw);
    uint32_t two = add_local(&s, "a", "Trash", raw);
    // The newest leaves: the next is still past it.
    struct tmail_moves moves = {0};
    CHECK(ok(tmail_store_move_local(&s, STR("a"), STR("Trash"), &two, 1, STR("INBOX"), &moves, alloc_heap(), &err),
             &err));
    tmail_moves_drop(&moves);
    uint32_t three = add_local(&s, "a", "Trash", raw);
    CHECK(one == 1 && two == 2 && three == 3);
    uint32_t gone[] = {one, three};
    CHECK(ok(tmail_store_remove(&s, STR("a"), STR("Trash"), gone, 2, &err), &err));
    CHECK(add_local(&s, "a", "Trash", raw) == 4);
    CHECK(ok(tmail_store_forget_account(&s, STR("a"), &err), &err));
    CHECK(add_local(&s, "a", "Trash", raw) == 1);
    tmail_store_close(&s);
}

static void folders_are_kept_in_the_sidebars_order_and_gone_ones_removed(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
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
    tmail_store_alone(&s);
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
    tmail_store_alone(&s);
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

// store.rs's local_folders_number_their_mail_and_remember_pop_ids, without POP3's ids (ORD-362).
static void local_folders_number_their_mail(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    str raw = STR("From: bob@example.org\r\nSubject: hi\r\n\r\nyo\r\n");
    uint32_t one = add_local(&s, "p", "INBOX", raw);
    uint32_t two = add_local(&s, "p", "INBOX", raw);
    CHECK(one == 1 && two == 2);
    struct tmail_moves moves = {0};
    CHECK(ok(tmail_store_move_local(&s, STR("p"), STR("INBOX"), &one, 1, STR("Trash"), &moves, alloc_heap(), &err),
             &err));
    CHECK(moves.len == 1 && moves.items[0].from == 1 && moves.items[0].to == 1);
    tmail_moves_drop(&moves);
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
    tmail_store_alone(&s);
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

// A message past the house's entry is kept in parts, read back whole; one kept smaller after it
// leaves no part behind.
static void a_big_message_is_kept_in_parts_and_read_whole(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    struct buf big;
    buf_init(&big, alloc_heap());
    buf_put(&big, STR("Subject: big\r\n\r\n"));
    for (uint32_t i = 0; big.len < ((size_t)3 << 20U); i++) {
        buf_format(&big, "%08u some words to fill the message out past the house's limit\r\n", i);
    }
    CHECK(ok(tmail_store_save_body(&s, STR("a"), STR("INBOX"), 9, buf_str(&big), &err), &err));
    struct buf got;
    buf_init(&got, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(&s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), buf_str(&big)));
    // A part another changed: the body isn't read, rather than read wrong.
    struct tmail_rec_body_part part;
    uint64_t version = 0;
    struct error e;
    str part_key = STR("1:a5:INBOX000000000900001");
    CHECK(tmail_rec_body_part_get(s.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version != 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    struct tmail_rec_body_part changed = {.raw = STR("not the same")};
    CHECK(tmail_rec_body_part_put(s.host, part_key, &changed, &version, nullptr, &e) == status_ok);
    buf_clear(&got);
    CHECK(ok(tmail_store_body(&s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(!found && got.len == 0);
    // Kept small again: its parts go.
    CHECK(ok(tmail_store_save_body(&s, STR("a"), STR("INBOX"), 9, STR("small"), &err), &err));
    CHECK(ok(tmail_store_body(&s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), STR("small")));
    CHECK(tmail_rec_body_part_get(s.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version == 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    // Removed with its message, parts and all.
    CHECK(ok(tmail_store_save_body(&s, STR("a"), STR("INBOX"), 9, buf_str(&big), &err), &err));
    uint32_t nine = 9;
    CHECK(ok(tmail_store_remove(&s, STR("a"), STR("INBOX"), &nine, 1, &err), &err));
    buf_clear(&got);
    CHECK(ok(tmail_store_body(&s, STR("a"), STR("INBOX"), 9, &got, &found, &err), &err));
    CHECK(!found);
    CHECK(tmail_rec_body_part_get(s.host, alloc_heap(), part_key, &part, &version, &e) == status_ok && version == 0);
    tmail_rec_body_part_clear(alloc_heap(), &part);
    buf_drop(&got);
    buf_drop(&big);
    tmail_store_close(&s);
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

// What a search of the archive found: how many, and of the first its id, sender and places ("account folder there" or
// "... gone", a line each).
static size_t archive_found(struct tmail_store *s, const char *query, int64_t *id, struct buf *sender,
                            struct buf *places) {
    struct tmail_founds found = {.a = alloc_heap()};
    struct tmail_err err;
    CHECK(ok(tmail_store_search_archive(s, str_from(query), 10, &found, alloc_heap(), &err), &err));
    size_t n = found.len;
    if (n > 0 && id != nullptr) {
        *id = found.items[0].id;
        CHECK(found.items[0].date == ARCHIVE_DATE);
        buf_put(sender, buf_str(&found.items[0].sender));
        for (size_t k = 0; k < found.items[0].places.len; k++) {
            const struct tmail_place *p = &found.items[0].places.items[k];
            buf_format(places, "%.*s %.*s %s\n", (int)p->account.len, p->account.ptr, (int)p->folder.len, p->folder.ptr,
                       p->still ? "there" : "gone");
        }
    }
    tmail_founds_drop(&found);
    return n;
}

static void the_archive_is_found_by_its_words_and_kept_for_good(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    struct error e;
    str raw = STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nCc: bo@example.org\r\n"
                  "Subject: Boat insurance\r\n\r\nThe boat is insured.\r\n");
    // Seen first in its inbox, which it has left, then in All Mail, where it still is (as the session saw).
    struct tmail_rec_archived_place places[] = {
        {.folder = STR("INBOX"), .uidvalidity = 1, .uid = 12, .seen_at = 1546509700, .gone_at = 1550000000},
        {.folder = STR("[Gmail]/All Mail"), .uidvalidity = 7, .uid = 30, .seen_at = 1546509800},
    };
    struct tmail_rec_message m = {
        .archived = {places, 2},
        .account = STR(ARCHIVE_ACCOUNT),
        .folder = STR(TMAIL_ARCHIVE_FOLDER),
        .uid = 42,
        .message_id = STR("boat@example.org"),
        .date = ARCHIVE_DATE,
        .from_name = STR("Ann Lee"),
        .from_addr = STR("ann@example.org"),
        .to_list = STR("you@example.org, bo@example.org"),
        .subject = STR("Boat insurance"),
        .seen = true,
        .size = (uint32_t)raw.len,
        .place = STR(ARCHIVE_PLACE),
        .account_order = STR(ARCHIVE_ORDER),
    };
    struct tmail_rec_body body = {.raw = raw, .size = raw.len};
    uint64_t version = 0;
    CHECK(tmail_rec_message_put(s.host, STR(ARCHIVE_KEY), &m, &version, nullptr, &e) == status_ok);
    version = 0;
    CHECK(tmail_rec_body_put(s.host, STR(ARCHIVE_KEY), &body, &version, nullptr, &e) == status_ok);
    // The store makes the same orders for it as the wad did.
    struct tmail_header h;
    tmail_header_init(&h, alloc_heap());
    h.uid = 43;
    h.summary.date = ARCHIVE_DATE;
    buf_put(&h.summary.subject, STR("A message the store keeps"));
    CHECK(ok(tmail_store_add_headers(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), &h, 1, &err), &err));
    tmail_header_drop(&h);
    struct tmail_rec_message kept;
    CHECK(tmail_rec_message_get(s.host, alloc_heap(), STR("15:you@example.org15:" TMAIL_ARCHIVE_FOLDER "0000000043"), &kept,
                                &version, &e) == status_ok &&
          version != 0);
    CHECK(str_eq(str_slice(kept.place, 0, 32), str_slice(STR(ARCHIVE_PLACE), 0, 32)) &&
          str_eq(str_slice(kept.account_order, 0, 32), str_slice(STR(ARCHIVE_ORDER), 0, 32)));
    tmail_rec_message_clear(alloc_heap(), &kept);
    uint32_t forty_three = 43;
    CHECK(ok(tmail_store_remove(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), &forty_three, 1, &err), &err));
    // The folder lists it by those orders.
    struct tmail_messages listed = {0};
    CHECK(ok(tmail_store_messages(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 10, &listed, alloc_heap(), &err),
             &err));
    CHECK(listed.len == 1 && listed.items[0].uid == 42);
    tmail_messages_drop(&listed);
    // A cached message of the account with the same words: the account's own, not the archive's.
    struct tmail_header inbox;
    header(&inbox, 7, "Boat insurance renewal", ARCHIVE_DATE + 60);
    CHECK(ok(tmail_store_add_headers(&s, STR(ARCHIVE_ACCOUNT), STR("INBOX"), &inbox, 1, &err), &err));
    tmail_header_drop(&inbox);
    int64_t id = 0;
    struct buf sender, where;
    buf_init(&sender, alloc_heap());
    buf_init(&where, alloc_heap());
    CHECK(archive_found(&s, "insurance", &id, &sender, &where) == 1 && id == 42);
    CHECK(str_eq(buf_str(&sender), STR("Ann Lee <ann@example.org>")));
    CHECK(str_eq(buf_str(&where), STR(ARCHIVE_ACCOUNT " INBOX gone\n" ARCHIVE_ACCOUNT " [Gmail]/All Mail there\n")));
    CHECK(archive_found(&s, "BOAT bo", nullptr, nullptr, nullptr) == 1); // every word, the recipients' too, in either case
    CHECK(archive_found(&s, "insur*", nullptr, nullptr, nullptr) == 1);
    CHECK(archive_found(&s, "boat kayak", nullptr, nullptr, nullptr) == 0);
    CHECK(archive_found(&s, "  ", nullptr, nullptr, nullptr) == 0);
    // Its text's words: none until they're made, then every one, with the others too (as the session's index).
    CHECK(archive_found(&s, "insured", nullptr, nullptr, nullptr) == 0);
    struct tmail_u32s unworded = {.a = alloc_heap()};
    CHECK(ok(tmail_store_archive_unworded(&s, STR(ARCHIVE_ACCOUNT), 10, &unworded, &err), &err));
    CHECK(unworded.len == 1 && unworded.items[0] == 42);
    struct tmail_archive_made made;
    tmail_archive_made_init(&made, alloc_heap());
    tmail_archive_make(raw, &made);
    str words = buf_str(&made.words);
    CHECK(str_find(words, STR("Boat insurance")) < words.len && str_find(words, STR("bo@example.org")) < words.len &&
          str_find(words, STR("The boat is insured.")) < words.len);
    CHECK(ok(tmail_store_archive_worded(&s, STR(ARCHIVE_ACCOUNT), 42, &made, &err), &err));
    tmail_archive_made_drop(&made);
    unworded.len = 0;
    CHECK(ok(tmail_store_archive_unworded(&s, STR(ARCHIVE_ACCOUNT), 10, &unworded, &err), &err) && unworded.len == 0);
    tmail_u32s_drop(&unworded);
    CHECK(archive_found(&s, "insured", nullptr, nullptr, nullptr) == 1);
    CHECK(archive_found(&s, "ann insured", nullptr, nullptr, nullptr) == 1); // the sender's and the text's together
    // The same message in another account: found once, its places from both, first seen first.
    struct tmail_rec_archived_place other_place = {.folder = STR("Sent"), .uidvalidity = 3, .uid = 9, .seen_at = 1546509600};
    m.account = STR("bo@example.org");
    m.archived = (struct tmail_rec_archived_place_list){&other_place, 1};
    version = 0;
    CHECK(tmail_rec_message_put(s.host, STR("14:bo@example.org15:" TMAIL_ARCHIVE_FOLDER "0000000042"), &m, &version,
                                nullptr, &e) == status_ok);
    buf_clear(&where);
    CHECK(archive_found(&s, "insurance", &id, &sender, &where) == 1 && id == 42);
    CHECK(str_eq(buf_str(&where), STR("bo@example.org Sent there\n" ARCHIVE_ACCOUNT " INBOX gone\n" ARCHIVE_ACCOUNT
                                      " [Gmail]/All Mail there\n")));
    // The account's own search leaves the archive out.
    struct tmail_messages own = {0};
    words = STR("insurance");
    CHECK(ok(tmail_store_find(&s, STR(ARCHIVE_ACCOUNT), nullptr, &words, (struct tmail_narrow){0}, 10, &own, alloc_heap(),
                              &err),
             &err));
    CHECK(own.len == 1 && own.items[0].uid == 7);
    tmail_messages_drop(&own);
    // The account forgotten: its cache goes, its archive stays, read whole.
    CHECK(ok(tmail_store_forget_account(&s, STR(ARCHIVE_ACCOUNT), &err), &err));
    CHECK(archive_found(&s, "insured", nullptr, nullptr, nullptr) == 1);
    struct buf got;
    buf_init(&got, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 42, &got, &found, &err), &err));
    CHECK(found && str_eq(buf_str(&got), raw));
    CHECK(ok(tmail_store_body(&s, STR(ARCHIVE_ACCOUNT), STR("INBOX"), 7, &got, &found, &err), &err) && !found);
    buf_drop(&got);
    buf_drop(&sender);
    buf_drop(&where);
    tmail_store_close(&s);
}

// An archived message seeded as the wad seeds it (its record what the session's row held, its body whole).
static void archive_seed(struct tmail_store *s, uint32_t uid, const char *message_id, const char *to, const char *subject,
                         int64_t date, str raw) {
    struct tmail_rec_message m = {
        .account = STR(ARCHIVE_ACCOUNT),
        .folder = STR(TMAIL_ARCHIVE_FOLDER),
        .uid = uid,
        .message_id = str_from(message_id),
        .date = date,
        .from_name = STR("Ann Lee"),
        .from_addr = STR("ann@example.org"),
        .to_list = str_from(to), // the session's recipients: To and Cc as one list
        .subject = str_from(subject),
        .size = (uint32_t)raw.len,
        .kept_at = 1765100000,
    };
    struct buf key, place, order;
    buf_init(&key, alloc_heap());
    buf_init(&place, alloc_heap());
    buf_init(&order, alloc_heap());
    buf_format(&key, "15:" ARCHIVE_ACCOUNT "15:" TMAIL_ARCHIVE_FOLDER "%010u", (unsigned)uid);
    buf_format(&place, "ded6707b2e9ed207%016llx%08x", (unsigned long long)((uint64_t)date ^ (1ULL << 63U)), (unsigned)uid);
    buf_format(&order, "184d74d18596df48%016llx%08x", (unsigned long long)((uint64_t)date ^ (1ULL << 63U)), (unsigned)uid);
    m.place = buf_str(&place);
    m.account_order = buf_str(&order);
    struct error e;
    uint64_t version = 0;
    CHECK(tmail_rec_message_put(s->host, buf_str(&key), &m, &version, nullptr, &e) == status_ok);
    struct tmail_err err;
    CHECK(ok(tmail_store_save_body(s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), uid, raw, &err), &err));
    buf_drop(&order);
    buf_drop(&place);
    buf_drop(&key);
}

// The words pass over every archived message not worded yet, as the app's makes them (app_archive.c).
static size_t archive_word_all(struct tmail_store *s) {
    struct tmail_u32s uids = {.a = alloc_heap()};
    struct tmail_err err;
    CHECK(ok(tmail_store_archive_unworded(s, STR(ARCHIVE_ACCOUNT), 32, &uids, &err), &err));
    struct buf raw;
    buf_init(&raw, alloc_heap());
    struct tmail_archive_made made;
    tmail_archive_made_init(&made, alloc_heap());
    for (size_t i = 0; i < uids.len; i++) {
        bool found = false;
        buf_clear(&raw);
        CHECK(ok(tmail_store_body(s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), uids.items[i], &raw, &found, &err),
                 &err) &&
              found);
        tmail_archive_make(buf_str(&raw), &made);
        CHECK(ok(tmail_store_archive_worded(s, STR(ARCHIVE_ACCOUNT), uids.items[i], &made, &err), &err));
    }
    tmail_archive_made_drop(&made);
    buf_drop(&raw);
    size_t n = uids.len;
    tmail_u32s_drop(&uids);
    return n;
}

// The words pass reads each archived message whole: a word past its first 512 KiB of text is found, alone and with one
// from its start (the session's index held all of a message's text); a reply's record gains the ids it answers, so it
// threads under what it answers as a message synced does, and its Cc, attachments and preview; its attachments list
// from its body with their names, types and sizes. A message worded already (another PC's pass) is left as it is.
static void the_archive_is_worded_whole_and_threads_as_mail_does(void) {
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    struct error e;
    archive_seed(&s, 50, "trip@example.org", "you@example.org", "Trip", ARCHIVE_DATE,
                 STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nSubject: Trip\r\n"
                     "Message-ID: <trip@example.org>\r\n\r\nShall we go to the coast?\r\n"));
    archive_seed(&s, 51, "plan@example.org", "you@example.org, Bo <bo@example.org>", "Re: Trip", ARCHIVE_DATE + 3600,
                 STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nCc: Bo <bo@example.org>\r\n"
                     "Subject: Re: Trip\r\nMessage-ID: <plan@example.org>\r\nIn-Reply-To: <trip@example.org>\r\n"
                     "References: <trip@example.org>\r\nMIME-Version: 1.0\r\n"
                     "Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\n"
                     "--b\r\nContent-Type: text/plain\r\n\r\nThe plan is attached.\r\n"
                     "--b\r\nContent-Type: application/pdf\r\nContent-Disposition: attachment; filename=\"plan.pdf\"\r\n"
                     "Content-Transfer-Encoding: base64\r\n\r\nJVBERi0xLjQK\r\n--b--\r\n"));
    // Past 512 KiB of text, past what one record of words holds: its last word is in a piece of its own.
    struct buf big;
    buf_init(&big, alloc_heap());
    buf_put(&big, STR("From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nSubject: The log\r\n\r\n"
                      "harbourmaster\r\n"));
    for (uint32_t i = 0; big.len < (size_t)600 << 10; i++) {
        buf_format(&big, "%08u made-up lines of a long log to make its text longer than a record of words holds\r\n", i);
    }
    buf_put(&big, STR("zanzibarquokka\r\n"));
    archive_seed(&s, 52, "", "you@example.org", "The log", ARCHIVE_DATE + 7200, buf_str(&big));
    CHECK(archive_found(&s, "zanzibarquokka", nullptr, nullptr, nullptr) == 0);
    CHECK(archive_word_all(&s) == 3);
    CHECK(archive_word_all(&s) == 0); // its pieces aren't messages to word
    CHECK(archive_found(&s, "zanzibarquokka", nullptr, nullptr, nullptr) == 1);
    CHECK(archive_found(&s, "harbourmaster zanzibarquokka", nullptr, nullptr, nullptr) == 1); // its start's and its end's
    CHECK(archive_found(&s, "harbourmaster kayak", nullptr, nullptr, nullptr) == 0);
    CHECK(archive_found(&s, "coast", nullptr, nullptr, nullptr) == 1);
    struct tmail_rec_body piece;
    uint64_t version = 0;
    CHECK(tmail_rec_body_get(s.host, alloc_heap(), STR("15:" ARCHIVE_ACCOUNT "15:" TMAIL_ARCHIVE_FOLDER "0000000052w00001"),
                             &piece, &version, &e) == status_ok &&
          version != 0 && str_find(piece.text, STR("zanzibarquokka")) < piece.text.len);
    tmail_rec_body_clear(alloc_heap(), &piece);
    // A second pass's words over it (another PC's, the same) change nothing.
    struct tmail_archive_made other;
    tmail_archive_made_init(&other, alloc_heap());
    buf_put(&other.words, STR("kayak"));
    CHECK(ok(tmail_store_archive_worded(&s, STR(ARCHIVE_ACCOUNT), 50, &other, &err), &err));
    tmail_archive_made_drop(&other);
    CHECK(archive_found(&s, "kayak", nullptr, nullptr, nullptr) == 0);
    // The reply threads under what it answers, and has To and Cc apart (the row's one list split), attachments and a
    // preview, as mail synced has them.
    struct tmail_messages listed = {0};
    CHECK(ok(tmail_store_messages(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 10, &listed, alloc_heap(), &err),
             &err));
    CHECK(listed.len == 3);
    struct tmail_thread_in in[3];
    for (size_t i = 0; i < listed.len && i < 3; i++) {
        const struct tmail_summary *m = &listed.items[i].summary;
        in[i] = (struct tmail_thread_in){.message_id = buf_str(&m->message_id),
                                         .in_reply_to = buf_str(&m->in_reply_to),
                                         .references = buf_str(&m->references),
                                         .date = m->date,
                                         .subject = buf_str(&m->subject)};
        if (listed.items[i].uid == 51) {
            CHECK(str_eq(buf_str(&m->in_reply_to), STR("trip@example.org")) && m->attachments &&
                  str_eq(buf_str(&m->to), STR("you@example.org")) &&
                  str_find(buf_str(&m->cc), STR("bo@example.org")) < m->cc.len &&
                  str_eq(buf_str(&listed.items[i].preview), STR("The plan is attached.")));
        }
    }
    struct tmail_placed_list order = {0};
    tmail_threads_arrange(in, listed.len, nullptr, 0, &order);
    bool threaded = false;
    for (size_t k = 0; k + 1 < order.len; k++) {
        threaded |= listed.items[order.items[k].index].uid == 50 && listed.items[order.items[k + 1].index].uid == 51 &&
                    order.items[k + 1].tree.len > 0;
    }
    CHECK(threaded);
    tmail_placed_list_drop(&order);
    tmail_messages_drop(&listed);
    // Its attachments, from its body: their names, types and sizes.
    struct buf raw;
    buf_init(&raw, alloc_heap());
    bool found = false;
    CHECK(ok(tmail_store_body(&s, STR(ARCHIVE_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 51, &raw, &found, &err), &err) && found);
    struct tmail_parsed parsed;
    CHECK(tmail_parse(buf_str(&raw), &parsed, alloc_heap()));
    CHECK(parsed.attachments.len == 1 && str_eq(buf_str(&parsed.attachments.items[0].name), STR("plan.pdf")) &&
          str_eq(buf_str(&parsed.attachments.items[0].mime), STR("application/pdf")) &&
          parsed.attachments.items[0].size == 9);
    tmail_parsed_drop(&parsed);
    buf_drop(&raw);
    buf_drop(&big);
    tmail_store_close(&s);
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

static void the_old_cache_is_imported_once_whole(void) {
    struct buf dir;
    struct buf db;
    old_place(&dir, &db, "whole");
    old_write(buf_str(&db), "", old_db, sizeof old_db);
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    CHECK(ok(tmail_store_import_old(&s, buf_str(&db), &err), &err));
    CHECK(!old_there(buf_str(&db), "") && old_there(buf_str(&db), ".imported"));
    old_cache_is_there(&s);
    // Imported again (a start cut short before its rename): nothing twice, nothing put back over.
    struct buf again;
    buf_init(&again, alloc_heap());
    buf_put(&again, buf_str(&db));
    buf_put(&again, STR(".imported"));
    CHECK(ok(tmail_store_set_preview(&s, STR(OLD_A), STR("INBOX"), 2, STR("changed since"), &err), &err));
    CHECK(ok(tmail_store_import(&s, buf_str(&again), &err), &err));
    old_cache_is_there(&s);
    struct tmail_message m;
    bool found = false;
    CHECK(ok(tmail_store_message(&s, STR(OLD_A), STR("INBOX"), 2, &m, &found, alloc_heap(), &err), &err));
    CHECK(found && str_eq(buf_str(&m.preview), STR("changed since")));
    if (found) {
        tmail_message_drop(&m);
    }
    // With nothing there, the next start does nothing.
    CHECK(ok(tmail_store_import_old(&s, buf_str(&db), &err), &err));
    old_cache_goes_on(&s);
    buf_drop(&again);
    tmail_store_close(&s);
    struct error e;
    (void)platform_dir_remove_all(buf_str(&dir), &e);
    buf_drop(&db);
    buf_drop(&dir);
}

static void the_old_cache_s_log_is_read_too(void) {
    struct buf dir;
    struct buf db;
    old_place(&dir, &db, "log");
    old_write(buf_str(&db), "", wal_db, sizeof wal_db);
    old_write(buf_str(&db), "-wal", wal_log, sizeof wal_log);
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    CHECK(ok(tmail_store_import_old(&s, buf_str(&db), &err), &err));
    CHECK(!old_there(buf_str(&db), "") && !old_there(buf_str(&db), "-wal"));
    CHECK(old_there(buf_str(&db), ".imported") && old_there(buf_str(&db), ".imported-wal"));
    old_cache_is_there(&s);
    old_cache_goes_on(&s);
    tmail_store_close(&s);
    struct error e;
    (void)platform_dir_remove_all(buf_str(&dir), &e);
    buf_drop(&db);
    buf_drop(&dir);
}

static void an_old_cache_that_cant_be_read_is_left_for_the_next_start(void) {
    struct buf dir;
    struct buf db;
    old_place(&dir, &db, "damaged");
    // Its first pages, the rest cut off: the tables' pages are past its end.
    old_write(buf_str(&db), "", old_db, 4096 * 2);
    struct tmail_store s;
    tmail_store_alone(&s);
    struct tmail_err err;
    CHECK(tmail_store_import_old(&s, buf_str(&db), &err) == status_failed);
    CHECK(old_there(buf_str(&db), "") && !old_there(buf_str(&db), ".imported"));
    // Not SQLite's at all.
    old_write(buf_str(&db), "", (const unsigned char *)"not a database", 14);
    CHECK(tmail_store_import_old(&s, buf_str(&db), &err) == status_failed);
    CHECK(old_there(buf_str(&db), ""));
    tmail_store_close(&s);
    struct error e;
    (void)platform_dir_remove_all(buf_str(&dir), &e);
    buf_drop(&db);
    buf_drop(&dir);
}

int main(void) {
    // Unicode's patterns are compiled once and kept for the process's life (alloc_process).
    (void)tmail_is_alphanumeric(0xE9);
    size_t before = alloc_live();
    tags_are_kept_with_the_flags_and_found_by_tag_words();
    changes_are_kept_newest_first_for_a_while();
    a_folder_kept_here_never_gives_a_uid_twice();
    folders_are_kept_in_the_sidebars_order_and_gone_ones_removed();
    messages_come_newest_first_and_flags_update_in_place();
    bodies_give_a_preview_and_search_finds_words_anywhere();
    local_folders_number_their_mail();
    addresses_complete_by_address_or_name();
    a_big_message_is_kept_in_parts_and_read_whole();
    the_archive_is_found_by_its_words_and_kept_for_good();
    the_archive_is_worded_whole_and_threads_as_mail_does();
    the_old_cache_is_imported_once_whole();
    the_old_cache_s_log_is_read_too();
    an_old_cache_that_cant_be_read_is_left_for_the_next_start();
    CHECK(alloc_live() == before);
    return check_end("store_test");
}
