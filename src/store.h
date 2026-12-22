// What the files that ask tuimail's database by its named calls share (store.c).
#ifndef TMAIL_STORE_H
#define TMAIL_STORE_H

#include "bring.h"
#include "tmail.h"

#include "tuimail/calls.h"

// One of tuimail's calls (tuimail/calls.h), asked again while another change gets there first.
STATUS enum status tmail_line_ask(const struct lang_line *line, const struct lang_call *call, struct allocator *a,
                                  const void *in, void *out, struct error *err);

// A change as it is kept: what it says is c's, its list from a.
void tmail_change_record(const struct tmail_change *c, struct allocator *a, struct tmail_rec_change *r);

#endif
