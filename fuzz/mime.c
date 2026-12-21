// libFuzzer's target for a message read (src/mime.c, src/mail.c, src/compose.c): its headers, parts, attachments,
// bodies laid out, what a reply and a forward take from it and what its unsubscribe header says. Built by a build with
// `fuzz`.
#include "../src/tmail.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    struct allocator *a = alloc_heap();
    str raw = {(const char *)data, size};
    struct tmail_parsed p;
    if (tmail_parse(raw, &p, a)) {
        for (int plain = 0; plain < 2; plain++) {
            struct tmail_body body;
            tmail_render(&p, 80, plain == 1, &body, a);
            tmail_body_drop(&body);
        }
        struct buf name;
        buf_init(&name, a);
        struct buf bytes;
        buf_init(&bytes, a);
        for (uint32_t i = 0; i < p.attachments.len && i < 4; i++) {
            (void)tmail_attachment(raw, i, &name, &bytes);
        }
        buf_drop(&bytes);
        buf_drop(&name);
        struct tmail_account account;
        tmail_account_init(&account, a);
        struct tmail_draft draft;
        tmail_reply(&p, &account, true, &draft, a);
        tmail_draft_drop(&draft);
        tmail_from_saved(&p, raw, &draft, a);
        tmail_draft_drop(&draft);
        decl_drop(&tmail_account_decl, &account);
    }
    tmail_parsed_drop(&p);
    struct tmail_archive_made made;
    tmail_archive_made_init(&made, a);
    tmail_archive_make(raw, &made);
    tmail_archive_made_drop(&made);
    struct tmail_unsub_way way;
    tmail_unsub_way_of(raw, &way, a);
    tmail_unsub_way_drop(&way);
    struct tmail_addrs bcc = {0};
    tmail_bcc_of(raw, &bcc, a);
    tmail_addrs_drop(&bcc);
    return 0;
}
