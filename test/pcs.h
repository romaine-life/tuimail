// The PCs of a test: a backend of three in this process under ix/house's simulation, two that hold tuimail's database
// and one that only votes (ix/language's, language/test_backend.h), each asked over a line of its own.
#ifndef TMAIL_TEST_PCS_H
#define TMAIL_TEST_PCS_H

#include "../src/store.h"

#include <house.h>
#include <house_backend.h>
#include <language/backend.h>
#include <language/test_backend.h>
#include <platform.h>
#include <stdio.h>

#include "tuimail/records.h"

// ---- a PC: tuimail's database open on its copy, and its line

struct pcs_pc {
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

static void pcs_well(enum status s, const struct tmail_err *err) { pcs_must(s, &err->e); }

static void pcs_up(struct pcs_pc *p, struct lang_trio *t, uint32_t at) {
    *p = (struct pcs_pc){.t = t, .asks_left = UINT32_MAX};
    struct error err;
    p->host = lang_trio_host(t, at);
    const struct lang_db_options options = {.tables = &tmail_rec_records_tables, .backend = &t->of[at].kept};
    pcs_must(lang_db_open(p->host, &options, &p->db, &err), &err);
    pcs_must(tmail_rec_records_declare(p->host, &err), &err);
}

static void pcs_off(struct pcs_pc *p) {
    struct error err;
    pcs_must(lang_db_close(p->db, &err), &err);
    p->host = nullptr;
    p->db = nullptr;
}

static void pcs_drop(struct pcs_pc *p) {
    if (p->host != nullptr) {
        pcs_off(p);
    }
}

// As ix/roles' carrier does: the bytes to this PC, then to whichever PC leads, until an answer is given.
STATUS static enum status pcs_carry(void *ctx, str ask, struct retry_stop *stop, struct buf *answer,
                                    struct error *err) {
    struct pcs_pc *p = ctx;
    struct pcs_pc *to = p;
    if (p->asks_left == 0) {
        error_set(err, "the line is cut");
        return status_failed;
    }
    if (p->asks_left != UINT32_MAX) {
        p->asks_left--;
    }
    for (uint32_t tries = 0; tries < 200 && (stop == nullptr || !retry_stopped(stop)); tries++) {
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

STATUS static enum status pcs_follow(void *ctx, str follow, bool lost, struct retry_stop *stop, struct buf *told,
                                     struct error *err) {
    struct pcs_pc *p = ctx;
    return lost ? status_ok : lang_answer_follow(p->host, follow, stop, told, err);
}

static struct tmail_store pcs_store(struct pcs_pc *p) {
    return (struct tmail_store){
        .line = lang_line_to((struct lang_carrier){.carry = pcs_carry, .follow = pcs_follow, .ctx = p})};
}

#endif
