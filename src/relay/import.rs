//! The session's store as it was before it moved into Postgres, an SQLCipher file, brought over: `tuimail session
//! --take-store FOLDER --key-file FILE`, by hand, beside the session that still runs on it. It reads the file alone.
//!
//! The letters first, which only ever get more: what is there already is passed over, so it can be asked again and
//! again. Then, with `--last` and that session ended, all the rest at once, as it stands; refused once a session has
//! lived on the new store, whose changes would be gone. `--check-store` reads every letter there and holds it against
//! its own hash. All say numbers alone.

use std::path::{Path, PathBuf};
use std::time::Instant;

use anyhow::{Context, Result, bail, ensure};
use rusqlite::types::ValueRef;

use super::db::{Connection, OptionalExtension, Place, Seal, Val, params};
use super::terms;
use super::vault::{Key, LIVES, Vault, fact, state};
use crate::{config, mail};

const FILE: &str = "session.db";
/// Letters read at a time: so many, but no more than so many bytes past the first.
const LETTERS: i64 = 400;
const LETTERS_BYTES: i64 = 32 << 20;
const THREADS: usize = 4;
const ROWS: usize = 500;
/// What goes over whole at the end, those first that others name.
const TABLES: [&str; 15] = [
    "credentials",
    "archive_places",
    "archive_downloads",
    "archive_details",
    "listed_folders",
    "listed",
    "listed_accounts",
    "known_addresses",
    "wishes",
    "looks",
    "changes",
    "once_answers",
    "drafts",
    "draft_versions",
    "letters",
];
/// Of those, what is sealed there.
const SEALED: [(&str, &str); 3] = [
    ("credentials", "secret"),
    ("drafts", "raw"),
    ("letters", "raw"),
];
/// Their columns whose next number the database gives.
pub(super) const COUNTED: [(&str, &str); 4] = [
    ("archive_messages", "id"),
    ("wishes", "id"),
    ("changes", "id"),
    ("letters", "n"),
];

struct Letter {
    id: i64,
    hash: Vec<u8>,
    message_id: String,
    size: i64,
    date: i64,
    sender: String,
    recipients: String,
    subject: String,
    raw: Vec<u8>,
    kept_at: i64,
}

fn old(folder: &Path, key: &Key) -> Result<rusqlite::Connection> {
    let path = folder.join(FILE);
    let flags =
        rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY | rusqlite::OpenFlags::SQLITE_OPEN_NOFOLLOW;
    let db = rusqlite::Connection::open_with_flags(&path, flags)
        .with_context(|| format!("cannot open {}", config::shown(&path)))?;
    db.execute_batch(&format!(
        "PRAGMA key = \"x'{}'\"; PRAGMA query_only = ON;",
        key.hex()
    ))?;
    db.query_row("SELECT count(*) FROM sqlite_master", [], |_| Ok(()))
        .context("the key isn't that store's, or this build has no SQLCipher")?;
    Ok(db)
}

pub(super) fn main(args: &[String]) -> Result<()> {
    let (mut folder, mut key, mut last, mut check) = (None, None, false, false);
    let mut args = args.iter();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--take-store" => folder = args.next().map(PathBuf::from),
            "--key-file" => key = args.next().map(PathBuf::from),
            "--last" => last = true,
            "--check-store" => check = true,
            _ => bail!(
                "usage: --take-store FOLDER --key-file FILE [--last], or --check-store --key-file FILE"
            ),
        }
    }
    let key = Key::read(&key.context("--key-file is needed")?)?;
    let place = Place::from_env()?;
    drop(Vault::open(&place, &key)?); // its tables
    let mut new = Connection::new(&place, Seal::of(&key));
    if check {
        return checked(&new);
    }
    let old = old(&folder.context("--take-store needs its folder")?, &key)?;
    if fact(&new, LIVES)?.is_some() {
        bail!("a session lives on the new store already: nothing is taken any more");
    }
    letters(&old, &mut new)?;
    if last {
        rest(&old, &mut new)?;
    }
    Ok(())
}

fn letters(old: &rusqlite::Connection, new: &mut Connection) -> Result<()> {
    let begun = Instant::now();
    let mut after: i64 = new.query_row(
        "SELECT coalesce(max(id), 0) FROM archive_messages",
        params![],
        |r| r.get(0),
    )?;
    let mut done = 0;
    loop {
        let mut some = Vec::new();
        let mut bytes = 0;
        {
            let mut next = old.prepare_cached(
                "SELECT id, hash, message_id, size, date, sender, recipients, subject, raw, kept_at FROM archive_messages
                 WHERE id > ?1 ORDER BY id LIMIT ?2",
            )?;
            let mut rows = next.query(rusqlite::params![after, LETTERS])?;
            while let Some(r) = rows.next()? {
                let one = Letter {
                    id: r.get(0)?,
                    hash: r.get(1)?,
                    message_id: r.get(2)?,
                    size: r.get(3)?,
                    date: r.get(4)?,
                    sender: r.get(5)?,
                    recipients: r.get(6)?,
                    subject: r.get(7)?,
                    raw: r.get(8)?,
                    kept_at: r.get(9)?,
                };
                bytes += one.size;
                some.push(one);
                if bytes > LETTERS_BYTES {
                    break;
                }
            }
        }
        let Some(end) = some.last().map(|l| l.id) else {
            break;
        };
        // The words, and the sealing, on threads with a big stack: HTML can nest deeply.
        let seal = new.its_seal();
        let share = some.len().div_ceil(THREADS);
        let ready: Vec<Vec<(String, Result<Vec<u8>>)>> = std::thread::scope(|scope| {
            let all: Vec<_> = some
                .chunks(share)
                .map(|part| {
                    let seal = seal.clone();
                    std::thread::Builder::new()
                        .stack_size(256 << 20)
                        .spawn_scoped(scope, move || {
                            part.iter()
                                .map(|l| {
                                    let text = mail::contained(|| {
                                        mail::parse(&l.raw).map(|p| mail::plain_text(&p))
                                    });
                                    let text = text.flatten().unwrap_or_default();
                                    (
                                        terms::index([&l.subject, &l.sender, &l.recipients, &text]),
                                        seal.close(&l.raw),
                                    )
                                })
                                .collect::<Vec<_>>()
                        })
                })
                .collect();
            all.into_iter()
                .map(|t| {
                    t.map_err(anyhow::Error::from)?
                        .join()
                        .map_err(|_| anyhow::anyhow!("a thread ended"))
                })
                .collect::<Result<_>>()
        })?;
        let tx = new.transaction()?;
        for (l, (words, sealed)) in some.iter().zip(ready.into_iter().flatten()) {
            tx.execute(
                "INSERT INTO archive_messages (id, hash, message_id, size, date, sender, recipients, subject, raw, kept_at)
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                params![l.id, l.hash, l.message_id, l.size, l.date, l.sender, l.recipients, l.subject, sealed?, l.kept_at],
            )?;
            tx.execute(
                "INSERT INTO archive_text (message, words) VALUES (?1, ?2::text::tsvector)",
                params![l.id, words],
            )?;
        }
        tx.commit()?;
        done += some.len();
        if done / 10_000 != (done - some.len()) / 10_000 {
            println!("{done} letters, {} s", begun.elapsed().as_secs());
        }
        after = end;
    }
    let count = "SELECT count(*), coalesce(max(id), 0) FROM archive_messages";
    let there: (i64, i64) = old.query_row(count, [], |r| Ok((r.get(0)?, r.get(1)?)))?;
    let here: (i64, i64) = new.query_row(count, params![], |r| Ok((r.get(0)?, r.get(1)?)))?;
    println!(
        "letters: {done} taken in {} s; there {}, here {}",
        begun.elapsed().as_secs(),
        there.0,
        here.0
    );
    Ok(())
}

fn rest(old: &rusqlite::Connection, new: &mut Connection) -> Result<()> {
    let begun = Instant::now();
    let mut counts = Vec::new();
    let tx = new.transaction()?;
    tx.execute_batch(&format!("TRUNCATE {}", TABLES.join(", ")))?;
    for table in TABLES {
        // The columns that both have, by the new one's names.
        let columns: Vec<String> = tx
            .prepare(
                "SELECT column_name::text FROM information_schema.columns
                 WHERE table_name = ?1::text AND table_schema = current_schema() AND is_generated = 'NEVER' ORDER BY ordinal_position",
            )?
            .query_map(params![table], |r| r.get(0))?
            .collect::<super::db::Result<_>>()?;
        // An older night's copy hasn't all of them.
        let theirs: Vec<String> = old
            .prepare("SELECT name FROM pragma_table_info(?1)")?
            .query_map([table], |r| r.get(0))?
            .collect::<rusqlite::Result<_>>()?;
        if theirs.is_empty() {
            counts.push(format!("{table} (none there yet)"));
            continue;
        }
        let columns: Vec<String> = (columns.into_iter())
            .filter(|c| theirs.contains(c))
            .collect();
        ensure!(!columns.is_empty(), "{table} isn't in both");
        let sealed = SEALED
            .iter()
            .find(|(t, _)| *t == table)
            .and_then(|(_, c)| columns.iter().position(|x| x == c));
        let mut all = old.prepare(&format!("SELECT {} FROM {table}", columns.join(", ")))?;
        let mut rows = all.query([])?;
        let (mut values, mut held, mut count) = (Vec::new(), 0, 0);
        let put = |values: &mut Vec<Val>, held: &mut usize| -> Result<()> {
            if *held > 0 {
                let one = format!("({})", vec!["?"; columns.len()].join(", "));
                let sql = format!(
                    "INSERT INTO {table} ({}) VALUES {}",
                    columns.join(", "),
                    vec![one; *held].join(", ")
                );
                tx.execute(&sql, values)?;
            }
            values.clear();
            *held = 0;
            Ok(())
        };
        while let Some(r) = rows.next()? {
            for i in 0..columns.len() {
                let value = match r.get_ref(i)? {
                    ValueRef::Text(t) if sealed == Some(i) => Val::Bytes(tx.seal(t)?),
                    ValueRef::Blob(b) if sealed == Some(i) => Val::Bytes(tx.seal(b)?),
                    ValueRef::Null => Val::Null,
                    ValueRef::Integer(n) => Val::Int(n),
                    ValueRef::Text(t) => Val::Text(String::from_utf8_lossy(t).into_owned()),
                    ValueRef::Blob(b) => Val::Bytes(b.to_vec()),
                    ValueRef::Real(_) => bail!("{table} has a number of another kind"),
                };
                values.push(value);
            }
            held += 1;
            count += 1;
            if held == ROWS {
                put(&mut values, &mut held)?;
            }
        }
        put(&mut values, &mut held)?;
        let here: i64 = tx.query_row(&format!("SELECT count(*) FROM {table}"), params![], |r| {
            r.get(0)
        })?;
        ensure!(here == count, "{table}: {here} of {count} came over");
        counts.push(format!("{table} {here}"));
    }
    let count = "SELECT count(*), coalesce(max(id), 0) FROM archive_messages";
    let there: (i64, i64) = old.query_row(count, [], |r| Ok((r.get(0)?, r.get(1)?)))?;
    let here: (i64, i64) = tx.query_row(count, params![], |r| Ok((r.get(0)?, r.get(1)?)))?;
    ensure!(
        there == here,
        "the letters aren't all here: is a session still writing the old store?"
    );
    for (table, column) in COUNTED {
        tx.query_row(
            &format!(
                "SELECT setval(pg_get_serial_sequence('{table}', '{column}'), (SELECT coalesce(max({column}), 0) + 1 FROM {table}), false)"
            ),
            params![],
            |_| Ok(()),
        )?;
    }
    // Past every number a window was told.
    let told: i64 = old.query_row("SELECT number FROM last_change", [], |r| r.get(0))?;
    tx.execute(
        "UPDATE last_change SET number = greatest(number, ?1) + 1",
        params![told],
    )?;
    let as_of: i64 = old.query_row("PRAGMA user_version", [], |r| r.get(0))?;
    state(&tx, "described as", as_of)?;
    tx.commit()?;
    println!(
        "the rest, in {} ms: {}",
        begun.elapsed().as_millis(),
        counts.join(", ")
    );
    Ok(())
}

fn checked(new: &Connection) -> Result<()> {
    let begun = Instant::now();
    let (mut after, mut good, mut bad, mut bytes) = (0i64, 0u64, 0u64, 0u64);
    loop {
        let some: Vec<(i64, Vec<u8>, Vec<u8>)> = new
            .prepare(
                "SELECT id, hash, raw FROM archive_messages WHERE id > ?1 ORDER BY id LIMIT 100",
            )?
            .query_map(params![after], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)))?
            .collect::<super::db::Result<_>>()?;
        let Some(end) = some.last().map(|l| l.0) else {
            break;
        };
        for (_, hash, sealed) in &some {
            let raw = new.unseal(sealed);
            let same = raw.is_ok_and(|raw| {
                bytes += raw.len() as u64;
                ring::digest::digest(&ring::digest::SHA256, &raw).as_ref() == hash.as_slice()
            });
            if same { good += 1 } else { bad += 1 }
        }
        after = end;
    }
    let words: Option<i64> = new
        .query_row(
            "SELECT count(*) FROM archive_messages m WHERE NOT EXISTS (SELECT 1 FROM archive_text t WHERE t.message = m.id)",
            params![],
            |r| r.get(0),
        )
        .optional()?;
    println!(
        "{good} letters are as their hash says, {bad} aren't, {} without words; {bytes} bytes, in {} s",
        words.unwrap_or(0),
        begun.elapsed().as_secs()
    );
    ensure!(bad == 0, "not every letter is whole");
    Ok(())
}
