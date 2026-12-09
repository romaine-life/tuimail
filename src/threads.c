// Conversations: the list's messages put in threads by what answers what (Message-ID,
// In-Reply-To, References), the conversation with the newest message first, each in the order it
// was written, replies under what they answer. threads.rs, ported.
//
// Those headers are the sender's: anyone can make a message look like a reply in a conversation
// whose Message-ID they know. Every row still says who it's from.
#include "tmail.h"

#include <stdlib.h>

// A message this far down a conversation starts another: checking that a reply doesn't answer
// itself walks up this far at most.
enum : size_t { threads_max_chain = 1000 };
#define THREADS_NONE SIZE_MAX

void tmail_placed_list_drop(struct tmail_placed_list *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].tree);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_placed_list){0};
}

// A Message-ID's first message, by open addressing.
struct threads_slot {
    str id;
    size_t index;
};

struct threads_map {
    struct threads_slot *slots;
    size_t cap; // a power of two
};

static uint64_t threads_hash(str s) {
    uint64_t h = 0xcbf29ce484222325U;
    for (size_t i = 0; i < s.len; i++) {
        h ^= (unsigned char)s.ptr[i];
        h *= 0x100000001b3U;
    }
    return h;
}

static struct threads_slot *threads_find(struct threads_map *m, str id) {
    size_t i = (size_t)threads_hash(id) & (m->cap - 1);
    while (m->slots[i].index != THREADS_NONE && !str_eq(m->slots[i].id, id)) {
        i = (i + 1) & (m->cap - 1);
    }
    return &m->slots[i];
}

// The lines before a message: for each level above, "│ " if more comes there below, and its own
// "├─" or "└─".
static void threads_tree(const bool *more, size_t count, struct buf *out) {
    if (count == 0) {
        return;
    }
    size_t above = count - 1;
    size_t from = above > TMAIL_MAX_DEPTH - 1 ? above - (TMAIL_MAX_DEPTH - 1) : 0;
    for (size_t i = from; i < above; i++) {
        buf_put(out, more[i] ? STR("│ ") : STR("  "));
    }
    buf_put(out, more[above] ? STR("├─") : STR("└─"));
}

// Whether from, or what it answers, all the way up, is message: it can't then answer message
// too. Past threads_max_chain, taken as yes.
static bool threads_answers(const size_t *parent, size_t from, size_t message) {
    size_t at = from;
    for (size_t step = 0; step < threads_max_chain; step++) {
        if (at == THREADS_NONE) {
            return false;
        }
        if (at == message) {
            return true;
        }
        at = parent[at];
    }
    return true;
}

static const struct tmail_thread_in *threads_sorted_by;
static const int64_t *threads_newest_of;

// Children by (date, index).
static int threads_by_date(const void *a, const void *b) {
    size_t x = *(const size_t *)a;
    size_t y = *(const size_t *)b;
    int64_t dx = threads_sorted_by[x].date;
    int64_t dy = threads_sorted_by[y].date;
    if (dx != dy) {
        return dx < dy ? -1 : 1;
    }
    return x < y ? -1 : x > y ? 1 : 0;
}

// Roots by (newest descending, index).
static int threads_by_newest(const void *a, const void *b) {
    size_t x = *(const size_t *)a;
    size_t y = *(const size_t *)b;
    int64_t nx = threads_newest_of[x];
    int64_t ny = threads_newest_of[y];
    if (nx != ny) {
        return nx > ny ? -1 : 1;
    }
    return x < y ? -1 : x > y ? 1 : 0;
}

// A stack entry of the depth-first walk: a message and its levels' "more to come" flags, kept in
// one shared pool as (start, count).
struct threads_frame {
    size_t index;
    size_t start;
    size_t count;
};

struct threads_frames {
    struct allocator *a;
    struct threads_frame *items;
    size_t len;
    size_t cap;
};

struct threads_flags {
    struct allocator *a;
    bool *items;
    size_t len;
    size_t cap;
};

void tmail_threads_arrange(const struct tmail_thread_in *messages, size_t n, const struct tmail_arrived *arrived,
                           size_t arrived_count, struct tmail_placed_list *out) {
    tmail_placed_list_drop(out);
    if (n == 0) {
        return;
    }
    struct allocator *a = alloc_heap();
    // A Message-ID's first message: a copy (in two inboxes) stands alone.
    struct threads_map map = {.cap = 16};
    while (map.cap < n * 2) {
        map.cap *= 2;
    }
    map.slots = ALLOC(a, struct threads_slot, map.cap);
    for (size_t i = 0; i < map.cap; i++) {
        map.slots[i] = (struct threads_slot){.index = THREADS_NONE};
    }
    for (size_t i = 0; i < n; i++) {
        str id = messages[i].message_id;
        if (id.len == 0) {
            continue;
        }
        struct threads_slot *slot = threads_find(&map, id);
        if (slot->index == THREADS_NONE) {
            *slot = (struct threads_slot){id, i};
            continue;
        }
        size_t first = slot->index;
        if (i < arrived_count && first < arrived_count && arrived[i].place == arrived[first].place &&
            arrived[i].uid < arrived[first].uid) {
            slot->index = i;
        }
    }
    // Each message answers the nearest one it names that's here: the one it replies to, else the
    // latest of its references.
    size_t *parent = ALLOC(a, size_t, n);
    for (size_t i = 0; i < n; i++) {
        parent[i] = THREADS_NONE;
    }
    for (size_t i = 0; i < n; i++) {
        str refs = messages[i].references;
        // In-Reply-To, then the references from the end.
        size_t end = refs.len;
        bool first = true;
        for (;;) {
            str id;
            if (first) {
                id = messages[i].in_reply_to;
                first = false;
            } else {
                while (end > 0 && tmail_is_whitespace((unsigned char)refs.ptr[end - 1])) {
                    end--;
                }
                if (end == 0) {
                    break;
                }
                size_t start = end;
                while (start > 0 && !tmail_is_whitespace((unsigned char)refs.ptr[start - 1])) {
                    start--;
                }
                id = str_slice(refs, start, end - start);
                end = start;
            }
            if (id.len == 0) {
                continue;
            }
            struct threads_slot *slot = threads_find(&map, id);
            size_t p = slot->index;
            if (p != THREADS_NONE && p != i && !threads_answers(parent, p, i)) {
                parent[i] = p;
                break;
            }
        }
    }
    // Children as one array grouped by parent.
    size_t *child_count = ALLOC_ZEROED(a, size_t, n);
    size_t root_count = 0;
    for (size_t i = 0; i < n; i++) {
        if (parent[i] == THREADS_NONE) {
            root_count++;
        } else {
            child_count[parent[i]]++;
        }
    }
    size_t *child_start = ALLOC(a, size_t, n + 1);
    child_start[0] = 0;
    for (size_t i = 0; i < n; i++) {
        child_start[i + 1] = child_start[i] + child_count[i];
    }
    size_t *children = ALLOC(a, size_t, n);
    size_t *roots = ALLOC(a, size_t, root_count);
    size_t r = 0;
    for (size_t i = 0; i < n; i++) {
        child_count[i] = 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (parent[i] == THREADS_NONE) {
            roots[r++] = i;
        } else {
            size_t p = parent[i];
            children[child_start[p] + child_count[p]++] = i;
        }
    }
    threads_sorted_by = messages;
    for (size_t i = 0; i < n; i++) {
        size_t len = child_start[i + 1] - child_start[i];
        if (len > 1) {
            qsort(&children[child_start[i]], len, sizeof(size_t), threads_by_date);
        }
    }
    // A conversation is as new as its newest message.
    int64_t *newest = ALLOC(a, int64_t, n);
    size_t *stack = ALLOC(a, size_t, n);
    for (size_t k = 0; k < root_count; k++) {
        size_t top = 0;
        stack[top++] = roots[k];
        int64_t latest = INT64_MIN;
        while (top > 0) {
            size_t i = stack[--top];
            if (messages[i].date > latest) {
                latest = messages[i].date;
            }
            for (size_t c = child_start[i]; c < child_start[i + 1]; c++) {
                stack[top++] = children[c];
            }
        }
        newest[roots[k]] = latest;
    }
    threads_newest_of = newest;
    if (root_count > 1) {
        qsort(roots, root_count, sizeof(size_t), threads_by_newest);
    }
    struct buf subject_a;
    struct buf subject_b;
    buf_init(&subject_a, a);
    buf_init(&subject_b, a);
    struct threads_frames frames = {0};
    struct threads_flags pool = {0};
    for (size_t k = 0; k < root_count; k++) {
        // Depth first; with each message, whether each level above it (and it) has more to come
        // below, for the lines.
        frames.len = 0;
        pool.len = 0;
        *DECL_PUSH(frames, a) = (struct threads_frame){roots[k], 0, 0};
        while (frames.len > 0) {
            struct threads_frame f = frames.items[--frames.len];
            struct tmail_placed *placed = DECL_PUSH(*out, a);
            placed->index = f.index;
            buf_init(&placed->tree, a);
            threads_tree(f.count > 0 ? &pool.items[f.start] : nullptr, f.count, &placed->tree);
            if (parent[f.index] != THREADS_NONE) {
                buf_clear(&subject_a);
                buf_clear(&subject_b);
                tmail_base_subject(messages[parent[f.index]].subject, &subject_a);
                tmail_base_subject(messages[f.index].subject, &subject_b);
                placed->same_subject = str_eq(buf_str(&subject_a), buf_str(&subject_b));
            }
            size_t kids = child_start[f.index + 1] - child_start[f.index];
            for (size_t c = kids; c-- > 0;) {
                size_t start = pool.len;
                for (size_t j = 0; j < f.count; j++) {
                    *DECL_PUSH(pool, a) = pool.items[f.start + j];
                }
                *DECL_PUSH(pool, a) = c + 1 < kids;
                *DECL_PUSH(frames, a) =
                    (struct threads_frame){children[child_start[f.index] + c], start, f.count + 1};
            }
        }
    }
    if (frames.a != nullptr) {
        ALLOC_DROP(frames.a, frames.items, frames.cap);
    }
    if (pool.a != nullptr) {
        ALLOC_DROP(pool.a, pool.items, pool.cap);
    }
    buf_drop(&subject_b);
    buf_drop(&subject_a);
    ALLOC_DROP(a, stack, n);
    ALLOC_DROP(a, newest, n);
    ALLOC_DROP(a, roots, root_count);
    ALLOC_DROP(a, children, n);
    ALLOC_DROP(a, child_start, n + 1);
    ALLOC_DROP(a, child_count, n);
    ALLOC_DROP(a, parent, n);
    ALLOC_DROP(a, map.slots, map.cap);
}

static const str threads_prefixes[9] = {STR("re:"), STR("fwd:"), STR("fw:"),   STR("aw:"), STR("sv:"),
                                        STR("wg:"), STR("vs:"),  STR("antw:"), STR("tr:")};

static str threads_trim_start(str s) {
    size_t at = 0;
    while (at < s.len) {
        size_t next = at;
        if (!tmail_is_whitespace(tmail_utf8_next(s, &next))) {
            break;
        }
        at = next;
    }
    return str_slice(s, at, s.len - at);
}

static str threads_trim(str s) {
    s = threads_trim_start(s);
    // From the end: whitespace characters are whole UTF-8 sequences, so step back over one.
    size_t end = s.len;
    for (;;) {
        size_t start = end;
        while (start > 0 && ((unsigned char)s.ptr[start - 1] & 0xC0U) == 0x80U) {
            start--;
        }
        if (start == 0) {
            break;
        }
        start--;
        size_t at = start;
        if (!tmail_is_whitespace(tmail_utf8_next(s, &at))) {
            break;
        }
        end = start;
    }
    return str_slice(s, 0, end);
}

void tmail_base_subject(str subject, struct buf *out) {
    str s = threads_trim(subject);
    struct buf lower;
    buf_init(&lower, alloc_heap());
    for (;;) {
        buf_clear(&lower);
        tmail_to_lower(s, &lower);
        bool cut = false;
        for (size_t i = 0; i < 9; i++) {
            // The prefixes are ASCII, which lower case leaves the same length in s.
            if (str_starts_with(buf_str(&lower), threads_prefixes[i]) && s.len >= threads_prefixes[i].len) {
                s = threads_trim_start(str_slice(s, threads_prefixes[i].len, s.len - threads_prefixes[i].len));
                cut = true;
                break;
            }
        }
        if (!cut) {
            break;
        }
    }
    tmail_to_lower(s, out);
    buf_drop(&lower);
}
