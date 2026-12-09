// net.rs's tests carried over, and the connections themselves over loopback.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "folder.h"
#include "netclient.h"
#include "platform.h"
#include "script.h"

static void a_login_has_nothing_that_could_end_its_command(void) {
    struct tmail_err err;
    CHECK(tmail_check_login(STR("me@example.org"), STR("pass word"), &err) == status_ok);
    const str cases[][2] = {
        {STR("me\r\nA1 DELETE INBOX"), STR("x")},
        {STR("me"), STR("x\0y")},
        {STR("me"), STR("token\x01" "auth=Bearer other")},
        {STR("me\x01"), STR("x")},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CHECK(tmail_check_login(cases[i][0], cases[i][1], &err) == status_failed);
    }
}

// Reads one line, or says why it couldn't.
static bool line_is(struct tmail_reader *r, size_t max, const char *want) {
    struct buf line;
    buf_init(&line, alloc_heap());
    enum tmail_line_failure why = tmail_line_other;
    struct tmail_err err;
    bool ok = tmail_read_line(r, max, 1000, &line, &why, &err) == status_ok;
    bool same = want == nullptr ? !ok : ok && str_eq(buf_str(&line), str_from(want));
    if (!same) {
        fprintf(stderr, "read \"%.*s\" (%s), wanted %s\n", (int)line.len, line.ptr, ok ? "ok" : err.e.text,
                want == nullptr ? "a failure" : want);
    }
    buf_drop(&line);
    return same;
}

static void lines_are_read_whole_and_capped(void) {
    const struct script_step steps[] = {{nullptr, STR("+OK hello\r\nsecond\nthird")}};
    struct script s;
    script_init(&s, steps, 1);
    s.chunk = 4; // as the Rust's BufReader of 4 bytes
    struct tmail_reader r;
    tmail_reader_init(&r, script_io(&s));
    CHECK(line_is(&r, 100, "+OK hello"));
    CHECK(line_is(&r, 100, "second"));
    CHECK(line_is(&r, 100, nullptr)); // no line break
    tmail_reader_drop(&r);
    script_drop(&s);

    const struct script_step long_steps[] = {{nullptr, STR("0123456789\r\n")}};
    script_init(&s, long_steps, 1);
    tmail_reader_init(&r, script_io(&s));
    struct buf line;
    buf_init(&line, alloc_heap());
    enum tmail_line_failure why = tmail_line_other;
    struct tmail_err err;
    CHECK(tmail_read_line(&r, 5, 1000, &line, &why, &err) == status_failed);
    CHECK(why == tmail_line_too_long);
    CHECK(str_eq(tmail_err_text(&err), STR("the server sent a line too long")));
    buf_drop(&line);
    tmail_reader_drop(&r);
    script_drop(&s);
}

static void plain_connections_go_only_to_this_computer(void) {
    struct tmail_endpoint e = {.host = STR("imap.example.org"), .port = 143, .security = tmail_security_none};
    struct tmail_conn *c = nullptr;
    struct tmail_err err;
    CHECK(tmail_connect(&e, &c, &err) == status_failed);
    CHECK(c == nullptr);
    CHECK(test_has(tmail_err_text(&err), "without TLS"));
}

// A plain connection to a server on this computer: lines both ways, and a read that waits too long.
static void a_plain_connection_to_this_computer_reads_lines_and_times_out(void) {
    struct platform_tcp_listener l;
    uint16_t port = 0;
    bool in_use = false;
    struct error e;
    CHECK(platform_tcp_listen(0, &l, &port, &in_use, &e) == status_ok);
    struct tmail_endpoint end = {.host = STR("localhost"), .port = port, .security = tmail_security_none};
    struct tmail_conn *c = nullptr;
    struct tmail_err err;
    bool connected = tmail_connect(&end, &c, &err) == status_ok;
    CHECK(connected);
    if (!connected) {
        fprintf(stderr, "connect: %s\n", err.e.text);
        platform_tcp_listener_close(&l);
        return;
    }
    struct platform_stream server;
    CHECK(platform_tcp_accept(&l, &server, &e) == status_ok);
    CHECK(platform_stream_write_all(server, STR("+OK ready\r\n"), &e) == status_ok);

    struct tmail_reader r;
    tmail_reader_init(&r, tmail_conn_io(c));
    CHECK(line_is(&r, 100, "+OK ready"));
    CHECK(tmail_reader_write(&r, STR("CAPA\r\n"), 1000, &err) == status_ok);
    char got[16];
    size_t n = 0;
    CHECK(platform_stream_read(server, got, sizeof got, &n, &e) == status_ok);
    CHECK(str_eq((str){got, n}, STR("CAPA\r\n")));

    struct buf line;
    buf_init(&line, alloc_heap());
    enum tmail_line_failure why = tmail_line_other;
    uint64_t start = platform_timer_ms();
    CHECK(tmail_read_line(&r, 100, 100, &line, &why, &err) == status_failed);
    CHECK(why == tmail_line_timed_out);
    CHECK(err.class.kind == tmail_class_timeout);
    CHECK(platform_timer_ms() - start < 5000);

    platform_stream_close(&server);
    CHECK(tmail_read_line(&r, 100, 1000, &line, &why, &err) == status_failed);
    CHECK(why == tmail_line_closed || why == tmail_line_other);
    buf_drop(&line);
    tmail_reader_drop(&r);
    tmail_conn_close(c);
    platform_tcp_listener_close(&l);
}

static void a_refused_connection_says_where(void) {
    struct platform_tcp_listener l;
    uint16_t port = 0;
    bool in_use = false;
    struct error e;
    CHECK(platform_tcp_listen(0, &l, &port, &in_use, &e) == status_ok);
    platform_tcp_listener_close(&l); // nothing there now
    struct tmail_endpoint end = {.host = STR("127.0.0.1"), .port = port, .security = tmail_security_none};
    struct tmail_conn *c = nullptr;
    struct tmail_err err;
    CHECK(tmail_connect(&end, &c, &err) == status_failed);
    struct buf want;
    buf_init(&want, alloc_heap());
    buf_format(&want, "cannot connect to 127.0.0.1:%u: ", (unsigned)port);
    CHECK(str_starts_with(tmail_err_text(&err), buf_str(&want)));
    CHECK(err.class.kind == tmail_class_io);
    buf_drop(&want);
}

static void an_accounts_certificate_must_be_a_pem_certificate(void) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    test_folder(&dir, "net");
    struct buf path;
    buf_init(&path, alloc_heap());
    struct tmail_err err;
    struct netclient_tls_trust *trust = nullptr;

    test_path(&path, buf_str(&dir), "missing.pem");
    CHECK(tmail_tls_trust(buf_str(&path), &trust, &err) == status_failed);
    CHECK(test_has(tmail_err_text(&err), "isn't a certificate file tuimail can read"));

    test_path(&path, buf_str(&dir), "empty.pem");
    test_write(buf_str(&path), "");
    CHECK(tmail_tls_trust(buf_str(&path), &trust, &err) == status_failed);
    CHECK(str_ends_with(tmail_err_text(&err), STR(" has no certificate in it")));

    test_path(&path, buf_str(&dir), "words.pem");
    test_write(buf_str(&path), "not a certificate\n");
    CHECK(tmail_tls_trust(buf_str(&path), &trust, &err) == status_failed);
    CHECK(str_ends_with(tmail_err_text(&err), STR(" has no certificate in it")));

    test_path(&path, buf_str(&dir), "broken.pem");
    test_write(buf_str(&path), "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");
    CHECK(tmail_tls_trust(buf_str(&path), &trust, &err) == status_failed);
    CHECK(test_has(tmail_err_text(&err), " isn't a PEM certificate: "));
    CHECK(trust == nullptr);

    // No certificate of the account's own: the system's alone.
    CHECK(tmail_tls_trust(STR(""), &trust, &err) == status_ok);
    CHECK(trust != nullptr);
    netclient_tls_trust_free(trust);

    test_remove_folder(buf_str(&dir));
    buf_drop(&path);
    buf_drop(&dir);
}

int main(void) {
    a_login_has_nothing_that_could_end_its_command();
    lines_are_read_whole_and_capped();
    plain_connections_go_only_to_this_computer();
    a_plain_connection_to_this_computer_reads_lines_and_times_out();
    a_refused_connection_says_where();
    an_accounts_certificate_must_be_a_pem_certificate();
    return check_end("net");
}
