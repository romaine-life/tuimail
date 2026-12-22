// What is brought into tuimail's database over its line, asked by its named calls (store.c, born.c): what the rows on
// the house's log (brought.c), the old cache (import.c) and a birth's files (born.c) are put in with.
#ifndef TMAIL_BRING_H
#define TMAIL_BRING_H

#include <base.h>
#include <language/line.h>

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
// Whether what lay on the house's log is in (brought.c), and that it is, once all of it was put: kept in the database.
STATUS enum status tmail_brought_done(const struct lang_line *line, bool *done, struct error *err);
STATUS enum status tmail_brought_say(const struct lang_line *line, struct error *err);

#endif
