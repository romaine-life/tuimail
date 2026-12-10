// notify.rs's attached_in: what the world's answer says of a client attached to tuimail's session.
#include "../src/app.h"

#include "check.h"
#include "language.h"

static bool attached_with(int32_t field, bool number, int64_t n) {
    struct lang_field_ref ref = {0};
    lang_field_ref_set_known(&ref, (enum lang_field)field);
    struct lang_value value = {0};
    if (number) {
        lang_value_set_number(&value, n);
    } else {
        lang_value_set_text(&value, STR("1"));
    }
    struct lang_field_value fv = {.field = &ref, .value = &value};
    struct lang_record record = {.values = {&fv, 1}};
    return tmail_world_attached_in(&record);
}

static void a_record_says_whether_a_client_is_attached(void) {
    CHECK(attached_with(lang_field_session_attached, true, 1));
    CHECK(attached_with(lang_field_session_attached, true, 2));
    CHECK(!attached_with(lang_field_session_attached, true, 0));
    // What can't be read counts as attached, as tuimail took it before it asked (TUI-20).
    CHECK(attached_with(lang_field_session_attached, false, 0));
    CHECK(attached_with(lang_field_session_attached_list, true, 0));
    struct lang_record none = {0};
    CHECK(tmail_world_attached_in(&none));
}

int main(void) {
    size_t before = alloc_live();
    a_record_says_whether_a_client_is_attached();
    CHECK(alloc_live() == before);
    return check_end("world_test");
}
