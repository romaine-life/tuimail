// The old cache, tuimail.db, read once for its import into the records (store.c's tmail_store_import),
// without SQLite: its file format read here, read only, as sqlite.org's "Database File Format" gives
// it. A table's rows are walked through its B-tree (interior and leaf table pages, their cells'
// overflow pages), and a page the write-ahead log holds (tuimail.db-wal, committed and checksummed) is
// read from there, as SQLite would read it. Nothing is ever written to either file. What isn't as the
// format says (a page out of range, a loop, a cell past its page) fails the read, never a fault.
//
// The session's store (session.c) is the same file as SQLCipher 4 writes it with a raw key: each page of 4096 bytes is
// AES-256-CBC with an IV of its own, and an HMAC-SHA512 over that, the IV and the page's number (little-endian), both at
// its end. The file's first 16 bytes are the salt, in place of SQLite's head. The log's pages are the same.
#include "tmail.h"

#include <mbedtls/constant_time.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <string.h>

#include "platform/file.h"
#include "platform/secret.h"

// The most a table's B-tree is deep, and the most one row holds: past them the file is damaged.
#define OLD_DB_MAX_DEPTH 40U
#define OLD_DB_MAX_PAYLOAD ((size_t)64 << 20U)

enum : size_t { OLD_SEALED_PAGE = 4096, OLD_SALT = 16, OLD_IV = 16, OLD_MAC = 64, OLD_SEALED = OLD_IV + OLD_MAC };

struct tmail_old_db {
    struct platform_file file;
    struct allocator *a; // what its pages are opened into, and its rows given from
    uint32_t page_size;
    uint32_t usable; // the page size less the bytes each page reserves
    uint32_t pages;
    struct buf wal;   // the write-ahead log, whole
    uint64_t *wal_at; // for each page (from 1): where its newest committed frame's data starts in wal, or 0
    size_t wal_pages; // how many wal_at holds
    psa_key_id_t aes, mac; // a sealed one's keys, or 0
    bool logged;           // a log was beside it, and is read
};

// Numbers in s at at, which the caller has checked are in it.
static uint32_t old_byte(str s, size_t at) {
    return (uint8_t)s.ptr[at];
}

static uint32_t old_be16(str s, size_t at) {
    return (old_byte(s, at) << 8U) | old_byte(s, at + 1);
}

static uint32_t old_be32(str s, size_t at) {
    return (old_byte(s, at) << 24U) | (old_byte(s, at + 1) << 16U) | (old_byte(s, at + 2) << 8U) | old_byte(s, at + 3);
}

static uint32_t old_le32(str s, size_t at) {
    return (old_byte(s, at + 3) << 24U) | (old_byte(s, at + 2) << 16U) | (old_byte(s, at + 1) << 8U) | old_byte(s, at);
}

STATUS static enum status old_damaged(struct tmail_err *err, const char *what) {
    tmail_fail(err, TMAIL_CLASS(store), "the old cache is damaged: %s", what);
    return status_failed;
}

// A varint in s at at, before end: its value and length (0 when it runs past end).
static size_t old_varint(str s, size_t at, size_t end, uint64_t *out) {
    uint64_t v = 0;
    if (end > s.len) {
        end = s.len;
    }
    for (size_t i = 0; i < 9; i++) {
        if (at + i >= end) {
            return 0;
        }
        uint32_t b = old_byte(s, at + i);
        if (i == 8) {
            *out = (v << 8U) | b;
            return 9;
        }
        v = (v << 7U) | (b & 0x7FU);
        if ((b & 0x80U) == 0) {
            *out = v;
            return i + 1;
        }
    }
    return 0;
}

// The log's checksum over the n bytes (a multiple of 8) of w at at, going on from s.
static void old_wal_sum(str w, size_t at, size_t n, bool big, uint32_t s[2]) {
    for (size_t i = at; i + 8 <= at + n; i += 8) {
        uint32_t x0 = big ? old_be32(w, i) : old_le32(w, i);
        uint32_t x1 = big ? old_be32(w, i + 4) : old_le32(w, i + 4);
        s[0] += x0 + s[1];
        s[1] += x1 + s[0];
    }
}

struct old_frame {
    uint32_t page;
    uint64_t at;
};

static void old_wal_place(struct tmail_old_db *db, uint32_t page, uint64_t at) {
    if (page >= db->wal_pages) {
        size_t cap = (size_t)page + 1 > db->wal_pages * 2 ? (size_t)page + 1 : db->wal_pages * 2;
        uint64_t *grown = ALLOC_ZEROED(alloc_heap(), uint64_t, cap);
        for (size_t i = 0; i < db->wal_pages; i++) {
            grown[i] = db->wal_at[i];
        }
        ALLOC_DROP(alloc_heap(), db->wal_at, db->wal_pages);
        db->wal_at = grown;
        db->wal_pages = cap;
    }
    db->wal_at[page] = at;
}

// The pages the log holds whole: every frame up to its last commit whose salts and checksums are
// right. False for a log that isn't one, or is another database's page size.
static bool old_wal_read(struct tmail_old_db *db, uint32_t *pages) {
    str w = buf_str(&db->wal);
    if (w.len < 32) {
        return false;
    }
    uint32_t magic = old_be32(w, 0);
    if (magic != 0x377F0682U && magic != 0x377F0683U) {
        return false;
    }
    bool big = magic == 0x377F0683U;
    uint32_t ps = old_be32(w, 8);
    if (ps != db->page_size) {
        return false;
    }
    uint32_t s[2] = {0, 0};
    old_wal_sum(w, 0, 24, big, s);
    if (s[0] != old_be32(w, 24) || s[1] != old_be32(w, 28)) {
        return false;
    }
    size_t frame = 24 + (size_t)ps;
    // The frames of the transaction being read, the log's at its commit.
    struct old_frame *pending = nullptr;
    size_t pending_len = 0;
    size_t pending_cap = 0;
    for (size_t off = 32; off + frame <= w.len; off += frame) {
        if (old_be32(w, off + 8) != old_be32(w, 16) || old_be32(w, off + 12) != old_be32(w, 20)) {
            break;
        }
        old_wal_sum(w, off, 8, big, s);
        old_wal_sum(w, off + 24, ps, big, s);
        uint32_t page = old_be32(w, off);
        if (s[0] != old_be32(w, off + 16) || s[1] != old_be32(w, off + 20) || page == 0) {
            break;
        }
        if (pending_len == pending_cap) {
            size_t cap = pending_cap == 0 ? 64 : pending_cap * 2;
            struct old_frame *grown = ALLOC_ZEROED(alloc_heap(), struct old_frame, cap);
            for (size_t i = 0; i < pending_len; i++) {
                grown[i] = pending[i];
            }
            ALLOC_DROP(alloc_heap(), pending, pending_cap);
            pending = grown;
            pending_cap = cap;
        }
        pending[pending_len++] = (struct old_frame){page, off + 24};
        uint32_t commit = old_be32(w, off + 4);
        if (commit == 0) {
            continue;
        }
        *pages = commit;
        for (size_t i = 0; i < pending_len; i++) {
            old_wal_place(db, pending[i].page, pending[i].at);
        }
        pending_len = 0;
    }
    ALLOC_DROP(alloc_heap(), pending, pending_cap);
    return true;
}

STATUS static enum status old_key(psa_key_type_t type, psa_algorithm_t alg, psa_key_usage_t usage,
                                  const uint8_t bytes[TMAIL_SESSION_KEY], psa_key_id_t *id) {
    psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&at, type);
    psa_set_key_bits(&at, TMAIL_SESSION_KEY * (size_t)8);
    psa_set_key_usage_flags(&at, usage);
    psa_set_key_algorithm(&at, alg);
    return psa_import_key(&at, bytes, TMAIL_SESSION_KEY, id) == PSA_SUCCESS ? status_ok : status_failed;
}

STATUS static enum status old_mac(psa_key_id_t key, str a, str b, uint8_t out[OLD_MAC]) {
    psa_mac_operation_t op = PSA_MAC_OPERATION_INIT;
    size_t got = 0;
    bool made = psa_mac_sign_setup(&op, key, PSA_ALG_HMAC(PSA_ALG_SHA_512)) == PSA_SUCCESS &&
                psa_mac_update(&op, (const uint8_t *)a.ptr, a.len) == PSA_SUCCESS &&
                psa_mac_update(&op, (const uint8_t *)b.ptr, b.len) == PSA_SUCCESS &&
                psa_mac_sign_finish(&op, out, OLD_MAC, &got) == PSA_SUCCESS && got == OLD_MAC;
    (void)psa_mac_abort(&op);
    return made ? status_ok : status_failed;
}

// The pages' two keys: the store's own, and PBKDF2-HMAC-SHA512 of it, two rounds, with the salt each byte xor 0x3a.
STATUS static enum status old_keys(struct tmail_old_db *db, const uint8_t key[TMAIL_SESSION_KEY], str salt) {
    char mixed[OLD_SALT];
    for (size_t i = 0; i < OLD_SALT; i++) {
        mixed[i] = (char)((uint8_t)salt.ptr[i] ^ 0x3AU);
    }
    psa_key_id_t from = 0;
    uint8_t one[OLD_MAC], two[OLD_MAC];
    bool made = old_key(PSA_KEY_TYPE_HMAC, PSA_ALG_HMAC(PSA_ALG_SHA_512), PSA_KEY_USAGE_SIGN_MESSAGE, key, &from) ==
                    status_ok &&
                old_mac(from, (str){mixed, OLD_SALT}, (str){"\0\0\0\1", 4}, one) == status_ok &&
                old_mac(from, (str){(const char *)one, OLD_MAC}, STR(""), two) == status_ok;
    (void)psa_destroy_key(from);
    for (size_t i = 0; made && i < TMAIL_SESSION_KEY; i++) {
        one[i] ^= two[i];
    }
    made = made &&
           old_key(PSA_KEY_TYPE_HMAC, PSA_ALG_HMAC(PSA_ALG_SHA_512), PSA_KEY_USAGE_SIGN_MESSAGE, one, &db->mac) ==
               status_ok &&
           old_key(PSA_KEY_TYPE_AES, PSA_ALG_CBC_NO_PADDING, PSA_KEY_USAGE_DECRYPT, key, &db->aes) == status_ok;
    mbedtls_platform_zeroize(one, sizeof one);
    mbedtls_platform_zeroize(two, sizeof two);
    return made ? status_ok : status_failed;
}

// Page n, sealed, opened where it lies: its first 16 bytes on page 1 stay the salt, which nothing reads.
STATUS static enum status old_unseal(const struct tmail_old_db *db, uint32_t n, struct buf *page,
                                     struct tmail_err *err) {
    size_t from = n == 1 ? OLD_SALT : 0, len = OLD_SEALED_PAGE - OLD_SEALED - from;
    const char number[] = {(char)n, (char)(n >> 8U), (char)(n >> 16U), (char)(n >> 24U)};
    uint8_t mac[OLD_MAC], plain[OLD_SEALED_PAGE];
    str p = buf_str(page);
    if (old_mac(db->mac, str_slice(p, from, len + OLD_IV), (str){number, sizeof number}, mac) != status_ok ||
        mbedtls_ct_memcmp(mac, &p.ptr[OLD_SEALED_PAGE - OLD_MAC], OLD_MAC) != 0) {
        tmail_fail(err, TMAIL_CLASS(store),
                   "page %u of the session's store doesn't open: another key, or a copy that isn't whole", (unsigned)n);
        return status_failed;
    }
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t got = 0, more = 0;
    bool opened = psa_cipher_decrypt_setup(&op, db->aes, PSA_ALG_CBC_NO_PADDING) == PSA_SUCCESS &&
                  psa_cipher_set_iv(&op, (const uint8_t *)&p.ptr[from + len], OLD_IV) == PSA_SUCCESS &&
                  psa_cipher_update(&op, (const uint8_t *)&p.ptr[from], len, plain, sizeof plain, &got) == PSA_SUCCESS &&
                  psa_cipher_finish(&op, &plain[got], sizeof plain - got, &more) == PSA_SUCCESS && got + more == len;
    (void)psa_cipher_abort(&op);
    if (!opened) {
        return old_damaged(err, "a page that can't be opened");
    }
    memcpy(&page->ptr[from], plain, len);
    mbedtls_platform_zeroize(plain, sizeof plain);
    return status_ok;
}

STATUS enum status tmail_old_db_open(str path, const uint8_t *key, struct tmail_old_db **out, struct tmail_err *err) {
    *out = nullptr;
    struct tmail_old_db *db = ALLOC_ZEROED(alloc_heap(), struct tmail_old_db, 1);
    db->a = alloc_heap();
    buf_init(&db->wal, alloc_heap());
    struct error e;
    if (platform_file_open(path, platform_open_read, &db->file, &e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        buf_drop(&db->wal);
        ALLOC_DROP(alloc_heap(), db, 1);
        return status_failed;
    }
    char bytes[100];
    size_t got = 0;
    uint64_t length = 0;
    enum status s = platform_file_length(db->file, &length, &e);
    if (s == status_ok) {
        s = platform_file_read_some(db->file, bytes, sizeof bytes, &got, &e);
    }
    if (s != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        tmail_old_db_close(db);
        return status_failed;
    }
    str head = {bytes, got};
    bool plain = got == sizeof bytes && str_eq(str_slice(head, 0, 16), (str){"SQLite format 3", 16});
    if (got < sizeof bytes || plain == (key != nullptr)) {
        tmail_old_db_close(db);
        return old_damaged(err, key != nullptr ? "it isn't sealed, as the session's store is" : "it isn't a SQLite file");
    }
    uint32_t pages = 0;
    if (key != nullptr) {
        db->page_size = OLD_SEALED_PAGE;
        db->usable = OLD_SEALED_PAGE - OLD_SEALED;
        pages = (uint32_t)(length / OLD_SEALED_PAGE);
        if (netclient_crypto_start(&e) != status_ok || old_keys(db, key, head) != status_ok) {
            tmail_old_db_close(db);
            tmail_fail(err, TMAIL_CLASS(store), "the session's key can't be used");
            return status_failed;
        }
    } else {
        uint32_t ps = old_be16(head, 16);
        db->page_size = ps == 1 ? 65536U : ps;
        uint32_t reserved = old_byte(head, 20);
        if (db->page_size < 512 || (db->page_size & (db->page_size - 1)) != 0 || reserved > 64 ||
            old_be32(head, 56) != 1) {
            tmail_old_db_close(db);
            return old_damaged(err, "its header");
        }
        db->usable = db->page_size - reserved;
        pages = old_be32(head, 28);
        if (pages == 0 || old_be32(head, 24) != old_be32(head, 92)) {
            pages = (uint32_t)(length / db->page_size);
        }
    }
    // Its log, when there is one: what was written last may be there alone.
    struct buf wal_path;
    buf_init(&wal_path, alloc_heap());
    buf_put(&wal_path, path);
    buf_put(&wal_path, STR("-wal"));
    if (platform_is_file(buf_str(&wal_path)) && platform_file_read(buf_str(&wal_path), &db->wal, &e) != status_ok) {
        buf_drop(&wal_path);
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        tmail_old_db_close(db);
        return status_failed;
    }
    buf_drop(&wal_path);
    db->logged = old_wal_read(db, &pages);
    if (key != nullptr && db->wal.len > 0 && !db->logged) {
        tmail_old_db_close(db);
        tmail_fail(err, TMAIL_CLASS(store), "the log beside the session's store isn't whole: copy both again");
        return status_failed;
    }
    db->pages = pages;
    *out = db;
    return status_ok;
}

void tmail_old_db_close(struct tmail_old_db *db) {
    if (db == nullptr) {
        return;
    }
    platform_file_close(&db->file);
    (void)psa_destroy_key(db->aes);
    (void)psa_destroy_key(db->mac);
    buf_drop(&db->wal);
    ALLOC_DROP(alloc_heap(), db->wal_at, db->wal_pages);
    ALLOC_DROP(alloc_heap(), db, 1);
}

void tmail_old_db_secret(struct tmail_old_db *db) {
    db->a = platform_secret_heap();
}

bool tmail_old_db_logged(const struct tmail_old_db *db) {
    return db->logged;
}

// Page n (from 1) into out, whole.
STATUS static enum status old_page(struct tmail_old_db *db, uint32_t n, struct buf *out, struct tmail_err *err) {
    buf_clear(out);
    if (n == 0 || n > db->pages) {
        return old_damaged(err, "a page past its end");
    }
    if (n < db->wal_pages && db->wal_at[n] != 0) {
        buf_put(out, str_slice(buf_str(&db->wal), (size_t)db->wal_at[n], db->page_size));
        return db->mac != 0 ? old_unseal(db, n, out, err) : status_ok;
    }
    struct error e;
    if (platform_file_seek(db->file, (int64_t)(n - 1) * db->page_size, &e) != status_ok) {
        tmail_fail_from(err, TMAIL_CLASS(store), &e);
        return status_failed;
    }
    buf_reserve(out, db->page_size);
    while (out->len < db->page_size) {
        size_t got = 0;
        if (platform_file_read_some(db->file, &out->ptr[out->len], db->page_size - out->len, &got, &e) != status_ok) {
            tmail_fail_from(err, TMAIL_CLASS(store), &e);
            return status_failed;
        }
        if (got == 0) {
            return old_damaged(err, "a page cut short");
        }
        out->len += got;
    }
    return db->mac != 0 ? old_unseal(db, n, out, err) : status_ok;
}

// A record's columns, from its payload: each points into it.
STATUS static enum status old_columns(str payload, struct tmail_old_value *cols, size_t cap, size_t *n,
                                      struct tmail_err *err) {
    uint64_t header = 0;
    size_t at = old_varint(payload, 0, payload.len, &header);
    if (at == 0 || header > payload.len) {
        return old_damaged(err, "a row's header");
    }
    size_t body = (size_t)header;
    *n = 0;
    while (at < header && *n < cap) {
        uint64_t type = 0;
        size_t used = old_varint(payload, at, (size_t)header, &type);
        if (used == 0) {
            return old_damaged(err, "a row's header");
        }
        at += used;
        struct tmail_old_value *v = &cols[(*n)++];
        *v = (struct tmail_old_value){.kind = tmail_old_null};
        static const uint8_t widths[] = {0, 1, 2, 3, 4, 6, 8, 8};
        if (type >= 1 && type <= 7) {
            size_t w = widths[type];
            if (body + w > payload.len) {
                return old_damaged(err, "a row's value");
            }
            uint64_t u = 0;
            for (size_t i = 0; i < w; i++) {
                u = (u << 8U) | old_byte(payload, body + i);
            }
            body += w;
            if (type == 7) {
                double d;
                memcpy(&d, &u, sizeof d);
                *v = (struct tmail_old_value){.kind = tmail_old_real, .r = d};
            } else {
                // Sign-extended from its width.
                unsigned shift = 64U - 8U * (unsigned)w;
                *v = (struct tmail_old_value){.kind = tmail_old_int, .i = (int64_t)(u << shift) >> shift};
            }
        } else if (type == 8 || type == 9) {
            *v = (struct tmail_old_value){.kind = tmail_old_int, .i = type == 9 ? 1 : 0};
        } else if (type >= 12) {
            uint64_t len = (type - 12) / 2;
            if (len > payload.len - body) {
                return old_damaged(err, "a row's value");
            }
            *v = (struct tmail_old_value){.kind = (type & 1U) != 0 ? tmail_old_text : tmail_old_blob,
                                          .s = str_slice(payload, body, (size_t)len)};
            body += (size_t)len;
        } else if (type != 0) {
            return old_damaged(err, "a row's value");
        }
    }
    return status_ok;
}

struct old_walk {
    struct tmail_old_db *db;
    tmail_old_row_fn *row;
    void *ctx;
    int64_t after; // rows up to this number are passed over, their pages unread
    struct buf payload;
    struct buf overflow;
    uint32_t visited; // pages read, at most the file's: a loop ends there
    bool stopped;
};

// A leaf cell's payload, whole, from page at at: what's on it and on its overflow pages.
STATUS static enum status old_payload(struct old_walk *w, str page, size_t at, uint64_t size, struct tmail_err *err) {
    struct tmail_old_db *db = w->db;
    buf_clear(&w->payload);
    if (size > OLD_DB_MAX_PAYLOAD) {
        return old_damaged(err, "a row too big");
    }
    size_t u = db->usable;
    size_t x = u - 35;
    size_t local = (size_t)size;
    if (size > x) {
        size_t m = ((u - 12) * 32 / 255) - 23;
        size_t k = m + (((size_t)size - m) % (u - 4));
        local = k <= x ? k : m;
    }
    if (at + local > page.len || (local < size && at + local + 4 > page.len)) {
        return old_damaged(err, "a cell past its page");
    }
    buf_put(&w->payload, str_slice(page, at, local));
    uint32_t next = local < size ? old_be32(page, at + local) : 0;
    while (w->payload.len < size) {
        if (next == 0 || ++w->visited > db->pages) {
            return old_damaged(err, "an overflow chain");
        }
        if (old_page(db, next, &w->overflow, err) != status_ok) {
            return status_failed;
        }
        str o = buf_str(&w->overflow);
        size_t take = (size_t)size - w->payload.len;
        if (take > u - 4) {
            take = u - 4;
        }
        buf_put(&w->payload, str_slice(o, 4, take));
        next = old_be32(o, 0);
    }
    return status_ok;
}

STATUS static enum status old_walk_page(struct old_walk *w, uint32_t n, uint32_t depth, struct tmail_err *err);

// One cell of a table's page: a child's pages, or a row.
STATUS static enum status old_walk_cell(struct old_walk *w, str p, size_t at, bool interior, uint32_t depth,
                                        struct tmail_err *err) {
    uint64_t size = 0;
    uint64_t rowid = 0; // an interior cell's: the last one in its child
    size_t a = interior ? 4 : old_varint(p, at, p.len, &size);
    size_t b = a == 0 ? 0 : old_varint(p, at + a, p.len, &rowid);
    if (b == 0) {
        return old_damaged(err, "a cell past its page");
    }
    if ((int64_t)rowid <= w->after) {
        return status_ok;
    }
    if (interior) {
        return old_walk_page(w, old_be32(p, at), depth + 1, err);
    }
    if (old_payload(w, p, at + a + b, size, err) != status_ok) {
        return status_failed;
    }
    enum { OLD_MAX_COLUMNS = 32 };
    struct tmail_old_value cols[OLD_MAX_COLUMNS];
    size_t count = 0;
    if (old_columns(buf_str(&w->payload), cols, OLD_MAX_COLUMNS, &count, err) != status_ok) {
        return status_failed;
    }
    if (!w->row(w->ctx, (int64_t)rowid, cols, count)) {
        w->stopped = true;
    }
    return status_ok;
}

STATUS static enum status old_walk_page(struct old_walk *w, uint32_t n, uint32_t depth, struct tmail_err *err) {
    if (depth > OLD_DB_MAX_DEPTH || ++w->visited > w->db->pages) {
        return old_damaged(err, "a table's tree");
    }
    struct buf page;
    buf_init(&page, w->db->a);
    enum status s = old_page(w->db, n, &page, err);
    str p = str_slice(buf_str(&page), 0, s == status_ok ? w->db->usable : 0);
    size_t head = n == 1 ? 100 : 0;
    uint32_t type = s == status_ok ? old_byte(p, head) : 0;
    if (s == status_ok && type != 0x05 && type != 0x0D) {
        s = old_damaged(err, "a table's page");
    }
    bool interior = type == 0x05;
    size_t ptrs = head + (interior ? 12U : 8U);
    uint32_t cells = s == status_ok ? old_be16(p, head + 3) : 0;
    if (s == status_ok && ptrs + 2 * (size_t)cells > p.len) {
        s = old_damaged(err, "a table's page");
    }
    for (uint32_t i = 0; s == status_ok && !w->stopped && i < cells; i++) {
        uint32_t at = old_be16(p, ptrs + 2 * (size_t)i);
        if (at < ptrs || at >= p.len) {
            s = old_damaged(err, "a cell past its page");
            break;
        }
        s = old_walk_cell(w, p, at, interior, depth, err);
    }
    if (s == status_ok && !w->stopped && interior) {
        s = old_walk_page(w, old_be32(p, head + 8), depth + 1, err);
    }
    buf_drop(&page);
    return s;
}

STATUS static enum status old_walk_tree(struct tmail_old_db *db, uint32_t root, int64_t after, tmail_old_row_fn *row,
                                        void *ctx, struct tmail_err *err) {
    struct old_walk w = {.db = db, .row = row, .ctx = ctx, .after = after};
    buf_init(&w.payload, db->a);
    buf_init(&w.overflow, db->a);
    enum status s = old_walk_page(&w, root, 0, err);
    buf_drop(&w.payload);
    buf_drop(&w.overflow);
    return s;
}

struct old_find {
    str name;
    uint32_t root;
};

// sqlite_schema's rows: type, name, tbl_name, rootpage, sql.
static bool old_find_table(void *ctx, int64_t rowid, const struct tmail_old_value *cols, size_t n) {
    (void)rowid;
    struct old_find *f = ctx;
    if (n >= 4 && cols[0].kind == tmail_old_text && str_eq(cols[0].s, STR("table")) && cols[1].kind == tmail_old_text &&
        str_eq(cols[1].s, f->name) && cols[3].kind == tmail_old_int && cols[3].i > 0 && cols[3].i <= UINT32_MAX) {
        f->root = (uint32_t)cols[3].i;
        return false;
    }
    return true;
}

STATUS enum status tmail_old_db_rows(struct tmail_old_db *db, str table, int64_t after, tmail_old_row_fn *row, void *ctx,
                                     bool *found, struct tmail_err *err) {
    struct old_find f = {.name = table};
    *found = false;
    if (old_walk_tree(db, 1, TMAIL_OLD_ALL, old_find_table, &f, err) != status_ok) {
        return status_failed;
    }
    if (f.root == 0) {
        return status_ok;
    }
    *found = true;
    return old_walk_tree(db, f.root, after, row, ctx, err);
}
