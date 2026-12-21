// Every hostile message whole, and the search answered with no end (hostile.h), at night: what reading each costs.
#define HOSTILE_SHARE 1
#include "hostile.h"

int main(void) {
    alloc_heap_set_default(&counted);
    messages();
    endless_answer();
    cut_name();
    name_and_comment();
    line_fills_room();
    alloc_heap_set_default(nullptr);
    return check_end("hostile_full_test");
}
