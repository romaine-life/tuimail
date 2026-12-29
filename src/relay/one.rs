//! Which copy of the session asks the mail servers. Every copy answers the windows; one alone fetches, watches, makes
//! what was asked and sends, as Google allows an account so many connections, and one sender is simpler to be sure of.
//!
//! It is the one that holds a lock of the database's, by a connection of its own: when that copy ends, or its computer
//! goes off, the database lets go of the lock, and another copy has it within a second, or half a minute where the
//! computer went without a word. A copy that can't ask its connection any more stops at once, long before that.
//!
//! Should two ever be at it for a moment, nothing is done twice for it: a letter is begun by one step in the database,
//! which one of them makes (`letters.rs`).

use std::sync::Arc;
use std::time::Duration;

use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

use super::db::{FETCHES, Place, TOLD};
use super::vault::Vault;
use crate::logfile;

/// How often the lock is tried for, and the connection that holds it is asked whether it is still there.
const EVERY: Duration = Duration::from_secs(1);
const ANSWERS: Duration = Duration::from_secs(5);
/// How long what is under way may take to end when this copy is told to.
const TO_END: Duration = Duration::from_secs(20);

/// What the one does: those that stop before their next piece when told to, and those that can stop anywhere.
#[derive(Default)]
pub struct Work {
    pub whole: Vec<JoinHandle<()>>,
    pub any: Vec<JoinHandle<()>>,
}

impl Drop for Work {
    fn drop(&mut self) {
        for work in self.whole.iter().chain(&self.any) {
            work.abort();
        }
    }
}

impl Work {
    async fn ended(mut self, vault: &Vault) {
        vault.end(true);
        for work in &self.any {
            work.abort();
        }
        let all = futures::future::join_all(std::mem::take(&mut self.whole).into_iter().map(
            |mut work| async move {
                if tokio::time::timeout(TO_END, &mut work).await.is_err() {
                    work.abort();
                }
            },
        ));
        all.await;
    }
}

/// Begins the work.
pub type Start = Box<dyn Fn() -> futures::future::BoxFuture<'static, Work> + Send + Sync>;

/// Does `start`'s work whenever this copy is the one, until `end`; and hears what the other copies were asked.
pub async fn stand(place: Place, vault: Arc<Vault>, end: CancellationToken, start: Start) {
    let mut away = false;
    while !end.is_cancelled() {
        match turn(&place, &vault, &end, &start, &mut away).await {
            Ok(()) => {}
            Err(_) => {
                if !away {
                    logfile::warning("the database is away: nothing is fetched or sent", None);
                }
                away = true;
                tokio::select! {
                    () = end.cancelled() => {}
                    () = tokio::time::sleep(EVERY) => {}
                }
            }
        }
    }
}

/// One connection's time: an error once it is lost.
async fn turn(
    place: &Place,
    vault: &Vault,
    end: &CancellationToken,
    start: &Start,
    away: &mut bool,
) -> super::db::Result<()> {
    let (client, mut told) = place.alone().await?;
    client.batch_execute(&format!("LISTEN {TOLD}")).await?;
    let mut work: Option<Work> = None;
    let mut every = tokio::time::interval(EVERY);
    every.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
    loop {
        tokio::select! {
            () = end.cancelled() => {
                if let Some(work) = work.take() {
                    work.ended(vault).await;
                }
                return Ok(()); // the lock goes with the connection
            }
            news = told.recv() => match news {
                Some(news) => vault.wake(news.payload()),
                None => return Err(super::db::Error::Away),
            },
            _ = every.tick() => {
                let asked = async {
                    if work.is_some() {
                        return client.simple_query("SELECT 1").await.map(|_| false);
                    }
                    let got = client.query_one("SELECT pg_try_advisory_lock($1)", &[&FETCHES]);
                    got.await.map(|row| row.get(0))
                };
                // Gone, the work is dropped with this call, and so stopped.
                let ours = tokio::time::timeout(ANSWERS, asked).await.map_err(|_| super::db::Error::Away)??;
                if std::mem::take(away) {
                    logfile::note("the database is back", None);
                }
                if ours {
                    logfile::note("this copy fetches and sends from now on", None);
                    vault.end(false);
                    work = Some(start().await);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::super::db;
    use super::super::vault::Key;
    use super::*;
    use std::sync::atomic::{AtomicU32, Ordering};

    /// Two copies: one works, and the other goes on when the first ends, but not before what was under way is whole.
    #[tokio::test(flavor = "multi_thread")]
    async fn one_copy_works_and_the_next_takes_over_from_it() {
        // The lock is the whole database's, so this test has one of its own.
        let place = db::scratch_database().await;
        let key = Key::from_hex(&"12".repeat(32)).unwrap();
        let (now, most, pieces) = (
            Arc::new(AtomicU32::new(0)),
            Arc::new(AtomicU32::new(0)),
            Arc::new([AtomicU32::new(0), AtomicU32::new(0)]),
        );
        let copy = |which: usize| {
            let vault = Arc::new(Vault::open(&place, &key).unwrap());
            let end = CancellationToken::new();
            let (now, most, pieces) = (now.clone(), most.clone(), pieces.clone());
            let (of, ends) = (vault.clone(), end.clone());
            let place = place.clone();
            let stands = tokio::spawn(async move {
                let start = move || {
                    let (vault, now, most, pieces) =
                        (of.clone(), now.clone(), most.clone(), pieces.clone());
                    let whole = tokio::spawn(async move {
                        while !vault.ends() {
                            most.fetch_max(
                                now.fetch_add(1, Ordering::SeqCst) + 1,
                                Ordering::SeqCst,
                            );
                            tokio::time::sleep(Duration::from_millis(50)).await;
                            now.fetch_sub(1, Ordering::SeqCst);
                            pieces[which].fetch_add(1, Ordering::SeqCst);
                        }
                    });
                    let work = Work {
                        whole: vec![whole],
                        any: Vec::new(),
                    };
                    Box::pin(std::future::ready(work)) as futures::future::BoxFuture<'static, Work>
                };
                stand(place, vault, ends, Box::new(start)).await;
            });
            (end, stands)
        };
        let until = async |f: &dyn Fn() -> bool| {
            let all = async {
                while !f() {
                    tokio::time::sleep(Duration::from_millis(10)).await;
                }
            };
            tokio::time::timeout(Duration::from_secs(20), all)
                .await
                .expect("in time");
        };
        let one = copy(0);
        until(&|| pieces[0].load(Ordering::SeqCst) > 0).await;
        let two = copy(1);
        one.0.cancel();
        one.1.await.unwrap();
        until(&|| pieces[1].load(Ordering::SeqCst) > 0).await;
        assert_eq!(most.load(Ordering::SeqCst), 1);
        two.0.cancel();
        two.1.await.unwrap();
        assert_eq!(now.load(Ordering::SeqCst), 0);
    }
}
