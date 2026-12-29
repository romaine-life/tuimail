//! The whole store as one sealed file: what the NAS keeps of each night (`/backup`), and `tuimail session --take-copy
//! FILE --key-file FILE` ("-": its input), which puts one into an empty database. Every table as it stood at one
//! moment, sealed here with the store's key before it leaves, so that nothing of the mail can be read where it lies.
//!
//! The file: its first line; pieces, each its length and that many sealed bytes; no length, and its last line. A piece
//! says which copy it is of and its own number, so that one that is missing, moved or another night's is seen.

use std::io::Read;

use anyhow::{Context, Result, bail, ensure};
use axum::body::Bytes;
use futures::{SinkExt, StreamExt};
use serde::{Deserialize, Serialize};
use tokio::sync::mpsc::Sender;

use super::db::{Place, Seal};
use super::import::COUNTED;
use super::vault::{Key, LIVES, Vault};

const FIRST: &[u8] = b"tuimail copy 1\n";
const LAST: &[u8] = b"whole\n";
const PIECE: usize = 1 << 20;
const MOST: usize = 64 << 20; // the first copies had whole rows in a piece
const ID: usize = 16;
const TABLE: u8 = b'T';
const ROWS: u8 = b'R';
const END: u8 = b'E';

#[derive(Serialize, Deserialize)]
struct Table {
    name: String,
    columns: Vec<String>,
    rows: i64,
}

/// Those that name others last, and of each what the database doesn't make itself.
const TABLES: &str = "SELECT c.relname::text, array_agg(quote_ident(a.attname) ORDER BY a.attnum)::text[]
    FROM pg_class c JOIN pg_attribute a ON a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped AND a.attgenerated = ''
    WHERE c.relkind = 'r' AND c.relnamespace = current_schema()::regnamespace
    GROUP BY c.oid ORDER BY EXISTS (SELECT 1 FROM pg_constraint f WHERE f.conrelid = c.oid AND f.contype = 'f'), c.relname";

struct Pieces<'a> {
    seal: &'a Seal,
    id: [u8; ID],
    number: u64,
}

impl Pieces<'_> {
    fn close(&mut self, kind: u8, bytes: &[u8]) -> Result<Bytes> {
        let mut plain = Vec::with_capacity(ID + 9 + bytes.len());
        plain.extend_from_slice(&self.id);
        plain.extend_from_slice(&self.number.to_be_bytes());
        plain.push(kind);
        plain.extend_from_slice(bytes);
        self.number += 1;
        let sealed = self.seal.close(&plain)?;
        let mut out = u32::try_from(sealed.len())?.to_be_bytes().to_vec();
        out.extend_from_slice(&sealed);
        Ok(out.into())
    }
}

/// Gives the copy piece by piece. An error: what went is no copy, and its taker has to be told.
pub(super) async fn give(
    place: &Place,
    seal: &Seal,
    to: &Sender<std::io::Result<Bytes>>,
) -> Result<()> {
    let (mut client, _told) = place.long().await?;
    let tx = (client.build_transaction())
        .isolation_level(tokio_postgres::IsolationLevel::RepeatableRead)
        .read_only(true)
        .start()
        .await?;
    let mut id = [0u8; ID];
    ring::rand::SecureRandom::fill(&ring::rand::SystemRandom::new(), &mut id)
        .map_err(|_| anyhow::anyhow!("no randomness"))?;
    let mut pieces = Pieces {
        seal,
        id,
        number: 0,
    };
    let send = async |bytes: Bytes| to.send(Ok(bytes)).await.context("nobody takes it any more");
    send(Bytes::from_static(FIRST)).await?;
    for row in tx.query(TABLES, &[]).await? {
        let (name, columns): (String, Vec<String>) = (row.get(0), row.get(1));
        let rows = tx
            .query_one(&format!("SELECT count(*) FROM {name}"), &[])
            .await?
            .get(0);
        let copy = format!(
            "COPY {name} ({}) TO STDOUT (FORMAT binary)",
            columns.join(", ")
        );
        let table = Table {
            name,
            columns,
            rows,
        };
        send(pieces.close(TABLE, &serde_json::to_vec(&table)?)?).await?;
        let mut all = std::pin::pin!(tx.copy_out(&copy).await?);
        let mut held = Vec::with_capacity(PIECE);
        while let Some(some) = all.next().await {
            // A row can be a letter of 30 MB: never more than a piece of it is held besides.
            let mut some = &some?[..];
            while !some.is_empty() {
                let (now, rest) = some.split_at(some.len().min(PIECE - held.len()));
                held.extend_from_slice(now);
                some = rest;
                if held.len() == PIECE {
                    send(pieces.close(ROWS, &held)?).await?;
                    held.clear();
                }
            }
        }
        if !held.is_empty() {
            send(pieces.close(ROWS, &held)?).await?;
        }
    }
    send(pieces.close(END, b"")?).await?;
    send(Bytes::from_static(&[0; 4])).await?;
    send(Bytes::from_static(LAST)).await
}

struct Reads<'a, R> {
    from: R,
    seal: &'a Seal,
    id: Option<Vec<u8>>,
    number: u64,
}

impl<R: Read> Reads<'_, R> {
    fn next(&mut self) -> Result<(u8, Vec<u8>)> {
        let mut len = [0u8; 4];
        self.from
            .read_exact(&mut len)
            .context("the copy ends too early")?;
        let len = u32::from_be_bytes(len) as usize;
        ensure!((1..=MOST).contains(&len), "the copy isn't whole");
        let mut sealed = vec![0u8; len];
        self.from
            .read_exact(&mut sealed)
            .context("the copy ends too early")?;
        let mut plain = self.seal.open(&sealed)?;
        ensure!(plain.len() > ID + 8, "the copy isn't whole");
        let bytes = plain.split_off(ID + 9);
        let id = self.id.get_or_insert_with(|| plain[..ID].to_vec());
        ensure!(
            *id == plain[..ID] && plain[ID..ID + 8] == self.number.to_be_bytes(),
            "a piece of the copy isn't in its place"
        );
        self.number += 1;
        Ok((plain[ID + 8], bytes))
    }
}

/// Puts a copy into `place`, all of it or nothing, where no letter is and no session has lived.
pub(super) async fn take(place: &Place, key: &Key, mut from: impl Read) -> Result<Vec<String>> {
    drop(Vault::open(place, key)?); // its tables
    let mut first = [0u8; FIRST.len()];
    from.read_exact(&mut first).context("this is no copy")?;
    ensure!(first == *FIRST, "this is no copy");
    let seal = Seal::of(key);
    let mut reads = Reads {
        from,
        seal: &seal,
        id: None,
        number: 0,
    };
    let (mut client, _told) = place.long().await?;
    let tx = client.transaction().await?;
    let used = "SELECT EXISTS (SELECT 1 FROM archive_messages) OR EXISTS (SELECT 1 FROM facts WHERE name = $1)";
    let used: bool = tx.query_one(used, &[&LIVES]).await?.get(0);
    ensure!(
        !used,
        "that database is in use: a copy goes into an empty one"
    );
    let names: Vec<String> = (tx.query(TABLES, &[]).await?.iter())
        .map(|r| r.get(0))
        .collect();
    tx.batch_execute(&format!("TRUNCATE {}", names.join(", ")))
        .await?;
    let mut said = Vec::new();
    let mut next = reads.next()?;
    loop {
        match next.0 {
            TABLE => {}
            END => break,
            _ => bail!("the copy isn't whole"),
        }
        let table: Table = serde_json::from_slice(&next.1)?;
        ensure!(
            names.contains(&table.name),
            "it has a table this program doesn't know"
        );
        let copy = format!(
            "COPY {} ({}) FROM STDIN (FORMAT binary)",
            table.name,
            table.columns.join(", ")
        );
        let mut into = std::pin::pin!(tx.copy_in::<_, Bytes>(&copy).await?);
        next = loop {
            match reads.next()? {
                (ROWS, bytes) => into.send(bytes.into()).await?,
                other => break other,
            }
        };
        let came = into.finish().await?;
        ensure!(
            came == table.rows as u64,
            "{}: {came} of {} rows came",
            table.name,
            table.rows
        );
        said.push(format!("{} {came}", table.name));
    }
    let mut last = Vec::new();
    reads.from.read_to_end(&mut last)?;
    ensure!(
        last[..] == [&[0u8; 4][..], LAST].concat(),
        "the copy isn't whole"
    );
    for (table, column) in COUNTED {
        tx.batch_execute(&format!(
            "SELECT setval(pg_get_serial_sequence('{table}', '{column}'), (SELECT coalesce(max({column}), 0) + 1 FROM {table}), false)"
        ))
        .await?;
    }
    // Past every number a window was told since that night, as good as surely.
    tx.batch_execute("UPDATE last_change SET number = number + 1000000000")
        .await?;
    tx.commit().await?;
    client.batch_execute("ANALYZE").await?;
    Ok(said)
}

#[cfg(test)]
mod tests {
    use super::super::db::{self, params};
    use super::*;

    async fn file(place: &Place, key: &Key) -> Vec<u8> {
        let (to, mut from) = tokio::sync::mpsc::channel(4);
        let seal = Seal::of(key);
        let given = async {
            give(place, &seal, &to).await.unwrap();
            drop(to);
        };
        let taken = async {
            let mut all = Vec::new();
            while let Some(some) = from.recv().await {
                all.extend_from_slice(&some.unwrap());
            }
            all
        };
        tokio::join!(given, taken).1
    }

    /// A copy brings all back, can be read by nobody without the key, and one that isn't whole is none.
    #[tokio::test(flavor = "multi_thread")]
    async fn a_copy_brings_all_back_or_nothing() {
        let key = Key::from_hex(&"5a".repeat(32)).unwrap();
        let (old, new) = (db::scratch(), db::scratch());
        let vault = Vault::open(&old, &key).unwrap();
        for n in 0..50i64 {
            let raw = vault.db().seal(&vec![b'x'; 60_000]).unwrap();
            let one = "INSERT INTO archive_messages (hash, message_id, size, date, sender, recipients, subject, raw, kept_at)
                VALUES (?1, 'm', 1, 1, 'someone readable', '', '', ?2, 1)";
            (vault
                .db()
                .execute(one, params![n.to_be_bytes().to_vec(), raw]))
            .unwrap();
        }
        drop(vault);
        let copy = file(&old, &key).await;
        assert!(!copy.windows(8).any(|w| w == b"readable"));
        for broken in [&copy[..copy.len() - 3], &copy[..copy.len() / 2]] {
            assert!(take(&new, &key, broken).await.is_err());
        }
        assert!(
            take(&new, &Key::from_hex(&"5b".repeat(32)).unwrap(), &copy[..])
                .await
                .is_err()
        );
        take(&new, &key, &copy[..]).await.unwrap();
        let count = |place| {
            let vault = Vault::open(place, &key).unwrap();
            let of = "SELECT count(*) || ' ' || max(id) || ' ' || sum(length(raw)) FROM archive_messages";
            vault
                .db()
                .query_row(of, params![], |r| r.get::<_, String>(0))
                .unwrap()
        };
        assert_eq!(count(&old), count(&new));
        assert!(take(&new, &key, &copy[..]).await.is_err()); // it is in use now
    }
}
