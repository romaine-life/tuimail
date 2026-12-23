// HTML laid out as text, as the Rust's html2text laid it out (rich() for the reader, plain() for
// quoting): its render tree's rules (lib.rs) and its wrapping and blocks (render/text_renderer.rs),
// over htmlparse.c's tree. Tables are drawn without borders, and nothing too narrow is refused.
#include "tmail.h"

#include "platform/thread.h"
#include "tui.h"

// --- What each element becomes ------------------------------------------------------------------

enum ht_kind : uint8_t {
    ht_text,
    ht_ignore,
    ht_container,
    ht_keep_empty, // a container kept with no children (html, body, an a without href)
    ht_link,
    ht_em,
    ht_strong,
    ht_strike,
    ht_code,
    ht_img,
    ht_svg,
    ht_header,
    ht_block,
    ht_pre,
    ht_li,
    ht_div,
    ht_br,
    ht_wbr,
    ht_table,
    ht_quote,
    ht_ul,
    ht_ol,
    ht_dl,
    ht_dt,
    ht_dd,
};

struct ht_est {
    size_t size, min_width, prefix_size;
};

struct ht_piece {
    struct buf s;
    size_t tag;
    bool pre;
};

struct ht_line {
    struct allocator *a;
    struct ht_piece *items;
    size_t len;
    size_t cap;
    size_t width;
};

struct ht_lines {
    struct allocator *a;
    struct ht_line *items;
    size_t len;
    size_t cap;
};

// WrappedBlock: words wrapped into lines.
struct ht_wrap {
    size_t width;
    struct ht_lines text;
    struct ht_line line;
    struct ht_line word;
    size_t wordlen;
    size_t wslen;
    size_t spacetag;
    bool has_spacetag;
    bool spacepre;
    bool pre_wrapped;
};

// SubRenderer: a block of lines being laid out at a width.
struct ht_sub {
    size_t width;
    struct ht_lines lines;
    struct ht_wrap w;
    size_t tag;
    size_t pre;    // <pre> elements open here
    size_t strike; // strikeouts open here
    bool wrapping;
    bool at_block_end;
    bool has_content;
};

struct ht {
    const struct tmail_html_tree *t;
    size_t widest; // no block is laid out wider
    size_t left;   // the columns of work that may still be done
    size_t blocks; // how many blocks with a margin are being laid out
    bool cut;      // left ran out: what came after isn't laid out
    bool plain;
    enum ht_kind *kinds;
    bool *exists;
    bool *empty;
    struct ht_est *est;
    struct tmail_html_tags tags;
    struct tmail_bufs urls;  // each link's, by its tag
    str last_href;           // the last of urls, in the tree's strings
    struct tmail_bufs links; // plain: every link in turn, for the footnotes
};

// A block inside another is laid out, then copied into it, so a message nested deep costs its lines times its depth:
// what a line copied, a padded row and an address cost is taken from what's left, and past it the message is cut.
#define HT_MOST_WORK ((size_t)128 << 20)
// Lines a block keeps after that, so the message's start still shows.
#define HT_KEPT_LINES ((size_t)500)
// What a line moved costs besides its columns, and an address each of its bytes, written again below the text.
#define HT_LINE_WORK ((size_t)256)
#define HT_NOTE_WORK ((size_t)64)
// Blocks with their own margin (quotes, lists, tables) laid out in one another; those deeper take the margin of the one
// they are in, their text in its place.
#define HT_MOST_BLOCKS ((size_t)100)
// No block is wider than this, or than the message when that's wider (tmail_render's is 400 at most).
#define HT_WIDEST ((size_t)500)
// The most columns a table's colspans make.
#define HT_MOST_COLUMNS ((size_t)1000)

static bool ht_spend(struct ht *h, size_t work) {
    if (work >= h->left) {
        h->left = 0;
        h->cut = true;
        return false;
    }
    h->left -= work;
    return true;
}

static enum ht_kind ht_kind_of(const struct tmail_html_tree *t, size_t node) {
    const struct tmail_hnode *n = &t->items[node];
    if (n->kind == tmail_hkind_text) {
        return ht_text;
    }
    if (n->kind == tmail_hkind_document) {
        return ht_keep_empty;
    }
    str name = tmail_hnode_str(t, node);
    static const struct {
        const char *name;
        enum ht_kind kind;
    } kinds[] = {
        {"html", ht_keep_empty}, {"body", ht_keep_empty}, {"link", ht_ignore},  {"meta", ht_ignore},
        {"hr", ht_ignore},       {"script", ht_ignore},   {"style", ht_ignore}, {"head", ht_ignore},
        {"title", ht_ignore},    {"em", ht_em},           {"i", ht_em},         {"ins", ht_em},
        {"strong", ht_strong},   {"b", ht_strong},        {"s", ht_strike},     {"del", ht_strike},
        {"code", ht_code},       {"img", ht_img},         {"svg", ht_svg},      {"h1", ht_header},
        {"h2", ht_header},       {"h3", ht_header},       {"h4", ht_header},    {"h5", ht_header},
        {"h6", ht_header},       {"p", ht_block},         {"pre", ht_pre},      {"li", ht_li},
        {"div", ht_div},         {"br", ht_br},           {"wbr", ht_wbr},      {"table", ht_table},
        {"blockquote", ht_quote}, {"ul", ht_ul},          {"ol", ht_ol},        {"dl", ht_dl},
        {"dt", ht_dt},           {"dd", ht_dd},           {"sup", ht_keep_empty},
    };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (str_eq(name, str_from(kinds[i].name))) {
            return kinds[i].kind;
        }
    }
    if (str_eq(name, STR("a"))) {
        str href = {0};
        return tmail_hnode_attr(t, node, STR("href"), &href) ? ht_link : ht_keep_empty;
    }
    return ht_container;
}

// Characters as html2text counts them.
static bool ht_takes_space(uint32_t c) {
    return c == 0xA0 || !tmail_is_whitespace(c);
}

// c as UTF-8 in out; its length.
static size_t ht_utf8(uint32_t c, char out[static 4]) {
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

// unicode-width's width, -1 for none (control characters).
static int ht_cw(uint32_t c) {
    if (c == 0) {
        return 0;
    }
    if (tmail_is_control(c)) {
        return -1;
    }
    char bytes[4];
    size_t n = ht_utf8(c, bytes);
    return (int)tui_str_width((str){bytes, n});
}

static size_t ht_str_width(str s) {
    size_t w = 0;
    size_t at = 0;
    while (at < s.len) {
        int cw = ht_cw(utf8_next(s, &at));
        if (cw > 0) {
            w += (size_t)cw;
        }
    }
    return w;
}

static str ht_text_of(const struct ht *h, size_t node) {
    return tmail_hnode_str(h->t, node);
}

static str ht_attr(const struct ht *h, size_t node, const char *name) {
    str v = {0};
    if (!tmail_hnode_attr(h->t, node, str_from(name), &v)) {
        return (str){0};
    }
    return v;
}

// An svg's title: the text of a <title> it starts with.
static str ht_svg_title(const struct ht *h, size_t node) {
    for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (h->t->items[c].kind != tmail_hkind_element) {
            continue;
        }
        if (tmail_hnode_is(h->t, c, STR("title"))) {
            size_t text = h->t->items[c].first;
            return text != TMAIL_HTML_NONE && h->t->items[text].kind == tmail_hkind_text ? ht_text_of(h, text)
                                                                                        : (str){0};
        }
        break;
    }
    return (str){0};
}

static str ht_surround(const struct ht *h, enum ht_kind kind, size_t node) {
    if (!h->plain) {
        return (str){0};
    }
    switch (kind) {
    case ht_em:
        // do_decorate's rules name em, not i or ins.
        return tmail_hnode_is(h->t, node, STR("em")) ? STR("*") : (str){0};
    case ht_dt:
        return STR("*");
    case ht_strong:
        return STR("**");
    case ht_code:
        return STR("`");
    case ht_text:
    case ht_ignore:
    case ht_container:
    case ht_keep_empty:
    case ht_link:
    case ht_strike:
    case ht_img:
    case ht_svg:
    case ht_header:
    case ht_block:
    case ht_pre:
    case ht_li:
    case ht_div:
    case ht_br:
    case ht_wbr:
    case ht_table:
    case ht_quote:
    case ht_ul:
    case ht_ol:
    case ht_dl:
    case ht_dd:
        break;
    }
    return (str){0};
}

static struct ht_est ht_add(struct ht_est a, struct ht_est b) {
    return (struct ht_est){a.size + b.size, a.min_width > b.min_width ? a.min_width : b.min_width, 0};
}

static struct ht_est ht_add_hor(struct ht_est a, size_t prefix) {
    return (struct ht_est){a.size + prefix, a.min_width + prefix, prefix};
}

static struct ht_est ht_text_est(str t, bool img) {
    size_t from = 0;
    size_t to = t.len;
    size_t at = 0;
    bool seen = false;
    while (at < t.len) {
        size_t here = at;
        uint32_t c = utf8_next(t, &at);
        if (ht_takes_space(c)) {
            if (!seen) {
                from = here;
                seen = true;
            }
            to = at;
        }
    }
    size_t len = 0;
    if (seen) {
        str trimmed = str_slice(t, from, to - from);
        bool in_ws = false;
        at = 0;
        while (at < trimmed.len) {
            uint32_t c = utf8_next(trimmed, &at);
            bool collapsible = !ht_takes_space(c);
            if (!collapsible) {
                int cw = ht_cw(c);
                len += cw > 0 ? (size_t)cw : 0;
                if (in_ws) {
                    len++;
                }
            }
            in_ws = collapsible;
        }
    }
    if (t.len > 0) {
        size_t first = 0;
        if (!ht_takes_space(utf8_next(t, &first)) && len > 0) {
            len++;
        }
    }
    if (img) {
        len += 2;
    }
    return (struct ht_est){len, len < 3 ? len : 3, 0};
}

static bool ht_is_item(const struct ht *h, size_t node, enum ht_kind a, enum ht_kind b) {
    return h->kinds[node] == a || h->kinds[node] == b;
}

static int64_t ht_ol_start(const struct ht *h, size_t node) {
    str s = ht_attr(h, node, "start");
    if (s.len == 0 || s.len > 18) {
        return 1;
    }
    bool negative = s.ptr[0] == '-';
    size_t i = negative || s.ptr[0] == '+' ? 1 : 0;
    if (i == s.len) {
        return 1;
    }
    int64_t v = 0;
    for (; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') {
            return 1;
        }
        v = v * 10 + (s.ptr[i] - '0');
    }
    return negative ? -v : v;
}

static size_t ht_ol_prefix_len(int64_t i) {
    struct buf tmp;
    buf_init(&tmp, alloc_heap());
    buf_format(&tmp, "%lld. ", (long long)i);
    size_t n = tmp.len;
    buf_drop(&tmp);
    return n;
}

static size_t ht_ol_prefix_size(int64_t start, size_t items) {
    size_t a = ht_ol_prefix_len(start);
    size_t b = ht_ol_prefix_len(start + (int64_t)items - 1);
    return a > b ? a : b;
}

// The columns a cell takes when col are before it.
static size_t ht_colspan(const struct ht *h, size_t cell, size_t col) {
    if (col >= HT_MOST_COLUMNS) {
        return 1;
    }
    str s = ht_attr(h, cell, "colspan");
    size_t v = 0;
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') {
            return 1;
        }
        v = v * 10 + (size_t)(s.ptr[i] - '0');
        if (v > HT_MOST_COLUMNS) {
            return HT_MOST_COLUMNS;
        }
    }
    return v == 0 ? 1 : v;
}

// A table's rows, in order: its tr children and those of its bodies.
struct ht_nodes {
    struct allocator *a;
    size_t *items;
    size_t len;
    size_t cap;
};

static void ht_nodes_drop(struct ht_nodes *n) {
    if (n->a != nullptr) {
        ALLOC_DROP(n->a, n->items, n->cap);
    }
    *n = (struct ht_nodes){0};
}

static void ht_rows(const struct ht *h, size_t table, struct ht_nodes *rows) {
    for (size_t c = h->t->items[table].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (tmail_hnode_is(h->t, c, STR("tr"))) {
            *DECL_PUSH(*rows, alloc_heap()) = c;
        } else if (tmail_hnode_is(h->t, c, STR("tbody")) || tmail_hnode_is(h->t, c, STR("thead")) ||
                   tmail_hnode_is(h->t, c, STR("tfoot"))) {
            for (size_t r = h->t->items[c].first; r != TMAIL_HTML_NONE; r = h->t->items[r].next) {
                if (tmail_hnode_is(h->t, r, STR("tr"))) {
                    *DECL_PUSH(*rows, alloc_heap()) = r;
                }
            }
        }
    }
}

static bool ht_is_cell(const struct ht *h, size_t node) {
    return tmail_hnode_is(h->t, node, STR("td")) || tmail_hnode_is(h->t, node, STR("th"));
}

static struct ht_est ht_children_est(const struct ht *h, size_t node) {
    struct ht_est e = {0};
    for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
        e = ht_add(e, h->est[c]);
    }
    return e;
}

static bool ht_est_less(struct ht_est a, struct ht_est b) {
    return a.size != b.size ? a.size < b.size : a.min_width < b.min_width;
}

static size_t ht_columns(const struct ht *h, const struct ht_nodes *rows) {
    size_t n = 0;
    for (size_t r = 0; r < rows->len; r++) {
        size_t cols = 0;
        for (size_t c = h->t->items[rows->items[r]].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
            if (ht_is_cell(h, c)) {
                cols += ht_colspan(h, c, cols);
            }
        }
        n = cols > n ? cols : n;
    }
    return n;
}

static struct ht_est ht_table_est(const struct ht *h, size_t table) {
    struct ht_nodes rows = {0};
    ht_rows(h, table, &rows);
    size_t n = ht_columns(h, &rows);
    struct ht_est result = {0};
    if (n > 0) {
        struct ht_est *sizes = ALLOC_ZEROED(alloc_heap(), struct ht_est, n);
        for (size_t r = 0; r < rows.len; r++) {
            size_t col = 0;
            for (size_t c = h->t->items[rows.items[r]].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
                if (!ht_is_cell(h, c)) {
                    continue;
                }
                size_t span = ht_colspan(h, c, col);
                struct ht_est cell = ht_children_est(h, c);
                for (size_t k = 0; k < span; k++) {
                    sizes[col + k].size += cell.size / span;
                    size_t m = cell.min_width / span;
                    sizes[col + k].min_width = sizes[col + k].min_width > m ? sizes[col + k].min_width : m;
                }
                col += span;
            }
        }
        for (size_t i = 0; i < n; i++) {
            result.size += sizes[i].size;
            result.min_width += sizes[i].min_width;
        }
        result.size += n - 1;
        result.min_width += n - 1;
        ALLOC_DROP(alloc_heap(), sizes, n);
    }
    ht_nodes_drop(&rows);
    return result;
}

// Whether each node is drawn, whether it is empty as html2text's is_shallow_empty says, and its
// size estimate: children before parents, as every node's index is above its parent's.
static void ht_prepare(struct ht *h) {
    const struct tmail_html_tree *t = h->t;
    for (size_t i = t->len; i > 0; i--) {
        size_t node = i - 1;
        enum ht_kind kind = ht_kind_of(t, node);
        h->kinds[node] = kind;
        bool any = false;
        bool any_shown = false;
        for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
            any = true;
            any_shown = any_shown || !h->empty[c];
        }
        str surround = ht_surround(h, kind, node);
        bool exists = true;
        bool empty = !any && surround.len == 0;
        struct ht_est est = ht_children_est(h, node);
        if (surround.len > 0) {
            struct ht_est s = ht_text_est(surround, false);
            est = ht_add(ht_add(est, s), s);
        }
        switch (kind) {
        case ht_text: {
            str text = ht_text_of(h, node);
            empty = tmail_trim(text).len == 0;
            est = ht_text_est(text, false);
            break;
        }
        case ht_ignore:
            exists = false;
            break;
        case ht_img: {
            str alt = ht_attr(h, node, "alt");
            exists = ht_attr(h, node, "src").len > 0;
            empty = tmail_trim(alt).len == 0;
            est = ht_text_est(alt, true);
            break;
        }
        case ht_svg: {
            str title = ht_svg_title(h, node);
            empty = tmail_trim(title).len == 0;
            est = ht_text_est(title, false);
            break;
        }
        case ht_link:
            exists = any_shown;
            est = ht_add(est, (struct ht_est){5, 5, 0});
            break;
        case ht_container:
        case ht_block:
        case ht_div:
        case ht_quote:
        case ht_ul:
            exists = any;
            if (kind == ht_quote || kind == ht_ul) {
                est = ht_add_hor(est, 2);
            }
            break;
        case ht_ol: {
            exists = any;
            size_t items = 0;
            for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
                items += h->kinds[c] == ht_li ? 1 : 0;
            }
            empty = items == 0;
            est = ht_add_hor(est, ht_ol_prefix_size(ht_ol_start(h, node), items));
            break;
        }
        case ht_dl: {
            exists = any;
            bool items = false;
            for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
                items = items || ht_is_item(h, c, ht_dt, ht_dd);
            }
            empty = !items;
            break;
        }
        case ht_dd:
            est = ht_add_hor(est, 2);
            break;
        case ht_header: {
            size_t level = (size_t)(tmail_hnode_str(t, node).ptr[1] - '0');
            est = ht_add_hor(est, level + 1);
            break;
        }
        case ht_pre:
            break;
        case ht_br:
            empty = true;
            est = (struct ht_est){1, 1, 0};
            break;
        case ht_wbr:
            empty = false;
            est = ht_text_est(STR("​"), false);
            break;
        case ht_table: {
            struct ht_nodes rows = {0};
            ht_rows(h, node, &rows);
            exists = rows.len > 0;
            empty = false;
            ht_nodes_drop(&rows);
            est = ht_table_est(h, node);
            break;
        }
        case ht_keep_empty:
        case ht_em:
        case ht_strong:
        case ht_strike:
        case ht_code:
        case ht_li:
        case ht_dt:
            break;
        }
        h->exists[node] = exists;
        h->empty[node] = empty;
        h->est[node] = est;
    }
}

// --- Lines ----------------------------------------------------------------------------------------

static void ht_line_drop(struct ht_line *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i].s);
    }
    if (l->a != nullptr) {
        ALLOC_DROP(l->a, l->items, l->cap);
    }
    *l = (struct ht_line){0};
}

static void ht_lines_drop(struct ht_lines *ls) {
    for (size_t i = 0; i < ls->len; i++) {
        ht_line_drop(&ls->items[i]);
    }
    if (ls->a != nullptr) {
        ALLOC_DROP(ls->a, ls->items, ls->cap);
    }
    *ls = (struct ht_lines){0};
}

static void ht_push(struct ht_line *l, str s, size_t tag, bool pre) {
    if (l->len > 0 && l->items[l->len - 1].tag == tag && l->items[l->len - 1].pre == pre) {
        buf_put(&l->items[l->len - 1].s, s);
    } else {
        struct ht_piece *p = DECL_PUSH(*l, alloc_heap());
        buf_init(&p->s, alloc_heap());
        buf_put(&p->s, s);
        p->tag = tag;
        p->pre = pre;
    }
    l->width += ht_str_width(s);
}

static void ht_push_char(struct ht_line *l, uint32_t c, size_t tag, bool pre) {
    char bytes[4];
    size_t n = ht_utf8(c, bytes);
    ht_push(l, (str){bytes, n}, tag, pre);
}

static void ht_push_spaces(struct ht_line *l, size_t n, size_t tag, bool pre) {
    static const str spaces = STR("                                                                ");
    while (n > 0) {
        size_t some = n < spaces.len ? n : spaces.len;
        ht_push(l, str_slice(spaces, 0, some), tag, pre);
        n -= some;
    }
}

// Moves every piece of from to the end of to.
static void ht_consume(struct ht_line *to, struct ht_line *from) {
    for (size_t i = 0; i < from->len; i++) {
        struct ht_piece *p = &from->items[i];
        struct ht_piece *last = to->len > 0 ? &to->items[to->len - 1] : nullptr;
        if (last != nullptr && last->tag == p->tag && last->pre == p->pre) {
            buf_put(&last->s, buf_str(&p->s));
            buf_drop(&p->s);
        } else {
            struct ht_piece moved = *p;
            *DECL_PUSH(*to, alloc_heap()) = moved;
        }
    }
    to->width += from->width;
    from->len = 0;
    from->width = 0;
}

static bool ht_line_has_content(const struct ht_line *l) {
    for (size_t i = 0; i < l->len; i++) {
        if (l->items[i].s.len > 0) {
            return true;
        }
    }
    return false;
}

// --- WrappedBlock ---------------------------------------------------------------------------------

static void ht_force_flush_line(struct ht_wrap *w) {
    *DECL_PUSH(w->text, alloc_heap()) = w->line;
    w->line = (struct ht_line){0};
}

static void ht_flush_line(struct ht_wrap *w) {
    if (w->line.len > 0) {
        ht_force_flush_line(w);
    }
}

static void ht_flush_word_hard_wrap(struct ht_wrap *w) {
    size_t lineleft = w->width > w->line.width ? w->width - w->line.width : 0;
    struct ht_line word = w->word;
    w->word = (struct ht_line){0};
    for (size_t i = 0; i < word.len; i++) {
        struct ht_piece *piece = &word.items[i];
        str s = buf_str(&piece->s);
        size_t pw = ht_str_width(s);
        size_t wpos = 0;
        size_t bpos = 0;
        while (pw - wpos > lineleft) {
            size_t split = 0;
            size_t at = bpos;
            while (at < s.len) {
                size_t here = at;
                int cw = ht_cw(utf8_next(s, &at));
                size_t c_w = cw > 0 ? (size_t)cw : 0;
                if (c_w <= lineleft) {
                    lineleft -= c_w;
                    wpos += c_w;
                } else {
                    if (here == bpos && w->line.width == 0) {
                        split = at - bpos;
                        wpos += c_w;
                        break;
                    }
                    split = here - bpos;
                    break;
                }
            }
            ht_push(&w->line, str_slice(s, bpos, split), piece->tag, piece->pre);
            bpos += split;
            ht_force_flush_line(w);
            lineleft = w->width;
            if (at >= s.len && split == 0) {
                break;
            }
        }
        if (bpos == 0) {
            ht_push(&w->line, s, piece->tag, piece->pre);
            lineleft = lineleft > pw ? lineleft - pw : 0;
        } else if (bpos < s.len) {
            ht_push(&w->line, str_slice(s, bpos, s.len - bpos), piece->tag, piece->pre);
            size_t rest = pw > wpos ? pw - wpos : 0;
            lineleft = lineleft > rest ? lineleft - rest : 0;
        }
    }
    ht_line_drop(&word);
}

static void ht_flush_word(struct ht_wrap *w) {
    if (w->word.len > 0) {
        bool word_pre = w->word.items[0].pre;
        w->pre_wrapped = false;
        size_t space_in_line = w->width > w->line.width ? w->width - w->line.width : 0;
        if (w->wslen + w->wordlen <= space_in_line) {
            if (w->wslen > 0) {
                ht_push_spaces(&w->line, w->wslen, w->spacetag, w->spacepre);
                w->has_spacetag = false;
                w->wslen = 0;
            }
            ht_consume(&w->line, &w->word);
        } else {
            if (w->has_spacetag) {
                if (w->spacepre) {
                    if (w->wslen >= space_in_line) {
                        w->wslen -= space_in_line;
                    } else if (w->wslen > 0) {
                        ht_push_spaces(&w->line, w->wslen, w->spacetag, w->spacepre);
                        w->has_spacetag = false;
                        w->wslen = 0;
                    }
                } else {
                    w->has_spacetag = false;
                    w->wslen = 0;
                }
            }
            ht_flush_line(w);
            if (word_pre) {
                w->pre_wrapped = true;
            }
            while (w->wslen > 0 && w->width > 0) {
                size_t n = w->wslen < w->width ? w->wslen : w->width;
                ht_push_spaces(&w->line, n, w->spacetag, w->spacepre);
                if (n == w->width) {
                    ht_flush_line(w);
                }
                w->wslen -= n;
            }
            w->wslen = 0;
            w->has_spacetag = false;
            ht_flush_word_hard_wrap(w);
        }
    }
    w->wordlen = 0;
}

static void ht_wrap_add_text(struct ht_wrap *w, str text, bool pre, size_t main_tag, size_t wrap_tag) {
    size_t tag = w->pre_wrapped ? wrap_tag : main_tag;
    size_t at = 0;
    while (at < text.len) {
        uint32_t c = utf8_next(text, &at);
        bool ws = tmail_is_whitespace(c);
        bool breaks = c == 0x200B || (ws && c != 0xA0);
        if (breaks && w->wordlen > 0 && !pre) {
            ht_flush_word(w);
        }
        if (c == 0x200B) {
            continue;
        }
        if (!ht_takes_space(c)) {
            if (pre) {
                if (c == '\n') {
                    ht_flush_word(w);
                    ht_force_flush_line(w);
                    w->wslen = 0;
                    w->has_spacetag = false;
                    w->pre_wrapped = false;
                    tag = main_tag;
                } else if (c == '\t') {
                    ht_flush_word(w);
                    size_t pos = w->line.width + w->wordlen + w->wslen;
                    bool one = false;
                    while ((pos % 8 != 0 || !one) && w->width > 0) {
                        if (pos >= w->width) {
                            ht_flush_line(w);
                            pos = 0;
                        } else {
                            ht_push(&w->line, STR(" "), tag, true);
                            pos++;
                            one = true;
                        }
                    }
                } else {
                    int cw = ht_cw(c);
                    if (cw >= 0) {
                        if (w->word.len == 0) {
                            w->wslen += (size_t)cw;
                            w->spacetag = tag;
                            w->spacepre = true;
                            w->has_spacetag = true;
                        } else {
                            ht_push_char(&w->word, c, tag, true);
                            w->wordlen += (size_t)cw;
                        }
                    }
                }
            } else if (w->line.width > 0 && w->wslen == 0) {
                w->spacetag = tag;
                w->spacepre = false;
                w->has_spacetag = true;
                w->wslen = 1;
            }
        } else {
            int cw = ht_cw(c);
            if (cw >= 0) {
                w->wordlen += (size_t)cw;
                if (pre && w->line.width + w->wslen + w->wordlen > w->width) {
                    w->pre_wrapped = true;
                    tag = wrap_tag;
                }
                ht_push_char(&w->word, c, tag, pre);
            }
        }
    }
}

// --- SubRenderer ----------------------------------------------------------------------------------

static void ht_sub_init(struct ht_sub *s, size_t width, size_t tag) {
    *s = (struct ht_sub){.width = width, .tag = tag};
}

static void ht_sub_drop(struct ht_sub *s) {
    ht_lines_drop(&s->lines);
    ht_lines_drop(&s->w.text);
    ht_line_drop(&s->w.line);
    ht_line_drop(&s->w.word);
}

static void ht_add_line(struct ht_sub *s, struct ht_line line) {
    s->has_content = s->has_content || ht_line_has_content(&line);
    *DECL_PUSH(s->lines, alloc_heap()) = line;
}

static void ht_flush_wrapping(struct ht_sub *s) {
    if (!s->wrapping) {
        return;
    }
    ht_flush_word(&s->w);
    ht_flush_line(&s->w);
    for (size_t i = 0; i < s->w.text.len; i++) {
        ht_add_line(s, s->w.text.items[i]);
    }
    s->w.text.len = 0;
    ht_lines_drop(&s->w.text);
    ht_line_drop(&s->w.line);
    ht_line_drop(&s->w.word);
    s->w = (struct ht_wrap){0};
    s->wrapping = false;
}

static void ht_add_empty_line(struct ht_sub *s) {
    ht_flush_wrapping(s);
    ht_add_line(s, (struct ht_line){0});
    s->at_block_end = false;
}

static void ht_start_block(struct ht_sub *s) {
    ht_flush_wrapping(s);
    if (s->has_content) {
        ht_add_empty_line(s);
    }
    s->at_block_end = false;
}

static void ht_new_line_hard(struct ht_sub *s) {
    if (!s->wrapping || (s->w.wordlen == 0 && s->w.line.width == 0)) {
        ht_add_empty_line(s);
    } else {
        ht_flush_wrapping(s);
    }
}

static size_t ht_tag(struct ht *h, size_t parent, enum tmail_html_mark mark, size_t url) {
    *DECL_PUSH(h->tags, alloc_heap()) = (struct tmail_html_tag){.parent = parent, .url = url, .mark = mark};
    return h->tags.len - 1;
}

static void ht_add_inline_text(struct ht *h, struct ht_sub *s, str text) {
    if (s->pre == 0 && s->at_block_end) {
        bool blank = true;
        size_t at = 0;
        while (at < text.len && blank) {
            blank = tmail_is_whitespace(utf8_next(text, &at));
        }
        if (blank) {
            return;
        }
    }
    if (s->at_block_end) {
        ht_start_block(s);
    }
    struct buf struck[2] = {0};
    for (size_t k = 0; k < s->strike && k < 2; k++) {
        // use_unicode_strikeout: a combining long stroke after each character that takes a
        // column, once for each strikeout it is in; two at most, as more only grow the text.
        struct buf *into = &struck[k % 2];
        buf_init(into, alloc_heap());
        size_t at = 0;
        while (at < text.len) {
            uint32_t c = utf8_next(text, &at);
            utf8_encode(into, c);
            if (ht_cw(c) > 0) {
                utf8_encode(into, 0x336);
            }
        }
        buf_drop(&struck[(k + 1) % 2]);
        text = buf_str(into);
    }
    if (!s->wrapping) {
        s->wrapping = true;
        s->w = (struct ht_wrap){.width = s->width};
    }
    size_t main_tag = s->tag;
    size_t cont_tag = s->tag;
    if (s->pre > 0) {
        main_tag = ht_tag(h, s->tag, tmail_html_mark_preformat, 0);
        cont_tag = main_tag;
    }
    ht_wrap_add_text(&s->w, text, s->pre > 0, main_tag, cont_tag);
    buf_drop(&struck[0]);
    buf_drop(&struck[1]);
}

// other's lines into s, each after its prefix: first before the first line, rest before the others.
static void ht_append(struct ht *h, struct ht_sub *s, struct ht_sub *other, str first, str rest) {
    ht_flush_wrapping(s);
    ht_flush_wrapping(other);
    for (size_t i = 0; i < other->lines.len; i++) {
        size_t work = HT_LINE_WORK + rest.len + other->lines.items[i].width + other->lines.items[i].len;
        if (!ht_spend(h, work) && i >= HT_KEPT_LINES) {
            break;
        }
        str prefix = i == 0 ? first : rest;
        struct ht_line line = other->lines.items[i];
        other->lines.items[i] = (struct ht_line){0};
        if (prefix.len > 0) {
            struct ht_line with = {0};
            ht_push(&with, prefix, s->tag, false);
            ht_consume(&with, &line);
            ht_line_drop(&line);
            line = with;
        }
        ht_add_line(s, line);
    }
}

static size_t ht_width_minus(const struct ht *h, const struct ht_sub *s, size_t prefix, size_t min_width) {
    size_t w = s->width > prefix ? s->width - prefix : 0;
    min_width = min_width < h->widest ? min_width : h->widest;
    return w > min_width ? w : min_width;
}

static size_t ht_sat_sub(size_t a, size_t b) {
    return a > b ? a - b : 0;
}

// --- The render tree --------------------------------------------------------------------------------

static void ht_render(struct ht *h, struct ht_sub *s, size_t node);

static void ht_children(struct ht *h, struct ht_sub *s, size_t node) {
    for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
        ht_render(h, s, c);
    }
}

static void ht_push_mark(struct ht *h, struct ht_sub *s, enum tmail_html_mark mark, size_t url) {
    s->tag = ht_tag(h, s->tag, mark, url);
    ht_add_inline_text(h, s, (str){0});
}

static void ht_pop_mark(struct ht *h, struct ht_sub *s) {
    ht_add_inline_text(h, s, (str){0});
    s->tag = s->tag == TMAIL_HTML_NONE ? s->tag : h->tags.items[s->tag].parent;
}

static void ht_render_link(struct ht *h, struct ht_sub *s, size_t node) {
    str href = ht_attr(h, node, "href");
    // An a that a block closed is opened again with the same address, which is kept once.
    if (h->urls.len == 0 || h->last_href.ptr != href.ptr || h->last_href.len != href.len) {
        tmail_bufs_push(&h->urls, href, alloc_heap());
        h->last_href = href;
    }
    size_t url = h->urls.len - 1;
    if (h->plain) {
        if (!ht_spend(h, href.len * HT_NOTE_WORK)) {
            return;
        }
        tmail_bufs_push(&h->links, href, alloc_heap());
    }
    s->tag = ht_tag(h, s->tag, tmail_html_mark_link, url);
    ht_add_inline_text(h, s, h->plain ? STR("[") : (str){0});
    ht_children(h, s, node);
    ht_add_inline_text(h, s, h->plain ? STR("]") : (str){0});
    s->tag = h->tags.items[s->tag].parent;
    if (h->plain) {
        struct buf number;
        buf_init(&number, alloc_heap());
        buf_format(&number, "[%zu]", h->links.len);
        ht_add_inline_text(h, s, buf_str(&number));
        buf_drop(&number);
    }
}

static void ht_render_marked(struct ht *h, struct ht_sub *s, size_t node, enum tmail_html_mark mark) {
    str surround = ht_surround(h, h->kinds[node], node);
    ht_push_mark(h, s, mark, 0);
    if (mark == tmail_html_mark_strikeout) {
        s->strike++;
    }
    if (surround.len > 0) {
        ht_add_inline_text(h, s, surround);
    }
    ht_children(h, s, node);
    if (surround.len > 0) {
        ht_add_inline_text(h, s, surround);
    }
    if (mark == tmail_html_mark_strikeout) {
        s->strike--;
    }
    ht_pop_mark(h, s);
}

static void ht_image(struct ht *h, struct ht_sub *s, str title) {
    if (title.len == 0) {
        return;
    }
    s->tag = ht_tag(h, s->tag, tmail_html_mark_image, 0);
    if (h->plain) {
        struct buf b;
        buf_init(&b, alloc_heap());
        buf_put_byte(&b, '[');
        buf_put(&b, title);
        buf_put_byte(&b, ']');
        ht_add_inline_text(h, s, buf_str(&b));
        buf_drop(&b);
    } else {
        ht_add_inline_text(h, s, title);
    }
    s->tag = h->tags.items[s->tag].parent;
}

// A block drawn at its own width, then put into s after its prefixes.
static void ht_render_prefixed(struct ht *h, struct ht_sub *s, size_t node, str prefix,
                                                 bool block) {
    struct ht_est est = h->est[node];
    struct ht_sub inner;
    ht_sub_init(&inner, ht_width_minus(h, s, prefix.len, ht_sat_sub(est.min_width, prefix.len)), s->tag);
    ht_children(h, &inner, node);
    if (block) {
        ht_start_block(s);
    }
    ht_append(h, s, &inner, prefix, prefix);
    if (block) {
        s->at_block_end = true;
    }
    ht_sub_drop(&inner);
}

static void ht_render_header(struct ht *h, struct ht_sub *s, size_t node) {
    size_t level = (size_t)(tmail_hnode_str(h->t, node).ptr[1] - '0');
    ht_render_prefixed(h, s, node, str_slice(STR("###### "), 6 - level, level + 1), true);
}

static void ht_render_list(struct ht *h, struct ht_sub *s, size_t node, bool ordered) {
    struct ht_est est = h->est[node];
    int64_t i = ordered ? ht_ol_start(h, node) : 0;
    size_t items = 0;
    for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
        items += h->kinds[c] == ht_li ? 1 : 0;
    }
    size_t prefix_width = ordered ? ht_ol_prefix_size(i, items) : 2;
    struct buf rest;
    buf_init(&rest, alloc_heap());
    for (size_t k = 0; k < prefix_width; k++) {
        buf_put_byte(&rest, ' ');
    }
    for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
        if (ordered && h->kinds[c] != ht_li) {
            continue;
        }
        struct ht_sub inner;
        size_t inner_min = ordered ? ht_sat_sub(est.min_width, est.prefix_size) : ht_sat_sub(est.min_width, 2);
        ht_sub_init(&inner, ht_width_minus(h, s, prefix_width, inner_min), s->tag);
        ht_render(h, &inner, c);
        struct buf first;
        buf_init(&first, alloc_heap());
        if (ordered) {
            buf_format(&first, "%lld. ", (long long)i);
            while (first.len < prefix_width) {
                buf_put_byte(&first, ' ');
            }
            i++;
        } else {
            buf_put(&first, STR("* "));
        }
        ht_append(h, s, &inner, buf_str(&first), buf_str(&rest));
        buf_drop(&first);
        ht_sub_drop(&inner);
    }
    buf_drop(&rest);
}

static void ht_render_table(struct ht *h, struct ht_sub *s, size_t table) {
    struct ht_nodes rows = {0};
    ht_rows(h, table, &rows);
    size_t n = ht_columns(h, &rows);
    size_t slots = n > 0 ? n : 1; // never a null array, even for a table of no columns
    struct ht_est *sizes = ALLOC_ZEROED(alloc_heap(), struct ht_est, slots);
    size_t *widths = ALLOC_ZEROED(alloc_heap(), size_t, slots);
    for (size_t r = 0; r < rows.len; r++) {
        size_t col = 0;
        for (size_t c = h->t->items[rows.items[r]].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
            if (!ht_is_cell(h, c)) {
                continue;
            }
            size_t span = ht_colspan(h, c, col);
            struct ht_est e = ht_children_est(h, c);
            e.size /= span;
            e.min_width /= span;
            for (size_t k = 0; k < span; k++) {
                if (ht_est_less(sizes[col + k], e)) {
                    sizes[col + k] = e;
                }
            }
            col += span;
        }
    }
    size_t tot = 0;
    size_t min_size = n > 0 ? n - 1 : 0;
    for (size_t i = 0; i < n; i++) {
        tot += sizes[i].size;
        min_size += sizes[i].min_width;
    }
    size_t width = s->width;
    bool vert = min_size > width || width == 0;
    for (size_t i = 0; i < n; i++) {
        if (vert) {
            widths[i] = width;
        } else if (sizes[i].size > 0) {
            size_t share = SIZE_MAX / width <= sizes[i].size ? (width / tot) * sizes[i].size : sizes[i].size * width / tot;
            share = share > sizes[i].min_width ? share : sizes[i].min_width;
            widths[i] = sizes[i].size < share ? sizes[i].size : share;
        }
    }
    if (!vert && n > 0) {
        for (;;) {
            size_t cur = n - 1;
            for (size_t i = 0; i < n; i++) {
                cur += widths[i];
            }
            if (cur <= width) {
                break;
            }
            size_t best = 0;
            for (size_t i = 1; i < n; i++) {
                size_t a = ht_sat_sub(widths[i], sizes[i].min_width);
                size_t b = ht_sat_sub(widths[best], sizes[best].min_width);
                if (a > b || (a == b && widths[i] > widths[best])) {
                    best = i;
                }
            }
            if (widths[best] == 0) {
                break;
            }
            widths[best]--;
        }
    }
    ht_start_block(s);
    for (size_t r = 0; r < rows.len; r++) {
        size_t ncells = 0;
        for (size_t c = h->t->items[rows.items[r]].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
            ncells += ht_is_cell(h, c) ? 1 : 0;
        }
        size_t cell_slots = ncells > 0 ? ncells : 1;
        struct ht_sub *cells = ALLOC(alloc_heap(), struct ht_sub, cell_slots);
        size_t count = 0;
        size_t col = 0;
        for (size_t c = h->t->items[rows.items[r]].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
            if (!ht_is_cell(h, c)) {
                continue;
            }
            size_t span = ht_colspan(h, c, col);
            size_t w = 0;
            if (vert) {
                w = widths[col];
            } else {
                for (size_t k = 0; k < span; k++) {
                    w += widths[col + k];
                }
            }
            col += span;
            if (w == 0) {
                continue;
            }
            size_t most = width > h->widest ? width : h->widest;
            ht_sub_init(&cells[count], w + span - 1 < most ? w + span - 1 : most, s->tag);
            ht_children(h, &cells[count], c);
            ht_flush_wrapping(&cells[count]);
            count++;
        }
        if (vert) {
            for (size_t i = 0; i < count; i++) {
                ht_append(h, s, &cells[i], (str){0}, (str){0});
            }
        } else {
            size_t height = 0;
            size_t across = HT_LINE_WORK;
            for (size_t i = 0; i < count; i++) {
                height = cells[i].lines.len > height ? cells[i].lines.len : height;
                across += cells[i].width + 1;
            }
            if (height > 0) {
                ht_flush_wrapping(s);
            }
            for (size_t y = 0; y < height; y++) {
                if (!ht_spend(h, across) && y >= HT_KEPT_LINES) {
                    break;
                }
                struct ht_line line = {0};
                for (size_t i = 0; i < count; i++) {
                    if (y < cells[i].lines.len) {
                        struct ht_line *cl = &cells[i].lines.items[y];
                        size_t pad = ht_sat_sub(cells[i].width, cl->width);
                        ht_consume(&line, cl);
                        ht_push_spaces(&line, pad, s->tag, false);
                    } else {
                        ht_push_spaces(&line, cells[i].width, s->tag, false);
                    }
                    if (i + 1 < count) {
                        ht_push(&line, STR(" "), s->tag, false);
                    }
                }
                ht_add_line(s, line);
            }
        }
        for (size_t i = 0; i < count; i++) {
            ht_sub_drop(&cells[i]);
        }
        ALLOC_DROP(alloc_heap(), cells, cell_slots);
    }
    ALLOC_DROP(alloc_heap(), sizes, slots);
    ALLOC_DROP(alloc_heap(), widths, slots);
    ht_nodes_drop(&rows);
}

static void ht_render_kind(struct ht *h, struct ht_sub *s, size_t node, enum ht_kind kind);

static bool ht_has_margin(enum ht_kind kind) {
    return kind == ht_header || kind == ht_table || kind == ht_quote || kind == ht_ul || kind == ht_ol || kind == ht_dd;
}

static void ht_render(struct ht *h, struct ht_sub *s, size_t node) {
    if (h->cut) {
        return;
    }
    enum ht_kind kind = h->kinds[node];
    bool margin = ht_has_margin(kind);
    if (margin && h->blocks >= HT_MOST_BLOCKS) {
        kind = ht_block;
        margin = false;
    }
    h->blocks += margin ? 1 : 0;
    ht_render_kind(h, s, node, kind);
    h->blocks -= margin ? 1 : 0;
}

static void ht_render_kind(struct ht *h, struct ht_sub *s, size_t node, enum ht_kind kind) {
    switch (kind) {
    case ht_text:
        ht_add_inline_text(h, s, ht_text_of(h, node));
        break;
    case ht_ignore:
        break;
    case ht_container:
    case ht_keep_empty:
        ht_children(h, s, node);
        break;
    case ht_link:
        ht_render_link(h, s, node);
        break;
    case ht_em:
        ht_render_marked(h, s, node, tmail_html_mark_emphasis);
        break;
    case ht_strong:
        ht_render_marked(h, s, node, tmail_html_mark_strong);
        break;
    case ht_strike:
        ht_render_marked(h, s, node, tmail_html_mark_strikeout);
        break;
    case ht_code:
        ht_render_marked(h, s, node, tmail_html_mark_code);
        break;
    case ht_img:
        ht_image(h, s, ht_attr(h, node, "alt"));
        break;
    case ht_svg:
        ht_image(h, s, ht_svg_title(h, node));
        break;
    case ht_header:
        ht_render_header(h, s, node);
        break;
    case ht_pre:
        s->pre++;
        ht_start_block(s);
        ht_children(h, s, node);
        s->at_block_end = true;
        s->pre--;
        break;
    case ht_block:
    case ht_li:
        ht_start_block(s);
        ht_children(h, s, node);
        s->at_block_end = true;
        break;
    case ht_div:
        ht_flush_wrapping(s);
        ht_children(h, s, node);
        ht_flush_wrapping(s);
        break;
    case ht_br:
        ht_new_line_hard(s);
        break;
    case ht_wbr:
        ht_add_inline_text(h, s, STR("​"));
        break;
    case ht_table:
        ht_render_table(h, s, node);
        break;
    case ht_quote:
        ht_render_prefixed(h, s, node, STR("> "), true);
        break;
    case ht_ul:
        ht_render_list(h, s, node, false);
        break;
    case ht_ol:
        ht_render_list(h, s, node, true);
        break;
    case ht_dl:
        ht_start_block(s);
        for (size_t c = h->t->items[node].first; c != TMAIL_HTML_NONE; c = h->t->items[c].next) {
        if (!h->exists[c]) {
            continue;
        }
            if (ht_is_item(h, c, ht_dt, ht_dd)) {
                ht_render(h, s, c);
            }
        }
        break;
    case ht_dt:
        ht_flush_wrapping(s);
        ht_render_marked(h, s, node, tmail_html_mark_emphasis);
        break;
    case ht_dd:
        ht_render_prefixed(h, s, node, STR("  "), false);
        break;
    }
}

// The lines of html laid out. h and lines must own nothing.
static void ht_lay_out(str html, size_t width, bool plain, struct ht *h, struct ht_lines *lines) {
    struct tmail_html_tree tree;
    tmail_html_parse(html, &tree, alloc_heap());
    *h = (struct ht){
        .t = &tree, .widest = width > HT_WIDEST ? width : HT_WIDEST, .left = HT_MOST_WORK, .plain = plain};
    h->kinds = ALLOC(alloc_heap(), enum ht_kind, tree.len);
    h->exists = ALLOC(alloc_heap(), bool, tree.len);
    h->empty = ALLOC(alloc_heap(), bool, tree.len);
    h->est = ALLOC(alloc_heap(), struct ht_est, tree.len);
    ht_prepare(h);
    struct ht_sub root;
    ht_sub_init(&root, width, TMAIL_HTML_NONE);
    ht_render(h, &root, 0);
    if (plain && h->links.len > 0) {
        ht_start_block(&root);
        ht_flush_wrapping(&root);
        for (size_t i = 0; i < h->links.len; i++) {
            struct buf note;
            buf_init(&note, alloc_heap());
            buf_format(&note, "[%zu]: ", i + 1);
            str url = buf_str(&h->links.items[i]);
            for (size_t k = 0; k < url.len; k++) {
                buf_put_byte(&note, url.ptr[k] == '\n' ? ' ' : url.ptr[k]);
            }
            // Hard wrapped at the width.
            struct ht_line line = {0};
            str all = buf_str(&note);
            size_t at = 0;
            while (at < all.len) {
                size_t here = at;
                int cw = ht_cw(utf8_next(all, &at));
                size_t c_w = cw > 0 ? (size_t)cw : 0;
                if (line.width + c_w > width && line.len > 0) {
                    ht_add_line(&root, line);
                    line = (struct ht_line){0};
                }
                ht_push(&line, str_slice(all, here, at - here), TMAIL_HTML_NONE, false);
            }
            ht_add_line(&root, line);
            buf_drop(&note);
        }
    }
    ht_flush_wrapping(&root);
    *lines = root.lines;
    root.lines = (struct ht_lines){0};
    ht_sub_drop(&root);
    ALLOC_DROP(alloc_heap(), h->kinds, tree.len);
    ALLOC_DROP(alloc_heap(), h->exists, tree.len);
    ALLOC_DROP(alloc_heap(), h->empty, tree.len);
    ALLOC_DROP(alloc_heap(), h->est, tree.len);
    tmail_bufs_drop(&h->links);
    tmail_html_tree_drop(&tree);
    h->t = nullptr;
}

// Laying out recurses through the sender's nesting (at most TMAIL_HTML_MAX_OPEN deep), so it runs on
// a thread of its own with a stack that holds that wherever it's called from (mail.rs's
// RENDER_STACK, which callers had to remember).
enum { HT_STACK = 64 << 20 };

struct ht_job {
    str html;
    size_t width;
    bool plain;
    struct ht *h;
    struct ht_lines *lines;
};

static void ht_job_run(void *arg) {
    struct ht_job *job = arg;
    ht_lay_out(job->html, job->width, job->plain, job->h, job->lines);
}

static void ht_lay_out_deep(str html, size_t width, bool plain, struct ht *h, struct ht_lines *lines) {
    struct ht_job job = {html, width, plain, h, lines};
    struct platform_thread *thread = nullptr;
    struct error err = {0};
    if (platform_thread_start(ht_job_run, &job, HT_STACK, "html", &thread, &err) != status_ok) {
        fault("tuimail: no thread to lay out HTML on");
    }
    platform_thread_join(thread);
}

void tmail_html_text_drop(struct tmail_html_text *t) {
    for (size_t i = 0; i < t->lines.len; i++) {
        struct tmail_html_line *l = &t->lines.items[i];
        for (size_t k = 0; k < l->len; k++) {
            buf_drop(&l->items[k].text);
        }
        if (l->a != nullptr) {
            ALLOC_DROP(l->a, l->items, l->cap);
        }
    }
    if (t->lines.a != nullptr) {
        ALLOC_DROP(t->lines.a, t->lines.items, t->lines.cap);
    }
    if (t->tags.a != nullptr) {
        ALLOC_DROP(t->tags.a, t->tags.items, t->tags.cap);
    }
    tmail_bufs_drop(&t->urls);
    *t = (struct tmail_html_text){0};
}

void tmail_html_rich(str html, size_t width, struct tmail_html_text *out, struct allocator *a) {
    struct ht h;
    struct ht_lines lines;
    ht_lay_out_deep(html, width, false, &h, &lines);
    *out = (struct tmail_html_text){0};
    for (size_t i = 0; i < lines.len; i++) {
        struct tmail_html_line *line = DECL_PUSH(out->lines, a);
        struct ht_line *from = &lines.items[i];
        for (size_t k = 0; k < from->len; k++) {
            struct tmail_html_piece *p = DECL_PUSH(*line, a);
            buf_init(&p->text, a);
            buf_put(&p->text, buf_str(&from->items[k].s));
            p->tag = from->items[k].tag;
        }
    }
    for (size_t i = 0; i < h.tags.len; i++) {
        *DECL_PUSH(out->tags, a) = h.tags.items[i];
    }
    for (size_t i = 0; i < h.urls.len; i++) {
        tmail_bufs_push(&out->urls, buf_str(&h.urls.items[i]), a);
    }
    out->cut = h.cut;
    ht_lines_drop(&lines);
    if (h.tags.a != nullptr) {
        ALLOC_DROP(h.tags.a, h.tags.items, h.tags.cap);
    }
    tmail_bufs_drop(&h.urls);
}

void tmail_html_plain(str html, size_t width, struct buf *out) {
    struct ht h;
    struct ht_lines lines;
    ht_lay_out_deep(html, width, true, &h, &lines);
    for (size_t i = 0; i < lines.len; i++) {
        struct ht_line *l = &lines.items[i];
        for (size_t k = 0; k < l->len; k++) {
            buf_put(out, buf_str(&l->items[k].s));
        }
        buf_put_byte(out, '\n');
    }
    ht_lines_drop(&lines);
    if (h.tags.a != nullptr) {
        ALLOC_DROP(h.tags.a, h.tags.items, h.tags.cap);
    }
    tmail_bufs_drop(&h.urls);
}
