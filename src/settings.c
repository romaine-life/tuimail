// settings.rs, ported: settings.toml in the data folder.
//
// Not as the Rust (ORD-362, ORD-166): TM_ICONS is gone, so the icons are the file's alone; editor
// is read and kept but nothing opens it; and the Downloads folder is the home folder's Downloads
// when there is one (dirs::download_dir asked the OS: the known folder on Windows, XDG's user
// folders on Linux).
#include "tmail.h"

#include "platform.h"

DECL_DESCRIBE_CHOICE(tmail_notifications, TMAIL_NOTIFICATIONS);

static void settings_defaults(void *value, struct allocator *a) {
    struct tmail_settings *s = value;
    buf_init(&s->theme, a);
    buf_put(&s->theme, STR(TMAIL_THEME_DEFAULT));
    s->icons = tmail_icon_mode_auto;
    s->notifications = tmail_notifications_auto;
    s->preview = true;
    s->prefer_plain = false;
    s->mark_read = true;
    s->threads = true;
    s->confirm_delete = false;
    s->confirm_send = true;
    s->check_minutes = 5;
    s->fetch_count = 300;
    s->sidebar_width = 28;
    s->agents = false;
    s->confirm_agents = true;
    s->agent_changes_per_hour = TMAIL_CHANGES_PER_HOUR;
}

DECL_DESCRIBE(tmail_settings, TMAIL_SETTINGS, .defaulted = true, .defaults = settings_defaults);

void tmail_settings_init(struct tmail_settings *out, struct allocator *a) {
    *out = (struct tmail_settings){0};
    settings_defaults(out, a);
}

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

// The settings tuimail reads: every field's key.
static bool settings_known(str key) {
    size_t count = 0;
    const struct decl_field *fields = tmail_settings_decl.fields(&count);
    for (size_t i = 0; i < count; i++) {
        if (str_eq(fields[i].key, key)) {
            return true;
        }
    }
    return false;
}

STATUS enum status tmail_settings_load_checked(str path, struct tmail_settings *out, struct tmail_bufs *unknown,
                                               struct allocator *a, struct error *err) {
    *unknown = (struct tmail_bufs){0};
    *out = (struct tmail_settings){0};
    struct buf shown;
    buf_init(&shown, a);
    tmail_shown(path, &shown);
    struct buf text;
    buf_init(&text, a);
    bool missing = false;
    struct error cause;
    enum status result = status_ok;
    struct decl_toml_value table = {0};
    if (tmail_read_small(path, &text, &missing, &cause) != status_ok) {
        if (missing) {
            tmail_settings_init(out, a);
        } else {
            *out = (struct tmail_settings){0};
            error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
            result = status_failed;
        }
    } else if (decl_toml_parse(buf_str(&text), &table, a, &cause) != status_ok ||
               decl_toml_read(&tmail_settings_decl, buf_str(&text), out, a, &cause) != status_ok) {
        error_set(err, "%.*s is invalid: %s", (int)shown.len, shown.ptr, cause.text);
        result = status_failed;
    } else {
        for (size_t i = 0; i < table.keys.len; i++) {
            str key = buf_str(&table.keys.items[i]);
            if (!settings_known(key)) {
                struct buf line;
                buf_init(&line, a);
                tmail_one_line(key, 40, &line);
                tmail_bufs_push(unknown, buf_str(&line), a);
                buf_drop(&line);
            }
        }
    }
    decl_toml_value_drop(&table);
    buf_drop(&text);
    buf_drop(&shown);
    return result;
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

STATUS enum status tmail_settings_save_one(str path, str key, struct decl_toml_value *value,
                                           struct tmail_settings *out, struct allocator *a, struct error *err) {
    *out = (struct tmail_settings){0};
    struct buf shown;
    buf_init(&shown, a);
    tmail_shown(path, &shown);
    struct buf text;
    buf_init(&text, a);
    bool missing = false;
    struct error cause;
    enum status result = status_ok;
    struct decl_toml_value table = {0};
    if (tmail_read_small(path, &text, &missing, &cause) != status_ok) {
        if (missing) {
            table.kind = decl_toml_table;
            buf_init(&table.text, a);
        } else {
            error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
            result = status_failed;
        }
    } else if (decl_toml_parse(buf_str(&text), &table, a, &cause) != status_ok) {
        error_set(err, "%.*s is invalid, so it wasn't changed: %s", (int)shown.len, shown.ptr, cause.text);
        result = status_failed;
    }
    if (result == status_ok) {
        decl_toml_set(&table, key, value);
        buf_clear(&text);
        decl_toml_write_value(&table, &text);
        if (decl_toml_read(&tmail_settings_decl, buf_str(&text), out, a, err) != status_ok) {
            result = status_failed;
        } else if (tmail_write_private(path, buf_str(&text), &cause) != status_ok) {
            error_set(err, "cannot write %.*s: %s", (int)shown.len, shown.ptr, cause.text);
            decl_drop(&tmail_settings_decl, out);
            result = status_failed;
        }
    }
    decl_toml_value_drop(value);
    decl_toml_value_drop(&table);
    buf_drop(&text);
    buf_drop(&shown);
    return result;
}

void tmail_settings_path(str data_dir, struct buf *out) {
    platform_path_join(out, data_dir, STR("settings.toml"));
}
