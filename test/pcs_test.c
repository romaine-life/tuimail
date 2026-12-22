// The mail from another PC with the first one off (backend plan 5.7): two PCs that hold tuimail's database and the PC
// that only votes, a backend of three in this process under ix/house's simulation. On the first PC, which leads, what
// lay on the house's log from before is brought in, once for both, and a birth's archive is loaded, cut off half-way and
// run again. Then the first PC is off, as a power cut leaves it. The second, over its own line, lists, reads and searches
// all of it, and changes it. The backend's members are ix/language's, for tests (language/test_backend.h).
#include <house.h>
#include <house_backend.h>
#include <language/backend.h>
#include <language/test_backend.h>
#include <platform.h>
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <test_harness.h>
#include <wad.h>
#include <wad_born.h>

#include "../src/brought.h"
#include "archived.h"

#include "tuimail/records.h"
#include "tuimail_old/records.h"

#define PCS_ACCOUNT "you@example.org"

// ---- a PC: its house's member, tuimail's database open on its copy, and its line

struct pcs_pc {
    struct buf dir;
    struct house_host *host; // nullptr once it is off
    struct lang_db *db;
    struct lang_trio *t;
    uint32_t asks_left; // its line fails once these are asked; UINT32_MAX: never
};

static struct pcs_pc pcs[LANG_TRIO_COPIES];

static void pcs_must(enum status s, const struct error *err) {
    if (s != status_ok) {
        fault("pcs_test: %s", err->text);
    }
}

static void pcs_well(enum status s, const struct tmail_err *err) {
    pcs_must(s, &err->e);
}

static void pcs_up(struct pcs_pc *p, struct lang_trio *t, uint32_t at) {
    *p = (struct pcs_pc){.t = t, .asks_left = UINT32_MAX};
    struct buf temp;
    buf_init(&temp, alloc_heap());
    buf_init(&p->dir, alloc_heap());
    platform_temp_dir(&temp);
    char leaf[48];
    (void)snprintf(leaf, sizeof leaf, "tuimail-pcs-%u-%u", (unsigned)platform_process_id(), at);
    platform_path_join(&p->dir, buf_str(&temp), str_from(leaf));
    buf_drop(&temp);
    struct error err;
    (void)platform_dir_remove_all(buf_str(&p->dir), &err);
    pcs_must(platform_dir_create_all(buf_str(&p->dir), &err), &err);
    struct house_host_options o = {.dir = buf_str(&p->dir)};
    static const uint32_t ids[] = {0};
    house_raft_options_default(&o.raft, 0, ids, 1);
    o.raft.heartbeat = 10;
    o.raft.election_min = 20;
    o.raft.election_max = 40;
    pcs_must(house_host_start(alloc_heap(), &o, &p->host, &err), &err);
    const struct lang_db_options options = {.tables = &tmail_rec_records_tables, .backend = &t->of[at].kept};
    pcs_must(lang_db_open(p->host, &options, &p->db, &err), &err);
    pcs_must(tmail_rec_records_declare(p->host, &err), &err);
}

static void pcs_off(struct pcs_pc *p) {
    struct error err;
    pcs_must(lang_db_close(p->db, &err), &err);
    house_host_stop(p->host);
    p->host = nullptr;
    p->db = nullptr;
}

static void pcs_drop(struct pcs_pc *p) {
    if (p->host != nullptr) {
        pcs_off(p);
    }
    struct error err;
    (void)platform_dir_remove_all(buf_str(&p->dir), &err);
    buf_drop(&p->dir);
}

// As ix/roles' carrier does: the bytes to this PC, then to whichever PC leads, until an answer is given.
STATUS static enum status pcs_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer, struct error *err) {
    (void)stop;
    struct pcs_pc *p = ctx;
    struct pcs_pc *to = p;
    if (p->asks_left == 0) {
        error_set(err, "the line is cut");
        return status_failed;
    }
    p->asks_left -= p->asks_left == UINT32_MAX ? 0 : 1;
    for (uint32_t tries = 0; tries < 200; tries++) {
        struct buf why;
        buf_init(&why, alloc_heap());
        enum lang_answer_end end = lang_answer(to->host, ask, answer, &why);
        buf_drop(&why);
        if (end == lang_answer_given) {
            return status_ok;
        }
        if (answer->len > 0) {
            error_set(err, "bytes were given with no answer");
            return status_failed;
        }
        to = &pcs[lang_trio_leads(p->t)];
    }
    error_set(err, "no PC answers");
    return status_failed;
}

static struct tmail_store pcs_store(struct pcs_pc *p) {
    return (struct tmail_store){.line = lang_line_to((struct lang_carrier){.carry = pcs_carry, .ctx = p})};
}

// ---- the archive a birth brought: some letters, one of them long

enum : uint32_t { PCS_LETTERS = 40, PCS_LONG = 7 };

static void pcs_letter(uint32_t i, struct buf *raw) {
    buf_format(raw,
               "From: Ann Lee <ann@example.org>\r\nTo: you@example.org\r\nCc: Bo <bo@example.org>\r\n"
               "Subject: Letter %u\r\nIn-Reply-To: <before-%u@example.org>\r\n\r\nThe boat is moored at pier %u.\r\n",
               i, i, i);
    while (i == PCS_LONG && raw->len < (size_t)600 << 10U) {
        buf_put(raw, STR("made-up lines of a long letter about the boat and its insurance\r\n"));
    }
    buf_put(raw, i == PCS_LONG ? STR("zanzibarquokka\r\n") : STR(""));
}

static void pcs_file(str born, const char *type, struct buf *part) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, born, str_from(type));
    struct error err;
    pcs_must(platform_file_write(buf_str(&path), buf_str(part), &err), &err);
    buf_drop(&path);
    buf_drop(part);
}

// The files genesis's wad writes of them, in born.
static void pcs_born(str born) {
    struct buf messages, bodies, parts;
    struct buf *const all[] = {&messages, &bodies, &parts};
    for (size_t i = 0; i < 3; i++) {
        buf_init(all[i], alloc_heap());
        wad_records_write(STR("tuimail"), 1, STR(""), all[i]);
    }
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    for (uint32_t i = 1; i <= PCS_LETTERS; i++) {
        struct buf raw;
        buf_init(&raw, &arena.allocator);
        pcs_letter(i, &raw);
        const struct tmail_rec_message m = {.account = STR(PCS_ACCOUNT),
                                            .uid = i,
                                            .date = 1546509600 + (int64_t)i,
                                            .from_addr = STR("ann@example.org"),
                                            .to_list = STR("you@example.org, bo@example.org"),
                                            .subject = STR("Letter")};
        struct archived_rows r;
        archived_rows(&arena.allocator, m, buf_str(&raw), &r);
        wad_record_write(r.message.key, 1, r.message.bytes, &messages);
        wad_record_write(r.body.key, 1, r.body.bytes, &bodies);
        for (size_t n = 0; n < r.parts_len; n++) {
            wad_record_write(r.parts[n].key, 1, r.parts[n].bytes, &parts);
        }
    }
    alloc_arena_finish(&arena);
    pcs_file(born, WAD_BORN_TUIMAIL_MESSAGE, &messages);
    pcs_file(born, WAD_BORN_TUIMAIL_BODY, &bodies);
    pcs_file(born, WAD_BORN_TUIMAIL_BODY_PART, &parts);
}

static size_t pcs_finds(struct tmail_store *s, const char *words) {
    struct tmail_founds found = {};
    struct tmail_err err;
    pcs_well(tmail_store_search_archive(s, str_from(words), 200, &found, alloc_heap(), &err), &err);
    size_t n = found.len;
    tmail_founds_drop(&found);
    return n;
}

TEST(the_mail_is_there_from_another_pc_with_the_first_off) {
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    struct lang_trio *b = lang_trio_new(71, &tmail_rec_records_tables, true);
    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_up(&pcs[i], b, i);
    }
    lang_trio_lead(b, 0); // the first leads, so its end is felt
    struct error err;
    struct tmail_err terr;
    struct tmail_store first = pcs_store(&pcs[0]);

    // On the log of before: a message with its body and the folder it is in, and one of the archive.
    struct house_host *log = pcs[0].host;
    pcs_must(tmail_old_records_declare(log, &err), &err);
    uint64_t version = 0;
    str old_raw = STR("From: a@example.org\r\nSubject: Before\r\n\r\nkept from before\r\n");
    pcs_must(tmail_old_folder_put(log, STR("15:" PCS_ACCOUNT "5:INBOX"),
                                  &(struct tmail_old_folder){.account = STR(PCS_ACCOUNT), .name = STR("INBOX"),
                                                             .role = STR("inbox"), .selectable = true, .high = 9},
                                  &version, nullptr, &err),
             &err);
    for (uint32_t uid = 1; uid <= 2; uid++) {
        struct buf key, place, order;
        buf_init(&key, alloc_heap());
        buf_init(&place, alloc_heap());
        buf_init(&order, alloc_heap());
        str inbox = STR("INBOX");
        tmail_key(&key, STR(PCS_ACCOUNT), &inbox, &uid);
        tmail_orders(STR(PCS_ACCOUNT), inbox, 0, uid, &place, &order);
        version = 0;
        pcs_must(tmail_old_message_put(log, buf_str(&key),
                                       &(struct tmail_old_message){.account = STR(PCS_ACCOUNT), .folder = inbox,
                                                                   .uid = uid, .subject = STR("Before"),
                                                                   .place = buf_str(&place),
                                                                   .account_order = buf_str(&order)},
                                       &version, nullptr, &err),
                 &err);
        version = 0;
        pcs_must(tmail_old_body_put(log, buf_str(&key),
                                    &(struct tmail_old_body){.raw = old_raw, .size = old_raw.len}, &version, nullptr,
                                    &err),
                 &err);
        buf_drop(&order);
        buf_drop(&place);
        buf_drop(&key);
    }
    struct tmail_log_brought what;
    pcs_must(tmail_bring_log(log, &first.line, &what, &err), &err);
    CHECK(!what.done && what.on == 5 && what.put == 5);
    // Removed since, it isn't brought back: by this PC again, or by the other.
    const uint32_t two = 2;
    pcs_well(tmail_store_remove(&first, STR(PCS_ACCOUNT), STR("INBOX"), &two, 1, &terr), &terr);
    pcs_must(tmail_bring_log(log, &first.line, &what, &err), &err);
    CHECK(what.done && what.on == 0);

    // A birth's archive: the load cut off after some asks, then run again from the start, each message put once.
    struct buf born;
    buf_init(&born, alloc_heap());
    platform_path_join(&born, buf_str(&pcs[0].dir), STR("born"));
    pcs_must(platform_dir_create_all(buf_str(&born), &err), &err);
    pcs_born(buf_str(&born));
    size_t half = 0, rest = 0;
    pcs[0].asks_left = 5;
    CHECK(tmail_born_over(&first.line, buf_str(&born), &half, &err) == status_failed);
    pcs[0].asks_left = UINT32_MAX;
    pcs_must(tmail_born_over(&first.line, buf_str(&born), &rest, &err), &err);
    CHECK(half > 0 && rest > 0 && half + rest == 2 * PCS_LETTERS + 3); // the long one's three parts
    pcs_must(tmail_born_over(&first.line, buf_str(&born), &rest, &err), &err);
    CHECK(rest == 0); // the files are gone
    buf_drop(&born);

    // The first PC off: its member says nothing to the others.
    pcs_off(&pcs[0]);
    lang_trio_off(b, 0);
    CHECK(lang_trio_leads(b) == 1U);

    // On the second PC: what was there, and changed.
    struct tmail_store second = pcs_store(&pcs[1]);
    struct tmail_messages list = {};
    pcs_well(tmail_store_messages(&second, STR(PCS_ACCOUNT), STR("INBOX"), 10, &list, alloc_heap(), &terr), &terr);
    CHECK(list.len == 1 && list.items[0].uid == 1);
    tmail_messages_drop(&list);
    pcs_well(tmail_store_messages(&second, STR(PCS_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), PCS_LETTERS + 1, &list,
                                  alloc_heap(), &terr),
             &terr);
    CHECK(list.len == PCS_LETTERS && list.items[0].uid == PCS_LETTERS && list.items[0].preview.len > 0);
    tmail_messages_drop(&list);
    CHECK(pcs_finds(&second, "ann moored") == PCS_LETTERS && pcs_finds(&second, "zanzibar*") == 1 &&
          pcs_finds(&second, "pier 12") == 1 && pcs_finds(&second, "kayak") == 0);
    struct tmail_message m;
    bool found = false;
    pcs_well(tmail_store_message(&second, STR(PCS_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), PCS_LONG, &m, &found,
                                 alloc_heap(), &terr),
             &terr);
    CHECK(found);
    if (found) {
        // What its parse adds: what it answers, and To and Cc apart.
        CHECK(str_eq(buf_str(&m.summary.in_reply_to), STR("before-7@example.org")) &&
              str_find(buf_str(&m.summary.to), STR("bo@")) == m.summary.to.len);
        tmail_message_drop(&m);
    }
    struct buf raw, want;
    buf_init(&raw, alloc_heap());
    buf_init(&want, alloc_heap());
    pcs_letter(PCS_LONG, &want);
    pcs_well(tmail_store_body(&second, STR(PCS_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), PCS_LONG, &raw, &found, &terr),
             &terr);
    CHECK(found && str_eq(buf_str(&raw), buf_str(&want)));
    buf_drop(&want);
    buf_drop(&raw);
    const struct tmail_flags none = {};
    uint32_t uid = 0;
    pcs_well(tmail_store_add_local(&second, STR(PCS_ACCOUNT), STR("Drafts"), old_raw, &none, &uid, &terr), &terr);
    CHECK(uid == 1);

    for (uint32_t i = 0; i < LANG_TRIO_COPIES; i++) {
        pcs_drop(&pcs[i]);
    }
    lang_trio_drop(b);
    (void)sqlite3_shutdown();
}
