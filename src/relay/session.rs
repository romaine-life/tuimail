//! `tuimail session`: the house's one sign-in to each mail account, serving the PCs' tuimail
//! over the relay ([`super`]). It runs on the home cluster, its accounts from the same
//! `accounts.toml` the PCs have (OpenBao's `secret/home/tuimail`), what they sign in with sealed in its
//! store ([`super::vault`]), its log on stdout. Several copies of it run at once, on different computers:
//! each answers, and one of them asks the mail servers ([`super::one`]).
//!
//! Each PC that opens an account gets its own worker for it here, with the account's shared
//! [`Credentials`]: one sign-in, one access token renewed for every PC, each PC's requests and
//! events its own (a check answers the cache of the PC that asked).

use std::collections::HashMap;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::{Context, Result, bail};
use axum::Router;
use axum::extract::State;
use axum::extract::ws::{Message, WebSocket, WebSocketUpgrade};
use axum::http::{HeaderMap, StatusCode, Uri, header};
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use futures::{SinkExt, StreamExt};
use tokio::net::TcpListener;
use tokio::sync::mpsc::{UnboundedSender, unbounded_channel};
use tokio_util::sync::CancellationToken;

use super::calls::{No, Reader};
use super::db::{Place, Seal};
use super::one::{self, Work};
use super::token::{Checked, TokenChecker};
use super::vault::{Key, Vault};
use super::{
    BACKUP, BACKUP_DEVICE, FromSession, HEALTH, MAX_MESSAGE, PATH, READY, ToSession, decode, encode,
};
use crate::account::{self, Account};
use crate::oauth::Tokens;
use crate::secrets::{Credentials, Secret};
use crate::worker::{self, Endpoints, Event, Worker};
use crate::{logfile, net, text};

/// Where it listens, keeps its store, finds its key and its accounts.
#[derive(Debug, PartialEq)]
pub struct Options {
    pub listen: SocketAddr,
    pub key_file: PathBuf,
    pub accounts: PathBuf,
    /// Mail is changed by the calls too (`wishes.rs`): not without `--changes on`.
    pub changes: bool,
    /// And letters sent (`letters.rs`): not without `--sends on`, beside `--changes on`.
    pub sends: bool,
    /// The mail servers are watched, so that what changes there is listed at once (`watch.rs`): not without `--watch`.
    pub watch: Watch,
    /// Without it this copy only answers, and asks no mail server ever: `--fetches off`, to try one beside those that run.
    pub fetches: bool,
}

/// Which accounts' servers are watched.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Watch {
    Off,
    /// The one of this number, as the log has it.
    One(usize),
    All,
}

impl Watch {
    fn has(self, number: usize) -> bool {
        self == Self::All || self == Self::One(number)
    }
}

impl Options {
    pub const USAGE: &str = "tuimail session --listen ADDRESS:PORT --key-file FILE --accounts FILE [--changes on|off] [--sends on|off] [--watch on|off|NUMBER] [--fetches on|off] (or --self-test); its database is DATABASE_URL";

    pub fn parse(mut args: impl Iterator<Item = String>) -> Result<Self> {
        let (mut listen, mut key_file, mut accounts) = (None, None, None);
        let (mut changes, mut sends, mut watch, mut fetches) = (false, false, Watch::Off, true);
        let on = |name: &str, value: &str| match value {
            "on" => Ok(true),
            "off" => Ok(false),
            _ => bail!("{name} takes on or off"),
        };
        while let Some(arg) = args.next() {
            let value = args.next().with_context(|| {
                format!(
                    "{} needs a value; usage: {}",
                    text::clean(&arg),
                    Self::USAGE
                )
            })?;
            match arg.as_str() {
                "--listen" => {
                    listen = Some(value.parse().with_context(|| {
                        format!("--listen takes ADDRESS:PORT, not {:?}", text::clean(&value))
                    })?)
                }
                "--key-file" => key_file = Some(PathBuf::from(value)),
                "--accounts" => accounts = Some(PathBuf::from(value)),
                "--changes" => changes = on("--changes", &value)?,
                "--sends" => sends = on("--sends", &value)?,
                "--fetches" => fetches = on("--fetches", &value)?,
                "--watch" => {
                    watch = match value.as_str() {
                        "on" => Watch::All,
                        "off" => Watch::Off,
                        number => Watch::One(
                            number
                                .parse()
                                .context("--watch takes on, off or an account's number")?,
                        ),
                    }
                }
                other => bail!(
                    "unknown argument {:?}; usage: {}",
                    text::clean(other),
                    Self::USAGE
                ),
            }
        }
        let missing = |name: &str| format!("{name} is needed; usage: {}", Self::USAGE);
        Ok(Self {
            listen: listen.with_context(|| missing("--listen"))?,
            key_file: key_file.with_context(|| missing("--key-file"))?,
            accounts: accounts.with_context(|| missing("--accounts"))?,
            changes,
            sends,
            watch,
            fetches,
        })
    }
}

/// An account as the session serves it.
pub(super) struct Served {
    pub(super) creds: Credentials,
    pub(super) endpoints: Endpoints,
}

/// What every PC's connection shares.
/// How long a PC may say nothing before its connection is taken as gone: two missed token
/// renewals and a little. A connection the PC lost without a word (its network dropped) would
/// otherwise stay until its last token ran out, minutes, its workers holding the account's
/// connections open for nobody.
pub const QUIET_FOR: Duration = Duration::from_secs(75);
/// Connections to the store that answer the reading calls.
const READERS: usize = 3;

pub struct Shared {
    /// How long a PC may say nothing ([`QUIET_FOR`]; shorter in tests).
    pub quiet_for: Duration,
    pub(super) accounts: HashMap<String, Served>,
    /// The store, where the archive is; none in tests that need no archive.
    vault: Option<Arc<Vault>>,
    /// The store open for reading alone, for the window's calls.
    pub reader: Option<Arc<Reader>>,
    /// The number of its last change, for the same (`number.rs`).
    pub numbers: Option<Arc<super::number::Numbers>>,
    /// The changing calls are answered (`--changes on`).
    pub changes: bool,
    /// And `send` (`--sends on`).
    pub sends: bool,
    /// The accounts that are watched, by their numbers; none where nothing is to be watched.
    watching: Option<Vec<usize>>,
    /// Cancelled as this copy is to end: it answers what it was asked, and takes nothing new.
    pub ending: CancellationToken,
    /// Where the sealed copy is made from, one at a time.
    copied: Option<(Place, Seal)>,
    copying: Arc<tokio::sync::Semaphore>,
    /// Their ids, in `accounts.toml`'s order.
    order: Vec<String>,
    checker: TokenChecker,
}

impl Shared {
    /// The accounts the session can serve, what each signs in with read from `vault` and kept
    /// there. An account whose password comes from a command, or whose certificate can't be
    /// read here, is left out (and logged by its place).
    pub async fn new(
        accounts: Vec<Account>,
        vault: Option<Arc<Vault>>,
        checker: TokenChecker,
    ) -> Result<Self> {
        let mut served = HashMap::new();
        let mut order = Vec::new();
        for (i, account) in accounts.into_iter().enumerate() {
            let number = i + 1;
            if account.problem().is_some() {
                logfile::warning("left out: the account isn't usable", Some(number));
                continue;
            }
            let tls = match net::tls_config(account.certificate.as_deref()) {
                Ok(tls) => tls,
                Err(e) => {
                    logfile::failed("reading the certificate", Some(number), &e);
                    continue;
                }
            };
            let account = Arc::new(account);
            let id = account.id();
            let endpoints = Endpoints::of(&account, tls);
            let mut creds = Credentials::new(account, false).numbered(number);
            if creds.uses_command() {
                logfile::note("left out: its password comes from a command", Some(number));
                continue;
            }
            if let Some(vault) = &vault {
                let (kept, key) = (vault.clone(), id.clone());
                creds = creds.keeping(Arc::new(move |secret| kept.keep(&key, secret)));
                if let Some(secret) = vault.credential(&id)? {
                    give(&creds, secret).await;
                }
            }
            order.push(id.clone());
            served.insert(id, Served { creds, endpoints });
        }
        Ok(Self {
            quiet_for: QUIET_FOR,
            accounts: served,
            reader: None,
            numbers: None,
            changes: false,
            sends: false,
            watching: None,
            ending: CancellationToken::new(),
            copied: None,
            copying: Arc::new(tokio::sync::Semaphore::new(1)),
            vault,
            order,
            checker,
        })
    }
}

/// Uses `secret` for the account from now on: a refresh token if it signs in, else its
/// password.
async fn give(creds: &Credentials, secret: Secret) {
    if creds.signs_in() {
        creds.set_tokens(Tokens {
            // None yet: the first login renews it with the refresh token.
            access: Secret::new(""),
            refresh: Some(secret),
            renew_at: Instant::now(),
        });
    } else {
        creds.set(secret).await;
    }
}

/// `tuimail session ...`: the session, or with `--self-test` alone the image's smoke test.
pub async fn main(args: impl Iterator<Item = String>) -> Result<()> {
    let args: Vec<String> = args.collect();
    if let [first, rest @ ..] = args.as_slice()
        && first == "--take-addresses"
    {
        return take_addresses(Options::parse(rest.iter().cloned())?);
    }
    if args
        .iter()
        .any(|a| a == "--take-store" || a == "--check-store")
    {
        return super::import::main(&args);
    }
    if let [take, file, option, key] = args.as_slice()
        && (take.as_str(), option.as_str()) == ("--take-copy", "--key-file")
    {
        let from: Box<dyn std::io::Read> = match file.as_str() {
            "-" => Box::new(std::io::stdin()),
            file => Box::new(std::fs::File::open(file).context("no such copy")?),
        };
        let from = std::io::BufReader::new(from);
        let (place, key) = (Place::from_env()?, Key::read(&PathBuf::from(key))?);
        let took = super::copy::take(&place, &key, from).await?;
        println!("took {}", took.join(", "));
        return Ok(());
    }
    if args == ["--self-test"] {
        return super::selftest::run().await;
    }
    run(Options::parse(args.into_iter())?).await
}

/// `tuimail session --take-addresses <the session's own options>`: the addresses ix knew, a line of JSON each
/// from standard input, put in the store beside the session that runs. By hand, by whoever may run a program
/// in its pod: no call from outside does it.
fn take_addresses(options: Options) -> Result<()> {
    let mut lines = String::new();
    std::io::Read::read_to_string(&mut std::io::stdin().lock(), &mut lines)?;
    let vault = Vault::open(&Place::from_env()?, &Key::read(&options.key_file)?)?;
    let taken = super::calls::take_addresses(&mut vault.db(), &lines)?;
    println!("took {taken} addresses");
    Ok(())
}

pub async fn run(options: Options) -> Result<()> {
    panic_hook();
    let (accounts, _warnings) = account::load(&options.accounts)?;
    logfile::to_stdout(accounts.len());
    let (listen, fetches) = (options.listen, options.fetches);
    let key = Key::read(&options.key_file)?;
    let place = Place::from_env()?;
    let vault = Arc::new(Vault::open(&place, &key)?);
    let mut shared = Shared::new(accounts, Some(vault.clone()), TokenChecker::openbao()).await?;
    shared.copied = Some((place.clone(), Seal::of(&key)));
    shared.reader = Some(Reader::new(
        (0..READERS)
            .map(|_| Vault::read_alone(&place, &key))
            .collect(),
    ));
    let numbers = super::number::Numbers::new(Vault::read_alone(&place, &key))?;
    let _numbering = super::number::keep(numbers.clone());
    shared.numbers = Some(numbers);
    shared.changes = options.changes;
    shared.sends = options.changes && options.sends;
    shared.watching = (options.watch != Watch::Off).then(|| {
        (shared.accounts.values().map(|served| served.creds.number()))
            .filter(|number| options.watch.has(*number))
            .collect()
    });
    let shared = Arc::new(shared);
    let ending = shared.ending.clone();
    let told = ending.clone();
    tokio::spawn(async move {
        told_to_end().await;
        logfile::note("told to end", None);
        told.cancel();
    });
    let (of, by) = (shared.clone(), vault.clone());
    let options = Arc::new(options);
    let start = move || -> futures::future::BoxFuture<'static, Work> {
        let (shared, vault, options) = (of.clone(), by.clone(), options.clone());
        Box::pin(async move { work(&shared, &vault, &options).await })
    };
    let ends = ending.clone();
    let fetching = tokio::spawn(async move {
        if fetches {
            one::stand(place, vault, ends, Box::new(start)).await;
        }
    });
    let listener = TcpListener::bind(listen)
        .await
        .with_context(|| format!("cannot listen on {listen}"))?;
    let serving = serve(listener, shared);
    tokio::pin!(serving);
    tokio::select! {
        ended = &mut serving => ended?,
        () = ending.cancelled() => {
            // What was asked is answered, and what is on its way to a mail server ends whole.
            let _ = tokio::time::timeout(TO_END, async { tokio::join!(&mut serving, fetching) }).await;
        }
    }
    Ok(())
}

/// How long the end may take: less than Kubernetes gives it.
const TO_END: Duration = Duration::from_secs(25);

#[cfg(unix)]
async fn told_to_end() {
    use tokio::signal::unix::{SignalKind, signal};
    match signal(SignalKind::terminate()) {
        Ok(mut told) => {
            told.recv().await;
        }
        Err(_) => std::future::pending().await,
    }
}

#[cfg(not(unix))]
async fn told_to_end() {
    std::future::pending().await
}

/// What the one copy does that asks the mail servers.
async fn work(shared: &Shared, vault: &Arc<Vault>, options: &Options) -> Work {
    let _ = super::vault::state(&vault.db(), super::vault::LIVES, 1);
    let mut work = Work::default();
    let mut stand = Vec::new();
    for (id, served) in &shared.accounts {
        // The copy before may have been given another.
        if let Ok(Some(secret)) = vault.credential(id) {
            give(&served.creds, secret).await;
        }
        let its = || {
            (
                vault.clone(),
                served.creds.clone(),
                served.endpoints.clone(),
            )
        };
        // The mail servers looked at as soon as something changes there (`watch.rs`).
        if options.watch.has(served.creds.number()) {
            let stands = Arc::new(super::watch::Stands::of(vault, served.creds.number()));
            stand.push(stands.clone());
            let (vault, creds, endpoints) = its();
            work.any
                .push(super::watch::keep(vault, creds, endpoints, stands));
        }
        // Every account copied into the archive, for good (`archive.rs`).
        let (of, creds, endpoints) = its();
        work.any.push(super::archive::keep(of, creds, endpoints));
        if options.changes {
            let (of, creds, endpoints) = its();
            work.whole.push(super::wishes::keep(of, creds, endpoints));
        }
        if shared.sends {
            let (of, creds, endpoints) = its();
            work.whole.push(super::letters::keep(of, creds, endpoints));
        }
    }
    work.any.push(super::watch::tell(vault.clone(), stand));
    work.any
        .push(tokio::spawn(super::lists::describe(vault.clone())));
    work
}

/// Serves the relay and the health check on `listener` until it fails.
pub async fn serve(listener: TcpListener, shared: Arc<Shared>) -> Result<()> {
    let app = Router::new()
        .route(HEALTH, get(|| async { "ok" }))
        .route(READY, get(ready))
        .route(BACKUP, get(backup))
        .route("/watching", get(watching))
        .route(PATH, get(upgrade))
        .route("/archive/search", get(archive_search))
        .route("/archive/read", get(archive_read))
        .route("/v1/here", get(here))
        .route("/v1/{call}", post(call))
        .with_state(shared.clone());
    axum::serve(listener, app)
        .with_graceful_shutdown(shared.ending.clone().cancelled_owned())
        .await?;
    Ok(())
}

/// Whether this copy can answer now: its database does, and it isn't about to end.
async fn ready(State(shared): State<Arc<Shared>>) -> Response {
    let answers = async {
        let Some(reader) = shared.reader.clone() else {
            return false;
        };
        let asked = tokio::task::spawn_blocking(move || reader.answers());
        matches!(
            tokio::time::timeout(Duration::from_secs(3), asked).await,
            Ok(Ok(true))
        )
    };
    if !shared.ending.is_cancelled() && answers.await {
        "ok".into_response()
    } else {
        (StatusCode::SERVICE_UNAVAILABLE, "it can't answer now").into_response()
    }
}

/// Whether new mail is seen at once, for the house's alert: no longer once an account hasn't been watched for an
/// hour. It says nothing else, and to anybody.
async fn watching(State(shared): State<Arc<Shared>>) -> Response {
    let stands = match (shared.watching.clone(), shared.vault.clone()) {
        (Some(numbers), Some(vault)) => {
            tokio::task::spawn_blocking(move || super::watch::all_stand(&vault, &numbers))
                .await
                .unwrap_or(false)
        }
        _ => true,
    };
    if stands {
        "ok".into_response()
    } else {
        (
            StatusCode::SERVICE_UNAVAILABLE,
            "an account isn't watched for new mail",
        )
            .into_response()
    }
}

/// The token in `Authorization: Bearer`.
fn bearer(headers: &HeaderMap) -> Option<&str> {
    headers
        .get(header::AUTHORIZATION)?
        .to_str()
        .ok()?
        .strip_prefix("Bearer ")
        .map(str::trim)
}

async fn upgrade(
    State(shared): State<Arc<Shared>>,
    headers: HeaderMap,
    ws: WebSocketUpgrade,
) -> Response {
    let Some(token) = bearer(&headers) else {
        return (StatusCode::UNAUTHORIZED, "no token").into_response();
    };
    match shared.checker.check(token).await {
        Ok(checked) => ws
            .max_message_size(MAX_MESSAGE)
            .max_frame_size(MAX_MESSAGE)
            .on_upgrade(move |socket| serve_pc(socket, shared, checked)),
        Err(_) => {
            logfile::warning("refused a PC: its token isn't good", None);
            (StatusCode::UNAUTHORIZED, "token refused").into_response()
        }
    }
}

/// The store's sealed copy (`copy.rs`), for the NAS alone. One that fails is cut off, which its taker sees.
async fn backup(State(shared): State<Arc<Shared>>, headers: HeaderMap) -> Response {
    let good = match bearer(&headers) {
        Some(token) => (shared.checker)
            .check_for(token, super::token::BACKUP_AUDIENCE)
            .await
            .is_ok_and(|checked| checked.device == BACKUP_DEVICE),
        None => false,
    };
    if !good {
        logfile::warning("refused a backup: its token isn't the NAS's", None);
        return (StatusCode::UNAUTHORIZED, "token refused").into_response();
    }
    let Some((place, seal)) = shared.copied.clone() else {
        return (StatusCode::NOT_FOUND, "no store").into_response();
    };
    let Ok(turn) = shared.copying.clone().try_acquire_owned() else {
        return (StatusCode::CONFLICT, "one is being made").into_response();
    };
    let (to, from) = tokio::sync::mpsc::channel(4);
    tokio::spawn(async move {
        let _turn = turn;
        match super::copy::give(&place, &seal, &to).await {
            Ok(()) => logfile::note("gave the NAS a copy", None),
            Err(e) => {
                logfile::failed("giving the NAS a copy", None, &e);
                let _ = to.send(Err(std::io::Error::other("cut off"))).await;
            }
        }
    });
    let body = futures::stream::unfold(from, |mut from| async {
        from.recv().await.map(|some| (some, from))
    });
    axum::body::Body::from_stream(body).into_response()
}

/// The archive, when the token is the house's search's; else the refusal.
async fn asked(shared: &Shared, headers: &HeaderMap) -> Result<Arc<Vault>, Response> {
    let good = match bearer(headers) {
        Some(token) => shared
            .checker
            .check_for(token, super::token::SEARCH_AUDIENCE)
            .await
            .is_ok(),
        None => false,
    };
    if !good {
        logfile::warning(
            "refused a search: its token isn't the house's search's",
            None,
        );
        return Err((StatusCode::UNAUTHORIZED, "token refused").into_response());
    }
    shared
        .vault
        .clone()
        .ok_or_else(|| (StatusCode::NOT_FOUND, "no store").into_response())
}

async fn archive_search(
    State(shared): State<Arc<Shared>>,
    uri: Uri,
    headers: HeaderMap,
) -> Response {
    let vault = match asked(&shared, &headers).await {
        Ok(vault) => vault,
        Err(refusal) => return refusal,
    };
    let query = uri.query().unwrap_or_default();
    let typed = super::ask::value(query, "q").unwrap_or_default();
    let most = super::ask::value(query, "n")
        .and_then(|n| n.parse().ok())
        .unwrap_or(5);
    match super::ask::search(vault, &typed, most)
        .await
        .map(|told| serde_json::to_string(&told))
    {
        Ok(Ok(json)) => ([(header::CONTENT_TYPE, "application/json")], json).into_response(),
        _ => {
            logfile::warning("a search of the archive failed", None); // never with what was asked
            (
                StatusCode::INTERNAL_SERVER_ERROR,
                "the archive can't be searched",
            )
                .into_response()
        }
    }
}

async fn archive_read(State(shared): State<Arc<Shared>>, uri: Uri, headers: HeaderMap) -> Response {
    let vault = match asked(&shared, &headers).await {
        Ok(vault) => vault,
        Err(refusal) => return refusal,
    };
    let id = super::ask::value(uri.query().unwrap_or_default(), "id")
        .and_then(|id| id.parse().ok())
        .unwrap_or(-1);
    match super::ask::read(vault, id).await {
        Ok(Some(text)) => text.into_response(),
        Ok(None) => (StatusCode::NOT_FOUND, "no such message").into_response(),
        Err(_) => {
            logfile::warning("reading from the archive failed", None);
            (StatusCode::INTERNAL_SERVER_ERROR, "it can't be read").into_response()
        }
    }
}

/// An answer to a window that isn't what it asked.
fn say(status: StatusCode, why: &str) -> Response {
    let json = serde_json::json!({ "error": why }).to_string();
    (status, [(header::CONTENT_TYPE, "application/json")], json).into_response()
}

/// `/v1/here?after=N&wait=S`: the number of the store's last change, once it is another than N or S seconds are
/// over; at once without them.
async fn here(State(shared): State<Arc<Shared>>, uri: Uri, headers: HeaderMap) -> Response {
    let good = match bearer(&headers) {
        Some(token) => (shared.checker)
            .check_for(token, super::token::WINDOW_AUDIENCE)
            .await
            .is_ok(),
        None => false,
    };
    if !good {
        logfile::warning("refused a call: its token isn't a PC's for it", None);
        return say(StatusCode::UNAUTHORIZED, "token refused");
    }
    let Some(numbers) = shared.numbers.clone() else {
        return say(StatusCode::NOT_FOUND, "no store");
    };
    let (mut after, mut wait) = (0, 0);
    for pair in uri.query().unwrap_or_default().split('&') {
        let (name, value) = pair.split_once('=').unwrap_or((pair, ""));
        let into = match name {
            "after" => &mut after,
            "wait" => &mut wait,
            _ => continue,
        };
        let Ok(value) = value.parse::<u64>() else {
            return say(StatusCode::BAD_REQUEST, "after and wait are numbers");
        };
        *into = value;
    }
    // As it ends, whoever waits is told the number as it is, and asks another copy.
    let found = tokio::select! {
        found = numbers.after(after, Duration::from_secs(wait)) => found,
        () = shared.ending.cancelled() => numbers.now(),
    };
    match found {
        Ok(number) => (
            [
                (header::CONTENT_TYPE, "application/json"),
                (header::CACHE_CONTROL, "no-store"),
            ],
            serde_json::json!({ "number": number }).to_string(),
        )
            .into_response(),
        Err(e) => {
            logfile::failed("reading the last change's number", None, &e);
            say(StatusCode::INTERNAL_SERVER_ERROR, "the store can't be read")
        }
    }
}

/// What ix's mail window asks (`calls.rs`).
async fn call(
    State(shared): State<Arc<Shared>>,
    axum::extract::Path(name): axum::extract::Path<String>,
    headers: HeaderMap,
    body: axum::body::Body,
) -> Response {
    let changes = super::wishes::CALLS.contains(&name.as_str());
    let (audience, most) = if changes {
        (
            super::token::CHANGE_AUDIENCE,
            match name.as_str() {
                "put-draft" => super::drafts::MOST_ASKED,
                "send" => super::letters::MOST_ASKED,
                _ => super::wishes::MOST_ASKED,
            },
        )
    } else {
        (super::token::WINDOW_AUDIENCE, super::calls::MOST_ASKED)
    };
    let good = match bearer(&headers) {
        Some(token) => shared.checker.check_for(token, audience).await.is_ok(),
        None => false,
    };
    if !good {
        logfile::warning("refused a call: its token isn't a PC's for it", None);
        return say(StatusCode::UNAUTHORIZED, "token refused");
    }
    if name == "send" && !shared.sends {
        return say(StatusCode::FORBIDDEN, "nothing is sent here");
    }
    if changes && !shared.changes {
        return say(StatusCode::FORBIDDEN, "mail isn't changed here");
    }
    let (Some(reader), Some(vault)) = (shared.reader.clone(), shared.vault.clone()) else {
        return say(StatusCode::NOT_FOUND, "no store");
    };
    let Ok(body) = axum::body::to_bytes(body, most).await else {
        return say(StatusCode::PAYLOAD_TOO_LARGE, "too long a question");
    };
    let answered = tokio::task::spawn_blocking(move || {
        if changes {
            super::wishes::change(&vault, &name, &body)
        } else {
            reader.answer(&name, &body)
        }
    });
    match answered.await {
        Ok(Ok(answer)) => (
            [
                (header::CONTENT_TYPE, "application/json"),
                (header::CACHE_CONTROL, "no-store"),
            ],
            answer.to_string(),
        )
            .into_response(),
        Ok(Err(No::Asked(why))) => say(StatusCode::BAD_REQUEST, why),
        Ok(Err(No::Failed(e))) => {
            logfile::failed("answering a call", None, &e); // its class alone, never with what was asked
            say(StatusCode::INTERNAL_SERVER_ERROR, "the store can't be read")
        }
        Err(_) => say(StatusCode::INTERNAL_SERVER_ERROR, "the store can't be read"),
    }
}

/// When a token that runs out at `expires` (Unix seconds) has run out.
/// With the same few seconds' grace the token check allows, so a renewal on its way when the
/// last token runs out still arrives.
fn deadline(expires: i64) -> tokio::time::Instant {
    let left = expires + super::token::LEEWAY - chrono::Utc::now().timestamp();
    tokio::time::Instant::now() + Duration::from_secs(left.max(0) as u64)
}

/// One PC's connection: its workers, and where their events go.
struct Pc {
    workers: HashMap<String, Worker>,
    tx: UnboundedSender<FromSession>,
}

impl Pc {
    async fn handle(&mut self, shared: &Shared, message: ToSession) {
        match message {
            ToSession::Token(_) => {}
            ToSession::Open { account } => {
                let Some(served) = shared.accounts.get(&account) else {
                    return self.failed(account, "the session doesn't have this account");
                };
                if self.workers.contains_key(&account) {
                    return;
                }
                let (tx, id) = (self.tx.clone(), account.clone());
                let sink: worker::Sink = Arc::new(move |event: Event| {
                    let _ = tx.send(FromSession::Event {
                        account: id.clone(),
                        event,
                    });
                });
                let worker = worker::spawn(served.creds.clone(), served.endpoints.clone(), sink);
                self.workers.insert(account, worker);
            }
            ToSession::Close { account } => {
                self.workers.remove(&account);
            }
            ToSession::Request { account, request } => match self.workers.get(&account) {
                Some(worker) => {
                    let _ = worker.tx.send(request);
                }
                None => self.failed(account, "the account isn't open"),
            },
            ToSession::Send {
                account,
                id,
                from,
                to,
                raw,
            } => {
                let Some(served) = shared.accounts.get(&account) else {
                    let _ = self.tx.send(FromSession::Sent {
                        account,
                        id,
                        error: Some("the session doesn't have this account".into()),
                    });
                    return;
                };
                let (creds, smtp, tx) = (
                    served.creds.clone(),
                    served.endpoints.smtp.clone(),
                    self.tx.clone(),
                );
                // Not stopped with the connection: a send under way finishes, or the user,
                // never told, might send it again.
                tokio::spawn(async move {
                    let result = worker::send(creds, smtp, from, to, raw).await;
                    let _ = tx.send(FromSession::Sent {
                        account,
                        id,
                        error: result.err().map(|e| text::one_line(&format!("{e:#}"), 300)),
                    });
                });
            }
            ToSession::Credential { account, secret } => {
                if let Some(served) = shared.accounts.get(&account) {
                    give(&served.creds, secret).await;
                }
            }
            ToSession::Retry { account } => {
                if let Some(served) = shared.accounts.get(&account) {
                    served.creds.retry();
                }
            }
            ToSession::SearchArchive { id, query } => {
                let (vault, tx) = (shared.vault.clone(), self.tx.clone());
                // On a blocking thread: a search of a big archive reads a lot.
                tokio::task::spawn_blocking(move || {
                    let result = match vault {
                        Some(vault) => vault
                            .search_archive(&query, super::archive::MAX_FOUND)
                            .map_err(|e| text::one_line(&format!("{e:#}"), 300)),
                        None => Err("the session keeps no archive".into()),
                    };
                    let _ = tx.send(FromSession::Found { id, result });
                });
            }
            ToSession::ReadArchived { id, message } => {
                let (vault, tx) = (shared.vault.clone(), self.tx.clone());
                tokio::task::spawn_blocking(move || {
                    let result = match vault {
                        Some(vault) => vault
                            .archived(message)
                            .map_err(|e| text::one_line(&format!("{e:#}"), 300)),
                        None => Err("the session keeps no archive".into()),
                    };
                    let _ = tx.send(FromSession::Archived { id, result });
                });
            }
        }
    }

    fn failed(&self, account: String, error: &str) {
        let _ = self.tx.send(FromSession::Event {
            account,
            event: Event::Failed {
                what: "relaying".into(),
                error: error.into(),
            },
        });
    }
}

async fn serve_pc(socket: WebSocket, shared: Arc<Shared>, checked: Checked) {
    logfile::note("a PC connected", None);
    let (mut out, mut incoming) = socket.split();
    let (tx, mut rx) = unbounded_channel();
    let _ = tx.send(FromSession::Accounts(shared.order.clone()));
    let mut pc = Pc {
        workers: HashMap::new(),
        tx,
    };
    let mut until = deadline(checked.expires);
    let mut heard = tokio::time::Instant::now();
    let why = loop {
        tokio::select! {
            message = incoming.next() => match message {
                Some(Ok(Message::Binary(bytes))) => match decode::<ToSession>(&bytes).inspect(|_| heard = tokio::time::Instant::now()) {
                    Ok(ToSession::Token(token)) => match shared.checker.check(&token).await {
                        Ok(checked) => until = deadline(checked.expires),
                        Err(_) => break "a PC's new token isn't good",
                    },
                    Ok(message) => pc.handle(&shared, message).await,
                    Err(_) => break "a PC sent something that isn't a relay message",
                },
                Some(Ok(Message::Ping(_) | Message::Pong(_))) => {}
                Some(Ok(Message::Text(_))) => break "a PC sent something that isn't a relay message",
                Some(Ok(Message::Close(_))) | None => break "a PC left",
                Some(Err(_)) => break "a PC's connection broke",
            },
            Some(reply) = rx.recv() => {
                let Ok(bytes) = encode(&reply) else { continue };
                if out.send(Message::Binary(bytes.into())).await.is_err() {
                    break "a PC's connection broke";
                }
            }
            () = tokio::time::sleep_until(until) => break "a PC's token ran out",
            () = tokio::time::sleep_until(heard + shared.quiet_for) => break "a PC went quiet",
        }
    };
    logfile::note(why, None);
    let _ = out.close().await;
}

/// A crash is logged by where it happened, never its message, which can quote mail.
fn panic_hook() {
    std::panic::set_hook(Box::new(|info| {
        if crate::mail::panic_is_contained() {
            return;
        }
        logfile::panicked(info.location(), false);
        std::process::exit(101);
    }));
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(list: &[&str]) -> impl Iterator<Item = String> {
        list.iter()
            .map(|s| s.to_string())
            .collect::<Vec<_>>()
            .into_iter()
    }

    #[test]
    fn options_name_everything() {
        let options = Options::parse(args(&[
            "--listen",
            "0.0.0.0:8080",
            "--key-file",
            "/keys/key",
            "--accounts",
            "/config/accounts.toml",
        ]))
        .unwrap();
        assert_eq!(options.listen, "0.0.0.0:8080".parse().unwrap());
        assert_eq!(options.key_file, PathBuf::from("/keys/key"));
        assert!(Options::parse(args(&["--listen", "0.0.0.0:8080"])).is_err());
        assert!(Options::parse(args(&["--listen"])).is_err());
        assert!(Options::parse(args(&["--listen", "nowhere"])).is_err());
        assert!(Options::parse(args(&["--other", "x"])).is_err());
    }
}

#[cfg(all(test, target_os = "linux"))]
mod door_tests {
    use super::*;
    use crate::relay::db;
    use crate::relay::token::tests::{checker, claims, good, token};
    use crate::relay::token::{ISSUER, SEARCH_AUDIENCE};
    use crate::relay::vault::{Key, Vault};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    async fn get_path(port: u16, path: &str, token: &str) -> (u16, Vec<u8>) {
        let mut stream = tokio::net::TcpStream::connect(("127.0.0.1", port))
            .await
            .unwrap();
        let request = format!(
            "GET {path} HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer {token}\r\nConnection: close\r\n\r\n"
        );
        stream.write_all(request.as_bytes()).await.unwrap();
        let mut answer = Vec::new();
        stream.read_to_end(&mut answer).await.unwrap();
        crate::http::parse_response(&answer).unwrap()
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn only_the_houses_search_reads_the_archive() {
        const RAW: &[u8] = b"From: Ann <ann@example.com>\r\nTo: bob@example.com\r\nSubject: Quarterly figures\r\nMessage-ID: <q1@example.com>\r\nDate: Thu, 19 Nov 2026 10:00:00 +0000\r\n\r\nThe numbers are in the spreadsheet.\r\n";
        let key = Key::from_hex(&"9a".repeat(32)).unwrap();
        let vault = Arc::new(Vault::open(&db::scratch(), &key).unwrap());
        let id = vault
            .archive(RAW, "The numbers are in the spreadsheet.")
            .unwrap();
        let (checker, _) = checker("k1");
        let shared = Shared::new(Vec::new(), Some(vault), checker).await.unwrap();
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(serve(listener, Arc::new(shared)));

        let search = token("k1", claims(SEARCH_AUDIENCE, ISSUER, 300));
        for path in [
            "/archive/search?q=NUMBERS+%22the%20spreadsheet%22",
            "/archive/search?q=%22-*+numbers+OR+%ZZ%",
        ] {
            let (status, body) = get_path(port, path, &search).await;
            assert_eq!(status, 200);
            assert!(String::from_utf8_lossy(&body).contains("The numbers are"));
        }
        let (status, _) = get_path(port, &format!("/archive/read?id={id}"), &search).await;
        assert_eq!(status, 200);
        assert_eq!(get_path(port, "/archive/read?id=-5", &search).await.0, 404);
        // A PC's token, and none: refused. And search's opens nothing else.
        for other in [good(300), String::new()] {
            assert_eq!(
                get_path(port, "/archive/search?q=numbers", &other).await.0,
                401
            );
            assert_eq!(get_path(port, "/archive/read?id=1", &other).await.0, 401);
        }
        assert_eq!(get_path(port, "/v1/here", &search).await.0, 401);
    }

    /// Mail is changed by the changing calls' own token alone, which opens nothing else, and by
    /// none while they are off.
    #[tokio::test(flavor = "multi_thread")]
    async fn only_its_own_token_changes_mail_and_opens_nothing_else() {
        use crate::relay::token::{AUDIENCE, BACKUP_AUDIENCE, CHANGE_AUDIENCE, WINDOW_AUDIENCE};
        for on in [false, true] {
            let key = Key::from_hex(&"9a".repeat(32)).unwrap();
            let place = db::scratch();
            let vault = Arc::new(Vault::open(&place, &key).unwrap());
            let (checker, _) = checker("k1");
            let mut shared = Shared::new(Vec::new(), Some(vault), checker).await.unwrap();
            shared.reader = Some(Reader::new(vec![Vault::read_alone(&place, &key)]));
            shared.changes = on;
            shared.sends = on;
            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let port = listener.local_addr().unwrap().port();
            tokio::spawn(serve(listener, Arc::new(shared)));
            let of = |audience: &str| token("k1", claims(audience, ISSUER, 300));
            let ask = async |call: &str, token: Option<String>| {
                let mut stream = tokio::net::TcpStream::connect(("127.0.0.1", port))
                    .await
                    .unwrap();
                let bearer =
                    token.map_or(String::new(), |t| format!("Authorization: Bearer {t}\r\n"));
                let request = format!(
                    "POST /v1/{call} HTTP/1.1\r\nHost: localhost\r\n{bearer}Content-Length: 2\r\nConnection: close\r\n\r\n{{}}"
                );
                stream.write_all(request.as_bytes()).await.unwrap();
                let mut answer = Vec::new();
                stream.read_to_end(&mut answer).await.unwrap();
                crate::http::parse_response(&answer).unwrap().0
            };
            for call in crate::relay::wishes::CALLS {
                assert_eq!(ask(call, None).await, 401, "{call}");
                for other in [AUDIENCE, WINDOW_AUDIENCE, SEARCH_AUDIENCE] {
                    assert_eq!(ask(call, Some(of(other))).await, 401, "{call} {other}");
                }
                let own = ask(call, Some(of(CHANGE_AUDIENCE))).await;
                assert!(own != 401 && (own == 403) != on, "{call}: {own}");
            }
            let change = of(CHANGE_AUDIENCE);
            assert_eq!(ask("accounts", Some(change.clone())).await, 401);
            for other in [
                AUDIENCE,
                WINDOW_AUDIENCE,
                SEARCH_AUDIENCE,
                CHANGE_AUDIENCE,
                BACKUP_AUDIENCE,
            ] {
                // The last by a PC's own device.
                assert_eq!(
                    get_path(port, "/backup", &of(other)).await.0,
                    401,
                    "{other}"
                );
            }
            for path in ["/v1/here", "/archive/search?q=x", "/archive/read?id=1"] {
                assert_eq!(get_path(port, path, &change).await.0, 401, "{path}");
            }
        }
    }

    /// A window's token reads by the calls alone, and no other token does.
    #[tokio::test(flavor = "multi_thread")]
    async fn each_token_opens_its_own_door_alone() {
        use crate::relay::token::{AUDIENCE, WINDOW_AUDIENCE};
        let key = Key::from_hex(&"9a".repeat(32)).unwrap();
        let place = db::scratch();
        let vault = Arc::new(Vault::open(&place, &key).unwrap());
        let (checker, _) = checker("k1");
        let mut shared = Shared::new(Vec::new(), Some(vault), checker).await.unwrap();
        shared.reader = Some(Reader::new(vec![Vault::read_alone(&place, &key)]));
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(serve(listener, Arc::new(shared)));
        let of = |audience: &str| token("k1", claims(audience, ISSUER, 300));
        let ask = async |token: &str| {
            let mut stream = tokio::net::TcpStream::connect(("127.0.0.1", port))
                .await
                .unwrap();
            let request = format!(
                "POST /v1/accounts HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer {token}\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{{}}"
            );
            stream.write_all(request.as_bytes()).await.unwrap();
            let mut answer = Vec::new();
            stream.read_to_end(&mut answer).await.unwrap();
            crate::http::parse_response(&answer).unwrap().0
        };
        assert_eq!(ask(&of(WINDOW_AUDIENCE)).await, 200);
        for other in [AUDIENCE, SEARCH_AUDIENCE, "shows"] {
            assert_eq!(ask(&of(other)).await, 401, "{other}");
        }
        for path in ["/archive/search?q=x", "/archive/read?id=1"] {
            assert_eq!(
                get_path(port, path, &of(WINDOW_AUDIENCE)).await.0,
                401,
                "{path}"
            );
        }
    }
}
