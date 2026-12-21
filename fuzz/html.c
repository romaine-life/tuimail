// libFuzzer's target for a message's HTML (src/htmlparse.c, src/htmltext.c, src/mail.c): laid out for the reader and as
// the text a reply quotes, and what each link says. The first byte is the width. Built by a build with `fuzz`.
#include "../src/tmail.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) {
        return 0;
    }
    struct allocator *a = alloc_heap();
    struct tmail_parsed p;
    tmail_parsed_init(&p, a);
    buf_put(&p.html, (str){(const char *)&data[1], size - 1});
    p.has_html = true;
    struct tmail_body body;
    tmail_render(&p, data[0], false, &body, a);
    struct buf text;
    buf_init(&text, a);
    for (size_t i = 0; i < body.links.len && i < 8; i++) {
        tmail_body_link_text(&body, i, &text);
        tmail_link_host(buf_str(&body.links.items[i]), &text);
    }
    tmail_body_drop(&body);
    tmail_plain_text(&p, &text);
    buf_drop(&text);
    tmail_parsed_drop(&p);
    return 0;
}
