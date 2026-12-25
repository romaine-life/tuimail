// Messages: their headers summed up for the list, their bodies turned into lines to show (HTML
// laid out by htmltext.c, nothing it points to fetched), their attachments, and the quoted text of
// a reply. Everything here comes from a message's sender, so all of it is cleaned (tmail_clean) and
// capped before it's shown or stored.
#include "tmail.h"

#include "base/ascii.h"
#include "base/utf8.h"

#include "decl.h"
#include "platform/system.h"

// ---- small pieces -------------------------------------------------------------------------------

static bool starts_with(str s, str prefix) {
    return s.len >= prefix.len && str_eq(str_slice(s, 0, prefix.len), prefix);
}

static bool ends_with(str s, str suffix) {
    return s.len >= suffix.len && str_eq(str_slice(s, s.len - suffix.len, suffix.len), suffix);
}

static char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static char ascii_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

static bool starts_with_ascii_nocase(str s, str prefix) {
    if (s.len < prefix.len) {
        return false;
    }
    for (size_t i = 0; i < prefix.len; i++) {
        if (ascii_lower(s.ptr[i]) != ascii_lower(prefix.ptr[i])) {
            return false;
        }
    }
    return true;
}

static bool contains(str s, str piece) {
    if (piece.len == 0) {
        return true;
    }
    for (size_t i = 0; i + piece.len <= s.len; i++) {
        if (str_eq(str_slice(s, i, piece.len), piece)) {
            return true;
        }
    }
    return false;
}

static bool contains_byte(str s, char c) {
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == c) {
            return true;
        }
    }
    return false;
}

static size_t char_count(str s) {
    size_t at = 0;
    size_t n = 0;
    while (at < s.len) {
        (void)utf8_next(s, &at);
        n++;
    }
    return n;
}

// s without any of the bytes in set at its start or end (str::trim_matches over ASCII).
static str trim_bytes(str s, str set) {
    size_t start = 0;
    size_t end = s.len;
    while (start < end && contains_byte(set, s.ptr[start])) {
        start++;
    }
    while (end > start && contains_byte(set, s.ptr[end - 1])) {
        end--;
    }
    return str_slice(s, start, end - start);
}

// One line of text (str::lines): up to the next \n, without a \r before it; false past the end, a
// last \n ending the last line.
static bool next_line(str text, size_t *at, str *line) {
    if (*at >= text.len) {
        return false;
    }
    size_t end = *at;
    while (end < text.len && text.ptr[end] != '\n') {
        end++;
    }
    size_t stop = end;
    if (stop > *at && text.ptr[stop - 1] == '\r') {
        stop--;
    }
    *line = str_slice(text, *at, stop - *at);
    *at = end < text.len ? end + 1 : end;
    return true;
}

static void push_buf(struct tmail_bufs *list, str s, struct allocator *a) {
    tmail_bufs_push(list, s, a);
}

// ---- addresses ----------------------------------------------------------------------------------

void tmail_addrs_drop(struct tmail_addrs *list) {
    for (size_t i = 0; i < list->len; i++) {
        buf_drop(&list->items[i].name);
        buf_drop(&list->items[i].addr);
    }
    if (list->a != nullptr) {
        ALLOC_DROP(list->a, list->items, list->cap);
    }
    *list = (struct tmail_addrs){0};
}

// Look-alikes of the characters that make a name read as an address (fullwidth ＜＞＠, single angle
// quotes) count too.
static bool name_special(uint32_t c) {
    static const char plain[] = "()<>[]:;@\\,.\"";
    if (c < 0x80) {
        return c != 0 && contains_byte(STR(plain), (char)c);
    }
    return c == 0xFF1C || c == 0xFF1E || c == 0xFF20 || c == 0x2039 || c == 0x203A || c == 0xAB || c == 0xBB;
}

void tmail_addr_display(const struct tmail_addr *x, struct buf *out) {
    str name = buf_str(&x->name);
    str addr = buf_str(&x->addr);
    // An address that isn't a plain one (a sender can put a " in it) always goes in brackets,
    // where a " quotes nothing.
    bool plain = tmail_valid_address(addr);
    if (name.len == 0 || str_eq(name, addr)) {
        if (plain) {
            buf_put(out, addr);
        } else {
            buf_put_byte(out, '<');
            buf_put(out, addr);
            buf_put_byte(out, '>');
        }
        return;
    }
    bool special = false;
    size_t at = 0;
    while (at < name.len && !special) {
        special = name_special(utf8_next(name, &at));
    }
    if (special) {
        buf_put_byte(out, '"');
        for (size_t i = 0; i < name.len; i++) {
            if (name.ptr[i] == '\\' || name.ptr[i] == '"') {
                buf_put_byte(out, '\\');
            }
            buf_put_byte(out, name.ptr[i]);
        }
        buf_put(out, STR("\" <"));
    } else {
        buf_put(out, name);
        buf_put(out, STR(" <"));
    }
    buf_put(out, addr);
    buf_put_byte(out, '>');
}

str tmail_addr_short(const struct tmail_addr *x) {
    return x->name.len == 0 ? buf_str(&x->addr) : buf_str(&x->name);
}

// The message's addresses in header name (lower case), as kept: whole or not at all (a cut address
// is someone else's), at most 500.
static void addrs_of(const struct tmail_mime *m, str name, struct tmail_addrs *out, struct allocator *a) {
    const struct tmail_mime_message *msg = &m->messages.items[m->top];
    const struct tmail_mime_header *h = tmail_mime_header(&msg->parts.items[0], msg->raw, name);
    if (h == nullptr) {
        return;
    }
    struct tmail_mime_addrs list = {0};
    tmail_mime_addresses(h, msg->raw, &list, alloc_heap());
    struct buf name_line;
    buf_init(&name_line, alloc_heap());
    for (size_t i = 0; i < list.len && out->len < 500; i++) {
        const struct tmail_mime_addr *x = &list.items[i];
        if (!x->has_address || char_count(buf_str(&x->address)) > TMAIL_MAX_ADDRESS) {
            continue;
        }
        struct tmail_addr *kept = DECL_PUSH(*out, a);
        buf_init(&kept->name, a);
        buf_init(&kept->addr, a);
        tmail_one_line(buf_str(&x->address), TMAIL_MAX_ADDRESS, &kept->addr);
        buf_clear(&name_line);
        tmail_one_line(x->has_name ? buf_str(&x->name) : STR(""), TMAIL_MAX_NAME, &name_line);
        // Quotes around a name are its spelling, not part of it.
        buf_put(&kept->name, tmail_trim(trim_bytes(buf_str(&name_line), STR("\"'"))));
    }
    buf_drop(&name_line);
    tmail_mime_addrs_drop(&list);
}

void tmail_bcc_of(str raw, struct tmail_addrs *out, struct allocator *a) {
    struct tmail_mime m;
    if (tmail_mime_parse(raw, false, &m, alloc_heap())) {
        addrs_of(&m, STR("bcc"), out, a);
        tmail_mime_drop(&m);
    }
}

// "Name <addr>, …", on one line and capped; appended.
static void addr_list(const struct tmail_addrs *list, struct buf *out) {
    struct buf joined;
    buf_init(&joined, alloc_heap());
    for (size_t i = 0; i < list->len; i++) {
        if (i > 0) {
            buf_put(&joined, STR(", "));
        }
        tmail_addr_display(&list->items[i], &joined);
    }
    tmail_one_line(buf_str(&joined), TMAIL_MAX_ADDRESSES, out);
    buf_drop(&joined);
}

// ---- ids ----------------------------------------------------------------------------------------

bool tmail_valid_id(str id) {
    if (id.len == 0 || id.len > 250) {
        return false;
    }
    for (size_t i = 0; i < id.len; i++) {
        unsigned char b = (unsigned char)id.ptr[i];
        if (b < 0x21 || b > 0x7E || b == '<' || b == '>' || b == '"' || b == '\\') {
            return false;
        }
    }
    return true;
}

// The ids of header name, without brackets, the valid ones only.
static void ids_of(const struct tmail_mime *m, str name, struct tmail_bufs *out, struct allocator *a) {
    const struct tmail_mime_message *msg = &m->messages.items[m->top];
    const struct tmail_mime_header *h = tmail_mime_header(&msg->parts.items[0], msg->raw, name);
    if (h == nullptr) {
        return;
    }
    struct tmail_bufs list = {0};
    tmail_mime_ids(h, msg->raw, &list, alloc_heap());
    for (size_t i = 0; i < list.len; i++) {
        str id = trim_bytes(tmail_trim(buf_str(&list.items[i])), STR("<>"));
        if (tmail_valid_id(id)) {
            push_buf(out, id, a);
        }
    }
    tmail_bufs_drop(&list);
}

// ---- the summary --------------------------------------------------------------------------------

void tmail_summary_init(struct tmail_summary *s, struct allocator *a) {
    *s = (struct tmail_summary){0};
    buf_init(&s->message_id, a);
    buf_init(&s->in_reply_to, a);
    buf_init(&s->references, a);
    buf_init(&s->from.name, a);
    buf_init(&s->from.addr, a);
    buf_init(&s->to, a);
    buf_init(&s->cc, a);
    buf_init(&s->subject, a);
}

void tmail_summary_drop(struct tmail_summary *s) {
    buf_drop(&s->message_id);
    buf_drop(&s->in_reply_to);
    buf_drop(&s->references);
    buf_drop(&s->from.name);
    buf_drop(&s->from.addr);
    buf_drop(&s->to);
    buf_drop(&s->cc);
    buf_drop(&s->subject);
}

static const struct tmail_mime_part *top_part(const struct tmail_mime *m) {
    return &m->messages.items[m->top].parts.items[0];
}

static str top_raw(const struct tmail_mime *m) {
    return m->messages.items[m->top].raw;
}

static void summary_of(const struct tmail_mime *m, struct tmail_summary *s) {
    const struct tmail_mime_part *top = top_part(m);
    str raw = top_raw(m);
    struct tmail_addrs from = {0};
    addrs_of(m, STR("from"), &from, alloc_heap());
    if (from.len > 0) {
        buf_put(&s->from.name, buf_str(&from.items[0].name));
        buf_put(&s->from.addr, buf_str(&from.items[0].addr));
    }
    tmail_addrs_drop(&from);

    struct tmail_bufs ids = {0};
    const struct tmail_mime_header *h = tmail_mime_header(top, raw, STR("message-id"));
    if (h != nullptr) {
        tmail_mime_ids(h, raw, &ids, alloc_heap());
    }
    if (ids.len > 0) {
        str id = trim_bytes(tmail_trim(buf_str(&ids.items[ids.len - 1])), STR("<>"));
        if (tmail_valid_id(id)) {
            buf_put(&s->message_id, id);
        }
    }
    tmail_bufs_drop(&ids);
    ids_of(m, STR("in-reply-to"), &ids, alloc_heap());
    if (ids.len > 0) {
        buf_put(&s->in_reply_to, buf_str(&ids.items[ids.len - 1]));
    }
    tmail_bufs_drop(&ids);
    ids_of(m, STR("references"), &ids, alloc_heap());
    for (size_t i = ids.len > 50 ? ids.len - 50 : 0; i < ids.len; i++) {
        if (s->references.len > 0) {
            buf_put_byte(&s->references, ' ');
        }
        buf_put(&s->references, buf_str(&ids.items[i]));
    }
    tmail_bufs_drop(&ids);

    h = tmail_mime_header(top, raw, STR("date"));
    if (h == nullptr || !tmail_mime_date(h, raw, &s->date)) {
        s->date = 0;
    }
    struct tmail_addrs list = {0};
    addrs_of(m, STR("to"), &list, alloc_heap());
    addr_list(&list, &s->to);
    tmail_addrs_drop(&list);
    addrs_of(m, STR("cc"), &list, alloc_heap());
    addr_list(&list, &s->cc);
    tmail_addrs_drop(&list);

    struct buf subject;
    buf_init(&subject, alloc_heap());
    h = tmail_mime_header(top, raw, STR("subject"));
    if (h != nullptr) {
        (void)tmail_mime_text(h, raw, &subject);
    }
    tmail_one_line(buf_str(&subject), TMAIL_MAX_SUBJECT, &s->subject);
    buf_drop(&subject);

    struct tmail_mime_ctype ct;
    h = tmail_mime_header(top, raw, STR("content-type"));
    if (h != nullptr && tmail_mime_content_type(h, raw, &ct, alloc_heap())) {
        s->attachments =
            str_eq(buf_str(&ct.type), STR("multipart")) && ct.has_subtype && str_eq(buf_str(&ct.subtype), STR("mixed"));
        tmail_mime_ctype_drop(&ct);
    }
}

void tmail_summarize(str raw, struct tmail_summary *out, struct allocator *a) {
    tmail_summary_init(out, a);
    struct tmail_mime m;
    if (tmail_mime_parse(raw, false, &m, alloc_heap())) {
        summary_of(&m, out);
        tmail_mime_drop(&m);
    }
}

// ---- a whole message ----------------------------------------------------------------------------

void tmail_parsed_init(struct tmail_parsed *p, struct allocator *a) {
    *p = (struct tmail_parsed){0};
    tmail_summary_init(&p->summary, a);
    buf_init(&p->text, a);
    buf_init(&p->html, a);
    buf_init(&p->unsubscribe, a);
}

void tmail_parsed_drop(struct tmail_parsed *p) {
    tmail_summary_drop(&p->summary);
    tmail_addrs_drop(&p->from);
    tmail_addrs_drop(&p->reply_to);
    tmail_addrs_drop(&p->to);
    tmail_addrs_drop(&p->cc);
    buf_drop(&p->text);
    buf_drop(&p->html);
    for (size_t i = 0; i < p->attachments.len; i++) {
        buf_drop(&p->attachments.items[i].name);
        buf_drop(&p->attachments.items[i].mime);
    }
    if (p->attachments.a != nullptr) {
        ALLOC_DROP(p->attachments.a, p->attachments.items, p->attachments.cap);
    }
    buf_drop(&p->unsubscribe);
}

// A part's type, lower case (image/png); application/octet-stream when it has none. Appended.
static void mime_of(str raw, const struct tmail_mime_part *part, struct buf *out) {
    struct tmail_mime_ctype ct;
    const struct tmail_mime_header *h = tmail_mime_header(part, raw, STR("content-type"));
    if (h == nullptr || !tmail_mime_content_type(h, raw, &ct, alloc_heap())) {
        buf_put(out, STR("application/octet-stream"));
        return;
    }
    size_t from = out->len;
    buf_put(out, buf_str(&ct.type));
    if (ct.has_subtype) {
        buf_put_byte(out, '/');
        buf_put(out, buf_str(&ct.subtype));
    }
    for (size_t i = from; i < out->len; i++) {
        out->ptr[i] = ascii_lower(out->ptr[i]);
    }
    tmail_mime_ctype_drop(&ct);
}

// The attribute name of a part's header (Content-Disposition or Content-Type), appended.
static bool header_attr(str raw, const struct tmail_mime_part *part, str header, str name, struct buf *out) {
    struct tmail_mime_ctype ct;
    const struct tmail_mime_header *h = tmail_mime_header(part, raw, header);
    if (h == nullptr || !tmail_mime_content_type(h, raw, &ct, alloc_heap())) {
        return false;
    }
    str v;
    bool got = tmail_mime_attr(&ct, name, &v);
    if (got) {
        buf_put(out, v);
    }
    tmail_mime_ctype_drop(&ct);
    return got;
}

// An attachment's safe file name: the one listed, saved and opened alike. Appended.
static void part_name(str raw, const struct tmail_mime_part *part, str mime, struct buf *out) {
    struct buf name;
    buf_init(&name, alloc_heap());
    if (header_attr(raw, part, STR("content-disposition"), STR("filename"), &name) ||
        header_attr(raw, part, STR("content-type"), STR("name"), &name)) {
        // mail-parser's attachment_name
    } else if (part->kind == tmail_mime_kind_message) {
        buf_put(&name, STR("forwarded message.eml"));
    } else if (starts_with(mime, STR("image/"))) {
        str rest = mime;
        while (starts_with(rest, STR("image/"))) {
            rest = str_slice(rest, 6, rest.len - 6);
        }
        buf_put(&name, STR("image."));
        buf_put(&name, rest);
    } else {
        buf_put(&name, STR("attachment"));
    }
    tmail_safe_file_name(buf_str(&name), out);
    buf_drop(&name);
}

// List-Unsubscribe's https and mailto links, in its order, at most 10: what each < and > hold (RFC 2369), a comma or a
// bracket in a link its own, the spaces of a folded line not.
static void unsubscribe_links(const struct tmail_mime *m, struct tmail_bufs *out, struct allocator *a) {
    const struct tmail_mime_header *h = tmail_mime_header(top_part(m), top_raw(m), STR("list-unsubscribe"));
    if (h == nullptr) {
        return;
    }
    str rest = tmail_mime_header_raw(h, top_raw(m));
    struct buf link;
    buf_init(&link, alloc_heap());
    while (out->len < 10) {
        size_t from = str_find(rest, STR("<"));
        if (from == rest.len) {
            break;
        }
        rest = str_slice(rest, from + 1, rest.len - from - 1);
        size_t end = str_find(rest, STR(">"));
        buf_clear(&link);
        for (size_t i = 0; i < end; i++) {
            if (!contains_byte(STR(" \t\r\n"), rest.ptr[i])) {
                buf_put_byte(&link, rest.ptr[i]);
            }
        }
        str l = buf_str(&link);
        if (end < rest.len && (starts_with(l, STR("https://")) || starts_with(l, STR("mailto:"))) && l.len < 2000 &&
            tmail_usable_link(l)) {
            push_buf(out, l, a);
        }
        rest = str_slice(rest, end, rest.len - end);
    }
    buf_drop(&link);
}

// The bodies of kind want (text or HTML), joined by an empty line; false when that's only spaces.
static bool joined_bodies(const struct tmail_mime *m, const struct tmail_sizes *bodies, bool html, struct buf *out,
                          bool *flowed) {
    const struct tmail_mime_message *msg = &m->messages.items[m->top];
    bool any = false;
    for (size_t i = 0; i < bodies->len; i++) {
        const struct tmail_mime_part *part = &msg->parts.items[bodies->items[i]];
        if ((part->kind == tmail_mime_kind_html) != html) {
            continue;
        }
        str text;
        if (!tmail_mime_text_contents(m, part, &text)) {
            continue;
        }
        if (flowed != nullptr) {
            struct buf format;
            buf_init(&format, alloc_heap());
            if (header_attr(msg->raw, part, STR("content-type"), STR("format"), &format) &&
                format.len == 6 && starts_with_ascii_nocase(buf_str(&format), STR("flowed"))) {
                *flowed = true;
            }
            buf_drop(&format);
        }
        if (any) {
            buf_put(out, STR("\n\n"));
        }
        buf_put(out, text);
        any = true;
    }
    if (tmail_trim(buf_str(out)).len == 0) {
        buf_clear(out);
        return false;
    }
    return true;
}

bool tmail_parse(str raw, struct tmail_parsed *out, struct allocator *a) {
    tmail_parsed_init(out, a);
    struct tmail_mime m;
    if (!tmail_mime_parse(raw, false, &m, alloc_heap())) {
        return false;
    }
    const struct tmail_mime_message *msg = &m.messages.items[m.top];
    out->has_text = joined_bodies(&m, &msg->text_body, false, &out->text, &out->flowed);
    out->has_html = joined_bodies(&m, &msg->html_body, true, &out->html, nullptr);
    struct buf mime;
    buf_init(&mime, alloc_heap());
    for (size_t i = 0; i < msg->attachments.len && i < 500; i++) {
        const struct tmail_mime_part *part = &msg->parts.items[msg->attachments.items[i]];
        buf_clear(&mime);
        mime_of(msg->raw, part, &mime);
        struct tmail_attachment *at = DECL_PUSH(out->attachments, a);
        at->index = (uint32_t)i;
        buf_init(&at->name, a);
        buf_init(&at->mime, a);
        part_name(msg->raw, part, buf_str(&mime), &at->name);
        tmail_one_line(buf_str(&mime), 100, &at->mime);
        at->size = tmail_mime_contents(&m, part).len;
    }
    buf_drop(&mime);
    struct tmail_bufs links = {0};
    unsubscribe_links(&m, &links, alloc_heap());
    if (links.len > 0) {
        buf_put(&out->unsubscribe, buf_str(&links.items[0]));
        out->has_unsubscribe = true;
    }
    tmail_bufs_drop(&links);
    summary_of(&m, &out->summary);
    addrs_of(&m, STR("from"), &out->from, a);
    addrs_of(&m, STR("reply-to"), &out->reply_to, a);
    addrs_of(&m, STR("to"), &out->to, a);
    addrs_of(&m, STR("cc"), &out->cc, a);
    tmail_mime_drop(&m);
    return true;
}

void tmail_unsubscribe_drop(struct tmail_unsubscribe *u) {
    buf_drop(&u->https);
    buf_drop(&u->mailto);
}

void tmail_unsubscribe_of(str raw, struct tmail_unsubscribe *out, struct allocator *a) {
    *out = (struct tmail_unsubscribe){0};
    buf_init(&out->https, a);
    buf_init(&out->mailto, a);
    size_t end = raw.len;
    bool found = false;
    for (size_t i = 0; i + 4 <= raw.len && !found; i++) {
        if (str_eq(str_slice(raw, i, 4), STR("\r\n\r\n"))) {
            end = i + 2;
            found = true;
        }
    }
    for (size_t i = 0; i + 2 <= raw.len && !found; i++) {
        if (str_eq(str_slice(raw, i, 2), STR("\n\n"))) {
            end = i + 2;
            found = true;
        }
    }
    struct tmail_mime m;
    if (!tmail_mime_parse(str_slice(raw, 0, end), true, &m, alloc_heap())) {
        return;
    }
    struct tmail_bufs links = {0};
    unsubscribe_links(&m, &links, alloc_heap());
    for (size_t i = 0; i < links.len; i++) {
        str link = buf_str(&links.items[i]);
        if (!out->has_https && starts_with(link, STR("https://"))) {
            buf_put(&out->https, link);
            out->has_https = true;
        }
        if (!out->has_mailto && starts_with(link, STR("mailto:"))) {
            buf_put(&out->mailto, link);
            out->has_mailto = true;
        }
    }
    tmail_bufs_drop(&links);
    const struct tmail_mime_header *h = tmail_mime_header(top_part(&m), top_raw(&m), STR("list-unsubscribe-post"));
    out->one_click = h != nullptr && str_eq(tmail_trim(tmail_mime_header_raw(h, top_raw(&m))), STR(TMAIL_ONE_CLICK));
    tmail_mime_drop(&m);
}

bool tmail_attachment_in(const struct tmail_mime *m, uint32_t index, struct buf *name, struct buf *data) {
    const struct tmail_mime_message *msg = &m->messages.items[m->top];
    if (index >= msg->attachments.len) {
        return false;
    }
    const struct tmail_mime_part *part = &msg->parts.items[msg->attachments.items[index]];
    struct buf mime;
    buf_init(&mime, alloc_heap());
    mime_of(msg->raw, part, &mime);
    part_name(msg->raw, part, buf_str(&mime), name);
    buf_drop(&mime);
    buf_put(data, tmail_mime_contents(m, part));
    return true;
}

bool tmail_attachment(str raw, uint32_t index, struct buf *name, struct buf *data) {
    struct tmail_mime m;
    if (!tmail_mime_parse(raw, false, &m, alloc_heap())) {
        return false;
    }
    bool got = tmail_attachment_in(&m, index, name, data);
    tmail_mime_drop(&m);
    return got;
}

// ---- file names ---------------------------------------------------------------------------------

// The stem (upper case) is one of the names Windows gives a device: CON, NUL, COM1, LPT² and so on.
static bool device_name(str stem) {
    static const char *const names[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (str_eq(stem, str_from(names[i]))) {
            return true;
        }
    }
    if (!starts_with(stem, STR("COM")) && !starts_with(stem, STR("LPT"))) {
        return false;
    }
    str n = str_slice(stem, 3, stem.len - 3);
    size_t at = 0;
    if (n.len == 0) {
        return false;
    }
    uint32_t c = utf8_next(n, &at);
    return at == n.len && ((c >= '0' && c <= '9') || c == 0xB9 || c == 0xB2 || c == 0xB3);
}

void tmail_safe_file_name(str name, struct buf *out) {
    size_t base_at = 0;
    for (size_t i = 0; i < name.len; i++) {
        if (name.ptr[i] == '/' || name.ptr[i] == '\\') {
            base_at = i + 1;
        }
    }
    struct buf line;
    buf_init(&line, alloc_heap());
    tmail_one_line(str_slice(name, base_at, name.len - base_at), 400, &line);
    for (size_t i = 0; i < line.len; i++) {
        if (contains_byte(STR(":*?\"<>|"), line.ptr[i])) {
            line.ptr[i] = '_';
        }
    }
    str cleaned = trim_bytes(buf_str(&line), STR(". "));
    size_t dot = 0;
    while (dot < cleaned.len && cleaned.ptr[dot] != '.') {
        dot++;
    }
    // Windows takes a device name before the first dot, trailing spaces and dots dropped.
    str stem_raw = str_slice(cleaned, 0, dot);
    size_t stem_end = stem_raw.len;
    while (stem_end > 0 && (stem_raw.ptr[stem_end - 1] == ' ' || stem_raw.ptr[stem_end - 1] == '.')) {
        stem_end--;
    }
    struct buf stem;
    buf_init(&stem, alloc_heap());
    for (size_t i = 0; i < stem_end; i++) {
        buf_put_byte(&stem, ascii_upper(stem_raw.ptr[i]));
    }
    struct buf safe;
    buf_init(&safe, alloc_heap());
    if (cleaned.len == 0 || device_name(buf_str(&stem))) {
        struct buf named;
        buf_init(&named, alloc_heap());
        buf_put(&named, STR("attachment "));
        buf_put(&named, cleaned);
        buf_put(&safe, tmail_trim(buf_str(&named)));
        buf_drop(&named);
    } else {
        buf_put(&safe, cleaned);
    }
    str s = buf_str(&safe);
    if (char_count(s) > 120) {
        str ext = STR("");
        for (size_t i = s.len; i > 0; i--) {
            if (s.ptr[i - 1] == '.') {
                str after = str_slice(s, i, s.len - i);
                if (char_count(after) <= 10) {
                    ext = str_slice(s, i - 1, s.len - (i - 1));
                }
                break;
            }
        }
        str head = utf8_prefix(s, 120 - char_count(ext));
        while (ext.len == 0 && head.len > 0 && contains_byte(STR(". "), head.ptr[head.len - 1])) {
            head.len--;
        }
        buf_put(out, head);
        buf_put(out, ext);
    } else {
        buf_put(out, s);
    }
    buf_drop(&safe);
    buf_drop(&stem);
    buf_drop(&line);
}

// ---- bodies laid out ----------------------------------------------------------------------------

bool tmail_role_eq(struct tmail_role x, struct tmail_role y) {
    return x.kind == y.kind && x.n == y.n;
}

static struct tmail_role role_of(enum tmail_role_kind kind) {
    return (struct tmail_role){.kind = kind, .n = 0};
}

void tmail_body_init(struct tmail_body *b, struct allocator *a) {
    *b = (struct tmail_body){.a = a};
}

static void segs_drop(struct tmail_segs *line) {
    for (size_t i = 0; i < line->len; i++) {
        buf_drop(&line->items[i].text);
    }
    if (line->a != nullptr) {
        ALLOC_DROP(line->a, line->items, line->cap);
    }
    *line = (struct tmail_segs){0};
}

static void lines_drop(struct tmail_body_lines *lines) {
    for (size_t i = 0; i < lines->len; i++) {
        segs_drop(&lines->items[i]);
    }
    if (lines->a != nullptr) {
        ALLOC_DROP(lines->a, lines->items, lines->cap);
    }
    *lines = (struct tmail_body_lines){0};
}

void tmail_body_drop(struct tmail_body *b) {
    lines_drop(&b->lines);
    tmail_bufs_drop(&b->links);
}

void tmail_body_line(const struct tmail_body *b, size_t i, struct buf *out) {
    const struct tmail_segs *line = &b->lines.items[i];
    for (size_t k = 0; k < line->len; k++) {
        buf_put(out, buf_str(&line->items[k].text));
    }
}

static struct tmail_segs *new_line(struct tmail_body *b) {
    struct tmail_segs *line = DECL_PUSH(b->lines, b->a);
    *line = (struct tmail_segs){0};
    return line;
}

static void push_seg(struct tmail_body *b, struct tmail_segs *line, str text, struct tmail_role role) {
    struct tmail_seg *seg = DECL_PUSH(*line, b->a);
    buf_init(&seg->text, b->a);
    buf_put(&seg->text, text);
    seg->role = role;
}

static void note_line(struct tmail_body *b, str text) {
    push_seg(b, new_line(b), text, role_of(tmail_role_note));
}

// The number of link url; false past TMAIL_MAX_LINKS.
static bool body_link(struct tmail_body *b, str url, size_t *n) {
    for (size_t i = 0; i < b->links.len; i++) {
        if (str_eq(buf_str(&b->links.items[i]), url)) {
            *n = i;
            return true;
        }
    }
    if (b->links.len >= TMAIL_MAX_LINKS) {
        return false;
    }
    push_buf(&b->links, url, b->a);
    *n = b->links.len - 1;
    return true;
}

void tmail_body_link_text(const struct tmail_body *b, size_t n, struct buf *out) {
    struct tmail_strs pieces = {0};
    struct tmail_role link = {.kind = tmail_role_link, .n = n};
    size_t bytes = 0; // 60 columns are said, so a link over a whole message isn't read to its end
    for (size_t i = 0; i < b->lines.len && bytes < TMAIL_MAX_LINK; i++) {
        const struct tmail_segs *line = &b->lines.items[i];
        for (size_t k = 0; k < line->len && bytes < TMAIL_MAX_LINK; k++) {
            if (!tmail_role_eq(line->items[k].role, link)) {
                continue;
            }
            // html2text marks headings with #: not part of what it says.
            str piece = tmail_trim(buf_str(&line->items[k].text));
            size_t skip = 0;
            while (skip < piece.len && (piece.ptr[skip] == '#' || piece.ptr[skip] == ' ')) {
                skip++;
            }
            piece = tmail_trim(str_slice(piece, skip, piece.len - skip));
            bool seen = false;
            for (size_t p = 0; p < pieces.len && !seen; p++) {
                seen = str_eq(pieces.items[p], piece);
            }
            if (piece.len > 0 && !seen) {
                *DECL_PUSH(pieces, alloc_heap()) = piece;
                bytes += piece.len;
            }
        }
    }
    struct buf joined;
    buf_init(&joined, alloc_heap());
    for (size_t p = 0; p < pieces.len; p++) {
        if (p > 0) {
            buf_put_byte(&joined, ' ');
        }
        buf_put(&joined, pieces.items[p]);
    }
    struct buf said;
    buf_init(&said, alloc_heap());
    tmail_one_line(buf_str(&joined), 60, &said);
    struct buf lower;
    buf_init(&lower, alloc_heap());
    tmail_to_lower(buf_str(&said), &lower);
    str s = buf_str(&said);
    str l = buf_str(&lower);
    bool looks_like_address = contains(l, STR("://")) || starts_with(l, STR("www.")) ||
                              starts_with(l, STR("mailto:")) ||
                              (!contains_byte(s, ' ') && (contains_byte(s, '.') || contains_byte(s, '@')));
    if (!looks_like_address) {
        buf_put(out, s);
    }
    buf_drop(&lower);
    buf_drop(&said);
    buf_drop(&joined);
    tmail_strs_drop(&pieces);
}

// ---- links --------------------------------------------------------------------------------------

bool tmail_usable_link(str url) {
    if (!(starts_with_ascii_nocase(url, STR("https://")) || starts_with_ascii_nocase(url, STR("http://")) ||
          starts_with_ascii_nocase(url, STR("mailto:"))) ||
        url.len > TMAIL_MAX_LINK) {
        return false;
    }
    size_t at = 0;
    while (at < url.len) {
        uint32_t c = utf8_next(url, &at);
        if (tmail_is_whitespace(c) || tmail_is_control(c) || tmail_is_hidden(c)) {
            return false;
        }
    }
    return true;
}

// The character before byte i of text is a letter or digit.
static bool after_alphanumeric(str text, size_t i) {
    size_t start = i;
    while (start > 0 && i - start < 4) {
        start--;
        if (((unsigned char)text.ptr[start] & 0xC0) != 0x80) {
            break;
        }
    }
    size_t at = start;
    return tmail_is_alphanumeric(utf8_next(text, &at));
}

bool tmail_find_url(str text, size_t *start, size_t *end) {
    static const char *const schemes[] = {"https://", "http://", "mailto:"};
    size_t i = 0;
    while (i < text.len) {
        str scheme = STR("");
        for (size_t s = 0; s < 3 && scheme.len == 0; s++) {
            if (starts_with_ascii_nocase(str_slice(text, i, text.len - i), str_from(schemes[s]))) {
                scheme = str_from(schemes[s]);
            }
        }
        // Not in the middle of a word ("xhttp://").
        if (scheme.len == 0 || (i > 0 && after_alphanumeric(text, i))) {
            i++;
            continue;
        }
        str tail = str_slice(text, i, text.len - i);
        size_t stop = tail.len;
        size_t at = 0;
        while (at < tail.len) {
            size_t here = at;
            uint32_t c = utf8_next(tail, &at);
            if (tmail_is_whitespace(c) || c == '<' || c == '>' || c == '"' || c == '`') {
                stop = here;
                break;
            }
        }
        if (stop > TMAIL_MAX_LINK) {
            i += stop;
            continue;
        }
        // Punctuation that ends a sentence isn't part of the link, nor is a closing bracket the
        // link didn't open. Brackets are counted once.
        size_t open[3] = {0};
        size_t close[3] = {0};
        for (size_t k = 0; k < stop; k++) {
            switch (tail.ptr[k]) {
            case '(':
                open[0]++;
                break;
            case '[':
                open[1]++;
                break;
            case '{':
                open[2]++;
                break;
            case ')':
                close[0]++;
                break;
            case ']':
                close[1]++;
                break;
            case '}':
                close[2]++;
                break;
            default:
                break;
            }
        }
        while (stop > 0) {
            char last = tail.ptr[stop - 1];
            int bracket = last == ')' ? 0 : last == ']' ? 1 : last == '}' ? 2 : -1;
            bool drop = bracket >= 0 ? open[bracket] < close[bracket] : contains_byte(STR(".,;:!?'"), last);
            if (!drop) {
                break;
            }
            if (bracket >= 0) {
                close[bracket]--;
            }
            stop--;
        }
        if (stop > scheme.len) {
            *start = i;
            *end = i + stop;
            return true;
        }
        i += scheme.len;
    }
    return false;
}

// ---- plain text ---------------------------------------------------------------------------------

// Flowed text quotes with > and no spaces between them: the depth (at most 9) and where the rest
// starts.
static size_t quote_depth_strict(str line, size_t *rest) {
    size_t depth = 0;
    while (depth < line.len && line.ptr[depth] == '>') {
        depth++;
    }
    *rest = depth;
    return depth > 9 ? 9 : depth;
}

// How deep line is quoted (>, > >, >>), at most 9, and where the rest of it starts.
static size_t quote_depth(str line, size_t *rest) {
    size_t depth = 0;
    size_t at = 0;
    for (;;) {
        size_t trimmed = at;
        while (trimmed < line.len && line.ptr[trimmed] == ' ') {
            trimmed++;
        }
        // At most a few spaces before a >: deeper is indented text.
        if (trimmed - at > 3 || trimmed >= line.len || line.ptr[trimmed] != '>') {
            break;
        }
        if (depth < 255) {
            depth++;
        }
        at = trimmed + 1;
    }
    if (depth > 0 && at < line.len && line.ptr[at] == ' ') {
        at++;
    }
    *rest = at;
    return depth > 9 ? 9 : depth;
}

static void requote(size_t depth, str text, struct tmail_bufs *out) {
    struct buf line;
    buf_init(&line, alloc_heap());
    if (depth > 0) {
        for (size_t i = 0; i < depth; i++) {
            buf_put_byte(&line, '>');
        }
        buf_put_byte(&line, ' ');
    }
    buf_put(&line, text);
    push_buf(out, buf_str(&line), alloc_heap());
    buf_drop(&line);
}

// RFC 3676 format=flowed: a line ending in a space goes on in the next (unless it's the signature
// line), and a leading space was stuffed.
static void unflow(str text, struct tmail_bufs *out) {
    bool open = false;
    size_t open_depth = 0;
    struct buf acc;
    buf_init(&acc, alloc_heap());
    size_t at = 0;
    str raw;
    while (next_line(text, &at, &raw)) {
        size_t from = 0;
        size_t depth = quote_depth_strict(raw, &from);
        str rest = str_slice(raw, from, raw.len - from);
        if (rest.len > 0 && rest.ptr[0] == ' ') {
            rest = str_slice(rest, 1, rest.len - 1);
        }
        bool soft = ends_with(rest, STR(" ")) && !str_eq(rest, STR("-- "));
        if (open && open_depth == depth) {
            buf_put(&acc, rest);
            if (!soft) {
                requote(depth, buf_str(&acc), out);
                buf_clear(&acc);
                open = false;
            }
            continue;
        }
        if (open) {
            requote(open_depth, buf_str(&acc), out);
            buf_clear(&acc);
            open = false;
        }
        if (soft) {
            open = true;
            open_depth = depth;
            buf_put(&acc, rest);
        } else {
            requote(depth, rest, out);
        }
    }
    if (open) {
        requote(open_depth, buf_str(&acc), out);
    }
    buf_drop(&acc);
}

// A link found in a line: where it starts and ends, and its number.
struct found_link {
    size_t start;
    size_t end;
    size_t n;
};

struct found_links {
    struct allocator *a;
    struct found_link *items;
    size_t len;
    size_t cap;
};

static void find_urls(str line, struct tmail_body *b, struct found_links *out) {
    size_t at = 0;
    size_t start = 0;
    size_t end = 0;
    while (tmail_find_url(str_slice(line, at, line.len - at), &start, &end)) {
        size_t n = 0;
        if (body_link(b, str_slice(line, at + start, end - start), &n)) {
            *DECL_PUSH(*out, alloc_heap()) = (struct found_link){at + start, at + end, n};
        }
        at += end;
    }
}

// The piece of line from at to end, split where the line's links begin and end; first is the first
// link that may reach it, moved on past those that end before it.
static void split_links(struct tmail_body *b, struct tmail_segs *segs, str line, size_t at, size_t end,
                        const struct found_links *links, size_t *first, struct tmail_role role) {
    size_t pos = at;
    while (*first < links->len && links->items[*first].end <= at) {
        (*first)++;
    }
    for (size_t i = *first; i < links->len; i++) {
        const struct found_link *l = &links->items[i];
        if (l->start >= end) {
            break;
        }
        if (l->end <= pos) {
            continue;
        }
        size_t s = l->start > pos ? l->start : pos;
        size_t e = l->end < end ? l->end : end;
        if (s > pos) {
            push_seg(b, segs, str_slice(line, pos, s - pos), role);
        }
        push_seg(b, segs, str_slice(line, s, e - s), (struct tmail_role){.kind = tmail_role_link, .n = l->n});
        pos = e;
    }
    if (pos < end) {
        push_seg(b, segs, str_slice(line, pos, end - pos), role);
    }
}

static void text_line(struct tmail_body *b, str line, size_t width, struct tmail_strs *wrapped) {
    size_t from = 0;
    size_t depth = quote_depth(line, &from);
    str rest = str_slice(line, from, line.len - from);
    struct tmail_role role = depth > 0 ? (struct tmail_role){.kind = tmail_role_quote, .n = depth}
                                       : role_of(tmail_role_text);
    // The prefix: depth >s and a space.
    size_t prefix_len = depth > 0 ? depth + 1 : 0;
    char prefix[11];
    for (size_t i = 0; i < depth; i++) {
        prefix[i] = '>';
    }
    if (depth > 0) {
        prefix[depth] = ' ';
    }
    size_t room = width > prefix_len ? width - prefix_len : 0;
    if (room < 10) {
        room = 10;
    }
    if (tmail_trim(rest).len == 0) {
        struct tmail_segs *segs = new_line(b);
        if (prefix_len > 0) {
            push_seg(b, segs, (str){prefix, depth}, role);
        }
        return;
    }
    // Links are found in the whole line, then the line is wrapped at spaces only, so a link that
    // wraps stays one link; by the columns the screen draws, so no row runs past the pane.
    struct found_links links = {0};
    find_urls(rest, b, &links);
    tmail_wrap(rest, room, wrapped);
    size_t first = 0;
    size_t prev_end = 0;
    for (size_t k = 0; k < wrapped->len; k++) {
        str piece = wrapped->items[k];
        // Each piece is rest's own: the first at its start, the others after the spaces the line
        // before ended at, or right after it where a word was cut.
        size_t at = 0;
        if (k > 0) {
            at = prev_end;
            while (at < rest.len && rest.ptr[at] == ' ') {
                at++;
            }
        }
        struct tmail_segs *segs = new_line(b);
        if (prefix_len > 0) {
            push_seg(b, segs, (str){prefix, prefix_len}, role);
        }
        split_links(b, segs, rest, at, at + piece.len, &links, &first, role);
        prev_end = at + piece.len;
    }
    if (links.a != nullptr) {
        ALLOC_DROP(links.a, links.items, links.cap);
    }
}

static const char too_long[] = "(the rest of this message is too long to show)";

void tmail_render_text(str source, size_t width, bool flowed, struct tmail_body *out, struct allocator *a) {
    tmail_body_init(out, a);
    str kept = utf8_prefix(source, TMAIL_MAX_TEXT);
    bool cut = kept.len < source.len;
    struct buf cleaned;
    buf_init(&cleaned, alloc_heap());
    {
        struct buf c;
        buf_init(&c, alloc_heap());
        tmail_clean(kept, &c);
        ascii_expand_tabs(&cleaned, buf_str(&c), 4);
        buf_drop(&c);
    }
    struct tmail_bufs lines = {0};
    str text = buf_str(&cleaned);
    if (flowed) {
        unflow(text, &lines);
    } else {
        size_t at = 0;
        str line;
        while (next_line(text, &at, &line)) {
            push_buf(&lines, line, alloc_heap());
        }
    }
    struct tmail_strs wrapped = {0};
    for (size_t i = 0; i < lines.len; i++) {
        text_line(out, buf_str(&lines.items[i]), width, &wrapped);
    }
    tmail_strs_drop(&wrapped);
    tmail_bufs_drop(&lines);
    buf_drop(&cleaned);
    if (cut) {
        note_line(out, STR(too_long));
    }
}

// ---- HTML ---------------------------------------------------------------------------------------

// One name's count of open elements, in too_deep's table.
struct deep_slot {
    size_t at; // the name, in the HTML
    size_t len;
    size_t count;
    bool used;
};

struct deep_table {
    struct deep_slot *slots;
    size_t cap; // a power of two
    size_t used;
};

static uint64_t name_hash(str html, size_t at, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (unsigned char)ascii_lower(html.ptr[at + i])) * 1099511628211ULL;
    }
    return h;
}

static bool same_name(str html, size_t a_at, size_t b_at, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (ascii_lower(html.ptr[a_at + i]) != ascii_lower(html.ptr[b_at + i])) {
            return false;
        }
    }
    return true;
}

static bool name_is(str html, size_t at, size_t len, str name) {
    if (len != name.len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (ascii_lower(html.ptr[at + i]) != name.ptr[i]) {
            return false;
        }
    }
    return true;
}

// The slot of the name at at, len long; added (with a count of 0) when add, else SIZE_MAX.
static size_t deep_find(struct deep_table *t, str html, size_t at, size_t len, bool add) {
    if (add && (t->used + 1) * 2 > t->cap) {
        size_t cap = t->cap == 0 ? 64 : t->cap * 2;
        struct deep_slot *slots = ALLOC_ZEROED(alloc_heap(), struct deep_slot, cap);
        for (size_t i = 0; i < t->cap; i++) {
            if (!t->slots[i].used) {
                continue;
            }
            size_t j = (size_t)name_hash(html, t->slots[i].at, t->slots[i].len) & (cap - 1);
            while (slots[j].used) {
                j = (j + 1) & (cap - 1);
            }
            slots[j] = t->slots[i];
        }
        if (t->slots != nullptr) {
            ALLOC_DROP(alloc_heap(), t->slots, t->cap);
        }
        t->slots = slots;
        t->cap = cap;
    }
    if (t->cap == 0) {
        return SIZE_MAX;
    }
    size_t j = (size_t)name_hash(html, at, len) & (t->cap - 1);
    while (t->slots[j].used) {
        if (t->slots[j].len == len && same_name(html, t->slots[j].at, at, len)) {
            return j;
        }
        j = (j + 1) & (t->cap - 1);
    }
    if (!add) {
        return SIZE_MAX;
    }
    t->slots[j] = (struct deep_slot){.at = at, .len = len, .count = 0, .used = true};
    t->used++;
    return j;
}

static size_t deep_count(struct deep_table *t, str html, str name) {
    // name is lower case ASCII: found by its own bytes, compared as the HTML's are.
    size_t j = SIZE_MAX;
    if (t->cap > 0) {
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < name.len; i++) {
            h = (h ^ (unsigned char)name.ptr[i]) * 1099511628211ULL;
        }
        size_t k = (size_t)h & (t->cap - 1);
        while (t->slots[k].used) {
            if (name_is(html, t->slots[k].at, t->slots[k].len, name)) {
                j = k;
                break;
            }
            k = (k + 1) & (t->cap - 1);
        }
    }
    return j == SIZE_MAX ? 0 : t->slots[j].count;
}

struct deep_open {
    struct allocator *a;
    size_t *items;
    size_t len;
    size_t cap;
};

bool tmail_too_deep(str html) {
    // Elements that have no end (<br>) or whose end is usually left out (<p>, <li>, table cells)
    // don't count, so ordinary mail isn't taken for deep.
    static const char *const loose[] = {"br",     "img", "hr",    "meta",  "link",   "input", "area", "base",
                                        "col",    "embed", "source", "track", "wbr", "param", "p",    "li",
                                        "td",     "th",  "tr",    "option", "dt",   "dd"};
    struct deep_table table = {0};
    struct deep_open open = {0};
    bool deep = false;
    size_t i = 0;
    while (!deep) {
        while (i < html.len && html.ptr[i] != '<') {
            i++;
        }
        if (i >= html.len) {
            break;
        }
        i++;
        bool closing = i < html.len && html.ptr[i] == '/';
        size_t start = closing ? i + 1 : i;
        size_t len = 0;
        while (start + len < html.len) {
            char c = html.ptr[start + len];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
                break;
            }
            len++;
        }
        if (len == 0) {
            continue;
        }
        bool is_loose = false;
        for (size_t k = 0; k < sizeof loose / sizeof loose[0] && !is_loose; k++) {
            is_loose = name_is(html, start, len, str_from(loose[k]));
        }
        if (is_loose) {
            continue;
        }
        if (closing) {
            // A closing tag goes out of the element it closes, and those still open in it; it
            // closes nothing if none is open by that name.
            size_t slot = deep_find(&table, html, start, len, false);
            if (slot != SIZE_MAX && table.slots[slot].count > 0) {
                while (open.len > 0) {
                    size_t last = open.items[open.len - 1];
                    open.len--;
                    table.slots[last].count--;
                    if (last == slot) {
                        break;
                    }
                }
            }
            continue;
        }
        // The tag's end: up to the next > or <.
        size_t e = start;
        while (e < html.len && html.ptr[e] != '>' && html.ptr[e] != '<') {
            e++;
        }
        bool self_closing = e < html.len && e > start && html.ptr[e] == '>' && html.ptr[e - 1] == '/';
        // Only void elements, and those in SVG or MathML, close themselves.
        bool foreign = deep_count(&table, html, STR("svg")) > 0 || deep_count(&table, html, STR("math")) > 0;
        if (self_closing && foreign) {
            continue;
        }
        size_t slot = deep_find(&table, html, start, len, true);
        table.slots[slot].count++;
        *DECL_PUSH(open, alloc_heap()) = slot;
        deep = open.len > TMAIL_MAX_HTML_DEPTH;
    }
    if (open.a != nullptr) {
        ALLOC_DROP(open.a, open.items, open.cap);
    }
    if (table.slots != nullptr) {
        ALLOC_DROP(alloc_heap(), table.slots, table.cap);
    }
    return deep;
}

// HTML without its tags: the fallback for HTML too deep to lay out. Appended.
static void strip_tags(str html, struct buf *out) {
    bool in_tag = false;
    for (size_t i = 0; i < html.len; i++) {
        char c = html.ptr[i];
        if (c == '<') {
            in_tag = true;
        } else if (c == '>') {
            in_tag = false;
        } else if (!in_tag) {
            buf_put_byte(out, c);
        }
    }
}

// What a mark shows as, once it's known.
struct html_shown {
    struct tmail_role role;
    bool known;
};

// The marks' roles, filled in as pieces ask for them, and the last link looked up.
struct html_roles {
    struct html_shown *shown; // by tag
    struct deep_open chain;
    size_t url;
    size_t n;
    bool has_url;
    bool usable;
};

// A piece's role: its marks from the outermost in, each the one it shows as. A mark inside a thousand others is asked
// for by every piece in it, so each is worked out once.
static struct tmail_role html_role(struct tmail_body *b, const struct tmail_html_text *t, size_t tag,
                                   struct html_roles *roles) {
    roles->chain.len = 0;
    size_t top = tag;
    for (; top != TMAIL_HTML_NONE && !roles->shown[top].known; top = t->tags.items[top].parent) {
        *DECL_PUSH(roles->chain, alloc_heap()) = top;
    }
    struct tmail_role role = top != TMAIL_HTML_NONE ? roles->shown[top].role : role_of(tmail_role_text);
    for (size_t k = roles->chain.len; k > 0; k--) {
        size_t at = roles->chain.items[k - 1];
        const struct tmail_html_tag *mark = &t->tags.items[at];
        switch (mark->mark) {
        case tmail_html_mark_link:
            if (!roles->has_url || roles->url != mark->url) {
                str url = buf_str(&t->urls.items[mark->url]);
                roles->usable = tmail_usable_link(url) && body_link(b, url, &roles->n);
                roles->url = mark->url;
                roles->has_url = true;
            }
            if (roles->usable) {
                role = (struct tmail_role){.kind = tmail_role_link, .n = roles->n};
            }
            break;
        case tmail_html_mark_image:
            role = role_of(tmail_role_note);
            break;
        case tmail_html_mark_strong:
            role = role_of(tmail_role_bold);
            break;
        case tmail_html_mark_emphasis:
            role = role_of(tmail_role_italic);
            break;
        case tmail_html_mark_code:
        case tmail_html_mark_preformat:
            role = role_of(tmail_role_code);
            break;
        case tmail_html_mark_strikeout:
            break;
        }
        roles->shown[at] = (struct html_shown){.role = role, .known = true};
    }
    return role;
}

static bool segs_blank(const struct tmail_segs *segs) {
    for (size_t i = 0; i < segs->len; i++) {
        if (tmail_trim(buf_str(&segs->items[i].text)).len > 0) {
            return false;
        }
    }
    return true;
}

void tmail_render_html(str html, size_t width, struct tmail_body *out, struct allocator *a) {
    str kept = utf8_prefix(html, TMAIL_MAX_HTML);
    bool cut = kept.len < html.len;
    if (tmail_too_deep(kept)) {
        struct buf text;
        buf_init(&text, alloc_heap());
        strip_tags(kept, &text);
        tmail_render_text(buf_str(&text), width, false, out, a);
        buf_drop(&text);
        return;
    }
    tmail_body_init(out, a);
    out->from_html = true;
    struct tmail_html_text laid;
    tmail_html_rich(kept, width, &laid, alloc_heap());
    size_t tags = laid.tags.len > 0 ? laid.tags.len : 1;
    struct html_roles roles = {.shown = ALLOC_ZEROED(alloc_heap(), struct html_shown, tags)};
    struct buf cleaned;
    buf_init(&cleaned, alloc_heap());
    struct buf text;
    buf_init(&text, alloc_heap());
    size_t blank = 0;
    for (size_t i = 0; i < laid.lines.len; i++) {
        const struct tmail_html_line *line = &laid.lines.items[i];
        struct tmail_segs segs = {0};
        for (size_t k = 0; k < line->len; k++) {
            buf_clear(&cleaned);
            tmail_clean(buf_str(&line->items[k].text), &cleaned);
            buf_clear(&text);
            for (size_t c = 0; c < cleaned.len; c++) {
                char ch = cleaned.ptr[c];
                if (ch == '\n' || ch == '\r') {
                    buf_put_byte(&text, ' ');
                } else if (ch == '\t') {
                    buf_put(&text, STR("    "));
                } else {
                    buf_put_byte(&text, ch);
                }
            }
            if (text.len == 0) {
                continue;
            }
            struct tmail_role role = html_role(out, &laid, line->items[k].tag, &roles);
            if (segs.len > 0 && tmail_role_eq(segs.items[segs.len - 1].role, role)) {
                buf_put(&segs.items[segs.len - 1].text, buf_str(&text));
            } else {
                push_seg(out, &segs, buf_str(&text), role);
            }
        }
        // Newsletters stack empty rows for spacing: at most one in a row.
        bool empty = segs_blank(&segs);
        blank = empty ? blank + 1 : 0;
        if (blank <= 1 && !(empty && out->lines.len == 0)) {
            struct tmail_segs *kept_line = new_line(out);
            if (empty) {
                segs_drop(&segs);
            } else {
                *kept_line = segs;
            }
        } else {
            segs_drop(&segs);
        }
    }
    buf_drop(&text);
    buf_drop(&cleaned);
    ALLOC_DROP(alloc_heap(), roles.shown, tags);
    if (roles.chain.a != nullptr) {
        ALLOC_DROP(roles.chain.a, roles.chain.items, roles.chain.cap);
    }
    cut = cut || laid.cut;
    tmail_html_text_drop(&laid);
    if (cut) {
        note_line(out, STR(too_long));
    }
}

// Not to be seen: an edge of at most 3 pixels, or left out of what is shown.
static bool picture_is_dot(const struct tmail_html_tree *t, size_t node) {
    static const str edges[] = {STR("width"), STR("height")};
    for (size_t i = 0; i < 2; i++) {
        str edge = {0};
        if (tmail_hnode_attr(t, node, edges[i], &edge) && edge.len > 0 && edge.ptr[0] >= '0' && edge.ptr[0] <= '3' &&
            (edge.len == 1 || edge.ptr[1] < '0' || edge.ptr[1] > '9')) {
            return true;
        }
    }
    str style = {0};
    return tmail_hnode_attr(t, node, STR("style"), &style) &&
           (tmail_holds_like(style, STR("display:none")) || tmail_holds_like(style, STR("display: none")));
}

size_t tmail_pictures(str html) {
    str kept = utf8_prefix(html, TMAIL_MAX_HTML);
    if (tmail_too_deep(kept)) {
        return 0;
    }
    struct tmail_html_tree tree;
    tmail_html_parse(kept, &tree, alloc_heap());
    size_t n = 0;
    for (size_t i = 0; i < tree.len; i++) {
        str from = {0};
        if (tree.items[i].kind == tmail_hkind_element && tmail_hnode_is(&tree, i, STR("img")) &&
            tmail_hnode_attr(&tree, i, STR("src"), &from) && from.len > 0 && !picture_is_dot(&tree, i)) {
            n++;
        }
    }
    tmail_html_tree_drop(&tree);
    return n;
}

void tmail_render(const struct tmail_parsed *p, size_t width, bool prefer_plain, struct tmail_body *out,
                  struct allocator *a) {
    width = width < 20 ? 20 : width > 400 ? 400 : width;
    bool use_html = p->has_html && (!p->has_text || !prefer_plain);
    if (use_html) {
        tmail_render_html(buf_str(&p->html), width, out, a);
    } else if (p->has_text) {
        tmail_render_text(buf_str(&p->text), width, p->flowed, out, a);
    } else {
        tmail_body_init(out, a);
    }
    bool blank = true;
    for (size_t i = 0; i < out->lines.len && blank; i++) {
        blank = segs_blank(&out->lines.items[i]);
    }
    if (blank) {
        lines_drop(&out->lines);
        note_line(out, STR("(no text)"));
    }
}

void tmail_plain_text(const struct tmail_parsed *p, struct buf *out) {
    if (p->has_text) {
        struct buf cleaned;
        buf_init(&cleaned, alloc_heap());
        tmail_clean(utf8_prefix(buf_str(&p->text), TMAIL_MAX_TEXT), &cleaned);
        if (p->flowed) {
            struct tmail_bufs lines = {0};
            unflow(buf_str(&cleaned), &lines);
            for (size_t i = 0; i < lines.len; i++) {
                if (i > 0) {
                    buf_put_byte(out, '\n');
                }
                buf_put(out, buf_str(&lines.items[i]));
            }
            tmail_bufs_drop(&lines);
        } else {
            buf_put(out, buf_str(&cleaned));
        }
        buf_drop(&cleaned);
        return;
    }
    if (!p->has_html) {
        return;
    }
    str html = utf8_prefix(buf_str(&p->html), TMAIL_MAX_HTML);
    struct buf text;
    buf_init(&text, alloc_heap());
    if (tmail_too_deep(html)) {
        strip_tags(html, &text);
    } else {
        tmail_html_plain(html, 76, &text);
    }
    tmail_clean(buf_str(&text), out);
    buf_drop(&text);
}

void tmail_preview_of(str raw, struct buf *out) {
    struct tmail_parsed p;
    if (tmail_parse(raw, &p, alloc_heap())) {
        struct buf text;
        buf_init(&text, alloc_heap());
        tmail_plain_text(&p, &text);
        tmail_preview(buf_str(&text), out);
        buf_drop(&text);
    }
    tmail_parsed_drop(&p);
}

void tmail_archive_made_init(struct tmail_archive_made *m, struct allocator *a) {
    *m = (struct tmail_archive_made){0};
    buf_init(&m->words, a);
    tmail_summary_init(&m->summary, a);
    buf_init(&m->preview, a);
}

void tmail_archive_made_drop(struct tmail_archive_made *m) {
    buf_drop(&m->words);
    tmail_summary_drop(&m->summary);
    buf_drop(&m->preview);
}

void tmail_archive_make(str raw, struct tmail_archive_made *out) {
    struct allocator *a = out->words.a;
    tmail_archive_made_drop(out);
    tmail_archive_made_init(out, a);
    struct tmail_parsed p;
    if (tmail_parse(raw, &p, alloc_heap())) {
        // The session's columns, as its index held them: subject, sender, recipients (To and Cc), body.
        const struct tmail_summary *h = &p.summary;
        buf_put(&out->words, buf_str(&h->subject));
        buf_put_byte(&out->words, '\n');
        buf_put(&out->words, buf_str(&h->from.name));
        buf_put_byte(&out->words, ' ');
        buf_put(&out->words, buf_str(&h->from.addr));
        buf_put_byte(&out->words, '\n');
        buf_put(&out->words, buf_str(&h->to));
        buf_put_byte(&out->words, ' ');
        buf_put(&out->words, buf_str(&h->cc));
        buf_put_byte(&out->words, '\n');
        size_t text = out->words.len;
        tmail_plain_text(&p, &out->words);
        // The preview as a message downloaded has it: from the same text.
        tmail_preview(str_slice(buf_str(&out->words), text, out->words.len - text), &out->preview);
        out->parsed = true;
        buf_put(&out->summary.message_id, buf_str(&h->message_id));
        buf_put(&out->summary.in_reply_to, buf_str(&h->in_reply_to));
        buf_put(&out->summary.references, buf_str(&h->references));
        out->summary.date = h->date;
        buf_put(&out->summary.from.name, buf_str(&h->from.name));
        buf_put(&out->summary.from.addr, buf_str(&h->from.addr));
        buf_put(&out->summary.to, buf_str(&h->to));
        buf_put(&out->summary.cc, buf_str(&h->cc));
        buf_put(&out->summary.subject, buf_str(&h->subject));
        out->summary.attachments = h->attachments;
    }
    tmail_parsed_drop(&p);
}

// s without the whitespace at its end (str::trim_end).
static str trim_end(str s) {
    size_t end = 0;
    size_t at = 0;
    while (at < s.len) {
        if (!tmail_is_whitespace(utf8_next(s, &at))) {
            end = at;
        }
    }
    return str_slice(s, 0, end);
}

void tmail_quote(str text, struct buf *out) {
    str body = trim_end(text);
    size_t at = 0;
    str line;
    while (next_line(body, &at, &line)) {
        if (line.len > 0 && line.ptr[0] == '>') {
            buf_put_byte(out, '>');
        } else {
            buf_put(out, STR("> "));
        }
        buf_put(out, trim_end(line));
        buf_put_byte(out, '\n');
    }
}

// ---- dates and sizes ----------------------------------------------------------------------------

struct civil {
    int64_t year;
    int month; // 1-12
    int day;   // 1-31
    int weekday; // 0 Sunday
    int hour;
    int minute;
};

// Unix seconds as the local zone's date and time (ix/base's calendar, the zone ix/platform's).
static struct civil civil_of(int64_t t) {
    struct date_wall w = date_wall_of((struct date_moment){.unix = t, .offset = platform_utc_offset(t)});
    return (struct civil){
        .year = w.year, .month = w.month, .day = w.day, .weekday = w.weekday, .hour = w.hour, .minute = w.minute};
}

// Past what chrono holds (about 262,000 years either way) there is no date.
static bool in_range(int64_t t) {
    return t > -8000000000000LL && t < 8000000000000LL;
}

void tmail_short_date(int64_t timestamp, int64_t now, struct buf *out) {
    if (timestamp <= 0 || !in_range(timestamp) || !in_range(now)) {
        return;
    }
    struct civil at = civil_of(timestamp);
    struct civil today = civil_of(now);
    if (at.year == today.year && at.month == today.month && at.day == today.day) {
        buf_format(out, "%02d:%02d", at.hour, at.minute);
    } else if (now - timestamp >= 0 && now - timestamp < (int64_t)6 * 86400) {
        buf_format(out, "%.3s %02d:%02d", date_weekday_name(at.weekday).ptr, at.hour, at.minute);
    } else if (at.year == today.year) {
        buf_format(out, "%d %.3s", at.day, date_month_name(at.month).ptr);
    } else {
        buf_format(out, "%04lld-%02d-%02d", (long long)at.year, at.month, at.day);
    }
}

void tmail_long_date(int64_t timestamp, struct buf *out) {
    if (timestamp <= 0 || !in_range(timestamp)) {
        return;
    }
    struct civil at = civil_of(timestamp);
    buf_format(out, "%.3s %d %.3s %04lld %02d:%02d", date_weekday_name(at.weekday).ptr, at.day, date_month_name(at.month).ptr,
               (long long)at.year, at.hour, at.minute);
}

void tmail_day_date(int64_t timestamp, struct buf *out) {
    if (timestamp <= 0 || !in_range(timestamp)) {
        return;
    }
    struct civil at = civil_of(timestamp);
    buf_format(out, "%04lld-%02d-%02d", (long long)at.year, at.month, at.day);
}

void tmail_size_said(size_t bytes, struct buf *out) {
    if (bytes < 1000) {
        buf_format(out, "%zu B", bytes);
    } else if (bytes < 1000000) {
        buf_format(out, "%zu KB", bytes / 1000);
    } else {
        buf_format(out, "%.1f MB", (double)bytes / 1e6);
    }
}
