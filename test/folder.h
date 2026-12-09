// A folder of a test's own under the temporary folder, as the Rust's tests made one with
// std::env::temp_dir and the process id; a random part keeps two runs apart.
#ifndef TMAIL_TEST_FOLDER_H
#define TMAIL_TEST_FOLDER_H

#include <stdio.h>

#include "platform.h"

#include "check.h"

// dir is made: the temporary folder's tuimail-<name>-<pid>-<random>.
static inline void test_folder(struct buf *dir, const char *name) {
    struct buf temp;
    buf_init(&temp, alloc_heap());
    platform_temp_dir(&temp);
    char leaf[96];
    uint64_t r = 0;
    struct error err;
    CHECK(platform_random(&r, sizeof r, &err) == status_ok);
    int len = snprintf(leaf, sizeof leaf, "tuimail-%s-%u-%llx", name, platform_process_id(), (unsigned long long)r);
    platform_path_join(dir, buf_str(&temp), (str){leaf, (size_t)len});
    buf_drop(&temp);
    CHECK(platform_dir_create_all(buf_str(dir), &err) == status_ok);
}

// name in dir, into out (emptied first).
static inline void test_path(struct buf *out, str dir, const char *name) {
    buf_clear(out);
    platform_path_join(out, dir, str_from(name));
}

static inline void test_write(str path, const char *text) {
    struct error err;
    CHECK(platform_file_write(path, str_from(text), &err) == status_ok);
}

static inline void test_remove_folder(str dir) {
    struct error err;
    CHECK(platform_dir_remove_all(dir, &err) == status_ok);
}

static inline bool test_has(str hay, const char *needle) {
    return str_find(hay, str_from(needle)) < hay.len;
}

#endif
