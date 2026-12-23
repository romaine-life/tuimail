// A test's store: tuimail's database in memory, on a house of one member in a folder of its own, asked in the process.
#ifndef TMAIL_TEST_ALONE_H
#define TMAIL_TEST_ALONE_H

#include "../src/tmail.h"

#include <house.h>
#include <language/database.h>
#include <platform/core.h>
#include <platform/file.h>
#include <sqlite3.h>

#include "tuimail/records.h"

static struct {
    struct house_host *host; // nullptr: none is open
    struct lang_db *db;
    struct buf own; // its folder
} alone;

static void alone_must(enum status st, const char *what, const struct error *err) {
    if (st != status_ok) {
        fault("the test's own database %s: %s", what, err->text);
    }
}

static void alone_close(void) {
    if (alone.host != nullptr) {
        struct error err;
        alone_must(lang_db_close(alone.db, &err), "closes", &err);
        house_host_stop(alone.host);
        (void)platform_dir_remove_all(buf_str(&alone.own), &err);
        buf_drop(&alone.own);
        alone.host = nullptr;
    }
}

// A store on a new database; the one before it closes, its app gone.
static void alone_store(struct tmail_store *out) {
    static uint32_t made;
    alone_close();
    struct buf temp, leaf;
    buf_init(&temp, alloc_heap());
    buf_init(&leaf, alloc_heap());
    platform_temp_dir(&temp);
    buf_format(&leaf, "tuimail-house-%u-%u", (unsigned)platform_process_id(), (unsigned)++made);
    buf_init(&alone.own, alloc_heap());
    platform_path_join(&alone.own, buf_str(&temp), buf_str(&leaf));
    struct error err;
    (void)platform_dir_remove_all(buf_str(&alone.own), &err);
    struct house_host_options o = {.dir = buf_str(&alone.own)};
    static const uint32_t ids[] = {0};
    house_raft_options_default(&o.raft, 0, ids, 1);
    o.raft.heartbeat = 10;
    o.raft.election_min = 20;
    o.raft.election_max = 40;
    alone_must(house_host_start(alloc_heap(), &o, &alone.host, &err), "has a house", &err);
    buf_put_byte(&leaf, '\0');
    const struct lang_db_options options = {.tables = &tmail_rec_records_tables, .memory = (const char *)leaf.ptr};
    alone_must(lang_db_open(alone.host, &options, &alone.db, &err), "opens", &err);
    alone_must(tmail_rec_records_declare(alone.host, &err), "has its tables", &err);
    *out = (struct tmail_store){.line = lang_line_here(alone.host)};
    buf_drop(&leaf);
    buf_drop(&temp);
}

// The store closed, and what SQLite keeps for the process given back.
static void alone_end(void) {
    alone_close();
    (void)sqlite3_shutdown();
}

#endif
