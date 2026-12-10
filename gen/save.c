// tuimail's save, generated as every app's is (kb c-world-app-save-in-the-language): its
// declaration embedded and read by the language's generator as a function (ix/language's
// lang_gen_save), into out/gen/save/save/. ix/save's handle kind (save/handle.proto) comes first,
// as its listeners are ones.
#include "language/generate.h"
#include "save/handle_proto.h"

static const unsigned char save_proto[] = {
#embed "save/save.proto"
};

int main(int argc, char **argv) {
    static const struct lang_gen_source files[] = {SAVE_HANDLE_PROTO, {"save.proto", save_proto, sizeof save_proto}};
    return lang_gen_save(argc, argv, files, 2, "tuimail", "tmail_saved_");
}
