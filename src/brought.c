// tuimail's records from before its database (backend plan 5.7): the eight types on the house's log (gen/tuimail_old),
// put in the database by its call Bring, once for all PCs, and left where they are. The database says that it is done
// (tmail_brought_say), so a message deleted since is never brought back. It goes once every PC has run it.
#include "brought.h"

#include "tuimail.h"

#include <house_pc.h>
#include <platform/core.h>
#include <platform/thread.h>

#include "tuimail_old/records.h"
#include "tuimail_old/records.inc"

// How long ix's own bring waits for this PC's member while ix starts.
#define BROUGHT_UP_MS 30000U
// What one call puts at most, about: well inside one change.
enum : size_t { BRING_PUTS = 256, BRING_BYTES = (size_t)256 * 1024 };

// A page of one type's rows, in the arena, and the key it goes on after.
struct brought_page {
    struct allocator *a;
    const struct lang_desc *desc;
    struct tmail_rec_keyed items[BRING_PUTS];
    size_t len, bytes;
};

static bool brought_row(struct brought_page *p, str key, const void *record) {
    // The same fields, numbered alike: its bytes are the database's record's.
    struct buf bytes;
    buf_init(&bytes, p->a);
    lang_encode(p->desc, record, &bytes);
    p->items[p->len++] = (struct tmail_rec_keyed){.key = lang_str_copy(p->a, key), .bytes = buf_str(&bytes)};
    p->bytes += bytes.len;
    return p->len < BRING_PUTS && p->bytes < BRING_BYTES;
}

STATUS static enum status brought_read_counter(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_change(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_address(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_pending_delete(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_message(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_body_part(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_body(struct house_host *h, struct brought_page *p, str after, struct error *err);
STATUS static enum status brought_read_folder(struct house_host *h, struct brought_page *p, str after, struct error *err);
typedef enum status brought_read_fn(struct house_host *h, struct brought_page *p, str after, struct error *err);
#define BROUGHT_READ(type)                                                                                         \
    static bool brought_##type(void *ctx, str key, uint64_t version, const struct tmail_old_##type *record) {      \
        (void)version;                                                                                             \
        return brought_row(ctx, key, record);                                                                      \
    }                                                                                                              \
    static enum status brought_read_##type(struct house_host *h, struct brought_page *p, str after,                \
                                           struct error *err) {                                                    \
        p->desc = &tmail_old_##type##_desc;                                                                        \
        return tmail_old_##type##_list(h, alloc_heap(), after, brought_##type, p, err);                            \
    }
BROUGHT_READ(counter)
BROUGHT_READ(change)
BROUGHT_READ(address)
BROUGHT_READ(pending_delete)
BROUGHT_READ(message)
BROUGHT_READ(body_part)
BROUGHT_READ(body)
BROUGHT_READ(folder)

// The counters first, so no number is given twice; a body after its parts; the folders last, as one says which of its
// messages are kept.
static const struct {
    const char *type;
    brought_read_fn *read;
} brought_types[] = {
    {"tuimail.counter", brought_read_counter},     {"tuimail.change", brought_read_change},
    {"tuimail.address", brought_read_address},     {"tuimail.pending-delete", brought_read_pending_delete},
    {"tuimail.message", brought_read_message},     {"tuimail.body-part", brought_read_body_part},
    {"tuimail.body", brought_read_body},           {"tuimail.folder", brought_read_folder},
};

STATUS static enum status brought_type(struct house_host *h, const struct lang_line *line, str type,
                                       brought_read_fn *read, struct tmail_log_brought *out, struct error *err) {
    struct buf after;
    buf_init(&after, alloc_heap());
    enum status st = status_ok;
    for (bool more = true; st == status_ok && more;) {
        struct alloc_arena arena;
        alloc_arena_init(&arena, alloc_heap());
        struct brought_page *p = ALLOC_ZEROED(&arena.allocator, struct brought_page, 1);
        p->a = &arena.allocator;
        st = read(h, p, buf_str(&after), err);
        if (st == status_ok) {
            st = str_eq(type, STR("tuimail.body")) ? tmail_bring_bodies(line, p->items, p->len, &out->put, err)
                                                    : tmail_bring(line, type, p->items, p->len, &out->put, err);
        }
        out->on += p->len;
        more = p->len > 0;
        if (more) {
            buf_clear(&after);
            buf_put(&after, p->items[p->len - 1].key);
        }
        alloc_arena_finish(&arena);
    }
    buf_drop(&after);
    return st;
}

static void brought_declared(void *ctx, struct house_node *node) {
    *(bool *)ctx = tmail_old_records_declared_on(node);
}

enum status tmail_bring_log(struct house_host *host, const struct lang_line *line, struct tmail_log_brought *out,
                            struct error *err) {
    *out = (struct tmail_log_brought){};
    enum status st = tmail_brought_done(line, &out->done, err);
    if (st == status_ok && !out->done) {
        bool declared = false; // not: a house that never had any
        st = house_host_call(host, brought_declared, &declared, err);
        for (size_t t = 0; declared && st == status_ok && t < sizeof brought_types / sizeof brought_types[0]; t++) {
            st = brought_type(host, line, str_from(brought_types[t].type), brought_types[t].read, out, err);
        }
        st = st == status_ok ? tmail_brought_say(line, err) : st;
    }
    return st;
}

enum status tmail_bring_before(struct error *err) {
    static struct platform_mutex lock = PLATFORM_MUTEX_INIT;
    static bool made; // this run's
    platform_mutex_lock(&lock);
    bool was = made;
    platform_mutex_unlock(&lock);
    if (was) {
        return status_ok;
    }
    struct house_host *h = house_pc_host(BROUGHT_UP_MS, err);
    const struct lang_line line = tmail_line();
    struct tmail_log_brought what = {};
    // Not from a copy that hasn't had what the PCs share: it would be taken for none.
    if (h == nullptr || !house_pc_readable(err) || tmail_bring_log(h, &line, &what, err) != status_ok) {
        return status_failed;
    }
    platform_mutex_lock(&lock);
    made = true;
    platform_mutex_unlock(&lock);
    if (!what.done) {
        struct buf text;
        buf_init(&text, alloc_heap());
        buf_format(&text, "%zu of %zu", what.put, what.on);
        platform_log_fields(logline_level_info, STR("tuimail: what lay on the house's log is in its database"),
                            &(struct platform_log_field){STR("put"), buf_str(&text), true}, 1);
        buf_drop(&text);
    }
    return status_ok;
}
