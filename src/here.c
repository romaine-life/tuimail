// The job that fetches the mail, as ix runs it on this PC while the backend gives it to it (house_backend_pc.h's jobs).
//
// THE SWITCH is the one line below. With nullptr for its servers the job signs in nowhere, and as no window does either, no
// mail comes or goes, which it then says (README.md, "On, and off again").
#include <house_backend_pc.h>

#include "bring.h"
#include "fetch.h"

static const struct tmail_fetch_servers *const here_servers = &tmail_house_servers;

// THE OTHER: true, and the job makes what is asked of the servers, sending above all, and fetches nothing. For when the
// windows read the mail at the cluster's tuimail, and it changes it, but sending is still ix's.
static const bool here_asked_alone = false;

bool tmail_job_fetches(void) {
    return here_servers != nullptr;
}

static bool holds(void *ctx, uint64_t *until_ms) {
    (void)ctx;
    return house_backend_pc_holds(STR(HOUSE_BACKEND_JOB_MAIL), until_ms);
}

enum status tmail_job_here(struct error *err) {
    const struct tmail_fetch_options options = {
        .servers = here_servers,
        .asked_alone = here_asked_alone,
        .may = holds,
    };
    // The process's: it is never let go.
    struct tmail_fetch *fetch = tmail_fetch_new(&options);
    if (options.servers != nullptr) {
        tmail_secrets_watch(tmail_fetch_accounts_changed, fetch); // so a PC that is given the job has the sign-ins already
    }
    return house_backend_pc_job(&(struct house_backend_job){.name = HOUSE_BACKEND_JOB_MAIL,
                                                            .run = tmail_fetch_run,
                                                            .ctx = fetch},
                                err);
}
