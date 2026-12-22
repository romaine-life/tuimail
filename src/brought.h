// tuimail's records on the house's log from before its database (brought.c).
#ifndef TMAIL_BROUGHT_H
#define TMAIL_BROUGHT_H

#include <house.h>

#include "bring.h"

// What lies on host's log put in the database over line, unless it says that was done: *done false, and nothing read,
// then; else how many records lay there, and how many were put.
struct tmail_log_brought {
    bool done;
    size_t on, put;
};
STATUS enum status tmail_bring_log(struct house_host *host, const struct lang_line *line,
                                   struct tmail_log_brought *out, struct error *err);

#endif
