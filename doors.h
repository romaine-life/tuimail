// tuimail's doors (kb ix-doors-declared-in-c-generated-at-build; ix/decl's decl_doors.h): what reaches it from
// outside ix. The build makes the only code that opens them (<tmail_doors.h>), and ix.exe says them in its record.
// Its calls out (the relay, IMAP and SMTP, the providers' tokens, unsubscribing) aren't declared yet.
#define TMAIL_DOORS(IN, OUT, KEEPS)                                                                                \
    IN(sign_in, loopback6, 0, DECL_DOOR_BY_STATE,                                                                  \
       "a browser back from Microsoft's or Google's sign-in, with its state and PKCE, for the moment of one "       \
       "sign-in, on whichever loopback it says localhost by",                                                      \
       "a mail account's sign-in returns here")                                                                    \
    IN(agent, local, 0, DECL_DOOR_BY_SAME_USER,                                                                    \
       "a program of the same user, at agent.sock in tuimail's data folder",                                       \
       "an agent's MCP calls and its release-ready word")                                                          \
    KEEPS(mail, disk, "the accounts, settings, themes and the mail kept, in tuimail's data folder")
