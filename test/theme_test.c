// theme.rs's and icons.rs's tests carried over. The Rust's icon test that Ghostty gets Nerd Font
// icons inside a multiplexer read the terminal's variables, which the C doesn't (ORD-166): auto is
// plain.
#include "../src/tmail.h"

#include "check.h"

static void every_built_in_theme_has_the_whole_palette(void) {
    for (size_t i = 0; i < TMAIL_THEME_COUNT; i++) {
        struct tmail_colors c;
        bool ok = tmail_colors_parse(tmail_theme_text(i), &c);
        CHECK(ok);
        if (ok) {
            tmail_colors_drop(&c);
        }
        CHECK(tmail_theme_name(i).len > 0);
    }
    struct tmail_colors nope;
    struct tmail_colors fallback;
    tmail_colors_named(STR("nope"), &nope);
    tmail_colors_named(STR(TMAIL_THEME_DEFAULT), &fallback);
    CHECK(tmail_colors_eq(&nope, &fallback));
    CHECK(str_eq(buf_str(&fallback.name), STR("Terminal")));
    CHECK(tui_color_eq(fallback.bg, TUI_COLOR(reset)));
    CHECK(tui_color_eq(fallback.selected, TUI_COLOR(blue)));
    CHECK(tui_color_eq(fallback.subtext, TUI_COLOR(gray)));
    CHECK(tui_color_eq(fallback.accent, TUI_COLOR(light_cyan)));
    tmail_colors_drop(&nope);
    tmail_colors_drop(&fallback);
    struct tmail_colors mocha;
    tmail_colors_named(STR("mocha"), &mocha);
    CHECK(mocha.bg.kind == tui_color_rgb);
    tmail_colors_drop(&mocha);
    struct tmail_colors partial;
    CHECK(!tmail_colors_parse(STR("name = \"x\"\n[palette]\nbg = \"#000000\"\n"), &partial));
    CHECK(!tmail_colors_parse(STR("not toml ["), &partial));
}

static void a_ghostty_less_terminal_gets_plain_icons_unless_asked(void) {
    enum tmail_icon_mode mode = tmail_icon_mode_auto;
    CHECK(tmail_icon_mode_parse(STR("Plain"), &mode) && mode == tmail_icon_mode_plain);
    CHECK(tmail_icon_mode_parse(STR(" nerd "), &mode) && mode == tmail_icon_mode_nerd);
    CHECK(tmail_icon_mode_parse(STR("AUTO"), &mode) && mode == tmail_icon_mode_auto);
    CHECK(!tmail_icon_mode_parse(STR("fancy"), &mode));
    CHECK(str_eq(tmail_icons_pick(tmail_icon_mode_auto).inbox, tmail_icons_plain.inbox));
    CHECK(str_eq(tmail_icons_pick(tmail_icon_mode_nerd).inbox, tmail_icons_nerd.inbox));
    CHECK(str_eq(tmail_icons_pick(tmail_icon_mode_plain).inbox, tmail_icons_plain.inbox));
}

static void each_icon_takes_one_column(const struct tmail_icons *icons) {
    const str all[] = {icons->logo,    icons->account, icons->inbox,   icons->sent,       icons->drafts,
                       icons->trash,   icons->junk,    icons->archive, icons->all,        icons->folder,
                       icons->flagged, icons->unread,  icons->replied, icons->attachment, icons->search,
                       icons->loading, icons->offline, icons->compose};
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        CHECK(tui_str_width(all[i]) == 1);
    }
}

static void every_icon_takes_one_column(void) {
    each_icon_takes_one_column(&tmail_icons_nerd);
    each_icon_takes_one_column(&tmail_icons_plain);
}

int main(void) {
    // tmail_theme_name keeps the names for the process's life (alloc_process): read them first.
    (void)tmail_theme_name(0);
    size_t before = alloc_live();
    every_built_in_theme_has_the_whole_palette();
    a_ghostty_less_terminal_gets_plain_icons_unless_asked();
    every_icon_takes_one_column();
    CHECK(alloc_live() == before);
    return check_end("theme_test");
}
