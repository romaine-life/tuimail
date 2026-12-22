// tuimail's database (backend plan 5.7): the mail of every PC, once, kept by ix's backend on the PCs that hold its
// databases: folders, headers, bodies, the archive and its words. Opened as ix starts; every PC asks it by tuimail's named
// calls alone, over the line tmail_line_set gives (tuimail.h), as the mail window does.
#ifndef TMAIL_DATABASE_H
#define TMAIL_DATABASE_H

#include <base.h>
#include <house.h>
#include <language/backend.h>
#include <language/database.h>

// The database declared for the backend, on every one of its PCs alike: kept->database goes in the list the PC's member
// is started with (ix/house's house_backend_pc_config). kept is the caller's, and stays where it is.
STATUS enum status tmail_database_init(struct lang_backend *kept, struct error *err);

// Opens this PC's copy of it at host's member, once the backend serves (house_backend_pc_serves): from then on tuimail's
// calls are answered here. *out is lang_db_close's, before the host is stopped.
STATUS enum status tmail_database_open(struct house_host *host, struct lang_backend *kept, struct lang_db **out,
                                       struct error *err);

#endif
