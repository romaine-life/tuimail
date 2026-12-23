// Writing mail: the fields of a message being written, turned into a MIME message to send
// (mimewrite.c, as mail-builder wrote it), and the starting text of a reply or a forward.
#include "tmail.h"

#include "decl.h"
#include "platform/core.h"
#include "platform/file.h"

// ---- small pieces -------------------------------------------------------------------------------

static char compose_ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool eq_ignore_ascii_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        if (compose_ascii_lower(a.ptr[i]) != compose_ascii_lower(b.ptr[i])) {
            return false;
        }
    }
    return true;
}

static bool lower_eq(str a, str lower) {
    struct buf l;
    buf_init(&l, alloc_heap());
    tmail_to_lower(a, &l);
    bool eq = str_eq(buf_str(&l), lower);
    buf_drop(&l);
    return eq;
}

// The pieces of s between runs of whitespace (str::split_whitespace).
static void split_whitespace(str s, struct tmail_strs *out) {
    size_t at = 0;
    size_t start = 0;
    bool in_word = false;
    while (at < s.len) {
        size_t before = at;
        uint32_t c = utf8_next(s, &at);
        bool space = tmail_is_whitespace(c);
        if (space && in_word) {
            str *piece = DECL_PUSH(*out, alloc_heap());
            *piece = str_slice(s, start, before - start);
            in_word = false;
        } else if (!space && !in_word) {
            start = before;
            in_word = true;
        }
    }
    if (in_word) {
        str *piece = DECL_PUSH(*out, alloc_heap());
        *piece = str_slice(s, start, s.len - start);
    }
}

// s without trailing whitespace (str::compose_trim_end).
static str compose_trim_end(str s) {
    size_t at = 0;
    size_t end = 0;
    while (at < s.len) {
        uint32_t c = utf8_next(s, &at);
        if (!tmail_is_whitespace(c)) {
            end = at;
        }
    }
    return str_slice(s, 0, end);
}

// s without leading whitespace (str::trim_start).
static str trim_start(str s) {
    size_t at = 0;
    while (at < s.len) {
        size_t before = at;
        if (!tmail_is_whitespace(utf8_next(s, &at))) {
            return str_slice(s, before, s.len - before);
        }
    }
    return str_slice(s, s.len, 0);
}

static void addr_copy(struct tmail_addr *dst, const struct tmail_addr *src, struct allocator *a) {
    buf_init(&dst->name, a);
    buf_init(&dst->addr, a);
    buf_put(&dst->name, buf_str(&src->name));
    buf_put(&dst->addr, buf_str(&src->addr));
}

static void addrs_push(struct tmail_addrs *list, const struct tmail_addr *x, struct allocator *a) {
    addr_copy(DECL_PUSH(*list, a), x, a);
}

// ---- attachments --------------------------------------------------------------------------------

static bool is_separator(char c) {
    return platform_is_separator(c);
}

// The last part of path, as Path::file_name: empty when there's none.
static str path_file_name(str path) {
    size_t end = path.len;
    while (end > 0 && is_separator(path.ptr[end - 1])) {
        end--;
    }
    size_t start = end;
    while (start > 0 && !is_separator(path.ptr[start - 1])) {
        start--;
    }
#ifdef _WIN32
    if (start == 0 && end >= 2 && path.ptr[1] == ':') {
        start = 2;
    }
#endif
    str name = str_slice(path, start, end - start);
    return str_eq(name, STR("..")) || str_eq(name, STR(".")) ? str_slice(path, 0, 0) : name;
}

void tmail_draft_file_init(struct tmail_draft_file *f, struct allocator *a) {
    f->on_disk = false;
    buf_init(&f->path, a);
    buf_init(&f->name, a);
    buf_init(&f->mime, a);
    buf_init(&f->bytes, a);
}

void tmail_draft_file_drop(struct tmail_draft_file *f) {
    buf_drop(&f->path);
    buf_drop(&f->name);
    buf_drop(&f->mime);
    buf_drop(&f->bytes);
}

void tmail_draft_file_name(const struct tmail_draft_file *f, struct buf *out) {
    if (f->on_disk) {
        struct buf lossy;
        buf_init(&lossy, alloc_heap());
        utf8_lossy(&lossy, path_file_name(buf_str(&f->path)), utf8_lossy_rust);
        tmail_safe_file_name(buf_str(&lossy), out);
        buf_drop(&lossy);
    } else {
        buf_put(out, buf_str(&f->name));
    }
}

uint64_t tmail_draft_file_size(const struct tmail_draft_file *f) {
    if (!f->on_disk) {
        return f->bytes.len;
    }
    uint64_t size = 0;
    struct error err;
    if (platform_file_size(buf_str(&f->path), &size, &err) != status_ok) {
        return 0;
    }
    return size;
}

// The bytes of path, a plain file under TMAIL_MAX_ATTACHMENT; err says what's wrong.
STATUS static enum status read_attachment(str path, struct buf *bytes, struct error *err) {
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_shown(path, &shown);
    enum status result = status_failed;
    uint64_t size = 0;
    struct error cause;
    if (!platform_file_exists(path)) {
        error_set(err, "cannot read %.*s: No such file or directory", (int)shown.len, shown.ptr);
    } else if (!platform_is_file(path)) {
        error_set(err, "%.*s isn't a file", (int)shown.len, shown.ptr);
    } else if (platform_file_size(path, &size, &cause) != status_ok) {
        error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
    } else if (size > TMAIL_MAX_ATTACHMENT) {
        struct buf said;
        buf_init(&said, alloc_heap());
        tmail_size_said((size_t)size, &said);
        error_set(err, "%.*s is too big to send (%.*s)", (int)shown.len, shown.ptr, (int)said.len, said.ptr);
        buf_drop(&said);
    } else {
        bool missing = false;
        if (tmail_read_capped(path, TMAIL_MAX_ATTACHMENT, bytes, &missing, &cause) != status_ok) {
            error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
        } else {
            result = status_ok;
        }
    }
    buf_drop(&shown);
    return result;
}

STATUS enum status tmail_draft_file_snapshot(str path, struct tmail_draft_file *out, struct allocator *a,
                                             struct error *err) {
    tmail_draft_file_init(out, a);
    if (read_attachment(path, &out->bytes, err) != status_ok) {
        tmail_draft_file_drop(out);
        tmail_draft_file_init(out, a);
        return status_failed;
    }
    struct tmail_draft_file named;
    tmail_draft_file_init(&named, alloc_heap());
    named.on_disk = true;
    buf_put(&named.path, path);
    tmail_draft_file_name(&named, &out->name);
    tmail_draft_file_drop(&named);
    buf_put(&out->mime, tmail_mime_of(buf_str(&out->name)));
    return status_ok;
}

struct compose_mime_type {
    const char *ext;
    const char *mime;
};

static const struct compose_mime_type mime_types[] = {
    {"pdf", "application/pdf"},
    {"txt", "text/plain"},
    {"md", "text/plain"},
    {"log", "text/plain"},
    {"csv", "text/plain"},
    {"html", "text/html"},
    {"htm", "text/html"},
    {"png", "image/png"},
    {"jpg", "image/jpeg"},
    {"jpeg", "image/jpeg"},
    {"gif", "image/gif"},
    {"webp", "image/webp"},
    {"heic", "image/heic"},
    {"svg", "image/svg+xml"},
    {"zip", "application/zip"},
    {"gz", "application/gzip"},
    {"tar", "application/x-tar"},
    {"json", "application/json"},
    {"xml", "application/xml"},
    {"ics", "text/calendar"},
    {"eml", "message/rfc822"},
    {"doc", "application/msword"},
    {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
    {"xls", "application/vnd.ms-excel"},
    {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
    {"ppt", "application/vnd.ms-powerpoint"},
    {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    {"odt", "application/vnd.oasis.opendocument.text"},
    {"mp3", "audio/mpeg"},
    {"mp4", "video/mp4"},
    {"mov", "video/quicktime"},
};

str tmail_mime_of(str name) {
    size_t dot = name.len;
    for (size_t i = name.len; i > 0; i--) {
        if (name.ptr[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    }
    if (dot == name.len) {
        return STR("application/octet-stream");
    }
    str ext = str_slice(name, dot + 1, name.len);
    for (size_t i = 0; i < sizeof mime_types / sizeof mime_types[0]; i++) {
        if (eq_ignore_ascii_case(ext, str_from(mime_types[i].ext))) {
            return str_from(mime_types[i].mime);
        }
    }
    return STR("application/octet-stream");
}

// ---- drafts -------------------------------------------------------------------------------------

void tmail_draft_init(struct tmail_draft *d, struct allocator *a) {
    buf_init(&d->to, a);
    buf_init(&d->cc, a);
    buf_init(&d->bcc, a);
    buf_init(&d->subject, a);
    buf_init(&d->body, a);
    buf_init(&d->in_reply_to, a);
    buf_init(&d->references, a);
    d->files = (struct tmail_draft_files){.a = a};
}

void tmail_draft_drop(struct tmail_draft *d) {
    buf_drop(&d->to);
    buf_drop(&d->cc);
    buf_drop(&d->bcc);
    buf_drop(&d->subject);
    buf_drop(&d->body);
    buf_drop(&d->in_reply_to);
    buf_drop(&d->references);
    for (size_t i = 0; i < d->files.len; i++) {
        tmail_draft_file_drop(&d->files.items[i]);
    }
    if (d->files.cap > 0) {
        ALLOC_DROP(d->files.a, d->files.items, d->files.cap);
    }
    d->files = (struct tmail_draft_files){0};
}

static void hash_bytes(uint64_t *h, str s) {
    uint64_t len = s.len;
    for (unsigned i = 0; i < 8; i++) {
        *h = (*h ^ ((len >> (8U * i)) & 0xFFU)) * 0x100000001B3ULL;
    }
    for (size_t i = 0; i < s.len; i++) {
        *h = (*h ^ (uint8_t)s.ptr[i]) * 0x100000001B3ULL;
    }
}

uint64_t tmail_draft_print(const struct tmail_draft *d) {
    uint64_t h = 0xCBF29CE484222325ULL;
    const struct buf *fields[] = {&d->to, &d->cc, &d->bcc, &d->subject, &d->body, &d->in_reply_to, &d->references};
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        hash_bytes(&h, buf_str(fields[i]));
    }
    for (size_t i = 0; i < d->files.len; i++) {
        const struct tmail_draft_file *f = &d->files.items[i];
        hash_bytes(&h, f->on_disk ? STR("file") : STR("data"));
        if (f->on_disk) {
            hash_bytes(&h, buf_str(&f->path));
        } else {
            hash_bytes(&h, buf_str(&f->name));
            hash_bytes(&h, buf_str(&f->mime));
            hash_bytes(&h, buf_str(&f->bytes));
        }
    }
    return h;
}

// ---- addresses as typed -------------------------------------------------------------------------

// A name as written before an address: its quotes and \ escapes taken out.
static void unquote_name(str name, struct buf *out) {
    if (name.len < 2 || name.ptr[0] != '"' || name.ptr[name.len - 1] != '"') {
        buf_put(out, name);
        return;
    }
    str inner = str_slice(name, 1, name.len - 2);
    struct buf unescaped;
    buf_init(&unescaped, alloc_heap());
    size_t at = 0;
    while (at < inner.len) {
        uint32_t c = utf8_next(inner, &at);
        if (c == '\\') {
            if (at < inner.len) {
                utf8_encode(&unescaped, utf8_next(inner, &at));
            }
        } else {
            utf8_encode(&unescaped, c);
        }
    }
    buf_put(out, tmail_trim(buf_str(&unescaped)));
    buf_drop(&unescaped);
}

bool tmail_parse_addresses(str input, struct tmail_addrs *out, struct buf *bad, struct allocator *a) {
    *out = (struct tmail_addrs){.a = a};
    struct tmail_strs items = {0};
    bool quoted = false;
    bool angle = false;
    bool escaped = false;
    size_t start = 0;
    for (size_t i = 0; i < input.len; i++) {
        char c = input.ptr[i];
        if (escaped) {
            escaped = false;
        } else if (c == '\\' && quoted) {
            escaped = true;
        } else if (c == '"' && !angle) {
            quoted = !quoted;
        } else if (c == '<' && !quoted) {
            angle = true;
        } else if (c == '>' && !quoted) {
            angle = false;
        } else if ((c == ',' || c == ';' || c == '\n') && !quoted && !angle) {
            *DECL_PUSH(items, alloc_heap()) = str_slice(input, start, i - start);
            start = i + 1;
        }
    }
    *DECL_PUSH(items, alloc_heap()) = str_slice(input, start, input.len - start);
    bool ok = true;
    struct buf name;
    buf_init(&name, alloc_heap());
    for (size_t i = 0; i < items.len && ok; i++) {
        str item = tmail_trim(items.items[i]);
        if (item.len == 0) {
            continue;
        }
        size_t open = item.len;
        size_t close = item.len;
        for (size_t k = item.len; k > 0; k--) {
            if (open == item.len && item.ptr[k - 1] == '<') {
                open = k - 1;
            }
            if (close == item.len && item.ptr[k - 1] == '>') {
                close = k - 1;
            }
        }
        buf_clear(&name);
        str addr = item;
        if (open < item.len && close < item.len && open < close) {
            unquote_name(tmail_trim(str_slice(item, 0, open)), &name);
            addr = tmail_trim(str_slice(item, open + 1, close - open - 1));
        }
        if (!tmail_valid_address(addr)) {
            tmail_one_line(item, 80, bad);
            ok = false;
            break;
        }
        struct tmail_addr *x = DECL_PUSH(*out, a);
        buf_init(&x->name, a);
        buf_init(&x->addr, a);
        tmail_one_line(buf_str(&name), TMAIL_MAX_NAME, &x->name);
        buf_put(&x->addr, addr);
    }
    buf_drop(&name);
    tmail_strs_drop(&items);
    if (!ok) {
        tmail_addrs_drop(out);
        *out = (struct tmail_addrs){.a = a};
    }
    return ok;
}

// ---- ids ----------------------------------------------------------------------------------------

STATUS enum status tmail_random_hex(struct buf *out, struct error *err) {
    uint8_t bytes[16];
    if (platform_random(bytes, sizeof bytes, err) != status_ok) {
        error_set(err, "the system's random numbers failed");
        return status_failed;
    }
    hex_encode(out, (str){(const char *)bytes, sizeof bytes});
    return status_ok;
}

STATUS enum status tmail_new_message_id(str from, struct buf *out, struct error *err) {
    if (tmail_random_hex(out, err) != status_ok) {
        return status_failed;
    }
    str domain = STR("tuimail.invalid");
    for (size_t i = from.len; i > 0; i--) {
        if (from.ptr[i - 1] == '@') {
            str d = str_slice(from, i, from.len - i);
            if (tmail_valid_host(d)) {
                domain = d;
            }
            break;
        }
    }
    buf_put_byte(out, '@');
    buf_put(out, domain);
    return status_ok;
}

// ---- building -----------------------------------------------------------------------------------

void tmail_built_init(struct tmail_built *b, struct allocator *a) {
    buf_init(&b->raw, a);
    buf_init(&b->from, a);
    b->rcpts = (struct tmail_bufs){.a = a};
    b->to = (struct tmail_addrs){.a = a};
}

void tmail_built_drop(struct tmail_built *b) {
    buf_drop(&b->raw);
    buf_drop(&b->from);
    tmail_bufs_drop(&b->rcpts);
    tmail_addrs_drop(&b->to);
}

STATUS static enum status field(str input, const char *what, struct tmail_addrs *out, struct allocator *a,
                                struct error *err) {
    struct buf bad;
    buf_init(&bad, alloc_heap());
    bool ok = tmail_parse_addresses(input, out, &bad, a);
    if (!ok) {
        error_set(err, "%s: “%.*s” isn't an email address", what, (int)bad.len, bad.ptr);
    }
    buf_drop(&bad);
    return ok ? status_ok : status_failed;
}

// The attachment's type, name and bytes.
STATUS static enum status read_file(const struct tmail_draft_file *f, struct tmail_mw_leaf *leaf, struct buf *mime,
                                    struct buf *name, struct buf *bytes, struct error *err) {
    if (f->on_disk) {
        if (read_attachment(buf_str(&f->path), bytes, err) != status_ok) {
            return status_failed;
        }
        tmail_draft_file_name(f, name);
        buf_put(mime, tmail_mime_of(buf_str(name)));
    } else {
        buf_put(mime, buf_str(&f->mime));
        buf_put(name, buf_str(&f->name));
        buf_put(bytes, buf_str(&f->bytes));
    }
    *leaf = (struct tmail_mw_leaf){
        .content_type = buf_str(mime),
        .body = buf_str(bytes),
        .filename = buf_str(name),
        .attachment = true,
    };
    return status_ok;
}

static void write_list(str name, const struct tmail_addrs *list, struct buf *out) {
    tmail_mw_addresses(name, list->items, list->len, true, out);
}

// The recipients' addresses sorted case-insensitively, each once (sort_by_key and dedup_by_key on
// the lower case).
static void recipients(const struct tmail_addrs *lists[3], struct tmail_bufs *rcpts) {
    struct tmail_bufs keys = {0};
    struct tmail_strs addrs = {0};
    for (size_t l = 0; l < 3; l++) {
        for (size_t i = 0; i < lists[l]->len; i++) {
            str addr = buf_str(&lists[l]->items[i].addr);
            struct buf *key = DECL_PUSH(keys, alloc_heap());
            buf_init(key, alloc_heap());
            tmail_to_lower(addr, key);
            *DECL_PUSH(addrs, alloc_heap()) = addr;
        }
    }
    // A stable insertion sort: recipients are few.
    for (size_t i = 1; i < keys.len; i++) {
        for (size_t k = i; k > 0 && str_compare(buf_str(&keys.items[k - 1]), buf_str(&keys.items[k])) > 0; k--) {
            struct buf key = keys.items[k - 1];
            keys.items[k - 1] = keys.items[k];
            keys.items[k] = key;
            str addr = addrs.items[k - 1];
            addrs.items[k - 1] = addrs.items[k];
            addrs.items[k] = addr;
        }
    }
    for (size_t i = 0; i < keys.len; i++) {
        if (i > 0 && str_eq(buf_str(&keys.items[i]), buf_str(&keys.items[i - 1]))) {
            continue;
        }
        tmail_bufs_push(rcpts, addrs.items[i], rcpts->a);
    }
    tmail_bufs_drop(&keys);
    tmail_strs_drop(&addrs);
}

STATUS enum status tmail_build(const struct tmail_draft *draft, const struct tmail_account *account, str message_id,
                               int64_t date, bool keep_bcc, struct tmail_built *out, struct allocator *a,
                               struct error *err) {
    tmail_built_init(out, a);
    struct tmail_addrs to = {.a = a};
    struct tmail_addrs cc = {.a = a};
    struct tmail_addrs bcc = {.a = a};
    if (field(buf_str(&draft->to), "To", &to, a, err) != status_ok ||
        field(buf_str(&draft->cc), "Cc", &cc, a, err) != status_ok ||
        field(buf_str(&draft->bcc), "Bcc", &bcc, a, err) != status_ok) {
        tmail_addrs_drop(&to);
        tmail_addrs_drop(&cc);
        tmail_addrs_drop(&bcc);
        return status_failed;
    }
    struct allocator *h = alloc_heap();
    struct tmail_addr from;
    buf_init(&from.name, h);
    buf_init(&from.addr, h);
    buf_put(&from.addr, tmail_trim(buf_str(&account->email)));
    tmail_one_line(buf_str(&account->display_name), TMAIL_MAX_NAME, &from.name);
    struct buf subject;
    buf_init(&subject, h);
    tmail_one_line(buf_str(&draft->subject), TMAIL_MAX_SUBJECT, &subject);

    struct buf *raw = &out->raw;
    tmail_mw_ids(STR("Message-ID"), &message_id, 1, raw);
    tmail_mw_date(STR("Date"), date, raw);
    tmail_mw_text(STR("Subject"), buf_str(&subject), raw);
    tmail_mw_raw(STR("User-Agent"), STR("tuimail"), raw);
    tmail_mw_addresses(STR("From"), &from, 1, false, raw);
    if (to.len > 0) {
        write_list(STR("To"), &to, raw);
    }
    if (cc.len > 0) {
        write_list(STR("Cc"), &cc, raw);
    }
    if (keep_bcc && bcc.len > 0) {
        write_list(STR("Bcc"), &bcc, raw);
    }
    if (draft->in_reply_to.len > 0) {
        str id = buf_str(&draft->in_reply_to);
        tmail_mw_ids(STR("In-Reply-To"), &id, 1, raw);
    }
    struct tmail_strs references = {0};
    split_whitespace(buf_str(&draft->references), &references);
    if (references.len > 0) {
        tmail_mw_ids(STR("References"), references.items, references.len, raw);
    }
    tmail_strs_drop(&references);
    buf_put(raw, STR("MIME-Version: 1.0\r\n"));

    // Lines end in CRLF, and the text in a line break.
    struct buf cleaned;
    buf_init(&cleaned, h);
    tmail_clean(buf_str(&draft->body), &cleaned);
    struct buf body;
    buf_init(&body, h);
    for (size_t i = 0; i < cleaned.len; i++) {
        char c = cleaned.ptr[i];
        if (c == '\r' && i + 1 < cleaned.len && cleaned.ptr[i + 1] == '\n') {
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf_put(&body, STR("\r\n"));
        } else {
            buf_put_byte(&body, c);
        }
    }
    if (body.len == 0 || body.ptr[body.len - 1] != '\n') {
        buf_put(&body, STR("\r\n"));
    }
    buf_drop(&cleaned);

    size_t n = draft->files.len;
    struct tmail_mw_leaf *leaves = ALLOC_ZEROED(h, struct tmail_mw_leaf, n + 1);
    struct buf *held = ALLOC_ZEROED(h, struct buf, n * 3);
    for (size_t i = 0; i < n * 3; i++) {
        buf_init(&held[i], h);
    }
    leaves[0] = (struct tmail_mw_leaf){.content_type = STR("text/plain"), .body = buf_str(&body), .text = true};
    enum status result = status_ok;
    uint64_t total = 0;
    for (size_t i = 0; i < n && result == status_ok; i++) {
        if (read_file(&draft->files.items[i], &leaves[i + 1], &held[i * 3], &held[i * 3 + 1], &held[i * 3 + 2],
                      err) != status_ok) {
            result = status_failed;
            break;
        }
        total += held[i * 3 + 2].len;
        if (total > TMAIL_MAX_TOTAL) {
            struct buf said;
            buf_init(&said, h);
            tmail_size_said(TMAIL_MAX_TOTAL, &said);
            error_set(err, "the attachments are too big together (over %.*s)", (int)said.len, said.ptr);
            buf_drop(&said);
            result = status_failed;
        }
    }
    if (result == status_ok && n == 0) {
        tmail_mw_leaf(&leaves[0], raw);
    } else if (result == status_ok) {
        // The boundary is random, as the Message-ID: mail-builder's own is made of the time and a
        // number kept for the whole process, which would tie together everything sent in one run,
        // from any account.
        struct buf boundary;
        buf_init(&boundary, h);
        if (tmail_random_hex(&boundary, err) != status_ok) {
            result = status_failed;
        } else {
            tmail_mw_mixed(buf_str(&boundary), leaves, n + 1, raw);
        }
        buf_drop(&boundary);
    }
    for (size_t i = 0; i < n * 3; i++) {
        buf_drop(&held[i]);
    }
    ALLOC_DROP(h, held, n * 3);
    ALLOC_DROP(h, leaves, n + 1);
    buf_drop(&body);
    buf_drop(&subject);

    if (result == status_ok) {
        buf_put(&out->from, buf_str(&from.addr));
        const struct tmail_addrs *lists[3] = {&to, &cc, &bcc};
        recipients(lists, &out->rcpts);
        for (size_t l = 0; l < 3; l++) {
            for (size_t i = 0; i < lists[l]->len; i++) {
                addrs_push(&out->to, &lists[l]->items[i], a);
            }
        }
    } else {
        tmail_built_drop(out);
        tmail_built_init(out, a);
    }
    buf_drop(&from.name);
    buf_drop(&from.addr);
    tmail_addrs_drop(&to);
    tmail_addrs_drop(&cc);
    tmail_addrs_drop(&bcc);
    return result;
}

// ---- replies and forwards -----------------------------------------------------------------------

static bool lower_starts_with(str s, str prefix) {
    struct buf l;
    buf_init(&l, alloc_heap());
    tmail_to_lower(s, &l);
    bool yes = str_starts_with(buf_str(&l), prefix);
    buf_drop(&l);
    return yes;
}

void tmail_reply_subject(str subject, struct buf *out) {
    str start = trim_start(subject);
    if (!(lower_starts_with(start, STR("re:")) || lower_starts_with(start, STR("aw:")) ||
          lower_starts_with(start, STR("sv:")))) {
        buf_put(out, STR("Re: "));
    }
    buf_put(out, tmail_trim(subject));
}

void tmail_forward_subject(str subject, struct buf *out) {
    str start = trim_start(subject);
    if (!(lower_starts_with(start, STR("fwd:")) || lower_starts_with(start, STR("fw:")))) {
        buf_put(out, STR("Fwd: "));
    }
    buf_put(out, tmail_trim(subject));
}

static void joined(const struct tmail_addrs *list, struct buf *out) {
    for (size_t i = 0; i < list->len; i++) {
        if (i > 0) {
            buf_put(out, STR(", "));
        }
        tmail_addr_display(&list->items[i], out);
    }
}

void tmail_signature(const struct tmail_account *account, struct buf *out) {
    str sig = compose_trim_end(buf_str(&account->signature));
    if (sig.len > 0) {
        buf_put(out, STR("\n\n-- \n"));
        buf_put(out, sig);
        buf_put(out, STR("\n"));
    }
}

// The text a reply or forward starts with: a line to write on, the signature, then rest.
static void start_with(const struct tmail_account *account, str rest, struct buf *out) {
    struct buf whole;
    buf_init(&whole, alloc_heap());
    tmail_signature(account, &whole);
    str sig = buf_str(&whole);
    size_t lead = 0;
    while (lead < sig.len && sig.ptr[lead] == '\n') {
        lead++;
    }
    sig = compose_trim_end(str_slice(sig, lead, sig.len));
    buf_put(out, STR("\n\n"));
    if (sig.len > 0) {
        buf_put(out, sig);
        buf_put(out, STR("\n\n"));
    }
    buf_put(out, rest);
    buf_drop(&whole);
}

// The addresses of list mail can go to: a sender's x"@y is no recipient.
static void usable(const struct tmail_addrs *list, struct tmail_addrs *out) {
    for (size_t i = 0; i < list->len; i++) {
        if (tmail_valid_address(buf_str(&list->items[i].addr))) {
            addrs_push(out, &list->items[i], alloc_heap());
        }
    }
}

static bool known(const struct tmail_addrs *list, str addr) {
    for (size_t i = 0; i < list->len; i++) {
        if (eq_ignore_ascii_case(buf_str(&list->items[i].addr), addr)) {
            return true;
        }
    }
    return false;
}

void tmail_reply(const struct tmail_parsed *parsed, const struct tmail_account *account, bool all,
                 struct tmail_draft *out, struct allocator *a) {
    tmail_draft_init(out, a);
    struct allocator *h = alloc_heap();
    struct buf me;
    buf_init(&me, h);
    tmail_to_lower(tmail_trim(buf_str(&account->email)), &me);
    struct tmail_addrs to = {.a = h};
    usable(parsed->reply_to.len == 0 ? &parsed->from : &parsed->reply_to, &to);
    // Replying to your own message goes to whom it was to; to a sender with no address mail can
    // go to, to nobody.
    bool mine = to.len > 0;
    for (size_t i = 0; i < to.len && mine; i++) {
        mine = lower_eq(buf_str(&to.items[i].addr), buf_str(&me));
    }
    if (mine && parsed->to.len > 0) {
        tmail_addrs_drop(&to);
        to = (struct tmail_addrs){.a = h};
        usable(&parsed->to, &to);
    }
    struct tmail_addrs cc = {.a = h};
    if (all) {
        struct tmail_addrs others = {.a = h};
        usable(&parsed->to, &others);
        usable(&parsed->cc, &others);
        for (size_t i = 0; i < others.len; i++) {
            str addr = buf_str(&others.items[i].addr);
            if (!lower_eq(addr, buf_str(&me)) && !known(&to, addr) && !known(&cc, addr)) {
                addrs_push(&cc, &others.items[i], h);
            }
        }
        tmail_addrs_drop(&others);
    }
    const struct tmail_summary *s = &parsed->summary;
    struct tmail_strs references = {0};
    split_whitespace(buf_str(&s->references), &references);
    bool listed = false;
    for (size_t i = 0; i < references.len; i++) {
        listed = listed || str_eq(references.items[i], buf_str(&s->message_id));
    }
    for (size_t i = 0; i < references.len; i++) {
        if (i > 0) {
            buf_put_byte(&out->references, ' ');
        }
        buf_put(&out->references, references.items[i]);
    }
    if (s->message_id.len > 0 && !listed) {
        if (references.len > 0) {
            buf_put_byte(&out->references, ' ');
        }
        buf_put(&out->references, buf_str(&s->message_id));
    }
    tmail_strs_drop(&references);

    struct buf rest;
    buf_init(&rest, h);
    struct buf when;
    buf_init(&when, h);
    tmail_long_date(s->date, &when);
    if (when.len > 0) {
        buf_put(&rest, STR("On "));
        buf_put(&rest, buf_str(&when));
        buf_put(&rest, STR(", "));
    }
    tmail_addr_display(&s->from, &rest);
    buf_put(&rest, STR(" wrote:\n"));
    struct buf plain;
    buf_init(&plain, h);
    tmail_plain_text(parsed, &plain);
    tmail_quote(buf_str(&plain), &rest);

    joined(&to, &out->to);
    joined(&cc, &out->cc);
    tmail_reply_subject(buf_str(&s->subject), &out->subject);
    start_with(account, buf_str(&rest), &out->body);
    buf_put(&out->in_reply_to, buf_str(&s->message_id));

    buf_drop(&plain);
    buf_drop(&when);
    buf_drop(&rest);
    tmail_addrs_drop(&cc);
    tmail_addrs_drop(&to);
    buf_drop(&me);
}

void tmail_forward(const struct tmail_parsed *parsed, str raw, const struct tmail_account *account,
                   struct tmail_draft *out, struct allocator *a) {
    tmail_draft_init(out, a);
    struct allocator *h = alloc_heap();
    const struct tmail_summary *s = &parsed->summary;
    struct buf rest;
    buf_init(&rest, h);
    buf_put(&rest, STR("---------- Forwarded message ----------\nFrom: "));
    tmail_addr_display(&s->from, &rest);
    buf_put(&rest, STR("\n"));
    struct buf when;
    buf_init(&when, h);
    tmail_long_date(s->date, &when);
    if (when.len > 0) {
        buf_put(&rest, STR("Date: "));
        buf_put(&rest, buf_str(&when));
        buf_put(&rest, STR("\n"));
    }
    buf_put(&rest, STR("Subject: "));
    buf_put(&rest, buf_str(&s->subject));
    buf_put(&rest, STR("\n"));
    if (s->to.len > 0) {
        buf_put(&rest, STR("To: "));
        buf_put(&rest, buf_str(&s->to));
        buf_put(&rest, STR("\n"));
    }
    if (s->cc.len > 0) {
        buf_put(&rest, STR("Cc: "));
        buf_put(&rest, buf_str(&s->cc));
        buf_put(&rest, STR("\n"));
    }
    buf_put(&rest, STR("\n"));
    struct buf plain;
    buf_init(&plain, h);
    tmail_plain_text(parsed, &plain);
    buf_put(&rest, compose_trim_end(buf_str(&plain)));

    struct tmail_mime m;
    if (parsed->attachments.len > 0 && tmail_mime_parse(raw, false, &m, h)) {
        for (size_t i = 0; i < parsed->attachments.len; i++) {
            const struct tmail_attachment *at = &parsed->attachments.items[i];
            struct tmail_draft_file f;
            tmail_draft_file_init(&f, a);
            if (tmail_attachment_in(&m, at->index, &f.name, &f.bytes)) {
                buf_put(&f.mime, buf_str(&at->mime));
                *DECL_PUSH(out->files, a) = f;
            } else {
                tmail_draft_file_drop(&f);
            }
        }
        tmail_mime_drop(&m);
    }
    tmail_forward_subject(buf_str(&s->subject), &out->subject);
    start_with(account, buf_str(&rest), &out->body);
    buf_drop(&plain);
    buf_drop(&when);
    buf_drop(&rest);
}

void tmail_from_saved(const struct tmail_parsed *parsed, str raw, struct tmail_draft *out, struct allocator *a) {
    struct tmail_account nobody;
    tmail_account_init(&nobody, alloc_heap());
    tmail_forward(parsed, raw, &nobody, out, a);
    decl_drop(&tmail_account_decl, &nobody);
    // As every address read: whole or not at all.
    struct tmail_addrs bcc = {.a = alloc_heap()};
    tmail_bcc_of(raw, &bcc, alloc_heap());
    buf_clear(&out->to);
    joined(&parsed->to, &out->to);
    buf_clear(&out->cc);
    joined(&parsed->cc, &out->cc);
    buf_clear(&out->bcc);
    joined(&bcc, &out->bcc);
    tmail_addrs_drop(&bcc);
    buf_clear(&out->subject);
    buf_put(&out->subject, buf_str(&parsed->summary.subject));
    // Its text, or what its HTML says (a draft written as HTML only, by another program, would
    // otherwise lose all of it when saved again).
    buf_clear(&out->body);
    if (parsed->has_text) {
        tmail_clean(buf_str(&parsed->text), &out->body);
    } else {
        tmail_plain_text(parsed, &out->body);
    }
    buf_clear(&out->in_reply_to);
    buf_put(&out->in_reply_to, buf_str(&parsed->summary.in_reply_to));
    buf_clear(&out->references);
    buf_put(&out->references, buf_str(&parsed->summary.references));
}
