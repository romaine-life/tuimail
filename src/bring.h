// What is brought into tuimail's database over its line, asked by its named calls (store.c, born.c): what the rows on
// the house's log (brought.c), the old cache (import.c) and a birth's files (born.c) are put in with.
#ifndef TMAIL_BRING_H
#define TMAIL_BRING_H

#include <base.h>
#include <language/line.h>
#include <secrets.h>

#include "tuimail/types.h"

// The line tmail_line_set gave; before that, one whose every ask fails, saying so.
struct lang_line tmail_line(void);
// The message kept at key, appended to out, whole; *found false when there is none, or it was never put whole.
STATUS enum status tmail_line_body(const struct lang_line *line, str key, struct buf *out, bool *found,
                                   struct error *err);

// Records of a type (its name: "tuimail.message") put where there are none of their keys, in as many calls as they need
// (born.c); how many were, added to *put.
STATUS enum status tmail_bring(const struct lang_line *line, str type, const struct tmail_rec_keyed *records,
                               size_t count, size_t *put, struct error *err);
// Which of count records' keys the database has none of: there[i] is set for each it has.
STATUS enum status tmail_bring_there(const struct lang_line *line, str type, const struct tmail_rec_keyed *records,
                                     size_t count, bool *there, struct error *err);

// tuimail.body records, as tmail_bring puts them, but an archived message's with its words and what its own record lacks,
// made here from it, its parts being in (born.c).
STATUS enum status tmail_bring_bodies(const struct lang_line *line, const struct tmail_rec_keyed *records, size_t count,
                                      size_t *put, struct error *err);
// What tmail_born does, over line.
STATUS enum status tmail_born_over(const struct lang_line *line, str born, size_t *brought, struct error *err);
// Records of one of the archive's types, as a birth's file or the old session's store has them, put as tmail_bring or
// tmail_bring_bodies does; those that are in aren't sent. The messages first, which say what the rest is of, and a body
// last. keyed is left in another order.
STATUS enum status tmail_bring_archived(const struct lang_line *line, str type, struct tmail_rec_keyed *keyed, size_t count,
                                        size_t *put, struct error *err);
// The archive of tuimail's old session, put from the copy of its store at path, sealed with key (session.c; nullptr: the
// one ix's secrets have). Beside the copy it is written how far it is in (session.db-taken): it goes on from there.
struct tmail_session_brought {
    // Of the copy, those of the tries before too: messages read, bulk mail, those in no account, those for the archive,
    // and how many messages' records were new here (one an account).
    size_t read, bulk, unplaced, kept, put;
    bool logged;  // its write-ahead log was beside it
    bool before;  // all of it was in already
    bool refused; // it failed by the copy itself, which another try won't mend: another key's, or not whole
};
STATUS enum status tmail_session_bring(const struct lang_line *line, str path, const uint8_t *key,
                                       struct tmail_session_brought *out, struct error *err);
// How a store's sign-ins become ix's: secrets_bring, or a test's.
typedef enum status tmail_bring_secrets_fn(struct secrets_brought *all, size_t count, str version, struct error *err);
// The same from a copy laid for ix's start: dir, beside a birth's born, has session.db, and its session.db-wal when it
// has one, put there both at once. ix.log says what came of it; one that is refused is moved to <dir>-refused.
// With bring the sign-ins in it are taken first, where ix has none of its own (a file "over" beside the copy: in place of
// ix's too), and once all is in the copy goes. With nullptr, as long as no job fetches the mail here, they stay in the
// copy and it stays. ok when none is laid; else it is to be run again: a file named rest in dir halts the archive so
// between two batches, for as long as it lies there.
#define TMAIL_SESSION_LAID "mail-session"
STATUS enum status tmail_session_laid(const struct lang_line *line, str dir, const uint8_t *key,
                                      tmail_bring_secrets_fn *bring, struct error *err);
// Whether the job that fetches the mail reaches the servers in this build (here.c's switch).
bool tmail_job_fetches(void);
// Whether what lay on the house's log is in (brought.c), and that it is, once all of it was put: kept in the database.
STATUS enum status tmail_brought_done(const struct lang_line *line, bool *done, struct error *err);
STATUS enum status tmail_brought_say(const struct lang_line *line, struct error *err);

#endif
