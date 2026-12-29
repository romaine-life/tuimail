//! The session's database: its own one in the house's shared Postgres (home-cluster's k8s/postgres). Several copies
//! of the session run at once on different computers and share it, so nothing is kept on any of their disks.
//!
//! This is the little of a client that the store's code needs, in the shape it was written for: a statement asked and
//! answered in place, `?1` for its first value. What it takes care of:
//!
//! - **One writer at a time,** whichever copy writes: a change begins by taking the database's one lock, so what it
//!   read stays so until it is made. Two windows that write one letter through two copies can't pass each other.
//! - **A change that failed halfway isn't made.** `commit` after a statement that failed is an error, not Postgres's
//!   silent undoing.
//! - **The database away for a moment** (a release of it, its computer off): the connection is made again for the next
//!   statement, for some seconds. Nothing is asked twice by itself, as the first may have been done.
//! - **What is the most his is sealed** ([`Connection::seal`]) with the session's own key before it leaves here: what
//!   he signs in with, the letters themselves and his drafts. What lists and searches need is readable there: who
//!   wrote, subjects, the first words, and the words of each letter for the search.

use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::error::Error as StdError;
use std::future::Future;
use std::io;
use std::pin::Pin;
use std::str::FromStr;
use std::sync::{Arc, OnceLock};
use std::task::{Context as Cx, Poll};
use std::time::{Duration, Instant};

use anyhow::{Context, Result as Any};
use ring::aead::{AES_256_GCM, Aad, LessSafeKey, NONCE_LEN, Nonce, UnboundKey};
use ring::rand::{SecureRandom, SystemRandom};
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::runtime::{Handle, Runtime};
use tokio_postgres::tls::{ChannelBinding, MakeTlsConnect, TlsConnect, TlsStream};
use tokio_postgres::types::{FromSql, IsNull, ToSql, Type, private::BytesMut, to_sql_checked};
use tokio_postgres::{AsyncMessage, Client, Config, Notification};
use tokio_rustls::rustls;

/// How long a connection may take to be made, and how long the database is tried when it is away.
const CONNECT: Duration = Duration::from_secs(4);
const TRIED_FOR: Duration = Duration::from_secs(8);
/// The longest answer waited for; the database gives up a little earlier.
const ANSWER: Duration = Duration::from_secs(75);
/// Statements kept ready at the database, for each connection.
const READY: usize = 200;
/// The lock each change takes, and the one its fetching copy holds (`one.rs`).
const LOCK: &str = "SELECT pg_advisory_xact_lock(7001)";
pub(super) const FETCHES: i64 = 7_002;
/// Where the copies tell each other what was asked.
pub(super) const TOLD: &str = "tuimail";

#[derive(Debug)]
pub enum Error {
    /// None where one was asked for.
    NoRows,
    /// The database said no, or the connection was lost.
    Db(tokio_postgres::Error),
    /// The connection was lost in the middle of a change, or there is none.
    Away,
    /// A statement of this change failed before: nothing of it is made.
    Failed,
    /// It has another type than was asked for, or is null.
    Other(&'static str),
}

pub type Result<T> = std::result::Result<T, Error>;

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::NoRows => f.write_str("there is none"),
            // Its kind alone: the database's own words can quote what was written.
            Self::Db(e) => match e.code() {
                Some(code) => write!(f, "the database said no ({})", code.code()),
                None if e.is_closed() => f.write_str("the database's connection was lost"),
                None => f.write_str("the database couldn't be asked that"),
            },
            Self::Away => f.write_str("the database is away"),
            Self::Failed => f.write_str("the change failed, so nothing of it was made"),
            Self::Other(what) => write!(f, "the database has it otherwise: {what}"),
        }
    }
}

impl StdError for Error {}

impl From<tokio_postgres::Error> for Error {
    fn from(e: tokio_postgres::Error) -> Self {
        Self::Db(e)
    }
}

/// A value given or got.
#[derive(Clone, Debug, PartialEq)]
pub enum Val {
    Null,
    Bool(bool),
    Int(i64),
    Text(String),
    Bytes(Vec<u8>),
}

pub trait ToVal {
    fn val(&self) -> Val;
}

macro_rules! ints {
    ($($t:ty),*) => {$(
        impl ToVal for $t {
            fn val(&self) -> Val {
                Val::Int(i64::from(*self))
            }
        }
    )*};
}
ints!(i32, i64, u32);

impl ToVal for bool {
    fn val(&self) -> Val {
        Val::Bool(*self)
    }
}
impl ToVal for str {
    fn val(&self) -> Val {
        Val::Text(self.to_string())
    }
}
impl ToVal for String {
    fn val(&self) -> Val {
        Val::Text(self.clone())
    }
}
impl ToVal for [u8] {
    fn val(&self) -> Val {
        Val::Bytes(self.to_vec())
    }
}
impl ToVal for Vec<u8> {
    fn val(&self) -> Val {
        Val::Bytes(self.clone())
    }
}
impl ToVal for Val {
    fn val(&self) -> Val {
        self.clone()
    }
}
impl<T: ToVal> ToVal for Option<T> {
    fn val(&self) -> Val {
        self.as_ref().map_or(Val::Null, ToVal::val)
    }
}
impl<T: ToVal + ?Sized> ToVal for &T {
    fn val(&self) -> Val {
        (**self).val()
    }
}

/// A statement's values.
macro_rules! params {
    ($($v:expr),* $(,)?) => {
        &[$($crate::relay::db::ToVal::val(&$v)),*] as &[$crate::relay::db::Val]
    };
}
pub(super) use params;

impl ToSql for Val {
    fn to_sql(
        &self,
        ty: &Type,
        out: &mut BytesMut,
    ) -> std::result::Result<IsNull, Box<dyn StdError + Sync + Send>> {
        match self {
            Val::Null => Ok(IsNull::Yes),
            Val::Text(s) if s.contains('\0') => s.replace('\0', " ").to_sql(&Type::TEXT, out),
            Val::Text(s) => s.to_sql(&Type::TEXT, out),
            Val::Bytes(b) => b.to_sql(&Type::BYTEA, out),
            Val::Bool(_) | Val::Int(_) => {
                let n = match self {
                    Val::Int(n) => *n,
                    other => i64::from(*other == Val::Bool(true)),
                };
                match *ty {
                    Type::BOOL => (n != 0).to_sql(ty, out),
                    Type::INT8 => n.to_sql(ty, out),
                    Type::INT4 => i32::try_from(n)?.to_sql(ty, out),
                    _ => Err("a number where the database has none".into()),
                }
            }
        }
    }

    fn accepts(_: &Type) -> bool {
        true
    }

    to_sql_checked!();
}

impl<'a> FromSql<'a> for Val {
    fn from_sql(
        ty: &Type,
        raw: &'a [u8],
    ) -> std::result::Result<Self, Box<dyn StdError + Sync + Send>> {
        Ok(match *ty {
            Type::BOOL => Val::Bool(bool::from_sql(ty, raw)?),
            Type::INT8 => Val::Int(i64::from_sql(ty, raw)?),
            Type::INT4 => Val::Int(i32::from_sql(ty, raw)?.into()),
            Type::BYTEA => Val::Bytes(raw.to_vec()),
            Type::TEXT | Type::VARCHAR | Type::NAME | Type::UNKNOWN => {
                Val::Text(std::str::from_utf8(raw)?.to_string())
            }
            _ => return Err("a type the store doesn't use".into()),
        })
    }

    fn from_sql_null(_: &Type) -> std::result::Result<Self, Box<dyn StdError + Sync + Send>> {
        Ok(Val::Null)
    }

    fn accepts(_: &Type) -> bool {
        true
    }
}

pub trait FromVal: Sized {
    fn from_val(v: Val) -> Result<Self>;
}

impl FromVal for i64 {
    fn from_val(v: Val) -> Result<Self> {
        match v {
            Val::Int(n) => Ok(n),
            Val::Bool(b) => Ok(b.into()),
            _ => Err(Error::Other("not a number")),
        }
    }
}
impl FromVal for u32 {
    fn from_val(v: Val) -> Result<Self> {
        u32::try_from(i64::from_val(v)?).map_err(|_| Error::Other("a number out of its range"))
    }
}
impl FromVal for bool {
    fn from_val(v: Val) -> Result<Self> {
        Ok(i64::from_val(v)? != 0)
    }
}
impl FromVal for String {
    fn from_val(v: Val) -> Result<Self> {
        match v {
            Val::Text(s) => Ok(s),
            _ => Err(Error::Other("not a text")),
        }
    }
}
impl FromVal for Vec<u8> {
    fn from_val(v: Val) -> Result<Self> {
        match v {
            Val::Bytes(b) => Ok(b),
            _ => Err(Error::Other("not bytes")),
        }
    }
}
impl<T: FromVal> FromVal for Option<T> {
    fn from_val(v: Val) -> Result<Self> {
        match v {
            Val::Null => Ok(None),
            v => T::from_val(v).map(Some),
        }
    }
}

/// A row's column: by its place alone.
pub trait Column {
    fn place(self) -> usize;
}
impl Column for usize {
    fn place(self) -> usize {
        self
    }
}

pub struct Row(tokio_postgres::Row);

impl Row {
    pub fn get<C: Column, T: FromVal>(&self, column: C) -> Result<T> {
        T::from_val(self.0.try_get::<_, Val>(column.place())?)
    }
}

pub trait OptionalExtension<T> {
    fn optional(self) -> Result<Option<T>>;
}
impl<T> OptionalExtension<T> for Result<T> {
    fn optional(self) -> Result<Option<T>> {
        match self {
            Ok(one) => Ok(Some(one)),
            Err(Error::NoRows) => Ok(None),
            Err(e) => Err(e),
        }
    }
}

/// Waits for `f` where the caller stands: in a task, which lets the others go on meanwhile, on a thread of its own, or
/// (in tests) where no runtime is.
fn block<F: Future>(f: F) -> F::Output {
    match Handle::try_current() {
        Ok(handle) => tokio::task::block_in_place(|| handle.block_on(f)),
        Err(_) => runtime().block_on(f),
    }
}

/// The lock on what is asked of the store. Whoever waits for it says so to the runtime, as `block` does: a worker that stood
/// still unsaid could be the one that hears the network, and the holder would never have its answer.
pub fn held<T>(lock: &std::sync::Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    use std::sync::TryLockError;
    match lock.try_lock() {
        Ok(got) => return got,
        Err(TryLockError::Poisoned(e)) => return e.into_inner(),
        Err(TryLockError::WouldBlock) => {}
    }
    let wait = || lock.lock().unwrap_or_else(|e| e.into_inner());
    match Handle::try_current() {
        Ok(_) => tokio::task::block_in_place(wait),
        Err(_) => wait(),
    }
}

fn runtime() -> &'static Runtime {
    static OWN: OnceLock<Runtime> = OnceLock::new();
    OWN.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(1)
            .enable_all()
            .build()
            .expect("a runtime")
    })
}

/// Which database, and as who. What it says of itself has no password.
#[derive(Clone)]
pub struct Place(Config);

impl std::fmt::Debug for Place {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("Place(hidden)")
    }
}

impl Place {
    /// `DATABASE_URL`, as the shared Postgres gives it to a service.
    pub fn from_env() -> Any<Self> {
        Self::parse(&std::env::var("DATABASE_URL").context("DATABASE_URL is needed")?)
    }

    pub fn parse(url: &str) -> Any<Self> {
        // Never with what stands there.
        let mut config = Config::from_str(url)
            .map_err(|_| anyhow::anyhow!("DATABASE_URL isn't a database's"))?;
        // Encrypted, but on this computer itself.
        let here = config.get_hosts().iter().all(|h| match h {
            tokio_postgres::config::Host::Tcp(name) => {
                matches!(name.as_str(), "127.0.0.1" | "localhost" | "::1")
            }
            #[cfg(unix)]
            tokio_postgres::config::Host::Unix(_) => true,
        });
        config
            .application_name("tuimail")
            .connect_timeout(CONNECT)
            .keepalives(true)
            .keepalives_idle(Duration::from_secs(10))
            .keepalives_interval(Duration::from_secs(5))
            .keepalives_retries(3)
            .tcp_user_timeout(Duration::from_secs(20))
            .ssl_mode(if here {
                tokio_postgres::config::SslMode::Disable
            } else {
                tokio_postgres::config::SslMode::Require
            });
        Ok(Self(config))
    }

    /// The same, with settings of the database's for each connection.
    fn with(&self, more: &str) -> Self {
        let mut config = self.0.clone();
        let own = format!("{} {more}", config.get_options().unwrap_or_default());
        config.options(own.trim());
        Self(config)
    }

    /// A connection of its own, whose lock and whose news are its caller's; the receiver ends with it.
    pub(super) async fn alone(
        &self,
    ) -> Result<(Client, tokio::sync::mpsc::UnboundedReceiver<Notification>)> {
        connect(&self.with(SETTINGS).0).await
    }

    /// The same for what takes minutes, whose taker may be slow: only a computer that is gone ends it.
    pub(super) async fn long(
        &self,
    ) -> Result<(Client, tokio::sync::mpsc::UnboundedReceiver<Notification>)> {
        let own = self.with(SETTINGS).with(
            "-c statement_timeout=0 -c idle_in_transaction_session_timeout=0 -c tcp_user_timeout=0",
        );
        connect(&own.0).await
    }
}

/// A connection that is gone without a word lets go of what it holds within half a minute.
const SETTINGS: &str = "-c statement_timeout=60s -c lock_timeout=30s -c idle_in_transaction_session_timeout=60s \
     -c plan_cache_mode=force_custom_plan -c jit=off -c tcp_keepalives_idle=10 -c tcp_keepalives_interval=5 -c tcp_keepalives_count=3 \
     -c tcp_user_timeout=20000";

async fn connect(
    config: &Config,
) -> Result<(Client, tokio::sync::mpsc::UnboundedReceiver<Notification>)> {
    let made = tokio::time::timeout(CONNECT * 2, config.connect(Tls)).await;
    let (client, mut line) = made.map_err(|_| Error::Away)??;
    let (tell, told) = tokio::sync::mpsc::unbounded_channel();
    tokio::spawn(async move {
        while let Some(Ok(message)) = std::future::poll_fn(|cx| line.poll_message(cx)).await {
            if let AsyncMessage::Notification(news) = message {
                let _ = tell.send(news);
            }
        }
    });
    Ok((client, told))
}

struct Live {
    client: Arc<Client>,
    ready: HashMap<String, tokio_postgres::Statement>,
}

/// A connection for one caller at a time, made as it is needed and again once it is lost.
pub struct Connection {
    place: Place,
    seal: Seal,
    reads_alone: bool,
    live: RefCell<Option<Live>>,
    /// In a change, and whether a statement of it failed.
    within: Cell<bool>,
    failed: Cell<bool>,
}

impl Connection {
    pub(super) fn new(place: &Place, seal: Seal) -> Self {
        Self {
            place: place.with(SETTINGS),
            seal,
            reads_alone: false,
            live: RefCell::default(),
            within: Cell::new(false),
            failed: Cell::new(false),
        }
    }

    /// One by which nothing can be changed: the database itself refuses.
    pub(super) fn reading(place: &Place, seal: Seal) -> Self {
        Self {
            place: place
                .with(SETTINGS)
                .with("-c default_transaction_read_only=on"),
            reads_alone: true,
            ..Self::new(place, seal)
        }
    }

    pub(super) fn its_seal(&self) -> Seal {
        self.seal.clone()
    }

    pub(super) fn seal(&self, bytes: &[u8]) -> Any<Vec<u8>> {
        self.seal.close(bytes)
    }

    pub(super) fn unseal(&self, bytes: &[u8]) -> Any<Vec<u8>> {
        self.seal.open(bytes)
    }

    fn client(&self) -> Result<Arc<Client>> {
        if let Some(live) = &*self.live.borrow()
            && !live.client.is_closed()
        {
            return Ok(live.client.clone());
        }
        if self.within.get() {
            return Err(Error::Away);
        }
        let until = Instant::now() + TRIED_FOR;
        let client = block(async {
            loop {
                match connect(&self.place.0).await {
                    Ok((client, _)) => return Ok(client),
                    Err(e) if Instant::now() > until => return Err(e),
                    Err(_) => tokio::time::sleep(Duration::from_millis(300)).await,
                }
            }
        })?;
        let client = Arc::new(client);
        *self.live.borrow_mut() = Some(Live {
            client: client.clone(),
            ready: HashMap::new(),
        });
        Ok(client)
    }

    fn ready(&self, client: &Client, sql: &str) -> Result<tokio_postgres::Statement> {
        if let Some(live) = &*self.live.borrow()
            && let Some(known) = live.ready.get(sql)
        {
            return Ok(known.clone());
        }
        let made = answered(client.prepare(&numbered(sql)))?;
        if let Some(live) = &mut *self.live.borrow_mut() {
            if live.ready.len() >= READY {
                live.ready.clear();
            }
            live.ready.insert(sql.to_string(), made.clone());
        }
        Ok(made)
    }

    /// Every statement goes through here: the rows it gave, and how many it changed.
    fn ask(&self, sql: &str, with: &[Val]) -> Result<Asked> {
        let once = |values: &[&(dyn ToSql + Sync)]| -> Result<Asked> {
            let client = self.client()?;
            let statement = self.ready(&client, sql)?;
            if !statement.columns().is_empty() {
                return Ok(Asked::Rows(answered(client.query(&statement, values))?));
            }
            if self.within.get() || self.reads_alone {
                return Ok(Asked::Changed(answered(
                    client.execute(&statement, values),
                )?));
            }
            // Alone, it is a change of its own, in its turn. All four go out together.
            Ok(Asked::Changed(answered(async {
                let (_, _, changed, made) = tokio::join!(
                    biased;
                    client.batch_execute("BEGIN"),
                    client.batch_execute(LOCK),
                    client.execute(&statement, values),
                    client.batch_execute("COMMIT"),
                );
                let changed = changed?;
                made.map(|()| changed)
            })?))
        };
        let values: Vec<&(dyn ToSql + Sync)> =
            with.iter().map(|v| v as &(dyn ToSql + Sync)).collect();
        let mut got = once(&values);
        // What only reads is asked once more where the line was gone.
        if self.reads_alone
            && !self.within.get()
            && got.is_err()
            && self
                .live
                .borrow()
                .as_ref()
                .is_none_or(|l| l.client.is_closed())
        {
            got = once(&values);
        }
        if let Err(e) = &got {
            if self.within.get() {
                self.failed.set(true);
            }
            if matches!(e, Error::Away) && !self.within.get() {
                *self.live.borrow_mut() = None;
            }
        }
        got
    }

    pub fn execute(&self, sql: &str, with: &[Val]) -> Result<usize> {
        Ok(match self.ask(sql, with)? {
            Asked::Changed(n) => usize::try_from(n).unwrap_or(usize::MAX),
            Asked::Rows(rows) => rows.len(),
        })
    }

    pub fn query_row<T>(
        &self,
        sql: &str,
        with: &[Val],
        one: impl FnOnce(&Row) -> Result<T>,
    ) -> Result<T> {
        match self.ask(sql, with)? {
            Asked::Rows(rows) => match rows.into_iter().next() {
                Some(row) => one(&Row(row)),
                None => Err(Error::NoRows),
            },
            Asked::Changed(_) => Err(Error::Other("no rows")),
        }
    }

    pub fn prepare(&self, sql: &str) -> Result<Statement<'_>> {
        Ok(Statement {
            db: self,
            sql: sql.to_string(),
        })
    }

    pub fn prepare_cached(&self, sql: &str) -> Result<Statement<'_>> {
        self.prepare(sql)
    }

    /// Several statements without values, in one change of the caller's or each its own.
    pub fn execute_batch(&self, sql: &str) -> Result<()> {
        let client = self.client()?;
        let got = answered(client.batch_execute(sql));
        if got.is_err() && self.within.get() {
            self.failed.set(true);
        }
        got
    }

    /// A change, in its turn: whole, or not at all.
    pub fn transaction(&mut self) -> Result<Transaction<'_>> {
        self.begin(&format!("BEGIN; {LOCK}"))
    }

    /// Several answers of one moment.
    pub fn moment(&self) -> Result<Transaction<'_>> {
        self.begin("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")
    }

    fn begin(&self, how: &str) -> Result<Transaction<'_>> {
        let client = self.client()?;
        self.failed.set(false);
        self.within.set(true);
        let change = Transaction {
            db: self,
            over: false,
        };
        answered(client.batch_execute(how))?;
        Ok(change)
    }
}

enum Asked {
    Rows(Vec<tokio_postgres::Row>),
    Changed(u64),
}

/// The answer, in time: a line that says nothing any more is as good as lost.
fn answered<T>(
    f: impl Future<Output = std::result::Result<T, tokio_postgres::Error>>,
) -> Result<T> {
    match block(async { tokio::time::timeout(ANSWER, f).await }) {
        Ok(got) => Ok(got?),
        Err(_) => Err(Error::Away),
    }
}

/// `?1` as Postgres has it, `$1`; and `?` the one after the highest before it. Not within quotes.
fn numbered(sql: &str) -> String {
    let mut out = String::with_capacity(sql.len() + 8);
    let (mut quoted, mut highest) = (false, 0);
    let mut rest = sql;
    while let Some(at) = rest.find(['\'', '?']) {
        let (before, from) = rest.split_at(at);
        out.push_str(before);
        rest = &from[1..];
        if from.starts_with('\'') {
            quoted = !quoted;
            out.push('\'');
        } else if quoted {
            out.push('?');
        } else {
            let digits = rest.len() - rest.trim_start_matches(|c: char| c.is_ascii_digit()).len();
            let number: usize = rest[..digits].parse().unwrap_or(highest + 1);
            rest = &rest[digits..];
            highest = highest.max(number);
            out.push_str(&format!("${number}"));
        }
    }
    out.push_str(rest);
    out
}

pub struct Statement<'a> {
    db: &'a Connection,
    sql: String,
}

impl Statement<'_> {
    pub fn execute(&mut self, with: &[Val]) -> Result<usize> {
        self.db.execute(&self.sql, with)
    }

    pub fn query_row<T>(&mut self, with: &[Val], one: impl FnOnce(&Row) -> Result<T>) -> Result<T> {
        self.db.query_row(&self.sql, with, one)
    }

    pub fn query_map<T>(
        &mut self,
        with: &[Val],
        mut one: impl FnMut(&Row) -> Result<T>,
    ) -> Result<std::vec::IntoIter<Result<T>>> {
        let all: Vec<Result<T>> = match self.db.ask(&self.sql, with)? {
            Asked::Rows(rows) => rows.into_iter().map(|r| one(&Row(r))).collect(),
            Asked::Changed(_) => return Err(Error::Other("no rows")),
        };
        Ok(all.into_iter())
    }
}

pub struct Transaction<'a> {
    db: &'a Connection,
    over: bool,
}

impl std::ops::Deref for Transaction<'_> {
    type Target = Connection;
    fn deref(&self) -> &Connection {
        self.db
    }
}

impl Transaction<'_> {
    pub fn commit(mut self) -> Result<()> {
        if self.db.failed.get() {
            return Err(Error::Failed);
        }
        let client = self.db.client()?;
        self.over = true;
        self.db.within.set(false);
        answered(client.batch_execute("COMMIT"))
    }
}

impl Drop for Transaction<'_> {
    fn drop(&mut self) {
        if self.over {
            return;
        }
        let client = self.db.client();
        self.db.within.set(false);
        let undone = client.and_then(|c| answered(c.batch_execute("ROLLBACK")));
        if undone.is_err() {
            // Whatever is left of it goes with its connection.
            *self.db.live.borrow_mut() = None;
        }
    }
}

// ---- what is sealed

/// AES-256-GCM under a key made of the session's own. What is sealed says so in its first byte: 1, or 2 when it was
/// deflated first. Nothing stays nothing.
#[derive(Clone)]
pub(super) struct Seal(Arc<LessSafeKey>);

const SEALED: u8 = 1;
const DEFLATED: u8 = 2;
/// The biggest that is opened: past any letter.
const MOST_OPENED: u64 = 512 << 20;

impl Seal {
    pub(super) fn new(key: &[u8; 32]) -> Self {
        let own = ring::hmac::sign(
            &ring::hmac::Key::new(ring::hmac::HMAC_SHA256, key),
            b"tuimail: what is sealed in Postgres, 1",
        );
        let key = UnboundKey::new(&AES_256_GCM, own.as_ref()).expect("32 bytes");
        Self(Arc::new(LessSafeKey::new(key)))
    }

    pub(super) fn of(key: &super::vault::Key) -> Self {
        Self::new(key.bytes())
    }

    pub(super) fn close(&self, bytes: &[u8]) -> Any<Vec<u8>> {
        if bytes.is_empty() {
            return Ok(Vec::new());
        }
        let mut small = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::fast());
        io::Write::write_all(&mut small, bytes)?;
        let small = small.finish()?;
        let (how, mut body) = if small.len() < bytes.len() / 10 * 9 {
            (DEFLATED, small)
        } else {
            (SEALED, bytes.to_vec())
        };
        let mut nonce = [0u8; NONCE_LEN];
        SystemRandom::new()
            .fill(&mut nonce)
            .map_err(|_| anyhow::anyhow!("no randomness"))?;
        self.0
            .seal_in_place_append_tag(
                Nonce::assume_unique_for_key(nonce),
                Aad::from([how]),
                &mut body,
            )
            .map_err(|_| anyhow::anyhow!("it couldn't be sealed"))?;
        let mut out = Vec::with_capacity(1 + NONCE_LEN + body.len());
        out.push(how);
        out.extend_from_slice(&nonce);
        out.extend_from_slice(&body);
        Ok(out)
    }

    pub(super) fn open(&self, bytes: &[u8]) -> Any<Vec<u8>> {
        let Some((how, rest)) = bytes.split_first() else {
            return Ok(Vec::new());
        };
        let broken = || anyhow::anyhow!("what was sealed can't be opened with this key");
        let (nonce, body) = rest.split_at_checked(NONCE_LEN).ok_or_else(broken)?;
        let nonce = Nonce::try_assume_unique_for_key(nonce).map_err(|_| broken())?;
        let mut body = body.to_vec();
        let len = self
            .0
            .open_in_place(nonce, Aad::from([*how]), &mut body)
            .map_err(|_| broken())?
            .len();
        body.truncate(len);
        if *how == SEALED {
            return Ok(body);
        }
        let mut out = Vec::new();
        let mut whole = io::Read::take(flate2::read::DeflateDecoder::new(&body[..]), MOST_OPENED);
        io::Read::read_to_end(&mut whole, &mut out)?;
        Ok(out)
    }
}

// ---- TLS, as `sslmode=require` has it: encrypted; the database's own certificate is nobody's to check here

#[derive(Clone)]
struct Tls;

#[derive(Debug)]
struct Any1(rustls::crypto::CryptoProvider);

impl rustls::client::danger::ServerCertVerifier for Any1 {
    fn verify_server_cert(
        &self,
        _: &rustls::pki_types::CertificateDer<'_>,
        _: &[rustls::pki_types::CertificateDer<'_>],
        _: &rustls::pki_types::ServerName<'_>,
        _: &[u8],
        _: rustls::pki_types::UnixTime,
    ) -> std::result::Result<rustls::client::danger::ServerCertVerified, rustls::Error> {
        Ok(rustls::client::danger::ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        signed: &rustls::DigitallySignedStruct,
    ) -> std::result::Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        let known = &self.0.signature_verification_algorithms;
        rustls::crypto::verify_tls12_signature(message, cert, signed, known)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        signed: &rustls::DigitallySignedStruct,
    ) -> std::result::Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        let known = &self.0.signature_verification_algorithms;
        rustls::crypto::verify_tls13_signature(message, cert, signed, known)
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

struct TlsTo(String);
struct Encrypted<S>(tokio_rustls::client::TlsStream<S>);

impl<S> MakeTlsConnect<S> for Tls
where
    S: AsyncRead + AsyncWrite + Unpin + Send + 'static,
{
    type Stream = Encrypted<S>;
    type TlsConnect = TlsTo;
    type Error = io::Error;

    fn make_tls_connect(&mut self, host: &str) -> io::Result<TlsTo> {
        Ok(TlsTo(host.to_string()))
    }
}

impl<S> TlsConnect<S> for TlsTo
where
    S: AsyncRead + AsyncWrite + Unpin + Send + 'static,
{
    type Stream = Encrypted<S>;
    type Error = io::Error;
    type Future = Pin<Box<dyn Future<Output = io::Result<Encrypted<S>>> + Send>>;

    fn connect(self, stream: S) -> Self::Future {
        Box::pin(async move {
            let provider = rustls::crypto::ring::default_provider();
            let config = rustls::ClientConfig::builder_with_provider(Arc::new(provider.clone()))
                .with_safe_default_protocol_versions()
                .map_err(io::Error::other)?
                .dangerous()
                .with_custom_certificate_verifier(Arc::new(Any1(provider)))
                .with_no_client_auth();
            let name = rustls::pki_types::ServerName::try_from(self.0).map_err(io::Error::other)?;
            let line = tokio_rustls::TlsConnector::from(Arc::new(config));
            Ok(Encrypted(line.connect(name, stream).await?))
        })
    }
}

impl<S: AsyncRead + AsyncWrite + Unpin> TlsStream for Encrypted<S> {
    fn channel_binding(&self) -> ChannelBinding {
        ChannelBinding::none()
    }
}

impl<S: AsyncRead + AsyncWrite + Unpin> AsyncRead for Encrypted<S> {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Cx<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_read(cx, buf)
    }
}

impl<S: AsyncRead + AsyncWrite + Unpin> AsyncWrite for Encrypted<S> {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Cx<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        Pin::new(&mut self.0).poll_write(cx, buf)
    }

    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Cx<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_flush(cx)
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Cx<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_shutdown(cx)
    }
}

/// An empty store of a test's own, in the Postgres of TUIMAIL_TEST_PG (else 127.0.0.1:5544, TESTING.md).
#[cfg(test)]
pub(crate) fn scratch() -> Place {
    use std::sync::atomic::{AtomicU32, Ordering};
    static NEXT: AtomicU32 = AtomicU32::new(0);
    let url = std::env::var("TUIMAIL_TEST_PG")
        .unwrap_or_else(|_| "postgresql://postgres@127.0.0.1:5544/postgres".into());
    let place = Place::parse(&url).unwrap();
    let name = format!(
        "t{}_{}_{}",
        std::process::id(),
        chrono::Utc::now().timestamp_millis(),
        NEXT.fetch_add(1, Ordering::Relaxed)
    );
    Connection::new(&place, Seal::new(&[0; 32]))
        .execute_batch(&format!("CREATE SCHEMA {name}"))
        .expect("the tests' Postgres (TESTING.md)");
    place.with(&format!("-c search_path={name}"))
}

/// A whole database of a test's own.
#[cfg(test)]
pub(crate) async fn scratch_database() -> Place {
    let place = scratch();
    let name = format!("d{}", chrono::Utc::now().timestamp_micros());
    let (client, _told) = place.alone().await.unwrap();
    client
        .batch_execute(&format!("CREATE DATABASE {name}"))
        .await
        .unwrap();
    let mut config = place.0.clone();
    config.dbname(name).options("");
    Place(config)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_is_sealed_opens_with_its_key_alone() {
        let (one, other) = (Seal::new(&[1; 32]), Seal::new(&[2; 32]));
        for bytes in [&b""[..], b"x", &[7; 5000]] {
            let mut sealed = one.close(bytes).unwrap();
            assert_eq!(one.open(&sealed).unwrap(), bytes);
            if !sealed.is_empty() {
                assert!(other.open(&sealed).is_err());
                *sealed.last_mut().unwrap() ^= 1;
                assert!(one.open(&sealed).is_err());
                assert!(one.open(&sealed[..5]).is_err());
            }
        }
    }

    #[test]
    fn a_change_is_made_whole_or_not_at_all() {
        let place = scratch();
        let mut db = Connection::new(&place, Seal::new(&[0; 32]));
        db.execute_batch("CREATE TABLE t (n BIGINT PRIMARY KEY)")
            .unwrap();
        {
            let tx = db.transaction().unwrap();
            tx.execute("INSERT INTO t VALUES (?1)", params![1]).unwrap();
            assert!(tx.execute("INSERT INTO t VALUES (?1)", params![1]).is_err());
            assert!(tx.commit().is_err()); // Postgres itself would say yes, and make nothing
        }
        let tx = db.transaction().unwrap();
        tx.execute("INSERT INTO t VALUES (?1)", params![2]).unwrap();
        drop(tx);
        let count = |db: &Connection| -> i64 {
            db.query_row("SELECT count(*) FROM t", params![], |r| r.get(0))
                .unwrap()
        };
        assert_eq!(count(&db), 0);
        // The line lost in the middle: nothing of it, and the next change is made.
        let tx = db.transaction().unwrap();
        tx.execute("INSERT INTO t VALUES (?1)", params![3]).unwrap();
        let own: i64 = tx
            .query_row("SELECT pg_backend_pid()", params![], |r| r.get(0))
            .unwrap();
        let other = Connection::new(&place, Seal::new(&[0; 32]));
        other
            .query_row("SELECT pg_terminate_backend(?1::int)", params![own], |_| {
                Ok(())
            })
            .unwrap();
        assert!(tx.execute("INSERT INTO t VALUES (?1)", params![4]).is_err());
        assert!(tx.commit().is_err());
        db.execute("INSERT INTO t VALUES (?1)", params![5]).unwrap();
        assert_eq!(count(&db), 1);
    }
}
