// The line of a window whose mail is at the cluster's tuimail, while sending is ix's (split.c).
#ifndef TMAIL_SPLIT_H
#define TMAIL_SPLIT_H

#include <language/line.h>

// Every window opened from now on asks over line, and no longer over the one tmail_line_set gave, which stays the jobs'; a
// line of nothing: over that one again (store.c).
void tmail_window_line_set(struct lang_line line);

// Kept for the process's life, as the lines it is of are.
[[nodiscard]] struct lang_line tmail_split_line(struct lang_line service, struct lang_line ix);

#endif
