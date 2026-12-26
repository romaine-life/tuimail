// What the job's files share (fetch.c, fetch_mail.c, fetch_asked.c).
#ifndef TMAIL_FETCH_IN_H
#define TMAIL_FETCH_IN_H

#include "fetch.h"
#include "store.h"

struct tmail_fetch_run;

// How a step of an account's thread ended.
enum tmail_fetch_end : uint8_t {
    tmail_fetch_more, // it did something, or may have: on to the next
    tmail_fetch_idle, // there was nothing to do
    tmail_fetch_lost, // the server's connection is out of step, or gone: made again
    tmail_fetch_home, // the database couldn't be asked, or this PC may not ask the servers: tried again in a while
};

// A folder on the server, and how far this has come with it.
struct tmail_fetch_folder {
    struct buf name;
    enum tmail_folder_role role;
    struct tmail_known known;
    uint64_t quick_at, full_at; // when it is looked at next (platform_timer_ms)
    // The archive's way through it, from its newest down: the next candidates are below this (0: from the top), to what
    // an earlier way has been through; and where this one began.
    uint32_t archive_below, archive_done, archive_top;
    bool archived; // nothing is left to look at
    // What the server said of it as a look began that saw all there was, and when the last whole one did, as its record has
    // them, so a start on any PC costs no look: while it says the same, nothing is new, changed or gone. looked is 0 when it
    // is to be looked at whatever it says, or keeps no such number.
    uint32_t looked_exists, looked_next;
    uint64_t looked;
    int64_t whole_at;
    bool left_out; // by the server, of this look's headers: one asked for never came
};
struct tmail_fetch_folders {
    struct allocator *a;
    struct tmail_fetch_folder *items;
    size_t len;
    size_t cap;
};

#define TMAIL_FETCH_CONNS 5

// An account being fetched: a thread of its own for all but the inbox's wait (IDLE), and what may take a server long and
// mustn't hold the rest up (fetch_aside.c), which have another each. Counted by them and by the run.
struct tmail_fetch_account {
    _Atomic size_t refs;
    struct tmail_fetch_run *run;
    struct buf id;
    struct tmail_account account;
    struct tmail_credentials *creds;
    struct netclient_tls_trust *trust;
    struct tmail_endpoint incoming, smtp;
    struct retry_stop *stop; // the account's: its store's asks, its pauses
    struct retry_ready *told;
    struct platform_mutex lock; // guards these
    bool ended;
    bool asked;   // what was asked may have changed
    bool changed; // the inbox did
    bool now;     // it is tried again at once
    bool aside;   // as asked, for the thread aside
    struct tmail_conn *conns[TMAIL_FETCH_CONNS];
    _Atomic uint64_t came; // bytes its IMAP server sent, on any connection, that the day's count hasn't yet
    // The thread's own from here on.
    struct tmail_store store;
    struct tmail_made got; // of what was asked last
    struct tmail_imap im;
    bool up;
    bool waits;   // the inbox's wait has its thread
    bool failing; // said in ix.log once
    bool folded;  // the archive's copies of 2026-12-25
    struct retry_pace pace;
    struct tmail_fetch_folders folders;
    uint64_t folders_at;
    uint64_t asked_at;   // when what is asked is looked at again though nobody said so; 0: now; UINT64_MAX: once told
    uint64_t deletes_at; // the deletes for good not before this
    uint64_t send_at;    // nor a message sent: the sending server couldn't be reached
    uint64_t archive_at; // the archive's downloads not before this
    uint32_t tried_id;   // the one asked that lost the connection last, and how often in a row
    uint32_t tried;
    // The day's count as the database had it last, of that day (since 1970, UTC); what it has of bytes still to come; what
    // it has of downloads that were never begun; and whether it is full, which is said to every PC.
    uint64_t spent;
    uint32_t day;
    uint64_t paid;
    uint64_t left;
    bool full;
    bool proof_called; // THROW-AWAY
};

// Whether the account's threads are to end.
bool tmail_fetch_ended(struct tmail_fetch_account *a);
// Whether the servers may still be asked for a change: this PC has the job, and it isn't ending.
bool tmail_fetch_may(struct tmail_fetch_account *a);
const struct tmail_fetch_paces *tmail_fetch_paces_of(const struct tmail_fetch_account *a);
// Where one-click unsubscribes go in a test; nullptr: to each list's site.
const struct tmail_endpoint *tmail_fetch_lists(const struct tmail_fetch_account *a);
// This PC's name.
str tmail_fetch_pc(const struct tmail_fetch_account *a);
// The accounts are read again: one was added, taken away or changed.
void tmail_fetch_accounts_again(struct tmail_fetch_account *a);
// ix.log's line of a failure: what was being done and what class of failure it was, never the server's words or whose
// mail.
void tmail_fetch_log(const struct tmail_fetch_account *a, str what, struct tmail_class class);
// tmail_endpoint's, ctx the account: each connection is known from its first moment to its last, so the account's end
// shuts it.
void tmail_fetch_using(void *ctx, struct tmail_conn *conn, bool up);
// Now, in Unix seconds.
int64_t tmail_fetch_now(void);
// The folder of this name; nullptr when the server has none.
struct tmail_fetch_folder *tmail_fetch_folder(struct tmail_fetch_account *a, str name);
// A call of tuimail's, its answer from arena.
STATUS enum status tmail_fetch_ask(struct tmail_fetch_account *a, const struct lang_call *call, struct allocator *arena,
                                   const void *in, void *out);
// tmail_fetch_lost for a failure that leaves the connection out of step, else tmail_fetch_more: the server said no.
enum tmail_fetch_end tmail_fetch_failed(const struct tmail_err *err);
// What came put to the day's count, which is the database's, so it goes on after an update and on the next PC; and ahead,
// what is about to come, counted first, but for what is left of an earlier one. A few bytes alone wait for more.
enum tmail_fetch_end tmail_fetch_count(struct tmail_fetch_account *a, uint64_t ahead);
// So many of the bytes counted ahead last won't come now, their downloads not begun: they are left for the next.
void tmail_fetch_count_left(struct tmail_fetch_account *a, uint64_t bytes);
// The day's count, without what is left.
uint64_t tmail_fetch_counted(const struct tmail_fetch_account *a);
// When this day of the count is over (platform_timer_ms).
uint64_t tmail_fetch_day_over(void);

// ---- the mail (fetch_mail.c)

// The folders there are, and what the database has of each: a->folders made anew.
enum tmail_fetch_end tmail_fetch_folders(struct tmail_fetch_account *a);
// What's new in f since it was last looked at, and what has changed or gone: of the newest, or in all of it.
enum tmail_fetch_end tmail_fetch_check(struct tmail_fetch_account *a, struct tmail_fetch_folder *f, bool all);
// Some older headers, or some messages for the archive: one folder's; tmail_fetch_idle once every folder has all.
enum tmail_fetch_end tmail_fetch_older(struct tmail_fetch_account *a);
enum tmail_fetch_end tmail_fetch_archive(struct tmail_fetch_account *a);
// A message he opened that isn't here yet: kept in the archive, or, when that leaves it out, as one opened. why, when
// it isn't empty after, says why it can't be.
enum tmail_fetch_end tmail_fetch_body(struct tmail_fetch_account *a, str folder, uint32_t uidvalidity, uint32_t uid,
                                      struct buf *why);
// Headers put, however far what is kept of folder goes.
STATUS enum status tmail_fetch_put(struct tmail_fetch_account *a, str folder, const struct tmail_header *headers,
                                   size_t n);
// The messages gone from folder on the server.
STATUS enum status tmail_fetch_gone(struct tmail_fetch_account *a, str folder, const uint32_t *uids, size_t n);
void tmail_fetch_folders_drop(struct tmail_fetch_folders *list);

// ---- what was asked (fetch_asked.c)

// Makes what is asked of the account's servers, all of it, in order.
enum tmail_fetch_end tmail_fetch_asked(struct tmail_fetch_account *a);

// ---- what holds none of that up (fetch_aside.c)

struct tmail_rec_asked;
// Whether r is made there: a search on the server, or a list's one-click unsubscribe.
bool tmail_fetch_is_aside(const struct tmail_rec_asked *r);
// Makes those, until the account ends.
void tmail_fetch_aside(struct tmail_fetch_account *a);

#endif
