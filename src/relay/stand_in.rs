//! A stand-in for tuimail's session in the PC's own tests. The session itself lives in
//! romaine-life/tuimail-session and takes this crate by tag (TUI-21), so tuimail can't start it
//! here without depending on it. The stand-in speaks the same wire: a WebSocket at [`PATH`]
//! that lets in only the bearer token [`TOKEN`], says [`FromSession::Accounts`] first, and
//! answers each [`ToSession`] with what the test's [`Answer`] gives. Everything a PC sends it is
//! heard on [`StandIn::heard`], in order. The session's own behavior (its workers, its token
//! checks, its store and archive) is tested in its repo, end to end with this crate's client.

use std::sync::Arc;
use std::time::Duration;

use futures::{SinkExt, StreamExt};
use tokio::net::TcpListener;
use tokio::sync::mpsc::{UnboundedReceiver, unbounded_channel};
use tokio_tungstenite::tungstenite::Message;
use tokio_tungstenite::tungstenite::handshake::server::{ErrorResponse, Request, Response};
use tokio_tungstenite::tungstenite::http::{StatusCode, header};

use super::client::{Address, TokenSource};
use super::{FromSession, PATH, ToSession, decode, encode};

/// The one token the stand-in lets in.
pub const TOKEN: &str = "stand-in-token";

/// What the stand-in says back to each message a PC sends.
pub type Answer = Arc<dyn Fn(&ToSession) -> Vec<FromSession> + Send + Sync>;

pub struct StandIn {
    pub address: Address,
    /// What PCs sent it, every connection's, in the order it came.
    pub heard: UnboundedReceiver<ToSession>,
}

impl StandIn {
    /// The next message a PC sent, within 20 s.
    pub async fn next_heard(&mut self) -> ToSession {
        tokio::time::timeout(Duration::from_secs(20), self.heard.recv())
            .await
            .expect("the PC sent something in time")
            .expect("the stand-in is running")
    }
}

/// Tokens the stand-in lets in.
pub fn tokens() -> TokenSource {
    Arc::new(|| Box::pin(async { Ok(TOKEN.to_string()) }))
}

/// A stand-in on this computer serving `accounts` (their ids), answering with `answer`.
pub async fn start(accounts: Vec<String>, answer: Answer) -> StandIn {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let (heard_tx, heard) = unbounded_channel();
    tokio::spawn(async move {
        while let Ok((stream, _)) = listener.accept().await {
            let (accounts, answer, heard_tx) = (accounts.clone(), answer.clone(), heard_tx.clone());
            tokio::spawn(async move {
                // The handshake's callback and its error answer are tungstenite's types.
                #[allow(clippy::result_large_err)]
                let check = |request: &Request, response: Response| {
                    let bearer = request
                        .headers()
                        .get(header::AUTHORIZATION)
                        .and_then(|value| value.to_str().ok());
                    let expected = format!("Bearer {TOKEN}");
                    if request.uri().path() == PATH && bearer == Some(expected.as_str()) {
                        Ok(response)
                    } else {
                        let mut refused = ErrorResponse::new(Some("token refused".into()));
                        *refused.status_mut() = StatusCode::UNAUTHORIZED;
                        Err(refused)
                    }
                };
                let Ok(socket) = tokio_tungstenite::accept_hdr_async(stream, check).await else {
                    return;
                };
                let (mut out, mut incoming) = socket.split();
                let first = encode(&FromSession::Accounts(accounts)).unwrap();
                if out.send(Message::Binary(first.into())).await.is_err() {
                    return;
                }
                while let Some(Ok(message)) = incoming.next().await {
                    let Message::Binary(bytes) = message else {
                        continue;
                    };
                    let message: ToSession = decode(&bytes).expect("a relay message");
                    for reply in answer(&message) {
                        let bytes = encode(&reply).unwrap();
                        if out.send(Message::Binary(bytes.into())).await.is_err() {
                            return;
                        }
                    }
                    let _ = heard_tx.send(message);
                }
            });
        }
    });
    StandIn {
        address: Address::parse(&format!("http://127.0.0.1:{port}")).unwrap(),
        heard,
    }
}

/// Answers nothing.
pub fn silent() -> Answer {
    Arc::new(|_| Vec::new())
}
