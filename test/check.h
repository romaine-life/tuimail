// The tests' one check: a failed CHECK prints where and why, and the test program exits 1.
#ifndef TMAIL_TEST_CHECK_H
#define TMAIL_TEST_CHECK_H

#include <stdio.h>

static int check_failures;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #condition);                             \
            check_failures++;                                                                                          \
        }                                                                                                              \
    } while (0)

static int check_end(const char *name) {
    if (check_failures > 0) {
        fprintf(stderr, "%s: %d check%s failed\n", name, check_failures, check_failures == 1 ? "" : "s");
        return 1;
    }
    printf("%s: passed\n", name);
    return 0;
}

#endif
