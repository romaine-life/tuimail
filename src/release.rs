//! Moving onto a new release (AHT-231). at-update runs `tuimail
//! release-ready` once a release is installed; it reaches the open tuimail
//! over the agents' socket (`agent::Call::ReleaseReady`), which remembers it
//! and ends with [`RESTART_EXIT_CODE`] at the first moment nothing would be
//! lost and nobody is looking ([`safe`]). at-tmux answers that code by
//! starting the pane again, on the new release. Nothing is asked and
//! nothing shows: only the log says it.

use std::path::Path;
use std::time::Duration;

use crate::agent;

/// The exit code at-tmux starts a pane again on, at once (`EX_TEMPFAIL`).
pub const RESTART_EXIT_CODE: i32 = 75;

/// What the open tuimail knows about a waiting release.
#[derive(Debug)]
pub struct Release {
    /// A new release is installed: restart at the next safe moment.
    pub ready: bool,
    /// The world moves this tuimail onto another build (a typed Moving, ordos.md 5.2):
    /// that build's ordos.exe, which the restart respawns this pane with.
    pub moving: Option<String>,
    /// The terminal shows tuimail and has the focus, as far as it has said
    /// (`Event::FocusGained`, `FocusLost`): until it says, it does.
    pub shown: bool,
    /// A client of the world is attached to this tuimail's session, as far as the world has
    /// said (`notify::follow_moves`): until it says, one is. A session nobody is attached to
    /// is out of sight whatever focus its terminal last reported, which it reports only while
    /// a client shows it (TUI-20).
    pub attached: bool,
}

impl Default for Release {
    fn default() -> Self {
        Self {
            ready: false,
            moving: None,
            shown: true,
            attached: true,
        }
    }
}

/// What a restart now would take away.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Moment {
    /// The window has the focus: someone may be reading.
    pub shown: bool,
    /// Something is being written: a message, an account, a prompt's line.
    pub writing: bool,
    /// A question waits for its answer.
    pub asked: bool,
    /// Something is on its way: changes or a draft not yet on the server,
    /// a sign-in in the browser, an agent's call not yet answered.
    pub unfinished: bool,
}

/// Whether restarting now loses nothing and shows nobody a blink.
pub fn safe(now: Moment) -> bool {
    !(now.shown || now.writing || now.asked || now.unfinished)
}

/// How long `tuimail release-ready` waits for the open tuimail's answer,
/// which it gives at once.
const ANSWER_WITHIN: Duration = Duration::from_secs(10);

/// `tuimail release-ready`: tells the tuimail open on `data_dir` and
/// returns what to print. Never an error: at-update runs it after every
/// install, with tuimail open or not, listening or not, old or new.
pub async fn tell(data_dir: &Path) -> &'static str {
    let request = agent::Request {
        client: "tuimail release-ready".into(),
        call: agent::Call::ReleaseReady(agent::NoArgs {}),
    };
    let socket = agent::socket(data_dir, false);
    match tokio::time::timeout(ANSWER_WITHIN, agent::ask(&socket, &request)).await {
        Ok(Ok(Ok(_))) => "tuimail will restart onto the new release once it's out of sight\n",
        // An answer, but a refusal: a tuimail from before this command.
        Ok(Ok(Err(_))) => "the open tuimail doesn't know release-ready: it stays as it is\n",
        Ok(Err(_)) | Err(_) => {
            "tuimail isn't open, or isn't listening (its AI agents setting): nothing to tell\n"
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const AWAY: Moment = Moment {
        shown: false,
        writing: false,
        asked: false,
        unfinished: false,
    };

    #[test]
    fn only_out_of_sight_with_nothing_open_is_safe() {
        assert!(safe(AWAY));
        for busy in [
            Moment {
                shown: true,
                ..AWAY
            },
            Moment {
                writing: true,
                ..AWAY
            },
            Moment {
                asked: true,
                ..AWAY
            },
            Moment {
                unfinished: true,
                ..AWAY
            },
        ] {
            assert!(!safe(busy), "{busy:?}");
        }
    }

    #[test]
    fn until_the_terminal_says_otherwise_tuimail_is_shown() {
        let release = Release::default();
        assert!(release.shown);
        assert!(!release.ready);
    }

    #[tokio::test]
    async fn telling_with_no_tuimail_open_is_not_an_error() {
        let dir = crate::tools::private_temp_dir().unwrap();
        assert!(tell(&dir).await.starts_with("tuimail isn't open"));
        let _ = std::fs::remove_dir_all(&dir);
    }
}
