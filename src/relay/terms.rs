//! The words the archive is searched by: how a letter's text is cut into them for the index, and how a question is.
//!
//! A word is a run of letters and digits, lower case, without its accents, so an address or a link is several. The
//! database is given them cut already (a tsvector, a tsquery), so both sides are cut alike and nothing typed is its
//! syntax. The subject weighs the most, then who wrote, who it went to, and the text.

use std::collections::HashMap;

use anyhow::{Result, bail};
use unicode_normalization::UnicodeNormalization;
use unicode_normalization::char::is_combining_mark;

/// The longest word, in bytes; the rest of it is left out on both sides.
const LONGEST: usize = 100;
/// Postgres keeps no place in a text past this, and no more places of a word.
const LAST_PLACE: usize = 16_383;
const PLACES: usize = 255;
/// About what an index entry may have, of the 1 MB it can: the words past it aren't found.
const MOST: usize = 800_000;

fn words(text: &str) -> impl Iterator<Item = String> + '_ {
    text.split(|c: char| !(c.is_alphanumeric() || is_combining_mark(c)))
        .filter_map(|w| {
            let mut word: String = w
                .nfd()
                .filter(|c| !is_combining_mark(*c))
                .flat_map(char::to_lowercase)
                .filter(|c| c.is_alphanumeric())
                .collect();
            let mut end = LONGEST.min(word.len());
            while !word.is_char_boundary(end) {
                end -= 1;
            }
            word.truncate(end);
            (!word.is_empty()).then_some(word)
        })
}

/// A letter's tsvector, as text: `parts` are its subject, its sender, its recipients and its text.
pub(super) fn index(parts: [&str; 4]) -> String {
    let mut all: HashMap<String, Vec<(usize, char)>> = HashMap::new();
    let (mut place, mut bytes) = (0, 0);
    for (part, weight) in parts.into_iter().zip(['A', 'B', 'C', 'D']) {
        place += 1; // no phrase goes from one into the next
        for word in words(part) {
            place += 1;
            let cost = word.len() + 12;
            let places = match all.get_mut(&word) {
                Some(places) => places,
                None if bytes + cost > MOST => continue,
                None => {
                    bytes += cost;
                    all.entry(word).or_default()
                }
            };
            let at = place.min(LAST_PLACE);
            if places.len() < PLACES && bytes < MOST && places.last().is_none_or(|l| l.0 != at) {
                bytes += 2;
                places.push((at, weight));
            }
        }
    }
    let mut out = String::with_capacity(bytes * 2);
    for (word, places) in all {
        if !out.is_empty() {
            out.push(' ');
        }
        out.push('\'');
        out.push_str(&word);
        out.push('\'');
        for (i, (at, weight)) in places.iter().enumerate() {
            out.push(if i == 0 { ':' } else { ',' });
            out.push_str(&at.to_string());
            if *weight != 'D' {
                out.push(*weight);
            }
        }
    }
    out
}

/// One word or phrase of a question; `begins`: whatever its last word begins with too.
fn term(text: &str, begins: bool, weight: &str) -> Option<String> {
    let words: Vec<String> = words(text).collect();
    let last = words.len().checked_sub(1)?;
    let all: Vec<String> = (words.iter().enumerate())
        .map(|(i, w)| {
            let begins = if begins && i == last { "*" } else { "" };
            match (begins, weight) {
                ("", "") => format!("'{w}'"),
                _ => format!("'{w}':{begins}{weight}"),
            }
        })
        .collect();
    Some(format!("({})", all.join(" <-> ")))
}

/// Every word typed, `word*` for what a word begins with; nothing else means anything. None: no word is there.
pub(super) fn every(typed: &str) -> Option<String> {
    let mut out = Vec::new();
    for piece in typed.split_whitespace() {
        let begins = piece.ends_with('*');
        let own: Vec<String> = words(piece).collect();
        let last = own.len();
        for (i, w) in own.iter().enumerate() {
            out.extend(term(w, begins && i + 1 == last, ""));
        }
    }
    out.truncate(64);
    (!out.is_empty()).then(|| out.join(" & "))
}

/// The search he can write: words, "phrases", `word*`, OR, NOT, and `subject:`, `sender:`, `recipients:`, `body:` before
/// one. An error: it isn't one.
pub(super) fn question(typed: &str) -> Result<Option<String>> {
    let mut any: Vec<String> = Vec::new(); // of these one
    let mut all: Vec<String> = Vec::new(); // each of these
    let (mut not, mut due) = (false, false);
    let mut rest = typed.trim_start();
    while !rest.is_empty() {
        let mut weight = "";
        for (name, of) in [
            ("subject:", "A"),
            ("sender:", "B"),
            ("recipients:", "C"),
            ("body:", "D"),
        ] {
            if let Some(behind) = rest.strip_prefix(name) {
                (weight, rest) = (of, behind.trim_start());
            }
        }
        let (text, phrase) = if let Some(open) = rest.strip_prefix('"') {
            let Some((phrase, behind)) = open.split_once('"') else {
                bail!("not a search the archive understands: a quote isn't closed");
            };
            rest = behind;
            (phrase, true)
        } else {
            let end = rest
                .find(|c: char| c.is_whitespace() || c == '"')
                .unwrap_or(rest.len());
            let (word, behind) = rest.split_at(end);
            rest = behind;
            (word, false)
        };
        let mut begins = text.ends_with('*');
        if phrase && let Some(behind) = rest.strip_prefix('*') {
            (begins, rest) = (true, behind);
        }
        rest = rest.trim_start();
        if !phrase && weight.is_empty() {
            match text {
                "AND" => continue,
                "OR" | "NOT" if all.is_empty() || due => {
                    bail!("not a search the archive understands: {text} stands between two words");
                }
                "OR" => {
                    any.push(std::mem::take(&mut all).join(" & "));
                    due = true;
                    continue;
                }
                "NOT" => {
                    (not, due) = (true, true);
                    continue;
                }
                _ => {}
            }
        }
        if let Some(term) = term(text, begins, weight) {
            all.push(if not { format!("!{term}") } else { term });
        }
        (not, due) = (false, false);
    }
    if due {
        bail!("not a search the archive understands: a word is missing at its end");
    }
    if !all.is_empty() {
        any.push(all.join(" & "));
    }
    any.retain(|all| !all.is_empty());
    Ok((!any.is_empty()).then(|| any.join(" | ")))
}
