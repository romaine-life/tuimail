// relay/mod.rs's wire: each message built as the Rust's vector program builds it must encode to
// the Rust's bytes (relay_frames.h), and those bytes decode back to it. What isn't a relay message
// is refused.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "relay_frames.h"

#define A alloc_heap()

static int hex_digit(char c) {
    return c >= 'a' ? c - 'a' + 10 : c - '0';
}

static void from_hex(const char *hex, struct buf *out) {
    buf_init(out, A);
    for (size_t i = 0; hex[i] != 0 && hex[i + 1] != 0; i += 2) {
        buf_put_byte(out, (char)(hex_digit(hex[i]) * 16 + hex_digit(hex[i + 1])));
    }
}

static const char *frame_of(const char *name) {
    for (size_t i = 0; i < sizeof relay_frames / sizeof relay_frames[0]; i++) {
        if (strcmp(relay_frames[i].name, name) == 0) {
            return relay_frames[i].hex;
        }
    }
    fprintf(stderr, "no frame named %s\n", name);
    return "";
}

static void print_hex(const char *what, const char *name, str bytes) {
    fprintf(stderr, "%s %s: ", name, what);
    for (size_t i = 0; i < bytes.len; i++) {
        fprintf(stderr, "%02x", (unsigned char)bytes.ptr[i]);
    }
    fprintf(stderr, "\n");
}

static bool same_bytes(const char *name, str got, str want) {
    if (str_eq(got, want)) {
        return true;
    }
    print_hex("got ", name, got);
    print_hex("want", name, want);
    return false;
}

// m encodes to the Rust's frame, and the frame decodes to what encodes to it again. m is dropped.
static void check_to(const char *name, struct tmail_to_session *m) {
    struct buf want;
    from_hex(frame_of(name), &want);
    struct buf got;
    buf_init(&got, A);
    tmail_relay_encode_to(m, &got);
    CHECK(same_bytes(name, buf_str(&got), buf_str(&want)));
    tmail_to_session_drop(m);
    struct tmail_to_session back;
    CHECK(tmail_relay_decode_to(buf_str(&want), &back, A));
    buf_clear(&got);
    tmail_relay_encode_to(&back, &got);
    CHECK(same_bytes(name, buf_str(&got), buf_str(&want)));
    tmail_to_session_drop(&back);
    buf_drop(&got);
    buf_drop(&want);
}

static void check_from(const char *name, struct tmail_from_session *m) {
    struct buf want;
    from_hex(frame_of(name), &want);
    struct buf got;
    buf_init(&got, A);
    tmail_relay_encode_from(m, &got);
    CHECK(same_bytes(name, buf_str(&got), buf_str(&want)));
    tmail_from_session_drop(m);
    struct tmail_from_session back;
    CHECK(tmail_relay_decode_from(buf_str(&want), &back, A));
    buf_clear(&got);
    tmail_relay_encode_from(&back, &got);
    CHECK(same_bytes(name, buf_str(&got), buf_str(&want)));
    tmail_from_session_drop(&back);
    buf_drop(&got);
    buf_drop(&want);
}

static void put(struct buf *b, const char *s) {
    buf_put(b, str_from(s));
}

static void push_u32s(struct tmail_u32s *list, const uint32_t *values, size_t n) {
    for (size_t i = 0; i < n; i++) {
        *DECL_PUSH(*list, A) = values[i];
    }
}

static void flags(struct tmail_flags *f) {
    f->seen = true;
    f->answered = true;
    tmail_bufs_push(&f->tags, STR("work"), A);
    tmail_bufs_push(&f->tags, STR("\xc3\xbcn\xc3\xaf"), A);
}

static void header(struct tmail_header *h, uint32_t uid) {
    tmail_header_init(h, A);
    h->uid = uid;
    put(&h->summary.message_id, "id@x");
    put(&h->summary.references, "a@x b@x");
    h->summary.date = -1'700'000'000;
    put(&h->summary.from.name, "Ann");
    put(&h->summary.from.addr, "ann@example.com");
    put(&h->summary.to, "Bob <b@x>");
    put(&h->summary.subject, "Hi \xe2\x98\x83");
    h->summary.attachments = true;
    flags(&h->flags);
    h->size = 300'000;
}

static void to(const char *name, enum tmail_to_session_kind kind, struct tmail_to_session *m) {
    (void)name;
    tmail_to_session_init(m, kind, A);
}

// A request for "acct", its fields set by the caller.
static struct tmail_request *req(struct tmail_to_session *m, enum tmail_request_kind kind) {
    tmail_to_session_init(m, tmail_to_session_request, A);
    put(&m->account, "acct");
    tmail_request_drop(&m->request);
    tmail_request_init(&m->request, kind, A);
    return &m->request;
}

static struct tmail_event *ev(struct tmail_from_session *m, enum tmail_event_kind kind) {
    tmail_from_session_init(m, tmail_from_session_event, A);
    put(&m->account, "acct");
    tmail_event_drop(&m->event);
    tmail_event_init(&m->event, kind, A);
    return &m->event;
}

static void what_a_pc_says_is_the_rusts_bytes(void) {
    struct tmail_to_session m;
    to("token", tmail_to_session_token, &m);
    put(&m.text, "t.k.n");
    check_to("token", &m);

    to("open", tmail_to_session_open, &m);
    put(&m.account, "a@b");
    check_to("open", &m);

    to("close", tmail_to_session_close, &m);
    check_to("close", &m);

    to("send", tmail_to_session_send, &m);
    put(&m.account, "a");
    m.id = UINT64_MAX;
    put(&m.text, "a@x");
    tmail_bufs_push(&m.to, STR("b@x"), A);
    tmail_bufs_push(&m.to, STR("c@x"), A);
    buf_put(&m.raw, (str){"\x00\xff\r\n", 4});
    check_to("send", &m);

    to("credential", tmail_to_session_credential, &m);
    put(&m.account, "a");
    put(&m.text, "hunter2");
    check_to("credential", &m);

    to("retry", tmail_to_session_retry, &m);
    put(&m.account, "a");
    check_to("retry", &m);

    to("search-archive", tmail_to_session_search_archive, &m);
    m.id = 300;
    put(&m.text, "boat");
    check_to("search-archive", &m);

    to("read-archived", tmail_to_session_read_archived, &m);
    m.id = 1;
    m.message = -5;
    check_to("read-archived", &m);

    to("read-archived-big", tmail_to_session_read_archived, &m);
    m.id = 128;
    m.message = INT64_MIN;
    check_to("read-archived-big", &m);
}

static void requests_are_the_rusts_bytes(void) {
    struct tmail_to_session m;
    (void)req(&m, tmail_request_folders);
    check_to("req-folders", &m);

    struct tmail_request *r = req(&m, tmail_request_sync);
    put(&r->folder, "INBOX");
    r->known = (struct tmail_known){.uidvalidity = 7, .low = 1, .high = 9};
    r->count = 50;
    check_to("req-sync", &m);

    r = req(&m, tmail_request_older);
    put(&r->folder, "Sent");
    r->below = UINT32_MAX;
    r->count = 128;
    check_to("req-older", &m);

    r = req(&m, tmail_request_body);
    put(&r->folder, "INBOX");
    r->uid = 16'384;
    r->uidvalidity = 2'000'000'000;
    check_to("req-body", &m);

    r = req(&m, tmail_request_flag);
    put(&r->folder, "INBOX");
    push_u32s(&r->uids, (const uint32_t[]){1, 2, 300}, 3);
    r->flag = tmail_flag_answered;
    r->on = false;
    r->uidvalidity = 1;
    check_to("req-flag", &m);

    r = req(&m, tmail_request_move);
    put(&r->folder, "INBOX");
    put(&r->to, "Trash");
    check_to("req-move", &m);

    r = req(&m, tmail_request_delete);
    put(&r->folder, "Trash");
    push_u32s(&r->uids, (const uint32_t[]){9}, 1);
    r->uidvalidity = 3;
    check_to("req-delete", &m);

    r = req(&m, tmail_request_append);
    put(&r->folder, "Sent");
    put(&r->raw, "Subject: x\r\n\r\nhi\r\n");
    flags(&r->flags);
    r->id = 77;
    r->retry = true;
    check_to("req-append", &m);

    r = req(&m, tmail_request_headers);
    put(&r->folder, "INBOX");
    push_u32s(&r->uids, (const uint32_t[]){5, 6}, 2);
    r->uidvalidity = 4;
    check_to("req-headers", &m);

    r = req(&m, tmail_request_move_back);
    put(&r->folder, "Archive");
    r->uidvalidity = 8;
    r->floor = 100;
    const char *ids[] = {"m1@x", "m2@x"};
    const uint32_t sizes[] = {1234, 0};
    for (size_t i = 0; i < 2; i++) {
        struct tmail_moved_id *moved = DECL_PUSH(r->moved, A);
        buf_init(&moved->id, A);
        put(&moved->id, ids[i]);
        moved->size = sizes[i];
    }
    put(&r->to, "INBOX");
    check_to("req-move-back", &m);

    r = req(&m, tmail_request_tag);
    put(&r->folder, "INBOX");
    push_u32s(&r->uids, (const uint32_t[]){1}, 1);
    put(&r->tag, "work");
    r->on = true;
    r->uidvalidity = 2;
    check_to("req-tag", &m);

    r = req(&m, tmail_request_search);
    put(&r->folder, "INBOX");
    put(&r->query, "tag:work boat");
    check_to("req-search", &m);

    r = req(&m, tmail_request_pop);
    tmail_bufs_push(&r->seen, STR("only"), A);
    tmail_bufs_push(&r->remove, STR("r1"), A);
    tmail_bufs_push(&r->remove, STR("r2"), A);
    r->count = 50;
    r->first_check = true;
    check_to("req-pop", &m);
}

static void folder(struct tmail_folders *list, const char *name, const char *shown, const char *delimiter,
                   enum tmail_folder_role role, bool selectable, uint32_t unread, uint32_t total) {
    struct tmail_folder *f = DECL_PUSH(*list, A);
    tmail_folder_init(f, A);
    put(&f->name, name);
    put(&f->shown, shown);
    if (delimiter != nullptr) {
        f->has_delimiter = true;
        put(&f->delimiter, delimiter);
    }
    f->role = role;
    f->selectable = selectable;
    f->unread = unread;
    f->total = total;
}

static void events_are_the_rusts_bytes(void) {
    struct tmail_from_session m;
    tmail_from_session_init(&m, tmail_from_session_accounts, A);
    tmail_bufs_push(&m.accounts, STR("a"), A);
    tmail_bufs_push(&m.accounts, STR("b"), A);
    check_from("accounts", &m);
    tmail_from_session_init(&m, tmail_from_session_accounts, A);
    check_from("accounts-none", &m);

    struct tmail_event *e = ev(&m, tmail_event_state);
    e->state.kind = tmail_state_connecting;
    check_from("ev-state-connecting", &m);
    e = ev(&m, tmail_event_state);
    e->state.kind = tmail_state_online;
    check_from("ev-state-online", &m);
    e = ev(&m, tmail_event_state);
    e->state.kind = tmail_state_offline;
    put(&e->state.why, "the server didn't answer");
    check_from("ev-state-offline", &m);
    e = ev(&m, tmail_event_state);
    e->state.kind = tmail_state_need_password;
    e->state.refused = true;
    check_from("ev-state-need", &m);

    e = ev(&m, tmail_event_folders);
    folder(&e->folders, "INBOX", "Inbox", "/", tmail_folder_inbox, true, 3, 200);
    folder(&e->folders, "&AOk-t&AOk-", "\xc3\xa9t\xc3\xa9", nullptr, tmail_folder_none, false, 0, 0);
    folder(&e->folders, "Trash", "Trash", ".", tmail_folder_trash, true, 0, 1);
    check_from("ev-folders", &m);

    e = ev(&m, tmail_event_synced);
    put(&e->synced.folder, "INBOX");
    e->synced.uidvalidity = 7;
    e->synced.reset = true;
    header(DECL_PUSH(e->synced.new_headers, A), 10);
    struct tmail_uid_flags *u = DECL_PUSH(e->synced.flags, A);
    *u = (struct tmail_uid_flags){.uid = 3};
    flags(&u->flags);
    u = DECL_PUSH(e->synced.flags, A);
    *u = (struct tmail_uid_flags){.uid = 4};
    e->synced.checked = true;
    e->synced.checked_low = 1;
    e->synced.checked_high = 9;
    e->synced.low = 1;
    e->synced.high = 10;
    e->synced.unread = 2;
    e->synced.total = 10;
    check_from("ev-synced", &m);
    (void)ev(&m, tmail_event_synced);
    check_from("ev-synced-empty", &m);

    e = ev(&m, tmail_event_older);
    put(&e->folder, "INBOX");
    header(DECL_PUSH(e->headers, A), 1);
    header(DECL_PUSH(e->headers, A), 2);
    e->low = 1;
    check_from("ev-older", &m);

    e = ev(&m, tmail_event_body);
    put(&e->folder, "INBOX");
    e->uid = 3;
    buf_put(&e->bytes, (str){"\x00\xff\r\n", 4});
    check_from("ev-body-ok", &m);
    e = ev(&m, tmail_event_body);
    put(&e->folder, "INBOX");
    e->uid = 3;
    e->answer = tmail_answer_gone;
    check_from("ev-body-gone", &m);
    e = ev(&m, tmail_event_body);
    put(&e->folder, "INBOX");
    e->uid = 3;
    e->answer = tmail_answer_failed;
    put(&e->bytes, "offline");
    check_from("ev-body-err", &m);

    e = ev(&m, tmail_event_searched);
    put(&e->folder, "INBOX");
    put(&e->query, "boat");
    header(DECL_PUSH(e->headers, A), 7);
    check_from("ev-searched", &m);

    e = ev(&m, tmail_event_done);
    put(&e->folder, "Trash");
    check_from("ev-done", &m);

    e = ev(&m, tmail_event_moved);
    put(&e->folder, "INBOX");
    e->uidvalidity = 1;
    push_u32s(&e->uids, (const uint32_t[]){1, 2}, 2);
    put(&e->to, "Trash");
    e->to_uidvalidity = 5;
    e->floor = 99;
    check_from("ev-moved", &m);

    e = ev(&m, tmail_event_moved_back);
    put(&e->folder, "Trash");
    put(&e->to, "INBOX");
    push_u32s(&e->uids, (const uint32_t[]){100}, 1);
    e->count = 2;
    check_from("ev-moved-back", &m);

    e = ev(&m, tmail_event_deleted);
    put(&e->folder, "Trash");
    push_u32s(&e->uids, (const uint32_t[]){1}, 1);
    check_from("ev-deleted", &m);

    e = ev(&m, tmail_event_waiting);
    e->count = 130;
    check_from("ev-waiting", &m);

    e = ev(&m, tmail_event_appended);
    put(&e->folder, "Sent");
    e->id = 77;
    check_from("ev-appended", &m);
    e = ev(&m, tmail_event_appended);
    put(&e->folder, "Drafts");
    e->id = 1;
    e->failed = true;
    put(&e->error, "no");
    check_from("ev-appended-err", &m);

    e = ev(&m, tmail_event_headers);
    put(&e->folder, "INBOX");
    check_from("ev-headers", &m);

    e = ev(&m, tmail_event_failed);
    put(&e->what, "listing folders");
    put(&e->error, "offline");
    check_from("ev-failed", &m);

    e = ev(&m, tmail_event_changed);
    put(&e->folder, "INBOX");
    check_from("ev-changed", &m);

    e = ev(&m, tmail_event_popped);
    tmail_bufs_push(&e->popped.new_ids, STR("id1"), A);
    tmail_bufs_push(&e->popped.new_raws, STR("raw"), A);
    tmail_bufs_push(&e->popped.skipped, STR("big"), A);
    tmail_bufs_push(&e->popped.on_server, STR("id1"), A);
    tmail_bufs_push(&e->popped.deleted, STR("old"), A);
    e->popped.more = true;
    check_from("ev-popped", &m);
}

static void answers_are_the_rusts_bytes(void) {
    struct tmail_from_session m;
    tmail_from_session_init(&m, tmail_from_session_sent, A);
    put(&m.account, "a");
    m.id = 3;
    check_from("sent-ok", &m);
    tmail_from_session_init(&m, tmail_from_session_sent, A);
    put(&m.account, "a");
    m.id = 3;
    m.failed = true;
    put(&m.error, "550 no");
    check_from("sent-err", &m);

    tmail_from_session_init(&m, tmail_from_session_found, A);
    m.id = 2;
    struct tmail_found *f = DECL_PUSH(m.found, A);
    tmail_found_init(f, A);
    f->id = 41;
    put(&f->sender, "ann@example.com");
    put(&f->subject, "Boat insurance");
    const char *folders[] = {"INBOX", "Archive"};
    for (size_t i = 0; i < 2; i++) {
        struct tmail_place *p = DECL_PUSH(f->places, A);
        buf_init(&p->account, A);
        buf_init(&p->folder, A);
        put(&p->account, "a");
        put(&p->folder, folders[i]);
        p->still = i == 1;
    }
    check_from("found", &m);
    tmail_from_session_init(&m, tmail_from_session_found, A);
    m.id = 2;
    m.failed = true;
    put(&m.error, "no archive");
    check_from("found-err", &m);

    tmail_from_session_init(&m, tmail_from_session_archived, A);
    m.id = 9;
    put(&m.bytes, "raw");
    check_from("archived", &m);
    tmail_from_session_init(&m, tmail_from_session_archived, A);
    m.id = 9;
    m.answer = tmail_answer_gone;
    check_from("archived-none", &m);
    tmail_from_session_init(&m, tmail_from_session_archived, A);
    m.id = 9;
    m.answer = tmail_answer_failed;
    put(&m.bytes, "gone");
    check_from("archived-err", &m);
}

static bool to_refused(str frame) {
    struct tmail_to_session m;
    bool ok = tmail_relay_decode_to(frame, &m, A);
    tmail_to_session_drop(&m);
    return !ok;
}

static bool from_refused(str frame) {
    struct tmail_from_session m;
    bool ok = tmail_relay_decode_from(frame, &m, A);
    tmail_from_session_drop(&m);
    return !ok;
}

static void what_isnt_a_relay_message_is_refused(void) {
    CHECK(to_refused(STR("")));
    CHECK(from_refused(STR("")));
    // No tenth kind.
    CHECK(to_refused(STR("\x09")));
    CHECK(from_refused(STR("\x05")));
    // A bool is 0 or 1.
    CHECK(from_refused((str){"\x01\x01\x61\x00\x03\x02", 6}));
    // A string that isn't UTF-8.
    CHECK(to_refused(STR("\x01\x01\xff")));
    // A length past the end.
    CHECK(to_refused(STR("\x01\x05\x61")));
    // A u32 in more than five bytes, a u64 in more than ten, and one too big for its last byte.
    CHECK(to_refused(STR("\x03\x01\x61\x01\x80\x80\x80\x80\x80\x01")));
    CHECK(to_refused(STR("\x04\x01\x61\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x01")));
    CHECK(to_refused(STR("\x04\x01\x61\xff\xff\xff\xff\xff\xff\xff\xff\xff\x02")));
    // Cut short anywhere.
    struct buf whole;
    from_hex(frame_of("ev-synced"), &whole);
    for (size_t n = 0; n < whole.len; n++) {
        CHECK(from_refused(str_slice(buf_str(&whole), 0, n)));
    }
    // Bytes after a message are passed over, as postcard's from_bytes does.
    buf_put(&whole, STR("more"));
    CHECK(!from_refused(buf_str(&whole)));
    buf_drop(&whole);
}

int main(void) {
    size_t before = alloc_live();
    what_a_pc_says_is_the_rusts_bytes();
    requests_are_the_rusts_bytes();
    events_are_the_rusts_bytes();
    answers_are_the_rusts_bytes();
    what_isnt_a_relay_message_is_refused();
    CHECK(alloc_live() == before);
    return check_end("relay_test");
}
