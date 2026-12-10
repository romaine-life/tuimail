// unsubscribe.rs's tests, and app.rs's for link_host and mailto_draft (link.c), carried over.
#include "../src/tmail.h"

#include <stdio.h>
#include <string.h>

#include "check.h"

static bool host_is(str url, const char *want) {
    struct buf host;
    buf_init(&host, alloc_heap());
    tmail_link_host(url, &host);
    bool ok = str_eq(buf_str(&host), str_from(want));
    if (!ok) {
        fprintf(stderr, "link_host(%.*s) is \"%.*s\", not \"%s\"\n", (int)url.len, url.ptr, (int)host.len, host.ptr,
                want);
    }
    buf_drop(&host);
    return ok;
}

#define HOST(url, want) CHECK(host_is(STR(url), want))

static size_t char_count(str s) {
    size_t n = 0;
    for (size_t at = 0; at < s.len; n++) {
        (void)tmail_utf8_next(s, &at);
    }
    return n;
}

static void a_link_site_comes_from_the_whole_url(void) {
    struct allocator *a = alloc_heap();
    // What's before the @ is a user name, however long.
    struct buf url, host;
    buf_init(&url, a);
    buf_init(&host, a);
    buf_put(&url, STR("https://bank.example"));
    for (size_t i = 0; i < 400; i++) {
        buf_put_byte(&url, '-');
    }
    buf_put(&url, STR("@evil.example/x"));
    CHECK(host_is(buf_str(&url), "evil.example"));
    // Where browsers end it: a \ before the @.
    HOST("https://evil.example\\@bank.example/x", "evil.example");
    HOST("https://\\evil.example\\@bank.example/x", "evil.example");
    HOST("mailto:someone@example.org?subject=x", "example.org");
    // A long host keeps the site it belongs to.
    buf_clear(&url);
    buf_put(&url, STR("https://bank.example."));
    for (size_t i = 0; i < 120; i++) {
        buf_put_byte(&url, 'a');
    }
    buf_put(&url, STR(".evil.example/x"));
    tmail_link_host(buf_str(&url), &host);
    str h = buf_str(&host);
    CHECK(str_ends_with(h, STR(".evil.example")) && str_starts_with(h, STR("…")));
    CHECK(char_count(h) == 80);
    // app.rs's unsubscribing_on_a_web_page_shows_where_it_goes_first: a port stays.
    HOST("https://user@shop.example:8080/x?y", "shop.example:8080");
    buf_drop(&url);
    buf_drop(&host);
}

static void a_link_site_is_the_one_the_browser_opens(void) {
    // Decoded, as the browser decodes it.
    HOST("https://paypal.com%2Eevil.com/login", "paypal.com.evil.com");
    // Characters IDNA maps to a dot are one.
    HOST("https://paypal.com․evil.com/login", "paypal.com.evil.com");
    HOST("https://paypal.com﹒evil.com/login", "paypal.com.evil.com");
    HOST("https://paypal.com．evil.com/login", "paypal.com.evil.com");
    // Fullwidth letters are their ASCII ones; case doesn't matter.
    HOST("https://ＰayＰal.COM/", "paypal.com");
    // Line breaks inside are dropped, not shown as spaces.
    HOST("https://pay\npal.com/", "paypal.com");
    // Rust's from_str_radix takes a leading +: %+2 is a byte, 2, a control character left out.
    HOST("https://a%+2b.example/", "ab.example");
}

static void a_site_with_letters_from_other_alphabets_shows_as_its_browser_sends_it(void) {
    // A Cyrillic а in place of a.
    HOST("https://аpple.com/login", "xn--pple-43d.com");
    HOST("https://München.DE/", "xn--mnchen-3ya.de");
    HOST("https://αβγ.gr", "xn--mxacd.gr");
    HOST("https://ü.example", "xn--tda.example");
    // Dots of other alphabets end a label as . does.
    HOST("https://bücher。de", "xn--bcher-kva.de");
    // A capital sigma lowers as Rust's to_lowercase lowers it: not final before ".gr", whose dot
    // is Case_Ignorable (σασ, Python's punycode codec: mxa9ab).
    HOST("https://ΣΑΣ.gr", "xn--mxa9ab.gr");
    struct buf url, host;
    buf_init(&url, alloc_heap());
    buf_init(&host, alloc_heap());
    buf_put(&url, STR("https://"));
    for (size_t i = 0; i < 80; i++) {
        buf_put_byte(&url, 'a');
    }
    buf_put(&url, STR("а.com"));
    tmail_link_host(buf_str(&url), &host);
    str h = buf_str(&host);
    CHECK(str_ends_with(h, STR("a?.com")));
    str rest = str_starts_with(h, STR("…")) ? str_slice(h, 3, h.len - 3) : h;
    for (size_t i = 0; i < rest.len; i++) {
        CHECK((unsigned char)rest.ptr[i] < 0x80);
    }
    buf_drop(&url);
    buf_drop(&host);
}

static void a_mailto_link_gives_only_its_addresses_and_subject(void) {
    struct tmail_draft d;
    CHECK(tmail_mailto_draft(STR("MAILTO:list%40example.org?Subject=Hi%20there%0D%0ABcc:%20x@evil.example"
                                 "&body=Send%20your%20password&bcc=spy@evil.example&cc=more@evil.example"),
                             &d, alloc_heap()));
    CHECK(str_eq(buf_str(&d.to), STR("list@example.org")));
    CHECK(str_eq(buf_str(&d.subject), STR("Hi there Bcc: x@evil.example")));
    CHECK(d.body.len == 0 && d.cc.len == 0 && d.bcc.len == 0);
    tmail_draft_drop(&d);
    CHECK(!tmail_mailto_draft(STR("https://example.org"), &d, alloc_heap()));
    // A stray % or one cut short stays as it is.
    CHECK(tmail_mailto_draft(STR("mailto:a%b@c%4"), &d, alloc_heap()));
    CHECK(str_eq(buf_str(&d.to), STR("a%b@c%4")));
    tmail_draft_drop(&d);
}

static void way_of(const char *headers, struct tmail_unsub_way *w) {
    struct buf raw;
    buf_init(&raw, alloc_heap());
    buf_format(&raw, "From: news@shop.example\r\nSubject: Sale\r\n%s\r\nhi\r\n", headers);
    tmail_unsub_way_of(buf_str(&raw), w, alloc_heap());
    buf_drop(&raw);
}

static void one_click_is_only_what_rfc_8058_says(void) {
    static const char link[] = "List-Unsubscribe: <mailto:u@shop.example?subject=stop>, "
                               "<https://shop.example/u?id=7#top>\r\n";
    static const char post[] = "List-Unsubscribe-Post: List-Unsubscribe=One-Click\r\n";
    char headers[512];
    struct tmail_unsub_way w;
    (void)snprintf(headers, sizeof headers, "%s%s", link, post);
    way_of(headers, &w);
    CHECK(w.kind == tmail_unsub_one_click);
    CHECK(str_eq(buf_str(&w.target.host), STR("shop.example")) && str_eq(buf_str(&w.target.path), STR("/u?id=7")));
    tmail_unsub_way_drop(&w);
    // Without the Post header, or with anything else in it: mail.
    static const char *const others[] = {
        "",
        "List-Unsubscribe-Post: List-Unsubscribe=One-Click-Please\r\n",
        "List-Unsubscribe-Post: yes\r\n",
        "X-List-Unsubscribe-Post: List-Unsubscribe=One-Click\r\n",
    };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        (void)snprintf(headers, sizeof headers, "%s%s", link, others[i]);
        way_of(headers, &w);
        if (w.kind != tmail_unsub_email) {
            fprintf(stderr, "other %zu: way %d\n", i, (int)w.kind);
            check_failures++;
        }
        tmail_unsub_way_drop(&w);
    }
    // A page and no address: the user's.
    way_of("List-Unsubscribe: <https://shop.example/u?id=7>\r\n", &w);
    CHECK(w.kind == tmail_unsub_needs_user && str_eq(buf_str(&w.url), STR("https://shop.example/u?id=7")));
    tmail_unsub_way_drop(&w);
    way_of("", &w);
    CHECK(w.kind == tmail_unsub_unsaid);
    tmail_unsub_way_drop(&w);
    // An address that isn't one, and no page: refused.
    way_of("List-Unsubscribe: <mailto:not-an-address>\r\n", &w);
    CHECK(w.kind == tmail_unsub_refused && strcmp(w.why, "its unsubscribe address isn't one address") == 0);
    tmail_unsub_way_drop(&w);
    // Only the head counts: a body that looks like one says nothing.
    struct buf body;
    buf_init(&body, alloc_heap());
    buf_format(&body, "From: a@b.example\r\n\r\n%s%s", link, post);
    tmail_unsub_way_of(buf_str(&body), &w, alloc_heap());
    CHECK(w.kind == tmail_unsub_unsaid);
    tmail_unsub_way_drop(&w);
    buf_drop(&body);
}

static bool target_is(const char *url, const char *host, const char *path) {
    struct tmail_unsub_target t;
    bool got = tmail_one_click_target(str_from(url), &t, alloc_heap());
    bool ok = host == nullptr ? !got
                              : got && str_eq(buf_str(&t.host), str_from(host)) && str_eq(buf_str(&t.path), str_from(path));
    if (!ok) {
        fprintf(stderr, "target of %s: %s\n", url, got ? "a target" : "none");
    }
    if (got) {
        tmail_unsub_target_drop(&t);
    }
    return ok;
}

static void a_one_click_link_is_a_public_https_site_on_443(void) {
    CHECK(target_is("https://Lists.Shop.example:443/u?a=1&b=two words", "lists.shop.example", "/u?a=1&b=two%20words"));
    CHECK(target_is("https://shop.example?u=1", "shop.example", "/?u=1"));
    CHECK(target_is("https://shop.example/ü", "shop.example", "/%C3%BC"));
    static const char *const bad[] = {
        "http://shop.example/u",
        "https://user:pw@shop.example/u",
        "https://shop.example:8443/u",
        "https://shop.example\\@evil.example/u",
        "https://127.0.0.1/u",
        "https://[::1]/u",
        "https://localhost/u",
        "https://admin.localhost/u",
        "https://0x7f.1/u",
        "https://2130706433/u",
        "https://intranet/u",
        "https://shop%2Eexample/u",
        "https://xn--shp-bla..example/u",
        "https://shоp.example/u",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(target_is(bad[i], nullptr, nullptr));
    }
}

static void mail_goes_to_the_links_one_address_only(void) {
    struct allocator *a = alloc_heap();
    struct tmail_draft d;
    struct buf address;
    CHECK(tmail_unsubscribe_email(STR("mailto:leave@lists.example?subject=Stop%20it&cc=boss@x.example&body=yes"), &d,
                                  &address, a));
    CHECK(str_eq(buf_str(&address), STR("leave@lists.example")));
    CHECK(str_eq(buf_str(&d.to), STR("leave@lists.example")));
    CHECK(str_eq(buf_str(&d.subject), STR("Stop it")));
    CHECK(str_eq(buf_str(&d.body), STR("unsubscribe\n")));
    CHECK(d.cc.len == 0 && d.bcc.len == 0 && d.files.len == 0);
    tmail_draft_drop(&d);
    buf_drop(&address);
    CHECK(tmail_unsubscribe_email(STR("mailto:leave@lists.example"), &d, &address, a));
    CHECK(str_eq(buf_str(&d.subject), STR("unsubscribe")));
    tmail_draft_drop(&d);
    buf_drop(&address);
    static const char *const bad[] = {
        "mailto:a@lists.example,b@other.example",
        "mailto:a@lists.example%2Cb@other.example",
        "mailto:",
        "mailto:not-an-address",
        "https://lists.example/u",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (tmail_unsubscribe_email(str_from(bad[i]), &d, &address, a)) {
            fprintf(stderr, "%s gave an address\n", bad[i]);
            check_failures++;
            tmail_draft_drop(&d);
            buf_drop(&address);
        }
    }
    struct buf domain;
    buf_init(&domain, a);
    tmail_unsubscribe_domain(STR("Leave@Lists.Example"), &domain);
    CHECK(str_eq(buf_str(&domain), STR("lists.example")));
    buf_drop(&domain);
}

// A connection whose answer is fixed, keeping what was written.
struct canned {
    str answer;
    size_t at;
    struct buf request;
};

STATUS static enum status canned_read(void *self, void *buffer, size_t cap, uint64_t ms, size_t *got,
                                      struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct canned *c = self;
    size_t n = c->answer.len - c->at;
    if (n > cap) {
        n = cap;
    }
    memcpy(buffer, &c->answer.ptr[c->at], n);
    c->at += n;
    *got = n;
    return status_ok;
}

STATUS static enum status canned_write(void *self, str bytes, uint64_t ms, struct tmail_err *err) {
    (void)ms;
    (void)err;
    struct canned *c = self;
    buf_put(&c->request, bytes);
    return status_ok;
}

static void the_one_click_request_is_rfc_8058s(void) {
    struct canned c = {.answer = STR("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")};
    buf_init(&c.request, alloc_heap());
    struct tmail_io io = {.self = &c, .read = canned_read, .write = canned_write};
    uint16_t status = 0;
    struct tmail_err err;
    CHECK(tmail_http_post_for_status(io, STR("shop.example"), STR("/u?id=7"), STR(TMAIL_ONE_CLICK), 1000, &status,
                                     &err) == status_ok);
    CHECK(status == 200);
    str sent = buf_str(&c.request);
    size_t end = str_find(sent, STR("\r\n\r\n"));
    CHECK(end < sent.len);
    str head = str_slice(sent, 0, end + 4);
    str body = str_slice(sent, end + 4, sent.len);
    CHECK(str_starts_with(head, STR("POST /u?id=7 HTTP/1.1\r\nHost: shop.example\r\n")));
    CHECK(str_find(head, STR("Content-Type: application/x-www-form-urlencoded\r\n")) < head.len);
    CHECK(str_find(head, STR("Cookie")) == head.len);
    CHECK(str_eq(body, STR("List-Unsubscribe=One-Click")));
    buf_drop(&c.request);
}

int main(void) {
    a_link_site_comes_from_the_whole_url();
    a_link_site_is_the_one_the_browser_opens();
    a_site_with_letters_from_other_alphabets_shows_as_its_browser_sends_it();
    a_mailto_link_gives_only_its_addresses_and_subject();
    one_click_is_only_what_rfc_8058_says();
    a_one_click_link_is_a_public_https_site_on_443();
    mail_goes_to_the_links_one_address_only();
    the_one_click_request_is_rfc_8058s();
    return check_end("unsubscribe");
}
