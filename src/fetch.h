// The mail fetched once for the house (backend plan 5.7), by one PC at a time: a job of ix's backend
// (house_backend_pc.h). It signs in to each account's IMAP server, puts what it finds in tuimail's database (folders,
// headers, flags, counts), and keeps every message for good in the archive there; it is told of new mail at once
// (IDLE), and looks again itself. What he does on any PC is a record there first (tuimail.asked,
// tuimail.pending-delete), which this makes on the server in the order it was asked, so nothing asked is lost with a
// window or a PC.
//
// Nothing is kept here that the next PC needs: what is fetched is put as it comes, how far each folder's goes in the
// same change, and it goes on from there. What was asked is made once: a flag, a move or a delete made twice is the
// same, a message put in a folder is looked for by its Message-ID before it is put again, and a message being sent when
// the job ended is never sent again by itself (fetch_asked.c).
// A search of the server's folders is made again; a one-click unsubscribe never is (fetch_aside.c).
//
// The server is right about what mail there is; the database about what is still asked of it. So the job and any other
// program at the same mailboxes see each other's changes there, and neither knows of the other.
#ifndef TMAIL_FETCH_H
#define TMAIL_FETCH_H

#include "tmail.h"

#include <retry.h>

// BULK MAIL: whether the archive takes it too. Not (Nelson's word of 12-20, SES-1020); true here is all it takes to
// keep it, what was left out until then included.
#define TMAIL_ARCHIVE_BULK false

// The accounts and how each is signed in to: the house's, or a test's made-up ones.
struct tmail_fetch_servers {
    enum status (*accounts)(void *ctx, struct tmail_accounts *out, struct error *err);
    struct tmail_credentials *(*credentials)(void *ctx, const struct tmail_account *account);
    void *ctx;
};
// The accounts ix/secrets keeps, signed in to as the app does.
extern const struct tmail_fetch_servers tmail_house_servers;

// How often it does what; 0 anywhere: the usual.
struct tmail_fetch_paces {
    uint64_t quick_ms;      // looks for new mail and changes to the newest: 5 minutes
    uint64_t full_ms;       // looks at every message kept, and the folders there are: an hour
    uint64_t again_ms;      // after a failure, at first: 5 s
    uint64_t again_most_ms; // and at most: 5 minutes
    uint64_t accounts_ms;   // the accounts are read again for what is asked no sooner after the last time: 5 s
    // What an account's server sends in a UTC day, by all its connections. Google shuts an account that had 2,500 MB in a
    // day, for an hour or for a day, its web page included; no 24 hours have more than two of these days' in them.
    uint64_t day_bytes; // after so much, what can wait does: older headers, and downloads for the archive: 500 MB
    uint64_t day_most;  // after so much, all but what he asks waits, new mail too, and the account says so: 1 GB
    uint32_t look_s;        // a message that may have been sent is looked for in Sent so long since it was begun: a minute
    uint32_t first;         // how many of a folder's newest come first, before the older ones: 200
};

struct tmail_fetch_options {
    // nullptr: IT IS OFF and reaches no server. What an ix that did fetch left asked is then said not to be done, and its
    // accounts take nothing more, so none of it is made by itself when a later one fetches again.
    const struct tmail_fetch_servers *servers;
    // Only what is asked is made, sending above all, and no mail is fetched: neither looked for nor kept in the archive,
    // which the cluster's tuimail does then. The folders there are come still, as a letter's copy goes to one of them.
    bool asked_alone;
    const struct lang_line *line;              // nullptr: the one tmail_line_set gave
    // Whether this PC may still ask the servers (house_backend_pc_holds), asked before each change made there.
    bool (*may)(void *ctx, uint64_t *until_ms);
    void *may_ctx;
    struct tmail_fetch_paces paces;
    // A test's: where every one-click unsubscribe goes, in place of its list's site. nullptr: to the site.
    const struct tmail_endpoint *lists;
};

struct tmail_fetch;
// options are copied; what they point at lives as long as any thread of it (tmail_fetch_wait).
struct tmail_fetch *tmail_fetch_new(const struct tmail_fetch_options *options);
// The job: fetches until stop is stopped, and returns well within HOUSE_BACKEND_JOB_END_MS of it, its connections shut.
// A thread of it that waits for a name, for a server to take a connection, or for a token may end later (a minute at
// most): it does nothing more then.
void tmail_fetch_run(void *fetch, struct retry_stop *stop);
// The accounts or a sign-in changed (ctx is the tmail_fetch): a run reads them again now, each that is down tried at once.
void tmail_fetch_accounts_changed(void *fetch);
void tmail_fetch_free(struct tmail_fetch *f);
// Waits up to ms for every thread of every one run here to end: whether they have.
bool tmail_fetch_wait(uint64_t ms);

#endif
