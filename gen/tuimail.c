// tuimail's database (backend plan 5.7): its records and the named calls every PC asks it by, read by the language's
// database generator (lang_gen_database) into out/gen/.../tuimail/: types.h both halves know, calls.h the screen's
// (src/store.c), records.h the backend's (src/backend.c).
#include "language/generate.h"

static const unsigned char records_proto[] = {
#embed "tuimail/records.proto"
};
static const unsigned char calls_proto[] = {
#embed "tuimail/calls.proto"
};

int main(int argc, char **argv) {
    static const struct lang_gen_source files[] = {{"records.proto", records_proto, sizeof records_proto},
                                                   {"calls.proto", calls_proto, sizeof calls_proto}};
    return lang_gen_database(argc, argv, files, 2, "tuimail", "tmail_rec_", "tuimail");
}
