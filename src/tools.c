// Files saved from mail and opened (tools.rs's save_new, mark_downloaded and safe_to_open).
//
// Not as the Rust (ORD-362): the editor (tools::editor, edit, private_temp_dir) isn't ported, with
// Ctrl-e; on_path and absolute_path_entries aren't needed, since links and files open through
// ix/platform's platform_open_outside.
#include "tmail.h"

#include "platform/file.h"

// File types opened without asking: pictures, sound, video, PDF and plain text, which their apps
// show without running anything in them. Office files (macros, linked content), spreadsheets' CSV
// (formulas), archives (what's inside), calendars and contacts (they're imported) ask first.
static const char *const tools_safe[] = {
    "jpg", "jpeg", "png", "gif", "webp", "heic", "heif", "avif", "bmp", "tif", "tiff", "mp4", "m4v",
    "mov", "mkv", "webm", "mp3", "m4a", "aac",  "ogg",  "opus", "wav", "flac", "pdf", "txt",
};

// The name's extension, after its last dot ("" when it has none, or the dot starts the name, as
// Path::extension).
static str tools_extension(str name) {
    str file = platform_path_file_name(name);
    size_t dot = file.len;
    for (size_t k = file.len; k > 0; k--) {
        if (file.ptr[k - 1] == '.') {
            dot = k - 1;
            break;
        }
    }
    if (dot == file.len || dot == 0) {
        return STR("");
    }
    return str_slice(file, dot + 1, file.len - dot - 1);
}

bool tmail_safe_to_open(str name) {
    str ext = tools_extension(name);
    if (ext.len == 0) {
        return false;
    }
    for (size_t k = 0; k < sizeof tools_safe / sizeof tools_safe[0]; k++) {
        str safe = str_from(tools_safe[k]);
        if (safe.len != ext.len) {
            continue;
        }
        bool same = true;
        for (size_t c = 0; c < ext.len && same; c++) {
            char x = ext.ptr[c];
            x = x >= 'A' && x <= 'Z' ? (char)(x - 'A' + 'a') : x;
            same = x == safe.ptr[c];
        }
        if (same) {
            return true;
        }
    }
    return false;
}

void tmail_mark_downloaded(str path) {
#ifdef _WIN32
    // The Mark of the Web, as browsers write it: SmartScreen and Office's Protected View apply.
    struct buf stream;
    buf_init(&stream, alloc_heap());
    buf_put(&stream, path);
    buf_put(&stream, STR(":Zone.Identifier"));
    struct error e;
    (void)platform_file_write(buf_str(&stream), STR("[ZoneTransfer]\r\nZoneId=3\r\n"), &e);
    buf_drop(&stream);
#else
    // macOS's quarantine attribute was xattr's; there's no Mac build (ORD-362).
    (void)path;
#endif
}

enum status tmail_save_new(str dir, str name, str bytes, struct buf *saved, struct error *err) {
    if (!platform_path_is_absolute(dir) || tmail_maybe_remote(dir)) {
        struct buf shown;
        buf_init(&shown, alloc_heap());
        tmail_shown(dir, &shown);
        error_set(err, "%.*s isn't a folder on this computer", (int)shown.len, shown.ptr);
        buf_drop(&shown);
        return status_failed;
    }
    struct error made;
    if (platform_dir_create_all(dir, &made) != status_ok) {
        struct buf shown;
        buf_init(&shown, alloc_heap());
        tmail_shown(dir, &shown);
        error_set(err, "cannot create %.*s", (int)shown.len, shown.ptr);
        buf_drop(&shown);
        return status_failed;
    }
    // "x (1).pdf": the number before the last dot, unless the dot starts the name.
    size_t dot = name.len;
    for (size_t k = name.len; k > 0; k--) {
        if (name.ptr[k - 1] == '.') {
            dot = k - 1;
            break;
        }
    }
    if (dot == 0) {
        dot = name.len;
    }
    str stem = str_slice(name, 0, dot);
    str ext = str_slice(name, dot, name.len - dot);
    struct buf file;
    struct buf candidate;
    buf_init(&file, alloc_heap());
    buf_init(&candidate, alloc_heap());
    enum status s = status_failed;
    bool done = false;
    for (unsigned n = 0; n < 1000 && !done; n++) {
        buf_clear(&file);
        if (n == 0) {
            buf_put(&file, name);
        } else {
            buf_format(&file, "%.*s (%u)%.*s", (int)stem.len, stem.ptr, n, (int)ext.len, ext.ptr);
        }
        buf_clear(&candidate);
        platform_path_join(&candidate, dir, buf_str(&file));
        str path = buf_str(&candidate);
        if (platform_file_exists(path)) {
            continue; // never over a file
        }
        struct platform_file f = {.handle = -1};
        struct error e;
        // Made here or not at all, readable only by you.
        bool opened = platform_file_open(path, platform_open_private, &f, &e) == status_ok;
        if (!opened || platform_file_write_all(f, bytes, &e) != status_ok) {
            if (opened) {
                platform_file_close(&f);
            }
            struct buf shown;
            buf_init(&shown, alloc_heap());
            tmail_shown(path, &shown);
            error_set(err, "cannot write %.*s", (int)shown.len, shown.ptr);
            buf_drop(&shown);
            done = true;
            break;
        }
        platform_file_close(&f);
        tmail_mark_downloaded(path);
        buf_put(saved, path);
        s = status_ok;
        done = true;
    }
    if (!done) {
        error_set(err, "too many files called %.*s already", (int)name.len, name.ptr);
    }
    buf_drop(&candidate);
    buf_drop(&file);
    return s;
}
