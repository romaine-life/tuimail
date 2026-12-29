//! What ix's mail window changes, by the same calls as those it reads by (`calls.rs`), with the names and
//! the fields of ix/tuimail's `gen/tuimail/calls.proto`: read, star, answered, a tag, a move, a move back.
//! Each is a wish: kept in the store and shown at once, then made at the mail server in the order it was
//! asked, however often the connection is lost or the program ends in between.
//!
//! What may never happen, and why it can't:
//!
//! - **Mail deleted for good.** There is no wish for it. To delete is to move to Trash. Nothing here marks a
//!   message deleted or expunges a folder; a server that can't move in one step (RFC 6851) is told no move,
//!   as the way round, a copy and a delete, could be cut off between the two.
//! - **The wrong message changed.** A wish names its folder's UIDVALIDITY, never 0, and the server's must be
//!   the same as it is made: else the numbers mean other messages, and it fails.
//! - **Done twice.** Every changing call has a key of the asker's (`once`). Its answer is kept with what it
//!   changed, in one transaction: the same key again is given that answer, and nothing is done.
//! - **A move that can't be undone.** Where a move puts its messages (the folder's UIDNEXT before it) is on
//!   the disk before the server is asked, and stays the same when it is asked again: a move that was cut off
//!   after the server made it is still found by its undo.
//!
//! Off unless the session is started with `--changes on`, and then only a token for audience
//! `tuimail-change` opens the changing calls. Nothing of a wish is logged.

use std::collections::HashSet;
use std::sync::Arc;
use std::time::Duration;

use anyhow::{Result, bail};
use rusqlite::{Connection, OptionalExtension, Row, TransactionBehavior, params};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};

use super::archive;
use super::calls::No;
use super::vault::Vault;
use crate::imap::{self, Caps, FlagKind, Said};
use crate::secrets::Credentials;
use crate::worker::{self, Endpoints};
use crate::{logfile, tags, text};

pub const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS wishes (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    account TEXT NOT NULL,
    kind TEXT NOT NULL,
    folder TEXT NOT NULL,
    uidvalidity INTEGER NOT NULL,
    uids TEXT NOT NULL,
    moved TEXT NOT NULL,
    goes_to TEXT NOT NULL,
    tag TEXT NOT NULL,
    turned_on INTEGER NOT NULL,
    at INTEGER NOT NULL,
    pc TEXT NOT NULL,
    who TEXT NOT NULL,
    state TEXT NOT NULL,
    why TEXT NOT NULL DEFAULT '',
    begun_at INTEGER NOT NULL DEFAULT 0,
    ended_at INTEGER NOT NULL DEFAULT 0,
    tries INTEGER NOT NULL DEFAULT 0,
    to_uidvalidity INTEGER NOT NULL DEFAULT 0,
    floor INTEGER NOT NULL DEFAULT 0,
    before TEXT NOT NULL DEFAULT '[]'
);
CREATE INDEX IF NOT EXISTS wishes_by_state ON wishes (account, state, id);
CREATE TABLE IF NOT EXISTS looks (
    account TEXT NOT NULL,
    folder TEXT NOT NULL,
    tries INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (account, folder)
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS changes (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    at INTEGER NOT NULL,
    undone INTEGER NOT NULL,
    change TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS once_answers (
    once TEXT PRIMARY KEY,
    asked BLOB NOT NULL,
    answer TEXT NOT NULL,
    at INTEGER NOT NULL
);
";

/// The changing calls.
pub const CALLS: [&str; 7] = [
    "ask",
    "set-asked",
    "add-change",
    "edit-changes",
    "put-draft",
    "end-draft",
    "send",
];
/// The biggest question of theirs: a change can name thousands of messages.
pub const MOST_ASKED: usize = 4 << 20;
/// Messages one wish is of, at most.
const MOST_MESSAGES: usize = 500;
/// How long a change can be undone, and how many there are at most: ix's own numbers.
const CHANGES_FOR: i64 = 30 * 24 * 3600;
const MOST_CHANGES: i64 = 1000;
/// Wishes and answers stay longer than any change that could need them.
const ENDED_FOR: i64 = 40 * 24 * 3600;
/// How often a connection may be lost over one wish before it is given up.
const TRIES: u32 = 5;
const WAIT: Duration = Duration::from_secs(5);
const WAIT_MOST: Duration = Duration::from_secs(5 * 60);
/// About what a server sends for one message's header, for the day's count.
const HEADER_BYTES: usize = 2 << 10;

const OPEN: &str = "state IN ('waiting', 'begun')";

fn now() -> i64 {
    chrono::Utc::now().timestamp()
}

#[derive(Clone, Default, Deserialize, Serialize)]
#[serde(default)]
struct Moved {
    message_id: String,
    size: u32,
}

/// What is asked, as ix's window gives it (`Asked`): the fields a change has.
#[derive(Default, Deserialize)]
#[serde(default)]
struct Asked {
    account: String,
    at: i64,
    pc: String,
    who: String,
    kind: String,
    folder: String,
    uidvalidity: u32,
    uids: Vec<u32>,
    to: String,
    tag: String,
    on: bool,
    moved: Vec<Moved>,
    floor: u32,
}

/// A wish as it is kept.
pub(super) struct Wish {
    id: i64,
    account: String,
    kind: String,
    folder: String,
    uidvalidity: u32,
    uids: Vec<u32>,
    moved: Vec<Moved>,
    to: String,
    tag: String,
    on: bool,
    tries: u32,
    to_uidvalidity: u32,
    floor: u32,
    before: String,
}

const WISH: &str =
    "SELECT id, account, kind, folder, uidvalidity, uids, moved, goes_to, tag, turned_on, tries,
     to_uidvalidity, floor, before FROM wishes";

fn wish(r: &Row) -> rusqlite::Result<Wish> {
    let uids: String = r.get(5)?;
    let moved: String = r.get(6)?;
    Ok(Wish {
        id: r.get(0)?,
        account: r.get(1)?,
        kind: r.get(2)?,
        folder: r.get(3)?,
        uidvalidity: r.get(4)?,
        uids: serde_json::from_str(&uids).unwrap_or_default(),
        moved: serde_json::from_str(&moved).unwrap_or_default(),
        to: r.get(7)?,
        tag: r.get(8)?,
        on: r.get(9)?,
        tries: r.get(10)?,
        to_uidvalidity: r.get(11)?,
        floor: r.get(12)?,
        before: r.get(13)?,
    })
}

/// A message's row in its folder's list, as it was before a wish was shown on it.
#[derive(Deserialize, Serialize)]
struct Before {
    uid: u32,
    message: i64,
    date: i64,
    seen: bool,
    flagged: bool,
    answered: bool,
    draft: bool,
    tags: String,
}

fn rows(db: &Connection, w: &Wish) -> Result<Vec<Before>> {
    let mut one = db.prepare_cached(
        "SELECT uid, message, date, seen, flagged, answered, draft, tags FROM listed
         WHERE account = ?1 AND folder = ?2 AND uid = ?3",
    )?;
    let mut out = Vec::new();
    for uid in &w.uids {
        out.extend(
            one.query_row(params![w.account, w.folder, uid], |r| {
                Ok(Before {
                    uid: r.get(0)?,
                    message: r.get(1)?,
                    date: r.get(2)?,
                    seen: r.get(3)?,
                    flagged: r.get(4)?,
                    answered: r.get(5)?,
                    draft: r.get(6)?,
                    tags: r.get(7)?,
                })
            })
            .optional()?,
        );
    }
    Ok(out)
}

fn with_tag(all: &str, tag: &str, on: bool) -> String {
    let mut tags: Vec<&str> = all.split_whitespace().filter(|t| *t != tag).collect();
    if on {
        tags.push(tag);
        tags.sort_unstable();
    }
    tags.join(" ")
}

/// Shows the wish in the lists before the server has made it.
fn show(db: &Connection, w: &Wish) -> Result<()> {
    let column = match w.kind.as_str() {
        "move" => {
            let mut away = db.prepare_cached(
                "DELETE FROM listed WHERE account = ?1 AND folder = ?2 AND uid = ?3",
            )?;
            for uid in &w.uids {
                away.execute(params![w.account, w.folder, uid])?;
            }
            return Ok(());
        }
        "tag" => {
            for row in rows(db, w)? {
                db.execute(
                    "UPDATE listed SET tags = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3",
                    params![
                        w.account,
                        w.folder,
                        row.uid,
                        with_tag(&row.tags, &w.tag, w.on)
                    ],
                )?;
            }
            return Ok(());
        }
        "seen" => "seen",
        "flagged" => "flagged",
        "answered" => "answered",
        _ => return Ok(()), // a move back shows once it is made
    };
    let mut set = db.prepare_cached(&format!(
        "UPDATE listed SET {column} = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3"
    ))?;
    for uid in &w.uids {
        set.execute(params![w.account, w.folder, uid, w.on])?;
    }
    Ok(())
}

/// The lists as they were before the wish, which isn't made; the wishes after it that still wait stay shown.
fn unshow(db: &Connection, w: &Wish) -> Result<()> {
    let before: Vec<Before> = serde_json::from_str(&w.before).unwrap_or_default();
    for b in &before {
        match w.kind.as_str() {
            "move" => db.execute(
                "INSERT OR IGNORE INTO listed (account, folder, uid, message, date, seen, flagged, answered, draft, tags)
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                params![
                    w.account, w.folder, b.uid, b.message, b.date, b.seen, b.flagged, b.answered, b.draft, b.tags
                ],
            )?,
            "tag" => db.execute(
                "UPDATE listed SET tags = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3",
                params![w.account, w.folder, b.uid, b.tags],
            )?,
            "seen" | "flagged" | "answered" => db.execute(
                &format!("UPDATE listed SET {} = ?4 WHERE account = ?1 AND folder = ?2 AND uid = ?3", w.kind),
                params![
                    w.account,
                    w.folder,
                    b.uid,
                    match w.kind.as_str() {
                        "seen" => b.seen,
                        "flagged" => b.flagged,
                        _ => b.answered,
                    }
                ],
            )?,
            _ => 0,
        };
    }
    let mut later = db.prepare_cached(&format!(
        "{WISH} WHERE account = ?1 AND folder = ?2 AND id > ?3 AND {OPEN} ORDER BY id"
    ))?;
    for next in later.query_map(params![w.account, w.folder, w.id], wish)? {
        show(db, &next?)?;
    }
    Ok(())
}

/// The messages of the folder that a wish still to be made names: what a look at the server sees of them is
/// from before it.
pub(super) fn named(db: &Connection, account: &str, folder: &str) -> Result<HashSet<u32>> {
    let mut open = db.prepare_cached(&format!(
        "SELECT uids FROM wishes WHERE account = ?1 AND folder = ?2 AND {OPEN}"
    ))?;
    let mut out = HashSet::new();
    for uids in open.query_map(params![account, folder], |r| r.get::<_, String>(0))? {
        out.extend(serde_json::from_str::<Vec<u32>>(&uids?).unwrap_or_default());
    }
    Ok(out)
}

fn refused(why: &str) -> Value {
    json!({ "id": 0, "refused": why })
}

/// `ask`: a wish kept and shown. Kind "look" is none: the folder is only looked at now, as ix itself put a
/// letter in it.
pub(super) fn ask(db: &Connection, asked: &Value) -> Result<Value, No> {
    let mut a: Asked = serde_json::from_value(asked["asked"].clone())
        .map_err(|_| No::Asked("what is asked isn't given right"))?;
    if a.kind == "look" {
        let there: bool = db.query_row(
            "SELECT EXISTS (SELECT 1 FROM listed_folders WHERE account = ?1 AND name = ?2 AND selectable = 1)",
            params![a.account, a.folder],
            |r| r.get(0),
        )?;
        if !there {
            return Ok(refused("that folder isn't there"));
        }
        to_look(db, &a.account, &a.folder)?;
        return Ok(json!({ "id": 0, "refused": "" }));
    }
    a.uids.sort_unstable();
    a.uids.dedup();
    let (many, back) = match a.kind.as_str() {
        "seen" | "flagged" | "answered" | "tag" | "move" => (a.uids.len(), false),
        "move back" => (a.moved.len(), true),
        // Sending, drafts and deleting for good among them.
        _ => return Err(No::Asked("that isn't done here")),
    };
    if many == 0 || many > MOST_MESSAGES || a.uids.first() == Some(&0) {
        return Err(No::Asked("one ask is of 1 to 500 messages"));
    }
    if a.uids.last() >= Some(&super::drafts::FIRST) {
        return Ok(refused(
            "a letter that is still being written is changed in the window that writes it: open it there",
        ));
    }
    let folder = |name: &str| -> Result<Option<(u32, bool)>> {
        Ok(db
            .query_row(
                "SELECT uidvalidity, selectable FROM listed_folders WHERE account = ?1 AND name = ?2",
                params![a.account, name],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .optional()?)
    };
    let Some((uidvalidity, true)) = folder(&a.folder)? else {
        return Ok(refused("that folder isn't there"));
    };
    if a.uidvalidity == 0 || uidvalidity != a.uidvalidity {
        return Ok(refused(
            "the folder was made again on the server, so its messages changed",
        ));
    }
    if a.kind == "tag" && tags::keyword(&a.tag).is_none() {
        return Ok(refused("that can't be a tag"));
    }
    if back || a.kind == "move" {
        if a.to == a.folder {
            return Ok(refused("they are in that folder already"));
        }
        let Some((_, true)) = folder(&a.to)? else {
            return Ok(refused("the folder they are to go to isn't there"));
        };
    }
    if back && a.floor == 0 {
        return Ok(refused("where they were put isn't known"));
    }
    let mut w = Wish {
        id: 0,
        account: a.account,
        kind: a.kind,
        folder: a.folder,
        uidvalidity: a.uidvalidity,
        uids: if back { Vec::new() } else { a.uids },
        moved: if back { a.moved } else { Vec::new() },
        to: a.to,
        tag: a.tag,
        on: a.on,
        tries: 0,
        to_uidvalidity: 0,
        floor: if back { a.floor } else { 0 },
        before: String::new(),
    };
    w.before = serde_json::to_string(&rows(db, &w)?)?;
    db.execute(
        "INSERT INTO wishes (account, kind, folder, uidvalidity, uids, moved, goes_to, tag, turned_on, at, pc, who,
             state, floor, before)
         VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, 'waiting', ?13, ?14)",
        params![
            w.account,
            w.kind,
            w.folder,
            w.uidvalidity,
            serde_json::to_string(&w.uids)?,
            serde_json::to_string(&w.moved)?,
            w.to,
            w.tag,
            w.on,
            if a.at > 0 { a.at } else { now() },
            a.pc,
            a.who,
            w.floor,
            w.before
        ],
    )?;
    let id = db.last_insert_rowid();
    show(db, &w)?;
    Ok(json!({ "id": id, "refused": "" }))
}

/// `set-asked`, by him: one that failed is off the list, one that waits is taken back. All else about a wish
/// is the maker's to say.
fn set_asked(db: &Connection, asked: &Value) -> Result<Value, No> {
    let id = asked["id"].as_i64().unwrap_or(0);
    let account = asked["account"].as_str().unwrap_or_default();
    let (given_up, taken_back) = (
        asked["given_up"].as_bool().unwrap_or(false),
        asked["taken_back"].as_bool().unwrap_or(false),
    );
    if !(given_up || taken_back) {
        return Err(No::Asked("only giving up and taking back are done here"));
    }
    if let Some(done) = super::letters::set_asked(db, asked)? {
        return Ok(done);
    }
    let found = db
        .query_row(
            &format!("{WISH} WHERE id = ?1 AND account = ?2"),
            params![id, account],
            wish,
        )
        .optional()?;
    let state: String = db
        .query_row(
            "SELECT state FROM wishes WHERE id = ?1 AND account = ?2",
            params![id, account],
            |r| r.get(0),
        )
        .optional()?
        .unwrap_or_default();
    let Some(w) = found else {
        return Ok(json!({ "gone": true }));
    };
    match state.as_str() {
        "begun" => return Err(No::Asked("a server is being given it now")),
        "waiting" => {
            end(
                db,
                &w,
                if taken_back { "failed" } else { "dropped" },
                asked["why"].as_str().unwrap_or_default(),
            )?;
            unshow(db, &w)?;
        }
        "failed" if given_up => end(db, &w, "dropped", "")?,
        _ => return Ok(json!({ "gone": true })),
    }
    Ok(json!({ "gone": false }))
}

fn end(db: &Connection, w: &Wish, state: &str, why: &str) -> Result<()> {
    db.execute(
        "UPDATE wishes SET state = ?2, why = ?3, ended_at = ?4 WHERE id = ?1",
        params![w.id, state, text::one_line(why, 300), now()],
    )?;
    Ok(())
}

/// A folder whose list isn't as the server has it since a move: kept with the move's end, so that a line lost
/// before it is looked at leaves no list wrong.
pub(super) fn to_look(db: &Connection, account: &str, folder: &str) -> Result<()> {
    db.execute(
        "INSERT INTO looks (account, folder) VALUES (?1, ?2) ON CONFLICT DO UPDATE SET tries = 0",
        params![account, folder],
    )?;
    Ok(())
}

/// `add-change`: a change kept, so that it can be undone. A move that is made already says where it put its
/// messages.
fn add_change(db: &Connection, asked: &Value) -> Result<Value, No> {
    let mut change = asked["change"].clone();
    if !change["messages"].is_array() || !change["kind"].is_string() {
        return Err(No::Asked("a change is given to be kept"));
    }
    let at = change["at"].as_i64().unwrap_or_else(now);
    let mut made = db.prepare_cached(&format!(
        "{WISH} WHERE kind = 'move' AND state = 'made' AND account = ?1 AND folder = ?2 AND uidvalidity = ?3
             AND goes_to = ?4 AND EXISTS (SELECT 1 FROM json_each(uids) WHERE value = ?5)
         ORDER BY id DESC LIMIT 1"
    ))?;
    for m in change["messages"].as_array_mut().into_iter().flatten() {
        let to = m["moved_to"].as_str().unwrap_or_default().to_string();
        if to.is_empty() || m["moved_floor"].as_u64().unwrap_or(0) != 0 {
            continue;
        }
        let place = made
            .query_row(
                params![
                    m["account"].as_str().unwrap_or_default(),
                    m["folder"].as_str().unwrap_or_default(),
                    m["uidvalidity"].as_u64().unwrap_or(0) as i64,
                    to,
                    m["uid"].as_u64().unwrap_or(0) as i64
                ],
                wish,
            )
            .optional()?;
        if let Some(w) = place {
            m["moved_uidvalidity"] = json!(w.to_uidvalidity);
            m["moved_floor"] = json!(w.floor);
        }
    }
    db.execute(
        "INSERT INTO changes (at, undone, change) VALUES (?1, 0, ?2)",
        params![at, change.to_string()],
    )?;
    let id = db.last_insert_rowid();
    db.execute(
        "DELETE FROM changes WHERE at < ?1 OR id <= ?2",
        params![now() - CHANGES_FOR, id - MOST_CHANGES],
    )?;
    Ok(json!({ "id": id }))
}

/// `edit-changes`: that one was undone. All else of a change is kept here.
fn edit_changes(db: &Connection, asked: &Value) -> Result<Value, No> {
    if asked["edit"] != json!("undone") {
        return Err(No::Asked("only that a change was undone is said here"));
    }
    db.execute(
        "UPDATE changes SET undone = 1 WHERE id = ?1",
        params![asked["id"].as_i64().unwrap_or(0)],
    )?;
    Ok(json!({}))
}

/// A changing call, once: with the key of one that was answered, that answer again and nothing done.
pub fn change(vault: &Vault, name: &str, body: &[u8]) -> Result<Value, No> {
    let asked: Value =
        serde_json::from_slice(body).map_err(|_| No::Asked("not a question of this call"))?;
    let once = asked["once"].as_str().unwrap_or_default();
    if !(16..=64).contains(&once.len())
        || !once.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
    {
        return Err(No::Asked("a change is asked with a key of its own (once)"));
    }
    let mut hashed = ring::digest::Context::new(&ring::digest::SHA256);
    hashed.update(name.as_bytes());
    hashed.update(b"\n");
    hashed.update(body);
    let hashed = hashed.finish();
    let account = {
        let mut db = vault.db();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate)?;
        let before: Option<(Vec<u8>, String)> = tx
            .query_row(
                "SELECT asked, answer FROM once_answers WHERE once = ?1",
                params![once],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .optional()?;
        if let Some((same, answer)) = before {
            if same != hashed.as_ref() {
                return Err(No::Asked("that key was another question's"));
            }
            return Ok(serde_json::from_str(&answer)?);
        }
        let answer = match name {
            "ask" => ask(&tx, &asked)?,
            "set-asked" => set_asked(&tx, &asked)?,
            "add-change" => add_change(&tx, &asked)?,
            "edit-changes" => edit_changes(&tx, &asked)?,
            "put-draft" => super::drafts::put(&tx, &asked)?,
            "end-draft" => super::drafts::end(&tx, &asked)?,
            "send" => super::letters::send(&tx, &asked)?,
            _ => return Err(No::Asked("there is no such call")),
        };
        tx.execute(
            "INSERT INTO once_answers (once, asked, answer, at) VALUES (?1, ?2, ?3, ?4)",
            params![once, hashed.as_ref(), answer.to_string(), now()],
        )?;
        tx.execute(
            "DELETE FROM once_answers WHERE at < ?1",
            params![now() - ENDED_FOR],
        )?;
        tx.execute(
            "DELETE FROM wishes WHERE state IN ('made', 'dropped') AND ended_at < ?1",
            params![now() - ENDED_FOR],
        )?;
        tx.commit()?;
        let account = match name {
            "ask" | "send" => &asked["asked"]["account"],
            "put-draft" | "end-draft" => &asked["account"],
            _ => return Ok(answer),
        };
        let account = account.as_str().unwrap_or_default();
        (account.to_string(), answer)
    };
    let turns = vault.turns(&account.0);
    if name == "send" {
        turns.post.notify_one();
    } else {
        turns.wake.notify_one();
    }
    Ok(account.1)
}

/// `asks`: what is still to be made, and what failed until he has seen it.
pub(super) fn asks(db: &Connection, account: &str, to_make: bool) -> Result<Value, No> {
    const MOST: usize = 200;
    let mut all = db.prepare(
        "SELECT id, account, at, pc, who, kind, folder, uidvalidity, uids, goes_to, tag, turned_on, moved, floor,
             state, why, begun_at FROM wishes
         WHERE (?1 = '' OR account = ?1) AND (state IN ('waiting', 'begun') OR (NOT ?2 AND state = 'failed'))
         ORDER BY account, id LIMIT ?3",
    )?;
    let of = |text: String| serde_json::from_str::<Value>(&text).unwrap_or_default();
    let mut asked: Vec<Value> = all
        .query_map(params![account, to_make, MOST as i64 + 1], |r| {
            Ok(json!({
                "id": r.get::<_, i64>(0)?, "account": r.get::<_, String>(1)?, "at": r.get::<_, i64>(2)?,
                "pc": r.get::<_, String>(3)?, "who": r.get::<_, String>(4)?, "kind": r.get::<_, String>(5)?,
                "folder": r.get::<_, String>(6)?, "uidvalidity": r.get::<_, u32>(7)?, "uids": of(r.get(8)?),
                "to": r.get::<_, String>(9)?, "tag": r.get::<_, String>(10)?, "on": r.get::<_, bool>(11)?,
                "moved": of(r.get(12)?), "floor": r.get::<_, u32>(13)?, "state": r.get::<_, String>(14)?,
                "why": r.get::<_, String>(15)?, "begun": r.get::<_, i64>(16)?,
            }))
        })?
        .collect::<rusqlite::Result<_>>()?;
    let more = asked.len() > MOST;
    asked.truncate(MOST);
    asked.extend(super::letters::listed(db, account, to_make)?);
    Ok(json!({ "asked": asked, "deletes": [], "more": more }))
}

/// `changes`: those that can be undone, newest first.
pub(super) fn changes(db: &Connection, most: usize, since: i64, id: i64) -> Result<Value, No> {
    let mut all = db.prepare(
        "SELECT id, undone, change FROM changes WHERE at >= ?1 AND (?2 = 0 OR id = ?2) ORDER BY id DESC LIMIT ?3",
    )?;
    let changes: Vec<Value> = all
        .query_map(params![since, id, most.min(1000) as i64], |r| {
            let text: String = r.get(2)?;
            let mut change: Value = serde_json::from_str(&text).unwrap_or_default();
            change["id"] = json!(r.get::<_, i64>(0)?);
            change["undone"] = json!(r.get::<_, bool>(1)?);
            Ok(change)
        })?
        .collect::<rusqlite::Result<_>>()?;
    Ok(json!({ "changes": changes }))
}

impl Vault {
    fn next_wish(&self, account: &str) -> Result<Option<Wish>> {
        Ok(self
            .db()
            .query_row(
                &format!("{WISH} WHERE account = ?1 AND {OPEN} ORDER BY id LIMIT 1"),
                params![account],
                wish,
            )
            .optional()?)
    }

    fn next_look(&self, account: &str) -> Result<Option<(String, u32)>> {
        Ok(self
            .db()
            .query_row(
                "SELECT folder, tries FROM looks WHERE account = ?1 ORDER BY tries, folder LIMIT 1",
                params![account],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .optional()?)
    }

    /// Looked at, or given up: the archive's next pass lists it then.
    fn looked(&self, account: &str, folder: &str) -> Result<()> {
        self.db().execute(
            "DELETE FROM looks WHERE account = ?1 AND folder = ?2",
            params![account, folder],
        )?;
        Ok(())
    }

    fn look_again(&self, account: &str, folder: &str) -> Result<()> {
        self.db().execute(
            "UPDATE looks SET tries = tries + 1 WHERE account = ?1 AND folder = ?2",
            params![account, folder],
        )?;
        Ok(())
    }

    /// In how many ms something is to be done for the account; none: once something is asked.
    fn waits(&self, account: &str) -> Result<Option<u64>> {
        if self.next_wish(account)?.is_some() || self.next_look(account)?.is_some() {
            return Ok(Some(0));
        }
        self.draft_due(account)
    }

    /// The server is about to be asked: on the disk before it is. False when he took it back meanwhile.
    fn begin(&self, w: &Wish) -> Result<bool> {
        let begun = self.db().execute(
            &format!(
                "UPDATE wishes SET state = 'begun', begun_at = ?2, tries = tries + 1, to_uidvalidity = ?3, floor = ?4
                 WHERE id = ?1 AND {OPEN}"
            ),
            params![w.id, now(), w.to_uidvalidity, w.floor],
        )?;
        Ok(begun == 1)
    }

    /// The server has made it, or may have: the changes that are of it say where it put their messages.
    fn put_there(db: &Connection, w: &Wish) -> Result<()> {
        let mut kept = db.prepare("SELECT id, change FROM changes ORDER BY id DESC")?;
        let all: Vec<(i64, String)> = kept
            .query_map([], |r| Ok((r.get(0)?, r.get(1)?)))?
            .collect::<rusqlite::Result<_>>()?;
        for (id, change) in all {
            let mut change: Value = serde_json::from_str(&change).unwrap_or_default();
            let mut edited = false;
            for m in change["messages"].as_array_mut().into_iter().flatten() {
                let of_it = m["account"] == json!(w.account)
                    && m["folder"] == json!(w.folder)
                    && m["uidvalidity"] == json!(w.uidvalidity)
                    && m["moved_to"] == json!(w.to)
                    && m["moved_floor"].as_u64().unwrap_or(0) == 0
                    && m["uid"]
                        .as_u64()
                        .is_some_and(|u| w.uids.iter().any(|x| u64::from(*x) == u));
                if of_it {
                    m["moved_uidvalidity"] = json!(w.to_uidvalidity);
                    m["moved_floor"] = json!(w.floor);
                    edited = true;
                }
            }
            if edited {
                db.execute(
                    "UPDATE changes SET change = ?2 WHERE id = ?1",
                    params![id, change.to_string()],
                )?;
            }
        }
        Ok(())
    }

    fn made(&self, w: &Wish) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        end(&tx, w, "made", "")?;
        if w.kind == "move" {
            Self::put_there(&tx, w)?;
        }
        if w.kind.starts_with("move") {
            to_look(&tx, &w.account, &w.to)?;
        }
        if w.kind == "move back" {
            // Which of its messages they were is only known by asking.
            to_look(&tx, &w.account, &w.folder)?;
        }
        tx.commit()?;
        Ok(())
    }

    fn not_made(&self, w: &Wish, why: &str) -> Result<()> {
        let mut db = self.db();
        let tx = db.transaction()?;
        end(&tx, w, "failed", why)?;
        if w.kind == "move" && w.floor != 0 {
            // It may have been made as the line was lost.
            Self::put_there(&tx, w)?;
        }
        unshow(&tx, w)?;
        if w.kind.starts_with("move") && w.floor != 0 {
            to_look(&tx, &w.account, &w.to)?;
            to_look(&tx, &w.account, &w.folder)?;
        }
        tx.commit()?;
        Ok(())
    }
}

/// The folder selected, being the one the wish was asked of.
async fn select(session: &mut imap::Session, w: &Wish) -> Result<imap::Selected> {
    let selected = imap::select(session, &w.folder).await?;
    if selected.uidvalidity != w.uidvalidity {
        bail!(Said(
            "the folder was made again on the server, so its messages changed: nothing was done"
                .into()
        ));
    }
    Ok(selected)
}

/// Asks the server. Err with [`Said`]: it said no. Any other: the connection was lost, and it may have been
/// made or not. None: he took it back.
async fn at_server(
    vault: &Vault,
    session: &mut imap::Session,
    caps: Caps,
    w: &mut Wish,
) -> Result<Option<()>> {
    // The server may have made it already, as the line was lost over it.
    let again = w.tries > 0;
    let flag = match w.kind.as_str() {
        "seen" => FlagKind::Seen,
        "flagged" => FlagKind::Flagged,
        "answered" => FlagKind::Answered,
        "tag" => {
            let selected = select(session, w).await?;
            let keywords = if w.on {
                tags::keyword(&w.tag).into_iter().collect()
            } else {
                tags::keywords(&w.tag)
            };
            if w.on && !keywords.iter().all(|k: &String| selected.keeps(k)) {
                bail!(Said("the server keeps no tags in this folder".into()));
            }
            if !vault.begin(w)? {
                return Ok(None);
            }
            imap::set_keywords(session, &w.uids, &keywords, w.on).await?;
            return Ok(Some(()));
        }
        "move" => {
            if !caps.move_ {
                bail!(Said(
                    "this server can't move a message in one step, so it stays where it is".into()
                ));
            }
            if w.floor == 0 {
                (w.to_uidvalidity, w.floor) = imap::uid_next(session, &w.to).await?;
                if w.to_uidvalidity == 0 || w.floor == 0 {
                    bail!(Said(
                        "the server doesn't say where they would go, so they stay where they are"
                            .into()
                    ));
                }
            }
            select(session, w).await?;
            if !vault.begin(w)? {
                return Ok(None);
            }
            // Those still there: a server needn't take a number that is gone for nothing.
            let here: Vec<u32> = imap::flags_of_uids(session, &w.uids)
                .await?
                .into_iter()
                .map(|(uid, _)| uid)
                .collect();
            if here.is_empty() && !again {
                bail!(Said("they aren't in that folder any more".into()));
            }
            if !here.is_empty() {
                imap::move_in_one_step(session, &here, &w.to).await?;
            }
            return Ok(Some(()));
        }
        "move back" => {
            if !caps.move_ {
                bail!(Said(
                    "this server can't move a message in one step, so it stays where it is".into()
                ));
            }
            select(session, w).await?;
            if !vault.begin(w)? {
                return Ok(None);
            }
            let moved: Vec<(String, u32)> = w
                .moved
                .iter()
                .map(|m| (m.message_id.clone(), m.size))
                .collect();
            vault.spend(&w.account, moved.len() * HEADER_BYTES)?;
            let here = imap::find_moved(session, &moved, w.floor).await?;
            if !here.is_empty() {
                imap::move_in_one_step(session, &here, &w.to).await?;
            }
            let left = moved.len().saturating_sub(here.len());
            if left > 0 && !again {
                bail!(Said(format!(
                    "{left} of them weren't in the folder they had been moved to any more, so stay where they are"
                )));
            }
            return Ok(Some(()));
        }
        _ => bail!(Said("this isn't done here".into())),
    };
    select(session, w).await?;
    if !vault.begin(w)? {
        return Ok(None);
    }
    imap::set_flag(session, &w.uids, flag, w.on).await?;
    Ok(Some(()))
}

/// Makes the account's next wish: false when there is none. An error is a connection lost, or a store that
/// can't be written; the wish stays for the next time.
pub(super) async fn make_next(
    vault: &Vault,
    session: &mut imap::Session,
    caps: Caps,
    creds: &Credentials,
) -> Result<bool> {
    let account = creds.account().id();
    // Never while a folder of the account is looked at: that look would put back what this changes.
    let turns = vault.turns(&account);
    let _turn = turns.turn.lock().await;
    let Some(mut w) = vault.next_wish(&account)? else {
        return Ok(look_next(vault, session, caps, creds).await?
            || super::drafts::make_next(vault, session, caps, creds).await?);
    };
    match at_server(vault, session, caps, &mut w).await {
        Ok(None) => return Ok(true),
        Ok(Some(())) => vault.made(&w)?,
        Err(e) if e.is::<Said>() => {
            let why = e.downcast_ref::<Said>().map_or("", |s| s.0.as_str());
            vault.not_made(&w, why)?;
        }
        Err(e) => {
            if w.tries + 1 >= TRIES {
                vault.not_made(
                    &w,
                    "the connection was lost over it five times: given up. It may have been done",
                )?;
            }
            return Err(e);
        }
    }
    Ok(true)
}

/// Once all wishes are made, the folders they moved messages from and to are listed at once, not at the next
/// pass: one of them, false when there is none. In the account's turn.
async fn look_next(
    vault: &Vault,
    session: &mut imap::Session,
    caps: Caps,
    creds: &Credentials,
) -> Result<bool> {
    let account = creds.account().id();
    let Some((name, tries)) = vault.next_look(&account)? else {
        return Ok(false);
    };
    let mut done = archive::Pass::default();
    let looked = archive::folder(vault, session, caps, creds, &name, true, &mut done).await;
    if (looked.is_ok() && !done.unlisted) || tries + 1 >= TRIES {
        vault.looked(&account, &name)?;
    } else {
        vault.look_again(&account, &name)?;
        looked?;
        bail!("a folder's list couldn't be brought up to date");
    }
    Ok(true)
}

/// Signs in and makes all that is asked of the account.
pub(crate) async fn make_all(
    vault: &Vault,
    creds: &Credentials,
    endpoints: &Endpoints,
) -> Result<()> {
    let (mut session, caps) = worker::imap_login(creds, &endpoints.incoming).await?;
    while make_next(vault, &mut session, caps, creds).await? {}
    imap::logout(session).await;
    Ok(())
}

/// Makes the account's wishes from now on, each as it is asked.
pub fn keep(
    vault: Arc<Vault>,
    creds: Credentials,
    endpoints: Endpoints,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let account = creds.account().id();
        let mut link = logfile::Link::new(creds.number());
        let mut wait = WAIT;
        loop {
            match vault.waits(&account) {
                Ok(Some(0)) => {}
                Ok(due) => {
                    let turns = vault.turns(&account);
                    let until = Duration::from_millis(due.unwrap_or(u64::from(u32::MAX)));
                    let _ = tokio::time::timeout(until, turns.wake.notified()).await;
                    continue;
                }
                Err(_) => {
                    logfile::warning(
                        "what is to be changed couldn't be read",
                        creds.number().into(),
                    );
                    tokio::time::sleep(WAIT_MOST).await;
                    continue;
                }
            }
            match make_all(&vault, &creds, &endpoints).await {
                Ok(()) => {
                    link.back();
                    wait = WAIT;
                }
                Err(e) => {
                    link.failed("changing mail", &e);
                    tokio::time::sleep(wait).await;
                    wait = (wait * 2).min(WAIT_MOST);
                }
            }
        }
    })
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::*;
    use crate::relay::vault::Key;

    /// A store with INBOX (UIDVALIDITY 7: messages 1 to 3) and Trash (UIDVALIDITY 9).
    fn store(name: &str) -> (Vault, std::path::PathBuf) {
        let dir =
            std::env::temp_dir().join(format!("tuimail-wishes-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let vault = Vault::open(
            &dir.join("session.db"),
            &Key::from_hex(&"cd".repeat(32)).unwrap(),
        )
        .unwrap();
        for i in 1..=3 {
            let raw = format!("Message-ID: <m{i}@example.com>\r\nSubject: {i}\r\n\r\nx\r\n");
            let id = vault.archive(raw.as_bytes(), "x").unwrap();
            vault
                .db()
                .execute(
                    "INSERT INTO listed VALUES ('a', 'INBOX', ?1, ?2, 5, 0, 0, 0, 0, 'old')",
                    params![i, id],
                )
                .unwrap();
        }
        vault
            .db()
            .execute_batch(
                "INSERT INTO listed_folders VALUES ('a', 'INBOX', 'INBOX', '/', 'inbox', 1, 7, 50),
                     ('a', 'Trash', 'Trash', '/', 'trash', 1, 9, 50)",
            )
            .unwrap();
        (vault, dir)
    }

    fn told(vault: &Vault, name: &str, body: Value) -> Result<Value, &'static str> {
        change(vault, name, body.to_string().as_bytes()).map_err(|no| match no {
            No::Asked(why) => why,
            No::Failed(e) => panic!("{e:#}"),
        })
    }

    fn wished(once: &str, kind: &str, uids: &[u32]) -> Value {
        json!({ "once": format!("{once:0>16}"), "asked": {
            "account": "a", "kind": kind, "folder": "INBOX", "uidvalidity": 7, "uids": uids,
            "to": "Trash", "on": true, "tag": "new" } })
    }

    fn listed(vault: &Vault) -> Vec<(u32, bool, String)> {
        let db = vault.db();
        let mut all = db
            .prepare("SELECT uid, seen, tags FROM listed WHERE folder = 'INBOX' ORDER BY uid")
            .unwrap();
        all.query_map([], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)))
            .unwrap()
            .collect::<rusqlite::Result<_>>()
            .unwrap()
    }

    fn wishes(vault: &Vault) -> i64 {
        vault
            .db()
            .query_row("SELECT count(*) FROM wishes", [], |r| r.get(0))
            .unwrap()
    }

    #[test]
    fn the_same_call_twice_changes_once() {
        let (vault, dir) = store("once");
        let first = told(&vault, "ask", wished("1", "move", &[2])).unwrap();
        assert_eq!(
            told(&vault, "ask", wished("1", "move", &[2])).unwrap(),
            first
        );
        assert_eq!(wishes(&vault), 1);
        // The key belongs to that question alone, and a change without one isn't made.
        assert!(told(&vault, "ask", wished("1", "move", &[3])).is_err());
        let mut without = wished("2", "move", &[3]);
        without["once"] = json!("");
        assert!(told(&vault, "ask", without).is_err());
        assert_eq!(wishes(&vault), 1);
        assert_eq!(listed(&vault).len(), 2);
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn nothing_is_deleted_for_good_or_done_to_other_messages() {
        let (vault, dir) = store("never");
        for kind in ["delete", "expunge", "send", "append", "unsubscribe", ""] {
            assert!(
                told(&vault, "ask", wished("3", kind, &[1])).is_err(),
                "{kind}"
            );
        }
        assert!(told(&vault, "set-deletes", json!({ "once": "0123456789abcdef" })).is_err());
        // Another UIDVALIDITY, or none, and a folder that isn't there: other messages, or nowhere to go.
        for (field, value) in [
            ("uidvalidity", json!(8)),
            ("uidvalidity", json!(0)),
            ("folder", json!("Elsewhere")),
            ("to", json!("Elsewhere")),
            ("to", json!("INBOX")),
        ] {
            let mut other = wished(&format!("4{field}{value}").replace(['"'], ""), "move", &[1]);
            other["asked"][field] = value;
            assert_ne!(told(&vault, "ask", other).unwrap()["refused"], json!(""));
        }
        assert_eq!((wishes(&vault), listed(&vault).len()), (0, 3));
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn a_wish_taken_back_leaves_the_lists_as_they_were() {
        let (vault, dir) = store("back");
        let before = listed(&vault);
        let mut ids = Vec::new();
        for (i, kind) in ["seen", "tag", "move"].iter().enumerate() {
            let got = told(&vault, "ask", wished(&format!("5{i}"), kind, &[1, 2])).unwrap();
            ids.push(got["id"].as_i64().unwrap());
        }
        assert_eq!(listed(&vault).len(), 1);
        for id in ids.iter().rev() {
            let back = json!({ "once": format!("{id:0>20}"), "account": "a", "id": id, "taken_back": true });
            assert_eq!(
                told(&vault, "set-asked", back).unwrap()["gone"],
                json!(false)
            );
        }
        assert_eq!(listed(&vault), before);
        // One a server is being given isn't taken back.
        told(&vault, "ask", wished("6", "seen", &[3])).unwrap();
        let w = vault.next_wish("a").unwrap().unwrap();
        assert!(vault.begin(&w).unwrap());
        let back =
            json!({ "once": "7".repeat(16), "account": "a", "id": w.id, "taken_back": true });
        assert!(told(&vault, "set-asked", back).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }

    /// The bytes ix's window sent in a try of 2026-12-29, for a move and its undo, as its generated code writes them.
    #[test]
    fn a_move_and_its_undo_are_taken_as_ixs_window_asks_them() {
        let (vault, dir) = store("window");
        let ask = |name: &str, once: u32, body: &str| {
            let body = format!("{{\"once\":\"{once:0>32}\",{}", &body[1..]);
            change(&vault, name, body.as_bytes()).unwrap_or_else(|_| panic!("{name}"))
        };
        let moved = ask(
            "ask",
            1,
            r#"{"asked":{"account":"a","id":0,"at":1798556992,"pc":"pc","who":"Claude","kind":"move","folder":"INBOX","uidvalidity":7,"uids":[2],"to":"Trash","tag":"","on":false,"moved":[],"floor":0,"from":"","recipients":[],"message_id":"","draft":false,"draft_folder":"","draft_uidvalidity":0,"draft_uid":0,"state":"","why":"","query":"","link":"","begun":0,"subject":""},"before":[]}"#,
        );
        assert_eq!((&moved["refused"], listed(&vault).len()), (&json!(""), 2));
        let kept = ask(
            "add-change",
            2,
            &format!(
                r#"{{"change":{{"id":0,"at":{0},"who":"Claude","kind":"move","tag":"","turned_on":false,"undone":false,"messages":[{{"account":"a","folder":"INBOX","uidvalidity":7,"uid":2,"message_id":"m2@example.com","had":false,"moved_to":"Trash","new_uid":0,"moved_uidvalidity":0,"moved_floor":0,"size":174}}]}},"now":{0}}}"#,
                now()
            ),
        );
        ask(
            "edit-changes",
            3,
            &format!(
                r#"{{"edit":"undone","account":"","folder":"","uidvalidity":0,"uids":[],"to":"","to_uidvalidity":0,"floor":0,"id":{},"since":0}}"#,
                kept["id"]
            ),
        );
        assert_eq!(
            changes(&vault.db(), 5, 0, 0).ok().unwrap()["changes"][0]["undone"],
            json!(true)
        );
        let back = ask(
            "ask",
            4,
            r#"{"asked":{"account":"a","id":0,"at":1798556993,"pc":"pc","who":"Claude","kind":"move back","folder":"Trash","uidvalidity":9,"uids":[],"to":"INBOX","tag":"","on":false,"moved":[{"message_id":"m2@example.com","size":174}],"floor":2,"from":"","recipients":[],"message_id":"","draft":false,"draft_folder":"","draft_uidvalidity":0,"draft_uid":0,"state":"","why":"","query":"","link":"","begun":0,"subject":""},"before":[]}"#,
        );
        assert_eq!(back["refused"], json!(""));
        let _ = std::fs::remove_dir_all(dir);
    }
}
