// What is asked of an account's mail servers, by the PC that fetches for the house (fetch.h): signed in to with its
// credentials, and a change to its mail made on them.
#include "tmail.h"

#include <platform/secret.h>

#include <string.h>

void tmail_request_init(struct tmail_request *r, enum tmail_request_kind kind, struct allocator *a) {
    *r = (struct tmail_request){.kind = kind};
    buf_init(&r->folder, a);
    buf_init(&r->to, a);
    buf_init(&r->raw, a);
    buf_init(&r->tag, a);
}

void tmail_request_drop(struct tmail_request *r) {
    buf_drop(&r->folder);
    buf_drop(&r->to);
    buf_drop(&r->raw);
    buf_drop(&r->tag);
    tmail_flags_drop(&r->flags);
    tmail_u32s_drop(&r->uids);
    for (size_t i = 0; i < r->moved.len; i++) {
        buf_drop(&r->moved.items[i].id);
    }
    if (r->moved.a != nullptr) {
        ALLOC_DROP(r->moved.a, r->moved.items, r->moved.cap);
    }
    r->moved = (struct tmail_moved_ids){0};
}

// --- Signed in ---------------------------------------------------------------------------------------

enum status tmail_imap_login_with(struct tmail_credentials *creds, const struct tmail_endpoint *e,
                                  struct tmail_imap *im, struct tmail_err *err) {
    struct buf secret;
    buf_init(&secret, platform_secret_heap());
    if (tmail_credentials_get(creds, &secret, err) != status_ok) {
        tmail_secret_drop(&secret);
        return status_failed;
    }
    const struct tmail_account *a = tmail_credentials_account(creds);
    enum status s = tmail_imap_connect(e, tmail_account_username(a), buf_str(&secret), a->auth, im, err);
    if (s == status_ok) {
        struct tmail_err ignored;
        (void)tmail_credentials_remember(creds, buf_str(&secret), &ignored);
    } else if (err->class.kind == tmail_class_login_refused) {
        tmail_credentials_refused(creds, buf_str(&secret));
    }
    tmail_secret_drop(&secret);
    return s;
}

enum status tmail_smtp_login_with(struct tmail_credentials *creds, const struct tmail_endpoint *smtp,
                                  struct tmail_smtp *out, struct tmail_err *err) {
    struct buf secret;
    buf_init(&secret, platform_secret_heap());
    enum status s = tmail_credentials_get(creds, &secret, err);
    const struct tmail_account *a = tmail_credentials_account(creds);
    if (s == status_ok) {
        s = tmail_smtp_open(smtp, tmail_account_smtp_username(a), buf_str(&secret), a->auth, out, err);
        if (s != status_ok && err->class.kind == tmail_class_login_refused &&
            str_eq(tmail_account_smtp_username(a), tmail_account_username(a))) {
            tmail_credentials_refused(creds, buf_str(&secret));
        }
    }
    tmail_secret_drop(&secret);
    return s;
}

// A failure while connecting, sorted for him: a password wanted or refused, else offline.
void tmail_login_failed(const struct tmail_err *err, struct tmail_state *out) {
    bool refused = err->class.kind == tmail_class_login_refused;
    if (refused || err->class.kind == tmail_class_need_password) {
        out->kind = tmail_state_need_password;
        out->refused = refused;
        return;
    }
    out->kind = tmail_state_offline;
    tmail_one_line(tmail_err_text(err), 300, &out->why);
}

// A folder's name as an error message shows it.
static void request_shown_folder(str folder, struct buf *out) {
    struct buf decoded;
    buf_init(&decoded, alloc_heap());
    if (!tmail_utf7_decode(folder, &decoded)) {
        buf_clear(&decoded);
        buf_put(&decoded, folder);
    }
    tmail_one_line(buf_str(&decoded), 60, out);
    buf_drop(&decoded);
}

// Refuses, as the server would (server_refused), with folder's name in the words.
[[gnu::format(printf, 3, 0)]] static void request_refuse_about(struct tmail_err *err, str folder, const char *format) {
    struct buf shown;
    buf_init(&shown, alloc_heap());
    request_shown_folder(folder, &shown);
    tmail_fail(err, TMAIL_CLASS(server_refused), format, (int)shown.len, shown.ptr);
    buf_drop(&shown);
}

// --- A change made ------------------------------------------------------------------------------------

// SELECTs folder for something done to UIDs read under uidvalidity (0: unknown). A folder the server
// has made again since has other messages under those UIDs: that's refused, not done.
STATUS static enum status request_select_same(struct tmail_imap *im, str folder, uint32_t uidvalidity,
                                              struct tmail_imap_selected *out, struct tmail_err *err) {
    if (tmail_imap_select(im, folder, out, err) != status_ok) {
        return status_failed;
    }
    if (uidvalidity != 0 && out->uidvalidity != uidvalidity) {
        tmail_imap_selected_drop(out);
        request_refuse_about(err, folder,
                             "%.*s was made again on the server, so its messages changed: nothing was done");
        return status_failed;
    }
    return status_ok;
}

// select_same, when what it says isn't wanted.
STATUS static enum status request_select_only(struct tmail_imap *im, str folder, uint32_t uidvalidity,
                                              struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (request_select_same(im, folder, uidvalidity, &selected, err) != status_ok) {
        return status_failed;
    }
    tmail_imap_selected_drop(&selected);
    return status_ok;
}

STATUS static enum status request_handle_tag(struct tmail_imap *im, const struct tmail_request *r,
                                             struct tmail_err *err) {
    struct tmail_imap_selected selected;
    if (request_select_same(im, buf_str(&r->folder), r->uidvalidity, &selected, err) != status_ok) {
        return status_failed;
    }
    enum status s = status_ok;
    struct tmail_bufs keywords = {0};
    if (r->on) {
        struct buf keyword;
        buf_init(&keyword, alloc_heap());
        if (!tmail_tag_keyword(buf_str(&r->tag), &keyword)) {
            buf_clear(&keyword);
        }
        // A keyword the folder can't keep would be gone at the next connection, with no word said.
        if (!tmail_imap_selected_keeps(&selected, buf_str(&keyword))) {
            request_refuse_about(err, buf_str(&r->folder), "%.*s doesn't keep tags on the server");
            s = status_failed;
        } else {
            tmail_bufs_push(&keywords, buf_str(&keyword), alloc_heap());
        }
        buf_drop(&keyword);
    } else {
        tmail_tag_keywords(buf_str(&r->tag), &keywords);
    }
    tmail_imap_selected_drop(&selected);
    if (s == status_ok) {
        s = tmail_imap_set_keywords(im, r->uids.items, r->uids.len, keywords.items, keywords.len, r->on, err);
    }
    tmail_bufs_drop(&keywords);
    return s;
}

STATUS static enum status request_handle_move(struct tmail_imap *im, const struct tmail_request *r,
                                              struct tmail_made *out, struct tmail_err *err) {
    if (request_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
        return status_failed;
    }
    // Where they'll be, so the move can be undone: from to's UIDNEXT on. Not known if the server
    // doesn't say.
    if (tmail_imap_uid_next(im, buf_str(&r->to), &out->to_uidvalidity, &out->floor, err) != status_ok) {
        if (!tmail_imap_said(err)) {
            return status_failed;
        }
        out->to_uidvalidity = 0;
        out->floor = 0;
    }
    return tmail_imap_move_to(im, r->uids.items, r->uids.len, buf_str(&r->to), err);
}

STATUS static enum status request_handle_move_back(struct tmail_imap *im, const struct tmail_request *r,
                                                   struct tmail_made *out, struct tmail_err *err) {
    // The folder as it was when they were moved there.
    if (request_select_only(im, buf_str(&r->folder), r->uidvalidity, err) != status_ok) {
        return status_failed;
    }
    struct tmail_imap_moved *moved = ALLOC_ZEROED(alloc_heap(), struct tmail_imap_moved, r->moved.len + 1);
    for (size_t i = 0; i < r->moved.len; i++) {
        moved[i] = (struct tmail_imap_moved){.id = buf_str(&r->moved.items[i].id), .size = r->moved.items[i].size};
    }
    enum status s = tmail_imap_find_moved(im, moved, r->moved.len, r->floor, &out->uids, err);
    if (s == status_ok && out->uids.len < r->moved.len && r->floor > 1) {
        // One the folder had already keeps its older UID (Gmail's All Mail has every message); and one whose move was made
        // twice, its first answer lost, went there before the second.
        s = tmail_imap_find_moved(im, moved, r->moved.len, 1, &out->uids, err);
    }
    ALLOC_DROP(alloc_heap(), moved, r->moved.len + 1);
    return s == status_ok && out->uids.len > 0
               ? tmail_imap_move_to(im, out->uids.items, out->uids.len, buf_str(&r->to), err)
               : s;
}

STATUS static enum status request_handle_append(struct tmail_imap *im, const struct tmail_request *r,
                                                struct tmail_err *err) {
    str folder = buf_str(&r->folder);
    if (tmail_imap_append(im, folder, buf_str(&r->raw), &r->flags, err) == status_ok) {
        return status_ok;
    }
    // A folder that isn't there yet (Sent, Drafts) is made.
    return tmail_imap_said(err) && tmail_imap_create(im, folder, err) == status_ok
               ? tmail_imap_append(im, folder, buf_str(&r->raw), &r->flags, err)
               : status_failed;
}

enum status tmail_imap_handle(struct tmail_imap *im, const struct tmail_request *r, struct tmail_made *out,
                              struct tmail_err *err) {
    *out = (struct tmail_made){0};
    enum status s = status_ok;
    switch (r->kind) {
    case tmail_request_flag:
        s = request_select_only(im, buf_str(&r->folder), r->uidvalidity, err);
        s = s == status_ok ? tmail_imap_set_flag(im, r->uids.items, r->uids.len, r->flag, r->on, err) : s;
        break;
    case tmail_request_tag:
        s = request_handle_tag(im, r, err);
        break;
    case tmail_request_move:
        s = request_handle_move(im, r, out, err);
        break;
    case tmail_request_move_back:
        s = request_handle_move_back(im, r, out, err);
        break;
    case tmail_request_delete:
        s = request_select_only(im, buf_str(&r->folder), r->uidvalidity, err);
        s = s == status_ok ? tmail_imap_delete(im, r->uids.items, r->uids.len, &out->all, err) : s;
        break;
    case tmail_request_append:
        s = request_handle_append(im, r, err);
        break;
    }
    if (s != status_ok) {
        tmail_made_drop(out);
    }
    return s;
}

void tmail_made_drop(struct tmail_made *m) {
    tmail_u32s_drop(&m->uids);
    *m = (struct tmail_made){0};
}
