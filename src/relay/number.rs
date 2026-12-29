//! The number of the store's last change, by which a window is told that something is new: it asks for the
//! number, then for what it shows, and then "anything after N?" (`GET /v1/here?after=N&wait=50`).
//!
//! - **No change is skipped.** Triggers in the store raise the number, so it rises in the transaction of the
//!   change itself, whatever part of the program (or an older one) makes it, and none can forget to.
//! - **Never backwards unseen.** A number is at least the time it was given at, in milliseconds. After a
//!   store was put back from a night's copy the next one is past every number given before; and until then a
//!   follower is told as soon as the number is ANOTHER than its own, lower too.
//!
//! It is of what windows show: the folders, their lists, what is told of their messages, the accounts, what
//! is asked and the changes to undo. Not of the archive alone, nor of the addresses.

use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::Result;
use rusqlite::Connection;
use tokio::sync::watch;

use crate::logfile;

/// How often the store is asked for it while someone waits.
const LOOK_EVERY: Duration = Duration::from_millis(250);
/// The longest wait for another.
pub const WAIT_MOST: Duration = Duration::from_secs(50);

const NOW_MS: &str = "CAST((julianday('now') - 2440587.5) * 86400000 AS INTEGER)";

/// The tables it is of, and when an update of a row is a change of what is shown.
const TABLES: [(&str, &str); 7] = [
    (
        "listed_folders",
        "OLD.shown IS NOT NEW.shown OR OLD.role IS NOT NEW.role OR OLD.selectable IS NOT NEW.selectable
         OR OLD.uidvalidity IS NOT NEW.uidvalidity",
    ),
    (
        "listed",
        "OLD.message IS NOT NEW.message OR OLD.date IS NOT NEW.date OR OLD.seen IS NOT NEW.seen
         OR OLD.flagged IS NOT NEW.flagged OR OLD.answered IS NOT NEW.answered
         OR OLD.draft IS NOT NEW.draft OR OLD.tags IS NOT NEW.tags",
    ),
    ("listed_accounts", "1"),
    ("archive_details", "1"),
    ("wishes", "1"),
    ("changes", "1"),
    (
        "drafts",
        "OLD.version IS NOT NEW.version OR OLD.ended IS NOT NEW.ended OR OLD.there IS NOT NEW.there
         OR OLD.why IS NOT NEW.why",
    ),
];

/// Its row and its triggers, after every table is there.
pub(super) fn begin(db: &Connection) -> rusqlite::Result<()> {
    let mut sql = format!(
        "BEGIN IMMEDIATE;
         CREATE TABLE IF NOT EXISTS last_change (one INTEGER PRIMARY KEY CHECK (one = 1), number INTEGER NOT NULL);
         INSERT OR IGNORE INTO last_change VALUES (1, {NOW_MS});"
    );
    for (table, differs) in TABLES {
        for (does, when) in [("insert", "1"), ("update", differs), ("delete", "1")] {
            sql.push_str(&format!(
                "DROP TRIGGER IF EXISTS {table}_{does}_numbered;
                 CREATE TRIGGER {table}_{does}_numbered AFTER {does} ON {table} WHEN {when} BEGIN
                     UPDATE last_change SET number = max(number + 1, {NOW_MS});
                 END;"
            ));
        }
    }
    sql.push_str("COMMIT;");
    db.execute_batch(&sql)
}

/// The number, read over a connection of its own, so that no long answer holds it up.
pub struct Numbers {
    db: Mutex<Connection>,
    last: watch::Sender<u64>,
}

impl Numbers {
    /// `db` reads alone (`Vault::read_alone`).
    pub fn new(db: Connection) -> Result<Arc<Self>> {
        let numbers = Self {
            db: Mutex::new(db),
            last: watch::Sender::new(0),
        };
        numbers.last.send_replace(numbers.now()?);
        Ok(Arc::new(numbers))
    }

    /// As the store has it now.
    pub fn now(&self) -> Result<u64> {
        let db = self.db.lock().unwrap_or_else(|e| e.into_inner());
        let number: i64 = db
            .prepare_cached("SELECT number FROM last_change")?
            .query_row([], |r| r.get(0))?;
        Ok(u64::try_from(number)?)
    }

    /// The number once it is another than `after`, or as it is when `wait` is over. At once for 0.
    pub async fn after(&self, after: u64, wait: Duration) -> Result<u64> {
        let until = tokio::time::Instant::now() + wait.min(WAIT_MOST);
        let mut last = self.last.subscribe();
        loop {
            let now = self.now()?;
            if now != after || after == 0 {
                return Ok(now);
            }
            // The watcher may not have come to this number yet: then it wakes this once too often.
            if tokio::time::timeout_at(until, last.changed())
                .await
                .is_err()
            {
                return Ok(now);
            }
        }
    }
}

/// Tells those who wait of every new number, from now on.
pub fn keep(numbers: Arc<Numbers>) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let mut failing = false;
        loop {
            tokio::time::sleep(LOOK_EVERY).await;
            if numbers.last.receiver_count() == 0 {
                continue;
            }
            match numbers.now() {
                Ok(now) => {
                    failing = false;
                    numbers.last.send_if_modified(|last| {
                        let other = *last != now;
                        *last = now;
                        other
                    });
                }
                Err(_) if failing => {}
                Err(_) => {
                    failing = true;
                    logfile::warning("the number of the last change can't be read", None);
                }
            }
        }
    })
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::super::vault::{FILE, Key, Vault};
    use super::*;

    #[tokio::test]
    async fn no_change_is_skipped_nor_hidden_by_a_store_put_back() {
        let dir = std::env::temp_dir().join(format!("tuimail-number-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let key = Key::from_hex(&"34".repeat(32)).unwrap();
        let open = |path: &std::path::Path| {
            let vault = Vault::open(path, &key).unwrap();
            let numbers = Numbers::new(Vault::read_alone(path, &key).unwrap()).unwrap();
            (vault, numbers)
        };
        let (vault, numbers) = open(&dir.join(FILE));
        vault
            .db()
            .execute_batch(
                "PRAGMA foreign_keys = OFF;
                 INSERT INTO listed_folders (account, name, shown, role, selectable) VALUES ('a', 'INBOX', 'INBOX', '', 1);
                 INSERT INTO listed VALUES ('a', 'INBOX', 1, 1, 0, 0, 0, 0, 0, '');",
            )
            .unwrap();
        let mut last = numbers.now().unwrap();
        for change in [
            "UPDATE listed SET seen = 1",
            "UPDATE listed SET tags = 'x'",
            "DELETE FROM listed",
            "INSERT INTO listed_accounts VALUES ('a', 'online', 1, 1)",
            "INSERT INTO changes (at, undone, change) VALUES (1, 0, '{}')",
            "UPDATE changes SET undone = 1",
        ] {
            vault.db().execute(change, []).unwrap();
            let now = numbers.now().unwrap();
            assert!(now > last, "{change}");
            last = now;
        }
        // One undone before it was kept has no number either.
        vault
            .db()
            .execute_batch("BEGIN; DELETE FROM changes; ROLLBACK;")
            .unwrap();
        assert_eq!(numbers.now().unwrap(), last);
        let copy = dir.join("copy.db");
        vault.snapshot(&copy).unwrap();
        vault.db().execute("DELETE FROM changes", []).unwrap();
        let seen = numbers.now().unwrap();
        // The copy put back: who was told of the newest hears at once, and what comes is past it.
        let (vault, numbers) = open(&copy);
        assert_eq!(numbers.after(seen, WAIT_MOST).await.unwrap(), last);
        vault.db().execute("DELETE FROM changes", []).unwrap();
        assert!(numbers.now().unwrap() > seen);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
