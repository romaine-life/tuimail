// What the mail costs on disk (backend plan 5.7): tuimail's database on a backend of three real members, each a
// house_host over files of its own, two with a copy on this disk, their datagrams handed over in this process. Made-up
// letters of the archive's sizes (most under 100 KB, one in eight with an attachment, a few of megabytes) are loaded as a
// birth's files. Said in the test's output: how fast they load, the database's size and what of it the words are, how
// long a page, a letter and a search take, and how long a PC that was off, and one that lost its copy, takes to catch up.
// At night only.
#include <house.h>
#include <house_backend.h>
#include <language/backend.h>
#include <platform/core.h>
#include <platform/file.h>
#include <platform/text.h>
#include <platform/thread.h>
#include <platform/usage.h>
#include <retry.h>
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <test_harness.h>
#include <wad.h>
#include <wad_born.h>

#include "archived.h"

#include "tuimail/records.h"

enum : uint32_t { SZ_PCS = HOUSE_BACKEND_MEMBERS, SZ_COPIES = 2, SZ_WORDS = 50000 };
enum : uint32_t { SZ_LETTERS = 15000, SZ_AT_ONCE = 250 };
#define SZ_ACCOUNT "you@example.org"

static void sz_must(enum status s, const char *what, const struct error *err) {
    if (s != status_ok) {
        fault("size_test: %s: %s", what, err->text);
    }
}

// ---- the PCs

struct sz_pc {
    uint32_t id;
    struct buf dir;
    struct house_dbs_files files;
    struct house_dbs *dbs; // nullptr on the one that votes
    struct lang_backend kept;
    struct house_host *host;      // the backend's member's; nullptr while the PC is off
    struct house_backend *member; // its thread's
    struct house_host *asks;      // the one whose thread answers calls
    struct lang_db *db;
};

static struct sz_pc sz_pcs[SZ_PCS];
static struct platform_mutex sz_lock = PLATFORM_MUTEX_INIT; // a PC's host, against a send as it ends; and what is answered
static struct retry_ready *sz_moved;
static struct retry_stop *sz_stop;

static void sz_send(void *ctx, uint32_t to, str bytes) {
    const struct sz_pc *from = ctx;
    platform_mutex_lock(&sz_lock);
    if (sz_pcs[to].host != nullptr) {
        house_host_receive(sz_pcs[to].host, from->id, bytes);
    }
    platform_mutex_unlock(&sz_lock);
}

static bool sz_applied(void *ctx, uint64_t index, str entry) {
    (void)ctx, (void)index, (void)entry;
    return true;
}

static void sz_told(void *ctx, bool bad, str words) {
    const struct sz_pc *p = ctx;
    (void)fprintf(stderr, "  PC %u%s: %.*s\n", p->id, bad ? " (bad)" : "", (int)words.len, words.ptr);
}

static struct house_raft_options sz_raft; // of the member that starts

static void *sz_start(void *ctx, uint32_t id, struct house_io *io) {
    (void)id;
    struct sz_pc *p = ctx;
    p->member = house_backend_start(
        alloc_heap(), io,
        &(struct house_backend_options){.raft = sz_raft, .dbs = p->dbs, .tell = sz_told, .tell_ctx = p});
    return p;
}

static void sz_receive(void *member, uint32_t from, str bytes) {
    house_backend_receive(((struct sz_pc *)member)->member, from, bytes);
}

static void sz_ring(void *member) {
    house_backend_ring(((struct sz_pc *)member)->member);
}

static void sz_disk_done(void *member, uint64_t ticket) {
    house_backend_disk_done(((struct sz_pc *)member)->member, ticket);
}

static void sz_ended(void *member) {
    house_backend_stop(((struct sz_pc *)member)->member);
}

struct sz_asked {
    void (*fn)(void *arg, const struct house_dbs *dbs);
    void *arg;
    struct house_newest_read read;
    struct house_change change;
    struct house_change_answer *answer;
    struct buf *why;
    enum status st;
    struct error err;
    bool done; // under sz_lock
};

static void sz_done(struct sz_asked *q) {
    platform_mutex_lock(&sz_lock);
    q->done = true;
    platform_mutex_unlock(&sz_lock);
    retry_ready_tell(sz_moved);
}

static bool sz_is_done(void *ctx) {
    platform_mutex_lock(&sz_lock);
    bool done = ((const struct sz_asked *)ctx)->done;
    platform_mutex_unlock(&sz_lock);
    return done;
}

static void sz_call_on(void *ctx, void *member) {
    const struct sz_asked *q = ctx;
    q->fn(q->arg, ((const struct sz_pc *)member)->dbs);
}

STATUS static enum status sz_call(void *ctx, void (*fn)(void *arg, const struct house_dbs *dbs), void *arg,
                                  struct error *err) {
    struct sz_asked q = {.fn = fn, .arg = arg};
    return house_host_member_call(((struct sz_pc *)ctx)->host, sz_call_on, &q, err);
}

static void sz_read_done(void *ctx, const struct house_dbs *dbs) {
    struct sz_asked *q = ctx;
    if (dbs != nullptr) {
        q->fn(q->arg, dbs);
        q->st = status_ok;
    } else {
        error_set(&q->err, "the member has ended");
    }
    sz_done(q);
}

static void sz_read_on(void *ctx, void *member) {
    struct sz_asked *q = ctx;
    if (house_backend_read(((struct sz_pc *)member)->member, &q->read, &q->err) != status_ok) {
        sz_done(q);
    }
}

static void sz_withdraw_on(void *ctx, void *member) {
    struct sz_asked *q = ctx;
    (void)house_backend_read_withdraw(((struct sz_pc *)member)->member, &q->read, &q->err);
}

STATUS static enum status sz_read(void *ctx, void (*fn)(void *arg, const struct house_dbs *dbs), void *arg,
                                  uint64_t at_least, uint64_t limit_ms, struct retry_stop *stop, struct error *err) {
    struct sz_pc *p = ctx;
    struct sz_asked q = {.fn = fn, .arg = arg, .st = status_failed};
    q.read = (struct house_newest_read){.at_least = at_least, .done = sz_read_done, .ctx = &q};
    if (house_host_member_call(p->host, sz_read_on, &q, err) != status_ok) {
        return status_failed;
    }
    if (retry_ready_wait(sz_moved, STR("a read"), limit_ms, stop, sz_is_done, &q, err) != status_ok) {
        (void)house_host_member_call(p->host, sz_withdraw_on, &q, err);
    }
    if (q.st != status_ok) {
        *err = q.err;
    }
    return q.st;
}

static void sz_change_done(void *ctx, const struct house_change_answer *answer) {
    struct sz_asked *q = ctx;
    buf_put(q->why, answer->why);
    *q->answer = *answer;
    q->answer->why = buf_str(q->why);
    q->st = status_ok;
    sz_done(q);
}

static void sz_change_on(void *ctx, void *member) {
    struct sz_asked *q = ctx;
    if (house_backend_change(((struct sz_pc *)member)->member, &q->change, &q->err) != status_ok) {
        sz_done(q);
    }
}

STATUS static enum status sz_change(void *ctx, str database, const struct house_change_id *id, bool for_good,
                                    int (*run)(sqlite3 *sql, uint64_t number, struct buf *gives, void *arg), void *arg,
                                    struct house_change_answer *answer, struct buf *gives, struct buf *why,
                                    struct error *err) {
    struct sz_pc *p = ctx;
    struct sz_asked q = {.answer = answer, .why = why, .st = status_failed};
    q.change = (struct house_change){.database = database, .id = *id, .run = run, .arg = arg, .gives = gives,
                                     .done = sz_change_done, .ctx = &q, .for_good = for_good};
    if (house_host_member_call(p->host, sz_change_on, &q, err) != status_ok ||
        retry_ready_wait(sz_moved, STR("a change"), retry_no_limit, sz_stop, sz_is_done, &q, err) != status_ok) {
        return status_failed;
    }
    if (q.st != status_ok) {
        *err = q.err;
    }
    return q.st;
}

// The PC up on its files, or on none, and a host for its calls when it answers any.
static void sz_up(struct sz_pc *p, bool fresh, bool answers) {
    static const uint32_t ids[SZ_PCS] = {0, 1, 2};
    static const struct house_member_ops ops = {.start = sz_start, .receive = sz_receive, .ring = sz_ring,
                                                .disk_done = sz_disk_done, .stop = sz_ended};
    struct error err;
    house_backend_raft_options(p->id, ids, SZ_PCS, &sz_raft);
    sz_raft.ctx = p;
    sz_raft.apply = sz_applied;
    sz_raft.new_here = fresh;
    sz_raft.log_alone = p->id >= SZ_COPIES;
    if (p->id < SZ_COPIES) {
        struct buf dir;
        buf_init(&dir, alloc_heap());
        platform_path_join(&dir, buf_str(&p->dir), STR("db"));
        sz_must(house_dbs_on_disk(alloc_heap(), buf_str(&dir), &p->files, &err), "a PC's disk", &err);
        buf_drop(&dir);
        sz_must(house_dbs_open(alloc_heap(), &p->files, &p->kept.database, 1, &p->dbs, &err), "its copy", &err);
    }
    const struct house_host_options h = {
        .dir = buf_str(&p->dir), .raft = sz_raft, .ops = &ops, .ops_ctx = p, .send = sz_send, .send_ctx = p};
    struct house_host *host = nullptr;
    sz_must(house_host_start(alloc_heap(), &h, &host, &err), "its member", &err);
    platform_mutex_lock(&sz_lock);
    p->host = host;
    platform_mutex_unlock(&sz_lock);
    if (!answers) {
        return;
    }
    struct buf dir;
    buf_init(&dir, alloc_heap());
    platform_path_join(&dir, buf_str(&p->dir), STR("asks"));
    struct house_host_options o = {.dir = buf_str(&dir)};
    static const uint32_t alone[] = {0};
    house_raft_options_default(&o.raft, 0, alone, 1);
    o.raft.heartbeat = 10;
    o.raft.election_min = 20;
    o.raft.election_max = 40;
    sz_must(house_host_start(alloc_heap(), &o, &p->asks, &err), "its calls", &err);
    buf_drop(&dir);
}

static void sz_open(struct sz_pc *p) {
    struct error err;
    const struct lang_db_options options = {.tables = &tmail_rec_records_tables, .backend = &p->kept};
    for (uint32_t tries = 0; lang_db_open(p->asks, &options, &p->db, &err) != status_ok; tries++) {
        if (tries == 6000) {
            sz_must(status_failed, "its database", &err);
        }
        (void)retry_pause(sz_stop, 100);
    }
    sz_must(tmail_rec_records_declare(p->asks, &err), "its tables", &err);
}

static void sz_off(struct sz_pc *p) {
    struct error err;
    if (p->db != nullptr) {
        sz_must(lang_db_close(p->db, &err), "its database closes", &err);
        p->db = nullptr;
    }
    if (p->asks != nullptr) {
        house_host_stop(p->asks);
        p->asks = nullptr;
    }
    platform_mutex_lock(&sz_lock);
    struct house_host *host = p->host;
    p->host = nullptr;
    platform_mutex_unlock(&sz_lock);
    if (host != nullptr) {
        house_host_stop(host);
    }
    if (p->dbs != nullptr) {
        house_dbs_close(p->dbs);
        p->dbs = nullptr;
        house_dbs_on_disk_free(&p->files);
    }
}

static uint64_t sz_longest; // the ms of the longest ask since a load began

// As ix/roles' carrier does: to this PC, then to the other, until one gives an answer.
STATUS static enum status sz_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer, struct error *err) {
    (void)stop;
    const struct sz_pc *first = ctx;
    for (uint32_t tries = 0; tries < 600; tries++) {
        const struct sz_pc *to = &sz_pcs[(first->id + tries) % SZ_COPIES];
        if (to->db != nullptr) {
            struct buf why;
            buf_init(&why, alloc_heap());
            uint64_t began = platform_timer_ms();
            enum lang_answer_end end = lang_answer(to->asks, ask, answer, &why);
            uint64_t ms = platform_timer_ms() - began;
            sz_longest = ms > sz_longest ? ms : sz_longest;
            buf_drop(&why);
            if (end == lang_answer_given) {
                return status_ok;
            }
            if (answer->len > 0) {
                error_set(err, "bytes were given with no answer");
                return status_failed;
            }
        }
        (void)retry_pause(sz_stop, 50);
    }
    error_set(err, "no PC answers");
    return status_failed;
}

// ---- how far each has come

struct sz_far {
    uint64_t changed;
    bool serves;
};

static void sz_far_on(void *ctx, void *member) {
    struct sz_far *f = ctx;
    const struct sz_pc *p = member;
    f->serves = house_backend_serves(p->member);
    f->changed = house_dbs_changed(p->dbs, p->kept.database.name);
}

static struct sz_far sz_far(struct sz_pc *p) {
    struct sz_far f = {};
    struct error err;
    sz_must(house_host_member_call(p->host, sz_far_on, &f, &err), "how far a PC is", &err);
    return f;
}

// The ms since began until PC b has all that a has.
static uint64_t sz_level(struct sz_pc *a, struct sz_pc *b, uint64_t began) {
    struct sz_far x, y;
    do {
        (void)retry_pause(sz_stop, 50);
        x = sz_far(a);
        y = sz_far(b);
    } while (!y.serves || y.changed != x.changed);
    return platform_timer_ms() - began;
}

// The bytes of the files in a PC's folder, not of those in folders under it.
static uint64_t sz_folder(const struct sz_pc *p) {
    struct buf path;
    buf_init(&path, alloc_heap());
    struct platform_buf_list names;
    platform_buf_list_init(&names, alloc_heap());
    struct error err;
    uint64_t bytes = 0;
    sz_must(platform_dir_list(buf_str(&p->dir), &names, &err), "a folder", &err);
    for (size_t i = 0; i < names.len; i++) {
        uint64_t size = 0;
        buf_clear(&path);
        platform_path_join(&path, buf_str(&p->dir), buf_str(&names.items[i]));
        if (platform_is_file(buf_str(&path)) && platform_file_size(buf_str(&path), &size, &err) == status_ok) {
            bytes += size;
        }
    }
    platform_buf_list_drop(&names);
    buf_drop(&path);
    return bytes;
}

// ---- the pages of the database, and of each of its tables: what dropping one frees, taken back

enum : int { SZ_TABLES = 40 };
struct sz_pages {
    int64_t all, page;
};

static int64_t sz_number(sqlite3 *sql, const char *text) {
    sqlite3_stmt *stmt = nullptr;
    int64_t n = -1;
    if (sqlite3_prepare_v2(sql, text, -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        n = sqlite3_column_int64(stmt, 0);
    }
    (void)sqlite3_finalize(stmt);
    return n;
}

// What dropping the table frees.
static int64_t sz_frees(sqlite3 *sql, const char *table) {
    char text[200];
    (void)snprintf(text, sizeof text, "DROP TABLE \"%s\"", table);
    int64_t before = sz_number(sql, "PRAGMA freelist_count");
    int64_t freed = 0;
    if (sqlite3_exec(sql, "SAVEPOINT size", nullptr, nullptr, nullptr) == SQLITE_OK) {
        if (sqlite3_exec(sql, text, nullptr, nullptr, nullptr) == SQLITE_OK) {
            freed = sz_number(sql, "PRAGMA freelist_count") - before;
        }
        (void)sqlite3_exec(sql, "ROLLBACK TO size; RELEASE size", nullptr, nullptr, nullptr);
    }
    return freed;
}

static void sz_pages_on(void *arg, const struct house_dbs *dbs) {
    struct sz_pages *p = arg;
    sqlite3 *sql = house_dbs_sql(dbs, sz_pcs[1].kept.database.name);
    p->page = sz_number(sql, "PRAGMA page_size");
    p->all = sz_number(sql, "PRAGMA page_count");
    char names[SZ_TABLES][80];
    int count = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(sql, "SELECT name FROM sqlite_schema WHERE type = 'table'", -1, &stmt, nullptr) == SQLITE_OK) {
        while (count < SZ_TABLES && sqlite3_step(stmt) == SQLITE_ROW) {
            (void)snprintf(names[count++], sizeof names[0], "%s", (const char *)sqlite3_column_text(stmt, 0));
        }
    }
    (void)sqlite3_finalize(stmt);
    for (int i = 0; i < count; i++) {
        int64_t kb = sz_frees(sql, names[i]) * p->page / 1024;
        if (kb >= 1024) {
            (void)fprintf(stderr, "size_test: the table %s with its indexes is %lld MB\n", names[i], (long long)kb / 1024);
        }
    }
}

// ---- the letters: made-up words, a few often and most seldom (Zipf's), as text and as HTML, and what is attached

static uint64_t sz_seed;
static double *sz_cumulative;

static uint64_t sz_next(void) {
    sz_seed ^= sz_seed << 13U;
    sz_seed ^= sz_seed >> 7U;
    sz_seed ^= sz_seed << 17U;
    return sz_seed;
}

static void sz_word(uint64_t rank, struct buf *out) {
    uint64_t x = rank * 2654435761U + 12345U;
    for (size_t i = 0, len = 2 + (size_t)(rank % 8); i < len; i++) {
        buf_put_byte(out, (char)('a' + (char)(x % 26)));
        x = x / 26 + rank * 7 + i;
    }
}

static uint64_t sz_rank(void) {
    double u = (double)(sz_next() >> 11U) / (double)(1ULL << 53U) * sz_cumulative[SZ_WORDS - 1];
    uint64_t lo = 0, hi = SZ_WORDS - 1;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (sz_cumulative[mid] < u) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo + 1;
}

static void sz_attach(size_t bytes, struct buf *raw) {
    static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    buf_put(raw, STR("--mixed\r\nContent-Type: application/pdf; name=\"paper.pdf\"\r\nContent-Disposition: attachment; "
                     "filename=\"paper.pdf\"\r\nContent-Transfer-Encoding: base64\r\n\r\n"));
    for (size_t put = 0; put < bytes; put += 10) {
        char ten[10];
        uint64_t r = sz_next();
        for (size_t k = 0; k < sizeof ten; k++, r >>= 6U) {
            ten[k] = base64[r & 63U];
        }
        buf_put(raw, (str){ten, sizeof ten});
        if (put % 70 == 60) {
            buf_put(raw, STR("\r\n"));
        }
    }
    buf_put(raw, STR("\r\n"));
}

static void sz_letter(uint32_t i, struct buf *raw) {
    struct buf text, html, styles;
    buf_init(&text, raw->a);
    buf_init(&html, raw->a);
    buf_init(&styles, raw->a);
    size_t words = 40 + (size_t)(sz_next() % 600);
    for (size_t w = 0; w < words; w++) {
        if (w % 12 == 0) {
            buf_format(&html, "%s<td style=\"font-family:Arial,sans-serif;font-size:14px;line-height:20px;color:#%06x;"
                              "padding:0 24px 12px 24px;border-bottom:1px solid #dddddd\" align=\"left\" valign=\"top\">",
                       w == 0 ? "" : "</td></tr>\r\n<tr>", (unsigned)(sz_next() & 0xffffffU));
            buf_put(&text, w == 0 ? STR("") : STR("\r\n"));
        }
        size_t at = text.len;
        sz_word(sz_rank(), &text);
        buf_put(&html, str_slice(buf_str(&text), at, text.len - at));
        buf_put_byte(&text, ' ');
        buf_put_byte(&html, ' ');
    }
    // What a newsletter's or a shop's letter has beside its text: styles, which no word is made of.
    for (size_t want = (size_t)(sz_next() % 30000); styles.len < want;) {
        buf_format(&styles, ".c%06x{margin:0 auto;width:%upx;background:#%06x}\r\n", (unsigned)(sz_next() & 0xffffffU),
                   (unsigned)(sz_next() % 900), (unsigned)(sz_next() & 0xffffffU));
    }
    buf_format(raw, "From: Sender %u <sender%u@example.org>\r\nTo: you@example.org\r\nSubject: Letter %u ", i % 900, i % 900,
               i);
    sz_word(sz_rank(), raw);
    buf_format(raw, "\r\nMessage-ID: <%u@example.org>\r\nMIME-Version: 1.0\r\n"
                    "Content-Type: multipart/mixed; boundary=\"mixed\"\r\n\r\n--mixed\r\n"
                    "Content-Type: multipart/alternative; boundary=\"alt\"\r\n\r\n--alt\r\n"
                    "Content-Type: text/plain; charset=utf-8\r\n\r\n",
               i);
    buf_put(raw, buf_str(&text));
    buf_put(raw, STR("\r\n--alt\r\nContent-Type: text/html; charset=utf-8\r\n\r\n<html><head><style>"));
    buf_put(raw, buf_str(&styles));
    buf_put(raw, STR("</style></head><body><table><tr>"));
    buf_put(raw, buf_str(&html));
    buf_put(raw, STR("</td></tr></table></body></html>\r\n--alt--\r\n"));
    uint64_t kind = sz_next() % 1000;
    if (kind < 6) {
        sz_attach(((size_t)1 << 20U) + (size_t)(sz_next() % ((uint64_t)5 << 20U)), raw);
    } else if (kind < 125) {
        sz_attach(((size_t)100 << 10U) + (size_t)(sz_next() % ((uint64_t)500 << 10U)), raw);
    }
    buf_put(raw, STR("--mixed--\r\n"));
}

// Letters from to until as a birth's files in born: the letters' bytes.
static uint64_t sz_born(str born, uint32_t from, uint32_t until) {
    static const char *const types[] = {WAD_BORN_TUIMAIL_MESSAGE, WAD_BORN_TUIMAIL_BODY, WAD_BORN_TUIMAIL_BODY_PART};
    struct buf files[3];
    for (size_t i = 0; i < 3; i++) {
        buf_init(&files[i], alloc_heap());
        wad_records_write(STR("tuimail"), 1, STR(""), &files[i]);
    }
    uint64_t bytes = 0;
    for (uint32_t i = from; i < until; i++) {
        struct alloc_arena arena;
        alloc_arena_init(&arena, alloc_heap());
        struct buf raw;
        buf_init(&raw, &arena.allocator);
        sz_letter(i, &raw);
        bytes += raw.len;
        const struct tmail_rec_message m = {.account = STR(SZ_ACCOUNT),
                                            .uid = i + 1,
                                            .date = 1400000000 + (int64_t)i * 3600,
                                            .from_addr = STR("sender@example.org"),
                                            .to_list = STR("you@example.org"),
                                            .subject = STR("A letter")};
        struct archived_rows r;
        archived_rows(&arena.allocator, m, buf_str(&raw), &r);
        wad_record_write(r.message.key, 1, r.message.bytes, &files[0]);
        wad_record_write(r.body.key, 1, r.body.bytes, &files[1]);
        for (size_t n = 0; n < r.parts_len; n++) {
            wad_record_write(r.parts[n].key, 1, r.parts[n].bytes, &files[2]);
        }
        alloc_arena_finish(&arena);
    }
    for (size_t i = 0; i < 3; i++) {
        struct buf path;
        buf_init(&path, alloc_heap());
        platform_path_join(&path, born, str_from(types[i]));
        struct error err;
        sz_must(platform_file_write(buf_str(&path), buf_str(&files[i]), &err), "a birth's file", &err);
        buf_drop(&path);
        buf_drop(&files[i]);
    }
    return bytes;
}

// They, loaded: the ms it took, the letters' bytes added to *bytes.
static uint64_t sz_load(const struct lang_line *line, str born, uint32_t from, uint32_t until, uint64_t *bytes) {
    uint64_t took = 0;
    for (uint32_t at = from; at < until; at += SZ_AT_ONCE) {
        uint32_t end = until - at < SZ_AT_ONCE ? until : at + SZ_AT_ONCE;
        uint64_t some = sz_born(born, at, end);
        struct platform_usage before = {}, after = {};
        (void)platform_own_usage(&before);
        uint64_t began = platform_timer_ms();
        size_t put = 0;
        sz_longest = 0;
        struct error err;
        // As ix does it: one that fails is run again, and puts what isn't in yet.
        for (uint32_t tries = 0; tmail_born_over(line, born, &put, &err) != status_ok; tries++) {
            (void)fprintf(stderr, "size_test: the load is run again: %s\n", err.text);
            if (tries == 20) {
                sz_must(status_failed, "the load", &err);
            }
            (void)retry_pause(sz_stop, 1000);
        }
        uint64_t ms = platform_timer_ms() - began;
        (void)platform_own_usage(&after);
        took += ms;
        *bytes += some;
        if ((at / SZ_AT_ONCE) % 8 == 0) {
            (void)fprintf(stderr, "size_test: letters %u to %u: %llu MB in %llu ms, %llu ms of a processor, the longest ask %llu ms\n", at, end,
                          (unsigned long long)(some >> 20U), (unsigned long long)ms,
                          (unsigned long long)((after.cpu_ns - before.cpu_ns) / 1000000U), (unsigned long long)sz_longest);
        }
    }
    return took;
}

// ---- the screens' asks

static void sz_search(struct tmail_store *s, const char *what, str words) {
    // Its processor time is held to a second, not the clock's, which a busy PC moves.
    uint64_t best = UINT64_MAX, first = 0, least = UINT64_MAX;
    size_t found = 0;
    for (uint32_t i = 0; i < 3; i++) {
        struct tmail_founds got = {};
        struct tmail_err err;
        struct platform_usage before = {}, after = {};
        CHECK(platform_own_usage(&before));
        uint64_t began = platform_timer_ns();
        sz_must(tmail_store_search_archive(s, words, 200, &got, alloc_heap(), &err), what, &err.e);
        uint64_t took = (platform_timer_ns() - began) / 1000U;
        CHECK(platform_own_usage(&after));
        uint64_t cost = (after.cpu_ns - before.cpu_ns) / 1000U;
        first = i == 0 ? took : first;
        best = took < best ? took : best;
        least = cost < least ? cost : least;
        found = got.len;
        tmail_founds_drop(&got);
    }
    (void)fprintf(stderr, "size_test: search, %s \"%.*s\": %llu us at first, %llu us at best, %llu us of a processor, %zu found\n", what,
                  (int)words.len, words.ptr, (unsigned long long)first, (unsigned long long)best, (unsigned long long)least, found);
    CHECK(least < 1000000U);
}

static void sz_searches(struct tmail_store *s) {
    struct buf w;
    buf_init(&w, alloc_heap());
    sz_word(20000, &w);
    sz_search(s, "a seldom word", buf_str(&w));
    buf_clear(&w);
    sz_word(300, &w);
    sz_search(s, "a word of the middle", buf_str(&w));
    buf_clear(&w);
    sz_word(3, &w);
    sz_search(s, "a very common word", buf_str(&w));
    buf_clear(&w);
    sz_word(40, &w);
    buf_put_byte(&w, ' ');
    sz_word(900, &w);
    buf_put_byte(&w, ' ');
    sz_word(2000, &w);
    sz_search(s, "three words", buf_str(&w));
    buf_drop(&w);
}

static void sz_lists(struct tmail_store *s, const char *when) {
    struct tmail_messages list = {};
    struct tmail_err err;
    uint64_t began = platform_timer_ns();
    sz_must(tmail_store_messages(s, STR(SZ_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), 200, &list, alloc_heap(), &err), "a page",
            &err.e);
    uint64_t page = (platform_timer_ns() - began) / 1000U;
    CHECK(list.len == 200);
    size_t biggest = 0;
    for (size_t i = 0; i < list.len; i++) {
        biggest = list.items[i].size > list.items[biggest].size ? i : biggest;
    }
    struct buf raw;
    buf_init(&raw, alloc_heap());
    bool found = false;
    began = platform_timer_ns();
    sz_must(tmail_store_body(s, STR(SZ_ACCOUNT), STR(TMAIL_ARCHIVE_FOLDER), list.items[biggest].uid, &raw, &found, &err),
            "a letter", &err.e);
    uint64_t letter = (platform_timer_ns() - began) / 1000U;
    CHECK(found && raw.len > 0);
    (void)fprintf(stderr, "size_test: %s: a page of 200 letters %llu us, a letter of %zu KB %llu us\n", when,
                  (unsigned long long)page, raw.len >> 10U, (unsigned long long)letter);
    buf_drop(&raw);
    tmail_messages_drop(&list);
}

#define SZ_MB(n) (unsigned long long)((uint64_t)(n) >> 20U)

TEST(the_mail_on_two_pcs_disks) {
    (void)tmail_is_alphanumeric(0xE9); // Unicode's patterns, compiled once and kept
    sz_seed = 0x9e3779b97f4a7c15U;
    sz_cumulative = ALLOC(alloc_heap(), double, SZ_WORDS);
    double sum = 0;
    for (uint32_t r = 1; r <= SZ_WORDS; r++) {
        sum += 1.0 / (double)r;
        sz_cumulative[r - 1] = sum;
    }
    sz_moved = retry_ready_new();
    sz_stop = retry_stop_new();
    struct error err;
    struct buf temp, born;
    buf_init(&temp, alloc_heap());
    buf_init(&born, alloc_heap());
    platform_temp_dir(&temp);
    for (uint32_t i = 0; i < SZ_PCS; i++) {
        struct sz_pc *p = &sz_pcs[i];
        *p = (struct sz_pc){.id = i};
        buf_init(&p->dir, alloc_heap());
        char leaf[48];
        (void)snprintf(leaf, sizeof leaf, "tuimail-size-%u-%u", (unsigned)platform_process_id(), i);
        platform_path_join(&p->dir, buf_str(&temp), str_from(leaf));
        (void)platform_dir_remove_all(buf_str(&p->dir), &err);
        sz_must(platform_dir_create_all(buf_str(&p->dir), &err), "a PC's folder", &err);
        if (i < SZ_COPIES) {
            sz_must(lang_backend_init(&p->kept, &tmail_rec_records_tables, &err), "the database", &err);
            p->kept.call = sz_call;
            p->kept.read = sz_read;
            p->kept.change = sz_change;
            p->kept.ctx = p;
        }
        sz_up(p, true, i < SZ_COPIES);
    }
    for (uint32_t i = 0; i < SZ_COPIES; i++) {
        sz_open(&sz_pcs[i]);
    }
    platform_path_join(&born, buf_str(&sz_pcs[2].dir), STR("born"));
    sz_must(platform_dir_create_all(buf_str(&born), &err), "a birth's folder", &err);
    struct tmail_store s = {.line = lang_line_to((struct lang_carrier){.carry = sz_carry, .ctx = &sz_pcs[0]})};

    // Nine tenths with both PCs up, the last tenth with the second one off.
    uint64_t bytes = 0, late = 0;
    const uint32_t most = SZ_LETTERS / 10 * 9;
    uint64_t took = sz_load(&s.line, buf_str(&born), 0, most, &bytes);
    (void)fprintf(stderr,
                  "size_test: %u letters of %llu MB loaded in %llu ms with both PCs up: %llu a second, %llu MB a minute\n",
                  most, SZ_MB(bytes), (unsigned long long)took, (unsigned long long)(most * 1000ULL / (took + 1)),
                  SZ_MB(bytes * 60000 / (took + 1)));
    uint64_t waited = sz_level(&sz_pcs[0], &sz_pcs[1], platform_timer_ms());
    (void)fprintf(stderr, "size_test: the second PC is level %llu ms after the load\n", (unsigned long long)waited);
    sz_off(&sz_pcs[1]);
    took = sz_load(&s.line, buf_str(&born), most, SZ_LETTERS, &late);
    (void)fprintf(stderr, "size_test: %llu MB more in %llu ms with the second PC off; the voter's files are %llu MB\n",
                  SZ_MB(late), (unsigned long long)took, SZ_MB(sz_folder(&sz_pcs[2])));
    uint64_t began = platform_timer_ms();
    sz_up(&sz_pcs[1], false, true);
    waited = sz_level(&sz_pcs[0], &sz_pcs[1], began);
    (void)fprintf(stderr, "size_test: a PC off meanwhile has those %llu MB %llu ms after it starts\n", SZ_MB(late),
                  (unsigned long long)waited);
    sz_open(&sz_pcs[1]);
    sz_lists(&s, "the first PC");
    sz_searches(&s);

    // The second PC's copy lost, and brought whole.
    sz_off(&sz_pcs[1]);
    sz_must(platform_dir_remove_all(buf_str(&sz_pcs[1].dir), &err), "a PC's copy lost", &err);
    sz_must(platform_dir_create_all(buf_str(&sz_pcs[1].dir), &err), "a PC's folder", &err);
    began = platform_timer_ms();
    sz_up(&sz_pcs[1], true, true);
    waited = sz_level(&sz_pcs[0], &sz_pcs[1], began);
    (void)fprintf(stderr, "size_test: a PC that lost its copy has all of it %llu ms after it starts\n",
                  (unsigned long long)waited);
    began = platform_timer_ms();
    sz_open(&sz_pcs[1]);
    (void)fprintf(stderr, "size_test: and answers %llu ms later\n", (unsigned long long)(platform_timer_ms() - began));

    // The first PC off: the second answers all of it, from its copy.
    sz_off(&sz_pcs[0]);
    s.line = lang_line_to((struct lang_carrier){.carry = sz_carry, .ctx = &sz_pcs[1]});
    sz_lists(&s, "the second PC, the first off");
    sz_searches(&s);
    struct sz_pages pages = {};
    sz_must(sz_call(&sz_pcs[1], sz_pages_on, &pages, &err), "the database's pages", &err);
    struct platform_usage used = {};
    (void)platform_own_usage(&used);
    (void)fprintf(stderr,
                  "size_test: %llu MB of letters: the database %llu MB; this process at most %llu MB of memory\n",
                  SZ_MB(bytes + late), SZ_MB(pages.all * pages.page), SZ_MB(used.peak_bytes));

    for (uint32_t i = 0; i < SZ_PCS; i++) {
        sz_off(&sz_pcs[i]);
        if (i < SZ_COPIES) {
            lang_backend_drop(&sz_pcs[i].kept);
        }
        (void)platform_dir_remove_all(buf_str(&sz_pcs[i].dir), &err);
        buf_drop(&sz_pcs[i].dir);
    }
    (void)sqlite3_shutdown();
    retry_stop_free(sz_stop);
    retry_ready_free(sz_moved);
    ALLOC_DROP(alloc_heap(), sz_cumulative, SZ_WORDS);
    buf_drop(&born);
    buf_drop(&temp);
}
