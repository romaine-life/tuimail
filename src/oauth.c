// oauth.rs's providers, ported: which servers sign in with Microsoft or Google, and the app an
// account signs in as. Signing in itself (the loopback listener, the token requests) comes with the
// network (ORD-362).
#include "tmail.h"

str tmail_provider_name(enum tmail_provider provider) {
    switch (provider) {
    case tmail_provider_none:
        return STR("");
    case tmail_provider_microsoft:
        return STR("Microsoft");
    case tmail_provider_google:
        return STR("Google");
    }
    return STR("");
}

static const str oauth_microsoft_smtp[] = {STR("smtp.office365.com"), STR("smtp-mail.outlook.com")};
static const str oauth_google_smtp[] = {STR("smtp.gmail.com")};

size_t tmail_provider_smtp_hosts(enum tmail_provider provider, const str **hosts) {
    switch (provider) {
    case tmail_provider_none:
        *hosts = nullptr;
        return 0;
    case tmail_provider_microsoft:
        *hosts = oauth_microsoft_smtp;
        return sizeof oauth_microsoft_smtp / sizeof oauth_microsoft_smtp[0];
    case tmail_provider_google:
        *hosts = oauth_google_smtp;
        return sizeof oauth_google_smtp / sizeof oauth_google_smtp[0];
    }
    *hosts = nullptr;
    return 0;
}

static const str oauth_microsoft_hosts[] = {STR("outlook.office365.com"), STR("outlook.office.com"),
                                            STR("imap-mail.outlook.com"), STR("pop-mail.outlook.com")};
static const str oauth_google_hosts[] = {STR("imap.gmail.com"), STR("pop.gmail.com")};

static bool oauth_listed(str host, const str *list, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (str_eq(host, list[i])) {
            return true;
        }
    }
    return false;
}

enum tmail_provider tmail_oauth_provider_for(const struct tmail_account *account) {
    struct buf host;
    buf_init(&host, alloc_heap());
    tmail_to_lower(tmail_trim(buf_str(&account->host)), &host);
    str h = buf_str(&host);
    while (h.len > 0 && h.ptr[h.len - 1] == '.') {
        h.len--;
    }
    enum tmail_provider provider = tmail_provider_none;
    if (oauth_listed(h, oauth_microsoft_hosts, sizeof oauth_microsoft_hosts / sizeof oauth_microsoft_hosts[0])) {
        provider = tmail_provider_microsoft;
    } else if (oauth_listed(h, oauth_google_hosts, sizeof oauth_google_hosts / sizeof oauth_google_hosts[0])) {
        provider = tmail_provider_google;
    }
    buf_drop(&host);
    return provider;
}

// tuimail's own apps, by provider: Google's secret for a desktop app isn't one, and Microsoft has none.
static const struct {
    str id;
    str secret;
} oauth_built_in_apps[] = {
    [tmail_provider_none] = {STR(""), STR("")},
    [tmail_provider_microsoft] = {STR(TMAIL_MICROSOFT_CLIENT_ID), STR("")},
    [tmail_provider_google] = {STR(TMAIL_GOOGLE_CLIENT_ID), STR(TMAIL_GOOGLE_CLIENT_SECRET)},
};

bool tmail_oauth_client_for(const struct tmail_account *account, struct tmail_oauth_client *out) {
    enum tmail_provider provider = tmail_oauth_provider_for(account);
    if (provider == tmail_provider_none) {
        return false;
    }
    str id = tmail_trim(buf_str(&account->oauth_client_id));
    str secret = tmail_trim(buf_str(&account->oauth_client_secret));
    if (id.len == 0) {
        id = oauth_built_in_apps[provider].id;
        secret = oauth_built_in_apps[provider].secret;
    }
    if (id.len == 0) {
        return false;
    }
    *out = (struct tmail_oauth_client){.provider = provider, .id = id, .secret = secret};
    return true;
}

bool tmail_oauth_built_in(const struct tmail_account *account) {
    return account->auth == tmail_auth_oauth2 && account->password_command.len == 0;
}
