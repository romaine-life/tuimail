//! The archive asked by the house's search (nelsong6/search-service): `GET /archive/search` and
//! `GET /archive/read`, which read and never change anything. Only a token OpenBao signed for
//! audience `tuimail-search` opens them, which no PC may ask for, only that service's account.
//! Neither what is asked nor anything of a mail goes into the log.

use std::sync::Arc;

use anyhow::Result;
use serde::Serialize;

use super::archive::{Found, words};
use super::vault::Vault;

/// How many messages one search answers at most: each is parsed for the text around the words.
pub const MOST: usize = 20;
/// Characters around the words, and of a message read in full.
const AROUND: usize = 280;
const FULL: usize = 100_000;

/// A message found, and the text around the words.
#[derive(Serialize)]
pub struct Told {
    #[serde(flatten)]
    found: Found,
    text: String,
}

/// The value of `name` in a query, its `+` and `%XX` read.
pub fn value(query: &str, name: &str) -> Option<String> {
    let raw = query
        .split('&')
        .filter_map(|pair| pair.split_once('='))
        .find(|(key, _)| *key == name)?
        .1
        .as_bytes();
    let hex = |at: usize| raw.get(at).and_then(|b| (*b as char).to_digit(16));
    let mut out = Vec::with_capacity(raw.len());
    let mut at = 0;
    while at < raw.len() {
        match (raw[at], hex(at + 1), hex(at + 2)) {
            (b'%', Some(high), Some(low)) => {
                out.push((high * 16 + low) as u8);
                at += 2;
            }
            (b'+', ..) => out.push(b' '),
            (byte, ..) => out.push(byte),
        }
        at += 1;
    }
    Some(String::from_utf8_lossy(&out).into_owned())
}

/// The words and "phrases" of what was typed, lowered: letters and digits, whatever else stands
/// between them is a space, so nothing typed is the search's syntax.
fn parts(typed: &str) -> Vec<String> {
    let clean = |text: &str| {
        text.split(|c: char| !c.is_alphanumeric())
            .filter(|w| !w.is_empty())
            .collect::<Vec<_>>()
            .join(" ")
            .to_lowercase()
    };
    let mut out = Vec::new();
    let pieces: Vec<&str> = typed.split('"').collect();
    for (i, piece) in pieces.iter().enumerate() {
        // A quote that is never closed begins no phrase.
        if i % 2 == 1 && i + 1 < pieces.len() {
            out.push(clean(piece));
        } else {
            out.extend(piece.split_whitespace().map(clean));
        }
    }
    out.retain(|p| !p.is_empty());
    out.truncate(16);
    out
}

/// The text around the first of `parts` in `body`, on one line.
fn around(body: &str, parts: &[String]) -> String {
    let line = body.split_whitespace().collect::<Vec<_>>().join(" ");
    let chars: Vec<char> = line.chars().collect();
    let low: Vec<char> = chars
        .iter()
        .map(|c| c.to_lowercase().next().unwrap_or(*c))
        .collect();
    let at = parts
        .iter()
        .filter_map(|p| {
            let p: Vec<char> = p.chars().collect();
            low.windows(p.len()).position(|w| w == p)
        })
        .min()
        .unwrap_or(0);
    let from = at.saturating_sub(AROUND / 4);
    chars[from..chars.len().min(from + AROUND)].iter().collect()
}

/// The messages with all of the words, best first; when there is none, those with some.
pub async fn search(vault: Arc<Vault>, typed: &str, most: usize) -> Result<Vec<Told>> {
    let parts = parts(typed);
    if parts.is_empty() {
        return Ok(Vec::new());
    }
    let quoted: Vec<String> = parts.iter().map(|p| format!("\"{p}\"")).collect();
    let (all, some) = (quoted.join(" "), quoted.join(" OR "));
    let found: Vec<(Found, Vec<u8>)> = tokio::task::spawn_blocking(move || {
        let most = most.clamp(1, MOST);
        let mut found = vault.search_archive(&all, most)?;
        if found.is_empty() {
            found = vault.search_archive(&some, most)?;
        }
        found
            .into_iter()
            .map(|f| Ok((vault.archived(f.id)?.unwrap_or_default(), f)))
            .map(|r: Result<_>| r.map(|(raw, f)| (f, raw)))
            .collect::<Result<_>>()
    })
    .await??;
    let mut told = Vec::with_capacity(found.len());
    for (found, raw) in found {
        let text = around(&words(raw).await, &parts);
        told.push(Told { found, text });
    }
    Ok(told)
}

/// The text of the archive's message `id`; none when there is no such message.
pub async fn read(vault: Arc<Vault>, id: i64) -> Result<Option<String>> {
    let raw = tokio::task::spawn_blocking(move || vault.archived(id)).await??;
    match raw {
        Some(raw) => Ok(Some(words(raw).await.chars().take(FULL).collect())),
        None => Ok(None),
    }
}
