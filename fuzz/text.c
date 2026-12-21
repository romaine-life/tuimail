// libFuzzer's target for the small pieces strangers write (src/text.c, src/link.c, src/unsubscribe.c, src/tags.c,
// src/utf7.c, src/threads.c, src/http.c, src/oauth.c): the first byte is which. Built by a build with `fuzz`.
#include "../src/tmail.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void unsubscribed(str s, struct buf *out) {
    struct allocator *a = alloc_heap();
    struct tmail_unsub_target target;
    if (tmail_one_click_target(s, &target, a)) {
        tmail_unsub_target_drop(&target);
    }
    struct tmail_draft draft;
    struct buf address;
    if (tmail_unsubscribe_email(s, &draft, &address, a)) {
        tmail_draft_drop(&draft);
        buf_drop(&address);
    }
    tmail_link_host(s, out);
}

static void addressed(str s, struct buf *out) {
    struct tmail_addrs list = {.a = alloc_heap()};
    struct buf bad;
    buf_init(&bad, alloc_heap());
    (void)tmail_parse_addresses(s, &list, &bad, alloc_heap());
    tmail_addrs_drop(&list);
    buf_drop(&bad);
    struct tmail_err err;
    enum tmail_oauth_return what = tmail_oauth_not_ours;
    uint16_t status = 0;
    const char *page = nullptr;
    (void)tmail_oauth_callback(STR("GET"), s, STR("s"), &what, out, &status, &page, &err);
}

static void answered(str s, struct buf *out) {
    struct tmail_err err;
    uint16_t status = 0;
    (void)tmail_http_parse_response(s, &status, out, &err);
    struct tmail_tokens tokens;
    tmail_tokens_init(&tokens);
    (void)tmail_oauth_tokens_from(tmail_provider_google, 200, s, &tokens, &err);
    tmail_tokens_drop(&tokens);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) {
        return 0;
    }
    str s = {(const char *)&data[1], size - 1};
    struct buf out;
    buf_init(&out, alloc_heap());
    struct tmail_strs lines = {0};
    struct tmail_body body;
    switch (data[0] % 7) {
    case 0:
        tmail_safe_file_name(s, &out);
        break;
    case 1:
        unsubscribed(s, &out);
        break;
    case 2:
        (void)tmail_tag_from_keyword(s, &out);
        (void)tmail_utf7_decode(s, &out);
        tmail_utf7_encode(s, &out);
        break;
    case 3:
        tmail_base_subject(s, &out);
        tmail_one_line(s, 60, &out);
        tmail_wrap(s, data[1] % 90, &lines);
        break;
    case 4:
        answered(s, &out);
        break;
    case 5:
        addressed(s, &out);
        break;
    default:
        tmail_render_text(s, 20 + data[1], data[1] % 2 == 1, &body, alloc_heap());
        tmail_body_drop(&body);
        break;
    }
    tmail_strs_drop(&lines);
    buf_drop(&out);
    return 0;
}
