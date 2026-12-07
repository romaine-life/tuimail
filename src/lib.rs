//! tuimail: email in your terminal. The program is `run`, which `tuimail.exe` (`src/main.rs`)
//! and ordos's `tuimail` role (ATT-55) both start.
//!
//! Beside it, the mail engine and the relay's wire are public for tuimail's session,
//! romaine-life/tuimail-session, which runs the same workers on the home cluster and takes this
//! crate by tag (TUI-21): no world member ships a cluster image (ORD-72), so the session lives
//! outside the world and tuimail never depends on it. The engine is the `pub mod`s below:
//! accounts and what they sign in with ([`account`], [`secrets`], [`oauth`]), the per-account
//! workers that talk IMAP, POP3 and SMTP ([`worker`], [`imap`]), TLS and HTTP ([`net`],
//! [`http`]), reading and writing mail ([`mail`], [`compose`], [`text`]), the store, the data
//! folder and the log ([`store`], [`config`], [`logfile`]); the wire is [`relay`]. Anything else
//! stays private, so what the session may use is named here.

pub mod account;
mod agent;
mod app;
pub mod compose;
mod composer;
pub mod config;
mod demo;
pub mod http;
mod icons;
pub mod imap;
mod info;
#[cfg(test)]
mod live;
pub mod logfile;
pub mod mail;
mod mcp;
pub mod net;
mod notify;
pub mod oauth;
mod palette;
mod pop3;
pub mod relay;
mod release;
pub mod secrets;
mod settings;
mod setup;
mod smtp;
pub mod store;
mod tags;
pub mod text;
mod theme;
mod threads;
mod tools;
mod ui;
mod unsubscribe;
mod utf7;
pub mod worker;

use std::collections::HashMap;
use std::ffi::OsString;
use std::io::{Write, stdout};

use anyhow::{Context, Result, bail};
use crossterm::event::{
    DisableBracketedPaste, DisableFocusChange, EnableBracketedPaste, EnableFocusChange,
};
use crossterm::execute;

use crate::account::{Auth, PasswordFrom};

/// tuimail, as its own `tuimail.exe` and as ordos's `tuimail` role run it: what `main` did,
/// returning the exit code. `args` are its arguments, without the program's name. A failure
/// prints as `main` returning it did, `Error: ` and the error's chain, and ends with 1.
pub fn run(args: Vec<OsString>) -> i32 {
    // Before any thread of tuimail's exists: PATH keeps only its absolute folders.
    // tuimail names every program it starts by its full path, but code it
    // uses starts some by name (crossterm's `tput`), and so does xdg-open:
    // an empty or relative entry would let one planted in the folder
    // tuimail was started from run.
    #[cfg(unix)]
    match tools::absolute_path_entries(std::env::var_os("PATH")) {
        // SAFETY: first thing in run, before the runtime or any thread.
        Some(path) => unsafe { std::env::set_var("PATH", path) },
        // SAFETY: as above.
        None => unsafe { std::env::remove_var("PATH") },
    }
    let args = args
        .into_iter()
        .map(|a| a.to_string_lossy().into_owned())
        .collect();
    let result = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()
        .map_err(anyhow::Error::from)
        .and_then(|runtime| runtime.block_on(start(args)));
    match result {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("Error: {e:?}");
            1
        }
    }
}

async fn start(args: Vec<String>) -> Result<()> {
    let started_with = args.clone();
    info::read_installed_path();
    config::load_dotenv();
    let mut args = args.into_iter();
    let mut check = false;
    match args.next().as_deref() {
        None => {}
        Some("--check") => check = true,
        Some("--demo") => return demo::run().await,
        // An agent's: stdout is the agent's, for MCP only.
        Some("mcp") => {
            let demo = match args.next().as_deref() {
                None => false,
                Some("--demo") => true,
                Some(other) => bail!(
                    "unknown argument {:?}; see tuimail --help",
                    text::clean(other)
                ),
            };
            return mcp::run(config::Config::load()?.data_dir, demo).await;
        }
        // at-update's, after it installs a release: the open tuimail is
        // told, and restarts onto it when that loses nothing.
        Some("release-ready") => {
            if let Some(other) = args.next() {
                bail!(
                    "unknown argument {:?}; see tuimail --help",
                    text::clean(&other)
                );
            }
            return print(release::tell(&config::Config::load()?.data_dir).await);
        }
        Some("-h" | "--help") => return print(&help()?),
        Some("-V" | "--version") => {
            return print(&format!("tuimail {}\n", info::version()));
        }
        Some(other) => bail!(
            "unknown argument {:?}; see tuimail --help",
            text::clean(other)
        ),
    }

    // One mail app at a time (FP-17): a second one, opened outside the at
    // menu, says "tuimail is already open" and exits 1 before it reads or
    // opens anything. `--check` and everything above run beside it.
    if !check {
        one_copy::claim_or_exit("tuimail");
    }

    // Everything that can fail does so before the terminal is taken over,
    // so errors print as normal text.
    let config = config::Config::load()?;
    let settings_path = settings::path(&config.data_dir);
    let (settings, unknown_settings) = settings::Settings::load_checked(&settings_path)?;
    let (accounts, warnings) = account::load(&account::path(&config.data_dir))?;
    let keychain = secrets::init_keychain();
    if check {
        return print_check(&config, &settings, &accounts, &warnings, keychain);
    }
    let unlogged = logfile::open(&config.data_dir, accounts.len()).err();
    let store = store::Store::open(&config.data_dir.join("tuimail.db"))
        .inspect_err(|e| logfile::failed("opening the cache", None, e))?;

    // Password commands run now, with the terminal, so one that needs to
    // be unlocked (gpg, a password manager) can ask. What fails is said
    // once the app is up: printed here, it'd be under the full screen.
    let mut notes = Vec::new();
    let mut passwords = HashMap::new();
    for (i, account) in accounts.iter().enumerate() {
        let command = account.password == PasswordFrom::Command
            || (account.auth == Auth::Oauth2 && !oauth::built_in(account));
        if command {
            match secrets::run_command(&account.password_command, true).await {
                Ok(secret) if account.auth != Auth::Oauth2 => {
                    passwords.insert(account.id(), secret);
                }
                Ok(_) => {}
                Err(e) => {
                    logfile::failed("running password_command", Some(i + 1), &e);
                    notes.push(format!("{}: {e:#}", account.shown_name()));
                }
            }
        }
    }

    need_terminal()?;
    let (tx, rx) = tokio::sync::mpsc::unbounded_channel();
    let mut terminal = ratatui::init();
    panic_hook();
    // A pasted path arrives as one event instead of keystrokes.
    execute!(stdout(), EnableBracketedPaste)?;
    // The terminal says when its window loses and gets the focus (CSI
    // ?1004h): a waiting release restarts only out of sight (`release.rs`).
    execute!(stdout(), EnableFocusChange)?;
    let mut app = app::App::with_passwords(
        store,
        settings,
        accounts,
        passwords,
        keychain,
        Some(config.data_dir.clone()),
        tx,
    );
    app.agent_socket = Some(agent::socket(&config.data_dir, false));
    notes.extend(warnings);
    if let Some(e) = unlogged {
        notes.push(format!("{}: {e}", logfile::FILE));
    }
    if !unknown_settings.is_empty() {
        notes.push(format!(
            "settings.toml: tuimail doesn't know {}, so it's ignored",
            unknown_settings.join(", ")
        ));
    }
    if let Some(note) = notes.first() {
        app.error(note.clone());
    }
    app.follow_moves();
    let result = app.run(&mut terminal, rx).await;
    let restart = app.restart;
    let moving = app.release.moving.take();
    drop(app);
    let _ = execute!(stdout(), DisableFocusChange, DisableBracketedPaste);
    ratatui::restore();
    if let Err(e) = &result {
        logfile::failed("running", None, e);
    }
    logfile::stopped();
    if let (true, true, Some(exe)) = (restart, result.is_ok(), moving) {
        // The world's move: this pane starts again on the new build, same arguments.
        return notify::respawn_onto(&exe, &started_with);
    }
    if restart && result.is_ok() {
        // at-tmux starts the pane again on this code, on the new release.
        std::process::exit(release::RESTART_EXIT_CODE);
    }
    result
}

/// A panic anywhere but in parsing or laying out a message (caught there)
/// ends the app: the terminal is put back, then the message is printed
/// without control characters, since it can quote a message. For the same
/// reason the log gets only where it happened.
pub fn panic_hook() {
    std::panic::set_hook(Box::new(|info| {
        logfile::panicked(info.location(), mail::panic_is_contained());
        if mail::panic_is_contained() {
            return;
        }
        let _ = execute!(
            stdout(),
            DisableFocusChange,
            DisableBracketedPaste,
            crossterm::cursor::Show
        );
        ratatui::restore();
        eprintln!("tuimail crashed: {}", text::clean(&info.to_string()));
        std::process::exit(101);
    }));
}

/// `tuimail --check`: where things are and what tuimail found.
fn print_check(
    config: &config::Config,
    settings: &settings::Settings,
    accounts: &[account::Account],
    warnings: &[String],
    keychain: bool,
) -> Result<()> {
    let mut out = format!(
        "tuimail {}\ndata folder  {}\nlog          {}\nkeychain     {}\n",
        info::version(),
        config::shown(&config.data_dir),
        config::shown(&config.data_dir.join(logfile::FILE)),
        if keychain {
            "the system's"
        } else {
            "none: passwords are asked for at each start"
        }
    );
    let session = settings.session.trim();
    if !session.is_empty() {
        let usable = match relay::client::Address::parse(session) {
            Ok(_) => "every account goes through it, signed in there".to_string(),
            Err(e) => format!("can't be used, so accounts connect nowhere: {e:#}"),
        };
        out.push_str(&format!(
            "session      {} ({usable})\n",
            text::one_line(session, 80)
        ));
    }
    if accounts.is_empty() {
        out.push_str("accounts     none yet: start tuimail to add one\n");
    }
    for (i, a) in accounts.iter().enumerate() {
        let protocol = match a.protocol {
            account::Protocol::Imap => "IMAP",
            account::Protocol::Pop3 => "POP3",
        };
        let signs_in = oauth::provider_for(a)
            .filter(|_| oauth::built_in(a))
            .map(|p| match a.password {
                PasswordFrom::Keychain => {
                    format!("signs in with {} (kept in the keychain)", p.name())
                }
                _ => format!("signs in with {} (each start)", p.name()),
            });
        let password = match (a.auth, a.password) {
            _ if signs_in.is_some() => signs_in.as_deref().unwrap_or_default(),
            (Auth::Oauth2, _) => "OAuth2 token from password_command",
            (_, PasswordFrom::Keychain) => "keychain",
            (_, PasswordFrom::Ask) => "asked",
            (_, PasswordFrom::Command) => "password_command",
        };
        out.push_str(&format!(
            "account {:<4} {} <{}>\n             {protocol} {}:{} ({:?}), sending {}:{} ({:?}), password: {password}\n",
            i + 1,
            a.shown_name(),
            text::one_line(&a.email, 80),
            text::one_line(&a.host, 80),
            a.port(),
            a.security,
            text::one_line(&a.smtp_host, 80),
            a.smtp_port(),
            a.smtp_security,
        ));
    }
    for warning in warnings {
        out.push_str(&format!("warning      {warning}\n"));
    }
    print(&out)
}

/// A plain error, before the screen is taken over, when tuimail isn't run
/// in a terminal (piped, or from a script): there'd be nothing to draw on.
pub fn need_terminal() -> Result<()> {
    use std::io::IsTerminal;
    if !std::io::stdin().is_terminal() || !stdout().is_terminal() {
        bail!("tuimail needs a terminal to run in (tuimail --help says more)");
    }
    Ok(())
}

/// Writes to stdout. A reader that stops early (`tuimail --help | head -1`)
/// is fine, where `println!` would panic on the closed pipe.
fn print(text: &str) -> Result<()> {
    match stdout().lock().write_all(text.as_bytes()) {
        Err(e) if e.kind() == std::io::ErrorKind::BrokenPipe => Ok(()),
        result => Ok(result.context("cannot write")?),
    }
}

fn help() -> Result<String> {
    Ok(format!(
        "tuimail {version}
Email in your terminal: IMAP and POP3 to read, SMTP to send, with arrow
keys or vim keys.

Usage: tuimail [-h | --help] [-V | --version] [--check] [--demo]
       tuimail mcp [--demo]
       tuimail release-ready

Inside the app, ? lists the keys and q quits. The first start asks for
an account: your address and password, the servers filled in for the
usual providers. --check says what tuimail found; --demo shows made-up
mail, connecting nowhere.

tuimail mcp is for AI agents (Claude Code, Claude Desktop, Cursor, ...):
an MCP server that reads and sorts your mail through the tuimail you
have open, once AI agents is on in its settings. Agents can mark, star,
tag, move and move to Trash; each change shows, can be undone with z,
and asks you first unless you turn that off. Nothing is deleted or sent.
tuimail mcp --demo reaches tuimail --demo instead, to try it on made-up
mail.

tuimail release-ready tells the tuimail you have open that a new release
is installed: it restarts onto it once nothing is being written or on
its way and its window isn't the one in front. The installer runs it.

With a session line in settings.toml, accounts go through tuimail's
session, the house's one sign-in to each account, run on a server (the
README's Session).

Passwords are kept in the system's keychain (or asked for each start,
or printed by a command of yours: see the README). Accounts, settings
and a cache of your mail are kept only on this computer, in:
  {data}
tuimail.log there says what failed and when, with no mail in it, and
calls accounts by the numbers --check gives them.

Environment:
  TM_DATA_DIR   keep them somewhere else (a full path)
  TM_ICONS      which icons: auto, nerd (Nerd Font) or plain
                (also `icons` in settings.toml)
",
        version = info::version(),
        data = config::shown(&config::data_dir()?),
    ))
}
