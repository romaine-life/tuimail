//! What each folder lists, kept in the session's store beside the archive (`archive.rs`), so that ix's
//! mail window can read it from here (`calls.rs`): the folders, and for each message in them whether it
//! is read, starred, answered, and its tags. The mail servers are right about all of it; this is what
//! the archive's last pass saw.
//!
//! A pass asks a server only for what changed since the pass before (CONDSTORE's CHANGEDSINCE), and
//! for the messages that aren't listed yet. No call from outside makes it ask.
//!
//! What a list shows of a message besides (its subject, sender, recipients, what it answers, its
//! preview) is read from the archive's own copy, once ([`describe`]), into a table without the messages
//! themselves: a list is then read without going through gigabytes of mail.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;
use std::time::Duration;

use super::db::{self, OptionalExtension, params};
use anyhow::{Context, Result};

use super::vault::{Vault, fact, state};
use crate::store::{Flags, Folder};
use crate::{imap, logfile, mail};

pub const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS listed_folders (
    account TEXT NOT NULL,
    name TEXT NOT NULL,
    shown TEXT NOT NULL,
    delimiter TEXT,
    role TEXT NOT NULL,
    selectable BIGINT NOT NULL,
    uidvalidity BIGINT NOT NULL DEFAULT 0,
    modseq BIGINT NOT NULL DEFAULT 0,
    PRIMARY KEY (account, name)
);
CREATE TABLE IF NOT EXISTS listed (
    account TEXT NOT NULL,
    folder TEXT NOT NULL,
    uid BIGINT NOT NULL,
    message BIGINT NOT NULL REFERENCES archive_messages (id),
    date BIGINT NOT NULL,
    seen BOOLEAN NOT NULL,
    flagged BOOLEAN NOT NULL,
    answered BOOLEAN NOT NULL,
    draft BOOLEAN NOT NULL,
    tags TEXT NOT NULL,
    PRIMARY KEY (account, folder, uid)
);
CREATE INDEX IF NOT EXISTS listed_by_date ON listed (account, folder, date, uid);
CREATE INDEX IF NOT EXISTS listed_by_account ON listed (account, date, uid, folder);
CREATE INDEX IF NOT EXISTS listed_to_count ON listed (account, folder);
CREATE INDEX IF NOT EXISTS listed_unread ON listed (account, folder) WHERE NOT seen;
CREATE TABLE IF NOT EXISTS listed_accounts (
    account TEXT PRIMARY KEY,
    state TEXT NOT NULL,
    since BIGINT NOT NULL,
    looked BIGINT NOT NULL
);
CREATE TABLE IF NOT EXISTS archive_details (
    message BIGINT PRIMARY KEY REFERENCES archive_messages (id),
    message_id TEXT NOT NULL,
    size BIGINT NOT NULL,
    subject TEXT NOT NULL,
    kept_at BIGINT NOT NULL,
    from_name TEXT NOT NULL,
    from_addr TEXT NOT NULL,
    to_list TEXT NOT NULL,
    cc_list TEXT NOT NULL,
    in_reply_to TEXT NOT NULL,
    refs TEXT NOT NULL,
    attachments BIGINT NOT NULL,
    preview TEXT NOT NULL
);
-- Since version 2: what a search of the lists looks in, at once and not one after another.
ALTER TABLE archive_details ADD COLUMN IF NOT EXISTS lowered TEXT GENERATED ALWAYS AS
    (lower(subject || chr(1) || from_name || chr(1) || from_addr || chr(1) || to_list || chr(1) || cc_list || chr(1) || preview)) STORED;
CREATE TABLE IF NOT EXISTS known_addresses (
    addr TEXT PRIMARY KEY,
    name TEXT NOT NULL,
    used BIGINT NOT NULL,
    last BIGINT NOT NULL
);
";

/// Which way the messages are described: raised, all of them are anew, with the lists going without their
/// details until then (some 40 minutes for 90,000).
const DESCRIBED_AS: i64 = 1;

/// Forgets how the messages were described when this program does it another way.
pub(super) fn begin(db: &db::Connection) -> db::Result<()> {
    if fact(db, "described as")?.is_none_or(|as_of| as_of < DESCRIBED_AS) {
        db.execute("DELETE FROM archive_details", params![])?;
        state(db, "described as", DESCRIBED_AS)?;
    }
    Ok(())
}

/// About what a server sends for one message's flags, for the day's count.
const FLAGS_BYTES: usize = 80;
/// Messages described at a time, and the pause after them: the store is free for others in between.
const DESCRIBED: i64 = 40;
/// But no more of their bytes at once than this, past the first one's.
const DESCRIBED_BYTES: i64 = 16 << 20;
const PAUSE: Duration = Duration::from_millis(150);
/// How often it looks for new ones once all are described.
const LOOK_EVERY: Duration = Duration::from_secs(10);

/// What the archive's row says of a message placed in a folder: its id there, and its date.
type Placed = HashMap<u32, (i64, i64)>;

impl Vault {
    /// The account's folders as the server has them now. One that is gone goes with its list.
    pub(super) fn list_folders(&self, account: &str, folders: &[Folder]) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        let names: HashSet<&str> = folders.iter().map(|f| f.name.as_str()).collect();
        let before: Vec<String> = tx
            .prepare("SELECT name FROM listed_folders WHERE account = ?1")?
            .query_map(params![account], |row| row.get(0))?
            .collect::<db::Result<_>>()?;
        for gone in before.iter().filter(|name| !names.contains(name.as_str())) {
            tx.execute(
                "DELETE FROM listed WHERE account = ?1 AND folder = ?2",
                params![account, gone],
            )?;
            tx.execute(
                "DELETE FROM listed_folders WHERE account = ?1 AND name = ?2",
                params![account, gone],
            )?;
        }
        for f in folders {
            tx.execute(
                "INSERT INTO listed_folders (account, name, shown, delimiter, role, selectable)
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6)
                 ON CONFLICT (account, name) DO UPDATE SET shown = excluded.shown,
                     delimiter = excluded.delimiter, role = excluded.role, selectable = excluded.selectable",
                params![
                    account,
                    f.name,
                    f.shown,
                    f.delimiter,
                    f.role.map_or("", |r| r.as_str()),
                    f.selectable
                ],
            )?;
        }
        tx.commit()?;
        Ok(())
    }

    /// The UIDVALIDITY and the HIGHESTMODSEQ the folder's list is of; 0 for none.
    fn listed_as_of(&self, account: &str, folder: &str) -> Result<(u32, u64)> {
        let row: Option<(u32, i64)> = self
            .db()
            .query_row(
                "SELECT uidvalidity, modseq FROM listed_folders WHERE account = ?1 AND name = ?2",
                params![account, folder],
                |row| Ok((row.get(0)?, row.get(1)?)),
            )
            .optional()?;
        let (uidvalidity, modseq) = row.unwrap_or_default();
        Ok((uidvalidity, u64::try_from(modseq).unwrap_or(0)))
    }

    /// The folders that are watched for a change (`watch.rs`).
    pub(super) fn watched(&self, account: &str) -> Result<Vec<String>> {
        let db = self.db();
        let mut names = db.prepare(
            "SELECT name FROM listed_folders WHERE account = ?1 AND selectable = 1 ORDER BY name != 'INBOX', name",
        )?;
        let names = names
            .query_map(params![account], |row| row.get(0))?
            .collect::<db::Result<_>>()?;
        Ok(names)
    }

    /// Whether the folder's list is of these numbers already.
    pub(super) fn listed_so(
        &self,
        account: &str,
        folder: &str,
        now: imap::Numbers,
    ) -> Result<bool> {
        if now.modseq == 0 || self.listed_as_of(account, folder)? != (now.uidvalidity, now.modseq) {
            return Ok(false);
        }
        let listed: u32 = self.db().query_row(
            "SELECT count(*) FROM listed WHERE account = ?1 AND folder = ?2",
            params![account, folder],
            |row| row.get(0),
        )?;
        Ok(listed == now.messages)
    }

    fn listed_uids(&self, account: &str, folder: &str) -> Result<HashSet<u32>> {
        let db = self.db();
        let mut statement =
            db.prepare("SELECT uid FROM listed WHERE account = ?1 AND folder = ?2")?;
        let uids = statement
            .query_map(params![account, folder], |row| row.get(0))?
            .collect::<db::Result<_>>()?;
        Ok(uids)
    }

    /// The messages the archive has placed in the folder and not seen gone, that its list hasn't.
    fn unlisted(&self, account: &str, folder: &str, uidvalidity: u32) -> Result<Placed> {
        let db = self.db();
        let mut statement = db.prepare(
            "SELECT p.uid, p.message, m.date FROM archive_places p
             JOIN archive_messages m ON m.id = p.message
             WHERE p.account = ?1 AND p.folder = ?2 AND p.uidvalidity = ?3 AND p.gone_at IS NULL
                 AND NOT EXISTS (SELECT 1 FROM listed l
                     WHERE l.account = p.account AND l.folder = p.folder AND l.uid = p.uid)",
        )?;
        let placed = statement
            .query_map(params![account, folder, uidvalidity], |row| {
                Ok((row.get(0)?, (row.get(1)?, row.get(2)?)))
            })?
            .collect::<db::Result<_>>()?;
        Ok(placed)
    }

    /// A list of the folder as it was before the server made it again: gone.
    fn unlist(&self, account: &str, folder: &str) -> Result<()> {
        self.db().execute(
            "DELETE FROM listed WHERE account = ?1 AND folder = ?2",
            params![account, folder],
        )?;
        Ok(())
    }

    /// The folder's list made what this look saw, in one change: `present` are all its UIDs, `placed` the
    /// messages not listed yet, `seen` the flags of those and of the ones that changed. One without flags
    /// is marked to be deleted, and isn't listed.
    fn list(
        &self,
        account: &str,
        folder: &str,
        (uidvalidity, modseq): (u32, u64),
        present: &HashSet<u32>,
        placed: &Placed,
        seen: &[(u32, Option<Flags>)],
    ) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        // What a wish still to be made names stays as it is shown (`wishes.rs`), and is asked for again.
        let wished = super::wishes::named(&tx, account, folder)?;
        let mut passed_over = false;
        {
            let mut away =
                tx.prepare("DELETE FROM listed WHERE account = ?1 AND folder = ?2 AND uid = ?3")?;
            let mut put = tx.prepare(
                "INSERT INTO listed (account, folder, uid, seen, flagged, answered, draft, tags, message, date)
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)
                 ON CONFLICT (account, folder, uid) DO UPDATE SET seen = excluded.seen, flagged = excluded.flagged,
                     answered = excluded.answered, draft = excluded.draft, tags = excluded.tags,
                     message = excluded.message, date = excluded.date",
            )?;
            let mut change = tx.prepare(
                "UPDATE listed SET seen = ?4, flagged = ?5, answered = ?6, draft = ?7, tags = ?8
                 WHERE account = ?1 AND folder = ?2 AND uid = ?3",
            )?;
            let listed: Vec<u32> = tx
                .prepare("SELECT uid FROM listed WHERE account = ?1 AND folder = ?2")?
                .query_map(params![account, folder], |row| row.get(0))?
                .collect::<db::Result<_>>()?;
            for uid in listed.iter().filter(|uid| !present.contains(uid)) {
                away.execute(params![account, folder, uid])?;
            }
            for (uid, flags) in seen.iter().filter(|(uid, _)| present.contains(uid)) {
                if wished.contains(uid) {
                    passed_over = true;
                    continue;
                }
                let Some(f) = flags else {
                    away.execute(params![account, folder, uid])?;
                    continue;
                };
                let tags = f.tags.join(" ");
                match placed.get(uid) {
                    Some((message, date)) => put.execute(params![
                        account, folder, uid, f.seen, f.flagged, f.answered, f.draft, tags,
                        message, date
                    ])?,
                    // Nothing where it isn't in the archive yet: it is new to the next look too.
                    None => change.execute(params![
                        account, folder, uid, f.seen, f.flagged, f.answered, f.draft, tags
                    ])?,
                };
            }
        }
        tx.execute(
            "UPDATE listed_folders SET modseq = CASE WHEN ?5 THEN CASE WHEN uidvalidity = ?3 THEN modseq ELSE 0 END ELSE ?4 END,
                 uidvalidity = ?3 WHERE account = ?1 AND name = ?2",
            params![
                account,
                folder,
                uidvalidity,
                i64::try_from(modseq).unwrap_or(0),
                passed_over
            ],
        )?;
        tx.commit()?;
        Ok(())
    }

    /// Whether the account's server could be asked in the pass that just ended.
    pub(super) fn listed_account(&self, account: &str, online: bool) -> Result<()> {
        self.db().execute(
            "INSERT INTO listed_accounts (account, state, since, looked) VALUES (?1, ?2, ?3, ?3)
             ON CONFLICT (account) DO UPDATE SET looked = excluded.looked, state = excluded.state,
                 since = CASE WHEN listed_accounts.state = excluded.state THEN listed_accounts.since ELSE excluded.since END",
            params![
                account,
                if online { "online" } else { "offline" },
                chrono::Utc::now().timestamp()
            ],
        )?;
        Ok(())
    }

    /// The next messages of the archive that aren't described, oldest first.
    fn undescribed(&self) -> Result<Vec<(i64, Vec<u8>)>> {
        let db = self.db();
        let mut next = db.prepare(
            "SELECT id, size FROM archive_messages
             WHERE id > (SELECT coalesce(max(message), 0) FROM archive_details) ORDER BY id LIMIT ?1",
        )?;
        let mut raw = db.prepare("SELECT raw FROM archive_messages WHERE id = ?1")?;
        let (mut out, mut bytes) = (Vec::new(), 0i64);
        for row in next.query_map(params![DESCRIBED], |row| Ok((row.get(0)?, row.get(1)?)))? {
            let (id, size): (i64, i64) = row?;
            bytes += size;
            if !out.is_empty() && bytes > DESCRIBED_BYTES {
                break;
            }
            let sealed: Vec<u8> = raw.query_row(params![id], |row| row.get(0))?;
            out.push((id, db.unseal(&sealed)?));
        }
        Ok(out)
    }

    fn described(&self, all: &[(i64, mail::Summary, String)]) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        for (id, s, preview) in all {
            tx.execute(
                "INSERT INTO archive_details
                 (message, from_name, from_addr, to_list, cc_list, in_reply_to, refs, attachments, preview,
                  message_id, size, subject, kept_at)
                 SELECT id, ?2::text, ?3::text, ?4::text, ?5::text, ?6::text, ?7::text, ?8::bigint, ?9::text, message_id, size, ?10::text, kept_at
                 FROM archive_messages WHERE id = ?1 ON CONFLICT (message) DO NOTHING",
                params![
                    id,
                    s.from.name,
                    s.from.addr,
                    s.to,
                    s.cc,
                    s.in_reply_to,
                    s.references,
                    s.attachments,
                    preview,
                    s.subject
                ],
            )?;
        }
        tx.commit()?;
        Ok(())
    }
}

/// A folder's list brought up to date, in the archive's pass, with the folder selected: `present` are
/// the UIDs the server has there, `selected` its UIDVALIDITY and HIGHESTMODSEQ (0: it has none).
pub(super) async fn look(
    vault: &Vault,
    session: &mut imap::Session,
    account: &str,
    folder: &str,
    selected: (u32, u64),
    present: &HashSet<u32>,
) -> Result<()> {
    let (uidvalidity, modseq) = vault.listed_as_of(account, folder)?;
    let again = uidvalidity != selected.0;
    if again {
        vault.unlist(account, folder)?;
    }
    let listed = vault.listed_uids(account, folder)?;
    let mut placed = vault.unlisted(account, folder, selected.0)?;
    let mut new: Vec<u32> = placed
        .keys()
        .filter(|uid| present.contains(uid))
        .copied()
        .collect();
    new.sort_unstable();
    let same = !again && modseq != 0 && modseq == selected.1;
    if same && new.is_empty() && listed.iter().all(|uid| present.contains(uid)) {
        return Ok(());
    }
    let mut seen = Vec::new();
    if !same && !listed.is_empty() {
        // Without mod-sequences every message's flags are asked for.
        let since = if selected.1 == 0 { 0 } else { modseq };
        seen = imap::flags_since(session, since, present.len()).await?;
    }
    seen.extend(imap::flags_of_uids(session, &new).await?);
    vault.spend(account, seen.len() * FLAGS_BYTES)?;
    // A message without a date has the server's.
    let undated: Vec<u32> = new
        .iter()
        .filter(|uid| placed.get(uid).is_some_and(|(_, date)| *date == 0))
        .copied()
        .collect();
    for header in imap::headers(session, &undated).await? {
        if let Some(p) = placed.get_mut(&header.uid) {
            p.1 = header.summary.date;
        }
    }
    vault.list(account, folder, selected, present, &placed, &seen)
}

/// The next messages described, and how many: on a big stack, as HTML can nest deeply.
pub(super) async fn describe_some(vault: &Vault) -> Result<usize> {
    let next = vault.undescribed()?;
    let (tx, rx) = tokio::sync::oneshot::channel();
    mail::in_background(
        move || -> Vec<_> {
            (next.into_iter())
                .map(|(id, raw)| {
                    // One that can't be read is listed without its details.
                    let read = mail::contained(|| (mail::summarize(&raw), mail::preview_of(&raw)));
                    let (summary, preview) = read.unwrap_or_default();
                    (id, summary, preview)
                })
                .collect()
        },
        move |all| {
            let _ = tx.send(all);
        },
    );
    let all = (rx.await.ok().flatten()).context("a thread to describe them on")?;
    vault.described(&all)?;
    Ok(all.len())
}

/// Describes the archive's messages for the lists, those there are and those that come, from now on.
pub async fn describe(vault: Arc<Vault>) {
    let mut failing = false;
    loop {
        match describe_some(&vault).await {
            Ok(0) => tokio::time::sleep(LOOK_EVERY).await,
            Ok(_) => {
                failing = false;
                tokio::time::sleep(PAUSE).await;
            }
            Err(_) => {
                if !failing {
                    logfile::warning("the archive's messages couldn't be described", None);
                }
                failing = true;
                tokio::time::sleep(LOOK_EVERY).await;
            }
        }
    }
}
