// The ? popup (app.rs's on_help_key, change_setting and save_setting): every key, and the settings,
// changed and saved at once. ? opens it on the keys, O on the settings; ui.c draws it.
#include "app.h"

#include "platform/file.h"

// How far Ctrl-d and Ctrl-u move it (PgDn and PgUp twice that).
enum : size_t { HELP_PAGE = 5 };

static bool help_char(struct tui_key_event key, uint32_t ch) {
    return key.code.key == tui_key_char && key.code.ch == ch;
}

void tmail_app_open_help(struct tmail_app *app, enum tmail_help_tab tab) {
    app->help = (struct tmail_help){.tab = tab};
    app->has_help = true;
}

void tmail_app_on_help_key(struct tmail_app *app, struct tui_key_event key) {
    struct tmail_help *menu = &app->help;
    bool ctrl = (key.modifiers & TUI_KEY_CONTROL) != 0;
    enum tui_key code = key.code.key;
    if (code == tui_key_tab || code == tui_key_back_tab || code == tui_key_left || code == tui_key_right ||
        help_char(key, 'h') || help_char(key, 'l')) {
        menu->tab = menu->tab == tmail_help_keys ? tmail_help_settings : tmail_help_keys;
        return;
    }
    if ((code == tui_key_enter || help_char(key, ' ')) && menu->tab == tmail_help_settings) {
        tmail_app_change_setting(app, menu->selected);
        return;
    }
    if (code == tui_key_esc || help_char(key, 'q') || help_char(key, '?') || help_char(key, 'O')) {
        app->has_help = false;
        return;
    }
    // How far it moves: up is less; SIZE_MAX the end, and to the top is from 0.
    bool up = false;
    size_t by = 0;
    if (help_char(key, 'j') || code == tui_key_down) {
        by = 1;
    } else if (help_char(key, 'k') || code == tui_key_up) {
        up = true;
        by = 1;
    } else if (ctrl && help_char(key, 'd')) {
        by = HELP_PAGE;
    } else if (ctrl && help_char(key, 'u')) {
        up = true;
        by = HELP_PAGE;
    } else if (code == tui_key_page_down) {
        by = 2 * HELP_PAGE;
    } else if (code == tui_key_page_up) {
        up = true;
        by = 2 * HELP_PAGE;
    } else if (help_char(key, 'g') || code == tui_key_home) {
        up = true;
        by = SIZE_MAX;
    } else if (help_char(key, 'G') || code == tui_key_end) {
        by = SIZE_MAX;
    } else {
        return;
    }
    size_t *at = menu->tab == tmail_help_keys ? &menu->scroll : &menu->selected;
    if (up) {
        *at = *at > by ? *at - by : 0;
    } else {
        *at = *at > SIZE_MAX - by ? SIZE_MAX : *at + by;
    }
    if (menu->tab == tmail_help_settings && menu->selected > TMAIL_HELP_LAST) {
        menu->selected = TMAIL_HELP_LAST;
    }
}

// Turns the bool setting at field (the app's) over, and keeps it in the save (tmail_saved_set_bool).
static void flip(struct tmail_app *app, str key, bool *field) {
    *field = !*field;
    tmail_saved_set_bool(app, key, *field);
}

// Sets the text setting at field (the app's) to text, and keeps it in the save.
static void set_text(struct tmail_app *app, str key, struct buf *field, str text) {
    buf_drop(field);
    buf_init(field, app->a);
    buf_put(field, text);
    tmail_saved_set_text(app, key, text);
}

void tmail_app_change_setting(struct tmail_app *app, size_t row) {
    struct tmail_settings *s = &app->settings;
    switch (row) {
    case TMAIL_HELP_PREVIEW:
        flip(app, STR("preview"), &s->preview);
        break;
    case TMAIL_HELP_PREFER_PLAIN:
        flip(app, STR("prefer_plain"), &s->prefer_plain);
        if (app->reader != nullptr) {
            app->reader->has_plain = false;
        }
        tmail_app_render(app);
        break;
    case TMAIL_HELP_MARK_READ:
        flip(app, STR("mark_read"), &s->mark_read);
        break;
    case TMAIL_HELP_THREADS:
        flip(app, STR("threads"), &s->threads);
        tmail_app_reload(app);
        break;
    case TMAIL_HELP_CONFIRM_DELETE:
        flip(app, STR("confirm_delete"), &s->confirm_delete);
        break;
    case TMAIL_HELP_CONFIRM_SEND:
        flip(app, STR("confirm_send"), &s->confirm_send);
        break;
    case TMAIL_HELP_AGENTS:
        flip(app, STR("agents"), &s->agents);
        tmail_app_listen_for_agents(app);
        break;
    case TMAIL_HELP_CONFIRM_AGENTS:
        flip(app, STR("confirm_agents"), &s->confirm_agents);
        break;
    case TMAIL_HELP_NOTIFICATIONS: {
        bool on = s->notifications != tmail_notifications_off;
        s->notifications = on ? tmail_notifications_off : tmail_notifications_auto;
        tmail_saved_set_notifications(app, s->notifications);
        // The terminal's code, found again as at the start.
        if (app->notify_code != nullptr) {
            struct buf term;
            buf_init(&term, app->a);
            (void)platform_env(platform_env_term, &term);
            *app->notify_code = tmail_notify_code(app->settings.notifications, buf_str(&term));
            buf_drop(&term);
        }
        break;
    }
    default:
        if (row >= TMAIL_HELP_THEMES && row - TMAIL_HELP_THEMES < TMAIL_THEME_COUNT) {
            str id = tmail_theme_id(row - TMAIL_HELP_THEMES);
            set_text(app, STR("theme"), &s->theme, id);
            tmail_colors_drop(&app->colors);
            tmail_colors_named(id, &app->colors);
        }
        break;
    }
}
