// An eighth of each hostile message (hostile.h), in every build.
#define HOSTILE_SHARE 8
#include "hostile.h"

int main(void) {
    alloc_heap_set_default(&counted);
    messages();
    cut_name();
    name_and_comment();
    line_fills_room();
    alloc_heap_set_default(nullptr);
    return check_end("hostile_test");
}
