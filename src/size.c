// house: counter
// Sizes from outside added and taken away with the overflow checked: what the counter files use
// for lengths and places in text, which never pass a string's length.
#include "tmail.h"

#include <stdckdint.h>

size_t tmail_size_add(size_t a, size_t b) {
    size_t r = 0;
    if (ckd_add(&r, a, b)) {
        fault("tuimail: a size overflows");
    }
    return r;
}

size_t tmail_size_sub(size_t a, size_t b) {
    size_t r = 0;
    if (ckd_sub(&r, a, b)) {
        fault("tuimail: a size underflows");
    }
    return r;
}
