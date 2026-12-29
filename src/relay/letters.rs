//! What ix's window gives to be sent, or to be put in a folder as he saves a draft, and a list's one click to
//! unsubscribe (`send`, with the fields of ix/tuimail's `Asked`): each done once.
//!
//! No program can promise that of SMTP: if the line breaks after the letter's end was given and before the
//! server's answer came, nobody knows whether it went. What is held here is: **never twice by itself, and
//! never lost without a word.**
//!
//! - **One letter, one number.** The window gives it as he sends, from [`FIRST`] on, before it asks. The same
//!   number with the same letter is the same letter, however often it is asked. The numbers of what he asked
//!   for before with no answer come along (`before`): each is over, or this one is refused, in the same step.
//! - **Begun is on the disk before the letter's end is given.** Until then every failure is harmless, as a
//!   server given no end sends nothing: it waits and is tried again.
//! - **One found begun is never sent again.** It is looked for in Sent by its Message-ID for [`UNSURE_FOR`]:
//!   there, it went; not there, he is told that it may have, and its text is kept.
//! - **One that waited is looked for in Sent first,** as the store may have been put back from a night's copy,
//!   in which it still waits.
//!
//! Off unless the session is started with `--sends on`. Nothing of a letter is logged.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use anyhow::{Context, Result, bail};
use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use rusqlite::{Connection, OptionalExtension, Row, params};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};

use super::calls::No;
use super::vault::Vault;
use crate::imap;
use crate::logfile::{self, Class};
use crate::secrets::Credentials;
use crate::store::Flags;
use crate::worker::{self, Endpoints};
use crate::{account, mail, text, unsubscribe};

pub const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS letters (
    n INTEGER PRIMARY KEY AUTOINCREMENT,
    id INTEGER NOT NULL UNIQUE,
    account TEXT NOT NULL,
    asked TEXT NOT NULL,
    hash BLOB NOT NULL,
    raw BLOB NOT NULL,
    state TEXT NOT NULL,
    why TEXT NOT NULL DEFAULT '',
    begun_at INTEGER NOT NULL DEFAULT 0,
    not_before INTEGER NOT NULL DEFAULT 0,
    tries INTEGER NOT NULL DEFAULT 0,
    ended_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS letters_by_state ON letters (account, state, n);
";

/// A letter's numbers: the window's own from here, and the copies' made here from [`OWN`] on.
pub const FIRST: i64 = 1_000_000_000;
const OWN: i64 = 1_500_000_000;
const END: i64 = 2_000_000_000;
/// The biggest question of `send`: a letter of 30 MB.
pub const MOST_ASKED: usize = 42 << 20;
const MOST_BYTES: usize = 30 << 20;
const MOST_RECIPIENTS: usize = 500;
/// How long one that may have gone is looked for.
const UNSURE_FOR: i64 = 10 * 60;
const LOOK_AGAIN: i64 = 15;
/// One that has waited so long is looked for before it is sent.
const LOOK_FIRST_AFTER: i64 = 2 * 60;
const WAIT: i64 = 30;
const WAIT_MOST: i64 = 10 * 60;
/// How long one that is done or over is known.
const ENDED_FOR: i64 = 40 * 24 * 3600;
const UNSURE: &str = "It may have been sent: the connection was lost as the server took it. Look in Sent before sending it again; its text is kept";
const UNSURE_CLICK: &str = "it may have been told: the connection was lost as it was";

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Asked {
    id: i64,
    account: String,
    at: i64,
    pc: String,
    who: String,
    kind: String,
    folder: String,
    uidvalidity: u32,
    uids: Vec<u32>,
    to: String,
    from: String,
    recipients: Vec<String>,
    message_id: String,
    draft: bool,
    draft_folder: String,
    draft_uidvalidity: u32,
    draft_uid: u32,
    link: String,
    subject: String,
}

#[derive(Deserialize)]
struct Before {
    #[serde(default)]
    account: String,
    #[serde(default)]
    id: i64,
    #[serde(default)]
    draft: bool,
}

struct Letter {
    n: i64,
    asked: Asked,
    state: String,
    begun_at: i64,
    tries: i64,
}

const LETTER: &str = "SELECT n, asked, state, begun_at, tries FROM letters";

fn letter(r: &Row) -> rusqlite::Result<Letter> {
    let asked: String = r.get(1)?;
    Ok(Letter {
        n: r.get(0)?,
        asked: serde_json::from_str(&asked).unwrap_or_default(),
        state: r.get(2)?,
        begun_at: r.get(3)?,
        tries: r.get(4)?,
    })
}

fn now() -> i64 {
    chrono::Utc::now().timestamp()
}

fn is_letter(id: i64) -> bool {
    (FIRST..END).contains(&id)
}

fn refused(why: &str) -> Value {
    json!({ "id": 0, "refused": why })
}

/// `send`: the letter kept, to be given to its server. Refused with a reason, nothing is changed.
pub(super) fn send(db: &Connection, asked: &Value) -> Result<Value, No> {
    let a: Asked = serde_json::from_value(asked["asked"].clone())
        .map_err(|_| No::Asked("what is asked isn't given right"))?;
    let before: Vec<Before> = match &asked["before"] {
        Value::Null => Vec::new(),
        given => serde_json::from_value(given.clone())
            .map_err(|_| No::Asked("what was asked before isn't given right"))?,
    };
    let raw = STANDARD
        .decode(asked["raw"].as_str().unwrap_or_default())
        .map_err(|_| No::Asked("the letter isn't given right"))?;
    if !(FIRST..OWN).contains(&a.id) {
        return Err(No::Asked("a letter is asked with a number of its own"));
    }
    let has: bool = db.query_row(
        "SELECT EXISTS (SELECT 1 FROM listed_folders WHERE account = ?1)",
        params![a.account],
        |r| r.get(0),
    )?;
    if !has {
        return Ok(refused("the cluster's tuimail doesn't have that account"));
    }
    match a.kind.as_str() {
        "send" => {
            if a.recipients.is_empty() || a.recipients.len() > MOST_RECIPIENTS {
                return Ok(refused("it has no recipients, or too many"));
            }
            if !std::iter::once(&a.from)
                .chain(&a.recipients)
                .all(|x| account::valid_address(x))
            {
                return Ok(refused("one of its addresses isn't an email address"));
            }
        }
        "append" => {}
        "unsubscribe" => {
            if unsubscribe::one_click_target(&a.link).is_none() {
                return Ok(refused("that link can't be told by one click"));
            }
        }
        _ => return Err(No::Asked("this isn't sent here")),
    }
    if a.kind != "unsubscribe" && (raw.is_empty() || raw.len() > MOST_BYTES) {
        return Ok(refused("it is empty, or over 30 MB"));
    }
    let hash = {
        let mut all = ring::digest::Context::new(&ring::digest::SHA256);
        for part in [
            a.account.as_bytes(),
            a.kind.as_bytes(),
            a.from.as_bytes(),
            a.recipients.join(" ").as_bytes(),
            a.link.as_bytes(),
        ] {
            all.update(part);
            all.update(b"\n");
        }
        all.update(&raw);
        all.finish()
    };
    let same: Option<(Vec<u8>, String)> = db
        .query_row(
            "SELECT hash, state FROM letters WHERE id = ?1",
            params![a.id],
            |r| Ok((r.get(0)?, r.get(1)?)),
        )
        .optional()?;
    match same {
        Some((_, state)) if state == "over" => {
            return Ok(refused(
                "you asked again since, and that is the one that counts",
            ));
        }
        Some((was, _)) if was == hash.as_ref() => {
            return Ok(json!({ "id": a.id, "refused": "" }));
        }
        Some(_) => return Ok(refused("another letter has its number: ask once more")),
        None => {}
    }
    if a.kind == "unsubscribe" {
        let of: Option<(i64, String)> = db
            .query_row(
                "SELECT id, state FROM letters WHERE account = ?1 AND state IN ('waiting', 'begun', 'failed')
                     AND asked ->> 'kind' = 'unsubscribe' AND asked ->> 'link' = ?2 LIMIT 1",
                params![a.account, a.link],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .optional()?;
        match of {
            Some((_, state)) if state == "failed" => {
                return Ok(refused(
                    "it was asked before, and may have been done: E lists it, and it can be taken off there first",
                ));
            }
            Some((id, _)) => return Ok(json!({ "id": id, "refused": "" })),
            None => {}
        }
    }
    // From the last one back, as each took the place of those before it.
    for b in before.iter().rev() {
        let was = db
            .query_row(&format!("{LETTER} WHERE id = ?1"), params![b.id], letter)
            .optional()?;
        let Some(was) = was else { continue }; // it never came, and won't be taken any more
        let why = match was.state.as_str() {
            "made" if a.kind == "send" && b.draft => break, // the draft was saved: that isn't sent
            "made" => "it was done the first time you asked, and isn't done twice",
            "begun" => "the first time you asked is on its way: E lists it",
            "failed" if was.begun_at != 0 => {
                "it may have gone the first time you asked. Look in Sent: if it isn't there, E lists it, to send it from there"
            }
            _ => break,
        };
        return Ok(refused(why));
    }
    for b in &before {
        if !(FIRST..OWN).contains(&b.id) {
            continue;
        }
        db.execute(
            "INSERT INTO letters (id, account, asked, hash, raw, state, ended_at) VALUES (?1, ?2, '{}', x'', x'', 'over', ?3)
             ON CONFLICT (id) DO UPDATE SET state = 'over', raw = x'', ended_at = excluded.ended_at
                 WHERE state IN ('waiting', 'failed') AND begun_at = 0",
            params![b.id, b.account, now()],
        )?;
    }
    db.execute(
        "INSERT INTO letters (id, account, asked, hash, raw, state) VALUES (?1, ?2, ?3, ?4, ?5, 'waiting')",
        params![a.id, a.account, serde_json::to_string(&a)?, hash.as_ref(), raw],
    )?;
    db.execute(
        "DELETE FROM letters WHERE state IN ('made', 'over', 'dropped') AND ended_at < ?1",
        params![now() - ENDED_FOR],
    )?;
    Ok(json!({ "id": a.id, "refused": "" }))
}

/// `set-asked` of a letter, by him: one that failed is off the list, one that waits is taken back, its text kept.
/// None: it is no letter's number.
pub(super) fn set_asked(db: &Connection, asked: &Value) -> Result<Option<Value>, No> {
    let id = asked["id"].as_i64().unwrap_or(0);
    if !is_letter(id) {
        return Ok(None);
    }
    let taken_back = asked["taken_back"].as_bool().unwrap_or(false);
    let state: Option<String> = db
        .query_row(
            "SELECT state FROM letters WHERE id = ?1 AND account = ?2",
            params![id, asked["account"].as_str().unwrap_or_default()],
            |r| r.get(0),
        )
        .optional()?;
    match state.as_deref() {
        Some("begun") => return Err(No::Asked("a server is being given it now")),
        Some("waiting") if taken_back => db.execute(
            "UPDATE letters SET state = 'failed', why = ?2 WHERE id = ?1 AND state = 'waiting'",
            params![
                id,
                text::one_line(asked["why"].as_str().unwrap_or_default(), 300)
            ],
        )?,
        Some("waiting" | "failed") if !taken_back => db.execute(
            "UPDATE letters SET state = 'dropped', raw = x'', ended_at = ?2 WHERE id = ?1",
            params![id, now()],
        )?,
        _ if taken_back => {
            return Err(No::Asked("it is done, or was taken off the list, already"));
        }
        _ => return Ok(Some(json!({ "gone": true }))),
    };
    Ok(Some(json!({ "gone": false })))
}

/// What waits, is begun or failed, as `asks` lists it.
pub(super) fn listed(db: &Connection, account: &str, to_make: bool) -> Result<Vec<Value>> {
    let mut all = db.prepare_cached(
        "SELECT id, account, asked, state, why, begun_at FROM letters
         WHERE (?1 = '' OR account = ?1) AND (state IN ('waiting', 'begun') OR (NOT ?2 AND state = 'failed'))
         ORDER BY n LIMIT 200",
    )?;
    let rows = all.query_map(params![account, to_make], |r| {
        let asked: String = r.get(2)?;
        let mut row: Value = serde_json::from_str(&asked).unwrap_or_default();
        row["id"] = json!(r.get::<_, i64>(0)?);
        row["account"] = json!(r.get::<_, String>(1)?);
        row["state"] = json!(r.get::<_, String>(3)?);
        row["why"] = json!(r.get::<_, String>(4)?);
        row["begun"] = json!(r.get::<_, i64>(5)?);
        Ok(row)
    })?;
    Ok(rows.collect::<rusqlite::Result<_>>()?)
}

/// The text of one that is still listed.
pub(super) fn raw_of(db: &Connection, account: &str, id: u32) -> Result<Option<Vec<u8>>> {
    Ok(db
        .query_row(
            "SELECT raw FROM letters WHERE id = ?1 AND account = ?2 AND state IN ('waiting', 'begun', 'failed')",
            params![id, account],
            |r| r.get(0),
        )
        .optional()?)
}

impl Vault {
    /// The next one to see to, and in how many seconds.
    fn next_letter(&self, account: &str) -> Result<Option<(Letter, i64)>> {
        let db = self.db();
        Ok(db
            .prepare_cached(
                "SELECT n, asked, state, begun_at, tries, not_before FROM letters
                 WHERE account = ?1 AND state IN ('waiting', 'begun') ORDER BY not_before, n LIMIT 1",
            )?
            .query_row(params![account], |r| {
                Ok((letter(r)?, (r.get::<_, i64>(5)? - now()).max(0)))
            })
            .optional()?)
    }

    fn letter_raw(&self, l: &Letter) -> Result<Vec<u8>> {
        Ok(self
            .db()
            .query_row("SELECT raw FROM letters WHERE n = ?1", params![l.n], |r| {
                r.get(0)
            })?)
    }

    /// The server is about to have it: on the disk before it has. False when he took it back.
    fn letter_begins(&self, l: &Letter) -> Result<bool> {
        Ok(self.db().execute(
            "UPDATE letters SET state = 'begun', begun_at = ?2 WHERE n = ?1 AND state = 'waiting'",
            params![l.n, now()],
        )? == 1)
    }

    /// It wasn't taken, for certain: it is tried again, later each time.
    fn letter_waits(&self, l: &Letter, why: &str) -> Result<()> {
        let wait = (WAIT << l.tries.min(5)).min(WAIT_MOST);
        self.db().execute(
            "UPDATE letters SET state = 'waiting', begun_at = 0, why = ?2, not_before = ?3, tries = tries + 1
             WHERE n = ?1 AND state IN ('waiting', 'begun')",
            params![l.n, text::one_line(why, 300), now() + wait],
        )?;
        Ok(())
    }

    /// It is looked for again in a moment.
    fn letter_looked_for(&self, l: &Letter) -> Result<()> {
        self.db().execute(
            "UPDATE letters SET not_before = ?2 WHERE n = ?1 AND state = 'begun'",
            params![l.n, now() + LOOK_AGAIN],
        )?;
        Ok(())
    }

    /// `unsure`: a server may have it all the same.
    fn letter_failed(&self, l: &Letter, why: &str, unsure: bool) -> Result<()> {
        self.db().execute(
            "UPDATE letters SET state = 'failed', why = ?2, begun_at = CASE WHEN ?3 THEN begun_at ELSE 0 END
             WHERE n = ?1 AND state IN ('waiting', 'begun')",
            params![l.n, text::one_line(why, 300), unsure],
        )?;
        Ok(())
    }

    /// It is done, and what follows from it is asked in the same step: the message it answers is marked so, the
    /// draft it stands for goes to Trash, and its copy is put where the server puts none itself.
    fn letter_made(&self, l: &Letter, copied: bool) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        let a = &l.asked;
        if a.kind == "send" && !a.to.is_empty() && !copied {
            let copy = Asked {
                kind: "append".into(),
                folder: a.to.clone(),
                account: a.account.clone(),
                at: a.at,
                pc: a.pc.clone(),
                who: a.who.clone(),
                message_id: a.message_id.clone(),
                subject: a.subject.clone(),
                ..Default::default()
            };
            tx.execute(
                "INSERT INTO letters (id, account, asked, hash, raw, state)
                 SELECT ?2 + n, account, ?3, x'', raw, 'waiting' FROM letters WHERE n = ?1",
                params![l.n, OWN, serde_json::to_string(&copy)?],
            )?;
        }
        tx.execute(
            "UPDATE letters SET state = 'made', why = '', raw = x'', ended_at = ?2 WHERE n = ?1",
            params![l.n, now()],
        )?;
        let wish = |asked: Value| -> Result<()> {
            // Refused, there is nothing to mark or to clear away any more.
            match super::wishes::ask(&tx, &json!({ "asked": asked })) {
                Ok(_) | Err(No::Asked(_)) => Ok(()),
                Err(No::Failed(e)) => Err(e),
            }
        };
        if a.kind == "send" && !a.folder.is_empty() && !a.uids.is_empty() {
            wish(
                json!({"account": a.account, "at": now(), "pc": a.pc, "who": a.who, "kind": "answered",
                "folder": a.folder, "uidvalidity": a.uidvalidity, "uids": a.uids, "on": true}),
            )?;
        }
        let folder = |role: &str| -> Result<Option<String>> {
            Ok(tx
                .query_row(
                    "SELECT name FROM listed_folders WHERE account = ?1 AND role = ?2 AND selectable = 1 ORDER BY name LIMIT 1",
                    params![a.account, role],
                    |r| r.get(0),
                )
                .optional()?)
        };
        if a.draft_uid != 0
            && let Some(trash) = folder("trash")?
        {
            wish(
                json!({"account": a.account, "at": now(), "pc": a.pc, "who": a.who, "kind": "move",
                "folder": a.draft_folder, "uidvalidity": a.draft_uidvalidity, "uids": [a.draft_uid], "to": trash}),
            )?;
        }
        let shows = match a.kind.as_str() {
            "send" => folder("sent")?,
            "append" => Some(a.folder.clone()).filter(|f| !f.is_empty()),
            _ => None,
        };
        if let Some(shows) = shows {
            super::wishes::to_look(&tx, &a.account, &shows)?;
        }
        tx.commit()?;
        drop(db);
        self.turns(&a.account).wake.notify_one();
        Ok(())
    }
}

#[cfg(test)]
impl Vault {
    /// So many seconds go by for the letters; what became of each: its state, and whether a server may have it.
    pub(crate) fn letters_after(&self, seconds: i64) -> Vec<(i64, String, bool)> {
        let db = self.db();
        db.execute(
            "UPDATE letters SET not_before = not_before - ?1, begun_at = max(0, begun_at - ?1)",
            params![seconds],
        )
        .unwrap();
        let mut all = db
            .prepare("SELECT id, state, begun_at != 0 FROM letters ORDER BY n")
            .unwrap();
        let rows = all
            .query_map([], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)))
            .unwrap();
        rows.map(Result::unwrap).collect()
    }
}

/// `raw` without its Bcc header: what is sent of the copy he keeps.
fn without_bcc(raw: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(raw.len());
    let mut bcc = false;
    let mut at = 0;
    while at < raw.len() {
        let end = raw[at..]
            .iter()
            .position(|b| *b == b'\n')
            .map_or(raw.len(), |i| at + i + 1);
        let line = &raw[at..end];
        if line == b"\r\n" || line == b"\n" {
            out.extend_from_slice(&raw[at..]);
            break;
        }
        let folded = matches!(line[0], b' ' | b'\t');
        bcc = if folded {
            bcc
        } else {
            line.get(..4)
                .is_some_and(|name| name.eq_ignore_ascii_case(b"bcc:"))
        };
        if !bcc {
            out.extend_from_slice(line);
        }
        at = end;
    }
    out
}

/// Whether the folder has the letter, but the draft it stands for.
async fn is_there(session: &mut imap::Session, folder: &str, a: &Asked) -> Result<bool> {
    if !mail::valid_id(&a.message_id) {
        return Ok(false);
    }
    let selected = imap::select(session, folder).await?;
    let some = imap::search(
        session,
        &format!("HEADER Message-ID \"<{}>\"", a.message_id),
    )
    .await?;
    let drafts =
        a.draft_uid != 0 && a.draft_folder == folder && a.draft_uidvalidity == selected.uidvalidity;
    Ok(imap::headers(session, &some)
        .await?
        .iter()
        .any(|h| h.summary.message_id == a.message_id && !(drafts && h.uid == a.draft_uid)))
}

/// Whether Sent has it. An error: it couldn't be looked for.
async fn is_sent(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
    a: &Asked,
) -> Result<bool> {
    let Some(sent) = vault.folder_for(&a.account, "sent")? else {
        return Ok(false);
    };
    let (mut session, _) = worker::imap_login(creds, &endpoints.incoming).await?;
    let there = is_there(&mut session, &sent, a).await;
    imap::logout(session).await;
    there
}

/// The server's own words where it said no.
fn said(e: &anyhow::Error) -> String {
    text::one_line(&format!("{e:#}"), 300)
}

async fn see_to_send(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
    l: &Letter,
) -> Result<()> {
    let a = &l.asked;
    let begun = l.state == "begun";
    if begun || now() - a.at > LOOK_FIRST_AFTER {
        if is_sent(vault, creds, endpoints, a).await? {
            return vault.letter_made(l, false);
        }
        if begun {
            return if now() - l.begun_at < UNSURE_FOR {
                vault.letter_looked_for(l)
            } else {
                vault.letter_failed(l, UNSURE, true)
            };
        }
    }
    let raw = without_bcc(&vault.letter_raw(l)?);
    let (ended, gone) = (AtomicBool::new(false), AtomicBool::new(false));
    let given = worker::send_ending(
        creds,
        &endpoints.smtp,
        &a.from,
        &a.recipients,
        &raw,
        &|| {
            let begins = vault.letter_begins(l)?;
            ended.store(begins, Ordering::Relaxed);
            gone.store(!begins, Ordering::Relaxed);
            Ok(begins)
        },
    )
    .await;
    if gone.load(Ordering::Relaxed) {
        return Ok(()); // he took it back
    }
    let Err(e) = given else {
        return vault.letter_made(l, false);
    };
    logfile::failed("sending", Some(creds.number()), &e);
    match logfile::class_of(&e) {
        // An answer to the letter's end, or to what came before it: it has it not.
        Class::Smtp(code) if code >= 500 => vault.letter_failed(l, &said(&e), false),
        Class::Smtp(_) => vault.letter_waits(l, &said(&e)),
        _ if ended.load(Ordering::Relaxed) => Ok(()), // begun: looked for from now on
        // A token that had just run out is had anew for the next try.
        Class::LoginRefused(_) if l.tries < 2 => vault.letter_waits(l, &said(&e)),
        Class::Timeout
        | Class::Io(..)
        | Class::ConnectionLost
        | Class::Tls("handshake")
        | Class::Protocol
        | Class::Http(_) => vault.letter_waits(l, &said(&e)),
        _ => vault.letter_failed(l, &said(&e), false),
    }
}

async fn see_to_append(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
    l: &Letter,
) -> Result<()> {
    let a = &l.asked;
    let folder = match a.folder.as_str() {
        "" => vault.folder_for(&a.account, if a.draft { "drafts" } else { "sent" })?,
        named => Some(named.to_string()),
    };
    let Some(folder) = folder else {
        return vault.letter_failed(l, "the mailbox has no folder for it", false);
    };
    let raw = vault.letter_raw(l)?;
    let (mut session, _) = worker::imap_login(creds, &endpoints.incoming).await?;
    let put: Result<bool> = async {
        // Found where it was put before the line was lost, or by the server itself.
        if is_there(&mut session, &folder, a).await? {
            return Ok(true);
        }
        if l.state != "begun" && !vault.letter_begins(l)? {
            return Ok(false); // he took it back
        }
        let flags = Flags {
            seen: true,
            draft: a.draft,
            ..Default::default()
        };
        imap::append(&mut session, &folder, &raw, flags).await?;
        Ok(true)
    }
    .await;
    match put {
        Ok(true) => {
            imap::logout(session).await;
            vault.letter_made(l, false)
        }
        Ok(false) => Ok(()),
        Err(e) if matches!(logfile::class_of(&e), Class::ServerRefused(_)) => {
            vault.letter_failed(l, &said(&e), false)
        }
        Err(e) => Err(e), // looked for before it is put again
    }
}

async fn see_to_click(vault: &Vault, l: &Letter) -> Result<()> {
    if l.state == "begun" {
        return vault.letter_failed(l, UNSURE_CLICK, true);
    }
    let target = unsubscribe::one_click_target(&l.asked.link).context("no link")?;
    if !vault.letter_begins(l)? {
        return Ok(());
    }
    match unsubscribe::one_click(&target).await {
        Ok(()) => vault.letter_made(l, false),
        Err(e) if matches!(logfile::class_of(&e), Class::Http(_)) => {
            vault.letter_failed(l, &said(&e), false)
        }
        Err(e) => vault.letter_failed(l, &said(&e), true),
    }
}

/// Sees to the account's next letter that is due: false when none is. An error: it couldn't be, and is later.
pub(crate) async fn see_to_next(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
) -> Result<bool> {
    let Some((l, 0)) = vault.next_letter(&creds.account().id())? else {
        return Ok(false);
    };
    match l.asked.kind.as_str() {
        "send" => see_to_send(vault, creds, endpoints, &l).await?,
        "append" => see_to_append(vault, creds, endpoints, &l).await?,
        "unsubscribe" => see_to_click(vault, &l).await?,
        _ => bail!("a letter of no kind"),
    }
    Ok(true)
}

/// Sends the account's letters from now on, each as it is asked: one sender for an account.
pub fn keep(
    vault: Arc<Vault>,
    creds: Credentials,
    endpoints: Endpoints,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let account = creds.account().id();
        let mut link = logfile::Link::new(creds.number());
        let mut again = Duration::from_secs(5);
        loop {
            match see_to_next(&vault, &creds, &endpoints).await {
                Ok(true) => {
                    link.back();
                    again = Duration::from_secs(5);
                }
                Ok(false) => {
                    let due = match vault.next_letter(&account) {
                        Ok(Some((_, due))) => Duration::from_secs(due.unsigned_abs().max(1)),
                        _ => Duration::from_secs(3600),
                    };
                    let turns = vault.turns(&account);
                    let _ = tokio::time::timeout(due, turns.post.notified()).await;
                }
                Err(e) => {
                    link.failed("seeing to a letter", &e);
                    tokio::time::sleep(again).await;
                    again = (again * 2).min(Duration::from_secs(60));
                }
            }
        }
    })
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::super::vault::{FILE, Key};
    use super::*;

    /// What he asks for again after no answer is never two letters: the one before is over, or this one is refused.
    #[test]
    fn a_letter_asked_for_again_is_never_two() {
        let dir = std::env::temp_dir().join(format!("tuimail-letters-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let vault =
            Vault::open(&dir.join(FILE), &Key::from_hex(&"78".repeat(32)).unwrap()).unwrap();
        vault
            .db()
            .execute(
                "INSERT INTO listed_folders (account, name, shown, role, selectable) VALUES ('a', 'Sent', 'Sent', 'sent', 1)",
                [],
            )
            .unwrap();
        let ask = |id: i64, words: &str, before: &[i64]| {
            let before: Vec<Value> = before
                .iter()
                .map(|id| json!({"account": "a", "id": id}))
                .collect();
            let asked = json!({"asked": {"id": id, "account": "a", "at": now(), "kind": "send", "from": "me@example.org",
                "recipients": ["ann@example.org"], "message_id": "x@example.org"},
                "raw": STANDARD.encode(words), "before": before});
            match send(&vault.db(), &asked) {
                Ok(got) => got["refused"] == "",
                Err(_) => panic!("not asked right"),
            }
        };
        let due = || {
            let db = vault.db();
            db.query_row(
                "SELECT count(*) FROM letters WHERE state IN ('waiting', 'begun')",
                [],
                |r| r.get::<_, i64>(0),
            )
            .unwrap()
        };
        let next = || vault.next_letter("a").unwrap().unwrap().0;
        let (one, two, three, four) = (FIRST + 1, FIRST + 2, FIRST + 3, FIRST + 4);
        assert!(ask(one, "Hi", &[]) && ask(one, "Hi", &[]));
        assert!(!ask(one, "Ho", &[])); // another letter by its number
        assert!(ask(two, "Hi", &[one])); // in its place, and the first is late
        assert!(!ask(one, "Hi", &[]));
        assert_eq!(due(), 1);
        assert!(vault.letter_begins(&next()).unwrap());
        assert!(!ask(three, "Hi", &[one, two])); // it is on its way
        assert!(
            set_asked(
                &vault.db(),
                &json!({"id": two, "account": "a", "given_up": true})
            )
            .is_err()
        );
        vault.letter_made(&next(), true).unwrap();
        assert!(!ask(three, "Hi", &[one, two])); // it went
        assert_eq!(due(), 0);
        // One nobody ever heard of doesn't come any more either.
        assert!(ask(four, "Hi", &[three]) && !ask(three, "Hi", &[]));
        assert_eq!(due(), 1);
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
