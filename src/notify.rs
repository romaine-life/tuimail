//! Notifications for new mail, sent to the terminal as escape codes: the
//! terminal shows them as the system's own notifications, which also works
//! over SSH. Which code depends on the terminal ([`detect`]). The same code
//! as tuigram's. In a pane of the world a notification is a typed `Notify`
//! request to the world instead (ATT-55, [`delivery`]).
//!
//! Only unread mail that arrives in an inbox while tuimail runs is told
//! about; [`Notifier`] batches what arrives together.

use std::io::Write;
use std::time::Duration;

use base64::Engine;
use serde::{Deserialize, Serialize};
use tokio::time::Instant;

use crate::text;

/// How notifications reach the terminal, set in `settings.toml`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Notifications {
    /// Picked from the terminal tuimail runs in.
    #[default]
    Auto,
    Off,
    /// The bell: most terminals bounce the dock icon or mark the tab.
    Bell,
    /// Text only: iTerm2, Ghostty, kitty, WezTerm, foot.
    Osc9,
    /// A title and text: Ghostty, WezTerm, Konsole, foot, kitty, Windows
    /// Terminal (once `compatibility.allowOSC777` is on).
    Osc777,
    /// A title and text, shown only while the window is in the background:
    /// kitty, foot, Konsole.
    Osc99,
}

impl Notifications {
    /// `Auto` turned into what the terminal understands.
    pub fn resolve(self, env: impl Fn(&str) -> Option<String>) -> Notifications {
        match self {
            Notifications::Auto => detect(env),
            other => other,
        }
    }
}

/// The best notification code for the terminal, from what it says about
/// itself in the environment. Inside ordos, `TERM_PROGRAM` is ordos, but the
/// other variables come from the terminal ordos was started in.
pub fn detect(env: impl Fn(&str) -> Option<String>) -> Notifications {
    let is = |name: &str, value: &str| env(name).is_some_and(|v| v == value);
    let set = |name: &str| env(name).is_some_and(|v| !v.is_empty());
    let term = env("TERM").unwrap_or_default();
    if set("KITTY_WINDOW_ID")
        || term == "xterm-kitty"
        || term.starts_with("foot")
        || set("KONSOLE_VERSION")
    {
        Notifications::Osc99
    } else if is("TERM_PROGRAM", "ghostty")
        || set("GHOSTTY_RESOURCES_DIR")
        || is("TERM_PROGRAM", "WezTerm")
        || set("WEZTERM_PANE")
        || set("WT_SESSION")
    {
        Notifications::Osc777
    } else if is("TERM_PROGRAM", "iTerm.app") || is("LC_TERMINAL", "iTerm2") {
        Notifications::Osc9
    } else {
        Notifications::Bell
    }
}

/// One notification, ready to send.
#[derive(Debug, PartialEq)]
pub struct Alert {
    pub title: String,
    pub body: String,
}

/// How an alert goes out.
#[derive(Debug, PartialEq)]
pub enum Delivery {
    /// An escape code written to the terminal tuimail draws on.
    Code(String),
    /// A typed `Notify` to the world tuimail's pane is in (ATT-55): the world shows it, so no
    /// escape code passes between the world's own pieces.
    World(Alert),
}

/// Whether tuimail runs in a pane of a world, which takes a notification as a typed
/// request: asked of the worlds once (the language's `World::connect_caller`), never read
/// from an environment variable.
pub fn in_world() -> bool {
    static IN_WORLD: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *IN_WORLD
        .get_or_init(|| at_language::World::connect_caller().is_ok_and(|mine| mine.pane.is_some()))
}

/// Listens, on a thread of its own, for the world's move to this tuimail (ordos.md 5.2,
/// tuimail's move = "message"): a typed Moving becomes [`AppEvent::Moving`], and the app
/// restarts onto the new build at its next safe moment. It hears on one connection for the
/// world's life: the sessions role carries it across its own move, so its end means the
/// world is gone, which is logged once with what tuimail no longer hears.
pub fn follow_moves(tx: tokio::sync::mpsc::UnboundedSender<crate::app::AppEvent>) {
    std::thread::spawn(move || {
        let Ok(mine) = at_language::World::connect_caller() else {
            crate::logfile::note("no world to hear: tuimail hears no move", None);
            return;
        };
        if mine.pane.is_none() {
            return;
        }
        let world = mine.world;
        // Clients attaching and detaching too: a session no client is attached to is out of
        // sight, so a move reaching a tuimail nobody shows moves it at once (TUI-20).
        let Ok(moves) = world.subscribe(at_language::Subscribe {
            events: vec![
                at_language::EventKind::EventMoving as i32,
                at_language::EventKind::EventClientAttached as i32,
                at_language::EventKind::EventClientDetached as i32,
            ],
            ..Default::default()
        }) else {
            crate::logfile::warning(
                "the world refused to tell tuimail of its moves: it hears no move",
                None,
            );
            return;
        };
        let attached = || {
            let _ = tx.send(crate::app::AppEvent::Attached(session_attached()));
        };
        attached();
        for event in moves {
            match event.event {
                Some(at_language::event::Event::Moving(m)) if m.role == "tuimail" => {
                    if tx
                        .send(crate::app::AppEvent::Moving { exe: m.exe })
                        .is_err()
                    {
                        return;
                    }
                }
                Some(
                    at_language::event::Event::ClientAttached(_)
                    | at_language::event::Event::ClientDetached(_),
                ) => attached(),
                _ => {}
            }
        }
        crate::logfile::warning(
            "the world's connection ended, so its world is gone: tuimail no longer hears the world's moves",
            None,
        );
    });
}

/// Whether a client of the world is attached to this tuimail's session, asked on a connection
/// of its own (the one that hears moves is a subscription). One the world can't answer counts
/// as attached, as tuimail took it before it asked (TUI-20).
fn session_attached() -> bool {
    let Ok(mine) = at_language::World::connect_caller() else {
        return true;
    };
    let field = at_language::FieldRef {
        field: Some(at_language::field_ref::Field::Known(
            at_language::Field::SessionAttached as i32,
        )),
    };
    let Ok(record) = mine.world.query(at_language::Query {
        target: Some(at_language::Target {
            target: Some(at_language::target::Target::Caller(at_language::Caller {})),
        }),
        fields: vec![field.clone()],
    }) else {
        return true;
    };
    attached_in(&record, &field)
}

/// Whether a record's `session_attached` says a client is attached (absent: one is).
fn attached_in(record: &at_language::Record, field: &at_language::FieldRef) -> bool {
    match record
        .values
        .iter()
        .find(|fv| fv.field.as_ref() == Some(field))
        .and_then(|fv| fv.value.as_ref())
        .and_then(|v| v.value.as_ref())
    {
        Some(at_language::value::Value::Number(n)) => *n > 0,
        _ => true,
    }
}

/// Starts this pane again on the build whose ordos.exe is `exe`, with the arguments this
/// tuimail started with: a typed `PaneRespawn` of the caller's pane, which ends this process.
pub fn respawn_onto(exe: &str, args: &[String]) -> anyhow::Result<()> {
    let mine = at_language::World::connect_caller()?;
    let mut argv = vec![exe.to_string(), "tuimail".to_string()];
    argv.extend(args.iter().cloned());
    mine.world.pane_respawn(at_language::PaneRespawn {
        target: Some(at_language::Target {
            target: Some(at_language::target::Target::Caller(at_language::Caller {})),
        }),
        kill: true,
        program: Some(at_language::Program {
            argv,
            ..Default::default()
        }),
    })?;
    // The world is ending this process.
    loop {
        std::thread::park();
    }
}

/// How `alert` goes out with `method`, or `None` if nothing should. `id` tells
/// notifications apart, for terminals that track them. In the world the bell is
/// still the terminal's bell (the world rings it), and every other code is a
/// typed `Notify` instead.
pub fn delivery(method: Notifications, alert: &Alert, id: u64, in_world: bool) -> Option<Delivery> {
    match method {
        Notifications::Auto | Notifications::Off => None,
        Notifications::Bell => Some(Delivery::Code("\x07".into())),
        _ if in_world => Some(Delivery::World(Alert {
            title: plain(&alert.title),
            body: plain(&alert.body),
        })),
        _ => escape(method, alert, id).map(Delivery::Code),
    }
}

/// The escape code that shows `alert` on a terminal, or `None` if nothing
/// should go out. `id` tells notifications apart, for terminals that track them.
pub fn escape(method: Notifications, alert: &Alert, id: u64) -> Option<String> {
    // The codes end at a control character, and a `;` separates fields.
    let title = plain(&alert.title).replace(';', ",");
    let body = plain(&alert.body).replace(';', ",");
    Some(match method {
        Notifications::Auto | Notifications::Off => return None,
        Notifications::Bell => "\x07".into(),
        Notifications::Osc9 => format!("\x1b]9;{title}: {body}\x07"),
        Notifications::Osc777 => format!("\x1b]777;notify;{title};{body}\x07"),
        Notifications::Osc99 => {
            let base64 = |text: &str| base64::engine::general_purpose::STANDARD.encode(text);
            format!(
                "\x1b]99;i={id}:d=0:o=unfocused:e=1;{}\x1b\\\
                 \x1b]99;i={id}:d=1:p=body:e=1;{}\x1b\\",
                base64(&title),
                base64(&body)
            )
        }
    })
}

/// Sends `alert` to the world tuimail's pane is in, as a typed `Notify` about the
/// caller's pane. It waits for the world's answer, so it runs off the app's loop.
pub fn tell_world(alert: Alert) -> anyhow::Result<()> {
    let world = at_language::World::connect_caller()?.world;
    world.notify(at_language::Notify {
        title: alert.title,
        body: alert.body,
        target: None,
    })?;
    Ok(())
}

/// Sets the window title: "(3) tuimail" with three unread messages in the
/// inboxes.
pub fn title(unread: u32) -> String {
    if unread > 0 {
        format!("\x1b]2;({unread}) tuimail\x07")
    } else {
        "\x1b]2;tuimail\x07".into()
    }
}

/// Writes a code to the terminal, between frames.
pub fn send(code: &str) {
    let mut out = std::io::stdout();
    let _ = out.write_all(code.as_bytes());
    let _ = out.flush();
}

/// Saves the window title, for [`RESTORE_TITLE`] at exit.
pub const SAVE_TITLE: &str = "\x1b[22;0t";
/// Puts back the title [`SAVE_TITLE`] saved. Terminals that can't clear it
/// instead, so it doesn't stay "tuimail".
pub const RESTORE_TITLE: &str = "\x1b]2;\x07\x1b[23;0t";

/// `text` on one line, without control characters.
fn plain(text: &str) -> String {
    text::clean(text)
        .split_whitespace()
        .collect::<Vec<_>>()
        .join(" ")
}

/// At most `max` characters of `text`, ending with `…` if cut.
fn cut(text: &str, max: usize) -> String {
    if text.chars().count() <= max {
        return text.to_string();
    }
    let mut out: String = text.chars().take(max - 1).collect();
    out.push('…');
    out
}

/// Notifications go out at most this often; what arrives meanwhile waits
/// and goes out together.
const GAP: Duration = Duration::from_secs(3);
const MAX_TITLE: usize = 60;
const MAX_BODY: usize = 150;

/// A new message to tell the user about.
#[derive(Clone, Debug)]
pub struct Note {
    /// The account's name, when there's more than one.
    pub account: String,
    pub from: String,
    pub subject: String,
}

#[derive(Default)]
pub struct Notifier {
    pending: Vec<Note>,
    last_sent: Option<Instant>,
}

impl Notifier {
    pub fn add(&mut self, note: Note) {
        self.pending.push(note);
    }

    /// What to send now, if anything: everything waiting, as one.
    pub fn due(&mut self, now: Instant) -> Option<Alert> {
        if self.pending.is_empty() || self.last_sent.is_some_and(|sent| now < sent + GAP) {
            return None;
        }
        let notes = std::mem::take(&mut self.pending);
        self.last_sent = Some(now);
        Some(alert(&notes))
    }
}

/// One notification for all of `notes`, which isn't empty.
fn alert(notes: &[Note]) -> Alert {
    let (title, body) = match notes {
        [note] => {
            let title = if note.account.is_empty() {
                note.from.clone()
            } else {
                format!("{} · {}", note.from, note.account)
            };
            (title, note.subject.clone())
        }
        _ => {
            let mut senders: Vec<&str> = Vec::new();
            for note in notes {
                if !senders.contains(&note.from.as_str()) {
                    senders.push(&note.from);
                }
            }
            (format!("{} new messages", notes.len()), senders.join(", "))
        }
    };
    Alert {
        title: cut(&plain(&title), MAX_TITLE),
        body: cut(&plain(&body), MAX_BODY),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashMap;

    /// session_attached's reading: a count above none is attached, none is not, and an
    /// answer without the field counts as attached, as tuimail took it before asking (TUI-20).
    #[test]
    fn session_attached_reads_the_count() {
        let field = at_language::FieldRef {
            field: Some(at_language::field_ref::Field::Known(
                at_language::Field::SessionAttached as i32,
            )),
        };
        let record = |n: i64| at_language::Record {
            values: vec![at_language::FieldValue {
                field: Some(field.clone()),
                value: Some(at_language::Value {
                    value: Some(at_language::value::Value::Number(n)),
                }),
            }],
        };
        assert!(attached_in(&record(1), &field));
        assert!(!attached_in(&record(0), &field));
        assert!(attached_in(&at_language::Record::default(), &field));
    }

    fn note(from: &str, subject: &str) -> Note {
        Note {
            account: String::new(),
            from: from.into(),
            subject: subject.into(),
        }
    }

    fn alert(title: &str, body: &str) -> Alert {
        Alert {
            title: title.into(),
            body: body.into(),
        }
    }

    #[test]
    fn the_terminal_is_recognized_from_its_environment() {
        let detect_with = |vars: &[(&str, &str)]| {
            let vars: HashMap<String, String> = vars
                .iter()
                .map(|(k, v)| (k.to_string(), v.to_string()))
                .collect();
            detect(|name| vars.get(name).cloned())
        };
        assert_eq!(
            detect_with(&[("TERM_PROGRAM", "ghostty")]),
            Notifications::Osc777
        );
        assert_eq!(
            detect_with(&[("TERM_PROGRAM", "ordos"), ("GHOSTTY_RESOURCES_DIR", "/x")]),
            Notifications::Osc777,
            "inside ordos"
        );
        assert_eq!(
            detect_with(&[("TERM", "xterm-kitty")]),
            Notifications::Osc99
        );
        assert_eq!(
            detect_with(&[("LC_TERMINAL", "iTerm2")]),
            Notifications::Osc9
        );
        assert_eq!(
            detect_with(&[("TERM_PROGRAM", "Apple_Terminal")]),
            Notifications::Bell
        );
        assert_eq!(
            Notifications::Off.resolve(|_| Some("ghostty".into())),
            Notifications::Off,
            "a setting wins"
        );
    }

    #[test]
    fn each_code_carries_the_title_and_text() {
        let hi = alert("Alice", "Lunch?");
        assert_eq!(
            escape(Notifications::Osc777, &hi, 1).unwrap(),
            "\x1b]777;notify;Alice;Lunch?\x07"
        );
        assert_eq!(
            escape(Notifications::Osc9, &hi, 1).unwrap(),
            "\x1b]9;Alice: Lunch?\x07"
        );
        assert_eq!(escape(Notifications::Bell, &hi, 1).unwrap(), "\x07");
        assert_eq!(escape(Notifications::Off, &hi, 1), None);
        assert!(
            escape(Notifications::Osc99, &hi, 7)
                .unwrap()
                .starts_with("\x1b]99;i=7:d=0")
        );
    }

    #[test]
    fn text_from_senders_cannot_end_the_code_early() {
        let sneaky = alert("Eve;x", "a\x07b\x1b]0;pwned\x1b\\c\nd;e");
        assert_eq!(
            escape(Notifications::Osc777, &sneaky, 1).unwrap(),
            "\x1b]777;notify;Eve,x;ab]0,pwned\\c d,e\x07"
        );
    }

    #[test]
    fn in_the_world_a_notification_is_a_typed_request() {
        let hi = alert("Alice;x", "hi\nthere");
        assert_eq!(
            delivery(Notifications::Osc777, &hi, 1, true),
            Some(Delivery::World(alert("Alice;x", "hi there")))
        );
        assert_eq!(
            delivery(Notifications::Bell, &hi, 1, true),
            Some(Delivery::Code("\x07".into()))
        );
        assert_eq!(delivery(Notifications::Off, &hi, 1, true), None);
        assert_eq!(
            delivery(Notifications::Osc9, &hi, 1, false),
            Some(Delivery::Code("\x1b]9;Alice,x: hi there\x07".into()))
        );
    }

    #[test]
    fn mail_arriving_together_makes_one_notification_spaced_out() {
        let mut notifier = Notifier::default();
        let now = Instant::now();
        notifier.add(note("Alice", "Lunch?"));
        assert_eq!(notifier.due(now).unwrap(), alert("Alice", "Lunch?"));
        assert_eq!(notifier.due(now), None, "nothing left");

        notifier.add(note("Bob", "one"));
        notifier.add(note("Carol", "two"));
        notifier.add(note("Bob", "three"));
        assert_eq!(notifier.due(now + Duration::from_secs(1)), None, "too soon");
        assert_eq!(
            notifier.due(now + GAP).unwrap(),
            alert("3 new messages", "Bob, Carol")
        );
        let work = Note {
            account: "Work".into(),
            ..note("Dana", "Q3")
        };
        notifier.add(work);
        assert_eq!(
            notifier.due(now + GAP + GAP).unwrap(),
            alert("Dana · Work", "Q3")
        );
    }
}
