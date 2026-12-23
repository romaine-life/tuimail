// settings.rs, ported: the settings, as the app reads them. They are declared in tuimail's save
// (gen/save/save.proto's Settings) with their defaults beside them, and a setting changed on the
// settings tab is kept in the save (src/saved.c: tmail_settings_init, tmail_saved_set_*); there is no
// settings.toml (kb config-is-ix-source-not-config-repos).
//
// Not as the Rust (ORD-362, ORD-166): TM_ICONS is gone, so the icons are the setting's alone; editor
// is gone with Ctrl-e's outside editor; and the Downloads folder is the home folder's Downloads when
// there is one (dirs::download_dir asked the OS: the known folder on Windows, XDG's user folders on
// Linux).
#include "tmail.h"

#include "platform/file.h"
#include "platform/system.h"

DECL_DESCRIBE_CHOICE(tmail_notifications, TMAIL_NOTIFICATIONS);
DECL_DESCRIBE(tmail_settings, TMAIL_SETTINGS);

bool tmail_settings_eq(const struct tmail_settings *x, const struct tmail_settings *y) {
    struct buf one;
    struct buf two;
    buf_init(&one, alloc_heap());
    buf_init(&two, alloc_heap());
    decl_json_write(&tmail_settings_decl, x, decl_json_compact, &one);
    decl_json_write(&tmail_settings_decl, y, decl_json_compact, &two);
    bool same = str_eq(buf_str(&one), buf_str(&two));
    buf_drop(&one);
    buf_drop(&two);
    return same;
}

uint64_t tmail_settings_check_every(const struct tmail_settings *s) {
    uint32_t minutes = s->check_minutes < 1 ? 1 : s->check_minutes > 24 * 60 ? 24 * 60 : s->check_minutes;
    return (uint64_t)minutes * 60;
}

uint32_t tmail_settings_fetch_count(const struct tmail_settings *s) {
    return s->fetch_count < 20 ? 20 : s->fetch_count > 5000 ? 5000 : s->fetch_count;
}

size_t tmail_settings_agent_changes_per_hour(const struct tmail_settings *s) {
    size_t n = s->agent_changes_per_hour;
    return n < 1 ? 1 : n > 100000 ? 100000 : n;
}

uint16_t tmail_settings_sidebar_width(const struct tmail_settings *s) {
    return s->sidebar_width < 16 ? 16 : s->sidebar_width > 50 ? 50 : s->sidebar_width;
}

bool tmail_settings_downloads(const struct tmail_settings *s, struct buf *out) {
    if (s->downloads.some && platform_path_is_absolute(buf_str(&s->downloads.value))) {
        buf_put(out, buf_str(&s->downloads.value));
        return true;
    }
    struct buf home;
    buf_init(&home, out->a);
    if (!platform_home(&home) || home.len == 0) {
        buf_drop(&home);
        return false;
    }
    struct buf downloads;
    buf_init(&downloads, out->a);
    platform_path_join(&downloads, buf_str(&home), STR("Downloads"));
    buf_put(out, platform_is_dir(buf_str(&downloads)) ? buf_str(&downloads) : buf_str(&home));
    buf_drop(&downloads);
    buf_drop(&home);
    return true;
}
