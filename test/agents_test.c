// What Claude may do in the mail is held in the window (src/app_agents.c), before the place that has the mail is asked.
#include "../src/split.h"
#include "fetching.h"

// ---- what Claude may do

// The place that has the mail, here a PC's database: how often it was asked, and how often to change mail.
struct service {
    struct lang_line to;
    atomic_uint asked, changes;
};

STATUS static enum status service_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in,
                                       void *out, const struct lang_asking *how, bool *stale, struct error *err) {
    struct service *s = backend;
    atomic_fetch_add(&s->asked, 1);
    if (str_eq(call->name, tmail_rec_ask_call.name) || str_eq(call->name, tmail_rec_set_asked_call.name) ||
        str_eq(call->name, tmail_rec_add_change_call.name) || str_eq(call->name, tmail_rec_edit_changes_call.name)) {
        atomic_fetch_add(&s->changes, 1);
    }
    return lang_line_ask(&s->to, call, a, in, out, how, stale, err);
}

// Claude asks for a star on letter uid; the reply is the asker's.
static struct tmail_agent_reply *claude_stars(struct tmail_app *w, uint32_t uid) {
    struct buf id, json;
    buf_init(&id, A);
    buf_init(&json, A);
    tmail_agent_handle(STR(ME), STR("INBOX"), 100, uid, &id);
    buf_format(&json, "{\"ids\":[\"%.*s\"],\"starred\":true}", (int)id.len, id.ptr);
    struct tmail_app_event e = {};
    tmail_app_event_init(&e, tmail_app_agent);
    buf_init(&e.request.client, alloc_heap());
    buf_put(&e.request.client, STR("Claude"));
    struct error err;
    pcs_must(tmail_agent_args_read(tmail_agent_star, buf_str(&json), &e.request.call, alloc_heap(), &err), &err);
    struct tmail_agent_reply *reply = tmail_agent_reply_new();
    e.reply = reply;
    tmail_app_on_agent_event(w, &e);
    if (e.reply != nullptr) { // not taken: it wasn't let in
        tmail_agent_reply_unref(e.reply);
        tmail_agent_request_drop(&e.request);
    }
    return reply;
}

// Whether it was answered, and with a yes; the reply let go.
static bool answered(struct tmail_agent_reply *reply, bool *ok) {
    struct buf text;
    buf_init(&text, A);
    *ok = false;
    const bool is = tmail_agent_reply_answered(reply, ok, &text);
    tmail_agent_reply_unref(reply);
    return is;
}

TEST(what_claude_may_not_do_in_the_mail_never_reaches_the_place_that_has_it) {
    struct lang_trio *t = pcs_begin(101);
    struct servers *s = servers_new();
    struct made_up ports = {s->imap_port, s->smtp_port};
    const struct tmail_fetch_servers servers = {
        .accounts = made_up_accounts, .credentials = made_up_credentials, .ctx = &ports};
    const struct lang_line line = pcs_store(&pcs[0]).line;
    (void)servers_deliver(s, "INBOX", letter(1, ""));
    (void)servers_deliver(s, "INBOX", letter(2, ""));
    job_begins(&jobs[0], &line, &servers);
    COMES(row(0, "INBOX", 1).uid == 1 && row(0, "INBOX", 2).uid == 2);

    struct service service = {.to = line};
    struct tmail_store store = {
        .line = tmail_split_line((struct lang_line){.here = service_here, .backend = &service}, line, true)};
    struct tmail_accounts accounts = {0};
    struct error err;
    pcs_must(made_up_accounts(&ports, &accounts, &err), &err);
    struct tmail_settings settings;
    tmail_settings_init(&settings, alloc_heap());
    settings.agents = true;
    settings.confirm_agents = true;
    settings.agent_changes_per_hour = 1;
    struct tmail_app *w = ALLOC_ZEROED(alloc_heap(), struct tmail_app, 1);
    const str dir = buf_str(&pcs[0].dir);
    tmail_app_init(w, alloc_heap(), &store, &settings, accounts.items, 1, false, &dir, false);
    tmail_accounts_drop(&accounts);
    tmail_app_listen_for_agents(w);
    CHECK(tmail_app_agents_allowed(w));

    // Turned off: nothing is asked there at all.
    bool ok = false;
    w->settings.agents = false;
    uint32_t before = atomic_load(&service.asked);
    CHECK(before > 0); // the window's list is from there
    CHECK(answered(claude_stars(w, 1), &ok) && !ok);
    CHECK_EQ(atomic_load(&service.asked), before);
    w->settings.agents = true;

    // To be asked about: no change before his answer, none after a no, and one after a yes.
    struct tmail_agent_reply *reply = claude_stars(w, 1);
    CHECK_EQ(w->agent_asks.len, 1U);
    CHECK_EQ(atomic_load(&service.changes), 0U);
    tmail_app_agent_answer(w, w->agent_asks.items[0].id, false);
    CHECK(answered(reply, &ok) && !ok);
    CHECK(atomic_load(&service.changes) == 0 && !row(0, "INBOX", 1).flagged);
    reply = claude_stars(w, 1);
    CHECK_EQ(w->agent_asks.len, 1U);
    tmail_app_agent_answer(w, w->agent_asks.items[0].id, true);
    CHECK(answered(reply, &ok) && ok);
    CHECK(atomic_load(&service.changes) > 0 && row(0, "INBOX", 1).flagged);

    // The hour's most is spent: no more, asked about or not.
    w->settings.confirm_agents = false;
    before = atomic_load(&service.changes);
    CHECK(answered(claude_stars(w, 2), &ok) && !ok);
    CHECK(atomic_load(&service.changes) == before && !row(0, "INBOX", 2).flagged);

    tmail_app_drop(w);
    ALLOC_DROP(alloc_heap(), w, 1);
    CHECK(job_ends(&jobs[0]));
    servers_free(s);
    pcs_end(t);
}
