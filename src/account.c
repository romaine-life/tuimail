// account.rs, ported: accounts.toml, what each account says, and what's wrong with one.
//
// Not as the Rust (ORD-362, ORD-166): an account whose password comes from password_command
// (password = "command", or OAuth2 with a password_command) is refused, since no program of the
// user's is run; so is OAuth2 at servers that aren't Microsoft's or Google's, which only a command
// could sign in to.
#include "tmail.h"

#include <string.h>

#include "platform.h"

DECL_DESCRIBE_CHOICE(tmail_protocol, TMAIL_PROTOCOL);
DECL_DESCRIBE_CHOICE(tmail_security, TMAIL_SECURITY);
DECL_DESCRIBE_CHOICE(tmail_auth, TMAIL_AUTH);
DECL_DESCRIBE_CHOICE(tmail_password_from, TMAIL_PASSWORD_FROM);

static void account_defaults(void *value, struct allocator *a) {
    (void)a;
    struct tmail_account *account = value;
    account->leave_on_server = true;
}

DECL_DESCRIBE(tmail_account, TMAIL_ACCOUNT, .defaulted = true, .defaults = account_defaults);

// The file: [[account]] tables.
#define ACCOUNTS_FILE(X) X(list(record(tmail_account)), accounts, "account", .flags = DECL_DEFAULT)
DECL_RECORD(tmail_accounts_file, ACCOUNTS_FILE);
DECL_DESCRIBE(tmail_accounts_file, ACCOUNTS_FILE);

static void account_file_drop(struct tmail_accounts_file *file) {
    decl_drop(&tmail_accounts_file_decl, file);
}

void tmail_accounts_drop(struct tmail_accounts *list) {
    struct tmail_accounts_file file = {0};
    file.accounts.a = list->a;
    file.accounts.items = list->items;
    file.accounts.len = list->len;
    file.accounts.cap = list->cap;
    account_file_drop(&file);
    *list = (struct tmail_accounts){0};
}

void tmail_account_init(struct tmail_account *out, struct allocator *a) {
    *out = (struct tmail_account){0};
    account_defaults(out, a);
}

void tmail_account_copy(struct tmail_account *dst, const struct tmail_account *src, struct allocator *a) {
    struct buf json;
    buf_init(&json, alloc_heap());
    decl_json_write(&tmail_account_decl, src, decl_json_compact, &json);
    struct error err;
    if (decl_json_read(&tmail_account_decl, buf_str(&json), dst, a, &err) != status_ok) {
        fault("an account doesn't read back: %s", err.text);
    }
    buf_drop(&json);
}

bool tmail_account_eq(const struct tmail_account *x, const struct tmail_account *y) {
    struct buf one;
    struct buf two;
    buf_init(&one, alloc_heap());
    buf_init(&two, alloc_heap());
    decl_json_write(&tmail_account_decl, x, decl_json_compact, &one);
    decl_json_write(&tmail_account_decl, y, decl_json_compact, &two);
    bool same = str_eq(buf_str(&one), buf_str(&two));
    buf_drop(&one);
    buf_drop(&two);
    return same;
}

void tmail_account_id(const struct tmail_account *account, struct buf *out) {
    tmail_to_lower(tmail_trim(buf_str(&account->email)), out);
}

void tmail_account_shown_name(const struct tmail_account *account, struct buf *out) {
    str name = buf_str(&account->name);
    tmail_one_line(tmail_trim(name).len == 0 ? buf_str(&account->email) : name, 60, out);
}

// Where the last @ is, or s.len.
static size_t account_last_at(str s) {
    for (size_t i = s.len; i > 0; i--) {
        if (s.ptr[i - 1] == '@') {
            return i - 1;
        }
    }
    return s.len;
}

void tmail_account_short_name(const struct tmail_account *account, struct buf *out) {
    if (tmail_trim(buf_str(&account->name)).len > 0) {
        tmail_account_shown_name(account, out);
        return;
    }
    str email = tmail_trim(buf_str(&account->email));
    tmail_one_line(str_slice(email, 0, account_last_at(email)), 60, out);
}

str tmail_account_username(const struct tmail_account *account) {
    str name = tmail_trim(buf_str(&account->username));
    return name.len == 0 ? tmail_trim(buf_str(&account->email)) : name;
}

str tmail_account_smtp_username(const struct tmail_account *account) {
    str name = tmail_trim(buf_str(&account->smtp_username));
    return name.len == 0 ? tmail_account_username(account) : name;
}

uint16_t tmail_account_port(const struct tmail_account *account) {
    if (account->port.some) {
        return account->port.value;
    }
    bool tls = account->security == tmail_security_tls;
    switch (account->protocol) {
    case tmail_protocol_imap:
        return tls ? 993 : 143;
    case tmail_protocol_pop3:
        return tls ? 995 : 110;
    }
    return 993;
}

uint16_t tmail_account_smtp_port(const struct tmail_account *account) {
    if (account->smtp_port.some) {
        return account->smtp_port.value;
    }
    switch (account->smtp_security) {
    case tmail_security_tls:
        return 465;
    case tmail_security_starttls:
        return 587;
    case tmail_security_none:
        return 25;
    }
    return 465;
}

// s in ASCII lower case, appended (str::to_ascii_lowercase).
static void account_ascii_lower(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        buf_put_byte(out, c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c);
    }
}

bool tmail_account_save_sent(const struct tmail_account *account) {
    if (account->save_sent.some) {
        return account->save_sent.value;
    }
    struct buf host;
    buf_init(&host, alloc_heap());
    account_ascii_lower(buf_str(&account->smtp_host), &host);
    str h = buf_str(&host);
    bool theirs = str_ends_with(h, STR("gmail.com")) || str_ends_with(h, STR("googlemail.com")) ||
                  str_ends_with(h, STR("office365.com")) || str_ends_with(h, STR("outlook.com")) ||
                  (tmail_is_local(h) && tmail_account_smtp_port(account) == 1025);
    buf_drop(&host);
    return !theirs;
}

static bool account_has_control(str s) {
    size_t at = 0;
    while (at < s.len) {
        if (tmail_is_control(tmail_utf8_next(s, &at))) {
            return true;
        }
    }
    return false;
}

bool tmail_account_problem(const struct tmail_account *account, struct buf *out) {
    if (!tmail_valid_address(tmail_trim(buf_str(&account->email)))) {
        buf_put(out, STR("its email address isn't one"));
        return true;
    }
    if (!tmail_valid_host(buf_str(&account->host))) {
        buf_put(out, STR("its server (host) isn't a host name"));
        return true;
    }
    if (!tmail_valid_host(buf_str(&account->smtp_host))) {
        buf_put(out, STR("its sending server (smtp_host) isn't a host name"));
        return true;
    }
    if (account->security == tmail_security_none && !tmail_is_local(buf_str(&account->host))) {
        buf_put(out, STR("security = \"none\" is only for a server on this computer, not "));
        tmail_one_line(buf_str(&account->host), 60, out);
        return true;
    }
    if (account->smtp_security == tmail_security_none && !tmail_is_local(buf_str(&account->smtp_host))) {
        buf_put(out, STR("smtp_security = \"none\" is only for a server on this computer, not "));
        tmail_one_line(buf_str(&account->smtp_host), 60, out);
        return true;
    }
    if (account_has_control(tmail_account_username(account)) ||
        account_has_control(tmail_account_smtp_username(account))) {
        buf_put(out, STR("its username has control characters"));
        return true;
    }
    if (tmail_oauth_built_in(account)) {
        enum tmail_provider provider = tmail_oauth_provider_for(account);
        struct tmail_oauth_client client;
        if (provider == tmail_provider_none) {
            buf_put(out, STR("OAuth2 signs in here with Microsoft or Google only (other servers' password_command "
                             "isn't supported: ORD-166)"));
            return true;
        }
        str name = tmail_provider_name(provider);
        if (!tmail_oauth_client_for(account, &client)) {
            buf_format(out, "signing in with %.*s needs oauth_client_id (see OAuth2 in tuimail's README)",
                       (int)name.len, name.ptr);
            return true;
        }
        // The token is the user's mailbox at that provider: never sent to another server to log in
        // with.
        struct buf smtp;
        buf_init(&smtp, alloc_heap());
        str trimmed = tmail_trim(buf_str(&account->smtp_host));
        while (trimmed.len > 0 && trimmed.ptr[trimmed.len - 1] == '.') {
            trimmed.len--;
        }
        tmail_to_lower(trimmed, &smtp);
        const str *hosts = nullptr;
        size_t count = tmail_provider_smtp_hosts(provider, &hosts);
        bool listed = false;
        for (size_t i = 0; i < count; i++) {
            listed = listed || str_eq(buf_str(&smtp), hosts[i]);
        }
        buf_drop(&smtp);
        if (!listed) {
            buf_format(out, "signing in with %.*s sends mail through ", (int)name.len, name.ptr);
            for (size_t i = 0; i < count; i++) {
                if (i > 0) {
                    buf_put(out, STR(" or "));
                }
                buf_put(out, hosts[i]);
            }
            buf_put(out, STR(" only, not "));
            tmail_one_line(buf_str(&account->smtp_host), 60, out);
            return true;
        }
    }
    bool needs_command = account->password == tmail_password_command ||
                         (account->auth == tmail_auth_oauth2 && !tmail_oauth_built_in(account));
    if (needs_command) {
        buf_put(out, STR("password_command isn't supported in this tuimail (ORD-166): use password = \"keychain\" "
                         "or \"ask\""));
        return true;
    }
    if (account->certificate.some) {
        str cert = buf_str(&account->certificate.value);
        if (!platform_path_is_absolute(cert) || tmail_maybe_remote(cert)) {
            buf_put(out, STR("certificate must be a full path to a file on this computer"));
            return true;
        }
    }
    return false;
}

bool tmail_is_local(str host) {
    struct buf lower;
    buf_init(&lower, alloc_heap());
    account_ascii_lower(tmail_trim(host), &lower);
    str h = buf_str(&lower);
    bool local = str_eq(h, STR("localhost")) || str_eq(h, STR("127.0.0.1")) || str_eq(h, STR("::1")) ||
                 str_eq(h, STR("[::1]"));
    buf_drop(&lower);
    return local;
}

bool tmail_valid_host(str host) {
    if (host.len == 0 || host.len > 253) {
        return false;
    }
    for (size_t i = 0; i < host.len; i++) {
        char c = host.ptr[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                  c == '-' || c == ':' || c == '[' || c == ']' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool tmail_valid_address(str addr) {
    size_t at = account_last_at(addr);
    if (at == addr.len) {
        return false;
    }
    str local = str_slice(addr, 0, at);
    str domain = str_slice(addr, at + 1, addr.len);
    if (local.len == 0 || domain.len == 0 || str_find(local, STR("@")) < local.len || addr.len > 254) {
        return false;
    }
    size_t i = 0;
    while (i < addr.len) {
        uint32_t c = tmail_utf8_next(addr, &i);
        if (tmail_is_whitespace(c) || tmail_is_control(c) || tmail_is_hidden(c) || c == '<' || c == '>' ||
            c == ',' || c == ';' || c == '"' || c == '\\' || c == '(' || c == ')' || c == '[' || c == ']' ||
            c == ':') {
            return false;
        }
    }
    return domain.ptr[0] != '.' && domain.ptr[domain.len - 1] != '.';
}

void tmail_accounts_path(str data_dir, struct buf *out) {
    platform_path_join(out, data_dir, STR("accounts.toml"));
}

// Whether key is one of an account's.
static bool account_known_key(str key) {
    size_t count = 0;
    const struct decl_field *fields = tmail_account_decl.fields(&count);
    for (size_t i = 0; i < count; i++) {
        if (str_eq(fields[i].key, key)) {
            return true;
        }
    }
    return false;
}

static void account_unknown(struct tmail_bufs *warnings, str key, struct allocator *a) {
    struct buf line;
    buf_init(&line, a);
    buf_put(&line, STR("accounts.toml: tuimail doesn't know "));
    tmail_one_line(key, 40, &line);
    tmail_bufs_push(warnings, buf_str(&line), a);
    buf_drop(&line);
}

// Keys in the file tuimail doesn't read: at the top, then in each [[account]] table, each table's in
// byte order.
static void account_unknown_keys(str text, struct tmail_bufs *warnings, struct allocator *a) {
    struct decl_toml_value table = {0};
    struct error err;
    if (decl_toml_parse(text, &table, a, &err) != status_ok) {
        return;
    }
    for (size_t i = 0; i < table.keys.len; i++) {
        str key = buf_str(&table.keys.items[i]);
        if (!str_eq(key, STR("account"))) {
            account_unknown(warnings, key, a);
        }
    }
    const struct decl_toml_value *list = decl_toml_get(&table, STR("account"));
    if (list != nullptr && list->kind == decl_toml_array) {
        for (size_t i = 0; i < list->items.len; i++) {
            const struct decl_toml_value *account = &list->items.items[i];
            if (account->kind != decl_toml_table) {
                continue;
            }
            for (size_t k = 0; k < account->keys.len; k++) {
                str key = buf_str(&account->keys.items[k]);
                if (!account_known_key(key)) {
                    account_unknown(warnings, key, a);
                }
            }
        }
    }
    decl_toml_value_drop(&table);
}

// The file read, or an empty one when there's none and missing_is_empty. what is the context of a
// file that doesn't read: "is invalid" or "is invalid, so it wasn't changed".
STATUS static enum status account_read_file(str path, bool missing_is_empty, const char *what, struct buf *text,
                                            struct tmail_accounts_file *file, struct allocator *a, struct error *err) {
    struct buf shown;
    buf_init(&shown, a);
    tmail_shown(path, &shown);
    *file = (struct tmail_accounts_file){0};
    enum status result = status_ok;
    bool missing = false;
    struct error cause;
    if (tmail_read_small(path, text, &missing, &cause) != status_ok) {
        if (!(missing && missing_is_empty)) {
            error_set(err, "cannot read %.*s: %s", (int)shown.len, shown.ptr, cause.text);
            result = status_failed;
        }
    } else if (decl_toml_read(&tmail_accounts_file_decl, buf_str(text), file, a, &cause) != status_ok) {
        error_set(err, "%.*s %s: %s", (int)shown.len, shown.ptr, what, cause.text);
        result = status_failed;
    }
    buf_drop(&shown);
    return result;
}

STATUS enum status tmail_accounts_load(str path, struct tmail_accounts *out, struct tmail_bufs *warnings,
                                       struct allocator *a, struct error *err) {
    *out = (struct tmail_accounts){0};
    *warnings = (struct tmail_bufs){0};
    struct buf text;
    buf_init(&text, a);
    struct tmail_accounts_file file;
    if (account_read_file(path, true, "is invalid", &text, &file, a, err) != status_ok) {
        buf_drop(&text);
        return status_failed;
    }
    account_unknown_keys(buf_str(&text), warnings, a);
    buf_drop(&text);
    struct buf line;
    buf_init(&line, a);
    struct buf id;
    buf_init(&id, a);
    struct buf other;
    buf_init(&other, a);
    for (size_t i = 0; i < file.accounts.len; i++) {
        struct tmail_account *account = &file.accounts.items[i];
        buf_clear(&line);
        buf_clear(&id);
        tmail_account_id(account, &id);
        bool twice = false;
        for (size_t k = 0; k < out->len && !twice; k++) {
            buf_clear(&other);
            tmail_account_id(&out->items[k], &other);
            twice = str_eq(buf_str(&id), buf_str(&other));
        }
        struct buf problem;
        buf_init(&problem, a);
        if (tmail_account_problem(account, &problem)) {
            buf_put(&line, STR("the account "));
            tmail_account_shown_name(account, &line);
            buf_put(&line, STR(" can't be used: "));
            buf_put(&line, buf_str(&problem));
        } else if (twice) {
            tmail_one_line(buf_str(&account->email), 60, &line);
            buf_put(&line, STR(" is in accounts.toml twice; the first is used"));
        }
        buf_drop(&problem);
        if (line.len > 0) {
            tmail_bufs_push(warnings, buf_str(&line), a);
            decl_drop(&tmail_account_decl, account);
        } else {
            struct tmail_account *kept = DECL_PUSH(*out, a);
            *kept = *account;
            memset(account, 0, sizeof *account);
        }
    }
    buf_drop(&line);
    buf_drop(&id);
    buf_drop(&other);
    file.accounts.len = 0;
    account_file_drop(&file);
    return status_ok;
}

static const char account_header[] = "# tuimail's accounts. Passwords aren't kept here: see `password` in\n"
                                     "# tuimail's README. Edit while tuimail isn't running.\n\n";

STATUS static enum status account_write(str path, const struct tmail_accounts_file *file, struct error *err) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_put(&text, STR(account_header));
    decl_toml_write(&tmail_accounts_file_decl, file, &text);
    enum status result = status_ok;
    struct error cause;
    if (tmail_write_private(path, buf_str(&text), &cause) != status_ok) {
        struct buf shown;
        buf_init(&shown, alloc_heap());
        tmail_shown(path, &shown);
        error_set(err, "cannot write %.*s: %s", (int)shown.len, shown.ptr, cause.text);
        buf_drop(&shown);
        result = status_failed;
    }
    buf_drop(&text);
    return result;
}

STATUS enum status tmail_account_save(str path, const struct tmail_account *account, struct error *err) {
    struct allocator *a = alloc_heap();
    struct buf text;
    buf_init(&text, a);
    struct tmail_accounts_file file;
    enum status result = account_read_file(path, true, "is invalid, so it wasn't changed", &text, &file, a, err);
    buf_drop(&text);
    if (result != status_ok) {
        return result;
    }
    struct buf id;
    struct buf other;
    buf_init(&id, a);
    buf_init(&other, a);
    tmail_account_id(account, &id);
    struct tmail_account *slot = nullptr;
    for (size_t i = 0; i < file.accounts.len && slot == nullptr; i++) {
        buf_clear(&other);
        tmail_account_id(&file.accounts.items[i], &other);
        if (str_eq(buf_str(&id), buf_str(&other))) {
            slot = &file.accounts.items[i];
            decl_drop(&tmail_account_decl, slot);
        }
    }
    buf_drop(&id);
    buf_drop(&other);
    if (slot == nullptr) {
        slot = DECL_PUSH(file.accounts, a);
    }
    tmail_account_copy(slot, account, a);
    result = account_write(path, &file, err);
    account_file_drop(&file);
    return result;
}

STATUS enum status tmail_account_remove(str path, str id, struct error *err) {
    struct allocator *a = alloc_heap();
    struct buf text;
    buf_init(&text, a);
    struct tmail_accounts_file file;
    enum status result = account_read_file(path, false, "is invalid, so it wasn't changed", &text, &file, a, err);
    buf_drop(&text);
    if (result != status_ok) {
        return result;
    }
    struct buf other;
    buf_init(&other, a);
    size_t kept = 0;
    for (size_t i = 0; i < file.accounts.len; i++) {
        buf_clear(&other);
        tmail_account_id(&file.accounts.items[i], &other);
        if (str_eq(buf_str(&other), id)) {
            decl_drop(&tmail_account_decl, &file.accounts.items[i]);
        } else {
            file.accounts.items[kept++] = file.accounts.items[i];
        }
    }
    file.accounts.len = kept;
    buf_drop(&other);
    result = account_write(path, &file, err);
    account_file_drop(&file);
    return result;
}

// --- Providers ------------------------------------------------------------------------------------

struct account_provider {
    const char *domains; // separated by spaces
    struct tmail_preset preset;
};

#define TLS tmail_security_tls
#define STARTTLS tmail_security_starttls
#define SERVER(host, port, security) {STR(host), (port), (security)}

static const struct account_provider account_providers[] = {
    {"gmail.com googlemail.com",
     {SERVER("imap.gmail.com", 993, TLS), SERVER("pop.gmail.com", 995, TLS), SERVER("smtp.gmail.com", 465, TLS),
      STR("Gmail needs an app password: myaccount.google.com/apppasswords")}},
    {"outlook.com hotmail.com live.com msn.com outlook.de hotmail.co.uk hotmail.fr live.co.uk",
     {SERVER("outlook.office365.com", 993, TLS), SERVER("outlook.office365.com", 995, TLS),
      SERVER("smtp-mail.outlook.com", 587, STARTTLS),
      STR("Outlook.com allows only OAuth2: see OAuth2 in tuimail's README")}},
    {"icloud.com me.com mac.com",
     {SERVER("imap.mail.me.com", 993, TLS), SERVER("imap.mail.me.com", 993, TLS),
      SERVER("smtp.mail.me.com", 587, STARTTLS), STR("iCloud needs an app-specific password: account.apple.com")}},
    {"yahoo.com ymail.com rocketmail.com yahoo.co.uk yahoo.fr",
     {SERVER("imap.mail.yahoo.com", 993, TLS), SERVER("pop.mail.yahoo.com", 995, TLS),
      SERVER("smtp.mail.yahoo.com", 465, TLS), STR("Yahoo needs an app password: Account security → App passwords")}},
    {"aol.com",
     {SERVER("imap.aol.com", 993, TLS), SERVER("pop.aol.com", 995, TLS), SERVER("smtp.aol.com", 465, TLS),
      STR("AOL needs an app password: Account security → App passwords")}},
    {"fastmail.com fastmail.fm",
     {SERVER("imap.fastmail.com", 993, TLS), SERVER("pop.fastmail.com", 995, TLS),
      SERVER("smtp.fastmail.com", 465, TLS), STR("Fastmail needs an app password: Settings → Privacy & Security")}},
    {"proton.me protonmail.com pm.me protonmail.ch",
     {SERVER("127.0.0.1", 1143, STARTTLS), SERVER("127.0.0.1", 1143, STARTTLS), SERVER("127.0.0.1", 1025, STARTTLS),
      STR("Proton needs Proton Mail Bridge running; use the password it shows, and its exported certificate "
          "(certificate in accounts.toml)")}},
    {"zoho.com zohomail.com",
     {SERVER("imap.zoho.com", 993, TLS), SERVER("pop.zoho.com", 995, TLS), SERVER("smtp.zoho.com", 465, TLS),
      STR("")}},
    {"gmx.com gmx.net gmx.de",
     {SERVER("imap.gmx.net", 993, TLS), SERVER("pop.gmx.net", 995, TLS), SERVER("mail.gmx.net", 587, STARTTLS),
      STR("GMX: turn on IMAP/POP3 access in GMX's settings first")}},
    {"web.de",
     {SERVER("imap.web.de", 993, TLS), SERVER("pop3.web.de", 995, TLS), SERVER("smtp.web.de", 587, STARTTLS),
      STR("WEB.DE: turn on IMAP/POP3 access in WEB.DE's settings first")}},
    {"yandex.com yandex.ru ya.ru",
     {SERVER("imap.yandex.com", 993, TLS), SERVER("pop.yandex.com", 995, TLS), SERVER("smtp.yandex.com", 465, TLS),
      STR("Yandex needs an app password")}},
    {"mail.ru inbox.ru list.ru bk.ru",
     {SERVER("imap.mail.ru", 993, TLS), SERVER("pop.mail.ru", 995, TLS), SERVER("smtp.mail.ru", 465, TLS),
      STR("Mail.ru needs a password for external apps")}},
    {"posteo.de posteo.net",
     {SERVER("posteo.de", 993, TLS), SERVER("posteo.de", 995, TLS), SERVER("posteo.de", 465, TLS), STR("")}},
    {"mailbox.org",
     {SERVER("imap.mailbox.org", 993, TLS), SERVER("pop3.mailbox.org", 995, TLS), SERVER("smtp.mailbox.org", 465, TLS),
      STR("")}},
    {"comcast.net",
     {SERVER("imap.comcast.net", 993, TLS), SERVER("mail.comcast.net", 995, TLS),
      SERVER("smtp.comcast.net", 587, STARTTLS), STR("")}},
};

#undef TLS
#undef STARTTLS
#undef SERVER

// Whether domain is one of the words in list, separated by spaces.
static bool account_domain_in(str domain, str list) {
    size_t start = 0;
    for (size_t i = 0; i <= list.len; i++) {
        if (i == list.len || list.ptr[i] == ' ') {
            if (str_eq(str_slice(list, start, i - start), domain)) {
                return true;
            }
            start = i + 1;
        }
    }
    return false;
}

bool tmail_preset(str email, struct tmail_preset *out) {
    size_t at = account_last_at(email);
    if (at == email.len) {
        return false;
    }
    struct buf domain;
    buf_init(&domain, alloc_heap());
    account_ascii_lower(tmail_trim(str_slice(email, at + 1, email.len)), &domain);
    bool found = false;
    for (size_t i = 0; i < sizeof account_providers / sizeof account_providers[0] && !found; i++) {
        if (account_domain_in(buf_str(&domain), str_from(account_providers[i].domains))) {
            *out = account_providers[i].preset;
            found = true;
        }
    }
    buf_drop(&domain);
    return found;
}

str tmail_account_guess(str email, enum tmail_protocol protocol, struct tmail_account *out, struct allocator *a) {
    tmail_account_init(out, a);
    str trimmed = tmail_trim(email);
    size_t at = account_last_at(trimmed);
    struct buf domain;
    buf_init(&domain, a);
    if (at < trimmed.len) {
        account_ascii_lower(str_slice(trimmed, at + 1, trimmed.len), &domain);
    }
    struct tmail_preset preset;
    struct tmail_server incoming;
    struct tmail_server smtp;
    str note;
    buf_init(&out->host, a);
    buf_init(&out->smtp_host, a);
    if (tmail_preset(trimmed, &preset)) {
        incoming = protocol == tmail_protocol_imap ? preset.imap : preset.pop3;
        smtp = preset.smtp;
        note = preset.note;
        buf_put(&out->host, incoming.host);
        buf_put(&out->smtp_host, smtp.host);
    } else {
        bool imap = protocol == tmail_protocol_imap;
        incoming = (struct tmail_server){.port = imap ? 993 : 995, .security = tmail_security_tls};
        smtp = (struct tmail_server){.port = 465, .security = tmail_security_tls};
        buf_format(&out->host, "%s.%.*s", imap ? "imap" : "pop", (int)domain.len, domain.ptr);
        buf_format(&out->smtp_host, "smtp.%.*s", (int)domain.len, domain.ptr);
        note = STR("These servers are a guess: check them with your provider");
    }
    str d = buf_str(&domain);
    bool oauth = str_eq(d, STR("outlook.com")) || str_eq(d, STR("hotmail.com")) || str_eq(d, STR("live.com")) ||
                 str_eq(d, STR("msn.com"));
    buf_drop(&domain);
    buf_init(&out->email, a);
    buf_put(&out->email, trimmed);
    out->protocol = protocol;
    out->port.some = true;
    out->port.value = incoming.port;
    out->security = incoming.security;
    out->smtp_port.some = true;
    out->smtp_port.value = smtp.port;
    out->smtp_security = smtp.security;
    out->auth = oauth ? tmail_auth_oauth2 : tmail_auth_password;
    return note;
}
