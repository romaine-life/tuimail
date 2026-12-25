// What he asked that may take a server long, or that no mail server is asked: on a thread and a connection of its own,
// so neither new mail nor his other changes wait for it (fetch.h).
//
// A search of a folder's whole messages is made again when it was cut off. A one-click unsubscribe is made once: it is
// "begun" in the database before the list's site is told anything, and one found begun may have been told, so he is
// told that and it is never made again by itself.
#include "fetch_in.h"

#include "platform/core.h"
#include "tuimail/calls.h"

// The most a search gives, the newest.
#define ASIDE_FOUND ((size_t)200)
// How often a connection may be lost over one search before it is given up.
#define ASIDE_TRIES 3U
// The connection is kept this long for a next search.
#define ASIDE_KEPT_MS 60000U

#define ASIDE_UNSURE STR("The list may have been told: the connection was lost before its site answered")

struct aside {
    struct tmail_fetch_account *a;
    struct tmail_imap im;
    bool up;
    uint32_t tried_id; // the search that lost the connection last, and how often in a row
    uint32_t tried;
};

static bool aside_is(const struct tmail_rec_asked *r, const char *kind) { return str_eq(r->kind, str_from(kind)); }

bool tmail_fetch_is_aside(const struct tmail_rec_asked *r) {
    return aside_is(r, "search") || aside_is(r, "unsubscribe");
}

static enum tmail_fetch_end aside_set(struct tmail_fetch_account *a, const struct tmail_rec_asked *r, str state,
                                      str why) {
    const struct tmail_rec_set_asked_ask ask = {
        .account = buf_str(&a->id), .id = r->id, .state = state, .why = why, .at = tmail_fetch_now()};
    enum status st =
        tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask, &(struct tmail_rec_set_asked_answer){});
    return st == status_ok ? tmail_fetch_more : tmail_fetch_home;
}

static enum tmail_fetch_end aside_refused(struct tmail_fetch_account *a, const struct tmail_rec_asked *r,
                                          const struct tmail_err *err) {
    struct buf why;
    buf_init(&why, alloc_heap());
    tmail_one_line(tmail_err_text(err), 300, &why);
    enum tmail_fetch_end end = aside_set(a, r, STR("failed"), buf_str(&why));
    buf_drop(&why);
    return end;
}

// ---- a search of a folder

static void aside_down(struct aside *s) {
    if (s->up) {
        tmail_imap_drop(&s->im);
        s->up = false;
    }
}

// The headers of those of uids, sorted, that aren't kept, put: he is shown what was found though the older mail is
// still to come.
static enum tmail_fetch_end aside_headers(struct aside *s, str folder, const struct tmail_u32s *uids) {
    struct tmail_fetch_account *a = s->a;
    struct tmail_u32s kept = {0}, lacking = {0};
    struct tmail_headers got = {0};
    struct tmail_err err;
    enum tmail_fetch_end end = tmail_fetch_more;
    if (uids->len > 0 && tmail_store_uids(&a->store, buf_str(&a->id), folder, uids->items[0],
                                          uids->items[uids->len - 1], &kept, alloc_heap(), &err) != status_ok) {
        end = tmail_fetch_home;
    }
    for (size_t i = 0, k = 0; i < uids->len; i++) {
        while (k < kept.len && kept.items[k] < uids->items[i]) {
            k++;
        }
        if (k == kept.len || kept.items[k] != uids->items[i]) {
            *DECL_PUSH(lacking, alloc_heap()) = uids->items[i];
        }
    }
    if (end == tmail_fetch_more && lacking.len > 0) {
        if (tmail_imap_headers(&s->im, lacking.items, lacking.len, &got, &err) != status_ok) {
            end = tmail_fetch_lost;
        } else if (tmail_fetch_put(a, folder, got.items, got.len) != status_ok) {
            end = tmail_fetch_home;
        }
    }
    tmail_headers_drop(&got);
    tmail_u32s_drop(&lacking);
    tmail_u32s_drop(&kept);
    return end;
}

static enum tmail_fetch_end aside_search(struct aside *s, const struct tmail_rec_asked *r) {
    struct tmail_fetch_account *a = s->a;
    struct tmail_err err;
    if (!s->up) {
        if (tmail_imap_login_with(a->creds, &a->incoming, &s->im, &err) != status_ok) {
            return tmail_fetch_lost; // why, the account says
        }
        s->up = true;
    }
    if (!str_eq(r->state, STR("begun")) && aside_set(a, r, STR("begun"), STR("")) != tmail_fetch_more) {
        return tmail_fetch_home;
    }
    struct tmail_imap_selected selected;
    if (tmail_imap_examine(&s->im, r->folder, &selected, &err) != status_ok) {
        return tmail_imap_said(&err) ? aside_refused(a, r, &err) : tmail_fetch_lost;
    }
    uint32_t uidvalidity = selected.uidvalidity;
    tmail_imap_selected_drop(&selected);
    struct tmail_u32s uids = {0};
    struct buf criteria;
    buf_init(&criteria, alloc_heap());
    enum tmail_fetch_end end = tmail_fetch_more;
    if (!tmail_imap_search_criteria(r->query, &criteria)) {
        end = aside_set(a, r, STR("failed"), STR("there is no word to search for"));
    } else if (tmail_imap_search(&s->im, buf_str(&criteria), &uids, &err) != status_ok) {
        end = tmail_imap_said(&err) ? aside_refused(a, r, &err) : tmail_fetch_lost;
    } else {
        size_t skip = uids.len > ASIDE_FOUND ? uids.len - ASIDE_FOUND : 0;
        const struct tmail_u32s newest = {.items = skip > 0 ? &uids.items[skip] : uids.items, .len = uids.len - skip};
        end = aside_headers(s, r->folder, &newest);
        const struct tmail_rec_set_asked_ask ask = {.account = buf_str(&a->id),
                                                    .id = r->id,
                                                    .state = STR("found"),
                                                    .at = tmail_fetch_now(),
                                                    .uids = {newest.items, newest.len},
                                                    .uidvalidity = uidvalidity};
        if (end == tmail_fetch_more && tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask,
                                                       &(struct tmail_rec_set_asked_answer){}) != status_ok) {
            end = tmail_fetch_home;
        }
    }
    buf_drop(&criteria);
    tmail_u32s_drop(&uids);
    return end;
}

// ---- a list told once

struct aside_click {
    struct tmail_fetch_account *a;
    const struct tmail_rec_asked *r;
    bool held;  // it can't be asked by this PC now
    bool begun; // its site may have been told from here on
};

static bool aside_begin(void *ctx) {
    struct aside_click *c = ctx;
    c->begun = tmail_fetch_may(c->a) && aside_set(c->a, c->r, STR("begun"), STR("")) == tmail_fetch_more;
    c->held = !c->begun;
    return c->begun;
}

static enum tmail_fetch_end aside_unsubscribe(struct tmail_fetch_account *a, const struct tmail_rec_asked *r) {
    if (str_eq(r->state, STR("begun"))) {
        return aside_set(a, r, STR("failed"), ASIDE_UNSURE);
    }
    // The link is of the mail, somebody else's: looked at again here, where it is asked.
    struct tmail_unsub_target target;
    if (!tmail_one_click_target(r->link, &target, alloc_heap())) {
        return aside_set(a, r, STR("failed"), STR("its link isn't one tuimail asks"));
    }
    struct aside_click c = {.a = a, .r = r};
    const struct tmail_one_click_way way = {
        .to = tmail_fetch_lists(a), .begin = aside_begin, .using = tmail_fetch_using, .begin_ctx = &c, .using_ctx = a};
    bool answered = false;
    struct tmail_err err;
    enum status s = tmail_one_click(&target, &way, &answered, &err);
    tmail_unsub_target_drop(&target);
    if (s == status_ok) {
        // Told: what is left is to say so, which is tried a few times, as the list isn't told again.
        const struct tmail_rec_set_asked_ask ask = {.account = buf_str(&a->id), .id = r->id, .at = tmail_fetch_now()};
        for (unsigned tries = 0; tries < ASIDE_TRIES; tries++) {
            if (tmail_fetch_ask(a, &tmail_rec_set_asked_call, alloc_heap(), &ask,
                                &(struct tmail_rec_set_asked_answer){}) == status_ok) {
                return tmail_fetch_more;
            }
            if (!retry_pause(a->stop, 500)) {
                break;
            }
        }
        return tmail_fetch_home;
    }
    if (c.held || (!c.begun && !tmail_fetch_may(a))) {
        return tmail_fetch_home; // asked again, by the PC that may
    }
    tmail_fetch_log(a, STR("unsubscribing"), err.class);
    return c.begun && !answered ? aside_set(a, r, STR("failed"), ASIDE_UNSURE) : aside_refused(a, r, &err);
}

// ---- each in its turn

// Those there are now. One of them that has to be left for later leaves the others to be made.
static enum tmail_fetch_end aside_all(struct aside *s) {
    struct tmail_fetch_account *a = s->a;
    struct alloc_arena arena;
    alloc_arena_init(&arena, alloc_heap());
    struct tmail_rec_asks_answer got = {};
    const struct tmail_rec_asks_ask ask = {.account = buf_str(&a->id), .to_make = true};
    enum tmail_fetch_end end = tmail_fetch_ask(a, &tmail_rec_asks_call, &arena.allocator, &ask, &got) == status_ok
                                   ? tmail_fetch_idle
                                   : tmail_fetch_home;
    bool lost = false;
    // Lists first: they wait for no mail server.
    for (unsigned searches = 0; searches < 2; searches++) {
        for (size_t i = 0; end != tmail_fetch_home && i < got.asked.len; i++) {
            const struct tmail_rec_asked *r = &got.asked.items[i];
            if (!aside_is(r, searches == 1 ? "search" : "unsubscribe") || (searches == 1 && lost)) {
                continue;
            }
            if (!tmail_fetch_may(a)) {
                end = tmail_fetch_home;
                break;
            }
            enum tmail_fetch_end one = searches == 1 ? aside_search(s, r) : aside_unsubscribe(a, r);
            if (one == tmail_fetch_lost) {
                bool over = s->up; // it was lost over this search, and not before it could be asked
                aside_down(s);
                lost = true;
                s->tried = over && s->tried_id == r->id ? s->tried + 1 : over;
                s->tried_id = r->id;
                if (s->tried >= ASIDE_TRIES && !tmail_fetch_ended(a)) {
                    s->tried = 0;
                    one = aside_set(a, r, STR("failed"), STR("the connection was lost over it three times"));
                }
            }
            end = one == tmail_fetch_home ? one : end;
        }
    }
    alloc_arena_finish(&arena);
    return end == tmail_fetch_idle && lost ? tmail_fetch_lost : end;
}

static bool aside_woken(void *ctx) {
    struct tmail_fetch_account *a = ctx;
    platform_mutex_lock(&a->lock);
    bool woken = a->ended || a->aside;
    platform_mutex_unlock(&a->lock);
    return woken;
}

void tmail_fetch_aside(struct tmail_fetch_account *a) {
    const struct tmail_fetch_paces *paces = tmail_fetch_paces_of(a);
    struct aside s = {.a = a};
    struct retry_pace pace = {.first_ms = paces->again_ms, .max_ms = paces->again_most_ms};
    uint64_t at = retry_no_limit; // when it looks though nobody told it
    while (!tmail_fetch_ended(a)) {
        struct error err;
        bool told = retry_ready_wait_until(a->told, STR("something to ask aside"), at, a->stop, aside_woken, a, &err) ==
                    status_ok;
        if (tmail_fetch_ended(a)) {
            break;
        }
        platform_mutex_lock(&a->lock);
        a->aside = false;
        platform_mutex_unlock(&a->lock);
        if (!told && s.up) {
            aside_down(&s); // no next one came
            at = retry_no_limit;
            continue;
        }
        enum tmail_fetch_end end = aside_all(&s);
        if (end == tmail_fetch_lost || end == tmail_fetch_home) {
            retry_pace_failed(&pace);
            at = pace.at_ms;
            aside_down(&s);
        } else {
            retry_pace_worked(&pace);
            at = s.up ? platform_timer_ms() + ASIDE_KEPT_MS : retry_no_limit;
        }
    }
    aside_down(&s);
}
