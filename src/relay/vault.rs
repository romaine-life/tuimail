//! The session's own store, in its database (`db.rs`): what each account signs in with (the refresh token, or the
//! password), kept only once a login with it worked, so the house's one sign-in survives restarts; and beside it the
//! archive, the lists, what is to be changed or sent. The first of them, the letters and the drafts are sealed with a
//! key the session reads from a file (on the home cluster, OpenBao's `secret/services/tuimail` through an
//! ExternalSecret); neither the database nor its copies have it.
//!
//! The tables are made here, by the first copy of a new version that starts, while copies of the version before go on
//! using them. So a change of them only ever adds: a table, an index, a column that has a default. What nobody uses
//! any more goes a release later.

use std::collections::HashMap;
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};

use anyhow::{Context, Result};

use super::db::{Connection, OptionalExtension, Place, Seal, TOLD, held, params};
use crate::config;
use crate::secrets::Secret;

/// The key file's most bytes: 64 hex digits and a line end.
const MAX_KEY_FILE: u64 = 128;

const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS credentials (
    account TEXT PRIMARY KEY,
    secret BYTEA NOT NULL,
    kept_at BIGINT NOT NULL
);
";
/// The fact that a session has lived on this store.
pub(super) const LIVES: &str = "lives";
/// Which tables this program needs: raised with each change of them.
const TABLES: i64 = 3;

/// A 256-bit key, used as is (no passphrase to stretch).
#[derive(Clone)]
pub struct Key([u8; 32]);

impl std::fmt::Debug for Key {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("Key(hidden)")
    }
}

impl Key {
    /// The key in `path`: 64 hex digits, nothing else but a line end.
    pub fn read(path: &Path) -> Result<Self> {
        let shown = config::shown(path);
        let bytes = config::read_capped(path, MAX_KEY_FILE)
            .with_context(|| format!("cannot read the key in {shown}"))?;
        let text = std::str::from_utf8(&bytes)
            .ok()
            .map(str::trim)
            .with_context(|| format!("{shown} isn't a key"))?;
        Self::from_hex(text).with_context(|| format!("{shown} isn't 64 hex digits"))
    }

    pub fn from_hex(text: &str) -> Option<Self> {
        if text.len() != 64 {
            return None;
        }
        let mut key = [0u8; 32];
        for (i, byte) in key.iter_mut().enumerate() {
            *byte = u8::from_str_radix(text.get(i * 2..i * 2 + 2)?, 16).ok()?;
        }
        Some(Self(key))
    }

    pub(super) fn bytes(&self) -> &[u8; 32] {
        &self.0
    }

    pub(super) fn hex(&self) -> String {
        self.0.iter().map(|b| format!("{b:02x}")).collect()
    }
}

pub struct Vault {
    db: Mutex<Connection>,
    turns: Mutex<HashMap<String, Arc<Turns>>>,
    ending: AtomicBool,
}

/// An account's, between what looks at its server and what changes mail there.
#[derive(Default)]
pub(super) struct Turns {
    /// Held over a folder's look, and over a wish as it is made (`wishes.rs`).
    pub(super) turn: tokio::sync::Mutex<()>,
    /// A wish was asked.
    pub(super) wake: tokio::sync::Notify,
    /// A letter was (`letters.rs`).
    pub(super) post: tokio::sync::Notify,
}

impl Vault {
    /// Opens the store at `place` with `key`, and makes its tables where they aren't. A key that isn't the store's is
    /// refused.
    pub fn open(place: &Place, key: &Key) -> Result<Self> {
        let mut db = Connection::new(place, Seal::of(key));
        tables(&mut db).context("cannot set up the store")?;
        Ok(Self {
            db: Mutex::new(db),
            turns: Mutex::default(),
            ending: AtomicBool::new(false),
        })
    }

    /// The store at `place` opened to be read alone: the database itself refuses a change by it.
    pub fn read_alone(place: &Place, key: &Key) -> Connection {
        Connection::reading(place, Seal::of(key))
    }

    pub(super) fn db(&self) -> std::sync::MutexGuard<'_, Connection> {
        held(&self.db)
    }

    pub(super) fn turns(&self, account: &str) -> Arc<Turns> {
        let mut all = self.turns.lock().unwrap_or_else(|e| e.into_inner());
        all.entry(account.to_string()).or_default().clone()
    }

    /// Whether what changes mail and sends is to stop before its next piece, as another copy takes over (`one.rs`).
    pub(super) fn ends(&self) -> bool {
        self.ending.load(Ordering::Relaxed)
    }

    pub(super) fn end(&self, ends: bool) {
        self.ending.store(ends, Ordering::Relaxed);
        if ends {
            for turns in (self.turns.lock().unwrap_or_else(|e| e.into_inner())).values() {
                turns.wake.notify_one();
                turns.post.notify_one();
            }
        }
    }

    /// Something was asked of the account, through this copy or another: whoever sees to it looks.
    pub(super) fn wake(&self, account: &str) {
        let turns = self.turns(account);
        turns.wake.notify_one();
        turns.post.notify_one();
    }

    /// What `account` signs in with, if it's kept.
    pub fn credential(&self, account: &str) -> Result<Option<Secret>> {
        let db = self.db();
        let secret: Option<Vec<u8>> = db
            .query_row(
                "SELECT secret FROM credentials WHERE account = ?1",
                params![account],
                |row| row.get(0),
            )
            .optional()?;
        let Some(secret) = secret else {
            return Ok(None);
        };
        Ok(Some(Secret::new(String::from_utf8(db.unseal(&secret)?)?)))
    }

    /// Keeps what `account` signed in with, replacing what was kept.
    pub fn keep(&self, account: &str, secret: &Secret) -> Result<()> {
        let was = self.credential(account)?;
        if was.is_some_and(|was| was.expose() == secret.expose()) {
            return Ok(());
        }
        let now = chrono::Utc::now().timestamp();
        let db = self.db();
        db.execute(
            "INSERT INTO credentials (account, secret, kept_at) VALUES (?1, ?2, ?3)
             ON CONFLICT (account) DO UPDATE SET secret = excluded.secret, kept_at = excluded.kept_at",
            params![account, db.seal(secret.expose().as_bytes())?, now],
        )?;
        Ok(())
    }
}

/// Tells every copy that something was asked of the account, with the change itself.
pub(super) fn tell(db: &Connection, account: &str) -> Result<()> {
    db.query_row(
        "SELECT pg_notify(?1::text, ?2::text) IS NULL",
        params![TOLD, account],
        |_| Ok(()),
    )?;
    Ok(())
}

/// A number the store knows by a name.
pub(super) fn fact(db: &Connection, name: &str) -> super::db::Result<Option<i64>> {
    db.query_row(
        "SELECT number FROM facts WHERE name = ?1",
        params![name],
        |r| r.get(0),
    )
    .optional()
}

pub(super) fn state(db: &Connection, name: &str, number: i64) -> super::db::Result<()> {
    db.execute(
        "INSERT INTO facts (name, number) VALUES (?1, ?2) ON CONFLICT (name) DO UPDATE SET number = excluded.number",
        params![name, number],
    )?;
    Ok(())
}

fn tables(db: &mut Connection) -> Result<()> {
    let seal = b"tuimail";
    let there: bool = db.query_row("SELECT to_regclass('facts') IS NOT NULL", params![], |r| {
        r.get(0)
    })?;
    if !there || fact(db, "tables")?.is_none_or(|made| made < TABLES) {
        let sealed = db.seal(seal)?;
        let tx = db.transaction()?;
        tx.execute_batch(
            "CREATE TABLE IF NOT EXISTS facts (name TEXT PRIMARY KEY, number BIGINT NOT NULL);
             CREATE TABLE IF NOT EXISTS seals (one BIGINT PRIMARY KEY CHECK (one = 1), sealed BYTEA NOT NULL);",
        )?;
        // Another copy may have been here first.
        if fact(&tx, "tables")?.is_none_or(|made| made < TABLES) {
            for schema in [
                SCHEMA,
                super::archive::SCHEMA,
                super::lists::SCHEMA,
                super::wishes::SCHEMA,
                super::drafts::SCHEMA,
                super::letters::SCHEMA,
            ] {
                tx.execute_batch(schema)?;
            }
            super::number::begin(&tx)?;
            tx.execute(
                "INSERT INTO seals VALUES (1, ?1) ON CONFLICT DO NOTHING",
                params![sealed],
            )?;
            state(&tx, "tables", TABLES)?;
        }
        tx.commit()?;
    }
    let sealed: Vec<u8> = db.query_row("SELECT sealed FROM seals", params![], |r| r.get(0))?;
    let opened = db.unseal(&sealed).context("the key isn't this store's")?;
    anyhow::ensure!(opened == seal, "the key isn't this store's");
    super::lists::begin(db)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::super::db;
    use super::*;

    const KEY: &str = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

    #[test]
    fn keys_are_64_hex_digits() {
        assert!(Key::from_hex(KEY).is_some());
        assert!(Key::from_hex(&KEY[1..]).is_none());
        assert!(Key::from_hex(&KEY.replace('0', "g")).is_none());
        assert!(Key::from_hex(&format!("{}é", &KEY[..62])).is_none());
        assert_eq!(format!("{:?}", Key::from_hex(KEY).unwrap()), "Key(hidden)");
    }

    #[test]
    fn keeps_sign_ins_sealed() {
        let place = db::scratch();
        let key = Key::from_hex(KEY).unwrap();
        let vault = Vault::open(&place, &key).unwrap();
        assert!(vault.credential("a").unwrap().is_none());
        vault.keep("a", &Secret::new("refresh-1")).unwrap();
        vault.keep("a", &Secret::new("refresh-2")).unwrap();
        // Another copy of the session, beside it.
        let vault = Vault::open(&place, &key).unwrap();
        assert_eq!(
            vault.credential("a").unwrap().unwrap().expose(),
            "refresh-2"
        );
        let kept: Vec<u8> = (vault.db())
            .query_row("SELECT secret FROM credentials", params![], |r| r.get(0))
            .unwrap();
        assert!(!kept.windows(9).any(|w| w == b"refresh-2"));
        let other = Key::from_hex(&KEY.replace('0', "1")).unwrap();
        assert!(Vault::open(&place, &other).is_err());
    }

    /// Tasks that wait for the store's one connection never keep the runtime from bringing its answer.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn many_at_once_never_hang() {
        let vault = Arc::new(Vault::open(&db::scratch(), &Key::from_hex(KEY).unwrap()).unwrap());
        let all = (0..16).map(|_| {
            let vault = vault.clone();
            tokio::spawn(async move {
                for _ in 0..20 {
                    let one = vault
                        .db()
                        .query_row("SELECT 1::bigint", params![], |r| r.get::<_, i64>(0));
                    assert_eq!(one.unwrap(), 1);
                    tokio::task::yield_now().await;
                }
            })
        });
        let all: Vec<_> = all.collect();
        // Hung, the runtime's own clock stands too: a thread has it.
        let (done, ends) = std::sync::mpsc::channel::<()>();
        std::thread::spawn(move || {
            if ends
                .recv_timeout(std::time::Duration::from_secs(20))
                .is_err()
            {
                eprintln!("it hangs");
                std::process::abort();
            }
        });
        for one in all {
            one.await.unwrap();
        }
        let _ = done.send(());
    }
}
