// composer.rs's tests carried over: fields written in turn with addresses completed, a reply
// starting in the text, pastes, and files dropped from the Files row.
#include "../src/app.h"

#include "check.h"
#include "decl.h"

static struct tui_key_event key(enum tui_key k) {
    return (struct tui_key_event){.code = {.key = k}, .kind = tui_key_press};
}

static struct tui_key_event ch(uint32_t c) {
    return (struct tui_key_event){.code = {.key = tui_key_char, .ch = c}, .kind = tui_key_press};
}

static struct tui_key_event ctrl(uint32_t c) {
    struct tui_key_event k = ch(c);
    k.modifiers = TUI_KEY_CONTROL;
    return k;
}

static void typed(struct tmail_composer *c, const char *text, struct tmail_store *store) {
    for (size_t i = 0; text[i] != 0; i++) {
        (void)tmail_composer_on_key(c, ch((unsigned char)text[i]), store);
    }
}

static bool value_is(const struct tui_textarea *t, const char *want) {
    struct buf got;
    buf_init(&got, alloc_heap());
    tui_textarea_text(t, &got, STR("\n"));
    bool same = str_eq(buf_str(&got), str_from(want));
    if (!same) {
        fprintf(stderr, "got \"%.*s\", want \"%s\"\n", (int)got.len, got.ptr, want);
    }
    buf_drop(&got);
    return same;
}

static bool is(const struct buf *got, const char *want) {
    bool same = str_eq(buf_str(got), str_from(want));
    if (!same) {
        fprintf(stderr, "got \"%.*s\", want \"%s\"\n", (int)got->len, got->ptr, want);
    }
    return same;
}

static void fields_are_written_in_turn_and_addresses_completed(void) {
    struct tmail_store store;
    tmail_store_in_memory(&store);
    struct tmail_addr alice;
    buf_init(&alice.name, alloc_heap());
    buf_init(&alice.addr, alloc_heap());
    buf_put(&alice.name, STR("Alice Rivera"));
    buf_put(&alice.addr, STR("alice@example.com"));
    struct tmail_err err;
    CHECK(tmail_store_remember(&store, &alice, 1, true, 1, &err) == status_ok);
    buf_drop(&alice.name);
    buf_drop(&alice.addr);

    struct tmail_draft empty;
    tmail_draft_init(&empty, alloc_heap());
    struct tmail_composer c;
    tmail_composer_init(&c, 0, tmail_compose_new, &empty, alloc_heap());
    tmail_draft_drop(&empty);
    CHECK(c.field == tmail_field_to);
    CHECK(!tmail_composer_changed(&c));
    typed(&c, "ali", &store);
    CHECK(c.suggestions.len == 1);
    (void)tmail_composer_on_key(&c, key(tui_key_tab), &store);
    CHECK(value_is(&c.to, "Alice Rivera <alice@example.com>, "));
    CHECK(c.field == tmail_field_to); // Tab took the suggestion
    (void)tmail_composer_on_key(&c, key(tui_key_enter), &store);
    CHECK(c.field == tmail_field_cc);
    (void)tmail_composer_on_key(&c, key(tui_key_tab), &store);
    (void)tmail_composer_on_key(&c, key(tui_key_tab), &store);
    CHECK(c.field == tmail_field_subject);
    typed(&c, "Lunch", &store);
    (void)tmail_composer_on_key(&c, key(tui_key_enter), &store);
    CHECK(c.field == tmail_field_body);
    typed(&c, "Hi", &store);
    (void)tmail_composer_on_key(&c, key(tui_key_enter), &store);
    typed(&c, "noon?", &store);
    struct tmail_draft draft;
    tmail_composer_draft(&c, &draft);
    CHECK(is(&draft.subject, "Lunch"));
    CHECK(is(&draft.body, "Hi\nnoon?"));
    tmail_draft_drop(&draft);
    CHECK(tmail_composer_changed(&c));
    CHECK(tmail_composer_on_key(&c, ctrl('s'), &store) == tmail_composer_send);
    CHECK(tmail_composer_on_key(&c, key(tui_key_esc), &store) == tmail_composer_close);
    tmail_composer_drop(&c);
    tmail_store_close(&store);
}

static void a_reply_starts_in_the_text_and_pastes_stay_on_one_line_in_fields(void) {
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    buf_put(&draft.to, STR("bob@example.org"));
    buf_put(&draft.body, STR("\n\n> quoted"));
    struct tmail_composer c;
    tmail_composer_init(&c, 0, tmail_compose_reply, &draft, alloc_heap());
    tmail_draft_drop(&draft);
    CHECK(c.field == tmail_field_body);
    CHECK(!tmail_composer_changed(&c));
    c.field = tmail_field_subject;
    // A terminal's escape, as a sender's text could hold one: built here, not written as a literal.
    struct buf pasted;
    buf_init(&pasted, alloc_heap());
    buf_put(&pasted, STR("two\nlines"));
    buf_put_byte(&pasted, (char)27);
    buf_put(&pasted, STR("[2J"));
    tmail_composer_paste(&c, buf_str(&pasted));
    buf_drop(&pasted);
    CHECK(value_is(&c.subject, "two lines[2J"));
    c.field = tmail_field_body;
    tmail_composer_paste(&c, STR("a\r\nb"));
    struct buf body;
    buf_init(&body, alloc_heap());
    tui_textarea_text(&c.body, &body, STR("\n"));
    CHECK(str_find(buf_str(&body), STR("a\nb")) < body.len);
    buf_drop(&body);
    tmail_composer_drop(&c);
}

static void push_file(struct tmail_draft *d, const char *path) {
    struct tmail_draft_file *f = DECL_PUSH(d->files, alloc_heap());
    tmail_draft_file_init(f, alloc_heap());
    f->on_disk = true;
    buf_put(&f->path, str_from(path));
}

static void files_can_be_dropped_from_the_files_row(void) {
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    buf_put(&draft.to, STR("x@y.z"));
    push_file(&draft, "/tmp/a.txt");
    push_file(&draft, "/tmp/b.txt");
    struct tmail_composer c;
    tmail_composer_init(&c, 0, tmail_compose_new, &draft, alloc_heap());
    tmail_draft_drop(&draft);
    enum tmail_field fields[TMAIL_FIELDS];
    size_t n = tmail_composer_fields(&c, fields);
    CHECK(n == TMAIL_FIELDS && fields[5] == tmail_field_files);
    c.field = tmail_field_files;
    (void)tmail_composer_on_key(&c, key(tui_key_right), nullptr);
    (void)tmail_composer_on_key(&c, ch('x'), nullptr);
    CHECK(c.files.len == 1 && is(&c.files.items[0].path, "/tmp/a.txt"));
    (void)tmail_composer_on_key(&c, ch('x'), nullptr);
    CHECK(c.files.len == 0);
    CHECK(c.field == tmail_field_body);
    CHECK(tmail_composer_fields(&c, fields) == TMAIL_FIELDS - 1);
    tmail_composer_drop(&c);
}

// Not in the Rust: From switches accounts, Up at the text's top goes back a field, and a
// composer that's sending takes no keys.
static void from_switches_accounts_and_sending_takes_no_keys(void) {
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    buf_put(&draft.to, STR("x@y.z"));
    struct tmail_composer c;
    tmail_composer_init(&c, 0, tmail_compose_new, &draft, alloc_heap());
    tmail_draft_drop(&draft);
    CHECK(c.field == tmail_field_body);
    (void)tmail_composer_on_key(&c, key(tui_key_up), nullptr);
    CHECK(c.field == tmail_field_subject);
    c.field = tmail_field_from;
    CHECK(tmail_composer_on_key(&c, ch('l'), nullptr) == tmail_composer_next_account);
    CHECK(tmail_composer_on_key(&c, key(tui_key_left), nullptr) == tmail_composer_previous_account);
    CHECK(tmail_composer_on_key(&c, ctrl('a'), nullptr) == tmail_composer_attach);
    (void)tmail_composer_on_key(&c, key(tui_key_enter), nullptr);
    CHECK(c.field == tmail_field_to);
    (void)tmail_composer_on_key(&c, key(tui_key_back_tab), nullptr);
    CHECK(c.field == tmail_field_from);
    c.sending = true;
    CHECK(tmail_composer_on_key(&c, ctrl('s'), nullptr) == tmail_composer_none);
    tmail_composer_drop(&c);
}

int main(void) {
    fields_are_written_in_turn_and_addresses_completed();
    a_reply_starts_in_the_text_and_pastes_stay_on_one_line_in_fields();
    files_can_be_dropped_from_the_files_row();
    from_switches_accounts_and_sending_takes_no_keys();
    return check_end("composer_test");
}
