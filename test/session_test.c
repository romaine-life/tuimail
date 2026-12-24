// The mail tuimail's old session kept comes in whole from a copy of its sealed store, and what can't be opened is
// refused, never read wrong. test/session_store is a made-up store, copied while it was open, sealed as SQLCipher 4
// does with the key 01 02 .. 20: 70 letters (session_letter); 2 is bulk mail, 3 is in no account, 1 in two accounts, and
// 6 and that 1 left INBOX are in its log alone.
#include <platform/file.h>
#include <test_harness.h>

#include "../src/bring.h"
#include "alone.h"

static const unsigned char session_db[] = {
#embed "session_store/session.db"
};
static const unsigned char session_log[] = {
#embed "session_store/session.db-wal"
};

enum : uint32_t { SESSION_LETTERS = 70 };
#define SESSION_ME STR("you@example.org")
#define SESSION_WORK STR("work@example.com")

static void session_letter(uint32_t i, struct buf *raw) {
    buf_format(raw, "From: sender%u@example.org\r\nTo: you@example.org\r\nSubject: Letter %u\r\nMessage-ID: <%u@example.org>\r\n\r\n",
               i, i, i);
    size_t want = i == 4 ? 20'000 : i == 7 ? 9000 : 300;
    for (uint32_t line = 0; raw->len < want; line++) {
        buf_format(raw, "line %u of letter %u, which nobody wrote\r\n", line, i);
    }
}

static void said(str text) {
    (void)text;
}

static void put_file(str path, const unsigned char *bytes, size_t len) {
    struct error err;
    CHECK(platform_file_write(path, (str){(const char *)bytes, len}, &err) == status_ok);
}

TEST(the_sessions_archive_comes_in_whole_or_is_refused) {
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    struct tmail_store s;
    alone_store(&s);
    struct buf path, log;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, buf_str(&alone.own), STR("session.db"));
    buf_init(&log, alloc_heap());
    buf_format(&log, "%.*s-wal", (int)path.len, path.ptr);
    put_file(buf_str(&path), session_db, sizeof session_db);
    put_file(buf_str(&log), session_log, sizeof session_log);
    uint8_t key[32];
    for (size_t i = 0; i < sizeof key; i++) {
        key[i] = (uint8_t)(i + 1);
    }
    struct tmail_session_brought got;
    struct error err;

    // Another key opens nothing.
    key[31] ^= 1U;
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, said, &got, &err) == status_failed && got.read == 0);
    key[31] ^= 1U;

    // A log that isn't whole isn't passed over.
    unsigned char bent[sizeof session_log];
    memcpy(bent, session_log, sizeof bent);
    bent[17] ^= 1U;
    put_file(buf_str(&log), bent, sizeof bent);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, said, &got, &err) == status_failed && got.read == 0);
    put_file(buf_str(&log), session_log, sizeof session_log);

    // Whole, and a second time nothing more.
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, said, &got, &err) == status_ok);
    CHECK(got.read == SESSION_LETTERS && got.bulk == 1 && got.unplaced == 1 && got.kept == SESSION_LETTERS - 2 && got.logged);
    CHECK(got.put == SESSION_LETTERS - 1);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, said, &got, &err) == status_ok && got.put == 0);
    for (uint32_t i = 1; i <= SESSION_LETTERS; i++) {
        struct buf want, is;
        buf_init(&want, alloc_heap());
        buf_init(&is, alloc_heap());
        session_letter(i, &want);
        bool found = false;
        struct tmail_err terr;
        CHECK(tmail_store_body(&s, SESSION_ME, STR(TMAIL_ARCHIVE_FOLDER), i, &is, &found, &terr) == status_ok);
        CHECK(i == 2 || i == 3 ? !found : found && str_eq(buf_str(&is), buf_str(&want)));
        buf_drop(&want);
        buf_drop(&is);
    }
    struct tmail_message m;
    struct tmail_err terr;
    bool found = false;
    CHECK(tmail_store_message(&s, SESSION_WORK, STR(TMAIL_ARCHIVE_FOLDER), 1, &m, &found, alloc_heap(), &terr) ==
          status_ok);
    CHECK(found);
    tmail_message_drop(&m);
    CHECK(tmail_store_message(&s, SESSION_ME, STR(TMAIL_ARCHIVE_FOLDER), 5, &m, &found, alloc_heap(), &terr) ==
          status_ok);
    CHECK(found && str_eq(buf_str(&m.summary.from.name), STR("Lee, \"Ann\"")) &&
          str_eq(buf_str(&m.summary.from.addr), STR("ann@example.org")));
    tmail_message_drop(&m);

    // A copy with one byte changed is refused where it is.
    CHECK(platform_file_remove(buf_str(&log), &err) == status_ok);
    unsigned char *torn = ALLOC(alloc_heap(), unsigned char, sizeof session_db);
    memcpy(torn, session_db, sizeof session_db);
    torn[sizeof session_db / 2] ^= 1U;
    put_file(buf_str(&path), torn, sizeof session_db);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, said, &got, &err) == status_failed);
    ALLOC_DROP(alloc_heap(), torn, sizeof session_db);
    buf_drop(&path);
    buf_drop(&log);
    alone_end();
}
