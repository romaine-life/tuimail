// The mail tuimail's old session kept comes in whole from a copy of its sealed store, laid for ix's start, and what can't
// be opened is refused, never read wrong. test/session_store is a made-up store, copied while it was open, sealed as SQLCipher 4
// does with the key 01 02 .. 20: 70 letters (session_letter); 2 is bulk mail, 3 is in no account, 1 in two accounts, and
// 6 and that 1 left INBOX are in its log alone. sign-ins.db beside it is another, without mail: the made-up sign-ins of two
// accounts, the second's longer than a page, and one that was signed out. refused.db has two, one under a name too long
// for ix's secrets.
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

static const unsigned char sign_ins_db[] = {
#embed "session_store/sign-ins.db"
};
static const unsigned char refused_db[] = {
#embed "session_store/refused.db"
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

static void put_file(str path, const unsigned char *bytes, size_t len) {
    struct error err;
    CHECK(platform_file_write(path, (str){(const char *)bytes, len}, &err) == status_ok);
}

// A copy laid at dir for ix's start; and the one with mail, its log beside it.
static void lay_alone(str dir, const unsigned char *db, size_t len) {
    struct error err;
    struct buf path;
    buf_init(&path, alloc_heap());
    CHECK(platform_dir_create_all(dir, &err) == status_ok);
    platform_path_join(&path, dir, STR("session.db"));
    put_file(buf_str(&path), db, len);
    buf_drop(&path);
}

static void lay(str dir, const unsigned char *db, size_t len) {
    lay_alone(dir, db, len);
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, dir, STR("session.db-wal"));
    put_file(buf_str(&path), session_log, sizeof session_log);
    buf_drop(&path);
}

// A house that goes away after so many asks.
static size_t asks_left;

STATUS static enum status asks_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer, struct error *err) {
    (void)ctx, (void)stop;
    struct buf why;
    buf_init(&why, alloc_heap());
    const bool given = asks_left > 0 && lang_answer(alone.host, ask, answer, &why) == lang_answer_given;
    asks_left -= asks_left > 0 ? 1 : 0;
    buf_drop(&why);
    if (!given) {
        error_set(err, "home went away");
    }
    return given ? status_ok : status_failed;
}

// A copy laid for ix's start, home gone at each ask in turn: it goes on until all is in, and isn't read again. One that
// can't be read is moved aside, not tried for ever.
static void laid_for_a_start(const uint8_t key[static 32], const unsigned char *torn) {
    struct buf dir, aside, path;
    buf_init(&dir, alloc_heap());
    platform_path_join(&dir, buf_str(&alone.own), STR(TMAIL_SESSION_LAID));
    buf_init(&aside, alloc_heap());
    buf_format(&aside, "%.*s-refused", (int)dir.len, dir.ptr);
    buf_init(&path, alloc_heap());
    platform_path_join(&path, buf_str(&dir), STR("session.db"));
    struct lang_told told = LANG_TOLD_INIT;
    const struct lang_line line = lang_line_to((struct lang_carrier){.carry = asks_carry, .told = &told});
    struct error err;
    CHECK(tmail_session_laid(&line, buf_str(&dir), key, nullptr, &err) == status_ok); // none is laid
    lay(buf_str(&dir), session_db, sizeof session_db);
    size_t tries = 0;
    for (asks_left = 0; tmail_session_laid(&line, buf_str(&dir), key, nullptr, &err) != status_ok; asks_left = ++tries) {
        CHECK(tries < 100 && platform_is_file(buf_str(&path)));
    }
    struct tmail_session_brought got;
    CHECK(tries > 1 && tmail_session_bring(&line, buf_str(&path), key, &got, &err) == status_ok && got.before);
    CHECK(got.read == SESSION_LETTERS && got.kept == SESSION_LETTERS - 2);
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    lay(buf_str(&dir), torn, sizeof session_db);
    asks_left = 100;
    CHECK(tmail_session_laid(&line, buf_str(&dir), key, nullptr, &err) == status_ok);
    CHECK(!platform_is_dir(buf_str(&dir)) && platform_is_dir(buf_str(&aside)));
    buf_drop(&path);
    buf_drop(&aside);
    buf_drop(&dir);
}

// Home, as the sign-ins are put: it can't be asked the first time.
static size_t asked;

STATUS static enum status takes(struct secrets_brought *all, size_t count, str version, struct error *err) {
    (void)version;
    if (asked++ == 0) {
        error_set(err, "home can't be asked");
        return status_failed;
    }
    struct buf second;
    buf_init(&second, alloc_heap());
    for (int i = 0; i < 230; i++) {
        buf_format(&second, "made-up-refresh-token-%04d.", i);
    }
    EXPECT(count == 2);
    for (size_t i = 0; i < count; i++) {
        const bool me = str_eq(all[i].name, STR("tuimail/refresh-token/you@example.org"));
        EXPECT(me || str_eq(all[i].name, STR("tuimail/refresh-token/work@example.com")));
        EXPECT(str_eq(all[i].value, me ? STR("made-up-refresh-token-one") : buf_str(&second)) && all[i].over);
        all[i].came = secrets_came_taken;
    }
    buf_drop(&second);
    return status_ok;
}

STATUS static enum status takes_one(struct secrets_brought *all, size_t count, str version, struct error *err) {
    (void)version, (void)err;
    EXPECT(count == 1 && str_eq(all[0].name, STR("tuimail/refresh-token/you@example.org")));
    all[0].came = secrets_came_taken;
    return status_ok;
}

// A store's sign-ins become ix's, whole; until they are its copy stays, and what says that they go over ix's own. One that
// ix can't keep is nowhere else: its copy is put aside, never removed.
TEST(the_sessions_sign_ins_come_in_before_its_copy_goes) {
    struct tmail_store s;
    alone_store(&s);
    struct error err;
    struct buf dir, over;
    buf_init(&dir, alloc_heap());
    platform_path_join(&dir, buf_str(&alone.own), STR(TMAIL_SESSION_LAID));
    lay_alone(buf_str(&dir), sign_ins_db, sizeof sign_ins_db);
    buf_init(&over, alloc_heap());
    platform_path_join(&over, buf_str(&dir), STR("over"));
    put_file(buf_str(&over), sign_ins_db, 0);
    uint8_t key[32];
    for (size_t i = 0; i < sizeof key; i++) {
        key[i] = (uint8_t)(i + 1);
    }
    CHECK(tmail_session_laid(&s.line, buf_str(&dir), key, takes, &err) == status_failed);
    CHECK(platform_is_file(buf_str(&over)));
    CHECK(tmail_session_laid(&s.line, buf_str(&dir), key, takes, &err) == status_ok && asked == 2);
    CHECK(!platform_is_dir(buf_str(&dir)));
    lay_alone(buf_str(&dir), refused_db, sizeof refused_db);
    CHECK(tmail_session_laid(&s.line, buf_str(&dir), key, takes_one, &err) == status_ok);
    buf_clear(&over);
    buf_format(&over, "%.*s-refused/session.db", (int)dir.len, dir.ptr);
    CHECK(!platform_is_dir(buf_str(&dir)) && platform_is_file(buf_str(&over)));
    buf_drop(&over);
    buf_drop(&dir);
    alone_end();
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
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_failed && got.read == 0);
    key[31] ^= 1U;

    // A log that isn't whole isn't passed over.
    unsigned char bent[sizeof session_log];
    memcpy(bent, session_log, sizeof bent);
    bent[17] ^= 1U;
    put_file(buf_str(&log), bent, sizeof bent);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_failed && got.read == 0);
    put_file(buf_str(&log), session_log, sizeof session_log);

    // Whole, from a copy laid for ix's start, and a second time nothing more.
    unsigned char *torn = ALLOC(alloc_heap(), unsigned char, sizeof session_db);
    memcpy(torn, session_db, sizeof session_db);
    torn[sizeof session_db / 2] ^= 1U;
    laid_for_a_start(key, torn);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_ok && got.put == 0 && !got.refused);
    CHECK(got.read == SESSION_LETTERS && got.bulk == 1 && got.unplaced == 1 && got.kept == SESSION_LETTERS - 2 && got.logged);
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

    // Two copies of one store may differ in the log alone: the other isn't taken for the one that is in.
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_ok && got.before);
    CHECK(platform_file_remove(buf_str(&log), &err) == status_ok);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_ok && !got.before && !got.logged);

    // A copy with one byte changed is refused where it is.
    buf_clear(&log);
    buf_format(&log, "%.*s-taken", (int)path.len, path.ptr); // what says it is in
    CHECK(platform_file_remove(buf_str(&log), &err) == status_ok);
    put_file(buf_str(&path), torn, sizeof session_db);
    CHECK(tmail_session_bring(&s.line, buf_str(&path), key, &got, &err) == status_failed);
    ALLOC_DROP(alloc_heap(), torn, sizeof session_db);
    buf_drop(&path);
    buf_drop(&log);
    alone_end();
}
