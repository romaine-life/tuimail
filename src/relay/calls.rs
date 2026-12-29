//! What ix's mail window asks, answered from the session's store: `POST /v1/<call>`, its question and its
//! answer JSON, with the names and the fields of ix/tuimail's own calls (its `gen/tuimail/calls.proto`),
//! so that its window can ask here as it asks ix's backend. What it changes is in `wishes.rs`.
//!
//! They only read. The store is open for them a second time, for reading alone, so SQLite refuses a change;
//! none of them reaches a mail server. Only a token OpenBao signed for audience `tuimail-window` opens
//! them, which the four home PCs may ask for: it opens neither `/relay`, `/backup` nor search's calls.
//! A question is in the body, never in the address, and neither it nor anything of a mail is logged.

use std::collections::HashMap;
use std::sync::{Arc, Mutex, TryLockError};

use anyhow::{Result, anyhow};
use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use rusqlite::types::Value as Sql;
use rusqlite::{Connection, OptionalExtension, Row, params, params_from_iter};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};

/// ix's folder of an account's archive, which no server has. A message's UID there is its id here.
pub const ARCHIVE: &str = "Archive \u{b7} kept";
/// The biggest question.
/// Where ix keeps the text of what waits to be sent (its keys.h's TMAIL_ASKED_FOLDER).
const ASKED: &str = "Asked · waiting";
pub const MOST_ASKED: usize = 64 << 10;
/// A page of messages is at most so many, and about so many bytes.
const PAGE: usize = 500;
const PAGE_BYTES: usize = 400 << 10;
const UIDS: usize = 20_000;
const FLAGS: usize = 2_000;
/// The most a search of a folder's texts finds.
const TEXTS: usize = 2_000;
/// A body up to this is given whole; past it in pieces of this.
const PIECE: usize = 256 << 10;

/// Its connections, so that a search of the whole archive holds up no list, and the folders' last answers.
pub struct Reader {
    all: Vec<Mutex<Connection>>,
    folders: Mutex<HashMap<String, (u64, Value)>>,
}

/// Why there is no answer.
pub enum No {
    /// There is no such call, or it isn't asked right.
    Asked(&'static str),
    Failed(anyhow::Error),
}

impl<E: Into<anyhow::Error>> From<E> for No {
    fn from(e: E) -> Self {
        No::Failed(e.into())
    }
}

/// Every call's question: each has the fields it needs, as the window sends them.
#[derive(Default, Deserialize)]
#[serde(default)]
struct Ask {
    account: String,
    accounts: Vec<String>,
    one: bool,
    folder: String,
    in_folder: bool,
    has_until: bool,
    until: i64,
    unread_only: bool,
    starred_only: bool,
    words: Value,
    tags: Vec<String>,
    most: usize,
    after: String,
    uids: Vec<u32>,
    uid: u32,
    message_id: String,
    low: u32,
    high: u32,
    to_archive_below: u32,
    key: String,
    part: usize,
    alone: bool,
    begins: String,
    to_make: bool,
    since: i64,
    id: i64,
}

#[derive(Default, Deserialize, Serialize)]
pub(super) struct Place {
    folder: String,
    uidvalidity: u32,
    uid: u32,
    seen_at: i64,
    gone_at: i64,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
pub(super) struct Message {
    pub(super) account: String,
    pub(super) folder: String,
    pub(super) uid: u32,
    pub(super) message_id: String,
    pub(super) in_reply_to: String,
    pub(super) refs: String,
    pub(super) date: i64,
    pub(super) from_name: String,
    pub(super) from_addr: String,
    pub(super) to_list: String,
    pub(super) cc_list: String,
    pub(super) subject: String,
    pub(super) attachments: bool,
    pub(super) seen: bool,
    pub(super) flagged: bool,
    pub(super) answered: bool,
    pub(super) draft: bool,
    pub(super) size: u32,
    pub(super) preview: String,
    pub(super) tags: String,
    pub(super) archived: Vec<Place>,
    pub(super) kept_at: i64,
    pub(super) kept_as: i64,
}

impl Message {
    /// Whether a word is in what a list is searched by, as LIKE finds it there.
    fn has(&self, word: &str) -> bool {
        let word = word.to_ascii_lowercase();
        [
            &self.subject,
            &self.from_name,
            &self.from_addr,
            &self.to_list,
            &self.cc_list,
            &self.preview,
        ]
        .iter()
        .any(|field| field.to_ascii_lowercase().contains(&word))
    }

    fn bytes(&self) -> usize {
        300 + self.refs.len()
            + self.to_list.len()
            + self.cc_list.len()
            + self.subject.len()
            + self.preview.len()
    }
}

/// A message as its folder lists it. One whose details aren't read yet, for some seconds after it came, is
/// there without them, but for what a move of it is undone by.
const LISTED: &str = "SELECT l.account, l.folder, l.uid, coalesce(d.message_id, (SELECT message_id FROM archive_messages WHERE id = l.message), ''), coalesce(d.in_reply_to, ''),
     coalesce(d.refs, ''), l.date, coalesce(d.from_name, ''), coalesce(d.from_addr, ''), coalesce(d.to_list, ''),
     coalesce(d.cc_list, ''), coalesce(d.subject, (SELECT subject FROM archive_messages WHERE id = l.message), ''), coalesce(d.attachments, 0), l.seen, l.flagged, l.answered,
     l.draft, coalesce(d.size, (SELECT size FROM archive_messages WHERE id = l.message), 0), coalesce(d.preview, ''), l.tags, 0, l.message
     FROM listed l LEFT JOIN archive_details d ON d.message = l.message";
/// And as the archive has it, in an account it was in.
const KEPT: &str = "SELECT ?1, ?2, m.id, m.message_id, coalesce(d.in_reply_to, ''),
     coalesce(d.refs, ''), m.date, coalesce(d.from_name, ''), coalesce(d.from_addr, ''), coalesce(d.to_list, ''),
     coalesce(d.cc_list, ''), coalesce(d.subject, m.subject), coalesce(d.attachments, 0), 0, 0, 0, 0,
     m.size, coalesce(d.preview, ''), '', m.kept_at, 0
     FROM archive_messages m LEFT JOIN archive_details d ON d.message = m.id WHERE m.id = ?3";

fn message(r: &Row) -> rusqlite::Result<Message> {
    Ok(Message {
        account: r.get(0)?,
        folder: r.get(1)?,
        uid: r.get(2)?,
        message_id: r.get(3)?,
        in_reply_to: r.get(4)?,
        refs: r.get(5)?,
        date: r.get(6)?,
        from_name: r.get(7)?,
        from_addr: r.get(8)?,
        to_list: r.get(9)?,
        cc_list: r.get(10)?,
        subject: r.get(11)?,
        attachments: r.get(12)?,
        seen: r.get(13)?,
        flagged: r.get(14)?,
        answered: r.get(15)?,
        draft: r.get(16)?,
        size: r.get(17)?,
        preview: r.get(18)?,
        tags: r.get(19)?,
        archived: Vec::new(),
        kept_at: r.get(20)?,
        kept_as: r.get(21)?,
    })
}

/// What LIKE takes for `text` itself, anywhere (`%` before it) or at the start.
fn like(text: &str, before: &str) -> Sql {
    let clean = text
        .replace('\\', "\\\\")
        .replace('%', "\\%")
        .replace('_', "\\_");
    Sql::Text(format!("{before}{clean}%"))
}

/// A question of the archive in FTS5's syntax: every word, `word*` for what a word begins with. A word is
/// a run of letters and digits, as the index has them; nothing else typed means anything.
fn every_word(typed: &str) -> String {
    let mut out = Vec::new();
    for piece in typed.split_whitespace() {
        let begins = piece.ends_with('*');
        let mut words: Vec<String> = piece
            .split(|c: char| !c.is_alphanumeric())
            .filter(|w| !w.is_empty())
            .map(|w| format!("\"{w}\""))
            .collect();
        if begins && let Some(last) = words.last_mut() {
            last.push('*');
        }
        out.extend(words);
    }
    out.truncate(64);
    out.join(" ")
}

/// The account, the folder and the UID a body's key names, as ix writes it: the account and the folder each
/// as their length in bytes, a colon and themselves, then the UID as ten digits.
fn of_key(key: &str) -> Option<(&str, &str, u32)> {
    fn named(text: &str) -> Option<(&str, &str)> {
        let (len, rest) = text.split_once(':')?;
        let len: usize = len.parse().ok()?;
        Some((rest.get(..len)?, rest.get(len..)?))
    }
    let (account, rest) = named(key)?;
    let (folder, uid) = named(rest)?;
    (uid.len() == 10).then_some(())?;
    Some((account, folder, uid.parse().ok()?))
}

/// FNV-1a, 64 bits, as ix checks a body that came in pieces.
fn hash(raw: &[u8]) -> u64 {
    raw.iter().fold(0xcbf2_9ce4_8422_2325, |h, b| {
        (h ^ u64::from(*b)).wrapping_mul(0x0000_0100_0000_01b3)
    })
}

/// The answer's messages up to a page's bytes, and whether some were left out.
fn page(messages: Vec<Message>) -> (Vec<Message>, bool) {
    let (mut out, mut bytes) = (Vec::new(), 0);
    let all = messages.len();
    for m in messages {
        if bytes >= PAGE_BYTES {
            break;
        }
        bytes += m.bytes();
        out.push(m);
    }
    let cut = out.len() < all;
    (out, cut)
}

/// Where the next page goes on from: the date, the UID and, in a list of every folder, the folder.
fn next(m: &Message) -> String {
    format!("{}/{}/{}", m.date, m.uid, m.folder)
}

impl Reader {
    /// Each of `all` reads alone (`Vault::read_alone`).
    pub fn new(all: Vec<Connection>) -> Arc<Self> {
        Arc::new(Self {
            all: all.into_iter().map(Mutex::new).collect(),
            folders: Mutex::default(),
        })
    }

    /// One that nobody asks by now, or else the first once it is free.
    fn db(&self) -> std::sync::MutexGuard<'_, Connection> {
        for one in &self.all {
            match one.try_lock() {
                Ok(db) => return db,
                Err(TryLockError::Poisoned(db)) => return db.into_inner(),
                Err(TryLockError::WouldBlock) => {}
            }
        }
        self.all[0].lock().unwrap_or_else(|e| e.into_inner())
    }

    /// The account's folders with their counts, which take a tenth of a second to make, and are the same as
    /// long as the store's number is.
    fn folders(&self, db: &Connection, ask: &Ask) -> Result<Value, No> {
        if ask.one {
            return folders(db, ask);
        }
        let as_of = db.unchecked_transaction()?; // the number and the counts are of one moment
        let number: i64 = as_of
            .prepare_cached("SELECT number FROM last_change")?
            .query_row([], |r| r.get(0))?;
        let number = u64::try_from(number)?;
        let kept = |all: &HashMap<String, (u64, Value)>| {
            (all.get(&ask.account).filter(|(of, _)| *of == number))
                .map(|(_, answer)| answer.clone())
        };
        if let Some(answer) = kept(&self.folders.lock().unwrap_or_else(|e| e.into_inner())) {
            return Ok(answer);
        }
        let answer = folders(&as_of, ask)?;
        let empty = answer["folders"].as_array().is_none_or(Vec::is_empty);
        if !empty {
            let mut all = self.folders.lock().unwrap_or_else(|e| e.into_inner());
            all.insert(ask.account.clone(), (number, answer.clone()));
        }
        Ok(answer)
    }

    /// The answer to call `name` (as `search-archive`) with the question in `body`.
    pub fn answer(&self, name: &str, body: &[u8]) -> Result<Value, No> {
        let ask: Ask = if body.is_empty() {
            Ask::default()
        } else {
            serde_json::from_slice(body).map_err(|_| No::Asked("not a question of this call"))?
        };
        let db = self.db();
        match name {
            "accounts" => accounts(&db),
            "folders" => self.folders(&db, &ask),
            "count" => count(&db, &ask),
            "find" => find(&db, &ask),
            "header" => header(&db, &ask),
            "uids" => uids(&db, &ask),
            "tags" => tags(&db, &ask),
            "checked" => checked(&db, &ask),
            "body-read" => body_read(&db, &ask),
            "search-text" => search_text(&db, &ask),
            "search-archive" => search_archive(&db, &ask),
            "complete" => complete(&db, &ask),
            "asks" => super::wishes::asks(&db, &ask.account, ask.to_make),
            "changes" => super::wishes::changes(&db, ask.most, ask.since, ask.id),
            "drafts" => super::drafts::read(&db, &ask.account, None),
            "draft" => super::drafts::read(&db, &ask.account, Some((&ask.key, ask.uid))),
            "deletes" => Ok(json!({ "deletes": [] })), // none is ever for good here
            _ => Err(No::Asked("there is no such call")),
        }
    }
}

fn accounts(db: &Connection) -> Result<Value, No> {
    let rows = db
        .prepare("SELECT account, state, since, looked FROM listed_accounts ORDER BY account")?
        .query_map([], |r| {
            let state: String = r.get(1)?;
            let why = if state == "online" { "" } else { "its mail server can't be asked now" };
            Ok(json!({"account": r.get::<_, String>(0)?, "state": state, "why": why,
                "since": r.get::<_, i64>(2)?, "looked": r.get::<_, i64>(3)?, "pc": "the home cluster"}))
        })?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    Ok(json!({ "accounts": rows }))
}

fn folders(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let open = super::drafts::listed(db, &ask.account)?;
    let rows = db
        .prepare(
            "SELECT f.name, f.shown, f.delimiter, f.role, f.selectable, f.uidvalidity,
                 (SELECT count(*) FROM listed l WHERE l.account = f.account AND l.folder = f.name),
                 (SELECT count(*) FROM listed l WHERE l.account = f.account AND l.folder = f.name AND NOT l.seen)
             FROM listed_folders f WHERE f.account = ?1 AND (NOT ?2 OR f.name = ?3) ORDER BY f.name",
        )?
        .query_map(params![ask.account, ask.one, ask.folder], |r| {
            let delimiter: Option<String> = r.get(2)?;
            let name: String = r.get(0)?;
            let total = r.get::<_, u32>(6)? + open.iter().filter(|m| m.folder == name).count() as u32;
            Ok(json!({"account": ask.account, "name": name, "shown": r.get::<_, String>(1)?,
                "has_delimiter": delimiter.is_some(), "delimiter": delimiter.unwrap_or_default(),
                "role": r.get::<_, String>(3)?, "selectable": r.get::<_, bool>(4)?,
                "uidvalidity": r.get::<_, u32>(5)?, "total": total, "unread": r.get::<_, u32>(7)?}))
        })?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    Ok(json!({ "folders": rows }))
}

fn count(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let (total, unread): (u32, u32) = db.query_row(
        "SELECT count(*), coalesce(sum(NOT seen), 0) FROM listed WHERE account = ?1 AND folder = ?2",
        params![ask.account, ask.folder],
        |r| Ok((r.get(0)?, r.get(1)?)),
    )?;
    let open = super::drafts::listed(db, &ask.account)?;
    let open = open.iter().filter(|m| m.folder == ask.folder).count() as u32;
    Ok(json!({"total": total + open, "unread": unread}))
}

fn find(db: &Connection, ask: &Ask) -> Result<Value, No> {
    if !ask.uids.is_empty() {
        let one = format!("{LISTED} WHERE l.account = ?1 AND l.folder = ?2 AND l.uid = ?3");
        let mut one = db.prepare(&one)?;
        let mut found = Vec::new();
        for uid in ask.uids.iter().take(PAGE) {
            found.extend(
                one.query_row(params![ask.account, ask.folder, uid], message)
                    .optional()?,
            );
        }
        found.extend(
            (super::drafts::listed(db, &ask.account)?.into_iter())
                .filter(|m| m.folder == ask.folder && ask.uids.contains(&m.uid)),
        );
        let (messages, cut) = page(found);
        let more = if cut || ask.uids.len() > PAGE {
            "more"
        } else {
            ""
        };
        return Ok(json!({"messages": messages, "next": more}));
    }
    let most = ask.most.min(PAGE);
    if most == 0 {
        return Ok(json!({ "messages": [] }));
    }
    let mut with: Vec<Sql> = vec![Sql::Text(ask.account.clone())];
    let mut sql = format!("{LISTED} WHERE l.account = ?1");
    let mut add = |text: &str, values: Vec<Sql>| {
        sql.push_str(text);
        with.extend(values);
    };
    if ask.in_folder {
        add(" AND l.folder = ?", vec![Sql::Text(ask.folder.clone())]);
    }
    if ask.has_until {
        add(" AND l.date <= ?", vec![Sql::Integer(ask.until)]);
    }
    if ask.unread_only {
        add(" AND NOT l.seen", vec![]);
    }
    if ask.starred_only {
        add(" AND l.flagged", vec![]);
    }
    for tag in ask.tags.iter().take(20) {
        add(
            " AND instr(' ' || l.tags || ' ', ?) > 0",
            vec![Sql::Text(format!(" {tag} "))],
        );
    }
    let words: Vec<String> = match &ask.words {
        Value::Null => Vec::new(),
        words => {
            serde_json::from_value(words.clone()).map_err(|_| No::Asked("words are a list"))?
        }
    };
    for word in words.iter().take(64) {
        let one = like(word, "%");
        add(
            " AND (d.subject LIKE ? ESCAPE '\\' OR d.from_name LIKE ? ESCAPE '\\' OR d.from_addr LIKE ? ESCAPE '\\'
               OR d.to_list LIKE ? ESCAPE '\\' OR d.cc_list LIKE ? ESCAPE '\\' OR d.preview LIKE ? ESCAPE '\\')",
            vec![one; 6],
        );
    }
    let mut from = None;
    if !ask.after.is_empty() {
        let mut parts = ask.after.splitn(3, '/');
        let mut number = || parts.next().and_then(|p| p.parse::<i64>().ok());
        let (Some(date), Some(uid)) = (number(), number()) else {
            return Err(No::Asked("after isn't an answer's next"));
        };
        let folder = parts.next().unwrap_or_default().to_string();
        from = Some((date, uid, folder.clone()));
        add(
            " AND (l.date, l.uid, l.folder) < (?, ?, ?)",
            vec![Sql::Integer(date), Sql::Integer(uid), Sql::Text(folder)],
        );
    }
    add(
        " ORDER BY l.date DESC, l.uid DESC, l.folder DESC LIMIT ?",
        vec![Sql::Integer(most as i64)],
    );
    let mut found = db
        .prepare(&sql)?
        .query_map(params_from_iter(with), message)?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    let place = |m: &Message| (m.date, i64::from(m.uid), m.folder.clone());
    let open = found.len();
    found.extend(
        (super::drafts::listed(db, &ask.account)?.into_iter())
            .filter(|m| !ask.in_folder || m.folder == ask.folder)
            .filter(|m| !ask.has_until || m.date <= ask.until)
            .filter(|_| !ask.unread_only && !ask.starred_only && ask.tags.is_empty())
            .filter(|m| words.iter().all(|w| m.has(w)))
            .filter(|m| from.as_ref().is_none_or(|from| place(m) < *from)),
    );
    if found.len() > open {
        found.sort_by_cached_key(|m| std::cmp::Reverse(place(m)));
        found.truncate(most);
    }
    let full = found.len() == most;
    let (messages, cut) = page(found);
    let next = messages
        .last()
        .filter(|_| full || cut)
        .map(next)
        .unwrap_or_default();
    Ok(json!({"messages": messages, "next": next}))
}

/// Where the archive saw a message in the account, first seen first.
fn places(db: &Connection, account: &str, id: i64) -> rusqlite::Result<Vec<Place>> {
    db.prepare(
        "SELECT folder, uidvalidity, uid, seen_at, coalesce(gone_at, 0) FROM archive_places
         WHERE message = ?1 AND account = ?2 ORDER BY seen_at, folder, uid",
    )?
    .query_map(params![id, account], |r| {
        Ok(Place {
            folder: r.get(0)?,
            uidvalidity: r.get(1)?,
            uid: r.get(2)?,
            seen_at: r.get(3)?,
            gone_at: r.get(4)?,
        })
    })?
    .collect()
}

/// The archive's message `id` as the account's archive has it; none where the account never had it.
fn kept(db: &Connection, account: &str, id: i64) -> rusqlite::Result<Option<Message>> {
    let archived = places(db, account, id)?;
    if archived.is_empty() {
        return Ok(None);
    }
    Ok(db
        .prepare_cached(KEPT)?
        .query_row(params![account, ARCHIVE, id], message)
        .optional()?
        .map(|m| Message { archived, ..m }))
}

fn header(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let found = if ask.folder == ARCHIVE {
        let id = if ask.message_id.is_empty() {
            Some(i64::from(ask.uid))
        } else {
            db.query_row(
                "SELECT max(m.id) FROM archive_messages m WHERE m.message_id = ?1
                 AND EXISTS (SELECT 1 FROM archive_places p WHERE p.message = m.id AND p.account = ?2)",
                params![ask.message_id, ask.account],
                |r| r.get(0),
            )?
        };
        id.map(|id| kept(db, &ask.account, id))
            .transpose()?
            .flatten()
    } else if ask.message_id.is_empty() {
        let sql = format!("{LISTED} WHERE l.account = ?1 AND l.folder = ?2 AND l.uid = ?3");
        db.query_row(&sql, params![ask.account, ask.folder, ask.uid], message)
            .optional()?
    } else {
        let uid: Option<u32> = db.query_row(
            "SELECT max(l.uid) FROM archive_messages m JOIN archive_places p ON p.message = m.id
             JOIN listed l ON l.account = p.account AND l.folder = p.folder AND l.uid = p.uid AND l.message = m.id
             WHERE m.message_id = ?3 AND p.account = ?1 AND p.folder = ?2",
            params![ask.account, ask.folder, ask.message_id],
            |r| r.get(0),
        )?;
        let sql = format!("{LISTED} WHERE l.account = ?1 AND l.folder = ?2 AND l.uid = ?3");
        db.query_row(&sql, params![ask.account, ask.folder, uid], message)
            .optional()?
    };
    let found =
        match found {
            None if ask.folder != ARCHIVE => super::drafts::listed(db, &ask.account)?
                .into_iter()
                .find(|m| {
                    m.folder == ask.folder
                        && if ask.message_id.is_empty() {
                            m.uid == ask.uid
                        } else {
                            m.message_id == ask.message_id
                        }
                }),
            found => found,
        };
    Ok(match found {
        Some(m) => json!({"found": true, "message": m}),
        None => json!({"found": false}),
    })
}

fn uids(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let mut found: Vec<u32> = db
        .prepare(
            "SELECT uid FROM listed WHERE account = ?1 AND folder = ?2 AND uid BETWEEN ?3 AND ?4
             ORDER BY uid LIMIT ?5",
        )?
        .query_map(
            params![ask.account, ask.folder, ask.low, ask.high, UIDS as i64 + 1],
            |r| r.get(0),
        )?
        .collect::<rusqlite::Result<_>>()?;
    let open = super::drafts::listed(db, &ask.account)?;
    found.extend(
        (open.iter())
            .filter(|m| m.folder == ask.folder && (ask.low..=ask.high).contains(&m.uid))
            .map(|m| m.uid),
    );
    let more = found.len() > UIDS;
    found.truncate(UIDS);
    Ok(json!({"uids": found, "more": more}))
}

fn tags(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let accounts = serde_json::to_string(&ask.accounts)?;
    let tags: Vec<String> = db
        .prepare(
            "SELECT DISTINCT tags FROM listed WHERE tags > ?1 AND account IN (SELECT value FROM json_each(?2))
             ORDER BY tags LIMIT 200",
        )?
        .query_map(params![ask.after, accounts], |r| r.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    let next = if tags.len() == 200 {
        tags[199].clone()
    } else {
        String::new()
    };
    Ok(json!({"tags": tags, "next": next}))
}

/// A folder's messages as a check compares them, from UID `low` up: those the mailbox has, so no open draft.
fn checked(db: &Connection, ask: &Ask) -> Result<Value, No> {
    if ask.to_archive_below != 0 {
        return Err(No::Asked("what isn't archived is known here alone"));
    }
    let mut flags: Vec<(u32, Value)> = db
        .prepare(
            "SELECT uid, seen, flagged, answered, draft, tags FROM listed
             WHERE account = ?1 AND folder = ?2 AND uid >= ?3 ORDER BY uid LIMIT ?4",
        )?
        .query_map(
            params![ask.account, ask.folder, ask.low, FLAGS as i64 + 1],
            |r| {
                let uid: u32 = r.get(0)?;
                Ok((uid, json!({"uid": uid, "seen": r.get::<_, bool>(1)?, "flagged": r.get::<_, bool>(2)?,
                    "answered": r.get::<_, bool>(3)?, "draft": r.get::<_, bool>(4)?, "tags": r.get::<_, String>(5)?})))
            },
        )?
        .collect::<rusqlite::Result<_>>()?;
    let next = if flags.len() > FLAGS {
        flags[FLAGS].0
    } else {
        0
    };
    flags.truncate(FLAGS);
    let flags: Vec<Value> = flags.into_iter().map(|(_, f)| f).collect();
    Ok(json!({"flags": flags, "next": next}))
}

fn body_read(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let (account, folder, uid) = of_key(&ask.key).ok_or(No::Asked("not a message's key"))?;
    let id: Option<i64> = if folder == ARCHIVE {
        (!places(db, account, i64::from(uid))?.is_empty()).then_some(i64::from(uid))
    } else if folder == ASKED {
        None
    } else {
        db.query_row(
            "SELECT message FROM listed WHERE account = ?1 AND folder = ?2 AND uid = ?3",
            params![account, folder, uid],
            |r| r.get(0),
        )
        .optional()?
    };
    let raw: Option<Vec<u8>> = match id {
        Some(id) => Some(db.query_row(
            "SELECT raw FROM archive_messages WHERE id = ?1",
            params![id],
            |r| r.get(0),
        )?),
        None if folder == ASKED => super::letters::raw_of(db, account, uid)?,
        None if folder != ARCHIVE && uid >= super::drafts::FIRST => {
            super::drafts::raw_of(db, account, uid)?
        }
        None => None,
    };
    let Some(raw) = raw else {
        return Ok(json!({"found": false}));
    };
    let parts = if raw.len() <= PIECE {
        0
    } else {
        raw.len().div_ceil(PIECE)
    };
    let piece = if parts == 0 && !ask.alone {
        Some(raw.as_slice())
    } else {
        raw.chunks(PIECE).nth(ask.part)
    };
    Ok(match piece {
        Some(piece) => json!({"found": true, "raw": STANDARD.encode(piece), "parts": parts,
            "size": raw.len(), "hash": hash(&raw)}),
        None => json!({"found": false, "parts": parts}),
    })
}

/// The folder's messages whose whole text has every word, the newest first: what the mail server would find.
fn search_text(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let words: Vec<String> = match &ask.words {
        Value::Null => Vec::new(),
        words => {
            serde_json::from_value(words.clone()).map_err(|_| No::Asked("words are a list"))?
        }
    };
    let query = every_word(&words.join(" "));
    if query.is_empty() {
        return Ok(json!({ "uids": [] }));
    }
    let mut with: Vec<Sql> = [&ask.account, &ask.folder, &query]
        .map(|text| Sql::Text(text.clone()))
        .into();
    let mut sql = String::from(
        "SELECT uid FROM listed WHERE account = ? AND folder = ?
             AND message IN (SELECT rowid FROM archive_text WHERE archive_text MATCH ?)",
    );
    for tag in ask.tags.iter().take(20) {
        sql.push_str(" AND instr(' ' || tags || ' ', ?) > 0");
        with.push(Sql::Text(format!(" {tag} ")));
    }
    sql.push_str(" ORDER BY date DESC, uid DESC LIMIT ?");
    with.push(Sql::Integer(TEXTS as i64));
    let uids: Vec<u32> = db
        .prepare(&sql)?
        .query_map(params_from_iter(with), |r| r.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    Ok(json!({ "uids": uids }))
}

fn search_archive(db: &Connection, ask: &Ask) -> Result<Value, No> {
    let typed = ask.words.as_str().unwrap_or_default();
    let query = every_word(typed);
    if query.is_empty() || ask.most == 0 {
        return Ok(json!({ "messages": [] }));
    }
    let ids: Vec<i64> = db
        .prepare(
            "SELECT rowid FROM archive_text WHERE archive_text MATCH ?1 ORDER BY rank LIMIT ?2",
        )?
        .query_map(params![query, ask.most.min(PAGE) as i64], |r| r.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    let mut found = Vec::new();
    for id in ids {
        // In the account that saw it first, once.
        let account: Option<String> = db
            .prepare_cached(
                "SELECT account FROM archive_places WHERE message = ?1 ORDER BY seen_at, account LIMIT 1",
            )?
            .query_row(params![id], |r| r.get(0))
            .optional()?;
        if let Some(account) = account {
            found.extend(kept(db, &account, id)?);
        }
    }
    Ok(json!({ "messages": page(found).0 }))
}

fn complete(db: &Connection, ask: &Ask) -> Result<Value, No> {
    if ask.begins.is_empty() || ask.most == 0 {
        return Ok(json!({ "addresses": [] }));
    }
    let rows = db
        .prepare(
            "SELECT addr, name, used, last FROM known_addresses WHERE addr LIKE ?1 ESCAPE '\\'
             OR name LIKE ?1 ESCAPE '\\' OR name LIKE ?2 ESCAPE '\\' ORDER BY used DESC, last DESC, addr LIMIT ?3",
        )?
        .query_map(
            params![like(&ask.begins, ""), like(&ask.begins, "% "), ask.most.min(PAGE) as i64],
            |r| {
                Ok(json!({"addr": r.get::<_, String>(0)?, "name": r.get::<_, String>(1)?,
                    "used": r.get::<_, i64>(2)?, "last": r.get::<_, i64>(3)?}))
            },
        )?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    Ok(json!({ "addresses": rows }))
}

/// The addresses ix knew, taken over once by hand (`tuimail session --take-addresses`): a line each of JSON,
/// `{"addr", "name", "used", "last"}`. One that is there gets what is higher.
pub fn take_addresses(db: &mut Connection, lines: &str) -> Result<usize> {
    #[derive(Deserialize)]
    struct Known {
        addr: String,
        name: String,
        used: i64,
        last: i64,
    }
    let tx = db.transaction()?;
    let mut taken = 0;
    for line in lines.lines().filter(|l| !l.trim().is_empty()) {
        // Never with what stands there.
        let k: Known = serde_json::from_str(line)
            .map_err(|_| anyhow!("line {} isn't an address", taken + 1))?;
        tx.execute(
            "INSERT INTO known_addresses (addr, name, used, last) VALUES (?1, ?2, ?3, ?4)
             ON CONFLICT(addr) DO UPDATE SET name = CASE WHEN excluded.name = '' THEN name ELSE excluded.name END,
                 used = max(used, excluded.used), last = max(last, excluded.last)",
            params![k.addr.to_lowercase(), k.name, k.used, k.last],
        )?;
        taken += 1;
    }
    tx.commit()?;
    Ok(taken)
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::*;
    use crate::relay::vault::{Key, Vault};

    fn store() -> (std::path::PathBuf, Key) {
        let dir = std::env::temp_dir().join(format!(
            "tuimail-calls-{}-{}",
            std::process::id(),
            chrono::Utc::now().timestamp_nanos_opt().unwrap_or(0)
        ));
        std::fs::create_dir_all(&dir).unwrap();
        (dir, Key::from_hex(&"cd".repeat(32)).unwrap())
    }

    #[test]
    fn the_calls_store_cannot_be_written_through() {
        let (dir, key) = store();
        let path = dir.join("session.db");
        let vault = Vault::open(&path, &key).unwrap();
        let db = Vault::read_alone(&path, &key).unwrap();
        for change in [
            "DELETE FROM archive_messages",
            "UPDATE credentials SET secret = ''",
            "CREATE TABLE x (y)",
        ] {
            assert!(db.execute(change, []).is_err());
        }
        assert!(
            db.execute_batch("PRAGMA query_only = OFF; DELETE FROM listed;")
                .is_err()
        );
        drop(vault);
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn a_question_that_is_broken_is_an_error_not_a_crash() {
        let (dir, key) = store();
        let path = dir.join("session.db");
        let _vault = Vault::open(&path, &key).unwrap();
        let reader = Reader::new(vec![Vault::read_alone(&path, &key).unwrap()]);
        for (name, body) in [
            ("find", r#"{"most": 5, "after": "x"}"#),
            ("find", r#"{"most": 5, "words": 3}"#),
            ("find", "{"),
            ("send", "{}"),
            ("body-read", r#"{"key": "99999999999999999999:a"}"#),
            ("body-read", r#"{"key": "2:\u00e9\u00e93:abc0000000001"}"#),
            ("body-read", r#"{"key": "1:\u00e9"}"#),
        ] {
            assert!(!matches!(
                reader.answer(name, body.as_bytes()),
                Err(No::Failed(_))
            ));
        }
        for typed in ["\"unclosed", "a* NOT", "* OR (", "subject:x", ""] {
            let body = json!({"words": typed, "most": 5}).to_string();
            assert!(reader.answer("search-archive", body.as_bytes()).is_ok());
        }
        let _ = std::fs::remove_dir_all(dir);
    }
}
