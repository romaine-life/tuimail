// The job that fetches the mail, as ix runs it on this PC while the backend gives it to it (house_backend_pc.h's jobs).
//
// IT IS ON: it signs in to the house's accounts, and no window does. With nullptr in &tmail_house_servers' place it
// signs in nowhere and reaches nobody, and the windows show what is there (README.md, "Fetched once for the house").
#include <house_backend_pc.h>

#include "fetch.h"

static bool holds(void *ctx, uint64_t *until_ms) {
    (void)ctx;
    return house_backend_pc_holds(STR(HOUSE_BACKEND_JOB_MAIL), until_ms);
}

enum status tmail_job_here(struct error *err) {
    const struct tmail_fetch_options options = {
        .servers = &tmail_house_servers,
        .may = holds,
    };
    // The process's: it is never let go.
    return house_backend_pc_job(&(struct house_backend_job){.name = HOUSE_BACKEND_JOB_MAIL,
                                                            .run = tmail_fetch_run,
                                                            .ctx = tmail_fetch_new(&options)},
                                err);
}
