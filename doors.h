// tuimail's doors (kb ix-doors-declared-in-c-generated-at-build; ix/decl's decl_doors.h): what reaches it from
// outside ix. The build makes the only code that opens them (<tmail_doors.h>), and ix.exe says them in its record.
#define TMAIL_DOORS(IN, OUT, KEEPS)                                                                                \
    IN(sign_in, loopback6, 0, DECL_DOOR_BY_STATE,                                                                  \
       "a browser back from Microsoft's or Google's sign-in, with its state and PKCE, for the moment of one "       \
       "sign-in, on whichever loopback it says localhost by",                                                      \
       "a mail account's sign-in returns here")                                                                    \
    IN(agent, local, 0, DECL_DOOR_BY_SAME_USER,                                                                    \
       "a program of the same user, at agent.sock in tuimail's data folder",                                       \
       "an agent's MCP calls and its release-ready word")                                                          \
    OUT(relay, "wss://tuimail.home.romaine.life:*", DECL_DOOR_BY_OPENBAO,                                          \
        "tuimail's session, the relay every account goes through when the session setting names it")              \
    OUT(local, "tcp://127.0.0.1:*", DECL_DOOR_ANONYMOUS,                                                           \
        "a mail server on this computer (Proton Mail Bridge and the like), the only one reached without TLS")      \
    OUT(imap, "tcp://*:993", DECL_DOOR_BY_TOKEN,                                                                   \
        "an account's IMAP server over TLS, with its password or the provider's OAuth token")                      \
    OUT(imap_starttls, "tcp://*:143", DECL_DOOR_BY_TOKEN,                                                          \
        "an account's IMAP server that asks for STARTTLS")                                                         \
    OUT(smtps, "tcp://*:465", DECL_DOOR_BY_TOKEN, "an account's SMTP server over TLS, sending mail")               \
    OUT(submission, "tcp://*:587", DECL_DOOR_BY_TOKEN,                                                             \
        "an account's SMTP submission server, with STARTTLS, sending mail")                                        \
    OUT(smtp, "tcp://*:25", DECL_DOOR_BY_TOKEN, "an account's SMTP server at the old port, with STARTTLS")         \
    OUT(microsoft_token, "tcp://login.microsoftonline.com:443", DECL_DOOR_BY_STATE,                                \
        "Microsoft's token endpoint: a Microsoft account's sign-in and its tokens renewed")                        \
    OUT(google_token, "tcp://oauth2.googleapis.com:443", DECL_DOOR_BY_STATE,                                       \
        "Google's token endpoint: a Google account's sign-in and its tokens renewed")                              \
    OUT(unsubscribe, "tcp://*:443", DECL_DOOR_ANONYMOUS,                                                           \
        "a list's one-click unsubscribe (RFC 8058): a POST to the https address a message gives, any site")        \
    KEEPS(mail, disk, "the accounts, settings, themes and the mail kept, in tuimail's data folder")
