// What the files that ask tuimail's database by its named calls share (store.c).
#ifndef TMAIL_STORE_H
#define TMAIL_STORE_H

#include "bring.h"
#include "tmail.h"

#include "tuimail/calls.h"

// One of tuimail's calls (tuimail/calls.h), asked again while another change gets there first.
STATUS enum status tmail_line_ask(const struct lang_line *line, const struct lang_call *call, struct allocator *a,
                                  const void *in, void *out, struct error *err);

// The same, until stop, which may be nullptr, is stopped: it fails then.
STATUS enum status tmail_line_ask_until(const struct lang_line *line, struct retry_stop *stop,
                                        const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                        struct error *err);

// The same of the store's line, for no longer than its stop or its limit lets it.
// The UIDs of the folder's messages whose whole text has query's words, the newest first: of a store at the service.
STATUS enum status tmail_store_search_text(struct tmail_store *s, str account, str folder, str query, struct tmail_u32s *out,
                                           struct allocator *a, struct tmail_err *err);
STATUS enum status tmail_store_line_ask(struct tmail_store *s, const struct lang_call *call, struct allocator *a,
                                        const void *in, void *out, struct error *err);

// What a message in the archive gains from its parse, words among it, put in m, its key and body the caller's (born.c).
void tmail_archived_of(const struct tmail_archive_made *made, struct allocator *a, struct tmail_rec_archived *m);
// A message as it is kept, its headers those of h and its flags f; h is nullptr for its flags alone. What it says is
// theirs, its tags from a.
void tmail_message_record(uint32_t uid, const struct tmail_header *h, const struct tmail_flags *f, struct allocator *a,
                          struct tmail_rec_message *r);
// A message, and an account's folders, from their records, cleaned: read back cleaned, since what's kept may not be
// what this tuimail wrote. out is initialized here; a folder is added to it, and all of them sorted.
void tmail_message_of(const struct tmail_rec_message *r, struct tmail_message *out, struct allocator *a);
void tmail_folders_of(const struct tmail_rec_folder *rows, size_t n, struct tmail_folders *out, struct allocator *a);
// raw's parts put at key, when it is too big for its body's record, and that record made in body: put last, by the caller.
STATUS enum status tmail_store_parts(struct tmail_store *s, str key, str raw, struct tmail_rec_body *body,
                                     struct tmail_err *err);

// A change as it is kept: what it says is c's, its list from a.
void tmail_change_record(const struct tmail_change *c, struct allocator *a, struct tmail_rec_change *r);

#endif
