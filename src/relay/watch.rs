//! New mail at once: what changes at a mail server is listed here within moments, not at the archive's next
//! whole pass (`archive.rs`, every quarter of an hour, which goes on as it did).
//!
//! Two connections for each account. On one the server says that the inbox changed (IDLE), and it is looked at.
//! On the other every folder is asked for its numbers (STATUS) each [`EVERY`], and one whose numbers are others
//! is looked at: a letter ix sent and put in Sent, one moved on the phone, a star in Gmail.
//!
//! A look here asks for what is new behind the highest number known, and for the whole list of numbers only
//! when the count doesn't come out: something has left the folder then. It never asks for more than the day's
//! downloads allow (`archive.rs`), of which what it hears is counted too.
//!
//! It only looks. Each look has the account's turn, so none falls into the middle of a change (`wishes.rs`).

use std::collections::HashMap;
use std::sync::Arc;
use std::sync::atomic::{AtomicI64, Ordering};
use std::time::Duration;

use anyhow::Result;
use tokio::sync::Notify;

use super::archive::{self, Pass};
use super::vault::{Vault, fact, state};
use crate::account::Protocol;
use crate::imap::{self, Numbers};
use crate::logfile::{self, Class};
use crate::secrets::Credentials;
use crate::worker::{self, Endpoints};

/// How often each folder's numbers are asked for.
const EVERY: Duration = Duration::from_secs(30);
/// IDLE is renewed so often: a line that is gone without a word is found out by it.
const IDLE_FOR: Duration = Duration::from_secs(5 * 60);
const WAIT: Duration = Duration::from_secs(5);
const WAIT_MOST: Duration = Duration::from_secs(60);
/// About what a server says of one folder's numbers, for the day's count.
const NUMBERS_BYTES: usize = 200;

/// So long without one of its connections, and the account isn't watched: the house's alert says so.
const MISSED_FOR: i64 = 60 * 60;

/// When each of an account's two connections last did what it is for (Unix seconds): the inbox's, and the folders'.
/// It is kept in the store, so that every copy of the session can say it, and one that begins doesn't make it new.
pub struct Stands {
    number: usize,
    held: [AtomicI64; 2],
}

fn now() -> i64 {
    chrono::Utc::now().timestamp()
}

fn name(number: usize) -> String {
    format!("account {number} was watched")
}

impl Stands {
    pub fn of(vault: &Vault, number: usize) -> Self {
        let last = (fact(&vault.db(), &name(number)).ok().flatten()).unwrap_or_else(now);
        Self {
            number,
            held: [AtomicI64::new(last), AtomicI64::new(last)],
        }
    }

    fn held(&self, which: usize) {
        self.held[which].store(now(), Ordering::Relaxed);
    }

    fn since(&self) -> i64 {
        (self.held.iter().map(|at| at.load(Ordering::Relaxed)).min()).unwrap_or(0)
    }
}

/// Keeps in the store how the watching stands, from now on.
pub fn tell(vault: Arc<Vault>, all: Vec<Arc<Stands>>) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        loop {
            for one in &all {
                let _ = state(&vault.db(), &name(one.number), one.since());
            }
            tokio::time::sleep(EVERY).await;
        }
    })
}

/// Whether each of these accounts was watched within the hour, by whichever copy.
pub fn all_stand(vault: &Vault, numbers: &[usize]) -> bool {
    let db = vault.db();
    !numbers.is_empty()
        && numbers.iter().all(|number| {
            let last = fact(&db, &name(*number)).ok().flatten();
            last.is_some_and(|at| now() - at < MISSED_FOR)
        })
}

/// Keeps the account's lists as its server has them, from now on. A POP3 account has none.
pub fn keep(
    vault: Arc<Vault>,
    creds: Credentials,
    endpoints: Endpoints,
    stands: Arc<Stands>,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        if creds.account().protocol != Protocol::Imap {
            return;
        }
        let changed = Notify::new();
        let stands = &*stands;
        // Both end with this task.
        tokio::join!(
            async {
                let mut line = Line::of(&creds, stands, 0);
                loop {
                    let ended = inbox(&creds, &endpoints, &changed, &mut line).await;
                    line.ended("watching the inbox", ended).await;
                }
            },
            async {
                let mut line = Line::of(&creds, stands, 1);
                loop {
                    let ended = folders(&vault, &creds, &endpoints, &changed, &mut line).await;
                    line.ended("looking at the folders", ended).await;
                }
            },
        );
    })
}

/// A connection that is made again as it is lost, later each time.
struct Line<'a> {
    link: logfile::Link,
    wait: Duration,
    stands: &'a Stands,
    which: usize,
}

impl<'a> Line<'a> {
    fn of(creds: &Credentials, stands: &'a Stands, which: usize) -> Self {
        Self {
            link: logfile::Link::new(creds.number()),
            wait: WAIT,
            stands,
            which,
        }
    }

    /// It does what it is for.
    fn holds(&mut self) {
        self.link.back();
        self.wait = WAIT;
        self.stands.held(self.which);
    }

    async fn ended(&mut self, what: &'static str, ended: Result<()>) {
        if let Err(e) = ended {
            self.link.failed(what, &e);
        }
        tokio::time::sleep(self.wait).await;
        self.wait = (self.wait * 2).min(WAIT_MOST);
    }
}

/// Wakes `changed` as the server says that the inbox did.
async fn inbox(
    creds: &Credentials,
    endpoints: &Endpoints,
    changed: &Notify,
    line: &mut Line<'_>,
) -> Result<()> {
    let (mut session, caps) = worker::imap_login(creds, &endpoints.incoming).await?;
    if !caps.idle {
        imap::logout(session).await;
        // The folders' numbers tell it, only later.
        loop {
            line.holds();
            tokio::time::sleep(IDLE_FOR).await;
        }
    }
    tokio::time::timeout(imap::TIMEOUT, session.examine("INBOX"))
        .await
        .map_err(|_| Class::Timeout.with("EXAMINE: the server stopped answering"))??;
    line.holds();
    // What came as nobody listened.
    changed.notify_one();
    loop {
        let (back, new) = imap::idle(session, IDLE_FOR).await?;
        session = back;
        line.holds();
        if new {
            changed.notify_one();
        }
    }
}

/// Looks at each folder whose numbers aren't those it was last looked at with.
async fn folders(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
    changed: &Notify,
    line: &mut Line<'_>,
) -> Result<()> {
    let id = creds.account().id();
    let (mut session, caps) = worker::imap_login(creds, &endpoints.incoming).await?;
    let mut last: HashMap<String, Numbers> = HashMap::new();
    let mut inbox_first = true;
    loop {
        let names = vault.watched(&id)?;
        if inbox_first && names.iter().any(|name| name == "INBOX") {
            look(vault, &mut session, caps, creds, "INBOX").await?;
        }
        for name in &names {
            // Numbers from before the look: what comes meanwhile makes them others the next time.
            let numbers = match imap::numbers(&mut session, caps, name).await {
                Ok(numbers) => numbers,
                // It is gone, or can't be opened: the archive's pass says so of the folders.
                Err(e) if e.is::<imap::Said>() => continue,
                Err(e) => return Err(e),
            };
            if last.get(name) == Some(&numbers) {
                continue;
            }
            if vault.listed_so(&id, name, numbers)?
                || look(vault, &mut session, caps, creds, name).await?
            {
                last.insert(name.clone(), numbers);
            }
        }
        line.holds();
        vault.spend(&id, names.len() * NUMBERS_BYTES)?;
        inbox_first = tokio::time::timeout(EVERY, changed.notified())
            .await
            .is_ok();
    }
}

/// One folder looked at; false when its list isn't up to date after it, so that it is looked at again.
async fn look(
    vault: &Vault,
    session: &mut imap::Session,
    caps: imap::Caps,
    creds: &Credentials,
    name: &str,
) -> Result<bool> {
    let turns = vault.turns(&creds.account().id());
    let _turn = turns.turn.lock().await;
    let mut done = Pass::default();
    match archive::folder(vault, session, caps, creds, name, true, &mut done).await {
        Ok(()) => Ok(!done.unlisted && !done.out_of_budget),
        Err(e) if e.is::<imap::Said>() => Ok(false),
        Err(e) => Err(e),
    }
}
