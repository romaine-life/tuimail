// Color themes (theme.rs, ported): the same sixteen-color palettes as tuigram, tuimeta and tuitube
// (themes/ in the repository, built in by #embed), mapped to what tuimail paints by role, so
// drawing code never names a palette color directly.
#include "tmail.h"

#include <stdatomic.h>

// A theme file: its name and its palette, as the Rust's ThemeFile.
#define THEME_FILE(X)                                                                                              \
    X(opt(string), name, "name")                                                                                  \
    X(map(string), palette, "palette", .flags = DECL_DEFAULT)
DECL_RECORD(tmail_theme_file, THEME_FILE);
DECL_DESCRIBE(tmail_theme_file, THEME_FILE);

static const char theme_latte[] = {
#embed "../themes/latte.toml"
};
static const char theme_frappe[] = {
#embed "../themes/frappe.toml"
};
static const char theme_macchiato[] = {
#embed "../themes/macchiato.toml"
};
static const char theme_mocha[] = {
#embed "../themes/mocha.toml"
};
static const char theme_tokyonight[] = {
#embed "../themes/tokyonight.toml"
};
static const char theme_dracula[] = {
#embed "../themes/dracula.toml"
};
static const char theme_gruvbox[] = {
#embed "../themes/gruvbox.toml"
};
static const char theme_nord[] = {
#embed "../themes/nord.toml"
};
static const char theme_rose_pine[] = {
#embed "../themes/rose-pine.toml"
};
static const char theme_terminal[] = {
#embed "../themes/terminal.toml"
};

struct theme_built_in {
    str id;
    str text;
};

#define THEME_TEXT(array) {(array), sizeof(array)}

// The built-in themes by name, lightest Catppuccin flavor first; last, the one in the terminal's
// own colors.
static const struct theme_built_in theme_built_in[TMAIL_THEME_COUNT] = {
    {STR("latte"), THEME_TEXT(theme_latte)},
    {STR("frappe"), THEME_TEXT(theme_frappe)},
    {STR("macchiato"), THEME_TEXT(theme_macchiato)},
    {STR("mocha"), THEME_TEXT(theme_mocha)},
    {STR("tokyonight"), THEME_TEXT(theme_tokyonight)},
    {STR("dracula"), THEME_TEXT(theme_dracula)},
    {STR("gruvbox"), THEME_TEXT(theme_gruvbox)},
    {STR("nord"), THEME_TEXT(theme_nord)},
    {STR("rose-pine"), THEME_TEXT(theme_rose_pine)},
    {STR("terminal"), THEME_TEXT(theme_terminal)},
};

str tmail_theme_id(size_t i) {
    return theme_built_in[i].id;
}

str tmail_theme_text(size_t i) {
    return theme_built_in[i].text;
}

void tmail_colors_drop(struct tmail_colors *c) {
    buf_drop(&c->name);
}

static int theme_hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// "#rrggbb", as u32::from_str_radix reads the six after the #: a leading + is allowed.
static bool theme_hex(str s, struct tui_color *out) {
    if (s.len != 7 || s.ptr[0] != '#') {
        return false;
    }
    size_t from = s.ptr[1] == '+' ? 2 : 1;
    uint32_t n = 0;
    for (size_t i = from; i < 7; i++) {
        int d = theme_hex_digit(s.ptr[i]);
        if (d < 0) {
            return false;
        }
        n = (n << 4) | (uint32_t)d;
    }
    *out = tui_color_from_u32(n);
    return true;
}

// A palette color: "#rrggbb", or one of the terminal's own: default (its background or text
// color, where it's used) or an ANSI color's name.
static bool theme_color(str s, struct tui_color *out) {
    static const struct {
        str name;
        enum tui_color_kind kind;
    } ansi[] = {
        {STR("default"), tui_color_reset},
        {STR("black"), tui_color_black},
        {STR("red"), tui_color_red},
        {STR("green"), tui_color_green},
        {STR("yellow"), tui_color_yellow},
        {STR("blue"), tui_color_blue},
        {STR("magenta"), tui_color_magenta},
        {STR("cyan"), tui_color_cyan},
        {STR("white"), tui_color_gray},
        {STR("bright-black"), tui_color_dark_gray},
        {STR("bright-red"), tui_color_light_red},
        {STR("bright-green"), tui_color_light_green},
        {STR("bright-yellow"), tui_color_light_yellow},
        {STR("bright-blue"), tui_color_light_blue},
        {STR("bright-magenta"), tui_color_light_magenta},
        {STR("bright-cyan"), tui_color_light_cyan},
        {STR("bright-white"), tui_color_white},
    };
    for (size_t i = 0; i < sizeof ansi / sizeof ansi[0]; i++) {
        if (str_eq(s, ansi[i].name)) {
            *out = (struct tui_color){.kind = ansi[i].kind};
            return true;
        }
    }
    return theme_hex(s, out);
}

static bool theme_get(const struct tmail_theme_file *file, str name, struct tui_color *out) {
    for (size_t i = 0; i < file->palette.len; i++) {
        if (str_eq(buf_str(&file->palette.items[i].key), name)) {
            return theme_color(buf_str(&file->palette.items[i].value), out);
        }
    }
    return false;
}

bool tmail_colors_parse(str text, struct tmail_colors *out) {
    struct tmail_theme_file file = {0};
    struct error err;
    if (decl_toml_read(&tmail_theme_file_decl, text, &file, alloc_heap(), &err) != status_ok) {
        return false;
    }
    struct tmail_colors c = {0};
    bool ok = theme_get(&file, STR("bg"), &c.bg) && theme_get(&file, STR("bg_alt"), &c.panel) &&
              theme_get(&file, STR("surface"), &c.selected) && theme_get(&file, STR("overlay"), &c.border) &&
              theme_get(&file, STR("comment"), &c.dim) && theme_get(&file, STR("subtext"), &c.subtext) &&
              theme_get(&file, STR("fg"), &c.text) && theme_get(&file, STR("red"), &c.red) &&
              theme_get(&file, STR("yellow"), &c.warning) && theme_get(&file, STR("green"), &c.ok) &&
              theme_get(&file, STR("accent"), &c.accent) && theme_get(&file, STR("orange"), &c.flagged) &&
              theme_get(&file, STR("cyan"), &c.quote) && theme_get(&file, STR("purple"), &c.quote_deeper) &&
              theme_get(&file, STR("blue"), &c.link) && theme_get(&file, STR("pink"), &c.tag);
    if (ok) {
        buf_init(&c.name, alloc_heap());
        if (file.name.some) {
            buf_put(&c.name, buf_str(&file.name.value));
        }
        *out = c;
    }
    decl_drop(&tmail_theme_file_decl, &file);
    return ok;
}

void tmail_colors_named(str id, struct tmail_colors *out) {
    size_t at = TMAIL_THEME_COUNT;
    size_t fallback = TMAIL_THEME_COUNT;
    for (size_t i = 0; i < TMAIL_THEME_COUNT; i++) {
        if (at == TMAIL_THEME_COUNT && str_eq(theme_built_in[i].id, id)) {
            at = i;
        }
        if (fallback == TMAIL_THEME_COUNT && str_eq(theme_built_in[i].id, STR(TMAIL_THEME_DEFAULT))) {
            fallback = i;
        }
    }
    if (at == TMAIL_THEME_COUNT) {
        at = fallback;
    }
    if (at == TMAIL_THEME_COUNT || !tmail_colors_parse(theme_built_in[at].text, out)) {
        fault("tuimail: the built-in theme %zu doesn't parse", at);
    }
}

bool tmail_colors_eq(const struct tmail_colors *a, const struct tmail_colors *b) {
    return str_eq(buf_str(&a->name), buf_str(&b->name)) && tui_color_eq(a->bg, b->bg) &&
           tui_color_eq(a->panel, b->panel) && tui_color_eq(a->selected, b->selected) &&
           tui_color_eq(a->border, b->border) && tui_color_eq(a->dim, b->dim) &&
           tui_color_eq(a->subtext, b->subtext) && tui_color_eq(a->text, b->text) && tui_color_eq(a->red, b->red) &&
           tui_color_eq(a->warning, b->warning) && tui_color_eq(a->ok, b->ok) &&
           tui_color_eq(a->accent, b->accent) && tui_color_eq(a->flagged, b->flagged) &&
           tui_color_eq(a->quote, b->quote) && tui_color_eq(a->quote_deeper, b->quote_deeper) &&
           tui_color_eq(a->link, b->link) && tui_color_eq(a->tag, b->tag);
}

// The built-in themes' names, read once and kept for the process's life.
static struct buf theme_names[TMAIL_THEME_COUNT];
static atomic_int theme_names_state;

str tmail_theme_name(size_t i) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&theme_names_state, &expected, 1)) {
        for (size_t k = 0; k < TMAIL_THEME_COUNT; k++) {
            buf_init(&theme_names[k], alloc_process());
            struct tmail_colors c;
            if (tmail_colors_parse(theme_built_in[k].text, &c)) {
                buf_put(&theme_names[k], buf_str(&c.name));
                tmail_colors_drop(&c);
            }
        }
        atomic_store(&theme_names_state, 2);
    }
    while (atomic_load(&theme_names_state) != 2) {
    }
    return buf_str(&theme_names[i]);
}
