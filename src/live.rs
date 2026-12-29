//! Tests against a real mail server: GreenMail, which speaks IMAP, POP3 and
//! SMTP over TLS with a certificate of its own (trusted here the way an
//! account's `certificate` is). They run where `GREENMAIL_CERT` names that
//! certificate at build time, as in the CI suite's service job, which starts
//! GreenMail on the job's network with its two accounts, alice and bob, and
//! sets `IMAP_HOST`, `IMAPS_PORT` and the rest. Locally:
//!
//! ```sh
//! docker run -d --name tuimail-greenmail -e GREENMAIL_OPTS='-Dgreenmail.setup.test.all
//!   -Dgreenmail.hostname=0.0.0.0 -Dgreenmail.users=alice:secret@example.com,bob:secret@example.com
//!   -Dgreenmail.users.login=email' -p 3465:3465 -p 3993:3993 -p 3995:3995 greenmail/standalone:2.1.3
//! echo | openssl s_client -connect localhost:3993 2>/dev/null | openssl x509 > /tmp/greenmail.pem
//! GREENMAIL_CERT=/tmp/greenmail.pem cargo test live::
//! ```
//!
//! They share alice's and bob's mail, so they take turns (`SERVER`).

use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use tokio::sync::mpsc::{UnboundedReceiver, unbounded_channel};

use crate::account::{Account, Protocol, Security};
use crate::compose::{self, Draft};
use crate::imap::FlagKind;
use crate::secrets::{Credentials, Secret};
use crate::store::{Flags, Known, Role};
use crate::worker::{self, Endpoints, Event, Request, Worker};
use crate::{imap, net};

/// One test at a time: they all read and change alice's and bob's mail.
static SERVER: tokio::sync::Mutex<()> = tokio::sync::Mutex::const_new(());

fn cert() -> PathBuf {
    PathBuf::from(std::env::var("GREENMAIL_CERT").expect("GREENMAIL_CERT: GreenMail's certificate"))
}

/// GreenMail's address: `localhost`, unless it is elsewhere, as on CI's job network.
fn host(name: &str) -> String {
    std::env::var(name).unwrap_or_else(|_| "localhost".into())
}

/// `usual`, unless GreenMail is published elsewhere.
fn port(name: &str, usual: u16) -> u16 {
    std::env::var(name).map_or(usual, |port| port.parse().expect(name))
}

fn imap_port() -> u16 {
    port("IMAPS_PORT", 3993)
}

fn account(user: &str, protocol: Protocol) -> Account {
    Account {
        name: user.into(),
        email: format!("{user}@example.com"),
        display_name: format!("{user} Tester"),
        protocol,
        host: host(if protocol == Protocol::Imap {
            "IMAP_HOST"
        } else {
            "POP3_HOST"
        }),
        port: Some(if protocol == Protocol::Imap {
            imap_port()
        } else {
            port("POP3S_PORT", 3995)
        }),
        security: Security::Tls,
        smtp_host: host("SMTP_HOST"),
        smtp_port: Some(port("SMTPS_PORT", 3465)),
        smtp_security: Security::Tls,
        certificate: Some(cert()),
        ..Account::default()
    }
}

async fn start(account: Account) -> (Worker, UnboundedReceiver<Event>) {
    let tls = net::tls_config(account.certificate.as_deref()).unwrap();
    let endpoints = Endpoints::of(&account, tls);
    let creds = Credentials::new(Arc::new(account), false);
    creds.set(Secret::new("secret")).await;
    let (tx, rx) = unbounded_channel();
    let tx = Mutex::new(tx);
    let sink: worker::Sink = Arc::new(move |e| {
        let _ = tx.lock().unwrap().send(e);
    });
    (worker::spawn(creds, endpoints, sink), rx)
}

/// The next event `pick` takes, skipping others, within 20 s.
async fn next<T>(rx: &mut UnboundedReceiver<Event>, mut pick: impl FnMut(Event) -> Option<T>) -> T {
    tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            let event = rx.recv().await.expect("the worker ended");
            if let Event::Failed { what, error } = &event {
                panic!("{what}: {error}");
            }
            if let Some(found) = pick(event) {
                return found;
            }
        }
    })
    .await
    .expect("no such event in time")
}

async fn send(from: &Worker, to: &str, subject: &str) {
    let draft = Draft {
        to: to.into(),
        subject: subject.into(),
        body: format!("Body of {subject}.\nhttps://example.com/{subject}\n"),
        ..Draft::default()
    };
    let account = from.creds.account().clone();
    let id = compose::new_message_id(&account.email).unwrap();
    let built =
        compose::build(&draft, &account, &id, chrono::Utc::now().timestamp(), false).unwrap();
    worker::send(
        from.creds.clone(),
        from.endpoints.smtp.clone(),
        built.from,
        built.rcpts,
        built.raw,
    )
    .await
    .unwrap();
}

fn unique(what: &str) -> String {
    format!(
        "{what}-{}",
        chrono::Utc::now().timestamp_nanos_opt().unwrap_or(0)
    )
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_imap_sync_read_flag_move_search_and_idle() {
    let _turn = SERVER.lock().await;
    let (alice, _alice_events) = start(account("alice", Protocol::Imap)).await;
    let (bob, mut events) = start(account("bob", Protocol::Imap)).await;

    // A folder to move into, made directly.
    let endpoint = bob.endpoints.incoming.clone();
    let (mut session, _) = imap::connect(
        &endpoint,
        "bob@example.com",
        "secret",
        crate::account::Auth::Password,
    )
    .await
    .unwrap();
    let _ = session.create("Archive").await;
    imap::logout(session).await;

    let subject = unique("hello");
    send(&alice, "bob@example.com", &subject).await;

    bob.tx.send(Request::Folders).unwrap();
    let folders = next(&mut events, |e| match e {
        Event::Folders(f) => Some(f),
        _ => None,
    })
    .await;
    let inbox = folders
        .iter()
        .find(|f| f.role == Some(Role::Inbox))
        .expect("an inbox");
    assert!(inbox.total >= 1);
    assert!(folders.iter().any(|f| f.name == "Archive"));

    bob.tx
        .send(Request::Sync {
            folder: "INBOX".into(),
            known: Known::default(),
            count: 100,
        })
        .unwrap();
    let synced = next(&mut events, |e| match e {
        Event::Synced(s) => Some(s),
        _ => None,
    })
    .await;
    let header = synced
        .new
        .iter()
        .find(|h| h.summary.subject == subject)
        .expect("the message sent")
        .clone();
    assert_eq!(header.summary.from.addr, "alice@example.com");
    assert_eq!(header.summary.from.name, "alice Tester");
    assert!(!header.flags.seen);
    assert!(synced.uidvalidity > 0 && synced.high >= header.uid);

    bob.tx
        .send(Request::Body {
            uidvalidity: synced.uidvalidity,
            folder: "INBOX".into(),
            uid: header.uid,
        })
        .unwrap();
    let raw = next(&mut events, |e| match e {
        Event::Body { uid, result, .. } if uid == header.uid => Some(result),
        _ => None,
    })
    .await
    .unwrap()
    .expect("the message is there");
    let parsed = crate::mail::parse(&raw).unwrap();
    assert!(
        parsed
            .text
            .unwrap()
            .contains(&format!("Body of {subject}."))
    );

    // Flags set, then seen by the next sync.
    bob.tx
        .send(Request::Flag {
            uidvalidity: synced.uidvalidity,
            folder: "INBOX".into(),
            uids: vec![header.uid],
            flag: FlagKind::Flagged,
            on: true,
        })
        .unwrap();
    bob.tx
        .send(Request::Sync {
            folder: "INBOX".into(),
            known: Known {
                uidvalidity: synced.uidvalidity,
                low: synced.low,
                high: synced.high,
            },
            count: 100,
        })
        .unwrap();
    let again = next(&mut events, |e| match e {
        Event::Synced(s) => Some(s),
        _ => None,
    })
    .await;
    let flags = &again
        .flags
        .iter()
        .find(|(u, _)| *u == header.uid)
        .unwrap()
        .1;
    assert!(flags.flagged && !flags.seen, "PEEK didn't mark it read");

    // Tags go on as keywords (one spelled in UTF-7), are read back as
    // tags, are found by `tag:`, and come off.
    let sync = |bob: &Worker| {
        bob.tx
            .send(Request::Sync {
                folder: "INBOX".into(),
                known: Known {
                    uidvalidity: synced.uidvalidity,
                    low: synced.low,
                    high: synced.high,
                },
                count: 100,
            })
            .unwrap();
    };
    let tag = |bob: &Worker, tag: &str, on: bool| {
        bob.tx
            .send(Request::Tag {
                uidvalidity: synced.uidvalidity,
                folder: "INBOX".into(),
                uids: vec![header.uid],
                tag: tag.into(),
                on,
            })
            .unwrap();
    };
    tag(&bob, "work", true);
    tag(&bob, "công_việc", true);
    sync(&bob);
    let tagged = next(&mut events, |e| match e {
        Event::Synced(s) => Some(s),
        Event::Failed { error, .. } => panic!("{error}"),
        _ => None,
    })
    .await;
    let tags = |s: &worker::Synced| {
        s.flags
            .iter()
            .find(|(u, _)| *u == header.uid)
            .unwrap()
            .1
            .tags
            .clone()
    };
    assert_eq!(tags(&tagged), ["công_việc", "work"]);
    bob.tx
        .send(Request::Search {
            folder: "INBOX".into(),
            query: "tag:work".into(),
        })
        .unwrap();
    let found = next(&mut events, |e| match e {
        Event::Searched { headers, .. } => Some(headers),
        _ => None,
    })
    .await;
    assert_eq!(
        found.iter().map(|h| h.uid).collect::<Vec<_>>(),
        [header.uid]
    );
    tag(&bob, "work", false);
    sync(&bob);
    let untagged = next(&mut events, |e| match e {
        Event::Synced(s) => Some(s),
        _ => None,
    })
    .await;
    assert_eq!(tags(&untagged), ["công_việc"]);

    bob.tx
        .send(Request::Search {
            folder: "INBOX".into(),
            query: subject.clone(),
        })
        .unwrap();
    let found = next(&mut events, |e| match e {
        Event::Searched { headers, .. } => Some(headers),
        _ => None,
    })
    .await;
    assert_eq!(found.len(), 1);

    // New mail shows through IDLE without asking.
    let pushed = unique("pushed");
    send(&alice, "bob@example.com", &pushed).await;
    next(&mut events, |e| match e {
        Event::Changed { folder } if folder == "INBOX" => Some(()),
        _ => None,
    })
    .await;

    bob.tx
        .send(Request::Move {
            uidvalidity: synced.uidvalidity,
            folder: "INBOX".into(),
            uids: vec![header.uid],
            to: "Archive".into(),
        })
        .unwrap();
    // Where it went: from Archive's UIDNEXT before the move on.
    let (to_uidvalidity, floor) = next(&mut events, |e| match e {
        Event::Moved {
            to_uidvalidity,
            floor,
            ..
        } => Some((to_uidvalidity, floor)),
        _ => None,
    })
    .await;
    assert!(to_uidvalidity != 0 && floor != 0);
    next(&mut events, |e| match e {
        Event::Done { folder } if folder == "Archive" => Some(()),
        _ => None,
    })
    .await;
    // Undone: found there by its Message-ID and size (one that isn't there
    // is said to be missing), moved back; a second time, nothing's there.
    let moved = vec![
        (header.summary.message_id.clone(), header.size),
        ("nowhere@example.com".into(), 0),
    ];
    assert!(!moved[0].0.is_empty());
    for expected in [1, 0] {
        bob.tx
            .send(Request::MoveBack {
                folder: "Archive".into(),
                uidvalidity: to_uidvalidity,
                floor,
                moved: moved.clone(),
                to: "INBOX".into(),
            })
            .unwrap();
        let back = next(&mut events, |e| match e {
            Event::MovedBack { moved, asked, .. } => Some((moved.len(), asked)),
            Event::Failed { error, .. } => panic!("{error}"),
            _ => None,
        })
        .await;
        assert_eq!(back, (expected, 2));
    }
    // To Archive again, under its new UID in INBOX.
    bob.tx
        .send(Request::Search {
            folder: "INBOX".into(),
            query: subject.clone(),
        })
        .unwrap();
    let back = next(&mut events, |e| match e {
        Event::Searched { headers, .. } => Some(headers),
        _ => None,
    })
    .await;
    assert_eq!(back.len(), 1);
    bob.tx
        .send(Request::Move {
            uidvalidity: synced.uidvalidity,
            folder: "INBOX".into(),
            uids: vec![back[0].uid],
            to: "Archive".into(),
        })
        .unwrap();
    next(&mut events, |e| match e {
        Event::Done { folder } if folder == "Archive" => Some(()),
        _ => None,
    })
    .await;
    bob.tx
        .send(Request::Append {
            folder: "Archive".into(),
            raw: raw.clone(),
            flags: Flags {
                seen: true,
                ..Flags::default()
            },
            id: 7,
            retry: false,
        })
        .unwrap();
    next(&mut events, |e| match e {
        Event::Appended {
            folder,
            id: 7,
            error: None,
        } if folder == "Archive" => Some(()),
        _ => None,
    })
    .await;
    // A folder that isn't there is made for the message.
    bob.tx
        .send(Request::Append {
            folder: "Made by tuimail".into(),
            raw: raw.clone(),
            flags: Flags::default(),
            id: 8,
            retry: false,
        })
        .unwrap();
    let error = next(&mut events, |e| match e {
        Event::Appended { id: 8, error, .. } => Some(error),
        _ => None,
    })
    .await;
    assert_eq!(error, None, "the folder was made");
    bob.tx
        .send(Request::Sync {
            folder: "Archive".into(),
            known: Known::default(),
            count: 100,
        })
        .unwrap();
    let archive = next(&mut events, |e| match e {
        Event::Synced(s) if s.folder == "Archive" => Some(s),
        _ => None,
    })
    .await;
    let copies: Vec<_> = archive
        .new
        .iter()
        .filter(|h| h.summary.subject == subject)
        .collect();
    assert_eq!(copies.len(), 2, "moved, and appended");
    assert!(copies.iter().any(|h| h.flags.seen));
    bob.tx
        .send(Request::Delete {
            uidvalidity: archive.uidvalidity,
            folder: "Archive".into(),
            uids: copies.iter().map(|h| h.uid).collect(),
        })
        .unwrap();
    bob.tx
        .send(Request::Sync {
            folder: "Archive".into(),
            known: Known {
                uidvalidity: archive.uidvalidity,
                low: archive.low,
                high: archive.high,
            },
            count: 100,
        })
        .unwrap();
    let after = next(&mut events, |e| match e {
        Event::Synced(s) if s.folder == "Archive" => Some(s),
        _ => None,
    })
    .await;
    assert!(
        copies
            .iter()
            .all(|c| after.flags.iter().all(|(u, _)| *u != c.uid)),
        "deleted for good"
    );
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_pop3_downloads_new_mail_once_and_deletes_when_asked() {
    let _turn = SERVER.lock().await;
    let (bob, _) = start(account("bob", Protocol::Imap)).await;
    let (alice, mut events) = start(account("alice", Protocol::Pop3)).await;
    let subject = unique("pop");
    send(&bob, "alice@example.com", &subject).await;

    alice
        .tx
        .send(Request::Pop {
            seen: Default::default(),
            remove: Vec::new(),
            count: 500,
            first_check: true,
        })
        .unwrap();
    let popped = next(&mut events, |e| match e {
        Event::Popped(p) => Some(p),
        _ => None,
    })
    .await;
    let (id, raw) = popped
        .new
        .iter()
        .find(|(_, raw)| crate::mail::summarize(raw).subject == subject)
        .expect("the new message")
        .clone();
    assert!(raw.len() > 100);

    let seen: std::collections::HashSet<String> = popped
        .new
        .iter()
        .map(|(i, _)| i.clone())
        .chain(popped.skipped.iter().cloned())
        .collect();
    alice
        .tx
        .send(Request::Pop {
            seen: seen.clone(),
            remove: vec![id.clone()],
            count: 500,
            first_check: false,
        })
        .unwrap();
    let second = next(&mut events, |e| match e {
        Event::Popped(p) => Some(p),
        _ => None,
    })
    .await;
    assert!(second.new.is_empty(), "nothing downloaded twice");
    assert_eq!(second.deleted, std::slice::from_ref(&id));

    alice
        .tx
        .send(Request::Pop {
            seen,
            remove: Vec::new(),
            count: 500,
            first_check: false,
        })
        .unwrap();
    let third = next(&mut events, |e| match e {
        Event::Popped(p) => Some(p),
        _ => None,
    })
    .await;
    assert!(!third.on_server.contains(&id), "gone from the server");
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_a_wrong_password_asks_again() {
    let _turn = SERVER.lock().await;
    let (bob, mut events) = start(account("bob", Protocol::Imap)).await;
    bob.creds.set(Secret::new("wrong")).await;
    bob.tx.send(Request::Folders).unwrap();
    let state = tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            if let Some(Event::State(s @ worker::State::NeedPassword { .. })) = events.recv().await
            {
                return s;
            }
        }
    })
    .await
    .unwrap();
    assert_eq!(state, worker::State::NeedPassword { refused: true });
}

/// A TCP proxy on this machine to GreenMail's IMAP port that can be cut
/// (every connection closed, new ones refused) and restored.
struct Proxy {
    port: u16,
    up: Arc<std::sync::atomic::AtomicBool>,
    connections: Arc<Mutex<Vec<tokio::task::JoinHandle<()>>>>,
}

impl Proxy {
    async fn start(to: (String, u16)) -> Self {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let up = Arc::new(std::sync::atomic::AtomicBool::new(true));
        let connections: Arc<Mutex<Vec<tokio::task::JoinHandle<()>>>> = Arc::default();
        let (flag, list) = (up.clone(), connections.clone());
        tokio::spawn(async move {
            loop {
                let Ok((mut inbound, _)) = listener.accept().await else {
                    return;
                };
                if !flag.load(std::sync::atomic::Ordering::SeqCst) {
                    continue;
                }
                let to = to.clone();
                let task = tokio::spawn(async move {
                    if let Ok(mut outbound) = tokio::net::TcpStream::connect(to).await {
                        let _ = tokio::io::copy_bidirectional(&mut inbound, &mut outbound).await;
                    }
                });
                list.lock().unwrap().push(task);
            }
        });
        Self {
            port,
            up,
            connections,
        }
    }

    fn cut(&self) {
        self.up.store(false, std::sync::atomic::Ordering::SeqCst);
        for task in self.connections.lock().unwrap().drain(..) {
            task.abort();
        }
    }

    fn restore(&self) {
        self.up.store(true, std::sync::atomic::Ordering::SeqCst);
    }
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_a_change_made_offline_reaches_the_server_once_back() {
    let _turn = SERVER.lock().await;
    let (alice, _alice_events) = start(account("alice", Protocol::Imap)).await;
    let proxy = Proxy::start((host("IMAP_HOST"), imap_port())).await;
    let mut through = account("bob", Protocol::Imap);
    through.host = "127.0.0.1".into();
    through.port = Some(proxy.port);
    let (bob, mut events) = start(through).await;
    let subject = unique("offline");
    send(&alice, "bob@example.com", &subject).await;
    bob.tx
        .send(Request::Sync {
            folder: "INBOX".into(),
            known: Known::default(),
            count: 500,
        })
        .unwrap();
    let synced = next(&mut events, |e| match e {
        Event::Synced(s) => Some(s),
        _ => None,
    })
    .await;
    let uid = synced
        .new
        .iter()
        .find(|h| h.summary.subject == subject)
        .unwrap()
        .uid;

    proxy.cut();
    bob.tx
        .send(Request::Flag {
            uidvalidity: synced.uidvalidity,
            folder: "INBOX".into(),
            uids: vec![uid],
            flag: FlagKind::Flagged,
            on: true,
        })
        .unwrap();
    // The connection is found gone; the change is held, not dropped.
    tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            match events.recv().await {
                Some(Event::State(worker::State::Offline(_))) => return,
                Some(Event::Failed { what, error }) => panic!("{what}: {error}"),
                _ => {}
            }
        }
    })
    .await
    .expect("offline");

    proxy.restore();
    tokio::time::sleep(Duration::from_secs(32)).await;
    bob.tx
        .send(Request::Sync {
            folder: "INBOX".into(),
            known: Known {
                uidvalidity: synced.uidvalidity,
                low: synced.low,
                high: synced.high,
            },
            count: 500,
        })
        .unwrap();
    let again = tokio::time::timeout(Duration::from_secs(30), async {
        loop {
            if let Some(Event::Synced(s)) = events.recv().await {
                return s;
            }
        }
    })
    .await
    .expect("a check once back");
    let flags = &again.flags.iter().find(|(u, _)| *u == uid).unwrap().1;
    assert!(flags.flagged, "the change made offline reached the server");
}

/// The session (`tuimail session`) on this computer, serving alice and bob with what they sign
/// in with kept in its encrypted store in `dir`, and tokens checked against the test key.
async fn session_at(dir: &std::path::Path) -> crate::relay::client::Address {
    use crate::relay::{session, token, vault};
    let key = vault::Key::from_hex(&"ab".repeat(32)).unwrap();
    let vault = Arc::new(vault::Vault::open(&dir.join(vault::FILE), &key).unwrap());
    let (checker, _) = token::tests::checker("k1");
    let accounts = vec![
        account("alice", Protocol::Imap),
        account("bob", Protocol::Imap),
    ];
    let shared = Arc::new(
        session::Shared::new(accounts, Some(vault), checker)
            .await
            .unwrap(),
    );
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    tokio::spawn(session::serve(listener, shared));
    crate::relay::client::Address::parse(&format!("http://127.0.0.1:{port}")).unwrap()
}

async fn relay_connect(
    address: &crate::relay::client::Address,
) -> crate::relay::client::Connection {
    let tokens: crate::relay::client::TokenSource =
        Arc::new(|| Box::pin(async { Ok(crate::relay::token::tests::good(300)) }));
    crate::relay::client::connect(address, net::tls_config(None).unwrap(), tokens)
        .await
        .unwrap()
}

/// The next event for `account` that `pick` takes, within 20 s; a failure fails the test.
async fn relayed<T>(
    connection: &mut crate::relay::client::Connection,
    mut pick: impl FnMut(&str, Event) -> Option<T>,
) -> T {
    use crate::relay::FromSession;
    tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            match connection
                .rx
                .recv()
                .await
                .expect("the session ended the connection")
            {
                FromSession::Event {
                    event: Event::Failed { what, error },
                    ..
                } => panic!("{what}: {error}"),
                FromSession::Event { account, event } => {
                    if let Some(found) = pick(&account, event) {
                        return found;
                    }
                }
                FromSession::Sent {
                    error: Some(error), ..
                } => panic!("sending: {error}"),
                _ => {}
            }
        }
    })
    .await
    .expect("no such event in time")
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_relay_sends_checks_and_keeps_the_sign_in_across_restarts() {
    use crate::relay::{FromSession, ToSession};
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-session-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let alice = account("alice", Protocol::Imap);
    let bob = account("bob", Protocol::Imap);
    let (alice_id, bob_id) = (alice.id(), bob.id());

    // A PC gives the session alice's and bob's passwords, as typed there.
    let address = session_at(&dir).await;
    let mut pc = relay_connect(&address).await;
    match pc.rx.recv().await.unwrap() {
        FromSession::Accounts(ids) => assert_eq!(ids, vec![alice_id.clone(), bob_id.clone()]),
        other => panic!("{other:?}"),
    }
    for id in [&alice_id, &bob_id] {
        pc.tx
            .send(ToSession::Open {
                account: id.clone(),
            })
            .unwrap();
        pc.tx
            .send(ToSession::Credential {
                account: id.clone(),
                secret: Secret::new("secret"),
            })
            .unwrap();
    }

    // alice sends to bob through the session.
    let subject = unique("relayed");
    let draft = Draft {
        to: "bob@example.com".into(),
        subject: subject.clone(),
        body: "Through the session.\n".into(),
        ..Draft::default()
    };
    let id = compose::new_message_id(&alice.email).unwrap();
    let built = compose::build(&draft, &alice, &id, chrono::Utc::now().timestamp(), false).unwrap();
    pc.tx
        .send(ToSession::Send {
            account: alice_id.clone(),
            id: 7,
            from: built.from,
            to: built.rcpts,
            raw: built.raw,
        })
        .unwrap();
    tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            let message = pc.rx.recv().await;
            if let FromSession::Sent { id: 7, error, .. } =
                message.expect("the session ended the connection")
            {
                assert_eq!(error, None);
                return;
            }
        }
    })
    .await
    .expect("sent in time");

    // bob's check through the session finds it.
    let found = async |pc: &mut crate::relay::client::Connection| {
        for _ in 0..20 {
            pc.tx
                .send(ToSession::Request {
                    account: bob_id.clone(),
                    request: Request::Sync {
                        folder: "INBOX".into(),
                        known: Known::default(),
                        count: 500,
                    },
                })
                .unwrap();
            let synced = relayed(pc, |account, event| match event {
                Event::Synced(s) if account == bob_id => Some(s),
                _ => None,
            })
            .await;
            if synced.new.iter().any(|h| h.summary.subject == subject) {
                return true;
            }
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
        false
    };
    assert!(found(&mut pc).await, "bob's inbox has what alice sent");
    drop(pc);

    // A new session on the same store needs nobody to give it the passwords again.
    let address = session_at(&dir).await;
    let mut pc = relay_connect(&address).await;
    pc.tx
        .send(ToSession::Open {
            account: bob_id.clone(),
        })
        .unwrap();
    assert!(
        found(&mut pc).await,
        "the restarted session signs in by itself"
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_the_archive_keeps_mail_after_it_leaves_the_server() {
    use crate::relay::{archive, vault};
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-archive-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let key = vault::Key::from_hex(&"12".repeat(32)).unwrap();
    let vault = vault::Vault::open(&dir.join(vault::FILE), &key).unwrap();

    // bob writes to alice, with a word nothing else has.
    let word = unique("pelican").replace('-', "");
    let (bob, _bob_events) = start(account("bob", Protocol::Imap)).await;
    send(&bob, "alice@example.com", &word).await;

    let alice = account("alice", Protocol::Imap);
    let tls = net::tls_config(alice.certificate.as_deref()).unwrap();
    let endpoints = Endpoints::of(&alice, tls);
    let creds = Credentials::new(Arc::new(alice), false);
    creds.set(Secret::new("secret")).await;

    // Archived, and found by a word of its text.
    let found = tokio::time::timeout(Duration::from_secs(20), async {
        loop {
            archive::pass(&vault, &creds, &endpoints).await.unwrap();
            let found = vault.search_archive(&word, 10).unwrap();
            if !found.is_empty() {
                return found;
            }
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
    })
    .await
    .expect("archived in time");
    assert_eq!(found.len(), 1);
    assert!(
        found[0]
            .places
            .iter()
            .any(|(_, f, here)| f == "INBOX" && *here)
    );
    let raw = vault.archived(found[0].id).unwrap().unwrap();
    assert!(String::from_utf8_lossy(&raw).contains(&word));

    // A second pass downloads nothing again.
    let again = archive::pass(&vault, &creds, &endpoints).await.unwrap();
    assert_eq!(again.kept, 0);

    // Deleted on the server: the archive still has it, and says it left the inbox.
    let (mut session, caps) = worker::imap_login(&creds, &endpoints.incoming)
        .await
        .unwrap();
    imap::select(&mut session, "INBOX").await.unwrap();
    let uids = imap::search(&mut session, &format!("BODY \"{word}\""))
        .await
        .unwrap();
    assert!(!uids.is_empty());
    imap::delete(&mut session, caps, &uids).await.unwrap();
    imap::logout(session).await;
    let after = archive::pass(&vault, &creds, &endpoints).await.unwrap();
    assert!(after.gone >= 1, "{after:?}");
    let found = vault.search_archive(&word, 10).unwrap();
    assert_eq!(found.len(), 1);
    assert!(
        found[0]
            .places
            .iter()
            .all(|(_, f, here)| f != "INBOX" || !*here)
    );
    let _ = std::fs::remove_dir_all(&dir);
}

/// The lists the archive's passes keep: what is there, read and starred, and what changed since.
#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_the_lists_follow_the_server() {
    use crate::relay::{archive, calls, lists, vault};
    use serde_json::{Value, json};
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-lists-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let key = vault::Key::from_hex(&"12".repeat(32)).unwrap();
    let path = dir.join(vault::FILE);
    let vault = Arc::new(vault::Vault::open(&path, &key).unwrap());
    let describing = tokio::spawn(lists::describe(vault.clone()));
    let reader = calls::Reader::new(vec![vault::Vault::read_alone(&path, &key).unwrap()]);
    let alice = account("alice", Protocol::Imap);
    let id = alice.id();
    let tls = net::tls_config(alice.certificate.as_deref()).unwrap();
    let endpoints = Endpoints::of(&alice, tls);
    let creds = Credentials::new(Arc::new(alice), false);
    creds.set(Secret::new("secret")).await;
    let ask = |name: &str, body: Value| match reader.answer(name, body.to_string().as_bytes()) {
        Ok(answer) => answer,
        Err(_) => panic!("{name} wasn't answered"),
    };
    let (mut session, caps) = worker::imap_login(&creds, &endpoints.incoming)
        .await
        .unwrap();
    let words = [unique("heron"), unique("plover"), unique("curlew")];
    for word in &words {
        let raw = format!(
            "From: Bob <bob@example.com>\r\nTo: alice@example.com\r\nSubject: {word}\r\nMessage-ID: <{word}@example.com>\r\nDate: Thu, 19 Nov 2026 10:00:00 +0000\r\n\r\nAbout {word}.\r\n"
        );
        imap::append(&mut session, "INBOX", raw.as_bytes(), Default::default())
            .await
            .unwrap();
    }
    archive::pass(&vault, &creds, &endpoints).await.unwrap();
    tokio::time::sleep(Duration::from_secs(12)).await;
    let one = |word: &str| {
        let got = ask(
            "header",
            json!({"account": id, "folder": "INBOX", "message_id": format!("{word}@example.com")}),
        );
        got["message"].clone()
    };
    for word in &words {
        let m = one(word);
        assert_eq!(
            (&m["seen"], &m["flagged"], &m["from_addr"]),
            (&json!(false), &json!(false), &json!("bob@example.com"))
        );
        assert_eq!(m["subject"], json!(word));
    }
    // One is starred, one deleted; the third stays as it was.
    imap::select(&mut session, "INBOX").await.unwrap();
    let uid = |word: &str| u32::try_from(one(word)["uid"].as_u64().unwrap()).unwrap();
    let (starred, gone) = (uid(&words[0]), uid(&words[1]));
    imap::set_flag(&mut session, &[starred], imap::FlagKind::Flagged, true)
        .await
        .unwrap();
    imap::delete(&mut session, caps, &[gone]).await.unwrap();
    archive::pass(&vault, &creds, &endpoints).await.unwrap();
    assert_eq!(one(&words[0])["flagged"], json!(true));
    assert_eq!(one(&words[1]), Value::Null);
    assert_eq!(one(&words[2])["flagged"], json!(false));
    let count = ask("count", json!({"account": id, "folder": "INBOX"}));
    let (mut found, mut after) = (0, String::new());
    loop {
        let page = ask(
            "find",
            json!({"account": id, "in_folder": true, "folder": "INBOX", "most": 2, "after": after}),
        );
        found += page["messages"].as_array().unwrap().len();
        after = page["next"].as_str().unwrap().to_string();
        if after.is_empty() {
            break;
        }
    }
    assert_eq!(json!(found), count["total"]);
    let starred_only = ask(
        "find",
        json!({"account": id, "most": 50, "starred_only": true, "words": [words[0]]}),
    );
    assert_eq!(starred_only["messages"].as_array().unwrap().len(), 1);
    // The one that was deleted is in the archive still, whole.
    let kept = ask("search-archive", json!({"words": words[1], "most": 5}));
    let m = &kept["messages"][0];
    let folder = calls::ARCHIVE;
    let key = format!(
        "{}:{id}{}:{folder}{:010}",
        id.len(),
        folder.len(),
        m["uid"].as_u64().unwrap()
    );
    assert_eq!(
        ask("body-read", json!({ "key": key }))["found"],
        json!(true)
    );
    describing.abort();
    imap::logout(session).await;
    let _ = std::fs::remove_dir_all(&dir);
}

/// Letters moved to Trash and back by the window's changing calls (`relay/wishes.rs`), with the program ended
/// or the line cut at ever another moment: each letter is always in one place, each move is made once, and
/// each is undone.
#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_a_move_that_is_cut_off_loses_nothing_and_is_undone() {
    use crate::relay::{archive, calls, vault, wishes};
    use serde_json::{Value, json};
    const LETTERS: u64 = 20;
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-wishes-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let key = vault::Key::from_hex(&"12".repeat(32)).unwrap();
    let path = dir.join(vault::FILE);
    let vault = vault::Vault::open(&path, &key).unwrap();
    let reader = calls::Reader::new(vec![vault::Vault::read_alone(&path, &key).unwrap()]);
    let direct = account("bob", Protocol::Imap);
    let tls = || net::tls_config(direct.certificate.as_deref()).unwrap();
    let straight = Endpoints::of(&direct, tls());
    let proxy = Proxy::start((host("IMAP_HOST"), imap_port())).await;
    let mut through = direct.clone();
    through.host = "127.0.0.1".into();
    through.port = Some(proxy.port);
    let cut_off = Endpoints::of(&through, tls());
    let creds = Credentials::new(Arc::new(direct.clone()), false);
    creds.set(Secret::new("secret")).await;
    let id = direct.id();
    let read = |name: &str, body: Value| match reader.answer(name, body.to_string().as_bytes()) {
        Ok(answer) => answer,
        Err(_) => panic!("{name} wasn't answered"),
    };
    let ask = |name: &str, once: String, mut body: Value| {
        body["once"] = json!(once);
        let body = body.to_string();
        let first = wishes::change(&vault, name, body.as_bytes())
            .ok()
            .expect(name);
        // Asked again, as a window that heard no answer does.
        let again = wishes::change(&vault, name, body.as_bytes())
            .ok()
            .expect(name);
        assert_eq!(first, again);
        first
    };
    let (mut session, caps) = worker::imap_login(&creds, &straight.incoming)
        .await
        .unwrap();
    assert!(caps.move_);
    let _ = imap::create(&mut session, "Trash").await;
    let run = unique("heron");
    for i in 0..LETTERS {
        let raw = format!(
            "From: Bob <bob@example.com>\r\nTo: bob@example.com\r\nSubject: {run} {i}\r\nMessage-ID: <{run}.{i}@example.com>\r\nDate: Thu, 19 Nov 2026 10:00:00 +0000\r\n\r\nLetter {i}.\r\n"
        );
        imap::append(&mut session, "INBOX", raw.as_bytes(), Default::default())
            .await
            .unwrap();
    }
    archive::pass(&vault, &creds, &straight).await.unwrap();
    // How many copies of each letter a folder has.
    let copies = async |session: &mut imap::Session, folder: &str| {
        imap::select(session, folder).await.unwrap();
        let uids = imap::search(session, "ALL").await.unwrap();
        let mut found = vec![0u32; LETTERS as usize];
        for h in imap::headers(session, &uids).await.unwrap() {
            let of = h.summary.message_id.strip_prefix(&format!("{run}."));
            if let Some(i) = of.and_then(|rest| rest.split('@').next()?.parse::<usize>().ok()) {
                found[i] += 1;
            }
        }
        found
    };
    // Ends the making of what is asked after `ms`, by ending the program or by cutting the line.
    let broken = async |ms: u64| {
        let after = Duration::from_millis(ms);
        if ms.is_multiple_of(2) {
            let _ = tokio::time::timeout(after, wishes::make_all(&vault, &creds, &cut_off)).await;
        } else {
            let cut = async {
                tokio::time::sleep(after).await;
                proxy.cut();
            };
            let _ = tokio::join!(wishes::make_all(&vault, &creds, &cut_off), cut);
            proxy.restore();
        }
    };
    let trash = read("folders", json!({"account": id}))["folders"]
        .as_array()
        .unwrap()
        .iter()
        .find(|f| f["name"] == json!("Trash"))
        .unwrap()
        .clone();
    let mut begun = 0;
    for i in 0..LETTERS {
        let m = read(
            "header",
            json!({"account": id, "folder": "INBOX", "message_id": format!("{run}.{i}@example.com")}),
        )["message"]
            .clone();
        let inbox = read(
            "folders",
            json!({"account": id, "one": true, "folder": "INBOX"}),
        )["folders"][0]["uidvalidity"]
            .clone();
        let kept = json!({"change": {"at": chrono::Utc::now().timestamp(), "who": "", "kind": "move", "messages": [{
            "account": id, "folder": "INBOX", "uidvalidity": inbox, "uid": m["uid"],
            "message_id": m["message_id"], "size": m["size"], "moved_to": "Trash"}]}});
        ask(
            "ask",
            format!("{run}-ask-{i}"),
            json!({"asked": {"account": id, "kind": "move", "folder": "INBOX", "uidvalidity": inbox,
                "uids": [m["uid"]], "to": "Trash"}}),
        );
        // The change is kept before the move is made, or after it.
        if i % 2 == 0 {
            ask("add-change", format!("{run}-change-{i}"), kept.clone());
        }
        broken(20 + 9 * i).await;
        let (here, there) = (
            copies(&mut session, "INBOX").await,
            copies(&mut session, "Trash").await,
        );
        // INBOX was read first: one the server moves meanwhile is seen in both, and never in none.
        assert!(
            here.iter().zip(&there).all(|(a, b)| a + b >= 1),
            "a letter is gone"
        );
        let open = read("asks", json!({"account": id}));
        begun += open["asked"]
            .as_array()
            .unwrap()
            .iter()
            .filter(|w| w["state"] == json!("begun"))
            .count();
        wishes::make_all(&vault, &creds, &straight).await.unwrap();
        if i % 2 == 1 {
            ask("add-change", format!("{run}-change-{i}"), kept);
        }
    }
    println!("{begun} were cut off once the server was being asked");
    assert_eq!(
        copies(&mut session, "Trash").await,
        vec![1; LETTERS as usize]
    );
    assert_eq!(read("asks", json!({"account": id}))["asked"], json!([]));
    // Each undone, cut off again.
    let changes = read("changes", json!({"most": 100}))["changes"].clone();
    assert_eq!(changes.as_array().unwrap().len(), LETTERS as usize);
    for (i, change) in changes.as_array().unwrap().iter().enumerate() {
        let m = &change["messages"][0];
        assert_eq!(m["moved_uidvalidity"], trash["uidvalidity"]);
        ask(
            "edit-changes",
            format!("{run}-undone-{i}"),
            json!({"edit": "undone", "id": change["id"]}),
        );
        ask(
            "ask",
            format!("{run}-back-{i}"),
            json!({"asked": {"account": id, "kind": "move back", "folder": "Trash", "to": "INBOX",
                "uidvalidity": m["moved_uidvalidity"], "floor": m["moved_floor"],
                "moved": [{"message_id": m["message_id"], "size": m["size"]}]}}),
        );
        broken(20 + 9 * i as u64).await;
        wishes::make_all(&vault, &creds, &straight).await.unwrap();
    }
    assert_eq!(
        copies(&mut session, "INBOX").await,
        vec![1; LETTERS as usize]
    );
    assert_eq!(
        copies(&mut session, "Trash").await,
        vec![0; LETTERS as usize]
    );
    let left = read("asks", json!({"account": id}))["asked"].clone();
    assert_eq!(left, json!([]));
    // And the lists say so, without another pass.
    for i in 0..LETTERS {
        let id_of = format!("{run}.{i}@example.com");
        let asked = |folder: &str| {
            read(
                "header",
                json!({"account": id, "folder": folder, "message_id": id_of}),
            )["found"]
                .clone()
        };
        assert_eq!(
            (asked("INBOX"), asked("Trash")),
            (json!(true), json!(false))
        );
    }
    imap::logout(session).await;
    let _ = std::fs::remove_dir_all(&dir);
}

/// A letter being written, its line or the program cut at every step: its newest text is always in Drafts or
/// still to be put there, at the end there is one draft, and one he changed elsewhere is left alone.
#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_a_draft_is_one_message_however_often_it_is_cut_off() {
    use crate::relay::{archive, vault, wishes};
    use base64::Engine;
    use serde_json::json;
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-drafts-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let key = vault::Key::from_hex(&"78".repeat(32)).unwrap();
    let vault = vault::Vault::open(&dir.join(vault::FILE), &key).unwrap();
    let direct = account("bob", Protocol::Imap);
    let tls = || net::tls_config(direct.certificate.as_deref()).unwrap();
    let straight = Endpoints::of(&direct, tls());
    let proxy = Proxy::start((host("IMAP_HOST"), imap_port())).await;
    let mut through = direct.clone();
    through.host = "127.0.0.1".into();
    through.port = Some(proxy.port);
    let cut_off = Endpoints::of(&through, tls());
    let creds = Credentials::new(Arc::new(direct.clone()), false);
    creds.set(Secret::new("secret")).await;
    let (mut session, _) = worker::imap_login(&creds, &straight.incoming)
        .await
        .unwrap();
    for folder in ["Trash", "Drafts"] {
        let _ = imap::create(&mut session, folder).await;
    }
    archive::pass(&vault, &creds, &straight).await.unwrap();
    let run = unique("otter");
    let letter = |v: u64| {
        format!(
            "From: Bob <bob@example.com>\r\nTo: ann@example.com\r\nSubject: {run}\r\nMessage-ID: <{run}.{v}@example.com>\r\nDate: Thu, 19 Nov 2026 10:00:00 +0000\r\n\r\nVersion {v}.\r\n"
        )
    };
    let tell = |name: &str, once: String, over: u64| {
        let raw = base64::engine::general_purpose::STANDARD.encode(letter(over + 1));
        let body = json!({"once": once, "account": direct.id(), "key": format!("{run}-the-draft"),
            "over": over, "raw": raw, "now": true})
        .to_string();
        let answer = wishes::change(&vault, name, body.as_bytes())
            .ok()
            .expect(name);
        assert_eq!(answer["refused"], json!(""));
    };
    // Which versions a folder has.
    let versions = async |session: &mut imap::Session, folder: &str| {
        imap::select(session, folder).await.unwrap();
        let uids = imap::search(session, "ALL").await.unwrap();
        let mut found: Vec<u64> = (imap::headers(session, &uids).await.unwrap().iter())
            .filter_map(|h| {
                let rest = h.summary.message_id.strip_prefix(&format!("{run}."))?;
                rest.split('@').next()?.parse().ok()
            })
            .collect();
        found.sort_unstable();
        found
    };
    let mut v = 0;
    for turn in 1..=20u64 {
        v += 1;
        tell("put-draft", format!("{run}-put-{v}"), v - 1);
        let after = Duration::from_millis(20 + 12 * turn);
        if turn % 2 == 0 {
            let _ = tokio::time::timeout(after, wishes::make_all(&vault, &creds, &cut_off)).await;
        } else {
            let cut = async {
                tokio::time::sleep(after).await;
                proxy.cut();
            };
            let _ = tokio::join!(wishes::make_all(&vault, &creds, &cut_off), cut);
            proxy.restore();
        }
        // The one before stays until the new one is there.
        let there = versions(&mut session, "Drafts").await;
        assert!(
            v == 1 || there.iter().any(|x| *x + 1 >= v),
            "{v}: {there:?}"
        );
        if turn % 3 == 0 {
            // Written on before the one that was cut off is made.
            v += 1;
            tell("put-draft", format!("{run}-put-{v}"), v - 1);
        }
        wishes::make_all(&vault, &creds, &straight).await.unwrap();
        assert_eq!(versions(&mut session, "Drafts").await, vec![v]);
    }
    let trash = versions(&mut session, "Trash").await;
    // The archive has none of them, though it has looked.
    archive::pass(&vault, &creds, &straight).await.unwrap();
    let kept = vault.search_archive(&format!("\"{run}\""), 50);
    assert!(kept.unwrap().is_empty());
    // He changes it elsewhere: another message under the same Message-ID. It stays when this one is over.
    let other = letter(v).replace("Version", "Changed");
    let drafts = crate::store::Flags {
        draft: true,
        ..Default::default()
    };
    assert_eq!(other.len(), letter(v).len());
    imap::append(&mut session, "Drafts", other.as_bytes(), drafts)
        .await
        .unwrap();
    tell("end-draft", format!("{run}-the-end"), v);
    wishes::make_all(&vault, &creds, &straight).await.unwrap();
    assert_eq!(versions(&mut session, "Drafts").await, vec![v]);
    imap::select(&mut session, "Drafts").await.unwrap();
    let left = imap::search(&mut session, &format!("SUBJECT \"{run}\""))
        .await
        .unwrap();
    let raw = imap::body(&mut session, left[0]).await.unwrap().unwrap();
    assert!(String::from_utf8_lossy(&raw).contains("Changed"));
    assert_eq!(versions(&mut session, "Trash").await.len(), trash.len() + 1);
    // Both are mail now: the one he changed, and the last of what he gave up, which is in Trash.
    archive::pass(&vault, &creds, &straight).await.unwrap();
    let kept = vault.search_archive(&format!("\"{run}\""), 50).unwrap();
    assert_eq!(kept.len(), 2);
    imap::logout(session).await;
    let _ = std::fs::remove_dir_all(&dir);
}

/// A sending server that is cut off, or says no, at every step of a letter; what it takes it puts in Sent, as
/// Gmail does. `took` has the subject of each it took.
async fn poor_post(
    listener: tokio::net::TcpListener,
    way: Arc<std::sync::atomic::AtomicUsize>,
    took: Arc<Mutex<Vec<String>>>,
    creds: Credentials,
    incoming: net::Endpoint,
) {
    use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
    loop {
        let (stream, _) = listener.accept().await.unwrap();
        let (took, creds, incoming) = (took.clone(), creds.clone(), incoming.clone());
        let way = way.load(std::sync::atomic::Ordering::Relaxed);
        tokio::spawn(async move {
            if way == 1 {
                return;
            }
            let mut stream = BufReader::new(stream);
            let _ = stream.write_all(b"220 post\r\n").await;
            let (mut data, mut raw) = (false, String::new());
            loop {
                let mut line = String::new();
                if stream.read_line(&mut line).await.unwrap_or(0) == 0 {
                    return; // given no end, it sends nothing
                }
                let answer: &str = if data && line == ".\r\n" {
                    data = false;
                    match way {
                        4 => return,
                        5 => "451 not now\r\n",
                        6 => "554 no\r\n",
                        _ => {
                            assert!(!raw.to_lowercase().contains("\nbcc:"));
                            let subject = raw.split("Subject: ").nth(1).unwrap();
                            let subject = subject.lines().next().unwrap().to_string();
                            let (mut session, _) =
                                worker::imap_login(&creds, &incoming).await.unwrap();
                            imap::append(&mut session, "Sent", raw.as_bytes(), Flags::default())
                                .await
                                .unwrap();
                            took.lock().unwrap().push(subject);
                            if way == 3 {
                                return;
                            }
                            "250 taken\r\n"
                        }
                    }
                } else if data {
                    raw.push_str(&line);
                    if way == 2 {
                        return;
                    }
                    continue;
                } else if line.starts_with("DATA") {
                    data = true;
                    "354 go on\r\n"
                } else if line.starts_with("RCPT") && way == 7 {
                    "550 nobody here\r\n"
                } else {
                    "250 ok\r\n"
                };
                if stream.write_all(answer.as_bytes()).await.is_err() {
                    return;
                }
            }
        });
    }
}

/// Letters to be sent, their line or the program cut at every step: the server never has two of one, one that is
/// said to be sent it has, and one that it can't have been given is never said to be.
#[tokio::test]
#[cfg_attr(not(greenmail), ignore = "needs GreenMail: GREENMAIL_CERT (live.rs)")]
async fn live_a_letter_is_sent_once_however_often_it_is_cut_off() {
    use crate::relay::{archive, letters, vault, wishes};
    use base64::Engine;
    use serde_json::json;
    use std::sync::atomic::{AtomicUsize, Ordering};
    let _turn = SERVER.lock().await;
    let dir = std::env::temp_dir().join(format!("tuimail-live-letters-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let key = vault::Key::from_hex(&"9a".repeat(32)).unwrap();
    let mut vault = vault::Vault::open(&dir.join(vault::FILE), &key).unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let mut sender = account("bob", Protocol::Imap);
    sender.smtp_host = "127.0.0.1".into();
    sender.smtp_port = Some(listener.local_addr().unwrap().port());
    sender.smtp_security = Security::None;
    let tls = net::tls_config(sender.certificate.as_deref()).unwrap();
    let ends = Endpoints::of(&sender, tls);
    let creds = Credentials::new(Arc::new(sender.clone()), false);
    creds.set(Secret::new("secret")).await;
    let (mut session, _) = worker::imap_login(&creds, &ends.incoming).await.unwrap();
    let _ = imap::create(&mut session, "Sent").await;
    archive::pass(&vault, &creds, &ends).await.unwrap();
    let (way, took) = (
        Arc::new(AtomicUsize::new(0)),
        Arc::new(Mutex::new(Vec::new())),
    );
    let _post = tokio::spawn(poor_post(
        listener,
        way.clone(),
        took.clone(),
        creds.clone(),
        ends.incoming.clone(),
    ));
    let run = unique("ferry");
    let ways = 9; // the last: the program ends at some moment, and begins again
    let all = ways * 6;
    for i in 0..all {
        let id = letters::FIRST + 1 + i as i64;
        let raw = format!(
            "From: Bob <bob@example.com>\r\nTo: ann@example.com\r\nBcc: eve@example.com\r\nSubject: {run}.{i}\r\nMessage-ID: <{run}.{i}@example.com>\r\n\r\nHi.\r\n"
        );
        let body = json!({"once": format!("{run}-{i}-sent"), "asked": {"id": id, "account": sender.id(),
            "at": chrono::Utc::now().timestamp(), "kind": "send", "from": "bob@example.com",
            "recipients": ["ann@example.com", "eve@example.com"], "message_id": format!("{run}.{i}@example.com")},
            "raw": base64::engine::general_purpose::STANDARD.encode(raw)})
        .to_string();
        let ask = |vault: &vault::Vault| {
            let got = wishes::change(vault, "send", body.as_bytes()).ok().unwrap();
            assert_eq!(got["refused"], json!(""));
        };
        ask(&vault);
        way.store(i % ways, Ordering::Relaxed);
        let after = if i % ways == 8 {
            Duration::from_millis(1 + 45 * (i / ways) as u64)
        } else {
            Duration::from_secs(20)
        };
        let _ = tokio::time::timeout(after, letters::see_to_next(&vault, &creds, &ends)).await;
        if i % ways == 8 {
            drop(vault);
            tokio::time::sleep(Duration::from_millis(1000)).await; // what the server was given, it goes on with
            vault = vault::Vault::open(&dir.join(vault::FILE), &key).unwrap();
        }
        ask(&vault); // he heard no answer, and asks again
        way.store(0, Ordering::Relaxed);
        while (vault.letters_after(700).iter()).any(|(_, s, _)| s == "waiting" || s == "begun") {
            letters::see_to_next(&vault, &creds, &ends).await.unwrap();
        }
    }
    let took = took.lock().unwrap().clone();
    let (mut made, mut failed, mut unsure) = (0, 0, 0);
    for (id, state, may) in vault.letters_after(0) {
        let i = id - letters::FIRST - 1;
        let times = (took.iter())
            .filter(|s| **s == format!("{run}.{i}"))
            .count();
        match (state.as_str(), may) {
            ("made", _) => assert_eq!(times, 1, "{i}"),
            ("failed", may) => {
                assert_eq!(times, 0, "{i}");
                *(if may { &mut unsure } else { &mut failed }) += 1;
            }
            other => panic!("{i}: {other:?}"),
        }
        made += usize::from(state == "made");
    }
    println!("{all} letters: {made} sent, {failed} refused, {unsure} not known");
    // Those a server took the end of without a word, and those it said no to.
    assert_eq!(failed, 2 * all / ways);
    assert!(unsure >= all / ways && unsure <= 2 * all / ways);
    imap::logout(session).await;
    let _ = std::fs::remove_dir_all(&dir);
}
