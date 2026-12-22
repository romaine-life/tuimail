// tuimail's records on the house's log, from before their database (gen/tuimail_old/records.proto): read by the
// language's records generator into out/gen/.../tuimail_old/, as the app tuimail, for src/brought.c to bring in.
#include "language/generate.h"

static const unsigned char records_proto[] = {
#embed "tuimail_old/records.proto"
};

int main(int argc, char **argv) {
    static const struct lang_gen_source files[] = {{"records.proto", records_proto, sizeof records_proto}};
    return lang_gen_records(argc, argv, files, 1, "tuimail", "tmail_old_", "tuimail");
}
