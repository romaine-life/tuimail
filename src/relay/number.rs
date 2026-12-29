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

use super::db::{self, Connection, params};
use anyhow::Result;
use tokio::sync::watch;

use crate::logfile;

/// How often the store is asked for it while someone waits.
const LOOK_EVERY: Duration = Duration::from_millis(250);
/// The longest wait for another.
pub const WAIT_MOST: Duration = Duration::from_secs(50);

const NOW_MS: &str = "(extract(epoch FROM clock_timestamp()) * 1000)::bigint";

/// The tables it is of, and when an update of a row is a change of what is shown.
const TABLES: [(&str, &[&str]); 8] = [
    (
        "listed_folders",
        &["shown", "role", "selectable", "uidvalidity"],
    ),
    (
        "listed",
        &[
            "message", "date", "seen", "flagged", "answered", "draft", "tags",
        ],
    ),
    ("listed_accounts", &[]),
    ("archive_details", &[]),
    ("wishes", &[]),
    ("changes", &[]),
    ("drafts", &["version", "ended", "there", "why"]),
    ("letters", &["state", "why"]),
];

/// Its row and its triggers, after every table is there. It rises once for a change, however many rows are in it.
pub(super) fn begin(db: &Connection) -> db::Result<()> {
    let mut sql = format!(
        "CREATE TABLE IF NOT EXISTS last_change (one BIGINT PRIMARY KEY CHECK (one = 1), number BIGINT NOT NULL);
         INSERT INTO last_change VALUES (1, {NOW_MS}) ON CONFLICT DO NOTHING;
         CREATE OR REPLACE FUNCTION numbered() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
             IF current_setting('tuimail.numbered', true) IS DISTINCT FROM pg_current_xact_id()::text THEN
                 EXECUTE format('UPDATE %I.last_change SET number = greatest(number + 1, {NOW_MS})', TG_TABLE_SCHEMA);
                 PERFORM set_config('tuimail.numbered', pg_current_xact_id()::text, true);
             END IF;
             RETURN NULL;
         END $$;"
    );
    for (table, shown) in TABLES {
        let differs: Vec<String> = (shown.iter())
            .map(|c| format!("OLD.{c} IS DISTINCT FROM NEW.{c}"))
            .collect();
        for does in ["INSERT", "UPDATE", "DELETE"] {
            let when = if does == "UPDATE" && !differs.is_empty() {
                format!("WHEN ({})", differs.join(" OR "))
            } else {
                String::new()
            };
            sql.push_str(&format!(
                "CREATE OR REPLACE TRIGGER {table}_{does}_numbered AFTER {does} ON {table}
                     FOR EACH ROW {when} EXECUTE FUNCTION numbered();"
            ));
        }
    }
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
            .query_row(params![], |r| r.get(0))?;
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
    use super::super::vault::{Key, Vault};
    use super::*;

    #[tokio::test(flavor = "multi_thread")]
    async fn no_change_is_skipped_nor_hidden_by_a_store_put_back() {
        let place = db::scratch();
        let key = Key::from_hex(&"34".repeat(32)).unwrap();
        let vault = Vault::open(&place, &key).unwrap();
        let numbers = Numbers::new(Vault::read_alone(&place, &key)).unwrap();
        vault
            .db()
            .execute_batch(
                "INSERT INTO archive_messages (id, hash, message_id, size, date, sender, recipients, subject, raw, kept_at)
                     VALUES (1, '', '', 0, 0, '', '', '', '', 0);
                 INSERT INTO listed_folders (account, name, shown, role, selectable) VALUES ('a', 'INBOX', 'INBOX', '', 1);
                 INSERT INTO listed VALUES ('a', 'INBOX', 1, 1, 0, false, false, false, false, '');",
            )
            .unwrap();
        let mut last = numbers.now().unwrap();
        for change in [
            "UPDATE listed SET seen = true",
            "UPDATE listed SET tags = 'x'",
            "DELETE FROM listed",
            "INSERT INTO listed_accounts VALUES ('a', 'online', 1, 1)",
            "INSERT INTO changes (at, undone, change) VALUES (1, 0, '{}')",
            "UPDATE changes SET undone = 1",
        ] {
            vault.db().execute(change, params![]).unwrap();
            let now = numbers.now().unwrap();
            assert!(now > last, "{change}");
            last = now;
        }
        // One undone before it was kept has no number either, and the same connection goes on counting after it.
        vault
            .db()
            .execute_batch("BEGIN; DELETE FROM changes; ROLLBACK;")
            .unwrap();
        assert_eq!(numbers.now().unwrap(), last);
        vault
            .db()
            .execute("DELETE FROM changes", params![])
            .unwrap();
        let seen = numbers.now().unwrap();
        assert!(seen > last);
        // A copy from before put back: who was told of the newest hears at once, and what comes is past it.
        vault
            .db()
            .execute(
                "UPDATE last_change SET number = ?1",
                params![i64::try_from(last).unwrap()],
            )
            .unwrap();
        assert_eq!(numbers.after(seen, WAIT_MOST).await.unwrap(), last);
        tokio::time::sleep(Duration::from_millis(50)).await; // a store isn't put back within the same moment
        vault
            .db()
            .execute("DELETE FROM listed_accounts", params![])
            .unwrap();
        assert!(numbers.now().unwrap() > seen);
    }
}
