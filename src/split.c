// The window's line while its mail is at the cluster's tuimail and ix still has the mail too: one line, made of the service's
// (ix/outside's outside_line_mail) and ix's own. Each call goes to the one that has what it is about.
//
//   the service   the lists, the messages, the archive, the tags, the changes to undo; and what is asked of mail there is:
//                 read, star, answered, a tag, a move, a move back; the letter being written; and what is sent, put in a
//                 folder or unsubscribed from, with its text
//   ix            what of those it was asked before (its numbers say so), a look asked for, and whatever else changes ix's
//                 own records
//   both          what waits (Asks) and how the accounts are found (Accounts): one answer made of the two
//   nobody        what a window notes in ix's own lists as it changes mail: a row gone, a count, a preview. The service does that
//                 itself, and ix's lists stay as its servers have them, for the way back
//   neither       a delete for good. The service makes none, and ix has no list any more to take the message off
//
// What waits is numbered by each from 1: the service's have SPLIT_FIRST more here, and lose it on their way back. Nothing is
// kept in between. tmail_window_service_set (store.c) gives it to the windows, where `settings reads mail` says so.
#include "bring.h"
#include "keys.h"
#include "split.h"

#include <base/codec.h>
#include <platform/core.h>
#include <platform/thread.h>
#include <retry.h>
#include <string.h>

#include "tuimail/calls.h"

#define SPLIT_FIRST TMAIL_SPLIT_FIRST

enum split_to : uint8_t { split_to_ix, split_to_service, split_to_both, split_to_nobody, split_to_neither };

struct split {
    struct lang_line service, ix;
    bool sends; // the service does
};

// The number of what waits at the service, by the key of its text; 0 where that is ix's, or no such key.
static uint32_t split_text_there(str key) {
    const size_t digits = 10; // as tmail_key_put has a UID
    uint64_t id = 0;
    return str_find(key, STR(":" TMAIL_ASKED_FOLDER)) < key.len && decimal_parse_u64(str_slice(key, key.len - digits, digits), UINT32_MAX, &id) && id >= SPLIT_FIRST
               ? (uint32_t)(id - SPLIT_FIRST)
               : 0;
}

static bool split_waiting_folder(str folder) { return str_eq(folder, STR(TMAIL_ASKED_FOLDER)); }

static bool split_kind_at_service(str kind) {
    static const char *const kinds[] = {"seen", "flagged", "answered", "tag", "move", "move back", "look"};
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (str_eq(kind, str_from(kinds[i]))) {
            return true;
        }
    }
    return false;
}

// Where call goes, by what it asks in in.
static enum split_to split_where(const struct lang_call *call, const void *in) {
    const str name = call->name;
    if (str_eq(name, tmail_rec_asks_call.name) || str_eq(name, tmail_rec_accounts_call.name)) {
        return split_to_both;
    }
    if (str_eq(name, tmail_rec_ask_call.name)) {
        const struct tmail_rec_ask_ask *ask = in;
        return ask->asked != nullptr && split_kind_at_service(ask->asked->kind) ? split_to_service : split_to_ix;
    }
    if (str_eq(name, tmail_rec_set_asked_call.name)) {
        return ((const struct tmail_rec_set_asked_ask *)in)->id >= SPLIT_FIRST ? split_to_service : split_to_ix;
    }
    if (str_eq(name, tmail_rec_edit_changes_call.name)) {
        // The rest is the server's to say, and those past their time go at the service by themselves.
        return ((const struct tmail_rec_edit_changes_ask *)in)->edit == tmail_rec_changes_edit_undone ? split_to_service : split_to_ix;
    }
    if (str_eq(name, tmail_rec_set_deletes_call.name)) {
        return ((const struct tmail_rec_set_deletes_ask *)in)->done ? split_to_nobody : split_to_neither; // done: none waits at the service
    }
    if (str_eq(name, tmail_rec_remove_call.name) && !split_waiting_folder(((const struct tmail_rec_remove_ask *)in)->folder)) {
        return split_to_nobody;
    }
    const struct lang_call *const noted[] = {&tmail_rec_set_folder_call, &tmail_rec_set_folders_call, &tmail_rec_set_looked_call,
                                             &tmail_rec_forget_call, &tmail_rec_put_headers_call, &tmail_rec_set_preview_call};
    for (size_t i = 0; i < sizeof noted / sizeof noted[0]; i++) {
        if (str_eq(name, noted[i]->name)) {
            return split_to_nobody;
        }
    }
    bool waiting = false;
    if (str_eq(name, tmail_rec_find_call.name)) {
        waiting = split_waiting_folder(((const struct tmail_rec_find_ask *)in)->folder);
    } else if (str_eq(name, tmail_rec_header_call.name)) {
        waiting = split_waiting_folder(((const struct tmail_rec_header_ask *)in)->folder);
    } else if (str_eq(name, tmail_rec_uids_call.name)) {
        waiting = split_waiting_folder(((const struct tmail_rec_uids_ask *)in)->folder);
    } else if (str_eq(name, tmail_rec_body_read_call.name)) {
        const str key = ((const struct tmail_rec_body_read_ask *)in)->key;
        waiting = str_find(key, STR(":" TMAIL_ASKED_FOLDER)) < key.len && split_text_there(key) == 0;
    } else {
        const struct lang_call *const at_service[] = {&tmail_rec_folders_call, &tmail_rec_count_call, &tmail_rec_tags_call,
                                                      &tmail_rec_search_archive_call, &tmail_rec_complete_call, &tmail_rec_changes_call,
                                                      &tmail_rec_deletes_call, &tmail_rec_add_change_call, &tmail_rec_put_draft_call,
                                                      &tmail_rec_end_draft_call, &tmail_rec_draft_call, &tmail_rec_search_text_call,
                                                      &tmail_rec_send_call};
        waiting = true;
        for (size_t i = 0; i < sizeof at_service / sizeof at_service[0]; i++) {
            waiting = waiting && !str_eq(name, at_service[i]->name);
        }
    }
    return waiting ? split_to_ix : split_to_service;
}

// ---- the two answers made one

// The service's rows after ix's, each under its number here.
static void split_asks(struct allocator *a, struct tmail_rec_asks_answer *out, struct tmail_rec_asks_answer *service) {
    for (size_t i = 0; i < service->asked.len; i++) {
        struct tmail_rec_asked *row = lang_list_push(a, &tmail_rec_asked_desc, &out->asked);
        *row = service->asked.items[i];
        row->id += SPLIT_FIRST;
        service->asked.items[i] = (struct tmail_rec_asked){}; // it is out's
    }
    out->more = out->more || service->more;
}

// The service's, but where sending can't be: what ix found stands then, as it alone would say so.
static void split_accounts(struct tmail_rec_accounts_answer *out, struct tmail_rec_accounts_answer *ix) {
    for (size_t i = 0; i < out->accounts.len; i++) {
        struct tmail_rec_account *there = &out->accounts.items[i];
        for (size_t k = 0; k < ix->accounts.len; k++) {
            struct tmail_rec_account *here = &ix->accounts.items[k];
            if (str_eq(here->account, there->account) && str_eq(there->state, STR("online")) && !str_eq(here->state, STR("online"))) {
                const struct tmail_rec_account was = *there;
                *there = *here;
                *here = was;
                break;
            }
        }
    }
}

// ---- following: "s" and the service's bytes, "i" and ix's, or "b", the length of the service's as eight digits, and both

STATUS static enum status split_both(struct split *s, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                     const struct lang_asking *how, bool *stale, struct error *err) {
    const bool asks = str_eq(call->name, tmail_rec_asks_call.name);
    struct lang_made_of made[2];
    lang_made_of_init(&made[0]);
    lang_made_of_init(&made[1]);
    struct lang_asking each[2] = {{.stop = how->stop}, {.stop = how->stop}};
    if (how->made_of != nullptr) {
        each[0].made_of = &made[0];
        each[1].made_of = &made[1];
    }
    void *other = lang_new(a, call->out);
    void *service = asks ? other : out, *ix = asks ? out : other;
    enum status st = lang_line_ask(&s->service, call, a, in, service, &each[0], stale, err);
    st = st == status_ok ? lang_line_ask(&s->ix, call, a, in, ix, &each[1], stale, err) : st;
    if (st != status_ok) {
        lang_clear(a, call->out, out);
        memset(out, 0, call->out->size);
    } else if (asks) {
        split_asks(a, out, other);
    } else {
        split_accounts(out, other);
    }
    if (st == status_ok && how->made_of != nullptr) {
        // No number of its own: the two count apart.
        how->made_of->looks = made[0].looks + made[1].looks;
        buf_format(&how->made_of->follow, "b%08zu", made[0].follow.len);
        buf_put(&how->made_of->follow, buf_str(&made[0].follow));
        buf_put(&how->made_of->follow, buf_str(&made[1].follow));
    }
    lang_free(a, call->out, other);
    lang_made_of_drop(&made[0]);
    lang_made_of_drop(&made[1]);
    return st;
}

STATUS static enum status split_here(void *backend, const struct lang_call *call, struct allocator *a, const void *in, void *out,
                                     const struct lang_asking *how, bool *stale, struct error *err) {
    struct split *s = backend;
    const enum split_to to = split_where(call, in);
    if (to == split_to_neither) {
        error_set(err, "mail is deleted for good only at the mail server: in Trash it goes by itself in time");
        return status_failed;
    }
    if (to == split_to_nobody) {
        return status_ok; // out is as it was made: empty
    }
    if (to == split_to_both) {
        return split_both(s, call, a, in, out, how, stale, err);
    }
    struct lang_made_of made;
    lang_made_of_init(&made);
    struct lang_asking mine = *how;
    mine.made_of = how->made_of != nullptr ? &made : nullptr;
    struct tmail_rec_set_asked_ask set;
    if (to == split_to_service && str_eq(call->name, tmail_rec_set_asked_call.name)) {
        set = *(const struct tmail_rec_set_asked_ask *)in;
        set.id -= SPLIT_FIRST;
        in = &set;
    }
    struct tmail_rec_body_read_ask text;
    struct buf key;
    buf_init(&key, a);
    if (to == split_to_service && str_eq(call->name, tmail_rec_body_read_call.name)) {
        text = *(const struct tmail_rec_body_read_ask *)in;
        const uint32_t id = split_text_there(text.key);
        if (id != 0) {
            buf_put(&key, str_slice(text.key, 0, text.key.len - 10));
            buf_format(&key, "%010u", (unsigned)id);
            text.key = buf_str(&key);
            in = &text;
        }
    }
    struct tmail_rec_send_ask send;
    struct tmail_rec_asked letter;
    const bool sends = to == split_to_service && str_eq(call->name, tmail_rec_send_call.name);
    if (sends) {
        const struct tmail_rec_send_ask *asked = in;
        send = (struct tmail_rec_send_ask){.raw = asked->raw};
        if (asked->asked != nullptr) {
            letter = *asked->asked;
            letter.id -= SPLIT_FIRST;
            send.asked = &letter;
        }
        send.before = asked->before;
        send.before.items = ALLOC(a, struct tmail_rec_asked_before, asked->before.len + 1);
        for (size_t i = 0; i < asked->before.len; i++) {
            send.before.items[i] = asked->before.items[i];
            send.before.items[i].id -= SPLIT_FIRST;
        }
        in = &send;
    }
    const enum status st = lang_line_ask(to == split_to_service ? &s->service : &s->ix, call, a, in, out, &mine, stale, err);
    if (sends) {
        ALLOC_DROP(a, send.before.items, send.before.len + 1);
    }
    buf_drop(&key);
    if (st == status_ok && (sends || (to == split_to_service && str_eq(call->name, tmail_rec_ask_call.name)))) {
        struct tmail_rec_ask_answer *got = out;
        got->id += got->refused.len == 0 ? SPLIT_FIRST : 0;
    }
    if (how->made_of != nullptr) {
        how->made_of->number = made.number;
        how->made_of->looks = made.looks;
        buf_put_byte(&how->made_of->follow, to == split_to_service ? 's' : 'i');
        buf_put(&how->made_of->follow, buf_str(&made.follow));
    }
    lang_made_of_drop(&made);
    return st;
}

// One of the two waits of an answer made of both, on a thread of its own.
struct split_wait {
    const struct lang_line *line;
    struct lang_made_of made_of;
    struct retry_stop *stop;
    struct retry_ready *told;
    struct platform_mutex *lock; // guards what follows
    bool *over;
    enum status st;
    struct error err;
};

static void split_waits(void *arg) {
    struct split_wait *w = arg;
    uint64_t number = 0;
    struct error err = {};
    const enum status st = lang_line_follow(w->line, &w->made_of, false, w->stop, &number, &err);
    platform_mutex_lock(w->lock);
    w->st = *w->over ? status_failed : st; // the other was first
    w->err = err;
    *w->over = true;
    platform_mutex_unlock(w->lock);
    retry_ready_tell(w->told);
}

struct split_over {
    struct platform_mutex *lock;
    bool *over;
};

static bool split_is_over(void *ctx) {
    struct split_over *o = ctx;
    platform_mutex_lock(o->lock);
    const bool over = *o->over;
    platform_mutex_unlock(o->lock);
    return over;
}

// Until either has news, or can't be waited at.
STATUS static enum status split_follow_both(struct split *s, str service, str ix, struct retry_stop *stop, struct error *err) {
    struct platform_mutex lock;
    platform_mutex_init(&lock);
    bool over = false;
    struct retry_ready *told = retry_ready_new();
    const struct lang_line *lines[] = {&s->service, &s->ix};
    const str follows[] = {service, ix};
    struct split_wait w[2];
    struct platform_thread *threads[2] = {};
    enum status st = status_ok;
    size_t begun = 0;
    for (; begun < 2; begun++) {
        w[begun] = (struct split_wait){
            .line = lines[begun], .stop = retry_stop_new(), .told = told, .lock = &lock, .over = &over, .st = status_failed};
        lang_made_of_init(&w[begun].made_of);
        buf_put(&w[begun].made_of.follow, follows[begun]);
        if (platform_thread_start(split_waits, &w[begun], 0, "mail's wait", &threads[begun], err) != status_ok) {
            st = status_failed;
            lang_made_of_drop(&w[begun].made_of);
            retry_stop_free(w[begun].stop);
            break;
        }
    }
    if (st == status_ok) {
        st = retry_ready_wait(told, STR("news of the mail"), retry_no_limit, stop, split_is_over, &(struct split_over){&lock, &over}, err);
    }
    const bool heard = st == status_ok;
    platform_mutex_lock(&lock);
    over = true;
    platform_mutex_unlock(&lock);
    for (size_t i = 0; i < begun; i++) {
        retry_stop_now(w[i].stop);
        platform_thread_join(threads[i]);
    }
    if (heard) {
        st = w[0].st == status_ok || w[1].st == status_ok ? status_ok : status_failed;
        if (st != status_ok) {
            *err = w[0].err.text[0] != '\0' ? w[0].err : w[1].err;
        }
    }
    for (size_t i = 0; i < begun; i++) {
        lang_made_of_drop(&w[i].made_of);
        retry_stop_free(w[i].stop);
    }
    retry_ready_free(told);
    platform_mutex_finish(&lock);
    return st;
}

STATUS static enum status split_follow(void *backend, str follow, struct retry_stop *stop, struct buf *told, struct error *err) {
    struct split *s = backend;
    const char of = follow.len > 0 ? follow.ptr[0] : '\0';
    uint64_t number = 0;
    enum status st = status_failed;
    if (of == 'b' && follow.len >= 9 && decimal_parse_u64(str_slice(follow, 1, 8), follow.len - 9, &number)) {
        const str rest = str_slice(follow, 9, follow.len - 9);
        st = split_follow_both(s, str_slice(rest, 0, number), str_slice(rest, number, rest.len - number), stop, err);
        number = 0;
    } else if (of == 's' || of == 'i') {
        struct lang_made_of made;
        lang_made_of_init(&made);
        buf_put(&made.follow, str_slice(follow, 1, follow.len - 1));
        st = lang_line_follow(of == 's' ? &s->service : &s->ix, &made, false, stop, &number, err);
        lang_made_of_drop(&made);
    } else {
        error_set(err, "it isn't known where that was asked");
    }
    if (st == status_ok) {
        lang_line_told_put(number, told);
    }
    return st;
}

struct lang_line tmail_split_line(struct lang_line service, struct lang_line ix, bool sends) {
    struct split *s = ALLOC(alloc_process(), struct split, 1); // the process's: lines are never let go
    *s = (struct split){.service = service, .ix = ix, .sends = sends};
    return (struct lang_line){.here = split_here, .follow_here = split_follow, .backend = s};
}

bool tmail_split_is(const struct lang_line *line) { return line->here == split_here; }

bool tmail_split_sends(const struct lang_line *line) { return tmail_split_is(line) && ((const struct split *)line->backend)->sends; }
