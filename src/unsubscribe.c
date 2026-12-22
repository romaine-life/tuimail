// Unsubscribing from a mailing list for an AI agent (unsubscribe.rs), the way its message says
// (List-Unsubscribe, RFC 2369): with one click where List-Unsubscribe-Post offers it (RFC 8058),
// else by mail to its one address. A web page to open is left to the user, as is a link tuimail
// won't POST to. tmail.h's section says what's checked and why.
#include "base/ascii.h"
#include "tmail.h"

#include <platform/core.h>
#include <platform/ipc.h>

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

// Names the house and its PCs go by, or that no public site has.
static bool unsub_of_a_house(str host) {
    static const char *const ends[] = {"localhost", "local", "internal",      "lan",   "home",
                                       "corp",      "home.arpa", "ts.net", "romaine.life"};
    for (size_t i = 0; i < sizeof ends / sizeof ends[0]; i++) {
        str end = str_from(ends[i]);
        if (str_ends_with(host, end) && (host.len == end.len || host.ptr[host.len - end.len - 1] == '.')) {
            return true;
        }
    }
    return false;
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
    ascii_to_lower(host, name);
    str h = buf_str(host);
    if (!unsub_named(h) || !tmail_valid_host(h) || unsub_has_any(h, STR(":[]")) || tmail_is_local(h) ||
        unsub_of_a_house(h)) {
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
        ascii_to_lower(out, str_slice(address, at, address.len - at));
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

bool tmail_public_ipv4(str ip) {
    uint32_t v = 0;
    size_t at = 0;
    for (unsigned part = 0; part < 4; part++) {
        uint32_t n = 0;
        size_t from = at;
        while (at < ip.len && at - from < 3 && ip.ptr[at] >= '0' && ip.ptr[at] <= '9') {
            n = (n * 10) + (uint32_t)(ip.ptr[at++] - '0');
        }
        bool dot = at < ip.len && ip.ptr[at] == '.';
        if (at == from || n > 255 || dot != (part < 3)) {
            return false;
        }
        at += dot;
        v = (v << 8U) | n;
    }
    // What IANA keeps from the internet at large: this network, private ones, carriers' (the tailnet's), this computer,
    // the link's, the protocols', documentation's, benchmarks', and all from multicast up.
    static const struct {
        uint32_t net;
        unsigned bits;
    } kept[] = {{0x00000000, 8},  {0x0a000000, 8},  {0x64400000, 10}, {0x7f000000, 8},  {0xa9fe0000, 16},
                {0xac100000, 12}, {0xc0000000, 24}, {0xc0000200, 24}, {0xc0586300, 24}, {0xc0a80000, 16},
                {0xc6120000, 15}, {0xc6336400, 24}, {0xcb007100, 24}, {0xe0000000, 3}};
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        if ((v ^ kept[i].net) >> (32 - kept[i].bits) == 0) {
            return false;
        }
    }
    return at == ip.len;
}

// The address host is asked at: its first IPv4 one, when all of those are the internet's. Its IPv6 ones aren't used, as
// nothing tells the house's own from others'.
STATUS static enum status unsub_address(str host, struct buf *out, struct tmail_err *err) {
    struct platform_buf_list found = {0};
    enum platform_lookup_failure why = platform_lookup_other;
    struct error e;
    if (platform_net_lookup(host, &found, &why, &e) != status_ok) {
        tmail_fail(err, TMAIL_CLASS(other), "%.*s can't be found: %s", (int)host.len, host.ptr, e.text);
        platform_buf_list_drop(&found);
        return status_failed;
    }
    bool ok = true;
    for (size_t i = 0; i < found.len; i++) {
        str ip = buf_str(&found.items[i]);
        if (str_find(ip, STR(":")) < ip.len) {
            continue;
        }
        ok = ok && tmail_public_ipv4(ip);
        if (out->len == 0) {
            buf_put(out, ip);
        }
    }
    platform_buf_list_drop(&found);
    if (!ok || out->len == 0) {
        tmail_fail(err, TMAIL_CLASS(other),
                   ok ? "%.*s has no IPv4 address" : "%.*s isn't on the internet: its address is a private one",
                   (int)host.len, host.ptr);
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status unsub_connect(str host, const struct tmail_one_click_way *way, struct tmail_conn **conn,
                                        struct tmail_err *err) {
    struct tmail_endpoint e = {.host = host, .port = 443, .security = tmail_security_tls};
    struct netclient_tls_trust *trust = nullptr;
    struct buf at;
    buf_init(&at, alloc_heap());
    enum status st = status_ok;
    if (way->to != nullptr) {
        e = *way->to;
    } else {
        st = unsub_address(host, &at, err);
        st = st == status_ok ? tmail_tls_trust(STR(""), &trust, err) : st;
        e.at = buf_str(&at);
        e.trust = trust;
    }
    e.using = way->using;
    e.ctx = way->using_ctx;
    st = st == status_ok ? tmail_connect(&e, tmail_way_unsubscribe, conn, err) : st;
    netclient_tls_trust_free(trust);
    buf_drop(&at);
    return st;
}

enum status tmail_one_click(const struct tmail_unsub_target *target, const struct tmail_one_click_way *way,
                            bool *answered, struct tmail_err *err) {
    str host = buf_str(&target->host);
    *answered = false;
    struct tmail_conn *conn = nullptr;
    if (unsub_connect(host, way, &conn, err) != status_ok) {
        return status_failed;
    }
    if (!way->begin(way->begin_ctx)) {
        tmail_fail(err, TMAIL_CLASS(other), "it can't be asked now");
        tmail_conn_close(conn);
        return status_failed;
    }
    uint16_t status = 0;
    enum status st = tmail_http_post_for_status(tmail_conn_io(conn), host, buf_str(&target->path), STR(TMAIL_ONE_CLICK),
                                                TMAIL_UNSUBSCRIBE_MS, &status, err);
    tmail_conn_close(conn);
    if (st != status_ok) {
        return status_failed;
    }
    *answered = true;
    if (status >= 200 && status <= 299) {
        return status_ok;
    }
    struct tmail_class class = tmail_class_number(tmail_class_http, status);
    if (status >= 300 && status <= 399) {
        tmail_fail(err, class, "%.*s answered with a redirect (HTTP %u), which isn't followed", (int)host.len, host.ptr,
                   (unsigned)status);
    } else {
        tmail_fail(err, class, "%.*s answered HTTP %u", (int)host.len, host.ptr, (unsigned)status);
    }
    return status_failed;
}
