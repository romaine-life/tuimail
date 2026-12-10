// Moving onto a new release (release.rs, AHT-231). at-update runs `tuimail release-ready` once a
// release is installed; it reaches the open tuimail over the agents' socket (the release_ready
// call), which remembers it and ends with TMAIL_RESTART_EXIT_CODE at the first moment nothing
// would be lost and nobody is looking (tmail_release_safe). at-tmux answers that code by starting
// the pane again, on the new release. Nothing is asked and nothing shows: only the log says it.
#include "tmail.h"

// How long release-ready waits for the open tuimail's answer.
#define ANSWER_WITHIN_MS 10'000u

void tmail_release_init(struct tmail_release *r) {
    // Until the terminal says it lost the focus, and the world that nobody is attached, someone
    // may be looking.
    *r = (struct tmail_release){.ready = false, .shown = true, .attached = true};
    buf_init(&r->moving, alloc_heap());
}

void tmail_release_drop(struct tmail_release *r) {
    buf_drop(&r->moving);
}

bool tmail_release_safe(struct tmail_moment now) {
    return !(now.shown || now.writing || now.asked || now.unfinished);
}

str tmail_release_tell(str data_dir) {
    struct tmail_agent_request request;
    buf_init(&request.client, alloc_heap());
    buf_put(&request.client, STR("tuimail release-ready"));
    tmail_agent_call_init(&request.call, tmail_agent_release_ready);
    struct buf socket;
    buf_init(&socket, alloc_heap());
    tmail_agent_socket(data_dir, false, &socket);
    bool ok = false;
    struct buf answer;
    buf_init(&answer, alloc_heap());
    struct tmail_err err;
    enum status s = tmail_agent_ask(buf_str(&socket), &request, ANSWER_WITHIN_MS, nullptr, &ok, &answer, &err);
    buf_drop(&answer);
    buf_drop(&socket);
    tmail_agent_request_drop(&request);
    if (s != status_ok) {
        return STR("tuimail isn't open, or isn't listening (its AI agents setting): nothing to tell\n");
    }
    if (!ok) {
        // An answer, but a refusal: a tuimail from before this command.
        return STR("the open tuimail doesn't know release-ready: it stays as it is\n");
    }
    return STR("tuimail will restart onto the new release once it's out of sight\n");
}
