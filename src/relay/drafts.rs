//! A letter being written, kept for every PC: here at once, and in the mailbox's own Drafts folder, so that it
//! is in Gmail and on the phone too. One draft is one message there, replaced as it is written.
//!
//! `put-draft` gives it whole each time, under a key of its own that it has until it is sent or given up
//! (`end-draft`); `drafts` and `draft` read what is open. Nothing here sends.
//!
//! An open one is listed in Drafts by the reading calls (`calls.rs`) from its first version on, with a number of
//! its own ([`FIRST`] and up, which no mailbox comes to) that it keeps as the versions change. So each window
//! shows it once, and what of it is in the mailbox isn't listed beside it.
//!
//! A window that writes on in a letter begun elsewhere takes it (`takes`): the letter goes on under that window's
//! key, and the one that had it before is told that its key is over.
//!
//! What may never happen, and why it can't:
//!
//! - **Text lost.** What is given is on the disk before the answer. A version says which one it was made from
//!   (`over`): made from another than the last, as on a second PC, it is refused and changes nothing. In the
//!   mailbox the new version is put first, and only then the one before it goes, to Trash.
//! - **Another's mail moved.** What goes is found by the number, the Message-ID AND the size of a version that
//!   was put from here, in Drafts alone. A draft he changed in Gmail is another message, so it stays, beside this one.
//! - **Drafts piling up.** What is about to be put is on the disk before the server is asked, so after a lost
//!   connection it is looked for before it is put again, and one that came twice goes. It is put after a pause
//!   in the writing or when he leaves it, not at each version, and less often the bigger it is; nor does the
//!   archive keep the versions.
//!
//! Off with the other changing calls (`wishes.rs`), in whose turn it is made. Nothing of a draft is logged.

use anyhow::{Result, bail};
use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use rusqlite::{Connection, OptionalExtension, Row, params};
use serde_json::{Value, json};

use super::calls::{Message, No};
use super::vault::Vault;
use crate::imap::{self, Caps, Said};
use crate::secrets::Credentials;
use crate::store::Flags;
use crate::{mail, text};

pub const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS drafts (
    draft TEXT PRIMARY KEY,
    account TEXT NOT NULL,
    version INTEGER NOT NULL,
    message_id TEXT NOT NULL,
    raw BLOB NOT NULL,
    pc TEXT NOT NULL,
    at INTEGER NOT NULL,
    hurry INTEGER NOT NULL DEFAULT 0,
    ended INTEGER NOT NULL DEFAULT 0,
    putting INTEGER NOT NULL DEFAULT 0,
    putting_uidvalidity INTEGER NOT NULL DEFAULT 0,
    putting_floor INTEGER NOT NULL DEFAULT 0,
    there INTEGER NOT NULL DEFAULT 0,
    put_at INTEGER NOT NULL,
    cleaned INTEGER NOT NULL DEFAULT 0,
    not_before INTEGER NOT NULL DEFAULT 0,
    why TEXT NOT NULL DEFAULT '',
    number INTEGER NOT NULL DEFAULT 0,
    shown TEXT NOT NULL DEFAULT '{}'
);
CREATE TABLE IF NOT EXISTS draft_versions (
    message_id TEXT PRIMARY KEY,
    draft TEXT NOT NULL,
    version INTEGER NOT NULL,
    size INTEGER NOT NULL,
    uidvalidity INTEGER NOT NULL DEFAULT 0,
    uid INTEGER NOT NULL DEFAULT 0
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS draft_versions_of ON draft_versions (draft, version);
";

/// The biggest draft, and the biggest question it comes in.
const MOST_BYTES: usize = 30 << 20;
pub const MOST_ASKED: usize = 42 << 20;
/// It is put in the mailbox after a pause in the writing, or though he writes on after so long: longer by a
/// second for each so many bytes, as Google takes 500 MB a day.
const PAUSE_MS: i64 = 60_000;
const AT_LEAST_EVERY_MS: i64 = 5 * 60_000;
const BYTES_A_SECOND: i64 = 10_000;
/// After the server said no.
const AGAIN_MS: i64 = 60 * 60_000;
/// How many versions back one that came late is looked for.
const LATE: usize = 10;
/// How long one that is over is remembered.
const ENDED_FOR_MS: i64 = 40 * 24 * 3600 * 1000;

/// The first number an open draft is listed by.
pub const FIRST: u32 = 4_000_000_000;

fn now() -> i64 {
    chrono::Utc::now().timestamp_millis()
}

/// The columns a store made before them lacks.
pub(super) fn begin(db: &Connection) -> rusqlite::Result<()> {
    for (column, kind) in [
        ("number", "INTEGER NOT NULL DEFAULT 0"),
        ("shown", "TEXT NOT NULL DEFAULT '{}'"),
    ] {
        let there: bool = db.query_row(
            "SELECT EXISTS (SELECT 1 FROM pragma_table_info('drafts') WHERE name = ?1)",
            params![column],
            |r| r.get(0),
        )?;
        if !there {
            db.execute_batch(&format!("ALTER TABLE drafts ADD COLUMN {column} {kind}"))?;
        }
    }
    Ok(())
}

/// What a list shows of a draft, as JSON of a [`Message`]: read on a big stack, as HTML can nest deeply.
fn shown(raw: &[u8]) -> String {
    let (tx, rx) = std::sync::mpsc::channel();
    let raw = raw.to_vec();
    let size = raw.len();
    mail::in_background(
        move || (mail::summarize(&raw), mail::preview_of(&raw)),
        move |read| {
            let _ = tx.send(read);
        },
    );
    let (s, preview) = rx.recv().ok().flatten().unwrap_or_default();
    json!(Message {
        message_id: s.message_id,
        in_reply_to: s.in_reply_to,
        refs: s.references,
        date: s.date,
        from_name: s.from.name,
        from_addr: s.from.addr,
        to_list: s.to,
        cc_list: s.cc,
        subject: s.subject,
        attachments: s.attachments,
        seen: true,
        draft: true,
        size: u32::try_from(size).unwrap_or(0),
        preview,
        ..Message::default()
    })
    .to_string()
}

/// The open drafts of the account as its Drafts folder lists them.
pub(super) fn listed(db: &Connection, account: &str) -> rusqlite::Result<Vec<Message>> {
    db.prepare_cached(
        "SELECT d.number, d.shown, d.at, (SELECT name FROM listed_folders f WHERE f.account = d.account
             AND f.role = 'drafts' AND f.selectable = 1 ORDER BY name LIMIT 1) AS folder
         FROM drafts d WHERE d.account = ?1 AND d.ended = 0 AND folder IS NOT NULL",
    )?
    .query_map(params![account], |r| {
        let mut m: Message =
            serde_json::from_str(&r.get::<_, String>(1)?).unwrap_or_default();
        m.account = account.to_string();
        m.uid = FIRST.saturating_add(r.get(0)?);
        m.folder = r.get(3)?;
        if m.date == 0 {
            m.date = r.get::<_, i64>(2)? / 1000;
        }
        Ok(m)
    })?
    .collect()
}

/// An open draft's bytes, by the number it is listed by.
pub(super) fn raw_of(
    db: &Connection,
    account: &str,
    uid: u32,
) -> rusqlite::Result<Option<Vec<u8>>> {
    db.query_row(
        "SELECT raw FROM drafts WHERE account = ?1 AND number = ?2 AND ended = 0",
        params![account, uid.wrapping_sub(FIRST)],
        |r| r.get(0),
    )
    .optional()
}

/// The letter of key `from` goes on under `key`, if `over` is still its last version. What the mailbox has of it
/// goes along, and `from` is over, so whoever has it can write nothing over this.
fn take(db: &Connection, account: &str, (from, key): (&str, &str), over: i64) -> Result<bool, No> {
    let taken = db.execute(
        "UPDATE drafts SET draft = ?1 WHERE draft = ?2 AND account = ?3 AND version = ?4 AND ended = 0",
        params![key, from, account, over],
    )?;
    if taken == 0 {
        return Ok(false);
    }
    db.execute(
        "UPDATE draft_versions SET draft = ?1 WHERE draft = ?2",
        params![key, from],
    )?;
    db.execute(
        "INSERT INTO drafts (draft, account, version, message_id, raw, pc, at, put_at, ended, cleaned)
         VALUES (?1, ?2, ?3, '', x'', '', ?4, ?4, 1, -1)",
        params![from, account, over, now()],
    )?;
    Ok(true)
}

fn key_of(asked: &Value) -> Result<&str, No> {
    let key = asked["key"].as_str().unwrap_or_default();
    if !(16..=64).contains(&key.len())
        || !key.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
    {
        return Err(No::Asked("a draft has a key of its own"));
    }
    Ok(key)
}

/// The last version of the open draft, or why it can't be changed.
fn open(db: &Connection, account: &str, key: &str, over: i64) -> Result<Result<i64, Value>, No> {
    let row: Option<(String, i64, bool)> = db
        .query_row(
            "SELECT account, version, ended FROM drafts WHERE draft = ?1",
            params![key],
            |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)),
        )
        .optional()?;
    let refused = |version: i64, why: &str| Ok(Err(json!({"version": version, "refused": why})));
    match row {
        None if over == 0 => Ok(Ok(0)),
        None => refused(0, "that draft isn't here"),
        Some((of, _, _)) if of != account => refused(0, "that draft isn't here"),
        Some((_, version, true)) => refused(version, "that draft was sent or given up"),
        Some((_, version, _)) if version != over => refused(
            version,
            "it was changed in another window since: nothing of that is overwritten",
        ),
        Some((_, version, _)) => Ok(Ok(version)),
    }
}

/// `put-draft`: the draft as it is now.
pub(super) fn put(db: &Connection, asked: &Value) -> Result<Value, No> {
    let key = key_of(asked)?;
    let account = asked["account"].as_str().unwrap_or_default();
    let known: bool = db.query_row(
        "SELECT EXISTS (SELECT 1 FROM listed_folders WHERE account = ?1)",
        params![account],
        |r| r.get(0),
    )?;
    if !known {
        return Err(No::Asked("that account isn't here"));
    }
    let raw = STANDARD
        .decode(asked["raw"].as_str().unwrap_or_default())
        .map_err(|_| No::Asked("a draft is given whole, as base64"))?;
    if raw.is_empty() || raw.len() > MOST_BYTES {
        return Err(No::Asked("a draft is of 1 byte to 30 MB"));
    }
    let message_id = mail::summarize(&raw).message_id;
    if !mail::valid_id(&message_id) {
        return Err(No::Asked("a draft has a Message-ID"));
    }
    let over = asked["over"].as_i64().unwrap_or(0);
    let from = asked["takes"].as_str().unwrap_or_default();
    if !from.is_empty() {
        let known: bool = db.query_row(
            "SELECT EXISTS (SELECT 1 FROM drafts WHERE draft = ?1)",
            params![key],
            |r| r.get(0),
        )?;
        // Known: taken already, and the answer was lost.
        if !known && !take(db, account, (from, key), over)? {
            return Ok(json!({"version": 0, "refused":
                "it was written on, sent or given up in another window since: nothing of that is overwritten"}));
        }
    }
    let last = match open(db, account, key, over)? {
        Ok(last) => last,
        Err(refused) => return Ok(refused),
    };
    // One of its own each time: by it the version is told from the one before it.
    let used: bool = db.query_row(
        "SELECT EXISTS (SELECT 1 FROM draft_versions WHERE message_id = ?1)
             OR EXISTS (SELECT 1 FROM drafts WHERE message_id = ?1)",
        params![message_id],
        |r| r.get(0),
    )?;
    if used {
        return Err(No::Asked("each version of a draft has another Message-ID"));
    }
    let hurry = asked["now"].as_bool().unwrap_or(false);
    db.execute(
        "INSERT INTO drafts (draft, account, version, message_id, raw, pc, at, hurry, put_at, shown, number)
         VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?7, ?9, (SELECT coalesce(max(number), 0) + 1 FROM drafts))
         ON CONFLICT (draft) DO UPDATE SET version = excluded.version, message_id = excluded.message_id,
             raw = excluded.raw, pc = excluded.pc, at = excluded.at, hurry = excluded.hurry, not_before = 0,
             shown = excluded.shown",
        params![
            key,
            account,
            last + 1,
            message_id,
            raw,
            asked["pc"].as_str().unwrap_or_default(),
            now(),
            hurry,
            shown(&raw)
        ],
    )?;
    Ok(json!({"version": last + 1, "refused": ""}))
}

/// `end-draft`: it was sent, or he gave it up. What the mailbox has of it goes to its Trash.
pub(super) fn end(db: &Connection, asked: &Value) -> Result<Value, No> {
    let key = key_of(asked)?;
    let account = asked["account"].as_str().unwrap_or_default();
    match open(db, account, key, asked["over"].as_i64().unwrap_or(0))? {
        Ok(0) => Ok(json!({"version": 0, "refused": "that draft isn't here"})),
        Ok(version) => {
            db.execute(
                "UPDATE drafts SET ended = 1, raw = x'', shown = '{}', at = ?2, not_before = 0 WHERE draft = ?1",
                params![key, now()],
            )?;
            for table in ["draft_versions", "drafts"] {
                db.execute(
                    &format!(
                        "DELETE FROM {table} WHERE draft IN
                             (SELECT draft FROM drafts WHERE ended = 1 AND cleaned = -1 AND at < ?1)"
                    ),
                    params![now() - ENDED_FOR_MS],
                )?;
            }
            Ok(json!({"version": version, "refused": ""}))
        }
        Err(refused) => Ok(refused),
    }
}

/// `drafts`: those open, without their text; `draft`: one, with it, by its key or by the number it is listed by.
pub(super) fn read(db: &Connection, account: &str, one: Option<(&str, u32)>) -> Result<Value, No> {
    let (key, number) = one.map_or((None, -1), |(key, uid)| {
        (Some(key), i64::from(uid) - i64::from(FIRST))
    });
    let drafts: Vec<Value> = db
        .prepare(
            "SELECT draft, account, version, pc, at, there = version, why,
                 CASE WHEN ?2 IS NULL THEN NULL ELSE raw END, number FROM drafts
             WHERE ended = 0 AND (?1 = '' OR account = ?1) AND (?2 IS NULL OR draft = ?2 OR number = ?3)
             ORDER BY at DESC",
        )?
        .query_map(params![account, key, number], |r| {
            let raw: Option<Vec<u8>> = r.get(7)?;
            Ok(json!({
                "key": r.get::<_, String>(0)?, "account": r.get::<_, String>(1)?,
                "version": r.get::<_, i64>(2)?, "pc": r.get::<_, String>(3)?,
                "at": r.get::<_, i64>(4)? / 1000, "in_drafts": r.get::<_, bool>(5)?,
                "why": r.get::<_, String>(6)?, "uid": FIRST.saturating_add(r.get(8)?), "raw": STANDARD.encode(raw.unwrap_or_default()),
            }))
        })?
        .collect::<rusqlite::Result<_>>()?;
    Ok(json!({ "drafts": drafts }))
}

/// A draft as it is to be in the mailbox.
struct Draft {
    key: String,
    version: i64,
    message_id: String,
    ended: bool,
    putting: i64,
    putting_uidvalidity: u32,
    putting_floor: u32,
    there: i64,
    cleaned: i64,
    /// When there is something to do about it (Unix ms).
    due: i64,
}

fn draft(r: &Row) -> rusqlite::Result<Draft> {
    let (at, put_at, size): (i64, i64, i64) = (r.get(9)?, r.get(10)?, r.get(11)?);
    let mut d = Draft {
        key: r.get(0)?,
        version: r.get(1)?,
        message_id: r.get(2)?,
        ended: r.get(3)?,
        putting: r.get(4)?,
        putting_uidvalidity: r.get(5)?,
        putting_floor: r.get(6)?,
        there: r.get(7)?,
        cleaned: r.get(8)?,
        due: i64::MAX,
    };
    let more = size / BYTES_A_SECOND * 1000;
    if d.putting != 0 || (d.ended && d.cleaned != -1) || (!d.ended && d.cleaned < d.there) {
        d.due = 0;
    } else if !d.ended && d.version > d.there {
        let hurry: bool = r.get(12)?;
        d.due = if hurry {
            0
        } else {
            (at + PAUSE_MS + more).min(put_at + AT_LEAST_EVERY_MS + 5 * more)
        };
    }
    d.due = d.due.max(r.get(13)?);
    Ok(d)
}

/// A version as the server has it.
#[derive(Clone, Copy)]
struct There {
    uidvalidity: u32,
    uid: u32,
    size: u32,
}

impl Vault {
    /// The draft of the account that is due first, if there is anything to do about one.
    fn next_draft(&self, account: &str) -> Result<Option<Draft>> {
        let db = self.db();
        let mut all = db.prepare_cached(
            "SELECT draft, version, message_id, ended, putting, putting_uidvalidity, putting_floor, there,
                 cleaned, at, put_at, length(raw), hurry, not_before
             FROM drafts WHERE account = ?1 AND NOT (ended = 1 AND cleaned = -1)",
        )?;
        let mut first: Option<Draft> = None;
        for d in all.query_map(params![account], draft)? {
            let d = d?;
            if d.due != i64::MAX && first.as_ref().is_none_or(|f| d.due < f.due) {
                first = Some(d);
            }
        }
        Ok(first)
    }

    /// In how many ms one is due; none: when one is given.
    pub(super) fn draft_due(&self, account: &str) -> Result<Option<u64>> {
        Ok(self
            .next_draft(account)?
            .map(|d| u64::try_from(d.due - now()).unwrap_or(0)))
    }

    pub(super) fn folder_for(&self, account: &str, role: &str) -> Result<Option<String>> {
        Ok(self
            .db()
            .query_row(
                "SELECT name FROM listed_folders WHERE account = ?1 AND role = ?2 AND selectable = 1
                 ORDER BY name LIMIT 1",
                params![account, role],
                |r| r.get(0),
            )
            .optional()?)
    }

    /// Whether the archive leaves this message out: a version of a letter that is still being written, or that was
    /// written on. Its last one, once it is over, is mail as any other, to be found in Trash; and so is one that
    /// he changed elsewhere, or put in another folder.
    pub(super) fn is_draft_version(
        &self,
        account: &str,
        folder: &str,
        (uidvalidity, uid): (u32, u32),
        (message_id, size): (&str, u32),
    ) -> Result<bool> {
        Ok(self
            .db()
            .prepare_cached(
                "SELECT EXISTS (SELECT 1 FROM draft_versions v
                     JOIN drafts d ON d.draft = v.draft AND d.account = ?1
                     JOIN listed_folders f ON f.account = ?1 AND f.name = ?2
                     WHERE v.message_id = ?5 AND v.size = ?6 AND (d.ended = 0 OR v.version < d.version)
                         AND (f.role = 'trash'
                             OR f.role = 'drafts' AND (v.uid = 0 OR v.uid = ?4 AND v.uidvalidity = ?3)))",
            )?
            .query_row(
                params![account, folder, uidvalidity, uid, message_id, size],
                |r| r.get(0),
            )?)
    }

    /// Whether the folder may have messages that [`Self::is_draft_version`] leaves out.
    pub(super) fn leaves_versions_out(&self, account: &str, folder: &str) -> Result<bool> {
        Ok(self
            .db()
            .prepare_cached(
                "SELECT EXISTS (SELECT 1 FROM listed_folders WHERE account = ?1 AND name = ?2 AND role IN ('drafts', 'trash'))
                     AND EXISTS (SELECT 1 FROM draft_versions v JOIN drafts d ON d.draft = v.draft WHERE d.account = ?1)",
            )?
            .query_row(params![account, folder], |r| r.get(0))?)
    }

    /// Whether it is in Drafts, or was a draft put from here.
    pub(super) fn is_draft(&self, account: &str, folder: &str, message_id: &str) -> Result<bool> {
        Ok(self
            .db()
            .prepare_cached(
                "SELECT EXISTS (SELECT 1 FROM listed_folders WHERE account = ?1 AND name = ?2 AND role = 'drafts')
                     OR EXISTS (SELECT 1 FROM draft_versions WHERE message_id = ?3)",
            )?
            .query_row(params![account, folder, message_id], |r| r.get(0))?)
    }

    /// The server is about to be given `d`: on the disk before it is. Its bytes; none when there is a newer one.
    fn putting(&self, d: &Draft, uidvalidity: u32, floor: u32) -> Result<Option<Vec<u8>>> {
        let mut db = self.db();
        let tx = db.transaction()?;
        let raw: Option<Vec<u8>> = tx
            .query_row(
                "UPDATE drafts SET putting = version, putting_uidvalidity = ?3, putting_floor = ?4
                 WHERE draft = ?1 AND version = ?2 AND ended = 0 RETURNING raw",
                params![d.key, d.version, uidvalidity, floor],
                |r| r.get(0),
            )
            .optional()?;
        if let Some(raw) = &raw {
            tx.execute(
                "INSERT OR IGNORE INTO draft_versions (message_id, draft, version, size) VALUES (?1, ?2, ?3, ?4)",
                params![d.message_id, d.key, d.version, i64::try_from(raw.len())?],
            )?;
        }
        tx.commit()?;
        Ok(raw)
    }

    /// The version that was being put is in the mailbox, or it isn't.
    fn put_done(&self, d: &Draft, there: Option<There>) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        if let Some(at) = there {
            tx.execute(
                "UPDATE draft_versions SET size = ?3, uidvalidity = ?4, uid = ?5 WHERE draft = ?1 AND version = ?2",
                params![d.key, d.putting, at.size, at.uidvalidity, at.uid],
            )?;
        }
        tx.execute(
            "UPDATE drafts SET there = CASE WHEN ?2 THEN putting ELSE there END, putting = 0,
                 put_at = CASE WHEN ?2 THEN ?3 ELSE put_at END, why = '' WHERE draft = ?1",
            params![d.key, there.is_some(), now()],
        )?;
        tx.commit()?;
        Ok(())
    }

    /// The versions of `d` that aren't to be in Drafts, the newest first; their number is 0 where none was seen there.
    fn superseded(&self, d: &Draft) -> Result<Vec<(String, There)>> {
        let db = self.db();
        let mut all = db.prepare_cached(
            "SELECT message_id, size, uidvalidity, uid FROM draft_versions WHERE draft = ?1 AND (?2 OR version != ?3)
             ORDER BY version DESC LIMIT ?4",
        )?;
        Ok(all
            .query_map(params![d.key, d.ended, d.there, LATE as i64], |r| {
                let there = There {
                    size: r.get(1)?,
                    uidvalidity: r.get(2)?,
                    uid: r.get(3)?,
                };
                Ok((r.get(0)?, there))
            })?
            .collect::<rusqlite::Result<_>>()?)
    }

    fn cleaned(&self, account: &str, d: &Draft) -> Result<()> {
        let (drafts, trash) = (
            self.folder_for(account, "drafts")?,
            self.folder_for(account, "trash")?,
        );
        let mut db = self.db();
        let tx = db.transaction()?;
        tx.execute(
            "UPDATE drafts SET cleaned = CASE WHEN ended = 1 AND ?3 THEN -1 ELSE ?2 END WHERE draft = ?1",
            params![d.key, d.there, d.ended],
        )?;
        if d.ended {
            // Its last version is mail like any other now, and he sent or saved it: both are listed at once.
            for folder in [drafts, trash].iter().flatten() {
                super::wishes::to_look(&tx, account, folder)?;
            }
        }
        tx.commit()?;
        Ok(())
    }

    fn draft_not_put(&self, d: &Draft, why: &str) -> Result<()> {
        self.db().execute(
            "UPDATE drafts SET why = ?2, not_before = ?3 WHERE draft = ?1",
            params![d.key, text::one_line(why, 300), now() + AGAIN_MS],
        )?;
        Ok(())
    }
}

/// The version being put, if the server has it: its number there and its size. One that came twice, the first try's having come
/// late, is once in Drafts after.
async fn found(
    session: &mut imap::Session,
    id: &str,
    floor: u32,
    trash: &str,
) -> Result<Option<(u32, u32)>> {
    let all = imap::search(
        session,
        &format!("UID {}:* HEADER Message-ID \"<{id}>\"", floor.max(1)),
    )
    .await?;
    let mut here: Vec<(u32, u32)> = imap::headers(session, &all)
        .await?
        .into_iter()
        .filter(|h| h.uid >= floor && h.summary.message_id == id)
        .map(|h| (h.uid, h.size))
        .collect();
    here.sort_unstable();
    let Some((uid, size)) = here.pop() else {
        return Ok(None);
    };
    let twice: Vec<u32> = here
        .iter()
        .filter(|(_, other)| *other == size)
        .map(|(uid, _)| *uid)
        .collect();
    if !twice.is_empty() {
        imap::move_in_one_step(session, &twice, trash).await?;
    }
    Ok(Some((uid, size)))
}

async fn at_server(
    vault: &Vault,
    session: &mut imap::Session,
    caps: Caps,
    account: &str,
    d: &mut Draft,
) -> Result<()> {
    if d.ended && d.putting == 0 && vault.superseded(d)?.is_empty() {
        return vault.cleaned(account, d); // the mailbox never had it
    }
    let (Some(folder), Some(trash)) = (
        vault.folder_for(account, "drafts")?,
        vault.folder_for(account, "trash")?,
    ) else {
        bail!(Said("the mailbox has no Drafts folder, or no Trash".into()));
    };
    if !caps.move_ {
        // The version before couldn't go, so they would pile up.
        bail!(Said(
            "this server can't move a message in one step, so the draft stays here".into()
        ));
    }
    let to_put = !d.ended && d.version > d.there;
    let mut next = (0, 0);
    if to_put {
        next = imap::uid_next(session, &folder).await?;
        if next.0 == 0 || next.1 == 0 {
            bail!(Said("the server doesn't say where a draft would go".into()));
        }
    }
    let selected = imap::select(session, &folder).await?;
    let at = |(uid, size)| There {
        uidvalidity: selected.uidvalidity,
        uid,
        size,
    };
    if d.putting != 0 {
        let id = (vault.db())
            .query_row(
                "SELECT message_id FROM draft_versions WHERE draft = ?1 AND version = ?2",
                params![d.key, d.putting],
                |r| r.get::<_, String>(0),
            )
            .optional()?;
        // The folder made again since: its numbers begin anew.
        let floor = if selected.uidvalidity == d.putting_uidvalidity {
            d.putting_floor
        } else {
            1
        };
        let there = match id {
            Some(id) => found(session, &id, floor, &trash).await?,
            None => None,
        };
        vault.put_done(d, there.map(at))?;
        if there.is_some() {
            d.there = d.putting;
        }
        d.putting = 0;
    }
    if to_put && d.version > d.there {
        let Some(raw) = vault.putting(d, next.0, next.1)? else {
            return Ok(()); // written on, or over, meanwhile: the next turn's
        };
        d.putting = d.version;
        let flags = Flags {
            seen: true,
            draft: true,
            ..Default::default()
        };
        imap::append(session, &folder, &raw, flags).await?;
        imap::select(session, &folder).await?; // as it is with this one
        let there = found(session, &d.message_id, next.1, &trash).await?;
        if there.is_none() {
            bail!("a draft that was put isn't there yet");
        }
        vault.put_done(d, there.map(at))?;
        d.there = d.version;
    }
    // The new one is there: now the ones before it go, or all of them when it is over.
    let gone = vault.superseded(d)?;
    if !gone.is_empty() {
        let seen = |v: &There| v.uid != 0 && v.uidvalidity == selected.uidvalidity;
        let uids: Vec<u32> = (gone.iter())
            .filter(|(_, v)| seen(v))
            .map(|(_, v)| v.uid)
            .collect();
        let mut here: Vec<u32> = imap::headers(session, &uids)
            .await?
            .into_iter()
            .filter(|h| {
                gone.iter().any(|(id, v)| {
                    seen(v) && v.uid == h.uid && v.size == h.size && *id == h.summary.message_id
                })
            })
            .map(|h| h.uid)
            .collect();
        // Those that weren't seen to come, but may have since.
        let late: Vec<(String, u32)> = (gone.iter())
            .filter(|(_, v)| v.uid == 0)
            .map(|(id, v)| (id.clone(), v.size))
            .collect();
        here.extend(imap::find_moved(session, &late, 1).await?);
        here.sort_unstable();
        here.dedup();
        if !here.is_empty() {
            imap::move_in_one_step(session, &here, &trash).await?;
        }
    }
    vault.cleaned(account, d)
}

/// The next draft that is due, made in the mailbox as it is here: false when none is. In the account's turn.
pub(super) async fn make_next(
    vault: &Vault,
    session: &mut imap::Session,
    caps: Caps,
    creds: &Credentials,
) -> Result<bool> {
    let account = creds.account().id();
    let Some(mut d) = vault.next_draft(&account)?.filter(|d| d.due <= now()) else {
        return Ok(false);
    };
    match at_server(vault, session, caps, &account, &mut d).await {
        Err(e) if e.is::<Said>() => {
            let why = e.downcast_ref::<Said>().map_or("", |s| s.0.as_str());
            vault.draft_not_put(&d, why)?;
        }
        other => other?,
    }
    Ok(true)
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::super::vault::{FILE, Key};
    use super::super::wishes;
    use super::*;

    #[test]
    fn what_another_window_wrote_is_never_overwritten_nor_thrown_away() {
        let dir = std::env::temp_dir().join(format!("tuimail-drafts-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let vault =
            Vault::open(&dir.join(FILE), &Key::from_hex(&"56".repeat(32)).unwrap()).unwrap();
        vault
            .db()
            .execute(
                "INSERT INTO listed_folders (account, name, shown, role, selectable) VALUES ('a', 'Drafts', 'Drafts', 'drafts', 1)",
                [],
            )
            .unwrap();
        let mut n = 0;
        let mut tell = |name: &str, over: i64, words: &str| {
            n += 1;
            let raw = format!("Message-ID: <v{n}@example.com>\r\n\r\n{words}\r\n");
            let body = json!({"once": format!("the-key-of-call-{n:04}"), "account": "a",
                "key": "0123456789abcdef", "over": over, "raw": STANDARD.encode(raw)});
            let answer = wishes::change(&vault, name, body.to_string().as_bytes());
            let answer = answer.ok().expect("an answer");
            let said = answer["refused"] == json!("");
            (answer["version"].as_i64().unwrap(), said)
        };
        assert_eq!(tell("put-draft", 0, "Dear Bob"), (1, true));
        assert_eq!(tell("put-draft", 1, "Dear Bob, the boat"), (2, true));
        // A window that is behind, or that thinks it new: neither replaces it nor ends it.
        assert_eq!(tell("put-draft", 1, "old"), (2, false));
        assert_eq!(tell("put-draft", 0, "new"), (2, false));
        assert_eq!(tell("end-draft", 1, ""), (2, false));
        let kept = read(&vault.db(), "a", Some(("0123456789abcdef", 0)))
            .ok()
            .unwrap();
        let raw = STANDARD.decode(kept["drafts"][0]["raw"].as_str().unwrap());
        assert!(
            String::from_utf8(raw.unwrap())
                .unwrap()
                .contains("the boat")
        );
        // Over is over: a late write doesn't bring it back.
        assert_eq!(tell("end-draft", 2, ""), (2, true));
        assert_eq!(tell("put-draft", 2, "late"), (2, false));
        assert_eq!(
            read(&vault.db(), "a", None).ok().unwrap(),
            json!({"drafts": []})
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_letter_taken_by_another_window_loses_the_words_of_neither() {
        let dir = std::env::temp_dir().join(format!("tuimail-taken-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let vault =
            Vault::open(&dir.join(FILE), &Key::from_hex(&"57".repeat(32)).unwrap()).unwrap();
        vault
            .db()
            .execute(
                "INSERT INTO listed_folders (account, name, shown, role, selectable) VALUES ('a', 'Drafts', 'Drafts', 'drafts', 1)",
                [],
            )
            .unwrap();
        let (first, second, third) = (
            "window-one-000001",
            "window-two-000002",
            "window-three-0003",
        );
        let mut n = 0;
        let mut give = |key: &str, takes: &str, over: i64, words: &str| {
            n += 1;
            let raw = format!("Message-ID: <t{n}@example.com>\r\n\r\n{words}\r\n");
            let body = json!({"once": format!("the-key-of-call-{n:04}"), "account": "a", "takes": takes,
                "key": key, "over": over, "raw": STANDARD.encode(raw)});
            let answer = wishes::change(&vault, "put-draft", body.to_string().as_bytes());
            let answer = answer.ok().expect("an answer");
            let said = answer["refused"] == json!("");
            (answer["version"].as_i64().unwrap(), said)
        };
        assert_eq!(give(first, "", 0, "one"), (1, true));
        assert_eq!(give(first, "", 1, "one two"), (2, true));
        assert_eq!(give(second, first, 1, "from an older one"), (0, false));
        assert_eq!(give(second, first, 2, "one two three"), (3, true));
        // Asked again as the answer was lost: it learns that it has it.
        assert_eq!(give(second, first, 2, "one two three"), (3, false));
        // The window that had it writes over nothing, and nobody takes it by the old key.
        assert_eq!(give(first, "", 2, "one two, else"), (2, false));
        assert_eq!(give(third, first, 2, "third"), (0, false));
        let open = listed(&vault.db(), "a").unwrap();
        assert_eq!(open.len(), 1);
        let raw = raw_of(&vault.db(), "a", open[0].uid).unwrap().unwrap();
        assert!(String::from_utf8(raw).unwrap().contains("one two three"));
        let _ = std::fs::remove_dir_all(&dir);
    }
}
