// Unsubscribing from a mailing list for an AI agent (unsubscribe.rs), the way its message says
// (List-Unsubscribe, RFC 2369): with one click where List-Unsubscribe-Post offers it (RFC 8058),
// else by mail to its one address. A web page to open is left to the user, as is a link tuimail
// won't POST to. tmail.h's section says what's checked and why.
//
// Not as the Rust (ORD-362): the time limit is the connection's own, then what's left of
// TMAIL_UNSUBSCRIBE_MS for the request and its answer, where the Rust's one timeout covered both.
#include "tmail.h"

#include <platform/core.h>

void tmail_unsub_target_drop(struct tmail_unsub_target *t) {
    buf_drop(&t->host);
    buf_drop(&t->path);
}

static bool unsub_eq_ascii_case(str a, str b) {
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        char x = a.ptr[i], y = b.ptr[i];
        x = (char)(x >= 'A' && x <= 'Z' ? x + ('a' - 'A') : x);
        y = (char)(y >= 'A' && y <= 'Z' ? y + ('a' - 'A') : y);
        if (x != y) {
            return false;
        }
    }
    return true;
}

static void unsub_ascii_lower(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        buf_put_byte(out, c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c);
    }
}

static bool unsub_has_any(str s, str chars) {
    for (size_t i = 0; i < s.len; i++) {
        for (size_t k = 0; k < chars.len; k++) {
            if (s.ptr[i] == chars.ptr[k]) {
                return true;
            }
        }
    }
    return false;
}

// Whether host is the site shown names (which keeps a port).
static bool unsub_same_site(str host, str shown) {
    return str_eq(shown, host) ||
           (str_ends_with(shown, STR(":443")) && str_eq(str_slice(shown, 0, shown.len - 4), host));
}

// A host name, not an address: more than one label, none empty, the last starting with a letter
// (0x7f.1 and 2130706433 are addresses to the system's resolver).
static bool unsub_named(str host) {
    size_t labels = 1, from = 0;
    for (size_t i = 0; i <= host.len; i++) {
        if (i == host.len || host.ptr[i] == '.') {
            if (i == from) {
                return false;
            }
            if (i < host.len) {
                labels++;
                from = i + 1;
            }
        }
    }
    char c = host.ptr[from];
    return labels > 1 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
}

static bool unsub_target_host(str url, str authority, struct buf *host) {
    // Browsers read '\' as '/', and '%' decoded: neither in the host.
    if (unsub_has_any(authority, STR("@\\%"))) {
        return false;
    }
    size_t colon = authority.len;
    while (colon > 0 && authority.ptr[colon - 1] != ':') {
        colon--;
    }
    str name = authority;
    if (colon > 0) {
        if (!str_eq(str_slice(authority, colon, authority.len - colon), STR("443"))) {
            return false;
        }
        name = str_slice(authority, 0, colon - 1);
    }
    unsub_ascii_lower(name, host);
    str h = buf_str(host);
    if (!unsub_named(h) || !tmail_valid_host(h) || unsub_has_any(h, STR(":[]")) || tmail_is_local(h) ||
        str_ends_with(h, STR(".localhost"))) {
        return false;
    }
    struct buf shown;
    buf_init(&shown, alloc_heap());
    tmail_link_host(url, &shown);
    bool same = unsub_same_site(h, buf_str(&shown));
    buf_drop(&shown);
    return same;
}

bool tmail_one_click_target(str url, struct tmail_unsub_target *out, struct allocator *a) {
    if (url.len < 8 || !unsub_eq_ascii_case(str_slice(url, 0, 8), STR("https://"))) {
        return false;
    }
    str rest = str_slice(url, 8, url.len - 8);
    size_t end = 0;
    while (end < rest.len && rest.ptr[end] != '/' && rest.ptr[end] != '?' && rest.ptr[end] != '#') {
        end++;
    }
    str authority = str_slice(rest, 0, end);
    rest = str_slice(rest, end, rest.len - end);
    struct buf host;
    buf_init(&host, a);
    if (!unsub_target_host(url, authority, &host)) {
        buf_drop(&host);
        return false;
    }
    str path = str_slice(rest, 0, str_find(rest, STR("#")));
    out->host = host;
    buf_init(&out->path, a);
    if (!str_starts_with(path, STR("/"))) {
        buf_put_byte(&out->path, '/');
    }
    for (size_t i = 0; i < path.len; i++) {
        unsigned char b = (unsigned char)path.ptr[i];
        if (b > 0x20 && b < 0x7f) {
            buf_put_byte(&out->path, (char)b);
        } else {
            buf_format(&out->path, "%%%02X", (unsigned)b);
        }
    }
    return true;
}

bool tmail_unsubscribe_email(str link, struct tmail_draft *draft, struct buf *address, struct allocator *a) {
    if (!tmail_mailto_draft(link, draft, a)) {
        return false;
    }
    struct tmail_addrs addrs;
    struct buf bad;
    buf_init(&bad, alloc_heap());
    bool ok = tmail_parse_addresses(buf_str(&draft->to), &addrs, &bad, alloc_heap()) && addrs.len == 1;
    buf_drop(&bad);
    if (!ok) {
        tmail_addrs_drop(&addrs);
        tmail_draft_drop(draft);
        return false;
    }
    str addr = buf_str(&addrs.items[0].addr);
    buf_clear(&draft->to);
    buf_put(&draft->to, addr);
    if (tmail_trim(buf_str(&draft->subject)).len == 0) {
        buf_clear(&draft->subject);
        buf_put(&draft->subject, STR("unsubscribe"));
    }
    buf_clear(&draft->body);
    buf_put(&draft->body, STR("unsubscribe\n"));
    buf_init(address, a);
    buf_put(address, addr);
    tmail_addrs_drop(&addrs);
    return true;
}

void tmail_unsubscribe_domain(str address, struct buf *out) {
    size_t at = address.len;
    while (at > 0 && address.ptr[at - 1] != '@') {
        at--;
    }
    if (at > 0) {
        unsub_ascii_lower(str_slice(address, at, address.len - at), out);
    }
}

void tmail_unsub_way_of(str raw, struct tmail_unsub_way *out, struct allocator *a) {
    *out = (struct tmail_unsub_way){.kind = tmail_unsub_unsaid};
    buf_init(&out->target.host, a);
    buf_init(&out->target.path, a);
    tmail_draft_init(&out->draft, a);
    buf_init(&out->address, a);
    buf_init(&out->url, a);
    struct tmail_unsubscribe found;
    tmail_unsubscribe_of(raw, &found, alloc_heap());
    struct tmail_unsub_target target;
    struct tmail_draft draft;
    struct buf address;
    if (found.one_click && found.has_https && tmail_one_click_target(buf_str(&found.https), &target, a)) {
        tmail_unsub_target_drop(&out->target);
        out->target = target;
        out->kind = tmail_unsub_one_click;
    } else if (found.has_mailto && tmail_unsubscribe_email(buf_str(&found.mailto), &draft, &address, a)) {
        tmail_draft_drop(&out->draft);
        buf_drop(&out->address);
        out->draft = draft;
        out->address = address;
        out->kind = tmail_unsub_email;
    } else if (found.has_https) {
        buf_put(&out->url, buf_str(&found.https));
        out->kind = tmail_unsub_needs_user;
    } else if (found.has_mailto) {
        out->why = "its unsubscribe address isn't one address";
        out->kind = tmail_unsub_refused;
    }
    tmail_unsubscribe_drop(&found);
}

void tmail_unsub_way_drop(struct tmail_unsub_way *w) {
    tmail_unsub_target_drop(&w->target);
    tmail_draft_drop(&w->draft);
    buf_drop(&w->address);
    buf_drop(&w->url);
}

enum status tmail_one_click(const struct tmail_unsub_target *target, struct tmail_err *err) {
    str host = buf_str(&target->host);
    uint64_t deadline = platform_timer_ms() + TMAIL_UNSUBSCRIBE_MS;
    struct netclient_tls_trust *trust = nullptr;
    if (tmail_tls_trust(STR(""), &trust, err) != status_ok) {
        return status_failed;
    }
    struct tmail_endpoint e = {.host = host, .port = 443, .security = tmail_security_tls, .trust = trust};
    struct tmail_conn *conn = nullptr;
    if (tmail_connect(&e, tmail_way_unsubscribe, &conn, err) != status_ok) {
        netclient_tls_trust_free(trust);
        return status_failed;
    }
    uint64_t now = platform_timer_ms();
    uint16_t status = 0;
    enum status st = status_failed;
    if (now >= deadline) {
        tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer in time", (int)host.len, host.ptr);
    } else {
        st = tmail_http_post_for_status(tmail_conn_io(conn), host, buf_str(&target->path), STR(TMAIL_ONE_CLICK),
                                        deadline - now, &status, err);
        if (st != status_ok && err->class.kind == tmail_class_timeout) {
            tmail_fail(err, TMAIL_CLASS(timeout), "%.*s didn't answer in time", (int)host.len, host.ptr);
        }
    }
    tmail_conn_close(conn);
    netclient_tls_trust_free(trust);
    if (st != status_ok) {
        return status_failed;
    }
    if (status >= 200 && status <= 299) {
        return status_ok;
    }
    struct tmail_class class = tmail_class_number(tmail_class_http, status);
    if (status >= 300 && status <= 399) {
        tmail_fail(err, class, "%.*s answered with a redirect (HTTP %u), which isn't followed", (int)host.len,
                   host.ptr, (unsigned)status);
    } else {
        tmail_fail(err, class, "%.*s answered HTTP %u", (int)host.len, host.ptr, (unsigned)status);
    }
    return status_failed;
}
