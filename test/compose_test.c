// compose.rs's tests carried over: drafts built into messages, addresses as typed, replies and
// forwards, and attachments read once.
#include "../src/tmail.h"

#include "check.h"
#include "decl.h"
#include "platform.h"

static bool is(str got, const char *want) {
    bool same = str_eq(got, str_from(want));
    if (!same) {
        fprintf(stderr, "got \"%.*s\", want \"%s\"\n", (int)got.len, got.ptr, want);
    }
    return same;
}

static bool has(str s, const char *piece) {
    return str_find(s, str_from(piece)) < s.len;
}

static void me(struct tmail_account *account) {
    tmail_account_init(account, alloc_heap());
    buf_init(&account->email, alloc_heap());
    buf_init(&account->display_name, alloc_heap());
    buf_init(&account->signature, alloc_heap());
    buf_put(&account->email, STR("me@example.org"));
    buf_put(&account->display_name, STR("Sam Taylor"));
    buf_put(&account->signature, STR("Sam"));
}

static void account_drop(struct tmail_account *account) {
    decl_drop(&tmail_account_decl, account);
}

static void put(struct buf *b, const char *text) {
    buf_clear(b);
    buf_put(b, str_from(text));
}

static void add_data(struct tmail_draft *d, const char *name, const char *mime, const char *bytes) {
    struct tmail_draft_file *f = DECL_PUSH(d->files, d->files.a);
    tmail_draft_file_init(f, d->files.a);
    buf_put(&f->name, str_from(name));
    buf_put(&f->mime, str_from(mime));
    buf_put(&f->bytes, str_from(bytes));
}

static bool rcpts_have(const struct tmail_built *b, const char *addr) {
    for (size_t i = 0; i < b->rcpts.len; i++) {
        if (str_eq(buf_str(&b->rcpts.items[i]), str_from(addr))) {
            return true;
        }
    }
    return false;
}

static void an_attached_file_is_the_one_read_when_attached(void) {
    struct error err;
    struct buf dir;
    buf_init(&dir, alloc_heap());
    platform_temp_dir(&dir);
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_format(&name, "tuimail-attach-%u", (unsigned)platform_process_id());
    struct buf folder;
    buf_init(&folder, alloc_heap());
    platform_path_join(&folder, buf_str(&dir), buf_str(&name));
    CHECK(platform_dir_create_all(buf_str(&folder), &err) == status_ok);
    struct buf report;
    buf_init(&report, alloc_heap());
    platform_path_join(&report, buf_str(&folder), STR("report.pdf"));
    CHECK(platform_file_write(buf_str(&report), STR("REPORT"), &err) == status_ok);
    struct tmail_draft_file attached;
    CHECK(tmail_draft_file_snapshot(buf_str(&report), &attached, alloc_heap(), &err) == status_ok);
    // The file changes, or becomes something else, before the send.
    CHECK(platform_file_write(buf_str(&report), STR("DUMMY-SECRET"), &err) == status_ok);
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    put(&draft.to, "x@y.z");
    *DECL_PUSH(draft.files, draft.files.a) = attached;
    struct tmail_account account;
    me(&account);
    struct buf id;
    buf_init(&id, alloc_heap());
    CHECK(tmail_new_message_id(STR("me@example.org"), &id, &err) == status_ok);
    struct tmail_built built;
    CHECK(tmail_build(&draft, &account, buf_str(&id), 0, false, &built, alloc_heap(), &err) == status_ok);
    struct buf got_name;
    buf_init(&got_name, alloc_heap());
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    CHECK(tmail_attachment(buf_str(&built.raw), 0, &got_name, &bytes));
    CHECK(is(buf_str(&got_name), "report.pdf") && is(buf_str(&bytes), "REPORT"));
    // Not a plain file: refused, without waiting.
    struct tmail_draft_file folder_file;
    CHECK(tmail_draft_file_snapshot(buf_str(&folder), &folder_file, alloc_heap(), &err) != status_ok);
    CHECK(has(error_text(&err), "isn't a file"));
    CHECK(platform_dir_remove_all(buf_str(&folder), &err) == status_ok);
    buf_drop(&bytes);
    buf_drop(&got_name);
    tmail_built_drop(&built);
    buf_drop(&id);
    account_drop(&account);
    tmail_draft_drop(&draft);
    buf_drop(&report);
    buf_drop(&folder);
    buf_drop(&name);
    buf_drop(&dir);
}

// The boundary of a message sent from email.
static void boundary_of(const char *email, struct buf *out) {
    struct error err;
    struct tmail_account account;
    tmail_account_init(&account, alloc_heap());
    buf_init(&account.email, alloc_heap());
    buf_put(&account.email, str_from(email));
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    put(&draft.to, "x@example.com");
    add_data(&draft, "a.txt", "text/plain", "x");
    struct buf id;
    buf_init(&id, alloc_heap());
    CHECK(tmail_new_message_id(str_from(email), &id, &err) == status_ok);
    struct tmail_built built;
    CHECK(tmail_build(&draft, &account, buf_str(&id), 1791715320, false, &built, alloc_heap(), &err) == status_ok);
    str raw = buf_str(&built.raw);
    size_t at = str_find(raw, STR("boundary=\"")) + 10;
    CHECK(at <= raw.len);
    str rest = str_slice(raw, at, raw.len);
    buf_put(out, str_slice(rest, 0, str_find(rest, STR("\""))));
    tmail_built_drop(&built);
    buf_drop(&id);
    tmail_draft_drop(&draft);
    account_drop(&account);
}

static void sent_mail_has_nothing_that_links_two_accounts(void) {
    struct buf a;
    buf_init(&a, alloc_heap());
    struct buf b;
    buf_init(&b, alloc_heap());
    boundary_of("a@work.example", &a);
    boundary_of("b@persona.example", &b);
    CHECK(a.len == 32);
    for (size_t i = 0; i < a.len; i++) {
        char c = a.ptr[i];
        CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
    CHECK(!str_eq(buf_str(&a), buf_str(&b)));
    CHECK(!has(buf_str(&a), "_") && !has(buf_str(&b), "_"));
    buf_drop(&b);
    buf_drop(&a);
}

static void reply_built(const char *raw, bool all, struct tmail_built *built) {
    struct error err;
    struct tmail_parsed parsed;
    CHECK(tmail_parse(str_from(raw), &parsed, alloc_heap()));
    struct tmail_account account;
    me(&account);
    struct tmail_draft d;
    tmail_reply(&parsed, &account, all, &d, alloc_heap());
    CHECK(tmail_build(&d, &account, STR("id@example.org"), 0, false, built, alloc_heap(), &err) == status_ok);
    tmail_draft_drop(&d);
    account_drop(&account);
    tmail_parsed_drop(&parsed);
}

static void a_quote_in_an_address_never_turns_a_name_into_a_recipient(void) {
    struct tmail_built b;
    reply_built("From: Mallory <m@evil.example>\r\n"
                "To: me@example.org\r\n"
                "Cc: <x\"@a.example>, \"a <evil@evil.example>, b\" <ap@corp.example>\r\n"
                "Subject: s\r\n"
                "Message-ID: <1@evil.example>\r\n"
                "\r\n"
                "hi\r\n",
                true, &b);
    CHECK(!rcpts_have(&b, "evil@evil.example"));
    CHECK(rcpts_have(&b, "ap@corp.example"));
    tmail_built_drop(&b);
    reply_built("From: Mallory <m@evil.example>\r\n"
                "To: me@example.org\r\n"
                "Cc: <o\"brien@partner.example>, Bob <bob@corp.example>, Carol <carol@corp.example>\r\n"
                "Subject: s\r\n"
                "\r\n"
                "hi\r\n",
                true, &b);
    CHECK(rcpts_have(&b, "bob@corp.example"));
    CHECK(rcpts_have(&b, "carol@corp.example"));
    tmail_built_drop(&b);
    // A sender with no usable address: the reply goes to nobody, not to everyone it was to.
    struct tmail_parsed parsed;
    CHECK(tmail_parse(STR("From: \"Boss\" <boss\"@corp.example>\r\n"
                          "To: everyone@corp.example, me@example.org\r\n"
                          "Subject: s\r\n"
                          "\r\n"
                          "hi\r\n"),
                      &parsed, alloc_heap()));
    struct tmail_account account;
    me(&account);
    struct tmail_draft d;
    tmail_reply(&parsed, &account, false, &d, alloc_heap());
    CHECK(is(buf_str(&d.to), ""));
    tmail_draft_drop(&d);
    tmail_parsed_drop(&parsed);
    // Typed or completed: a quote between brackets quotes nothing, and the address is refused
    // rather than another one taken.
    struct tmail_addr x;
    buf_init(&x.name, alloc_heap());
    buf_init(&x.addr, alloc_heap());
    buf_put(&x.addr, STR("x\"@a.example"));
    struct buf typed;
    buf_init(&typed, alloc_heap());
    tmail_addr_display(&x, &typed);
    buf_put(&typed, STR(", "));
    put(&x.name, "a <evil@evil.example>, b");
    put(&x.addr, "ap@corp.example");
    tmail_addr_display(&x, &typed);
    struct tmail_addrs list;
    struct buf bad;
    buf_init(&bad, alloc_heap());
    CHECK(!tmail_parse_addresses(buf_str(&typed), &list, &bad, alloc_heap()));
    tmail_addrs_drop(&list);
    buf_drop(&bad);
    buf_drop(&typed);
    buf_drop(&x.name);
    buf_drop(&x.addr);
    account_drop(&account);
}

static void addresses_are_read_as_people_type_them(void) {
    struct tmail_addrs list;
    struct buf bad;
    buf_init(&bad, alloc_heap());
    CHECK(tmail_parse_addresses(STR("Alice <alice@example.com>, bob@example.org; \"Doe, Jane\" <jane@x.y>"), &list,
                                &bad, alloc_heap()));
    CHECK(list.len == 3);
    if (list.len == 3) {
        CHECK(is(buf_str(&list.items[0].name), "Alice"));
        CHECK(is(buf_str(&list.items[1].addr), "bob@example.org"));
        CHECK(is(buf_str(&list.items[2].name), "Doe, Jane"));
    }
    tmail_addrs_drop(&list);
    CHECK(tmail_parse_addresses(STR("  "), &list, &bad, alloc_heap()) && list.len == 0);
    tmail_addrs_drop(&list);
    // Names come back as they were, however odd, and never as more addresses.
    const char *names[] = {"Doe, John", "evil@x.org, Boss", "a \"quoted\" \\ name", "<x@y.z>"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        struct tmail_addr a;
        buf_init(&a.name, alloc_heap());
        buf_init(&a.addr, alloc_heap());
        buf_put(&a.name, str_from(names[i]));
        buf_put(&a.addr, STR("bob@corp.example"));
        struct buf typed;
        buf_init(&typed, alloc_heap());
        tmail_addr_display(&a, &typed);
        buf_put(&typed, STR(", c@d.e"));
        CHECK(tmail_parse_addresses(buf_str(&typed), &list, &bad, alloc_heap()));
        CHECK(list.len == 2);
        if (list.len == 2) {
            CHECK(is(buf_str(&list.items[0].name), names[i]));
            CHECK(is(buf_str(&list.items[0].addr), "bob@corp.example"));
        }
        tmail_addrs_drop(&list);
        buf_drop(&typed);
        buf_drop(&a.name);
        buf_drop(&a.addr);
    }
    CHECK(!tmail_parse_addresses(STR("alice, bob@x.y"), &list, &bad, alloc_heap()));
    CHECK(is(buf_str(&bad), "alice"));
    tmail_addrs_drop(&list);
    CHECK(!tmail_parse_addresses(STR("a@b.c>\r\nBcc: evil@x.y"), &list, &bad, alloc_heap()));
    tmail_addrs_drop(&list);
    buf_drop(&bad);
}

static void a_built_message_reads_back_and_keeps_bcc_out_of_what_is_sent(void) {
    struct error err;
    struct tmail_draft draft;
    tmail_draft_init(&draft, alloc_heap());
    put(&draft.to, "Alice <alice@example.com>");
    put(&draft.cc, "carol@example.net");
    put(&draft.bcc, "boss@example.org");
    put(&draft.subject, "Lunch? \xF0\x9F\x8D\x9C");
    put(&draft.body, "Hi Alice,\n\nnoon?\n");
    put(&draft.in_reply_to, "abc@example.com");
    put(&draft.references, "first@x.y abc@example.com");
    add_data(&draft, "menu.txt", "text/plain", "soup");
    struct buf id;
    buf_init(&id, alloc_heap());
    CHECK(tmail_new_message_id(STR("me@example.org"), &id, &err) == status_ok);
    CHECK(str_ends_with(buf_str(&id), STR("@example.org")) && id.len > 40);
    struct tmail_account account;
    me(&account);
    struct tmail_built built;
    CHECK(tmail_build(&draft, &account, buf_str(&id), 1791715320, false, &built, alloc_heap(), &err) == status_ok);
    CHECK(is(buf_str(&built.from), "me@example.org"));
    CHECK(built.rcpts.len == 3);
    if (built.rcpts.len == 3) {
        CHECK(is(buf_str(&built.rcpts.items[0]), "alice@example.com"));
        CHECK(is(buf_str(&built.rcpts.items[1]), "boss@example.org"));
        CHECK(is(buf_str(&built.rcpts.items[2]), "carol@example.net"));
    }
    str raw = buf_str(&built.raw);
    CHECK(!has(raw, "boss@example.org"));
    CHECK(has(raw, "Date: Sun, 11 Oct 2026 10:42:00 +0000"));
    CHECK(!has(raw, "X-Mailer") && !has(raw, "x-mailer"));
    struct tmail_parsed parsed;
    CHECK(tmail_parse(raw, &parsed, alloc_heap()));
    CHECK(is(buf_str(&parsed.summary.subject), "Lunch? \xF0\x9F\x8D\x9C"));
    CHECK(str_eq(buf_str(&parsed.summary.message_id), buf_str(&id)));
    CHECK(is(buf_str(&parsed.summary.in_reply_to), "abc@example.com"));
    CHECK(is(buf_str(&parsed.summary.references), "first@x.y abc@example.com"));
    CHECK(parsed.from.len == 1 && is(buf_str(&parsed.from.items[0].name), "Sam Taylor"));
    CHECK(parsed.has_text && has(buf_str(&parsed.text), "noon?"));
    CHECK(parsed.attachments.len == 1 && is(buf_str(&parsed.attachments.items[0].name), "menu.txt"));
    tmail_parsed_drop(&parsed);
    struct tmail_built kept;
    CHECK(tmail_build(&draft, &account, buf_str(&id), 1791715320, true, &kept, alloc_heap(), &err) == status_ok);
    CHECK(has(buf_str(&kept.raw), "boss@example.org"));
    tmail_built_drop(&kept);
    struct tmail_draft bad;
    tmail_draft_init(&bad, alloc_heap());
    put(&bad.to, "not an address");
    struct tmail_built none;
    CHECK(tmail_build(&bad, &account, buf_str(&id), 0, false, &none, alloc_heap(), &err) != status_ok);
    CHECK(is(error_text(&err), "To: \xE2\x80\x9Cnot an address\xE2\x80\x9D isn't an email address"));
    tmail_built_drop(&none);
    tmail_draft_drop(&bad);
    tmail_built_drop(&built);
    account_drop(&account);
    buf_drop(&id);
    tmail_draft_drop(&draft);
}

static void replies_go_to_the_right_people_and_quote_the_message(void) {
    static const char raw[] = "From: Alice <alice@example.com>\r\nTo: me@example.org, bob@example.com\r\n"
                              "Cc: Carol <carol@example.net>, ME@example.org\r\nSubject: Re: Plans\r\n"
                              "Message-ID: <m2@example.com>\r\nReferences: <m1@example.com>\r\n"
                              "Date: Sat, 11 Oct 2026 10:42:00 +0000\r\n\r\nSee you there.\r\n";
    struct tmail_parsed parsed;
    CHECK(tmail_parse(STR(raw), &parsed, alloc_heap()));
    struct tmail_account account;
    me(&account);
    struct tmail_draft one;
    tmail_reply(&parsed, &account, false, &one, alloc_heap());
    CHECK(is(buf_str(&one.to), "Alice <alice@example.com>"));
    CHECK(is(buf_str(&one.cc), ""));
    CHECK(is(buf_str(&one.subject), "Re: Plans"));
    CHECK(is(buf_str(&one.in_reply_to), "m2@example.com"));
    CHECK(is(buf_str(&one.references), "m1@example.com m2@example.com"));
    CHECK(has(buf_str(&one.body), "wrote:\n> See you there."));
    CHECK(str_starts_with(buf_str(&one.body), STR("\n\n-- \nSam\n\nOn ")));
    tmail_draft_drop(&one);
    struct tmail_draft all;
    tmail_reply(&parsed, &account, true, &all, alloc_heap());
    CHECK(is(buf_str(&all.cc), "bob@example.com, Carol <carol@example.net>"));
    tmail_draft_drop(&all);
    struct tmail_draft fwd;
    tmail_forward(&parsed, STR(raw), &account, &fwd, alloc_heap());
    CHECK(is(buf_str(&fwd.subject), "Fwd: Re: Plans"));
    CHECK(has(buf_str(&fwd.body), "From: Alice <alice@example.com>"));
    CHECK(has(buf_str(&fwd.body), "See you there."));
    CHECK(fwd.to.len == 0);
    tmail_draft_drop(&fwd);
    account_drop(&account);
    tmail_parsed_drop(&parsed);
}

static void types_come_from_extensions(void) {
    CHECK(is(tmail_mime_of(STR("Report.PDF")), "application/pdf"));
    CHECK(is(tmail_mime_of(STR("noext")), "application/octet-stream"));
}

int main(void) {
    an_attached_file_is_the_one_read_when_attached();
    sent_mail_has_nothing_that_links_two_accounts();
    a_quote_in_an_address_never_turns_a_name_into_a_recipient();
    addresses_are_read_as_people_type_them();
    a_built_message_reads_back_and_keeps_bcc_out_of_what_is_sent();
    replies_go_to_the_right_people_and_quote_the_message();
    types_come_from_extensions();
    return check_end("compose_test");
}
