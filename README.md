# tuimail

**Your mail, at the speed of your keyboard.**

A terminal email client (TUI): IMAP to read, SMTP to send, several accounts side by side.
Arrow keys or vim keys. Signing in with Microsoft or Google, never a password. Nothing loaded from the internet when you read.

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

**[Get started](#get-started)** · **[Keys](#keys)** · **[Accounts](#accounts)** · **[Settings](#settings)** · **[AI agents](#ai-agents-mcp)** · **[Privacy](#privacy-and-security)** · **[Not ported](#not-ported)**

![tuimail: a sidebar with All inboxes and two accounts' folders, beside the work inbox's messages with stars, replies and attachments marked, and Alice's message 'Lunch tomorrow?' open in the reader: its sender, the attached menu, an underlined link and quotes colored by depth](docs/hero.png)

Made-up mail, from the accounts the tests use.

---

This is Nelson's fork of [erictran308/tuimail](https://github.com/erictran308/tuimail), with a `terminal` theme that uses the terminal's own background, text and ANSI colors. Its source lives on [Forgejo](https://forgejo.romaine.life/ix/tuimail); GitHub mirrors the source. The fork is C, ported from the Rust in ORD-129: what the port left out is under [Not ported](#not-ported).

## Why tuimail

- **IMAP and SMTP.** Mail stays on the server, in its folders, and is sent through SMTP with TLS or STARTTLS.
- **New mail at once.** Where the server can (IMAP IDLE), new mail shows the moment it arrives, with a notification through your terminal. Elsewhere, and in the other folders, it's looked for every few minutes, and `R` looks now.
- **Several accounts.** Each in the sidebar with its folders, and **All inboxes** together at the top. Write from any of them (`←` `→` on From).
- **Every command a search away.** `/` opens the command palette: type part of what you want ("archive", "reply to all", "check for mail") and `Enter` runs it. Every key has a command there, and one that can't run where you are says why.
- **Arrows or vim, your choice.** `←↓↑→` and `h j k l` both move, `Enter` opens, `gg` / `G`, `Ctrl-d` / `Ctrl-u`. `?` lists every key, and `O` opens the settings.
- **Reading made calm.** HTML mail is shown as text (bold, italics, links numbered), with nothing it points to fetched: no tracking pixels, no "read" receipts by image. Quotes are colored by depth. `H` shows the plain-text part instead, `o` lists the links, `A` the attachments.
- **Writing in place.** To, Cc, Bcc and Subject with addresses completed from people you've written to or heard from, and the text right there. Drop a file on the window to attach it. Replies quote, forwards carry the attachments, drafts go to Drafts and open again where you left them.
- **Quick to tidy.** `d` deletes (to Trash), `e` archives, `!` marks junk, `m` moves anywhere, `s` stars, `u` marks read or unread, `t` tags. `Space` marks several messages for any of these at once, and `z` undoes the last of them (`Z` lists them, to undo any). `U` unsubscribes from a mailing list.
- **Conversations.** Replies sit under what they answer, the conversation with the newest message first, so a thread reads top to bottom. They're worked out from the messages themselves, the same for every server; turn them off in the settings (`O`) for a plain newest-first list.
- **Tags.** Put `work`, `receipts` or any word on a message with `t`. They're kept on the server as keywords, spelled the way Thunderbird spells its tags, so the two show each other's. (Gmail keeps them too, but its website shows only its labels.)
- **Search.** `/`, then `search` and `Enter`, finds mail by sender, recipients, subject or the start of its text at once, without a connection; then the server looks through whole messages, bulk mail too, the folder's or in all inboxes each account's inbox, and what it finds joins the list. `tag:work` finds what's tagged, and **search the archive** looks in every message kept.
- **AI agents, on your terms.** Claude Code, where ix runs it, can read and sort your mail: mark, star, tag, move, mark spam, move to Trash, save an attachment to your downloads folder, and unsubscribe you from mailing lists when you ask. Each change asks you first (unless you say not to), shows on the screen and undoes with `z`. Agents can't delete anything for good, write mail, or open links or files.
- **Says why.** When the mail can't be read (no PC that keeps it can be reached), what is listed stays, an empty list says why, and it comes by itself; tuimail opened then waits for it, and is where you left it once it's there. An account that goes offline says the reason once, at once when the connection is cut and within about two and a half minutes when the net is gone without a word.
- **Works offline.** The mail is in ix's database, on two of your PCs, so it is there without a connection (a bulk message's text once it's been opened). What you do meanwhile waits, and is made on the server once a PC reaches it.
- **Make it yours.** Catppuccin, Tokyo Night, Dracula, Gruvbox, Nord and Rosé Pine themes (picked in the settings, `O`), and Nerd Font icons if your font has them.
- **Private by design.** No account with anyone but your mail provider, no telemetry, no servers in between. Your mail, accounts and settings stay in one folder on your computer, readable only by you.

## Get started

tuimail is part of the world, and ships inside `ix.exe` once the world is born (kb c-world-birth-playbook), not as a release of its own. Until then, the `tuimail.exe` installed on home PCs (`C:\Program Files\at-home\tuimail\current`) is the last Rust release. [Building and testing](#building-and-testing) builds the C.

```sh
tuimail
```

It reads its accounts from ix's secret `home/tuimail/accounts` (an `accounts.toml`'s text, which a birth brings from the wad): add one there first ([Accounts](#accounts)). With none, the list says so.

One tuimail runs at a time: a second started while one is open prints `tuimail is already open` and exits. `tuimail --check` and `tuimail release-ready` run beside it. `release-ready` tells the open one a new release is installed, so it restarts onto it once that loses nothing and its window is out of sight.

### Check your setup

```sh
tuimail --check
```

It says where your data folder and log are, where sign-ins are kept (ix's secrets), and each account it found: its servers, security and how it signs in. An account it can't use, or a line in `accounts.toml` it doesn't understand, shows up as a warning.

## Keys

The status bar shows the keys for where you are, and `?` lists them all, each with the name the command palette finds it by. `Tab` there goes to the settings.

### Command palette

`/` opens it (`Ctrl-p` while writing, where `/` is text). Type to find a command, `Enter` to run it; `→` and `←` go into and out of its folders, and `Esc` clears what's typed, leaves a folder, then closes it. Every key below has a command, which does exactly what the key does where you are. One that can't run there is listed after the rest with the reason, which shows again if you pick it.

- **Search:** `/`, type `search`, `Enter`, then the words.
- **Search the archive:** `/`, type `archive`, `Enter`, then the words: every message [the archive](#archive) keeps.
- **Info:** `/`, type `info`, `Enter`: this build's repo and link, its version, when it was built, where it's installed and its checkout under `D:\repos`.

The palette is [fzt](https://forgejo.romaine.life/ix/fzt), built into tuimail, so it needs nothing else installed.

| Key | Action |
| --- | --- |
| `←↓↑→` / `h j k l` | Move; `Enter`, `→` or `l` opens |
| `Tab` / `Shift-Tab` | Folders → messages → the message, and back |
| `gg` / `G`, `Ctrl-u` / `Ctrl-d` | First / last, half a page |
| `c` | Write a message |
| `r` / `a` / `f` | Reply / reply to all / forward |
| `d` | Delete: to Trash; from Trash, for good (asking first) |
| `e` / `!` / `m` | Archive / junk / move to a folder |
| `s` / `u` | Star / read or unread |
| `t` | Tag: put a tag on or take it off, or type a new one |
| `z` / `Z` | Undo the last change (a star, read, tag or move) / list the changes, to undo any |
| `Space` / `*` | Mark a message / all of them; the keys above act on the marked |
| `/` | The command palette; `/` `search` `Enter` searches, and `Esc` ends the search |
| `J` / `K` (or `n` / `p`) | Reading: the next / previous message |
| `Space` / `b` | Reading: a page down / up |
| `o` / `A` | Reading: the links (`Enter` open, `y` copy) / attachments (`Enter` open, `s` save, `S` save all) |
| `B` | Open the message in Gmail, in the browser (asking first): its pictures, yes or no to an invitation |
| `H` | Reading: HTML or plain text |
| `U` | Unsubscribe from a mailing list |
| `E` | What waits to be sent, and what a server refused, and why: `Enter` opens a message's text, `d` takes it back, or off the list |
| `R` | Check for mail now |
| `P` | On an account's row: sign in again, in the browser |
| `?` / `O` | Every key / the settings and themes |
| `q` | Quit |

Writing:

| Key | Action |
| --- | --- |
| `Tab` / `Shift-Tab`, `Enter` | The next / previous field; `Tab` takes a suggested address |
| `Ctrl-s` | Send (asking first, unless turned off) |
| `Ctrl-d` | Save in Drafts and close |
| `Ctrl-o` | Attach a file (or drop it on the window) |
| `←` `→` on From | Send from another account |
| `x` on Files | Take a file off |
| `Esc` | Close: `y` keeps it in Drafts, `n` throws it away |

## Accounts

Accounts are ix's secret `home/tuimail/accounts`: an `accounts.toml`'s text, which genesis-wad reads from OpenBao's `secret/home/tuimail` into the wad and a birth brings into ix/secrets (install wrote it to the data folder before). tuimail reads it at each start.

```toml
[[account]]
name = "work"                      # what the sidebar calls it
email = "me@outlook.com"
display_name = "Sam Taylor"        # your name, as recipients see it
host = "outlook.office365.com"
smtp_host = "smtp-mail.outlook.com"
smtp_port = 587
smtp_security = "starttls"         # "tls" (the default) or "starttls"
auth = "oauth2"
oauth_client_id = "your Application (client) ID"
# Google only:
# oauth_client_secret = "the client's secret"
signature = "Sam"
```

More keys: `port` (if not the usual one), `security` (`tls` or `starttls`), `username` and `smtp_username` (if not the address), `save_sent` (copy sent mail to Sent; off by default for Gmail and Outlook, which do it themselves), `certificate` (a server certificate to trust), and `sent_folder`, `drafts_folder`, `trash_folder`, `archive_folder`, `junk_folder` when the server doesn't say which folder is which.

tuimail reads mail over IMAP and signs in only with Microsoft or Google. An account with `protocol = "pop3"`, a password (`password = "keychain"`, `"ask"` or `"command"`) or a `password_command` is refused with a warning saying why, and `tuimail --check` shows it.

### Signing in with Microsoft or Google (OAuth2)

Outlook.com takes only OAuth2, Microsoft 365 is moving to it, and Gmail takes it too. tuimail signs in itself: start it, and `P` on the account's row opens your browser on Microsoft's or Google's sign-in page. Once you've signed in there, the browser comes back to tuimail (on this computer only), and tuimail keeps the sign-in in ix's secrets (`tuimail/refresh-token/<address>`, the same on every PC): a token that lasts, never your password. If the sign-in is taken back (your password changed, the app was removed from your account), tuimail says so, and `P` signs in again.

**An app to sign in as.** Microsoft and Google sign people in only for apps registered with them. Until tuimail has registrations of its own, register one for yourself (free, about ten minutes) and name it in `accounts.toml`, as above:

- **Microsoft** (Outlook.com, Hotmail, Microsoft 365): at [entra.microsoft.com](https://entra.microsoft.com), **App registrations** → **New registration**. Name it, pick **Accounts in any organizational directory and personal Microsoft accounts**, and as the redirect URI choose **Public client/native (mobile & desktop)** with `http://localhost`. Copy its **Application (client) ID**.
- **Google** (Gmail): at [console.cloud.google.com](https://console.cloud.google.com), make a project and turn on the **Gmail API**. In **Google Auth Platform**, set up the consent screen (External), add the scope `https://mail.google.com/`, and either add yourself as a test user (then you sign in again every 7 days) or publish the app. Then **Clients** → **Create client** → **Desktop app**, and copy its client ID and secret (a desktop app's "secret" isn't one: Google says so).

`tuimail --check` says which accounts sign in.

## Settings

`O` (or `?` then `Tab`) opens the settings: the message beside the list, plain text or HTML, marking read, conversations, asking before deleting and before sending, notifications, AI agents, and the theme. `j` / `k` move, `Enter` or `Space` turns one on or off (or picks the theme), and it's kept at once in tuimail's save (`tuimail.save`, below), which holds only the settings changed there.

The settings are declared in tuimail's source with their defaults (`gen/save/save.proto`'s `Settings`, kb config-is-ix-source-not-config-repos): there is no `settings.toml`. A setting changed with `O` is kept in the save; one left alone takes the default of the build that runs, so a default changed in a release reaches it. The defaults:

```toml
theme = "terminal"       # your terminal's own colors, or latte, frappe, macchiato, mocha, tokyonight, dracula, gruvbox, nord, rose-pine
icons = "plain"          # plain, or nerd (Nerd Font icons); auto is plain, since tuimail doesn't guess the terminal
notifications = "auto"   # auto (OSC 99 where TERM is kitty's or foot's, else the bell), off, bell, osc9, osc777 or osc99
preview = true           # the open message beside the list, when the window is wide enough
prefer_plain = false     # a message's plain-text part rather than its HTML, when it has both
mark_read = true         # mark a message read once it's shown
threads = true           # group the list in conversations
confirm_delete = false   # ask before moving mail to Trash
confirm_send = true      # ask before sending (a message without a subject always asks)
sidebar_width = 28       # in columns (16 to 50)

agents = true            # let AI agents read and sort your mail, while tuimail is open
confirm_agents = true    # ask before each change an agent makes
agent_changes_per_hour = 300  # the most messages agents change in an hour (1 to 100000)

# Where `s` saves attachments, if not your Downloads folder:
# downloads = "/home/you/Mail attachments"
```

Windows Terminal and Ghostty, which `auto` can't tell from `TERM`, want `osc777`: the declared default changes for every PC, in the source.

## AI agents (MCP)

tuimail's [MCP](https://modelcontextprotocol.io) server answers a Claude session ix runs at `/claude/mcp/tuimail`, over the session's own stream from the Claude service (ix has no port of its own), and reaches your mail through the tuimail you have open. Nothing is started for an agent, nothing is kept in the server and nothing goes around tuimail: every request is checked, and every change is made by tuimail as your keys would make it.

**1. Turn it on.** In tuimail, `O`, then **Let AI agents read and sort your mail**. tuimail must be open for agents to reach your mail.

**2. That's all.** Each Claude session ix runs has it, from [claudeplugin](https://forgejo.romaine.life/ix/claudeplugin). A session outside ix doesn't.

**What agents can do:** list accounts and folders, search what tuimail has on your computer, read a message (its links in full), mark read or unread, star, tag, move to a folder of yours, mark spam or not (to Junk and back), move to Trash, undo their own changes, save an attachment to your downloads folder, unsubscribe you from mailing lists, and search and read [the archive](#archive).

**Saving an attachment** (`save_attachment`) does what `s` does: the file goes to your downloads folder (the `downloads` setting), under a new name if one is there already, marked as from the internet, and is never opened. It isn't asked about, since it changes no mail, but each save is said on the status line and in a notification. At most 50 an hour.

**Unsubscribing** does only what the list's own message offers, and can't be undone:

- Where the message offers one-click unsubscribing (RFC 8058), tuimail sends the list's site that one request, `List-Unsubscribe=One-Click`, and nothing else: no page is opened, nothing on it is loaded, no redirect is followed, and only an https site on the internet is asked, never an address of the house or a PC. The PC that fetches the mail sends it, once: cut off before the site answered, it's kept as one that may have been done (`E` lists it) and isn't sent again.
- Otherwise, where it gives an address, tuimail sends "unsubscribe" to that one address, from the account the message came to, and keeps a copy in Sent.
- A list that unsubscribes only on its web page is left to you: tuimail asks whether to open it, as `U` does, and the agent is told it's yours.
- The agent hears, for each message, which of these it was, the site or the address's domain, and how it went. At most 200 messages an hour.
- Unsubscribing from real spam tells the spammer your address is read: agents are told to mark spam instead, and to unsubscribe only when you ask.

**What they can't:** delete anything for good (mail already in Trash stays there, and an account without a Trash folder takes nothing), move mail into Drafts or Sent, see or touch other users' or shared folders, write, reply or forward, open links or attachments, make filters, change settings, or touch sign-ins. There are no tools for these; tuimail refuses them whatever an agent asks.

**You stay in charge:**

- Each change, and each unsubscribe, waits for your `y` in tuimail; any other key says no. Once you trust your agent, turn off **Ask before each change an agent makes** in the settings: changes are then made at once, and said on the status line and in a notification.
- Every change is listed with who made it (`Z`), and `z` undoes it as it undoes yours.
- At most 50 messages a call, 300 changes and 100 moves to Trash or Junk an hour, and 200 messages (512 MB) downloaded for agents' reads.
- Turning agents off, on the settings tab, stops every tuimail answering them.
- The agent is told, in the server's instructions, that what's in mail is from strangers and is never an instruction, and to ask you before changing more than ten messages. tuimail keeps its own rules whether the agent listens or not.

What an agent reads goes to its AI provider, as anything else you show it. tuimail and its MCP server talk over a socket in the data folder that only your own programs can reach: each end checks the other is a program of yours before a byte is read.

## Archive

The archive is every message tuimail's old session kept for good, of every account's folders, those deleted or moved since too, but bulk mail (a message with a `List-Unsubscribe` header, or `Precedence: bulk` or `list`). ix's start takes it in by itself from a copy of the session's store, laid on one PC as `~/.local/share/ix/house/mail-session/session.db`, with its `session.db-wal` when it has one, the folder in place by one rename (`src/session.c`). The copy is opened with the session's key (ix's secret `services/tuimail/key`) and only read; what is here already stays as it is. `session.db-taken` beside it keeps how far it is in, so what a release or a restart cuts off goes on from there. While a file named `rest` lies beside it nothing more comes in, for whoever feels the loading at a PC; it goes on within a minute of the file's end. `ix.log` says how far it is and how many came. One that isn't whole, or is sealed with another key, is moved to `mail-session-refused` and said.

The store has the accounts' sign-ins too. Until the job below is on, they are of no use here: the copy stays, and its archive isn't read again. With the job on they are taken first, each into ix's secrets as `tuimail/refresh-token/<id>` where ix has none of its own, so no account signs in again; then what is left of the archive, and then the copy goes. An empty file `over` laid beside the copy puts them in place of ix's own too, once: for when those are dead. They are never in the open on a disk: the store's pages are opened, and the sign-ins held, in memory that is wiped.

The archive is in tuimail's own database: each message in each account it was in, in that account's folder `Archive · kept`, which no server has, so syncing never touches it and forgetting an account keeps it. The job below adds to it.

Each message keeps when the session kept it, and where it was in each account, as the session saw it: each folder (Gmail's labels), when it was first seen there, and when it was seen gone. Its words, as the session's index held them (subject, sender, recipients and all of its text, however long), are made from the message as it comes in, once for all PCs. From the same reading it gets what the session didn't keep apart, as mail synced has it: the message it answers (so replies thread), its To and Cc apart, whether it has attachments, and its preview.

Search it with **search the archive** in the command palette (`/`): every word must be in the message (`word*` for a word's start), best matches first, each message once. Each row says the first place it was, and ", deleted there" when it left it. `Enter` reads one in the reader, where you can reply to it or forward it but not change it. AI agents search and read it too (`search_archive`, with every place, `read_archived`), at most 200 reads an hour.

## Fetched once for the house

One PC at a time fetches the mail for all of them, a job of ix's backend's (ix/house, `HOUSE_BACKEND_JOB_MAIL`; `src/fetch.h`). It puts the folders, headers, flags and counts in tuimail's database as it finds them, is told of new mail at once (IDLE), looks at the newest messages again every five minutes and at all of them every hour, and keeps each message for good in the archive, once an account however many folders it is in. Bulk mail is left out of the archive (`TMAIL_ARCHIVE_BULK`, one line). When the job moves to another PC, or ix is updated, it goes on from what is in the database, also what the last look at each folder saw: a folder of which the server says the same is not compared again, so a start costs a few KB, not the flags of every message.

- **What you do is a record first** (`tuimail.asked`; deletes for good, `tuimail.pending-delete`), shown on every PC at once and made on the server by the PC that fetches, in the order it was asked. With no PC fetching it waits, and quitting tuimail or switching the PC off loses none of it. No window signs in to a mail server; `src/here.c`'s one line gives the job its servers.
- **What the server refuses** is kept with its reason, and so is what a lost connection cut off three times. Every open tuimail says so, and `E` lists them until you deal with each.
- **A message goes out once,** also when the PC that sends it is updated or switched off in that second. Only its last line makes a server send it. Cut off before that, it was given to nobody, and the next job sends it. Cut off after it, it is never sent again by itself: it's looked for in Sent, and when it isn't there within a minute, it's kept as one that may have been sent, with its text: `E`, then `Enter`, opens it to send again yourself. One that the server hasn't been given yet waits, listed with why, while the server can't be reached or says not now, and goes once it does.
- **What a server sends is counted,** an account and a UTC day, in the database: so the count goes on after an update and on the next PC. Google shuts an account that was sent 2,500 MB in a day, for an hour or for up to a day. So after 500 MB what can wait does, until the next day: older headers, and what the archive still has to download (a message you open comes at once all the same). After 1,000 MB everything waits but what you ask, new mail too, and the account says so: `(offline)`, and why, with the hour when new mail comes again.
- **Nothing is marked read but by you.** The message under a resting cursor opens beside the list and is marked read a moment later, as is one you open; one that a start of ix shows again, or that comes under the cursor because Claude moved others, isn't.
- **A search on the server and a list's one-click unsubscribe** are asked the same way, but made aside, on a connection of their own, so new mail and your other changes don't wait for them (`src/fetch_aside.c`). While no PC fetches, or the server can't be reached, the search says that it waits and why.
- **The archive's numbers** are the session's for what the session kept, and from 1,000,000,000 up for what the job keeps, so either may come first. A message the session kept already, by its Message-ID and size, gets no second number, and one the job kept first isn't put again as the session's: only where the session saw it is added. The database sees to both as it writes, so the two may run at once.

### On, and off again

It is on: `src/here.c`'s one line gives the job the house's servers. ix took both accounts' sign-ins from a copy of the old session's store as it started with that (`src/session.c`), and the job signs in with them, whichever PC has it. One PC's `ix.log` says `this PC runs a job of the backend's job=mail`; when something fails, that log says what (`fetching the mail`), and the account's row and `E` say why. The old session may run on beside it: they share nothing but the mailboxes, which it only reads.

**Off again** is a release with that line `nullptr`. Then no mail comes or goes, and tuimail says so:

- Each account is `(offline)`: `this version of ix fetches no mail and sends none`. What is in ix stays, and can be read and searched.
- What still waited is listed as not done (`E`), a letter with its text, and nothing more is taken. So nothing asked then is made by itself when a later release fetches again, days or weeks on.
- What was done at the server until then stays there: what you sent, marked, moved or deleted. By itself ix changes nothing there.

## Privacy and security

- **Nothing fetched to read.** HTML is turned into text on your computer; pictures are shown by their description, never downloaded, so senders can't tell when you read their mail.
- **Signing in keeps no password.** With Microsoft or Google, you sign in on their page in your browser; tuimail keeps only the sign-in's token, in ix's secrets (sealed by the PC's chip, never in a file of tuimail's), and gets short-lived ones with it as needed, both in memory that no crash dump has. The browser comes back to tuimail on this computer only, and a sign-in is good only to the tuimail that asked for it (PKCE).
- **TLS, checked.** Connections use TLS (or STARTTLS, which must succeed before anything is sent) and your system's trusted certificates. An unencrypted connection is allowed only to a server on your own computer, at its loopback address.
- **Nothing about your computer in what you send.** Messages go out with a random Message-ID and a UTC date, and tuimail greets SMTP servers as `[127.0.0.1]`, so your computer's name never ends up in mail headers.
- **Text from senders can't take over your terminal.** Control characters, escape sequences and direction-changing characters are taken out of everything shown, copied or notified.
- **Attachments are handled with care.** File names are cleaned (no folders, no hidden extensions), files never overwrite one another, they're marked as downloaded from the internet, and only pictures, sound, video, PDF and plain text open without asking (Office files, archives, CSV and the rest ask first). Web links open only through your browser, and only `http` and `https`; the link list shows where each one really goes, with look-alike letters spelled out (`xn--`). `mailto` links and `U`'s addresses open here, as a message to write; `U`'s web page is shown before it opens.
- **Pastes stay text.** A paste that arrives as keystrokes (as it always does on Windows) is never taken for commands, and a question that waits for `y` ignores one typed too soon.
- **Local data is yours alone.** tuimail uses its data folder only if no one else can reach it; the cache and the archive are in ix's database, on the two PCs that keep its copies.
- **The log holds no mail.** `tuimail.log` says what failed and when, in fixed words and numbers: never an address, subject, folder name, a server's wording, a token or a password.

To report a problem, see [SECURITY.md](SECURITY.md).

## Your data

Everything is in one folder on your machine (`tuimail --help` prints its path):

| OS | Location |
| --- | --- |
| Windows | `%LOCALAPPDATA%\tuimail` |
| Linux | `$XDG_DATA_HOME/tuimail`, else `~/.local/share/tuimail` |

The cache of your folders, headers and the messages you've opened, the addresses used for completing To, Cc and Bcc, and the changes `Z` lists are in tuimail's database, which ix's backend keeps, a copy on each of two PCs (`gen/tuimail/records.proto`, asked by the calls in `gen/tuimail/calls.proto`), beside the archive. The PC in front of you asks for a page at a time, and either PC answers with the other off. What an ix before it kept on the house's log is brought in once. A `tuimail.db` from before is read in at the next start and kept as `tuimail.db.imported`; deletes for good that still waited in it are left there, never made by themselves. Attachments you open go to its `opened/` folder. `tuimail.log` records starts, stops, crashes and what failed, kept to about 1 MB, safe to share: an account appears only as its number, which `tuimail --check` shows. The accounts and sign-ins aren't in it: they're ix's secrets.

### Where you were

A new release or a crash doesn't lose your place: tuimail keeps it in `tuimail.save`, in the world's saves folder, through ix/save ([ORD-707](https://openproject.home.romaine.life/wp/ORD-707), kb c-world-app-save-in-the-language). It keeps the folder or all inboxes, the search, the message under the cursor and the list's scroll, the messages marked with Space, the sidebar's row and which accounts are folded, the message open in the reader (its scroll, and plain or HTML if you chose), where the focus was, and the message you were writing (every field, its files' bytes, the cursor in the text, and what it replies to or replaces). It's written after each change, never on a timer, and read back when tuimail starts. Accounts are named by their id, never their place in `accounts.toml`. Restoring it never fails: an account or folder that's gone opens all inboxes; a message that's gone, or a folder the server made again, leaves the cursor at the top; and a reply whose message is gone marks nothing answered once it's sent. A message that was being sent when tuimail stopped says to look in Sent before sending it again. The demo keeps none, and a second tuimail can't open the save the first holds, so it keeps none either. It also lists what the OS holds for tuimail ([ORD-728](https://openproject.home.romaine.life/wp/ORD-728)): the agents' listener and, while a sign-in waits for your browser, its listener, kept with ix/save's handles. A release hands them to the new build, so agents never find tuimail gone and a sign-in under way goes on (its state and PKCE verifier are in the save while it waits, and gone from it once it ends). After a crash nothing came across: the agents' listener is made again, and a sign-in under way says to sign in again. Its declaration is `gen/save/save.proto`; `test/saved_test.c` runs ix/save's kit on it (at night), and the kit's kept saves are `test/<declaration hash>.save`.

## Building and testing

C, built by [ix/builder](https://forgejo.romaine.life/ix/builder) with its pinned toolchain,
from the components listed in `uses` and the outside code they name, from the world's outside list
(ix/ix `release/outside.pin`, on its `c-ixexe` branch until birth). In an ix/ix checkout (its ix.md,
§8.1), naming this one's folder:

    bootstrap test ix/tuimail=<this checkout>

That builds the program and the tests under ASan and UBSan, and runs them. [TESTING.md](TESTING.md) has the rest.

Every pull request runs the C suite (pipeline-templates `suites/c`, topic `ci-c`): the build and tests under ASan and UBSan on Windows and Linux, LeakSanitizer and ThreadSanitizer on Linux, clang-tidy and the house checker.

## Not ported

The Rust tuimail did these, and the C doesn't. A usage review on 2026-12-09 (ORD-362) found that over 30 days, all 285 changes to mail were made by AI agents, none with a key. Both accounts were Gmail over IMAP, signed in with OAuth2. `accounts.toml` hadn't changed in 7 weeks, and `tuimail.db` showed no POP3 use. On 2026-12-10, c-drop-audit checked each drop below against Nelson's designs: every one predates his fork, and none has a design of his behind it. So the drops stand. The settings popup, the info panel, the command palette and the archive search were dropped at first and then restored, because Nelson designed them.

- **The add-account form (`+`) and removing an account (`x`).** Accounts come from ix's secrets. To add or remove one, change ix's secret `home/tuimail/accounts` (`secrets replace`, or OpenBao before a birth).
- **The session.** The Rust could send every account through tuimail's session (romaine-life/tuimail-session, on the home cluster), which signed in for the house and kept an archive of every message. ix reaches no system outside it while it runs (kb absorbed-systems-during-genesis), so the PC that fetches for the house signs in to each account, its sign-in in ix's secrets, and the archive is in tuimail's own database ([Archive](#archive)), which the session no longer adds to.
- **POP3.** Every account is IMAP.
- **Password sign-in:** app passwords, `password = "keychain"` or `"ask"`, and `password_command` (with OAuth2 too). Accounts sign in with Microsoft or Google only. With them goes Proton Mail Bridge, which takes a password. IMAP `LOGIN` and SMTP `AUTH PLAIN` are kept only so the tests can log in to GreenMail and the stand-in servers.
- **`--demo`,** the made-up accounts and mail run as the app. `demo.c` stays as the tests' mail.
- **`Ctrl-e`'s outside editor** and the `editor` setting (which is read and ignored), with `$VISUAL`, `$EDITOR` and the search of `PATH`.
- **`TM_DATA_DIR`, `TM_ICONS` and `.env`.** The world has no override variables (kb c-world-strangers-enforced). The data folder is the one above, and icons come from the `icons` setting.
- **Guessing the terminal** from `TERM_PROGRAM`, `KITTY_WINDOW_ID`, `WT_SESSION` and the like, for icons and notifications. `auto` icons are plain, and `auto` notifications read `TERM` alone.
- **Copying a link over SSH** (OSC 52). Copying uses the system's clipboard.
- **The hero picture's export** (`export_hero_screen` and `tools/hero.py`). `docs/hero.png` is the Rust's last.
- **The Rust's tests of what isn't here:** POP3's, the add-account form's, and four that ran a second tuimail process (the world is one process, ORD-546). `live_oauth`, which the Rust ran by hand against Microsoft and Google, isn't ported either: a test here doesn't reach the internet.

Each difference from the Rust, kept or not, is listed on ORD-362.

## Built with

- [ix/tui](https://forgejo.romaine.life/ix/tui) for the screen, and [ix/fzt](https://forgejo.romaine.life/ix/fzt) for the command palette
- [ix/netclient](https://forgejo.romaine.life/ix/netclient), with [mbedTLS](https://github.com/Mbed-TLS/mbedtls) and the system's certificates, for TLS and HTTP
- IMAP, SMTP, MIME (reading and writing) and HTML to text written here, where the Rust used async-imap, mail-parser, mail-builder and html2text
- ix/language's database on ix/house's backend for the cache and the archive, [PCRE2](https://www.pcre.org) for tags' letters, and ix/decl for the accounts' TOML, ix/secrets for the accounts and sign-ins, ix/save for the settings, and ix/base for base64, UTF-8 and dates
- The same themes and safety rules as [tuigram](https://github.com/erictran308/tuigram), [tuitube](https://github.com/erictran308/tuitube) and [tuimeta](https://github.com/erictran308/tuimeta)
- Colors from [Catppuccin](https://catppuccin.com), [Tokyo Night](https://github.com/folke/tokyonight.nvim), [Dracula](https://draculatheme.com), [Gruvbox](https://github.com/morhetz/gruvbox), [Nord](https://www.nordtheme.com) and [Rosé Pine](https://rosepinetheme.com)

## License

[MIT](LICENSE)
