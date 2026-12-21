// house: counter
// HTML from mail read into a tree, as a browser's parser builds it (html5ever's, which the Rust's
// html2text read), in the rules mail's HTML needs. A sender writes it, so nothing here trusts it:
// every place and length is checked, and nesting past TMAIL_HTML_MAX_OPEN is added flat.
#include "tmail.h"

// The most attributes kept of an element.
#define HP_MAX_ATTRS ((size_t)100)
// The most formatting elements listed since the last cell opened.
#define HP_MAX_FORMATTING ((size_t)100)
// How many may be opened again in a short message.
#define HP_LEAST_REOPENED ((size_t)10'000)

// --- Small sets of names ------------------------------------------------------------------------

static bool hp_in(str name, const char *const *set, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (str_eq(name, str_from(set[i]))) {
            return true;
        }
    }
    return false;
}

#define HP_IN(name, set) hp_in((name), (set), sizeof(set) / sizeof((set)[0]))

static const char *const hp_void[] = {"area",  "base", "br",   "col",   "embed",  "hr",    "img",
                                      "input", "link", "meta", "param", "source", "track", "wbr"};

// Read as raw text up to their end tag.
static const char *const hp_raw[] = {"script", "style",    "title",     "textarea", "xmp",
                                     "iframe", "noembed",  "noframes",  "plaintext"};

// Start tags that end an open p.
static const char *const hp_closes_p[] = {
    "address", "article", "aside",  "blockquote", "center",  "details", "dialog", "dir",  "div",
    "dl",      "fieldset", "figcaption", "figure", "footer",  "form",    "h1",     "h2",   "h3",
    "h4",      "h5",       "h6",         "header", "hgroup",  "hr",      "main",   "menu", "nav",
    "ol",      "p",        "pre",        "section", "summary", "ul",     "li",     "dd",   "dt",
    "listing", "xmp",      "plaintext"};

// HTML's special elements: an end tag for another element stops at them.
static const char *const hp_special[] = {
    "address",  "applet",  "area",     "article", "aside",    "base",     "basefont", "bgsound", "blockquote",
    "body",     "br",      "button",   "caption", "center",   "col",      "colgroup", "dd",      "details",
    "dir",      "div",     "dl",       "dt",      "embed",    "fieldset", "figcaption", "figure", "footer",
    "form",     "frame",   "frameset", "h1",      "h2",       "h3",       "h4",       "h5",      "h6",
    "head",     "header",  "hgroup",   "hr",      "html",     "iframe",   "img",      "input",   "li",
    "link",     "listing", "main",     "marquee", "menu",     "meta",     "nav",      "noembed", "noframes",
    "noscript", "object",  "ol",       "p",       "param",    "plaintext", "pre",     "script",  "section",
    "select",   "source",  "style",    "summary", "table",    "tbody",    "td",       "template", "textarea",
    "tfoot",    "th",      "thead",    "title",   "tr",       "track",    "ul",       "wbr",     "xmp"};

// Formatting elements: their end tags reach past special ones, as the adoption agency does.
static const char *const hp_formatting[] = {"a",     "b",      "big",    "code", "em", "font", "i",
                                            "nobr",  "s",      "small",  "strike", "strong", "tt", "u"};

static const char *const hp_headings[] = {"h1", "h2", "h3", "h4", "h5", "h6"};
static const char *const hp_table_parts[] = {"table", "tbody", "thead", "tfoot", "tr"};
static const char *const hp_table_sections[] = {"tbody", "thead", "tfoot"};
// What a table takes as its own; anything else inside one, outside a cell, goes before it.
static const char *const hp_table_own[] = {"caption", "colgroup", "col", "tbody", "thead",    "tfoot", "tr",
                                           "td",      "th",       "table", "script", "style", "template"};

// --- Character references -------------------------------------------------------------------------

// &nbsp; to &yuml;: U+00A0 to U+00FF in order, each also read without its semicolon.
static const char *const hp_latin1[96] = {
    "nbsp",   "iexcl",  "cent",   "pound",  "curren", "yen",    "brvbar", "sect",   "uml",    "copy",   "ordf",
    "laquo",  "not",    "shy",    "reg",    "macr",   "deg",    "plusmn", "sup2",   "sup3",   "acute",  "micro",
    "para",   "middot", "cedil",  "sup1",   "ordm",   "raquo",  "frac14", "frac12", "frac34", "iquest", "Agrave",
    "Aacute", "Acirc",  "Atilde", "Auml",   "Aring",  "AElig",  "Ccedil", "Egrave", "Eacute", "Ecirc",  "Euml",
    "Igrave", "Iacute", "Icirc",  "Iuml",   "ETH",    "Ntilde", "Ograve", "Oacute", "Ocirc",  "Otilde", "Ouml",
    "times",  "Oslash", "Ugrave", "Uacute", "Ucirc",  "Uuml",   "Yacute", "THORN",  "szlig",  "agrave", "aacute",
    "acirc",  "atilde", "auml",   "aring",  "aelig",  "ccedil", "egrave", "eacute", "ecirc",  "euml",   "igrave",
    "iacute", "icirc",  "iuml",   "eth",    "ntilde", "ograve", "oacute", "ocirc",  "otilde", "ouml",   "divide",
    "oslash", "ugrave", "uacute", "ucirc",  "uuml",   "yacute", "thorn",  "yuml"};

struct hp_entity {
    const char *name;
    uint32_t c;
};

// Read without a semicolon too, as HTML's legacy references are.
static const struct hp_entity hp_legacy[] = {{"amp", '&'},  {"AMP", '&'},  {"lt", '<'},    {"LT", '<'},
                                             {"gt", '>'},   {"GT", '>'},   {"quot", '"'},  {"QUOT", '"'},
                                             {"COPY", 0xA9}, {"REG", 0xAE}};

// Read only with their semicolon: the ones mail uses. Others are left as written (ORD-362).
static const struct hp_entity hp_named[] = {
    {"apos", '\''},     {"OElig", 0x152},   {"oelig", 0x153},   {"Scaron", 0x160},  {"scaron", 0x161},
    {"Yuml", 0x178},    {"fnof", 0x192},    {"circ", 0x2C6},    {"tilde", 0x2DC},   {"ensp", 0x2002},
    {"emsp", 0x2003},   {"numsp", 0x2007},  {"puncsp", 0x2008}, {"thinsp", 0x2009}, {"hairsp", 0x200A},
    {"ZeroWidthSpace", 0x200B}, {"zwnj", 0x200C}, {"zwj", 0x200D}, {"lrm", 0x200E}, {"rlm", 0x200F},
    {"ndash", 0x2013},  {"mdash", 0x2014},  {"horbar", 0x2015}, {"lsquo", 0x2018},  {"rsquo", 0x2019},
    {"sbquo", 0x201A},  {"ldquo", 0x201C},  {"rdquo", 0x201D},  {"bdquo", 0x201E},  {"dagger", 0x2020},
    {"Dagger", 0x2021}, {"bull", 0x2022},   {"hellip", 0x2026}, {"permil", 0x2030}, {"prime", 0x2032},
    {"Prime", 0x2033},  {"lsaquo", 0x2039}, {"rsaquo", 0x203A}, {"oline", 0x203E},  {"frasl", 0x2044},
    {"NoBreak", 0x2060}, {"euro", 0x20AC},  {"trade", 0x2122},  {"TRADE", 0x2122},  {"larr", 0x2190},
    {"uarr", 0x2191},   {"rarr", 0x2192},   {"darr", 0x2193},   {"harr", 0x2194},   {"minus", 0x2212},
    {"lowast", 0x2217}, {"infin", 0x221E},  {"asymp", 0x2248},  {"ne", 0x2260},     {"le", 0x2264},
    {"ge", 0x2265},     {"sdot", 0x22C5},   {"loz", 0x25CA},    {"star", 0x2606},   {"starf", 0x2605},
    {"spades", 0x2660}, {"clubs", 0x2663},  {"hearts", 0x2665}, {"diams", 0x2666},  {"check", 0x2713},
    {"cross", 0x2717},  {"nbsp", 0xA0},     {"alpha", 0x3B1},   {"beta", 0x3B2},    {"gamma", 0x3B3},
    {"delta", 0x3B4},   {"pi", 0x3C0},      {"mu", 0x3BC},      {"Omega", 0x3A9},   {"omega", 0x3C9},
    {"half", 0xBD},     {"dash", 0x2010},   {"colon", ':'},     {"comma", ','},     {"period", '.'},
    {"excl", '!'},      {"quest", '?'},     {"num", '#'},       {"dollar", '$'},    {"percnt", '%'},
    {"lpar", '('},      {"rpar", ')'},      {"ast", '*'},       {"plus", '+'},      {"sol", '/'},
    {"semi", ';'},      {"equals", '='},    {"lsqb", '['},      {"rsqb", ']'},      {"bsol", '\\'},
    {"lowbar", '_'},    {"grave", '`'},     {"lcub", '{'},      {"rcub", '}'},      {"verbar", '|'},
    {"vert", '|'},      {"Tab", '\t'},      {"NewLine", '\n'},  {"commat", '@'},    {"Hat", '^'}};

uint32_t tmail_cp1252_high(uint8_t b) {
    static const uint16_t high[32] = {0x20AC, 0x81,   0x201A, 0x192,  0x201E, 0x2026, 0x2020, 0x2021,
                                      0x2C6,  0x2030, 0x160,  0x2039, 0x152,  0x8D,   0x17D,  0x8F,
                                      0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                      0x2DC,  0x2122, 0x161,  0x203A, 0x153,  0x9D,   0x17E,  0x178};
    if (b < 0x80 || b > 0x9F) {
        return b;
    }
    return high[b - 0x80];
}

static bool hp_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static bool hp_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool hp_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static int hp_digit(char c, bool hex) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    return hex ? hex_digit_value(c) : -1;
}

// A legacy name that name starts with, the longest; its length, or 0.
static size_t hp_legacy_prefix(str name, uint32_t *c) {
    size_t best = 0;
    for (size_t i = 0; i < 96; i++) {
        str n = str_from(hp_latin1[i]);
        if (n.len > best && str_starts_with(name, n)) {
            best = n.len;
            *c = (uint32_t)tmail_size_add(0xA0, i);
        }
    }
    for (size_t i = 0; i < sizeof hp_legacy / sizeof hp_legacy[0]; i++) {
        str n = str_from(hp_legacy[i].name);
        if (n.len > best && str_starts_with(name, n)) {
            best = n.len;
            *c = hp_legacy[i].c;
        }
    }
    return best;
}

static bool hp_named_ref(str name, uint32_t *c) {
    uint32_t legacy = 0;
    if (hp_legacy_prefix(name, &legacy) == name.len) {
        *c = legacy;
        return true;
    }
    for (size_t i = 0; i < sizeof hp_named / sizeof hp_named[0]; i++) {
        if (str_eq(name, str_from(hp_named[i].name))) {
            *c = hp_named[i].c;
            return true;
        }
    }
    return false;
}

// The reference after the & at s[at - 1]: its character, and how many bytes after the & it
// took; 0 when it isn't one (the & is then text).
static size_t hp_reference(str s, size_t at, bool attr, uint32_t *c) {
    if (at >= s.len) {
        return 0;
    }
    if (s.ptr[at] == '#') {
        size_t i = tmail_size_add(at, 1);
        bool hex = i < s.len && (s.ptr[i] == 'x' || s.ptr[i] == 'X');
        if (hex) {
            i++;
        }
        size_t digits = i;
        uint32_t value = 0;
        while (i < s.len && hp_digit(s.ptr[i], hex) >= 0) {
            if (value <= 0x10FFFF) {
                value = value * (hex ? 16U : 10U) + (uint32_t)hp_digit(s.ptr[i], hex);
            }
            i++;
        }
        if (i == digits) {
            return 0;
        }
        if (i < s.len && s.ptr[i] == ';') {
            i++;
        }
        if (value == 0 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
            value = 0xFFFD;
        } else if (value >= 0x80 && value <= 0x9F) {
            value = tmail_cp1252_high((uint8_t)value);
        }
        *c = value;
        return tmail_size_sub(i, at);
    }
    size_t end = at;
    while (end < s.len && hp_alnum(s.ptr[end]) && tmail_size_sub(end, at) < 40) {
        end++;
    }
    if (end == at) {
        return 0;
    }
    str name = str_slice(s, at, tmail_size_sub(end, at));
    if (end < s.len && s.ptr[end] == ';' && hp_named_ref(name, c)) {
        return tmail_size_add(name.len, 1);
    }
    size_t prefix = hp_legacy_prefix(name, c);
    if (prefix == 0) {
        return 0;
    }
    size_t after = tmail_size_add(at, prefix);
    if (attr && after < s.len && (hp_alnum(s.ptr[after]) || s.ptr[after] == '=')) {
        return 0;
    }
    return prefix;
}

// s with its references read and its line ends as \n, appended.
static void hp_decode(str s, bool attr, struct buf *out) {
    size_t i = 0;
    while (i < s.len) {
        char ch = s.ptr[i];
        if (ch == '&') {
            uint32_t c = 0;
            size_t took = hp_reference(s, tmail_size_add(i, 1), attr, &c);
            if (took > 0) {
                utf8_encode(out, c);
                i = tmail_size_add(i, tmail_size_add(took, 1));
                continue;
            }
        } else if (ch == '\r') {
            buf_put_byte(out, '\n');
            i++;
            if (i < s.len && s.ptr[i] == '\n') {
                i++;
            }
            continue;
        } else if (ch == '\0') {
            i++;
            continue;
        }
        buf_put_byte(out, ch);
        i++;
    }
}

// --- The tree ---------------------------------------------------------------------------------------

struct hp_open {
    struct allocator *a;
    size_t *items;
    size_t len;
    size_t cap;
};

// What an open element is, kept with it, so a walk down the open elements reads no names.
struct hp_opened {
    uint32_t is;   // hp_is_ bits
    uint32_t hash; // of its name
};

struct hp_openeds {
    struct allocator *a;
    struct hp_opened *items;
    size_t len;
    size_t cap;
};

struct hp_flags {
    struct allocator *a;
    bool *items;
    size_t len;
    size_t cap;
};

struct hp {
    str s;
    size_t at;
    struct tmail_html_tree *t;
    struct hp_open open;
    struct hp_openeds opened;  // by place in open
    struct hp_flags on_stack;  // by node
    struct hp_open formatting; // HTML's active formatting elements; TMAIL_HTML_NONE is a marker
    size_t raw;                // the element whose raw text is being read, or TMAIL_HTML_NONE
    size_t foreign;            // how many svg and math elements are open
    size_t reopened;           // how many formatting elements were opened again
};

// What a name is, for the rules that ask of an open element.
enum : uint32_t {
    hp_is_special = 1U << 0U,
    hp_is_heading = 1U << 1U,
    hp_is_table_part = 1U << 2U,
    hp_is_section = 1U << 3U,
    hp_is_cell = 1U << 4U,
    hp_is_marker = 1U << 5U,
    hp_is_scope = 1U << 6U,
    hp_is_past_item = 1U << 7U,
    hp_is_p = 1U << 8U,
    hp_is_li = 1U << 9U,
    hp_is_dd_dt = 1U << 10U,
    hp_is_row = 1U << 11U,
    hp_is_table = 1U << 12U,
    hp_is_option = 1U << 13U,
    hp_is_head = 1U << 14U,
    hp_is_html = 1U << 15U,
    hp_is_body = 1U << 16U,
    hp_is_foreign = 1U << 17U,
};

static const char *const hp_markers[] = {"td", "th", "caption", "applet", "marquee", "object"};
static const char *const hp_scope[] = {"table", "td", "th", "caption", "html", "body", "button", "applet",
                                       "marquee", "object", "template"};
// The special elements an li or dd looks past for the one it closes.
static const char *const hp_past_item[] = {"address", "div", "p"};
static const char *const hp_cells[] = {"td", "th"};
static const char *const hp_dd_dt[] = {"dd", "dt"};
static const char *const hp_foreign[] = {"svg", "math"};

static uint32_t hp_is(str name) {
    uint32_t is = 0;
    is |= HP_IN(name, hp_special) ? hp_is_special : 0;
    is |= HP_IN(name, hp_headings) ? hp_is_heading : 0;
    is |= HP_IN(name, hp_table_parts) ? hp_is_table_part : 0;
    is |= HP_IN(name, hp_table_sections) ? hp_is_section : 0;
    is |= HP_IN(name, hp_cells) ? hp_is_cell : 0;
    is |= HP_IN(name, hp_markers) ? hp_is_marker : 0;
    is |= HP_IN(name, hp_scope) ? hp_is_scope : 0;
    is |= HP_IN(name, hp_past_item) ? hp_is_past_item : 0;
    is |= HP_IN(name, hp_dd_dt) ? hp_is_dd_dt : 0;
    is |= HP_IN(name, hp_foreign) ? hp_is_foreign : 0;
    is |= str_eq(name, STR("p")) ? hp_is_p : 0;
    is |= str_eq(name, STR("li")) ? hp_is_li : 0;
    is |= str_eq(name, STR("tr")) ? hp_is_row : 0;
    is |= str_eq(name, STR("table")) ? hp_is_table : 0;
    is |= str_eq(name, STR("option")) ? hp_is_option : 0;
    is |= str_eq(name, STR("head")) ? hp_is_head : 0;
    is |= str_eq(name, STR("html")) ? hp_is_html : 0;
    is |= str_eq(name, STR("body")) ? hp_is_body : 0;
    return is;
}

static uint32_t hp_hash(str name) {
    uint32_t h = 2'166'136'261U;
    for (size_t i = 0; i < name.len; i++) {
        h = (h ^ (unsigned char)name.ptr[i]) * 16'777'619U;
    }
    return h;
}

static bool hp_is_open(const struct hp *p, size_t node) {
    return node < p->on_stack.len && p->on_stack.items[node];
}

static void hp_set_open(struct hp *p, size_t node, bool open) {
    while (p->on_stack.len <= node) {
        *DECL_PUSH(p->on_stack, p->t->a) = false;
    }
    p->on_stack.items[node] = open;
}

str tmail_hnode_str(const struct tmail_html_tree *t, size_t node) {
    const struct tmail_hnode *n = &t->items[node];
    return str_slice(buf_str(&t->strings), n->at, n->len);
}

bool tmail_hnode_is(const struct tmail_html_tree *t, size_t node, str name) {
    return node < t->len && t->items[node].kind == tmail_hkind_element && str_eq(tmail_hnode_str(t, node), name);
}

bool tmail_hnode_attr(const struct tmail_html_tree *t, size_t node, str name, str *value) {
    const struct tmail_hnode *n = &t->items[node];
    str all = buf_str(&t->strings);
    for (size_t i = 0; i < n->nattrs; i++) {
        const struct tmail_hattr *at = &t->attrs.items[tmail_size_add(n->attrs, i)];
        if (str_eq(str_slice(all, at->name_at, at->name_len), name)) {
            *value = str_slice(all, at->value_at, at->value_len);
            return true;
        }
    }
    return false;
}

void tmail_html_tree_drop(struct tmail_html_tree *t) {
    if (t->a != nullptr) {
        ALLOC_DROP(t->a, t->items, t->cap);
    }
    if (t->attrs.a != nullptr) {
        ALLOC_DROP(t->attrs.a, t->attrs.items, t->attrs.cap);
    }
    buf_drop(&t->strings);
    *t = (struct tmail_html_tree){0};
}

static size_t hp_new(struct tmail_html_tree *t, enum tmail_hkind kind) {
    struct tmail_hnode *n = DECL_PUSH(*t, t->a);
    n->parent = TMAIL_HTML_NONE;
    n->first = TMAIL_HTML_NONE;
    n->last = TMAIL_HTML_NONE;
    n->next = TMAIL_HTML_NONE;
    n->prev = TMAIL_HTML_NONE;
    n->at = t->strings.len;
    n->kind = kind;
    return tmail_size_sub(t->len, 1);
}

// child into parent, before before (at the end when TMAIL_HTML_NONE).
static void hp_insert(struct tmail_html_tree *t, size_t parent, size_t before, size_t child) {
    t->items[child].parent = parent;
    if (before == TMAIL_HTML_NONE) {
        size_t last = t->items[parent].last;
        if (last == TMAIL_HTML_NONE) {
            t->items[parent].first = child;
        } else {
            t->items[last].next = child;
            t->items[child].prev = last;
        }
        t->items[parent].last = child;
        return;
    }
    size_t prev = t->items[before].prev;
    t->items[child].next = before;
    t->items[child].prev = prev;
    t->items[before].prev = child;
    if (prev == TMAIL_HTML_NONE) {
        t->items[parent].first = child;
    } else {
        t->items[prev].next = child;
    }
}

static size_t hp_current(const struct hp *p) {
    return p->open.items[tmail_size_sub(p->open.len, 1)];
}

// What the open element at place i (from 1) is.
static uint32_t hp_open_is(const struct hp *p, size_t i) {
    return p->opened.items[tmail_size_sub(i, 1)].is;
}

static str hp_name(const struct hp *p, size_t node) {
    return tmail_hnode_str(p->t, node);
}

// Where what is read now goes: the parent and the node it goes before. Inside a table but
// outside its cells, it goes before the table.
static void hp_target(const struct hp *p, bool own_table_part, size_t *parent, size_t *before) {
    size_t cur = hp_current(p);
    *parent = cur;
    *before = TMAIL_HTML_NONE;
    if (own_table_part || (hp_open_is(p, p->open.len) & hp_is_table_part) == 0) {
        return;
    }
    for (size_t i = p->open.len; i > 0; i--) {
        if ((hp_open_is(p, i) & hp_is_table) != 0) {
            size_t node = p->open.items[tmail_size_sub(i, 1)];
            size_t up = p->t->items[node].parent;
            if (up != TMAIL_HTML_NONE) {
                *parent = up;
                *before = node;
            }
            return;
        }
    }
}

static void hp_reconstruct(struct hp *p);

static void hp_text(struct hp *p, str raw, bool decode) {
    if (raw.len == 0) {
        return;
    }
    hp_reconstruct(p);
    size_t parent = 0;
    size_t before = TMAIL_HTML_NONE;
    hp_target(p, false, &parent, &before);
    if (before != TMAIL_HTML_NONE || parent != hp_current(p)) {
        // Only text that shows is moved out of a table; its spaces are the table's own.
        bool blank = true;
        for (size_t i = 0; i < raw.len; i++) {
            blank = blank && hp_space(raw.ptr[i]);
        }
        if (blank) {
            return;
        }
    }
    struct tmail_html_tree *t = p->t;
    // Text right after text, with nothing between, joins it.
    size_t prev = before == TMAIL_HTML_NONE ? t->items[parent].last : t->items[before].prev;
    size_t node = TMAIL_HTML_NONE;
    if (prev != TMAIL_HTML_NONE && t->items[prev].kind == tmail_hkind_text &&
        tmail_size_add(t->items[prev].at, t->items[prev].len) == t->strings.len) {
        node = prev;
    } else {
        node = hp_new(t, tmail_hkind_text);
        hp_insert(t, parent, before, node);
    }
    size_t start = t->strings.len;
    if (decode) {
        hp_decode(raw, false, &t->strings);
    } else {
        buf_put(&t->strings, raw);
    }
    t->items[node].len = tmail_size_add(t->items[node].len, tmail_size_sub(t->strings.len, start));
}

static void hp_pop(struct hp *p) {
    size_t node = hp_current(p);
    uint32_t is = hp_open_is(p, p->open.len);
    if ((is & hp_is_foreign) != 0) {
        if (p->foreign > 0) {
            p->foreign--;
        }
    }
    if ((is & hp_is_marker) != 0) {
        // Closing a cell clears the formatting list back to its marker.
        while (p->formatting.len > 0) {
            p->formatting.len = tmail_size_sub(p->formatting.len, 1);
            if (p->formatting.items[p->formatting.len] == TMAIL_HTML_NONE) {
                break;
            }
        }
    }
    hp_set_open(p, node, false);
    p->open.len = tmail_size_sub(p->open.len, 1);
    p->opened.len = p->open.len;
}

// Pops through the open element at place i (1 is the bottom).
static void hp_pop_to(struct hp *p, size_t i) {
    while (p->open.len >= i && p->open.len > 1) {
        hp_pop(p);
    }
}

// The place (from 1) of the nearest open element that is one of want, looking no further than one of stop; 0 when
// there's none.
static size_t hp_find_open(const struct hp *p, uint32_t want, uint32_t stop) {
    for (size_t i = p->open.len; i > 1; i--) {
        uint32_t is = hp_open_is(p, i);
        if ((is & want) != 0) {
            return i;
        }
        if ((is & stop) != 0) {
            return 0;
        }
    }
    return 0;
}

static void hp_close_p(struct hp *p) {
    size_t at = hp_find_open(p, hp_is_p, hp_is_scope);
    if (at > 0) {
        hp_pop_to(p, at);
    }
}

// An li (or dd or dt) closes the open one, looking past only inline elements and address, div and
// p.
static void hp_close_item(struct hp *p, uint32_t item) {
    for (size_t i = p->open.len; i > 1; i--) {
        uint32_t is = hp_open_is(p, i);
        if ((is & item) != 0) {
            hp_pop_to(p, i);
            return;
        }
        if ((is & hp_is_special) != 0 && (is & hp_is_past_item) == 0) {
            return;
        }
    }
}

// The place of the open element that is one of want, if it is inside the nearest open table.
static size_t hp_in_table(const struct hp *p, uint32_t want) {
    size_t table = hp_find_open(p, hp_is_table, 0);
    size_t at = hp_find_open(p, want, 0);
    return at > table ? at : 0;
}

static size_t hp_element(struct hp *p, str name, size_t parent, size_t before) {
    struct tmail_html_tree *t = p->t;
    size_t node = hp_new(t, tmail_hkind_element);
    buf_put(&t->strings, name);
    t->items[node].len = name.len;
    t->items[node].attrs = t->attrs.len;
    hp_insert(t, parent, before, node);
    return node;
}

// False when it was one too many and stays closed.
static bool hp_push(struct hp *p, size_t node) {
    if (p->open.len >= TMAIL_HTML_MAX_OPEN) {
        return false;
    }
    str name = hp_name(p, node);
    *DECL_PUSH(p->open, p->t->a) = node;
    *DECL_PUSH(p->opened, p->t->a) = (struct hp_opened){.is = hp_is(name), .hash = hp_hash(name)};
    hp_set_open(p, node, true);
    return true;
}

// The place in the formatting list of the last element called name after the last marker, or
// TMAIL_HTML_NONE.
static size_t hp_formatting_find(const struct hp *p, str name) {
    for (size_t i = p->formatting.len; i > 0; i--) {
        size_t node = p->formatting.items[tmail_size_sub(i, 1)];
        if (node == TMAIL_HTML_NONE) {
            return TMAIL_HTML_NONE;
        }
        if (str_eq(hp_name(p, node), name)) {
            return tmail_size_sub(i, 1);
        }
    }
    return TMAIL_HTML_NONE;
}

static void hp_formatting_remove(struct hp *p, size_t at) {
    for (size_t i = at; tmail_size_add(i, 1) < p->formatting.len; i++) {
        p->formatting.items[i] = p->formatting.items[tmail_size_add(i, 1)];
    }
    p->formatting.len = tmail_size_sub(p->formatting.len, 1);
}

// The same name and attributes, in the same order.
static bool hp_same_element(const struct hp *p, size_t a, size_t b) {
    const struct tmail_html_tree *t = p->t;
    if (!str_eq(hp_name(p, a), hp_name(p, b)) || t->items[a].nattrs != t->items[b].nattrs) {
        return false;
    }
    str all = buf_str(&t->strings);
    for (size_t i = 0; i < t->items[a].nattrs; i++) {
        const struct tmail_hattr *x = &t->attrs.items[tmail_size_add(t->items[a].attrs, i)];
        const struct tmail_hattr *y = &t->attrs.items[tmail_size_add(t->items[b].attrs, i)];
        if (!str_eq(str_slice(all, x->name_at, x->name_len), str_slice(all, y->name_at, y->name_len)) ||
            !str_eq(str_slice(all, x->value_at, x->value_len), str_slice(all, y->value_at, y->value_len))) {
            return false;
        }
    }
    return true;
}

// A formatting element opened: listed, no more than three alike after the last marker (HTML's
// Noah's Ark clause), and no more than HP_MAX_FORMATTING in all.
static void hp_formatting_add(struct hp *p, size_t node) {
    size_t alike = 0;
    size_t listed = 0;
    size_t earliest = TMAIL_HTML_NONE;
    for (size_t i = p->formatting.len; i > 0; i--) {
        size_t other = p->formatting.items[tmail_size_sub(i, 1)];
        if (other == TMAIL_HTML_NONE) {
            break;
        }
        listed++;
        if (hp_same_element(p, other, node)) {
            alike++;
            earliest = tmail_size_sub(i, 1);
        }
    }
    if (alike >= 3) {
        hp_formatting_remove(p, earliest);
    } else if (listed >= HP_MAX_FORMATTING) {
        hp_formatting_remove(p, tmail_size_sub(p->formatting.len, listed));
    }
    *DECL_PUSH(p->formatting, p->t->a) = node;
}


// A start tag's name read; the implied end tags closed, the element made and opened. Gives the
// element, or TMAIL_HTML_NONE when the tag is dropped.
// Start tags that don't reopen the formatting elements a block closed.
static const char *const hp_no_reconstruct[] = {
    "html",     "body",    "head",   "address", "article", "aside",    "blockquote", "center", "details",
    "dialog",   "dir",     "div",    "dl",      "fieldset", "figcaption", "figure",  "footer", "header",
    "hgroup",   "main",    "menu",   "nav",     "ol",      "p",        "section",    "summary", "ul",
    "h1",       "h2",      "h3",     "h4",      "h5",      "h6",       "pre",        "listing", "form",
    "li",       "dd",      "dt",     "plaintext", "table", "hr",       "param",      "source", "track",
    "textarea", "iframe",  "noembed", "noframes", "noscript", "caption", "col",      "colgroup", "frame",
    "tbody",    "td",      "tfoot",  "th",      "thead",   "tr",       "script",     "style",  "title",
    "meta",     "link",    "base",   "template"};

// HTML's reconstruction of the active formatting elements: those a block closed are opened again,
// the same, where text or an inline element goes next. A message can have them all closed and opened again at every
// few letters, so past HP_LEAST_REOPENED and a fourth of its length they stay closed.
static void hp_reconstruct(struct hp *p) {
    size_t n = p->formatting.len;
    if (n == 0 || p->open.len >= TMAIL_HTML_MAX_OPEN) {
        return;
    }
    size_t last = p->formatting.items[tmail_size_sub(n, 1)];
    if (last == TMAIL_HTML_NONE || hp_is_open(p, last)) {
        return;
    }
    size_t i = tmail_size_sub(n, 1);
    while (i > 0) {
        size_t e = p->formatting.items[tmail_size_sub(i, 1)];
        if (e == TMAIL_HTML_NONE || hp_is_open(p, e)) {
            break;
        }
        i--;
    }
    struct buf name;
    buf_init(&name, alloc_heap());
    for (; i < n && p->open.len < TMAIL_HTML_MAX_OPEN; i++) {
        if (p->reopened >= tmail_size_add(HP_LEAST_REOPENED, p->s.len / 4)) {
            break;
        }
        p->reopened++;
        size_t old = p->formatting.items[i];
        buf_clear(&name);
        buf_put(&name, hp_name(p, old));
        size_t parent = 0;
        size_t before = TMAIL_HTML_NONE;
        hp_target(p, false, &parent, &before);
        size_t node = hp_element(p, buf_str(&name), parent, before);
        p->t->items[node].attrs = p->t->items[old].attrs;
        p->t->items[node].nattrs = p->t->items[old].nattrs;
        (void)hp_push(p, node);
        p->formatting.items[i] = node;
    }
    buf_drop(&name);
}

// A formatting element's end tag, as HTML's adoption agency reads it, without its moving of the
// blocks opened inside the element (ORD-362): false when no such element is listed.
static bool hp_end_formatting(struct hp *p, str name) {
    size_t at = hp_formatting_find(p, name);
    if (at == TMAIL_HTML_NONE) {
        return false;
    }
    size_t node = p->formatting.items[at];
    hp_formatting_remove(p, at);
    if (hp_is_open(p, node)) {
        for (size_t i = p->open.len; i > 1; i--) {
            size_t open = p->open.items[tmail_size_sub(i, 1)];
            if (open == node) {
                hp_pop_to(p, i);
                break;
            }
            if ((hp_open_is(p, i) & hp_is_special) != 0) {
                // A block opened inside it stays open, as the adoption agency keeps it.
                break;
            }
        }
    }
    return true;
}

static size_t hp_start(struct hp *p, str name, bool self_closing, const struct tmail_hattrs *attrs) {
    if (str_eq(name, STR("body"))) {
        size_t head = hp_find_open(p, hp_is_head, 0);
        if (head > 0) {
            hp_pop_to(p, head);
        }
    }
    if ((str_eq(name, STR("html")) || str_eq(name, STR("body"))) &&
        hp_find_open(p, str_eq(name, STR("html")) ? hp_is_html : hp_is_body, 0) > 0) {
        return TMAIL_HTML_NONE;
    }
    if (HP_IN(name, hp_closes_p)) {
        hp_close_p(p);
    }
    if (str_eq(name, STR("li"))) {
        hp_close_item(p, hp_is_li);
    } else if (str_eq(name, STR("dd")) || str_eq(name, STR("dt"))) {
        hp_close_item(p, hp_is_dd_dt);
    } else if (HP_IN(name, hp_headings)) {
        if ((hp_open_is(p, p->open.len) & hp_is_heading) != 0) {
            hp_pop(p);
        }
    } else if (str_eq(name, STR("tr"))) {
        size_t at = hp_in_table(p, hp_is_row | hp_is_cell);
        if (at > 0) {
            size_t row = hp_find_open(p, hp_is_row, 0);
            hp_pop_to(p, row > 0 && row < at ? row : at);
        }
    } else if (str_eq(name, STR("td")) || str_eq(name, STR("th"))) {
        size_t at = hp_in_table(p, hp_is_cell);
        if (at > 0) {
            hp_pop_to(p, at);
        }
    } else if (HP_IN(name, hp_table_sections)) {
        size_t at = hp_in_table(p, hp_is_section | hp_is_row | hp_is_cell);
        if (at > 0) {
            size_t table = hp_find_open(p, hp_is_table, 0);
            hp_pop_to(p, tmail_size_add(table, 1));
        }
    } else if (str_eq(name, STR("option"))) {
        if (hp_find_open(p, hp_is_option, 0) == p->open.len) {
            hp_pop(p);
        }
    }
    // A cell straight in a table or its body gets the row a browser supplies.
    bool cell = str_eq(name, STR("td")) || str_eq(name, STR("th"));
    if (cell) {
        size_t cur = hp_current(p);
        if ((hp_open_is(p, p->open.len) & (hp_is_table | hp_is_section)) != 0) {
            size_t row = hp_element(p, STR("tr"), cur, TMAIL_HTML_NONE);
            (void)hp_push(p, row);
        }
    }
    size_t parent = 0;
    size_t before = TMAIL_HTML_NONE;
    bool formatting = HP_IN(name, hp_formatting);
    if (str_eq(name, STR("a")) && hp_formatting_find(p, name) != TMAIL_HTML_NONE) {
        // An a inside an a ends the first.
        (void)hp_end_formatting(p, name);
    }
    if (!HP_IN(name, hp_no_reconstruct)) {
        hp_reconstruct(p);
    }
    hp_target(p, HP_IN(name, hp_table_own), &parent, &before);
    size_t node = hp_element(p, name, parent, before);
    struct tmail_html_tree *t = p->t;
    t->items[node].attrs = t->attrs.len;
    t->items[node].nattrs = attrs->len;
    for (size_t k = 0; k < attrs->len; k++) {
        *DECL_PUSH(t->attrs, t->a) = attrs->items[k];
    }
    bool is_void = HP_IN(name, hp_void) || (self_closing && p->foreign > 0);
    if (!is_void && hp_push(p, node)) {
        if (HP_IN(name, hp_foreign)) {
            p->foreign++;
        }
        if (formatting) {
            hp_formatting_add(p, node);
        } else if (HP_IN(name, hp_markers)) {
            *DECL_PUSH(p->formatting, p->t->a) = TMAIL_HTML_NONE;
        }
    }
    return node;
}

static void hp_end(struct hp *p, str name) {
    if (str_eq(name, STR("br"))) {
        (void)hp_start(p, name, false, &(struct tmail_hattrs){0});
        return;
    }
    if (str_eq(name, STR("html")) || str_eq(name, STR("body"))) {
        return;
    }
    bool formatting = HP_IN(name, hp_formatting);
    if (formatting && hp_end_formatting(p, name)) {
        return;
    }
    uint32_t hash = hp_hash(name);
    uint32_t stop = formatting ? hp_is_table_part | hp_is_cell : hp_is_special;
    for (size_t i = p->open.len; i > 1; i--) {
        const struct hp_opened *open = &p->opened.items[tmail_size_sub(i, 1)];
        if (open->hash == hash && str_eq(hp_name(p, p->open.items[tmail_size_sub(i, 1)]), name)) {
            hp_pop_to(p, i);
            return;
        }
        if ((open->is & stop) != 0) {
            return;
        }
    }
}

// The attributes of the tag whose name ends at p->at, up to its >. Gives false at the end of the
// text before the tag ends (a browser drops such a tag). Past HP_MAX_ATTRS the rest are left out.
static bool hp_attributes(struct hp *p, bool *self_closing, struct tmail_hattrs *out) {
    str s = p->s;
    size_t i = p->at;
    *self_closing = false;
    while (i < s.len) {
        char c = s.ptr[i];
        if (hp_space(c)) {
            i++;
            continue;
        }
        if (c == '>') {
            p->at = tmail_size_add(i, 1);
            return true;
        }
        if (c == '/') {
            i++;
            if (i < s.len && s.ptr[i] == '>') {
                *self_closing = true;
                p->at = tmail_size_add(i, 1);
                return true;
            }
            continue;
        }
        size_t name_at = i;
        i++;
        while (i < s.len && !hp_space(s.ptr[i]) && s.ptr[i] != '/' && s.ptr[i] != '>' && s.ptr[i] != '=') {
            i++;
        }
        str name = str_slice(s, name_at, tmail_size_sub(i, name_at));
        while (i < s.len && hp_space(s.ptr[i])) {
            i++;
        }
        str value = str_slice(s, i, 0);
        if (i < s.len && s.ptr[i] == '=') {
            i++;
            while (i < s.len && hp_space(s.ptr[i])) {
                i++;
            }
            if (i < s.len && (s.ptr[i] == '"' || s.ptr[i] == '\'')) {
                char quote = s.ptr[i];
                size_t from = tmail_size_add(i, 1);
                size_t end = from;
                while (end < s.len && s.ptr[end] != quote) {
                    end++;
                }
                if (end == s.len) {
                    return false;
                }
                value = str_slice(s, from, tmail_size_sub(end, from));
                i = tmail_size_add(end, 1);
            } else {
                size_t from = i;
                while (i < s.len && !hp_space(s.ptr[i]) && s.ptr[i] != '>') {
                    i++;
                }
                value = str_slice(s, from, tmail_size_sub(i, from));
            }
        }
        struct tmail_html_tree *t = p->t;
        struct buf *strings = &t->strings;
        size_t lower_at = strings->len;
        tmail_to_lower(name, strings);
        str lower = str_slice(buf_str(strings), lower_at, tmail_size_sub(strings->len, lower_at));
        bool repeated = out->len >= HP_MAX_ATTRS;
        for (size_t k = 0; k < out->len && !repeated; k++) {
            str had = str_slice(buf_str(strings), out->items[k].name_at, out->items[k].name_len);
            repeated = str_eq(had, lower);
        }
        if (repeated) {
            strings->len = lower_at;
            continue;
        }
        struct tmail_hattr *a = DECL_PUSH(*out, t->a);
        a->name_at = lower_at;
        a->name_len = lower.len;
        a->value_at = strings->len;
        hp_decode(value, true, strings);
        a->value_len = tmail_size_sub(strings->len, a->value_at);
    }
    return false;
}

// Up to and past the next > (a bogus comment or a doctype).
static void hp_skip_to_gt(struct hp *p) {
    while (p->at < p->s.len && p->s.ptr[p->at] != '>') {
        p->at++;
    }
    if (p->at < p->s.len) {
        p->at++;
    }
}

// The raw text of p->raw, up to its end tag.
static void hp_raw_text(struct hp *p) {
    struct buf own;
    buf_init(&own, alloc_heap());
    buf_put(&own, hp_name(p, p->raw));
    str name = buf_str(&own);
    str s = p->s;
    size_t i = p->at;
    size_t end = s.len;
    while (i < s.len) {
        if (s.ptr[i] == '<' && tmail_size_add(i, 1) < s.len && s.ptr[tmail_size_add(i, 1)] == '/') {
            size_t n = tmail_size_add(i, 2);
            size_t k = 0;
            while (k < name.len && tmail_size_add(n, k) < s.len) {
                char c = s.ptr[tmail_size_add(n, k)];
                if (c >= 'A' && c <= 'Z') {
                    c = (char)(c - 'A' + 'a');
                }
                if (c != name.ptr[k]) {
                    break;
                }
                k++;
            }
            size_t after = tmail_size_add(n, k);
            if (k == name.len && !str_eq(name, STR("plaintext")) &&
                (after == s.len || hp_space(s.ptr[after]) || s.ptr[after] == '/' || s.ptr[after] == '>')) {
                end = i;
                break;
            }
        }
        i++;
    }
    str text = str_slice(s, p->at, tmail_size_sub(end, p->at));
    hp_text(p, text, str_eq(name, STR("textarea")) || str_eq(name, STR("title")));
    p->at = end;
    if (end < s.len) {
        p->at = tmail_size_add(end, 2);
        hp_skip_to_gt(p);
        hp_end(p, name);
    }
    p->raw = TMAIL_HTML_NONE;
    buf_drop(&own);
}

static void hp_tag(struct hp *p) {
    str s = p->s;
    size_t lt = p->at;
    size_t i = tmail_size_add(lt, 1);
    if (i >= s.len) {
        hp_text(p, STR("<"), false);
        p->at = i;
        return;
    }
    char c = s.ptr[i];
    if (c == '!') {
        if (str_starts_with(str_slice(s, i, 3), STR("!--"))) {
            size_t from = tmail_size_add(i, 3);
            size_t close = str_find(str_slice(s, from, s.len), STR("-->"));
            p->at = close == tmail_size_sub(s.len, from) ? s.len : tmail_size_add(from, tmail_size_add(close, 3));
            return;
        }
        p->at = i;
        hp_skip_to_gt(p);
        return;
    }
    if (c == '?') {
        p->at = i;
        hp_skip_to_gt(p);
        return;
    }
    bool end = c == '/';
    if (end) {
        i++;
        if (i < s.len && s.ptr[i] == '>') {
            p->at = tmail_size_add(i, 1);
            return;
        }
        if (i < s.len && !hp_alpha(s.ptr[i])) {
            p->at = i;
            hp_skip_to_gt(p);
            return;
        }
    }
    if (i >= s.len || !hp_alpha(s.ptr[i])) {
        hp_text(p, STR("<"), false);
        p->at = tmail_size_add(lt, 1);
        return;
    }
    size_t name_at = i;
    while (i < s.len && !hp_space(s.ptr[i]) && s.ptr[i] != '/' && s.ptr[i] != '>') {
        i++;
    }
    struct buf name;
    buf_init(&name, alloc_heap());
    tmail_to_lower(str_slice(s, name_at, tmail_size_sub(i, name_at)), &name);
    p->at = i;
    struct tmail_hattrs attrs = {0};
    bool self_closing = false;
    bool whole = hp_attributes(p, &self_closing, &attrs);
    if (!whole) {
        p->at = s.len;
    } else if (end) {
        hp_end(p, buf_str(&name));
    } else {
        size_t node = hp_start(p, buf_str(&name), self_closing, &attrs);
        if (node != TMAIL_HTML_NONE) {
            if (HP_IN(buf_str(&name), hp_raw) && !self_closing) {
                p->raw = node;
            }
        }
    }
    if (attrs.a != nullptr) {
        ALLOC_DROP(attrs.a, attrs.items, attrs.cap);
    }
    buf_drop(&name);
}

void tmail_html_parse(str html, struct tmail_html_tree *out, struct allocator *a) {
    *out = (struct tmail_html_tree){.a = a};
    buf_init(&out->strings, a);
    struct hp p = {.s = html, .t = out, .raw = TMAIL_HTML_NONE};
    size_t doc = hp_new(out, tmail_hkind_document);
    *DECL_PUSH(p.open, a) = doc;
    *DECL_PUSH(p.opened, a) = (struct hp_opened){0};
    while (p.at < html.len) {
        if (p.raw != TMAIL_HTML_NONE) {
            hp_raw_text(&p);
            continue;
        }
        str rest = str_slice(html, p.at, html.len);
        size_t lt = str_find(rest, STR("<"));
        if (lt > 0) {
            hp_text(&p, str_slice(rest, 0, lt), true);
            p.at = tmail_size_add(p.at, lt);
            continue;
        }
        hp_tag(&p);
    }
    if (p.open.a != nullptr) {
        ALLOC_DROP(p.open.a, p.open.items, p.open.cap);
    }
    if (p.opened.a != nullptr) {
        ALLOC_DROP(p.opened.a, p.opened.items, p.opened.cap);
    }
    if (p.formatting.a != nullptr) {
        ALLOC_DROP(p.formatting.a, p.formatting.items, p.formatting.cap);
    }
    if (p.on_stack.a != nullptr) {
        ALLOC_DROP(p.on_stack.a, p.on_stack.items, p.on_stack.cap);
    }
}
