# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

tuimail: a terminal email client for one person's own use: IMAP to read, SMTP to send, several accounts, signing in with Microsoft or Google, vim keys and arrow keys. C, in the world, MIT. Ported from the Rust in ORD-129; every difference from the Rust, kept or not, is on ORD-362, and what isn't ported is README.md's "Not ported". A sibling of tuigram, tuimeta and tuitube: the same themes (`themes/`), safety rules and notifications.

This is a personal fork of erictran308/tuimail (remote `upstream`, push disabled), hosted at <https://forgejo.romaine.life/ix/tuimail>. Work in a branch and merge through a Forgejo PR after the C suite passes. GitHub is a push mirror. Fork additions: the `terminal` theme (`themes/terminal.toml`), whose colors may be `default` or an ANSI color's name as well as `#rrggbb`, so the terminal's own scheme shows through.

## Running

The data folder holds Nelson's accounts, a cache of his mail and the changes `Z` lists, and his accounts and sign-ins are ix's secrets: don't run the app against it to check a change. Verify with tests: the screen drawn into a buffer (`test/ui_test.c`), the app on the tests' made-up mail (`src/demo.c`) with no network (`test/app*_test.c`). TESTING.md has the isolated run, with `LOCALAPPDATA` pointed at a temporary folder. `--demo` isn't ported.

The app is one copy (FP-17): its interactive run claims one-copy's lock `tuimail` in the data folder (`src/entry.c`), so a second prints `tuimail is already open` and exits 1. `--check`, `--help`, `--version` and `release-ready` never take it.

`test/live_test.c` runs against GreenMail, only where `GREENMAIL_CERT` names its certificate: the C suite's `check-services` job, through the `service-greenmail` topic (nelsonpc has no Docker). Its header has the local commands.

## Building

C, built by [ix/builder](https://forgejo.romaine.life/ix/builder) with its pinned toolchain,
from the components in `uses` and the outside code they name, from the world's outside list (ix/ix
`release/outside.pin`):

    bootstrap test ix/tuimail=<this checkout>   # in an ix/ix checkout (ix.md §8.1)

That builds `out/debug/bin/ix.tuimail.exe` and the tests under ASan and UBSan, and runs them. Run clang-tidy and c-checker before pushing. The names in `src/` take the prefix `tmail_`. `include/tuimail.h` is the engine's public part (what lib.rs made public); `src/tmail.h` is the rest of the engine, `src/app.h` the app. `src/main.c` is tuimail as its own program for this repo's builds; in the world it is the tuimail role (`tmail_main`).

Every pull request runs the C suite (pipeline-templates `suites/c`, topic `ci-c`): ASan and UBSan on Windows and Linux, LeakSanitizer and ThreadSanitizer on Linux, clang-tidy and the house checker. Windows CI runs in session 0; the secrets tests use ix/secrets on a folder of their own, and every wait is bounded.

## Releasing

tuimail ships inside `ix.exe` once the world is born (kb c-world-birth-playbook), not as a release of its own. Until then the installed `tuimail.exe` (`C:\Program Files\at-home\tuimail\current`) and the `mail` window run the last Rust release, and nothing merged here reaches them. One PC at a time fetches every account's mail for the house and makes what was asked on any of them: tuimail has no session or relay outside ix (kb absorbed-systems-during-genesis).

## The world's rules

- The world is one process (ORD-546): add nothing that leans on being its own process.
- No environment variables of tuimail's own, and the rest only through `platform_env` (kb c-world-strangers-enforced). Tests are not exempt.
- Draw only through ix/tui. Outside programs start only through ix/platform: links and files open through the system (`src/tools.c`), never a shell.
- Port, don't redesign. Nothing is dropped without searching the kb for Nelson's design first.

## Security

Everything in a message is from its sender, and everything a server says is untrusted: subjects, names, addresses, bodies, HTML, file names, folder names, flags, sizes.

- **Text.** What is shown, stored, copied or notified is cleaned (`src/text.c`: control characters, escape sequences and direction-changing characters out, capped) when it's parsed (`src/mail.c`), again when read from the store, and bodies when laid out. Text is cut, padded and wrapped by the columns ix/tui draws, so a name can't push what follows it out of view.
- **Tags.** Keywords from the server show as tags only if they read back as one could be typed and are what that tag is written back as (`src/tags.c`), a few a message, checked again when read from the store.
- **HTML** is laid out as text here (`src/htmlparse.c`, `src/htmltext.c`) with nothing fetched: images show as their alt text, links are numbered and opened only from the `o` list, which shows where each really goes (look-alike letters as punycode, `src/link.c`) beside what the link says, and only `http`, `https` and `mailto`. A `mailto:` opens the composer with only its addresses and subject. HTML is capped and its nesting bounded.
- **Threads** come from senders' headers: anyone can put a message in a conversation. Every row still shows its sender, and threading never changes what a message is or where it's kept (`src/threads.c`).
- **Addresses.** Names are quoted when shown as addresses and read back with their quotes, so a name with commas never becomes more recipients. A name seen in mail never replaces one already known for completion. Addresses are kept whole or dropped, never cut.
- **Protocol commands** are built only from checked values: keywords, hosts, addresses, usernames and tokens without CR, LF or NUL, message ids that can't break a header, folder names and search words quoted, UID sets from numbers (`src/imap.c`, `src/smtp.c`).
- **TLS** (`src/net.c`): ix/netclient's mbedTLS with the system's certificates; an account's `certificate` adds roots. An unencrypted connection is only to this computer, the peer checked to be loopback. SMTP logs in only if EHLO offers AUTH. After STARTTLS, what the server sent along with its answer is dropped. Every read has a time limit and a size cap.
- **Signing in** (`src/oauth.c`, `src/secrets.c`): PKCE and a random state; the browser comes back to a loopback listener that takes only our state and answers with a page that loads nothing. Tokens are kept only if printable and short. The refresh token is kept in ix/secrets (`tuimail/refresh-token/<id>`, `tmail_kept_token_*`) only after a login with it worked; access tokens are in memory only. A sign-in Credential Manager kept before ix/secrets is carried into ix/secrets once per account (`tmail_kept_token_carry`, the save's `keychain_carried` so it is never read again; the entry is left). Such an account sends only through its provider's servers. Passwords aren't ported: an account with one is refused. A sign-in waiting in the browser is kept in `tuimail.save` while it waits (`src/saved.c`, ORD-728): its listener's sockets, its state and its PKCE verifier, so the next build goes on waiting for the same browser across a release. The save is in the user's own folder (`LOCALAPPDATA`, the XDG state folder), where the message being written is kept too; ix/save doesn't narrow its permissions further. The sign-in is dropped from it once it ends. After a crash the listener is gone, so it's given up and said so.
- **Sending** (`src/smtp.c`, `src/compose.c`, `src/mimewrite.c`): EHLO `[127.0.0.1]`, a random Message-ID at the sender's domain, the date in UTC. Bcc is in the envelope only, kept in the copy in Sent or Drafts. Sending asks first (`confirm_send`; always without a subject), listing every recipient and file, and `y` sends only the draft asked about. Attachments are read once, when attached. Once DATA is accepted the send has worked.
- **Attachments** (`src/tools.c`): names made safe (no folders, control or bidi characters, leading dots or Windows device names), saved without overwriting, marked as from the internet; types other than pictures, sound, video, PDF and plain text ask before opening. Files attached for sending are full paths of plain files under a size cap; `\\server\share` paths are refused.
- **The log** (`src/logfile.c`, `tuimail.log`): others may read it, so it holds fixed words and numbers only. An error's text is never logged: it holds what servers echo. An account is its place in the accounts, never its name or address.
- **AI agents** (`src/agent.c`, `src/mcp.c`, `src/app_agents.c`): everything an agent sends is untrusted, its name too. There's no call that deletes for good, writes or forwards mail, opens links or attachments, makes filters or changes settings. Changes wait for `y` unless `confirm_agents` is off, go through the user's own paths, are listed in `Z` as the agent's, and are limited a call and an hour. `move_to_trash` is refused for mail in Trash and accounts without one. Moves into Drafts or Sent, and other users' or shared folders, are refused. `unsubscribe` does only what the message's List-Unsubscribe says (`src/unsubscribe.c`): an RFC 8058 one-click POST to an https host on 443 and nothing else, or "unsubscribe" to the one `mailto:` address; a web page is the user's. Agents are answered only while the setting is on, re-read for each call. The socket is in the private data folder (ix/platform's AF_UNIX socket, on Windows too), and both ends check the other is this user's before a byte is read. Mail reaches agents with its links in full (SES-397).
- **Pastes** are a run of keys read together, and are never commands; a question ignores `y` for a moment after it opens.
- **Files** (`src/config.c`): the data folder is used only if no one else can reach it. The accounts (`home/tuimail/accounts`) and sign-ins are ix/secrets' (`SECRETS_DECLARE` in `src/secrets.c`); the settings are `Settings` in the save, their defaults declared in `gen/save/save.proto`. The store is records on ix's house: a message removed leaves its records, and what the house's log still holds of it is ix/house's to keep or drop.

## Architecture

- **The app** (`src/app.h`, `src/app*.c`): all state is in `struct tmail_app` on the UI thread, which writes what its window alone knows of (addresses, the changes `Z` lists). Follows of the database, jobs and the agents' socket post events to its queue (`tmail_app_on_event`). `src/run.c` takes over the terminal and runs the loop.
- **The mail servers** are asked by one PC of the house (`src/fetch.h`, `src/fetch*.c`; `src/request.c` is one change on one server), a job of ix's backend's. A window speaks to none (`src/asked.c`): what is done in it is a `tuimail.asked` record, or a `tuimail.pending-delete`, and what changes is heard by following the database's calls. A send cut off as the server took it is never sent again by itself, nor a list told twice to unsubscribe him. A search on the server and that unsubscribe are made aside (`src/fetch_aside.c`), so they hold nothing up; the unsubscribe's link is the sender's, so it is checked there again, and its site's address too (`src/unsubscribe.c`).
- **Sync and the store** (`src/store.c`, records on the house's log declared in `gen/records/records.proto`): per folder, UIDVALIDITY and a UID range of which every message is cached. Every request by UID carries the UIDVALIDITY it was made under and is refused under another. Deletes for good are kept until the server has made them. The archive (`TMAIL_ARCHIVE_FOLDER`, in `src/store.c`'s "the archive") is each account's folder no server has, seeded by the wad from the session's store but bulk mail, never synced, kept when an account is forgotten, searched by the house's word indexes on `Body`'s `text` (its words as the session's index held them, made by `src/app_archive.c` in the background once it's in) and on `Message`, and only read (`src/app_archive.c`). The SQLite cache tuimail kept before (`tuimail.db`) is imported at a start while it's there, read by `src/old_db.c` without SQLite, then renamed `tuimail.db.imported`.
- **Changes and undo:** each key's or agent's change to mail is one row in `changes`, 30 days, at most 1000. `z` undoes the newest, `Z` lists them; undoing sets back only what the change changed, and moves back exactly what it moved.
- **Reading and writing:** `src/mime.c` reads messages, `src/mail.c` sums them up and lays them out, `src/compose.c` and `src/mimewrite.c` write them, `src/composer.c` is the fields being typed.
- **The palette** (`src/palette.c`): the one list of what keys do. The `?` list and fzt's menu are made from it, and a command runs by pressing its keys where you are.
- **The world** (`src/world.c`): what the world's answer says of a client attached to tuimail, for notifications, and moving onto a new release (`src/release.c`: `tuimail release-ready`, then a restart when nothing would be lost).
