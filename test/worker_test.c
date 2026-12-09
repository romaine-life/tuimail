// worker.rs's tests carried over.
#include "../src/tmail.h"

#include <stdio.h>

#include "check.h"
#include "platform/core.h"
#include "platform/file.h"
#include "platform/ipc.h"
#include "platform/system.h"

#define A alloc_heap()
// The most any wait here takes: a test that goes wrong fails rather than hangs.
#define WAIT_MS 20'000u

static bool has(str hay, str needle) {
    return str_find(hay, needle) < hay.len;
}

static struct tmail_request sync_of(const char *folder, uint32_t high) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_sync, A);
    buf_put(&r.folder, str_from(folder));
    r.known = (struct tmail_known){.uidvalidity = 1, .low = 1, .high = high};
    r.count = 10;
    return r;
}

static void send(struct platform_queue *q, struct tmail_request r) {
    CHECK(platform_queue_send(q, &r));
}

static void repeated_checks_waiting_together_run_once(void) {
    struct platform_queue *q = platform_queue_new(A, sizeof(struct tmail_request));
    send(q, sync_of("INBOX", 5));
    struct tmail_request folders;
    tmail_request_init(&folders, tmail_request_folders, A);
    send(q, folders);
    send(q, sync_of("Sent", 1));
    tmail_request_init(&folders, tmail_request_folders, A);
    send(q, folders);
    struct tmail_request first = sync_of("INBOX", 3);
    struct tmail_requests all = {0};
    tmail_batch(&first, q, &all);
    CHECK(all.len == 3);
    if (all.len == 3) {
        CHECK(all.items[2].kind == tmail_request_folders);
        // The latest.
        CHECK(all.items[0].kind == tmail_request_sync && all.items[0].known.high == 5);
    }
    tmail_requests_drop(&all);
    platform_queue_unref(q);
}

static struct tmail_request body_of(uint32_t uid) {
    struct tmail_request r;
    tmail_request_init(&r, tmail_request_body, A);
    buf_put(&r.folder, STR("INBOX"));
    r.uid = uid;
    r.uidvalidity = 7;
    return r;
}

static void one_download_answers_every_read_waiting_for_it(void) {
    struct platform_queue *q = platform_queue_new(A, sizeof(struct tmail_request));
    const uint32_t uids[] = {9, 9, 8, 9};
    for (size_t i = 0; i < 4; i++) {
        send(q, body_of(uids[i]));
    }
    struct tmail_request first = body_of(9);
    struct tmail_requests all = {0};
    tmail_batch(&first, q, &all);
    CHECK(all.len == 2 && all.items[0].uid == 9 && all.items[1].uid == 8);
    tmail_requests_drop(&all);
    platform_queue_unref(q);
}

static void login_failures_are_told_apart(void) {
    struct tmail_err err;
    struct tmail_event e;
    tmail_fail(&err, TMAIL_CLASS(need_password), "the password is needed");
    tmail_event_init(&e, tmail_event_state, A);
    tmail_login_failed(&err, &e.state);
    CHECK(e.state.kind == tmail_state_need_password && !e.state.refused);
    tmail_event_drop(&e);
    tmail_fail(&err, TMAIL_CLASS(login_refused), "no");
    tmail_event_init(&e, tmail_event_state, A);
    tmail_login_failed(&err, &e.state);
    CHECK(e.state.kind == tmail_state_need_password && e.state.refused);
    tmail_event_drop(&e);
    tmail_fail(&err, TMAIL_CLASS(timeout), "timeout");
    tmail_event_init(&e, tmail_event_state, A);
    tmail_login_failed(&err, &e.state);
    CHECK(e.state.kind == tmail_state_offline && str_eq(buf_str(&e.state.why), STR("timeout")));
    tmail_event_drop(&e);
    // SMTP's refusal, with context before it, is still the password's.
    tmail_fail(&err, TMAIL_CLASS(login_refused), "535 no");
    tmail_err_context(&err, STR("cannot log in"));
    CHECK(tmail_needs_password(&err));
}

struct events {
    struct platform_queue *q; // struct tmail_event
};

static void to_events(void *self, struct tmail_event *e) {
    struct events *events = self;
    if (!platform_queue_send(events->q, e)) {
        tmail_event_drop(e);
    }
}

static void events_drop(struct events *events) {
    struct tmail_event e;
    while (platform_queue_try_recv(events->q, &e)) {
        tmail_event_drop(&e);
    }
    platform_queue_unref(events->q);
}

static void a_download_that_fails_is_answered_as_that_download(void) {
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_gate *gate = tmail_gate_new((struct tmail_sink){.self = &events, .event = to_events});
    struct tmail_request body = body_of(9);
    tmail_report_failure(&body, STR("offline"), gate);
    tmail_request_drop(&body);
    // The reader, a reply and agents' reads wait for this one.
    struct tmail_event e;
    CHECK(platform_queue_try_recv(events.q, &e));
    CHECK(e.kind == tmail_event_body && e.uid == 9 && e.answer == tmail_answer_failed &&
          has(buf_str(&e.bytes), STR("offline")));
    tmail_event_drop(&e);
    CHECK(!platform_queue_try_recv(events.q, &e));
    // A closed gate passes nothing on.
    tmail_gate_close(gate);
    body = body_of(9);
    tmail_report_failure(&body, STR("offline"), gate);
    tmail_request_drop(&body);
    CHECK(!platform_queue_try_recv(events.q, &e));
    tmail_gate_unref(gate);
    events_drop(&events);
}

// --- A refused login, the whole way: a worker, a server echoing what it was told, the log -----------------

static const str private_words[] = {STR("private.person@example.org"), STR("Merger talks")};

struct refusing {
    struct platform_tcp_listener listener;
    struct platform_stream stream;
    bool accepted;
};

// Answers CAPABILITY, refuses LOGIN with words of the user's own in the answer, then hangs up.
static void refuse(void *arg) {
    struct refusing *r = arg;
    struct error e;
    if (platform_tcp_accept(&r->listener, &r->stream, &e) != status_ok) {
        return;
    }
    r->accepted = true;
    (void)platform_stream_write_all(r->stream, STR("* OK ready\r\n"), &e);
    struct buf line;
    buf_init(&line, A);
    bool going = true;
    while (going) {
        char c = 0;
        size_t got = 0;
        enum platform_stream_failure why;
        if (platform_stream_read_within(r->stream, &c, 1, WAIT_MS, &got, &why, &e) != status_ok || got == 0) {
            break;
        }
        if (c != '\n') {
            buf_put_byte(&line, c);
            continue;
        }
        str said = tmail_trim(buf_str(&line));
        size_t space = str_find(said, STR(" "));
        str tag = str_slice(said, 0, space);
        struct buf answer;
        buf_init(&answer, A);
        if (has(said, STR(" CAPABILITY"))) {
            buf_format(&answer, "* CAPABILITY IMAP4rev1\r\n%.*s OK done\r\n", (int)tag.len, tag.ptr);
        } else {
            buf_format(&answer, "%.*s NO [AUTHENTICATIONFAILED] %.*s %.*s\r\n", (int)tag.len, tag.ptr,
                       (int)private_words[0].len, private_words[0].ptr, (int)private_words[1].len,
                       private_words[1].ptr);
            going = false;
        }
        (void)platform_stream_write_all(r->stream, buf_str(&answer), &e);
        buf_drop(&answer);
        buf_clear(&line);
    }
    buf_drop(&line);
    platform_stream_shutdown(r->stream);
}

static void temp_folder(struct buf *dir) {
    platform_temp_dir(dir);
    char leaf[96];
    uint64_t n = 0;
    struct error err;
    CHECK(platform_random(&n, sizeof n, &err) == status_ok);
    int len = snprintf(leaf, sizeof leaf, "tuimail-worker-%u-%llx", platform_process_id(), (unsigned long long)n);
    struct buf joined;
    buf_init(&joined, A);
    platform_path_join(&joined, buf_str(dir), (str){leaf, (size_t)len});
    buf_clear(dir);
    buf_put(dir, buf_str(&joined));
    buf_drop(&joined);
    CHECK(platform_dir_create_all(buf_str(dir), &err) == status_ok);
}

static void set(struct buf *field, str text) {
    buf_drop(field);
    buf_init(field, A);
    buf_put(field, text);
}

static bool need_password(struct events *events) {
    uint64_t end = platform_timer_ms() + WAIT_MS;
    for (;;) {
        uint64_t now = platform_timer_ms();
        struct tmail_event e;
        if (now >= end || platform_queue_recv_ms(events->q, &e, end - now) != platform_recv_got) {
            fprintf(stderr, "the worker didn't say the login was refused\n");
            return false;
        }
        bool found = e.kind == tmail_event_state && e.state.kind == tmail_state_need_password;
        tmail_event_drop(&e);
        if (found) {
            return true;
        }
    }
}

static void a_refused_login_reaches_the_log_as_a_number_and_a_class(void) {
    struct buf dir;
    buf_init(&dir, A);
    temp_folder(&dir);
    struct error err;
    CHECK(tmail_log_open(buf_str(&dir), 2, &err) == status_ok);
    struct refusing server = {0};
    uint16_t port = 0;
    bool in_use = false;
    CHECK(platform_tcp_listen(0, &server.listener, &port, &in_use, &err) == status_ok);
    struct platform_thread *t = nullptr;
    CHECK(platform_thread_start(refuse, &server, 0, "refusing", &t, &err) == status_ok);

    struct tmail_account account;
    tmail_account_init(&account, A);
    set(&account.name, private_words[0]);
    set(&account.email, private_words[0]);
    set(&account.host, STR("127.0.0.1"));
    account.port.some = true;
    account.port.value = port;
    account.security = tmail_security_none;
    set(&account.smtp_host, STR("127.0.0.1"));
    account.smtp_port.some = true;
    account.smtp_port.value = port;
    account.smtp_security = tmail_security_none;
    struct tmail_credentials *creds = tmail_credentials_new(&account, false);
    decl_drop(&tmail_account_decl, &account);
    tmail_credentials_numbered(creds, 2);
    tmail_credentials_set(creds, STR("pw"));
    struct events events = {.q = platform_queue_new(A, sizeof(struct tmail_event))};
    struct tmail_worker *w = nullptr;
    struct tmail_err terr;
    CHECK(tmail_worker_spawn(creds, nullptr, (struct tmail_sink){.self = &events, .event = to_events}, &w, &terr) ==
          status_ok);
    struct tmail_request folders;
    tmail_request_init(&folders, tmail_request_folders, A);
    tmail_worker_ask(w, &folders);
    CHECK(need_password(&events));
    tmail_worker_stop(w);
    CHECK(tmail_workers_wait(WAIT_MS));
    platform_tcp_listener_stop(&server.listener);
    platform_thread_join(t);
    if (server.accepted) {
        platform_stream_close(&server.stream);
    }
    platform_tcp_listener_close(&server.listener);
    tmail_credentials_unref(creds);
    events_drop(&events);
    tmail_log_close();

    struct buf path;
    buf_init(&path, A);
    platform_path_join(&path, buf_str(&dir), STR(TMAIL_LOG_FILE));
    struct buf log;
    buf_init(&log, A);
    CHECK(platform_file_read(buf_str(&path), &log, &err) == status_ok);
    CHECK(has(buf_str(&log),
              STR("error failed op=\"logging in\" account=2 class=login-refused code=AUTHENTICATIONFAILED")));
    for (size_t i = 0; i < sizeof private_words / sizeof private_words[0]; i++) {
        CHECK(!has(buf_str(&log), private_words[i]));
    }
    buf_drop(&log);
    buf_drop(&path);
    CHECK(platform_dir_remove_all(buf_str(&dir), &err) == status_ok);
    buf_drop(&dir);
}

int main(void) {
    size_t before = alloc_live();
    repeated_checks_waiting_together_run_once();
    one_download_answers_every_read_waiting_for_it();
    login_failures_are_told_apart();
    a_download_that_fails_is_answered_as_that_download();
    CHECK(alloc_live() == before);
    // The worker runs on a detached thread, whose record platform frees only after the worker has
    // said it ended, so a count here could catch it on its way out. Base's report at exit, which
    // waits for platform's threads first, checks this test for leaks.
    a_refused_login_reaches_the_log_as_a_number_and_a_class();
    return check_end("worker_test");
}
