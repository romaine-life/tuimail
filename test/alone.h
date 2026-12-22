// A test's store: tuimail's database in memory, of one PC, asked in the process.
#ifndef TMAIL_TEST_ALONE_H
#define TMAIL_TEST_ALONE_H

#include "../src/tmail.h"

#include <house.h>
#include <language/test_backend.h>
#include <platform.h>

#include "tuimail/records.h"

static struct {
    struct house_host *host; // nullptr: none is open
    struct lang_alone home;
} alone;

static void alone_must(enum status st, const char *what, const struct error *err) {
    if (st != status_ok) {
        fault("the test's own database %s: %s", what, err->text);
    }
}

static void alone_close(void) {
    if (alone.host != nullptr) {
        lang_alone_end(&alone.home);
        alone.host = nullptr;
    }
}

// A store on a new database; the one before it closes, its app gone.
static void alone_store(struct tmail_store *out) {
    alone_close();
    struct error err;
    alone.host = lang_alone_start(&alone.home, &tmail_rec_records_tables);
    alone_must(tmail_rec_records_declare(alone.host, &err), "has its tables", &err);
    *out = (struct tmail_store){.line = lang_line_here(alone.host)};
}

// The store closed, and what SQLite keeps for the process given back.
static void alone_end(void) {
    alone_close();
    lang_test_end(nullptr);
}

#endif
