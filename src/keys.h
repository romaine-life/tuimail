// How tuimail's records are keyed and ordered (keys.c): what its database's two halves, and what is brought into it,
// agree on.
#ifndef TMAIL_KEYS_H
#define TMAIL_KEYS_H

#include <base.h>

// The folder of each account that holds its archive: tuimail's alone (tmail.h).
#define TMAIL_ARCHIVE_FOLDER "Archive \xC2\xB7 kept"
// The first number ix itself gives a message there. Its session's were its store's rows', from 1 on, far below: so none
// is given twice, whether the session's archive is loaded before ix archives its first or after.
#define TMAIL_ARCHIVE_FIRST 1'000'000'000U
// And the one that keys what the mail servers are still to be asked (tuimail.asked), tuimail's alone too.
#define TMAIL_ASKED_FOLDER "Asked \xC2\xB7 waiting"
// Why the archive leaves a message out (tuimail.message's passed).
#define TMAIL_PASSED_BULK 1U
#define TMAIL_PASSED_REFUSED 2U
// An account's state (tuimail.account's) while the version of ix that runs fetches no mail: it takes nothing asked.
#define TMAIL_ACCOUNT_OFF "off"
// Changes are kept this long (seconds), and at most TMAIL_MAX_CHANGES.
#define TMAIL_KEEP_CHANGES_FOR ((int64_t)30 * 24 * 3600)
#define TMAIL_MAX_CHANGES 1000

// A body whole in its record up to TMAIL_INLINE_BODY; past it, in parts of TMAIL_BODY_PART, each a record of its own.
#define TMAIL_INLINE_BODY ((size_t)256 << 10U)
#define TMAIL_BODY_PART ((size_t)256 << 10U)
// An archived message's words in pieces of at most this.
#define TMAIL_WORDS_PIECE ((size_t)256 << 10U)

// Each empties key first. The key of an account's records (folder and uid nullptr), or a folder's, which begin each of
// its messages'; or a message's, which its body has too. An account and a folder each as their length, a colon and their
// bytes, so any name keys exactly; a UID as ten digits, so a folder's messages list in UID order.
void tmail_key(struct buf *key, str account, const str *folder, const uint32_t *uid);
// A counter's: of the last UID a folder kept here gave ("local:"), or of an account's folders' all (folder nullptr).
void tmail_key_local(struct buf *key, str account, const str *folder);
// A change's: its id, twenty digits.
void tmail_key_change(struct buf *key, int64_t id);
// Part n of the body at body; piece n of its words.
void tmail_key_part(struct buf *key, str body, uint32_t n);
void tmail_key_words(struct buf *key, str body, uint32_t n);

// FNV-1a, 64 bits, on from h (TMAIL_HASH_START at first): a big body's check.
#define TMAIL_HASH_START 0xCBF29CE484222325ULL
uint64_t tmail_hash(uint64_t h, str bytes);

// A message's place among its folder's, and its order among its account's: each sorts as its date, then its UID, do,
// after its folder's or its account's hash, in hex. And the first and last such text a folder (or, with nullptr, an
// account) can have.
void tmail_orders(str account, str folder, int64_t date, uint32_t uid, struct buf *place, struct buf *order);
void tmail_order_ends(str account, const str *folder, struct buf *low, struct buf *high);

// ASCII's letters lowered alone (SQL's lower()), appended; and whether text begins with, or holds, word, ASCII's
// letters in either case alike (SQL's LIKE).
void tmail_lower_ascii(str text, struct buf *out);
bool tmail_begins_like(str text, str word);
bool tmail_holds_like(str text, str word);

// The next word of text from *at, as the words index reads one: a run of letters and digits, and of any byte past
// ASCII. False when there are no more.
bool tmail_next_word(str text, size_t *at, str *word);

#endif
