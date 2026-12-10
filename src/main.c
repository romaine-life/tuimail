// tuimail as its own program, for this repo's builds; in the world it is the tuimail role
// (tmail_main).
#include "app.h"

#include "tui_event.h"

int main(int argc, char **argv) {
    size_t count = argc > 1 ? (size_t)argc - 1 : 0;
    str *args = ALLOC(alloc_heap(), str, count > 0 ? count : 1);
    for (size_t i = 0; i < count; i++) {
        args[i] = str_from(argv[i + 1]);
    }
    int code = tmail_main(args, count);
    tmail_log_close();
    tui_event_close();
    ALLOC_DROP(alloc_heap(), args, count > 0 ? count : 1);
    return code;
}
