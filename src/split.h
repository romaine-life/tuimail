// The line of a window whose mail is at the cluster's tuimail, while sending is ix's (split.c).
#ifndef TMAIL_SPLIT_H
#define TMAIL_SPLIT_H

#include <language/line.h>

// Kept for the process's life, as the lines it is of are.
[[nodiscard]] struct lang_line tmail_split_line(struct lang_line service, struct lang_line ix, bool sends); // sends: the service, else ix

// Whether line is one of those.
bool tmail_split_is(const struct lang_line *line);
bool tmail_split_sends(const struct lang_line *line);

// Whether s's mail is at the cluster's tuimail (store.c).
struct tmail_store;
// What waits is numbered by each place from 1: the service's have so many more here.
#define TMAIL_SPLIT_FIRST 2'000'000'000U

bool tmail_store_at_service(const struct tmail_store *s);

#endif
