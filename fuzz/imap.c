// libFuzzer's target for a mail server's answers (src/imap.c, src/net.c, src/smtp.c): the first byte is what is asked,
// the rest all the server says. Built by a build with `fuzz`.
#include "../src/tmail.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

struct said {
    const uint8_t *data;
    size_t left;
};

STATUS static enum status said_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                                    struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct said *s = self;
    size_t n = s->left < cap ? s->left : cap;
    for (size_t i = 0; i < n; i++) {
        ((uint8_t *)buffer)[i] = s->data[i];
    }
    s->data += n;
    s->left -= n;
    *got = n;
    return status_ok;
}

STATUS static enum status said_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    (void)self;
    (void)bytes;
    (void)ms;
    (void)err;
    return status_ok;
}

static void ask_smtp(struct tmail_io io) {
    struct tmail_err err;
    struct tmail_smtp s;
    tmail_smtp_init(&s, io);
    const str to[] = {STR("b@example.org")};
    if (tmail_smtp_greeting(&s, &err) == status_ok && tmail_smtp_ehlo(&s, &err) == status_ok &&
        tmail_smtp_login(&s, STR("a"), STR("made-up"), tmail_auth_oauth2, &err) == status_ok) {
        (void)tmail_smtp_send_mail(&s, STR("a@example.org"), to, 1, STR("Subject: x\r\n\r\nx\r\n"), &err);
    }
    tmail_smtp_drop(&s);
}

static void ask_folders(struct tmail_imap *im) {
    struct tmail_err err;
    struct tmail_account account;
    tmail_account_init(&account, alloc_heap());
    struct tmail_folders folders = {0};
    (void)tmail_imap_folders(im, &account, &folders, &err);
    tmail_folders_drop(&folders);
    decl_drop(&tmail_account_decl, &account);
}

static void ask_imap(struct tmail_imap *im, uint8_t what) {
    static const uint32_t uids[] = {1, 2, 3, 7};
    struct tmail_err err;
    struct tmail_u32s found = {0};
    struct tmail_headers headers = {0};
    struct tmail_uid_flags_list flags = {0};
    struct tmail_imap_selected selected = {0};
    struct tmail_flags sent = {.seen = true};
    struct buf body;
    buf_init(&body, alloc_heap());
    bool yes = false;
    uint32_t x = 0;
    uint32_t y = 0;
    switch (what % 12) {
    case 0:
        if (tmail_imap_greeting(im, STR("server"), &err) == status_ok) {
            (void)tmail_imap_login(im, STR("server"), STR("a"), STR("made-up"), tmail_auth_oauth2, &err);
        }
        break;
    case 1:
        ask_folders(im);
        break;
    case 2:
        (void)tmail_imap_uid_next(im, STR("INBOX"), &x, &y, &err);
        break;
    case 3:
        if (tmail_imap_select(im, STR("INBOX"), &selected, &err) == status_ok) {
            tmail_imap_selected_drop(&selected);
        }
        break;
    case 4:
        (void)tmail_imap_search(im, STR("ALL"), &found, &err);
        break;
    case 5:
        (void)tmail_imap_headers(im, uids, 4, &headers, &err);
        break;
    case 6:
        (void)tmail_imap_body(im, 7, &body, &yes, &err);
        break;
    case 7:
        (void)tmail_imap_uids_at(im, 1, 9, &found, &err);
        break;
    case 8:
        (void)tmail_imap_flags(im, 1, 9, &flags, &err);
        break;
    case 9:
        (void)tmail_imap_find_moved(im, &(struct tmail_imap_moved){.id = STR("a@b"), .size = 9}, 1, 1, &found, &err);
        break;
    case 10:
        (void)tmail_imap_idle(im, 5, &yes, &err);
        break;
    default:
        (void)tmail_imap_append(im, STR("Sent"), STR("x\r\n"), &sent, &err);
        break;
    }
    buf_drop(&body);
    tmail_u32s_drop(&found);
    tmail_headers_drop(&headers);
    tmail_uid_flags_list_drop(&flags);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) {
        return 0;
    }
    struct said server = {&data[1], size - 1};
    struct tmail_io io = {.self = &server, .read = said_read, .write = said_write};
    if (data[0] == 255) {
        ask_smtp(io);
        return 0;
    }
    struct tmail_imap im;
    tmail_imap_init(&im, io);
    ask_imap(&im, data[0]);
    tmail_imap_drop(&im);
    return 0;
}
