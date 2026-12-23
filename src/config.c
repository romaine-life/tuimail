// config.rs, ported: the data folder, and reading and writing the files tuimail keeps there.
//
// Not as the Rust (ORD-362; the variables on ORD-166):
// - No TM_DATA_DIR and no .env: the folder is platform's app data folder for tuimail.
// - make_private_dir refuses a folder others can reach instead of setting it to 0700 again
//   (platform_private_dir), and doesn't check the folders above it, the owners and links of what's
//   in it, or clear macOS's inherited ACLs: platform has no lstat, and tuimail starts no /bin/chmod.
// - read_capped checks the file by its path before opening it, not through the open file.
#include "tmail.h"

#include "platform/file.h"
#include "platform/system.h"

static void config_append_name(struct buf *out, str folder, str name) {
    platform_path_join(out, folder, name);
}

#ifndef _WIN32
// The home folder: HOME, else the account's (dirs::home_dir).
static bool config_home(struct buf *out) {
    if (platform_env(platform_env_home, out) && out->len > 0) {
        return true;
    }
    buf_clear(out);
    return platform_home(out) && out->len > 0;
}
#endif

// dirs::data_local_dir: the folder the platform keeps a program's local data in.
static bool config_data_local_dir(struct buf *out) {
#if defined(_WIN32)
    return platform_env(platform_env_localappdata, out) && out->len > 0 && platform_path_is_absolute(buf_str(out));
#else
#if !defined(__APPLE__)
    if (platform_env(platform_env_xdg_data, out) && out->len > 0 && platform_path_is_absolute(buf_str(out))) {
        return true;
    }
    buf_clear(out);
#endif
    struct buf home;
    buf_init(&home, out->a);
    bool found = config_home(&home);
    if (found) {
#if defined(__APPLE__)
        config_append_name(out, buf_str(&home), STR("Library/Application Support"));
#else
        config_append_name(out, buf_str(&home), STR(".local/share"));
#endif
    }
    buf_drop(&home);
    return found;
#endif
}

STATUS enum status tmail_data_dir(struct buf *out, struct error *err) {
    struct buf base;
    buf_init(&base, out->a);
    if (!config_data_local_dir(&base)) {
        buf_drop(&base);
        error_set(err, "no home directory found");
        return status_failed;
    }
    config_append_name(out, buf_str(&base), STR("tuimail"));
    buf_drop(&base);
    return status_ok;
}

STATUS enum status tmail_make_private_dir(str dir, struct buf *out, struct error *err) {
    struct buf shown;
    buf_init(&shown, out->a);
    tmail_shown(dir, &shown);
    enum status result = status_failed;
    struct error cause;
#ifdef _WIN32
    if (platform_dir_create_all(dir, &cause) != status_ok) {
        error_set(err, "cannot create %.*s: %s", (int)shown.len, shown.ptr, cause.text);
        goto done;
    }
    buf_put(out, dir);
    result = status_ok;
#else
    str parent = platform_path_parent(dir);
    str name = platform_path_file_name(dir);
    if (parent.len == 0 || name.len == 0) {
        error_set(err, "%.*s isn't a folder tuimail can use", (int)shown.len, shown.ptr);
        goto done;
    }
    if (platform_dir_create_all(parent, &cause) != status_ok) {
        error_set(err, "cannot create %.*s: %s", (int)shown.len, shown.ptr, cause.text);
        goto done;
    }
    struct buf real;
    buf_init(&real, out->a);
    if (platform_canonicalize(parent, &real, &cause) != status_ok) {
        error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
        buf_drop(&real);
        goto done;
    }
    struct buf made;
    buf_init(&made, out->a);
    config_append_name(&made, buf_str(&real), name);
    buf_drop(&real);
    if (platform_private_dir(buf_str(&made), &cause) != status_ok) {
        error_set(err, "%.*s isn't a folder of yours, so it's no place for your data: %s", (int)shown.len, shown.ptr,
                  cause.text);
        buf_drop(&made);
        goto done;
    }
    buf_put(out, buf_str(&made));
    buf_drop(&made);
    result = status_ok;
#endif
done:
    buf_drop(&shown);
    return result;
}

STATUS enum status tmail_config_load(struct buf *data_dir, struct error *err) {
    struct buf dir;
    buf_init(&dir, data_dir->a);
    enum status result = tmail_data_dir(&dir, err);
    if (result == status_ok) {
        result = tmail_make_private_dir(buf_str(&dir), data_dir, err);
    }
    buf_drop(&dir);
    return result;
}

STATUS enum status tmail_read_capped(str path, uint64_t cap, struct buf *out, bool *missing, struct error *err) {
    *missing = false;
    if (!platform_file_exists(path)) {
        *missing = true;
        error_set(err, "No such file or directory");
        return status_failed;
    }
    uint64_t size = 0;
    if (!platform_is_file(path) || platform_file_size(path, &size, err) != status_ok || size > cap) {
        error_set(err, "not a plain file under %llu KB", (unsigned long long)(cap >> 10));
        return status_failed;
    }
    struct platform_file file;
    if (platform_file_open(path, platform_open_read, &file, err) != status_ok) {
        return status_failed;
    }
    size_t start = out->len;
    enum status result = status_ok;
    char chunk[16384];
    for (;;) {
        size_t got = 0;
        if (platform_file_read_some(file, chunk, sizeof chunk, &got, err) != status_ok) {
            result = status_failed;
            break;
        }
        if (got == 0) {
            break;
        }
        if ((uint64_t)(out->len - start) + got > cap) {
            error_set(err, "not a plain file under %llu KB", (unsigned long long)(cap >> 10));
            result = status_failed;
            break;
        }
        buf_put(out, (str){chunk, got});
    }
    platform_file_close(&file);
    if (result != status_ok) {
        out->len = start;
    }
    return result;
}

bool tmail_on_another_machine(str path) {
    return path.len >= 2 && (path.ptr[0] == '/' || path.ptr[0] == '\\') && (path.ptr[1] == '/' || path.ptr[1] == '\\');
}

bool tmail_maybe_remote(str path) {
#ifdef _WIN32
    if (path.len >= 1 && (path.ptr[0] == '/' || path.ptr[0] == '\\')) {
        return true;
    }
#endif
    return tmail_on_another_machine(path);
}

void tmail_shown(str path, struct buf *out) {
    tmail_clean(path, out);
}
