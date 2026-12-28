// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Cluster-wide System DO alarm index.
//!
//! Instead of writing per-alarm objects into the cluster bucket, cluster alarms
//! are indexed in a single internal replicated SQLite actor stored under
//! `system/alarms/` using the same `Leadership`, `Leaders`, and LTX WAL-capture
//! machinery as user Durable Objects (without V8 isolate overhead).
//!
//! Design invariants:
//! - Authoritative alarm state stays in each target Durable Object's own SQLite
//!   database (`_cf_METADATA`). The System DO holds only the wake index.
//! - Wakes are fire-and-forget hints dispatched outside SQLite borrows and
//!   without awaiting user DO execution, so re-entrant `setAlarm()` calls from
//!   inside `alarm()` cannot deadlock.
//! - Every live non-draining node monitors the System DO leader in `alarms_loop`
//!   using in-memory `Registry` state (zero steady-state bucket ops while idle)
//!   and claims the System DO promptly when it becomes unowned.
//! - Queries filter due alarms against the namespaces currently advertised by
//!   live non-draining nodes using the `(namespace, due_ms)` index, while wake
//!   backoff lives in memory, so unserved or removed namespaces cause zero
//!   wakes, zero bucket `LIST`s, and zero WAL writes.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::collections::HashSet;
use std::path::Path;
use std::path::PathBuf;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::time::Duration;

use cluster::AlarmMutation;
use cluster::AlarmWake;
use cluster::Cluster;
use cluster::Layout;
use cluster::Removal;
use cluster::Route;
use cluster::SYSTEM_ALARMS_ACTOR;
use cluster::SYSTEM_ALARMS_NAMESPACE;
use cluster::ServedNamespaces;
use cluster::decode_alarm_name;
use cluster::encode_alarm_name;
use cluster::should_claim_unowned;
use cluster::wake_backoff_ms;
use cluster::wake_target;
use futures::FutureExt as _;
use kj::http::HeaderId;
use kj::http::Headers;
use kj::http::Method;
use kj::io::AsyncOutputStream;
use kj_rs::KjMaybe;
use sqlite_rs::Database;
use sqlite_rs::OpenMode;
use sqlite_rs::Param;
use sqlite_rs::Statement;
use sqlite_rs::Vfs;
use sqlite_rs::VfsOptions;
use sqlite_rs::WalObserver;
use tokio::sync::Notify;
use tokio::sync::Semaphore;
use tokio::time::Instant;

use crate::Result;
use crate::bridge::ffi;
use crate::cluster::ClusterNode;
use crate::cluster::is_moved;
use crate::config::Factory;
use crate::services::header_table;

/// `WorkerdDebugPort.getEntrypoint` name for internal System DO alarm RPCs over
/// the authenticated peer CONNECT session.
pub(crate) const SYSTEM_ALARMS_ENTRYPOINT: &str = "system-alarms";
/// Internal URL for alarm index mutations (`POST`) over the peer CONNECT session.
pub(crate) const MUTATE_URL: &str = "http://cluster/_system/alarms/mutate";
/// Internal URL for fire-and-forget wake hints (`POST`) over the peer CONNECT session.
pub(crate) const WAKE_URL: &str = "http://cluster/_system/alarms/wake";
/// Maximum accepted JSON payload size for internal alarm endpoints (64 KiB,
/// comfortably above the 32 KiB inline name cap plus base64 and JSON framing).
pub(crate) const MAX_ALARM_BODY: usize = 64 * 1024;

/// Maximum due alarms dispatched per wake tick before yielding.
const WAKES_PER_TICK: usize = 64;
/// Maximum concurrent outbound wake RPCs from the System DO leader.
const WAKE_CONCURRENCY: usize = 32;
/// Maximum concurrent outbound wake RPCs to any single peer, so one
/// unreachable peer cannot exhaust all permits and starve healthy peers.
const MAX_IN_FLIGHT_WAKES_PER_PEER: usize = 8;
/// Magic bytes written into `.lock` so `sweep_stale_siblings` only removes
/// directories positively identified as workerd-created System DO directories.
const LOCK_MARKER: &[u8] = b"workerd-system-alarms\n";

/// Minimum age of an unlocked `.lock` file without `alarms.sqlite` before
/// `sweep_stale_siblings` removes it (closes the microsecond `create_new` to
/// `try_lock` startup window).
const STALE_LOCK_MIN_AGE: Duration = Duration::from_secs(5);
/// Cooldown before a node whose local System DO open failed attempts to claim
/// leadership again, letting healthy peers take over immediately.
const LOCAL_CLAIM_BACKOFF: Duration = Duration::from_secs(10);
/// Base retry interval (before `unsafeTimeDivisor`) between wake attempts for
/// the same still-present due alarm.
const WAKE_BASE_RETRY_MS: u64 = 2_000;
/// Timeout for a single peer RPC (and inbound body read) on `system-alarms`.
pub(crate) const PEER_RPC_TIMEOUT: Duration = Duration::from_secs(5);
/// Initial backoff when retrying a mutation against an unreachable System DO host.
const MUTATE_RETRY_BASE_MS: u64 = 100;
/// Maximum backoff between mutation retries during System DO failover.
const MUTATE_RETRY_MAX_MS: u64 = 500;
/// Delay before resuming a wake backlog when a tick hits `WAKES_PER_TICK` or
/// saturates `WAKE_CONCURRENCY`.
const BACKLOG_YIELD: Duration = Duration::from_millis(10);

const SCHEMA_STATEMENTS: &[&str] = &[
    "CREATE TABLE IF NOT EXISTS cluster_alarms (
        namespace TEXT NOT NULL,
        actor TEXT NOT NULL,
        due_ms INTEGER NOT NULL,
        name BLOB,
        epoch INTEGER NOT NULL,
        seq INTEGER NOT NULL,
        owner_node TEXT,
        PRIMARY KEY (namespace, actor)
    ) WITHOUT ROWID;",
    "CREATE INDEX IF NOT EXISTS cluster_alarms_due
        ON cluster_alarms (due_ms);",
    "CREATE INDEX IF NOT EXISTS cluster_alarms_ns_due
        ON cluster_alarms (namespace, due_ms);",
];

/// A due alarm row returned by [`SystemAlarmsDb::query_due`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct DueAlarm {
    pub namespace: String,
    pub actor: String,
    pub due_ms: u64,
    pub name: Option<Vec<u8>>,
    pub owner_node: Option<String>,
}

/// Outcome of handling a remote System DO alarm `mutate` RPC.
#[derive(Debug)]
pub(crate) enum MutateOutcome {
    /// Mutation applied and durably committed to the bucket (or superseded no-op).
    Ok,
    /// This node does not currently lead the System DO; caller should re-route.
    Moved,
    /// Malformed payload (e.g. invalid base64 name).
    BadRequest(String),
    /// Transient commit or SQLite failure.
    Error(String),
}

fn clamp_i64(value: u64) -> i64 {
    i64::try_from(value).unwrap_or(i64::MAX)
}

fn nonneg_u64(value: i64) -> u64 {
    u64::try_from(value).unwrap_or(0)
}

/// Forwards SQLite WAL writes of `alarms.sqlite` into `Cluster::wal_write`.
struct SystemWalObserver {
    cluster: Rc<Cluster>,
}

impl WalObserver for SystemWalObserver {
    fn wal_write(&self, path: &str, offset: u64, data: &[u8]) {
        self.cluster
            .wal_write(SYSTEM_ALARMS_NAMESPACE, path, offset, data);
    }
}

/// In-memory wake retry state for one `(namespace, actor)` alarm.
#[derive(Clone, Copy, Debug)]
struct WakeBackoff {
    retry_after_ms: u64,
    attempts: u32,
}

/// Error from applying a mutation to [`SystemAlarmsDb`], distinguishing client
/// payload defects from transient SQLite/storage failures.
#[derive(Debug)]
pub(crate) enum ApplyError {
    BadRequest(String),
    Storage(crate::Error),
}

impl From<crate::Error> for ApplyError {
    fn from(err: crate::Error) -> Self {
        Self::Storage(err)
    }
}

/// SQLite-backed store for the System DO alarm index.
///
/// The persistent `cluster_alarms` table lives in `alarms.sqlite` (captured via
/// `Vfs::on_disk_observed` into the bucket LTX log). Ephemeral wake backoff
/// lives purely in memory so wake/membership bookkeeping never writes to the
/// WAL or emits LTX frames.
pub(crate) struct SystemAlarmsDb {
    set_stmt: RefCell<Statement>,
    clear_stmt: RefCell<Statement>,
    opened_stmt: RefCell<Statement>,
    due_all_stmt: RefCell<Statement>,
    due_ns_stmt: RefCell<Statement>,
    get_name_stmt: RefCell<Statement>,
    next_due_all_stmt: RefCell<Statement>,
    next_due_ns_stmt: RefCell<Statement>,
    /// Ephemeral per-alarm wake backoff (`namespace -> actor -> WakeBackoff`),
    /// cleared when an alarm row is updated or deleted.
    backoff: RefCell<HashMap<String, HashMap<String, WakeBackoff>>>,
    #[cfg(test)]
    db: Database,
    #[cfg(not(test))]
    _db: Database,
}

impl SystemAlarmsDb {
    /// Opens or initializes `alarms.sqlite` inside `vfs`.
    pub(crate) fn open(vfs: &Vfs) -> Result<Self> {
        let db = Database::open(vfs, "alarms.sqlite", OpenMode::Create)?;
        db.run("PRAGMA journal_mode = WAL;", &[])?.finish()?;
        for sql in SCHEMA_STATEMENTS {
            db.run(sql, &[])?.finish()?;
        }

        let set_stmt = db.prepare(
            "INSERT INTO cluster_alarms (namespace, actor, due_ms, name, epoch, seq, owner_node)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
             ON CONFLICT (namespace, actor) DO UPDATE SET
               due_ms = excluded.due_ms,
               name = COALESCE(excluded.name, cluster_alarms.name),
               epoch = excluded.epoch,
               seq = excluded.seq,
               owner_node = COALESCE(excluded.owner_node, cluster_alarms.owner_node)
             WHERE excluded.epoch > cluster_alarms.epoch
                OR (excluded.epoch = cluster_alarms.epoch AND excluded.seq > cluster_alarms.seq)
                OR (excluded.epoch = cluster_alarms.epoch AND excluded.seq = cluster_alarms.seq
                    AND (excluded.due_ms != cluster_alarms.due_ms
                         OR (cluster_alarms.name IS NULL AND excluded.name IS NOT NULL)))",
        )?;
        let clear_stmt = db.prepare(
            "DELETE FROM cluster_alarms
             WHERE namespace = ?1 AND actor = ?2
               AND (epoch < ?3 OR (epoch = ?3 AND seq <= ?4))",
        )?;
        let opened_stmt = db.prepare(
            "INSERT INTO cluster_alarms (namespace, actor, due_ms, name, epoch, seq, owner_node)
             VALUES (?1, ?2, ?3, ?4, ?5, 0, ?6)
             ON CONFLICT (namespace, actor) DO UPDATE SET
               due_ms = CASE
                 WHEN excluded.epoch > cluster_alarms.epoch THEN excluded.due_ms
                 WHEN cluster_alarms.seq = 0 AND excluded.due_ms < cluster_alarms.due_ms THEN excluded.due_ms
                 ELSE cluster_alarms.due_ms
               END,
               name = COALESCE(excluded.name, cluster_alarms.name),
               epoch = CASE
                 WHEN excluded.epoch > cluster_alarms.epoch THEN excluded.epoch
                 ELSE cluster_alarms.epoch
               END,
               seq = CASE
                 WHEN excluded.epoch > cluster_alarms.epoch THEN 0
                 ELSE cluster_alarms.seq
               END,
               owner_node = COALESCE(excluded.owner_node, cluster_alarms.owner_node)
             WHERE excluded.epoch > cluster_alarms.epoch
                OR (excluded.epoch = cluster_alarms.epoch
                    AND ((cluster_alarms.seq = 0 AND excluded.due_ms < cluster_alarms.due_ms)
                         OR (cluster_alarms.name IS NULL AND excluded.name IS NOT NULL)
                         OR (cluster_alarms.owner_node IS NULL AND excluded.owner_node IS NOT NULL)))",
        )?;
        let due_all_stmt = db.prepare(
            "SELECT namespace, actor, due_ms, name, owner_node
             FROM cluster_alarms
             WHERE due_ms <= ?1
             ORDER BY due_ms ASC",
        )?;
        let due_ns_stmt = db.prepare(
            "SELECT actor, due_ms, owner_node
             FROM cluster_alarms
             WHERE namespace = ?1 AND due_ms <= ?2
             ORDER BY due_ms ASC",
        )?;
        let get_name_stmt = db.prepare(
            "SELECT name
             FROM cluster_alarms
             WHERE namespace = ?1 AND actor = ?2",
        )?;
        let next_due_all_stmt =
            db.prepare("SELECT MIN(due_ms) FROM cluster_alarms WHERE due_ms > ?1")?;
        let next_due_ns_stmt = db.prepare(
            "SELECT MIN(due_ms) FROM cluster_alarms WHERE namespace = ?1 AND due_ms > ?2",
        )?;

        Ok(Self {
            set_stmt: RefCell::new(set_stmt),
            clear_stmt: RefCell::new(clear_stmt),
            opened_stmt: RefCell::new(opened_stmt),
            due_all_stmt: RefCell::new(due_all_stmt),
            due_ns_stmt: RefCell::new(due_ns_stmt),
            get_name_stmt: RefCell::new(get_name_stmt),
            next_due_all_stmt: RefCell::new(next_due_all_stmt),
            next_due_ns_stmt: RefCell::new(next_due_ns_stmt),
            backoff: RefCell::new(HashMap::new()),
            #[cfg(test)]
            db,
            #[cfg(not(test))]
            _db: db,
        })
    }

    /// Applies an [`AlarmMutation`]. Returns `Ok(true)` if the persistent
    /// `cluster_alarms` table changed, `Ok(false)` if the mutation was a no-op
    /// or superseded by a newer `(epoch, seq)`.
    pub(crate) fn apply_mutation(
        &self,
        mutation: &AlarmMutation,
    ) -> std::result::Result<bool, ApplyError> {
        match mutation {
            AlarmMutation::Set {
                namespace,
                actor,
                due_ms: Some(due_ms),
                name_b64,
                epoch,
                seq,
                owner_node,
            } => {
                let name = decode_alarm_name(name_b64.as_deref())
                    .map_err(|e| ApplyError::BadRequest(format!("invalid alarm name_b64: {e}")))?;
                let changed = {
                    let mut stmt = self.set_stmt.borrow_mut();
                    let rows = stmt.run(&[
                        namespace.as_str().into(),
                        actor.as_str().into(),
                        clamp_i64(*due_ms).into(),
                        name.as_deref().map_or(Param::Null, Param::Blob),
                        clamp_i64(*epoch).into(),
                        clamp_i64(*seq).into(),
                        owner_node.as_deref().map_or(Param::Null, Param::Text),
                    ])?;
                    rows.change_count()? > 0
                };
                if changed {
                    self.clear_backoff(namespace, actor);
                }
                Ok(changed)
            }
            AlarmMutation::Set {
                namespace,
                actor,
                due_ms: None,
                epoch,
                seq,
                ..
            } => {
                let changed = {
                    let mut stmt = self.clear_stmt.borrow_mut();
                    let rows = stmt.run(&[
                        namespace.as_str().into(),
                        actor.as_str().into(),
                        clamp_i64(*epoch).into(),
                        clamp_i64(*seq).into(),
                    ])?;
                    rows.change_count()? > 0
                };
                if changed {
                    self.clear_backoff(namespace, actor);
                }
                Ok(changed)
            }
            AlarmMutation::Opened {
                namespace,
                actor,
                due_ms,
                name_b64,
                epoch,
                owner_node,
            } => {
                let name = decode_alarm_name(name_b64.as_deref())
                    .map_err(|e| ApplyError::BadRequest(format!("invalid alarm name_b64: {e}")))?;
                let changed = {
                    let mut stmt = self.opened_stmt.borrow_mut();
                    let rows = stmt.run(&[
                        namespace.as_str().into(),
                        actor.as_str().into(),
                        clamp_i64(*due_ms).into(),
                        name.as_deref().map_or(Param::Null, Param::Blob),
                        clamp_i64(*epoch).into(),
                        owner_node.as_deref().map_or(Param::Null, Param::Text),
                    ])?;
                    rows.change_count()? > 0
                };
                if changed {
                    self.clear_backoff(namespace, actor);
                }
                Ok(changed)
            }
        }
    }

    fn clear_backoff(&self, namespace: &str, actor: &str) {
        let mut backoff = self.backoff.borrow_mut();
        if let Some(actors) = backoff.get_mut(namespace) {
            actors.remove(actor);
            if actors.is_empty() {
                backoff.remove(namespace);
            }
        }
    }

    fn in_backoff(&self, namespace: &str, actor: &str, now_ms: u64) -> bool {
        let backoff = self.backoff.borrow();
        backoff
            .get(namespace)
            .and_then(|actors| actors.get(actor))
            .is_some_and(|entry| entry.retry_after_ms > now_ms)
    }

    /// Returns the number of wake attempts recorded in memory for `(namespace, actor)`.
    pub(crate) fn wake_attempts(&self, namespace: &str, actor: &str) -> u32 {
        self.backoff
            .borrow()
            .get(namespace)
            .and_then(|actors| actors.get(actor))
            .map_or(0, |entry| entry.attempts)
    }

    /// Returns up to `limit` due alarms in `served` namespaces that are not
    /// currently in wake backoff or `skip`ped (e.g. healthy serving owner still
    /// within its grace window, already in flight, or targeting a saturated
    /// peer), earliest first.
    pub(crate) fn query_due(
        &self,
        served: &ServedNamespaces,
        now_ms: u64,
        limit: usize,
        mut skip: impl FnMut(&str, &str, u64, Option<&str>) -> bool,
    ) -> Result<Vec<DueAlarm>> {
        if limit == 0 {
            return Ok(Vec::new());
        }
        let now = clamp_i64(now_ms);
        match served {
            ServedNamespaces::All => {
                let mut stmt = self.due_all_stmt.borrow_mut();
                let mut rows = stmt.run(&[now.into()])?;
                let mut out = Vec::new();
                while !rows.is_done() && out.len() < limit {
                    let namespace = rows.text(0)?;
                    let actor = rows.text(1)?;
                    let due_ms = nonneg_u64(rows.i64(2)?);
                    let owner_node = rows.maybe_text(4)?;
                    if !self.in_backoff(&namespace, &actor, now_ms)
                        && !skip(&namespace, &actor, due_ms, owner_node.as_deref())
                    {
                        out.push(DueAlarm {
                            namespace,
                            actor,
                            due_ms,
                            name: rows.maybe_blob(3)?,
                            owner_node,
                        });
                    }
                    rows.next_row()?;
                }
                Ok(out)
            }
            ServedNamespaces::Only(namespaces) => {
                if namespaces.is_empty() {
                    return Ok(Vec::new());
                }
                // Select lightweight keys and timestamps across served namespaces
                // first so a multi-namespace cold backlog never loads `name` blobs
                // for rows that will be truncated past `limit`.
                let mut candidates = Vec::new();
                {
                    let mut stmt = self.due_ns_stmt.borrow_mut();
                    for ns in namespaces {
                        let mut rows = stmt.run(&[ns.as_str().into(), now.into()])?;
                        let mut taken = 0usize;
                        while !rows.is_done() && taken < limit {
                            let actor = rows.text(0)?;
                            let due_ms = nonneg_u64(rows.i64(1)?);
                            let owner_node = rows.maybe_text(2)?;
                            if !self.in_backoff(ns, &actor, now_ms)
                                && !skip(ns, &actor, due_ms, owner_node.as_deref())
                            {
                                candidates.push(DueAlarm {
                                    namespace: ns.clone(),
                                    actor,
                                    due_ms,
                                    name: None,
                                    owner_node,
                                });
                                taken += 1;
                            }
                            rows.next_row()?;
                        }
                    }
                }
                candidates.sort_by_key(|a| a.due_ms);
                candidates.truncate(limit);
                let mut name_stmt = self.get_name_stmt.borrow_mut();
                for alarm in &mut candidates {
                    let rows = name_stmt
                        .run(&[alarm.namespace.as_str().into(), alarm.actor.as_str().into()])?;
                    if !rows.is_done() {
                        alarm.name = rows.maybe_blob(0)?;
                    }
                }
                Ok(candidates)
            }
        }
    }

    /// Records a wake attempt for `(namespace, actor)` in memory with bounded
    /// exponential backoff starting at `base_retry_ms`, returning the 0-indexed
    /// attempt number for this wake (used to rotate target peers on retries).
    pub(crate) fn record_wake_attempt(
        &self,
        namespace: &str,
        actor: &str,
        now_ms: u64,
        base_retry_ms: u64,
    ) -> u32 {
        let mut backoff = self.backoff.borrow_mut();
        let actors = backoff.entry(namespace.to_owned()).or_default();
        let attempt = actors.get(actor).map_or(0, |e| e.attempts);
        let delay = wake_backoff_ms(attempt, base_retry_ms);
        actors.insert(
            actor.to_owned(),
            WakeBackoff {
                retry_after_ms: now_ms.saturating_add(delay),
                attempts: attempt.saturating_add(1),
            },
        );
        attempt
    }

    /// Returns the earliest future wake timestamp across `served` namespaces
    /// (minimum of the next future `due_ms` and the next unexpired `backoff`
    /// retry), or `None` when no alarms in served namespaces are pending.
    pub(crate) fn next_wake_ms(
        &self,
        served: &ServedNamespaces,
        now_ms: u64,
    ) -> Result<Option<u64>> {
        let now = clamp_i64(now_ms);
        let next_due = match served {
            ServedNamespaces::All => {
                let mut stmt = self.next_due_all_stmt.borrow_mut();
                let rows = stmt.run(&[now.into()])?;
                if rows.is_done() || rows.is_null(0)? {
                    None
                } else {
                    Some(nonneg_u64(rows.i64(0)?))
                }
            }
            ServedNamespaces::Only(namespaces) => {
                if namespaces.is_empty() {
                    return Ok(None);
                }
                let mut stmt = self.next_due_ns_stmt.borrow_mut();
                let mut earliest: Option<u64> = None;
                for ns in namespaces {
                    let rows = stmt.run(&[ns.as_str().into(), now.into()])?;
                    if !rows.is_done() && !rows.is_null(0)? {
                        let due = nonneg_u64(rows.i64(0)?);
                        earliest = Some(earliest.map_or(due, |e| e.min(due)));
                    }
                }
                earliest
            }
        };
        let next_retry = {
            let backoff = self.backoff.borrow();
            match served {
                ServedNamespaces::All => backoff
                    .values()
                    .flat_map(HashMap::values)
                    .filter(|entry| entry.retry_after_ms > now_ms)
                    .map(|entry| entry.retry_after_ms)
                    .min(),
                ServedNamespaces::Only(namespaces) => namespaces
                    .iter()
                    .filter_map(|ns| backoff.get(ns))
                    .flat_map(HashMap::values)
                    .filter(|entry| entry.retry_after_ms > now_ms)
                    .map(|entry| entry.retry_after_ms)
                    .min(),
            }
        };
        Ok(match (next_due, next_retry) {
            (Some(a), Some(b)) => Some(a.min(b)),
            (a, b) => a.or(b),
        })
    }

    /// Total rows in `cluster_alarms` (for unit tests).
    #[cfg(test)]
    pub(crate) fn count(&self) -> Result<u64> {
        let rows = self.db.run("SELECT COUNT(*) FROM cluster_alarms;", &[])?;
        Ok(nonneg_u64(rows.i64(0)?))
    }
}

/// Per-process directory layout for the System DO's `alarms.sqlite`.
///
/// When a writable local disk parent directory is configured (selected by
/// `cluster_storage_root` so it never collides with a Durable Object namespace
/// directory), stores files under `<parent>/<node_id>` and reclaims abandoned
/// sibling directories from crashed processes via a `.lock` file lock. Only
/// diskless configurations fall back to an exclusively created random `0700`
/// directory in `std::env::temp_dir()`.
pub(crate) struct SystemAlarmsLayout {
    parent: Option<PathBuf>,
    dir: PathBuf,
    dir_lock: RefCell<Option<std::fs::File>>,
}

impl SystemAlarmsLayout {
    pub(crate) fn new(node_id: &str, storage_parent: Option<PathBuf>) -> Self {
        if let Some(parent) = storage_parent {
            let dir = parent.join(node_id);
            Self {
                parent: Some(parent),
                dir,
                dir_lock: RefCell::new(None),
            }
        } else {
            let dir = std::env::temp_dir()
                .join(format!("workerd-cluster-alarms-{}", cluster::random_id()));
            Self {
                parent: None,
                dir,
                dir_lock: RefCell::new(None),
            }
        }
    }

    fn db_path(&self) -> PathBuf {
        self.dir.join("alarms.sqlite")
    }

    pub(crate) fn ensure_dir(&self) -> cluster::Result<()> {
        if self.dir_lock.borrow().is_some() {
            return Ok(());
        }
        if let Some(parent) = &self.parent {
            create_private_dir_if_absent(parent)?;
            if let Some(self_name) = self.dir.file_name().and_then(|n| n.to_str()) {
                sweep_stale_siblings(parent, self_name);
            }
        }
        create_private_dir_exclusive(&self.dir)?;
        let lock_path = self.dir.join(".lock");
        let lock = match open_exclusive_lock(&lock_path) {
            Ok(file) => file,
            Err(e) => {
                let _ = std::fs::remove_dir_all(&self.dir);
                return Err(e.into());
            }
        };
        *self.dir_lock.borrow_mut() = Some(lock);
        Ok(())
    }

    pub(crate) fn release_and_remove(&self) {
        let had_lock = self.dir_lock.borrow_mut().take().is_some();
        if had_lock {
            let _ = std::fs::remove_dir_all(&self.dir);
        }
    }
}

fn create_private_dir_exclusive(path: &Path) -> std::io::Result<()> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::DirBuilderExt as _;
        std::fs::DirBuilder::new().mode(0o700).create(path)
    }
    #[cfg(not(unix))]
    {
        std::fs::DirBuilder::new().create(path)
    }
}

fn create_private_dir_if_absent(path: &Path) -> std::io::Result<()> {
    match create_private_dir_exclusive(path) {
        Ok(()) => Ok(()),
        Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {
            let meta = std::fs::symlink_metadata(path)?;
            if !meta.is_dir() {
                return Err(std::io::Error::other(format!(
                    "{}: expected directory for System DO storage",
                    path.display()
                )));
            }
            Ok(())
        }
        Err(e) => Err(e),
    }
}

fn open_exclusive_lock(path: &Path) -> std::io::Result<std::fs::File> {
    use std::io::Write as _;

    let mut opts = std::fs::OpenOptions::new();
    opts.read(true).write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt as _;
        opts.mode(0o600);
    }
    let mut file = opts.open(path)?;
    match file.try_lock() {
        Ok(()) => {
            file.write_all(LOCK_MARKER)?;
            Ok(file)
        }
        Err(std::fs::TryLockError::WouldBlock) => Err(std::io::Error::other(format!(
            "{}: System DO directory is locked by another process",
            path.display()
        ))),
        Err(std::fs::TryLockError::Error(e)) => Err(e),
    }
}

/// Returns `true` iff `dir` contains only files/directories created by
/// `SystemAlarmsLayout` and `cluster::Leaders`, refusing to delete foreign data.
fn is_system_alarms_sibling(dir: &Path) -> bool {
    let Ok(entries) = std::fs::read_dir(dir) else {
        return false;
    };
    for entry in entries.flatten() {
        let Ok(kind) = entry.file_type() else {
            return false;
        };
        let name = entry.file_name();
        let Some(name) = name.to_str() else {
            return false;
        };
        let known = match name {
            ".lock"
            | "alarms.sqlite"
            | "alarms.sqlite-wal"
            | "alarms.sqlite-shm"
            | "alarms.sqlite-journal" => kind.is_file(),
            "alarms.sqlite.restore" | "alarms.sqlite.log" => kind.is_dir(),
            _ => false,
        };
        if !known {
            return false;
        }
    }
    true
}

/// Removes abandoned sibling directories under `<parent>` whose `.lock` file
/// carries [`LOCK_MARKER`], is no longer held by a live process, contains only
/// known System DO files, and is old enough (or already populated with
/// `alarms.sqlite`) not to race another process's `create_new` -> `try_lock`.
fn sweep_stale_siblings(parent: &Path, self_name: &str) {
    use std::io::Read as _;

    if !std::fs::symlink_metadata(parent).is_ok_and(|m| m.is_dir()) {
        return;
    }
    let Ok(entries) = std::fs::read_dir(parent) else {
        return;
    };
    for entry in entries.flatten() {
        if entry.file_name() == self_name {
            continue;
        }
        if !entry.file_type().is_ok_and(|t| t.is_dir()) {
            continue;
        }
        let sibling = entry.path();
        let lock_path = sibling.join(".lock");
        let Ok(lock_meta) = std::fs::symlink_metadata(&lock_path) else {
            continue;
        };
        if !lock_meta.is_file() {
            continue;
        }
        let populated = sibling.join("alarms.sqlite").exists();
        let old_enough = lock_meta
            .modified()
            .ok()
            .and_then(|mtime| mtime.elapsed().ok())
            .is_some_and(|age| age >= STALE_LOCK_MIN_AGE);
        if !populated && !old_enough {
            continue;
        }
        let Ok(mut file) = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open(&lock_path)
        else {
            continue;
        };
        if file.try_lock().is_ok() {
            let mut magic = [0u8; 32];
            let read_len = file.read(&mut magic).unwrap_or(0);
            let valid_marker = magic[..read_len].starts_with(LOCK_MARKER);
            // Release the handle before removing the directory (required on Windows).
            drop(file);
            if valid_marker && is_system_alarms_sibling(&sibling) {
                let _ = std::fs::remove_dir_all(&sibling);
            }
        }
    }
}

impl Layout for SystemAlarmsLayout {
    fn place(&self, _lane: &str) -> cluster::Result<PathBuf> {
        self.ensure_dir()?;
        Ok(self.db_path())
    }

    fn clear(&self) -> cluster::Result<Removal> {
        let dir = self.dir.clone();
        Ok(Box::new(move || {
            for suffix in ["", "-wal", "-shm", "-journal"] {
                let path = dir.join(format!("alarms.sqlite{suffix}"));
                if let Err(e) = std::fs::remove_file(&path)
                    && e.kind() != std::io::ErrorKind::NotFound
                {
                    return Err(e.into());
                }
            }
            for dir_name in ["alarms.sqlite.restore", "alarms.sqlite.log"] {
                let path = dir.join(dir_name);
                if let Err(e) = std::fs::remove_dir_all(&path)
                    && e.kind() != std::io::ErrorKind::NotFound
                {
                    tracing::warn!("removing stale System DO directory {}: {e}", path.display());
                }
            }
            Ok(())
        }))
    }
}

struct OpenSystemDb {
    epoch: u64,
    db: SystemAlarmsDb,
}

/// Removes `(namespace, actor)` from `in_flight` (and decrements any per-peer
/// in-flight counter) and wakes `run_loop` when a wake task completes or drops.
struct InFlightWakeGuard {
    in_flight: Rc<RefCell<HashMap<String, HashSet<String>>>>,
    in_flight_per_peer: Rc<RefCell<HashMap<String, usize>>>,
    notify: Rc<Notify>,
    namespace: String,
    actor: String,
    target_peer: Option<String>,
}

impl Drop for InFlightWakeGuard {
    fn drop(&mut self) {
        let mut map = self.in_flight.borrow_mut();
        if let Some(actors) = map.get_mut(&self.namespace) {
            actors.remove(&self.actor);
            if actors.is_empty() {
                map.remove(&self.namespace);
            }
        }
        drop(map);
        if let Some(peer) = &self.target_peer {
            let mut peers = self.in_flight_per_peer.borrow_mut();
            if let Some(count) = peers.get_mut(peer) {
                *count = count.saturating_sub(1);
                if *count == 0 {
                    peers.remove(peer);
                }
            }
        }
        self.notify.notify_one();
    }
}

/// Response status classification for a peer RPC to `system-alarms`.
enum PeerAlarmStatus {
    Ok,
    Moved,
    BadRequest(String),
    NotFound,
    ServerError(String),
}

/// Manages this node's client and (when leading) server role for the cluster's
/// System DO alarm index.
pub(crate) struct SystemAlarms {
    cluster: Rc<Cluster>,
    factory: Rc<Factory>,
    /// Back-reference to the owning `ClusterNode` for opening peer CONNECT sessions
    /// (`ClusterNode::peer_alarm_service`) without creating an `Rc` cycle.
    node: RefCell<Weak<ClusterNode>>,
    layout: SystemAlarmsLayout,
    /// Serializes opening/restoring or handing off the local `OpenSystemDb`.
    /// Never held across `sync_actor()` commits so concurrent writers coalesce
    /// via `Leaders::commit` group commit.
    open_lock: tokio::sync::Mutex<()>,
    open: RefCell<Option<OpenSystemDb>>,
    /// Set once graceful drain hands off the System DO so no further local or
    /// remote writes reopen or mutate it here.
    handed_off: Cell<bool>,
    /// Set once a legacy `alarms/` check has succeeded for this process.
    legacy_checked: Rc<Cell<bool>>,
    /// Prevents overlapping detached legacy `alarms/` checks while one is running.
    legacy_check_in_flight: Rc<Cell<bool>>,
    /// Cooldown deadline after a local storage or restore failure during which
    /// this node will not claim System DO leadership, letting healthy peers lead.
    local_claim_backoff_until: Cell<Option<Instant>>,
    /// Last-known remote System DO leader `(node_id, address)` for zero-bucket-op
    /// steady-state checks on non-leader nodes.
    cached_leader: RefCell<Option<(String, String)>>,
    /// Earliest timestamp (ms since Unix epoch) at which the leader's `run_loop`
    /// is scheduled to wake up next, so `Clear` mutations and later-due `Set`s
    /// do not trigger redundant full `leader_tick` scans.
    leader_next_wake_ms: Cell<Option<u64>>,
    /// Wakes `run_loop` when a sooner alarm is written or leadership changes.
    wake_notify: Rc<Notify>,
    /// Bounds concurrent outbound wake RPCs from the leader.
    wake_semaphore: Arc<Semaphore>,
    /// Alarms currently having a local or remote wake task in flight (`namespace -> actors`).
    in_flight_wakes: Rc<RefCell<HashMap<String, HashSet<String>>>>,
    /// Number of concurrent outbound wake RPCs in flight per target peer.
    in_flight_per_peer: Rc<RefCell<HashMap<String, usize>>>,
    /// Base wake retry interval after applying `unsafeTimeDivisor`.
    wake_retry_ms: u64,
    /// `(namespace_hash, actor)` keys that must not be wake-forwarded again until
    /// their deadline (either received as a 1-hop forwarded wake or recently forwarded).
    no_forward: RefCell<HashMap<(String, String), Instant>>,
}

impl Drop for SystemAlarms {
    fn drop(&mut self) {
        // Close SQLite and release `.lock` before deleting the directory.
        self.open.borrow_mut().take();
        self.layout.release_and_remove();
    }
}

impl SystemAlarms {
    pub(crate) fn new(
        cluster: Rc<Cluster>,
        factory: Rc<Factory>,
        time_divisor: u64,
        storage_root: Option<PathBuf>,
    ) -> Rc<Self> {
        let divisor = time_divisor.max(1);
        let wake_retry_ms = (WAKE_BASE_RETRY_MS / divisor).max(50);
        let layout = SystemAlarmsLayout::new(cluster.node(), storage_root);
        Rc::new(Self {
            cluster,
            factory,
            node: RefCell::new(Weak::new()),
            layout,
            open_lock: tokio::sync::Mutex::new(()),
            open: RefCell::new(None),
            handed_off: Cell::new(false),
            legacy_checked: Rc::new(Cell::new(false)),
            legacy_check_in_flight: Rc::new(Cell::new(false)),
            local_claim_backoff_until: Cell::new(None),
            cached_leader: RefCell::new(None),
            leader_next_wake_ms: Cell::new(None),
            wake_notify: Rc::new(Notify::new()),
            wake_semaphore: Arc::new(Semaphore::new(WAKE_CONCURRENCY)),
            in_flight_wakes: Rc::new(RefCell::new(HashMap::new())),
            in_flight_per_peer: Rc::new(RefCell::new(HashMap::new())),
            wake_retry_ms,
            no_forward: RefCell::new(HashMap::new()),
        })
    }

    pub(crate) fn attach_node(&self, node: Weak<ClusterNode>) {
        *self.node.borrow_mut() = node;
    }

    /// Marks `(namespace_hash, actor)` as ineligible for 1-hop wake forwarding
    /// for `wake_retry_ms` (called when a 1-hop forwarded wake arrives here).
    pub(crate) fn mark_no_forward(&self, namespace_hash: &str, actor: &str) {
        let now = Instant::now();
        let mut map = self.no_forward.borrow_mut();
        map.retain(|_, until| *until > now);
        map.insert(
            (namespace_hash.to_owned(), actor.to_owned()),
            now + Duration::from_millis(self.wake_retry_ms),
        );
    }

    /// Returns `true` and marks `(namespace_hash, actor)` if a 1-hop wake forward
    /// is allowed; returns `false` if this alarm arrived as a forwarded wake or
    /// was already forwarded within `wake_retry_ms`.
    fn try_mark_forward(&self, namespace_hash: &str, actor: &str) -> bool {
        let now = Instant::now();
        let mut map = self.no_forward.borrow_mut();
        map.retain(|_, until| *until > now);
        let key = (namespace_hash.to_owned(), actor.to_owned());
        if map.contains_key(&key) {
            return false;
        }
        map.insert(key, now + Duration::from_millis(self.wake_retry_ms));
        true
    }

    /// Indexes a user DO's alarm (`at_ms: Some(_)`) or clears it (`None`) at
    /// leadership `epoch` and sequence `seq`. Retries across System DO failover
    /// up to `2 * lease_ms`.
    pub(crate) async fn arm(
        self: &Rc<Self>,
        namespace_hash: &str,
        actor: &str,
        epoch: u64,
        seq: u64,
        name: Option<&[u8]>,
        at_ms: Option<u64>,
    ) -> Result<()> {
        let mutation = AlarmMutation::Set {
            namespace: namespace_hash.to_owned(),
            actor: actor.to_owned(),
            due_ms: at_ms,
            name_b64: encode_alarm_name(name),
            epoch,
            seq,
            owner_node: at_ms.map(|_| self.cluster.node().to_owned()),
        };
        self.mutate(mutation).await
    }

    /// Reconciles an alarm observed when opening a user DO at `epoch`.
    pub(crate) async fn opened(
        self: &Rc<Self>,
        namespace_hash: &str,
        actor: &str,
        epoch: u64,
        name: Option<&[u8]>,
        at_ms: u64,
    ) -> Result<()> {
        let mutation = AlarmMutation::Opened {
            namespace: namespace_hash.to_owned(),
            actor: actor.to_owned(),
            due_ms: at_ms,
            name_b64: encode_alarm_name(name),
            epoch,
            owner_node: Some(self.cluster.node().to_owned()),
        };
        self.mutate(mutation).await
    }

    /// Sends `mutation` to whichever node leads the System DO (locally if led
    /// here, or over HTTP to the remote leader), retrying across leader changes
    /// and host crashes up to `2 * lease_ms + 2s` end-to-end.
    pub(crate) async fn mutate(self: &Rc<Self>, mutation: AlarmMutation) -> Result<()> {
        let lease_ms = self.cluster.timing().lease_ms;
        // Bound the caller's entire wait (including local fast-path commits and
        // in-flight route/restore/HTTP calls) to 2x lease_ms + 2s so an abrupt
        // SIGKILL of the System DO host has time to fail over without blocking
        // user requests indefinitely.
        let deadline = Instant::now() + Duration::from_millis(lease_ms.saturating_mul(2) + 2_000);

        // Fast path: already open and leading here.
        let local_epoch = (!self.handed_off.get())
            .then(|| self.open.borrow().as_ref().map(|o| o.epoch))
            .flatten();
        if let Some(epoch) = local_epoch {
            match tokio::time::timeout_at(deadline, self.apply_local_and_commit(epoch, &mutation))
                .await
            {
                Ok(Ok(())) => return Ok(()),
                Ok(Err(LocalApplyError::Superseded)) => {
                    // Fall through to routing/retry loop below.
                }
                Ok(Err(LocalApplyError::Fatal(e))) => return Err(e),
                Ok(Err(LocalApplyError::Transient(e))) => {
                    tracing::warn!("system alarm local commit failed, retrying: {e}");
                }
                Err(_) => {
                    return Err(kj::failed!(
                        "indexing alarm in System DO timed out during local commit"
                    ));
                }
            }
        }

        let mut backoff_ms = MUTATE_RETRY_BASE_MS;

        loop {
            let now = cluster::now_ms();
            let attempt = tokio::time::timeout_at(deadline, self.mutate_once(now, &mutation)).await;

            let last_err = match attempt {
                Ok(MutateAttempt::Done(res)) => return res,
                Ok(MutateAttempt::Retry { reset_backoff, err }) => {
                    if reset_backoff {
                        backoff_ms = MUTATE_RETRY_BASE_MS;
                    }
                    err
                }
                Err(_) => {
                    return Err(kj::failed!("indexing alarm in System DO timed out"));
                }
            };

            let now_inst = Instant::now();
            if now_inst >= deadline {
                return Err(kj::failed!(
                    "indexing alarm in System DO timed out: {last_err}"
                ));
            }
            let wait = Duration::from_millis(backoff_ms).min(deadline - now_inst);
            tokio::time::sleep(wait).await;
            backoff_ms = (backoff_ms * 2).min(MUTATE_RETRY_MAX_MS);
        }
    }

    async fn mutate_once(self: &Rc<Self>, now: u64, mutation: &AlarmMutation) -> MutateAttempt {
        match self.acquire_and_open(now).await {
            Ok(Route::Led(epoch)) => {
                if self.handed_off.get() {
                    MutateAttempt::Retry {
                        reset_backoff: false,
                        err: "this node already handed off the System DO".into(),
                    }
                } else {
                    match self.apply_local_and_commit(epoch, mutation).await {
                        Ok(()) => MutateAttempt::Done(Ok(())),
                        Err(LocalApplyError::Superseded) => MutateAttempt::Retry {
                            reset_backoff: true,
                            err: "System DO leadership moved".into(),
                        },
                        Err(LocalApplyError::Fatal(e)) => MutateAttempt::Done(Err(e)),
                        Err(LocalApplyError::Transient(e)) => MutateAttempt::Retry {
                            reset_backoff: false,
                            err: e,
                        },
                    }
                }
            }
            Ok(Route::Remote {
                node,
                address,
                stale,
            }) => {
                *self.cached_leader.borrow_mut() = Some((node.clone(), address.clone()));
                if stale {
                    let _ = self
                        .cluster
                        .refresh_route(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, now)
                        .await;
                }
                match self
                    .send_peer_json(&node, &address, MUTATE_URL, mutation)
                    .await
                {
                    Ok(PeerAlarmStatus::Ok) => MutateAttempt::Done(Ok(())),
                    Ok(PeerAlarmStatus::Moved) => {
                        self.forget_remote_leader(&node);
                        MutateAttempt::Retry {
                            reset_backoff: true,
                            err: format!("System DO leader {node} moved"),
                        }
                    }
                    Ok(PeerAlarmStatus::BadRequest(msg)) => MutateAttempt::Done(Err(kj::failed!(
                        "system alarm mutation rejected: {msg}"
                    ))),
                    Ok(PeerAlarmStatus::NotFound) => {
                        self.forget_remote_leader(&node);
                        MutateAttempt::Retry {
                            reset_backoff: false,
                            err: format!("System DO peer {node} answered 404"),
                        }
                    }
                    Ok(PeerAlarmStatus::ServerError(msg)) => {
                        self.forget_remote_leader(&node);
                        MutateAttempt::Retry {
                            reset_backoff: false,
                            err: format!("System DO leader {node}: {msg}"),
                        }
                    }
                    Err(e) => {
                        self.forget_remote_leader(&node);
                        MutateAttempt::Retry {
                            reset_backoff: is_moved(&e),
                            err: format!(
                                "System DO leader {node} unreachable: {}",
                                e.description()
                            ),
                        }
                    }
                }
            }
            Ok(Route::Releasing(_)) => MutateAttempt::Retry {
                reset_backoff: false,
                err: "System DO is handing off on this draining node".into(),
            },
            Err(e) => MutateAttempt::Retry {
                reset_backoff: false,
                err: e.description().to_owned(),
            },
        }
    }

    /// Handles an incoming System DO alarm `mutate` RPC from a peer.
    pub(crate) async fn handle_remote_mutate(
        self: &Rc<Self>,
        mutation: AlarmMutation,
    ) -> MutateOutcome {
        if self.handed_off.get() {
            return MutateOutcome::Moved;
        }
        // Fast path: already open here.
        let open_epoch = self.open.borrow().as_ref().map(|o| o.epoch);
        let epoch = if let Some(epoch) = open_epoch {
            epoch
        } else {
            if self.cluster.is_draining() {
                return MutateOutcome::Moved;
            }
            let now = cluster::now_ms();
            match self.acquire_and_open(now).await {
                Ok(Route::Led(epoch)) => epoch,
                Ok(Route::Remote { .. } | Route::Releasing(_)) => return MutateOutcome::Moved,
                Err(e) => return MutateOutcome::Error(e.description().to_owned()),
            }
        };

        match self.apply_local_and_commit(epoch, &mutation).await {
            Ok(()) => MutateOutcome::Ok,
            Err(LocalApplyError::Superseded) => MutateOutcome::Moved,
            Err(LocalApplyError::Fatal(e)) => MutateOutcome::BadRequest(e.description().to_owned()),
            Err(LocalApplyError::Transient(e)) => MutateOutcome::Error(e),
        }
    }

    fn can_claim_locally(&self) -> bool {
        !self.handed_off.get()
            && !self.cluster.is_draining()
            && self
                .local_claim_backoff_until
                .get()
                .is_none_or(|until| Instant::now() >= until)
    }

    /// Serializes claiming leadership and restoring/opening the local
    /// `OpenSystemDb` under `open_lock` on a detached task, so concurrent
    /// callers cannot race epochs or tear down a newer takeover, and cancelling
    /// a caller's wait cannot abort `acquire_or_route` or `restore_actor`.
    async fn acquire_and_open(self: &Rc<Self>, now: u64) -> Result<Route> {
        if self.handed_off.get() {
            // After handoff, never claim locally, but route any lingering local
            // actor mutations to the surviving System DO leader once one claims it.
            if let Some(info) = self
                .cluster
                .inspect_leader(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, now)
                .await
                .map_err(|e| kj::failed!("inspecting System DO leader: {e}"))?
                && !info.draining
                && info.node != self.cluster.node()
            {
                return Ok(Route::Remote {
                    node: info.node,
                    address: info.address,
                    stale: false,
                });
            }
            return Ok(Route::Releasing(0));
        }
        if let Some(epoch) = self.open.borrow().as_ref().map(|o| o.epoch)
            && self
                .cluster
                .holds_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR)
        {
            return Ok(Route::Led(epoch));
        }
        let (tx, rx) = tokio::sync::oneshot::channel();
        let this = Rc::clone(self);
        self.factory.spawn_detached(async move {
            let guard = this.open_lock.lock().await;
            if tx.is_closed() {
                return;
            }
            let res = this.acquire_and_open_locked(now).await;
            drop(guard);
            let _ = tx.send(res);
        });
        rx.await
            .map_err(|_| kj::failed!("System DO open task cancelled"))?
    }

    async fn acquire_and_open_locked(&self, now: u64) -> Result<Route> {
        if self.handed_off.get() {
            return Ok(Route::Releasing(0));
        }
        if let Some(epoch) = self.open.borrow().as_ref().map(|o| o.epoch)
            && self
                .cluster
                .holds_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR)
        {
            return Ok(Route::Led(epoch));
        }

        // Verify local storage before claiming leadership so a node with an
        // unusable disk/temp directory never claims `leader.json` and wedges
        // healthy peers.
        let local_storage_err = if self.can_claim_locally() {
            self.layout.ensure_dir().err()
        } else {
            None
        };
        if let Some(e) = local_storage_err {
            tracing::warn!("System DO local storage unavailable, refusing to claim: {e}");
            self.local_claim_backoff_until
                .set(Some(Instant::now() + LOCAL_CLAIM_BACKOFF));
        }
        if !self.can_claim_locally() {
            return match self
                .cluster
                .inspect_leader(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, now)
                .await
            {
                Ok(Some(info)) if info.node != self.cluster.node() => Ok(Route::Remote {
                    node: info.node,
                    address: info.address,
                    stale: false,
                }),
                Ok(_) => Err(kj::failed!(
                    "System DO local open backed off; waiting for a healthy peer to lead"
                )),
                Err(e) => Err(kj::failed!("inspecting System DO leader: {e}")),
            };
        }

        match self
            .cluster
            .acquire_or_route(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, now)
            .await
        {
            Ok(Route::Led(epoch)) => {
                self.open_claimed_epoch(epoch).await?;
                Ok(Route::Led(epoch))
            }
            Ok(other) => Ok(other),
            Err(e) => Err(kj::failed!("{e}")),
        }
    }

    async fn open_claimed_epoch(&self, epoch: u64) -> Result<()> {
        if self.handed_off.get() {
            self.release_failed_claim(epoch).await;
            return Err(kj::failed!("System DO already handed off"));
        }
        if self
            .open
            .borrow()
            .as_ref()
            .is_some_and(|open| open.epoch == epoch)
            && self
                .cluster
                .holds_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR)
        {
            return Ok(());
        }
        // Close any older SQLite handle before `restore_actor` clears local files.
        self.open.borrow_mut().take();
        if let Err(e) = self
            .cluster
            .restore_actor(
                SYSTEM_ALARMS_NAMESPACE,
                SYSTEM_ALARMS_ACTOR,
                epoch,
                &self.layout,
            )
            .await
        {
            self.release_failed_claim(epoch).await;
            return Err(kj::failed!("restoring System DO at epoch {epoch}: {e}"));
        }
        if self.handed_off.get() {
            self.release_failed_claim(epoch).await;
            return Err(kj::failed!("System DO handed off during restore"));
        }
        if let Err(e) = self.layout.ensure_dir() {
            self.release_failed_claim(epoch).await;
            return Err(kj::failed!("creating System DO directory: {e}"));
        }
        let Some(dir_str) = self.layout.dir.to_str() else {
            self.release_failed_claim(epoch).await;
            return Err(kj::failed!("System DO directory path is not UTF-8"));
        };
        let observer = SystemWalObserver {
            cluster: Rc::clone(&self.cluster),
        };
        let vfs = match Vfs::on_disk_observed(dir_str, VfsOptions::new().without_sync(), observer) {
            Ok(vfs) => vfs,
            Err(e) => {
                self.release_failed_claim(epoch).await;
                return Err(e);
            }
        };
        let db = match SystemAlarmsDb::open(&vfs) {
            Ok(db) => db,
            Err(e) => {
                self.release_failed_claim(epoch).await;
                return Err(e);
            }
        };
        *self.open.borrow_mut() = Some(OpenSystemDb { epoch, db });
        *self.cached_leader.borrow_mut() = None;
        self.leader_next_wake_ms.set(None);
        self.local_claim_backoff_until.set(None);
        self.wake_notify.notify_one();
        tracing::info!("cluster: System DO alarm index open at epoch {epoch}");
        self.maybe_check_legacy_alarms();
        Ok(())
    }

    async fn release_failed_claim(&self, epoch: u64) {
        self.cluster
            .discard_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
        self.local_claim_backoff_until
            .set(Some(Instant::now() + LOCAL_CLAIM_BACKOFF));
        let release =
            self.cluster
                .release_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, epoch);
        match tokio::time::timeout(Duration::from_secs(2), release).await {
            Ok(Ok(true)) => {}
            _ => {
                self.cluster
                    .abandon_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            }
        }
    }

    fn maybe_check_legacy_alarms(&self) {
        if self.legacy_checked.get() || self.legacy_check_in_flight.replace(true) {
            return;
        }
        let cluster = Rc::clone(&self.cluster);
        let checked = Rc::clone(&self.legacy_checked);
        let in_flight = Rc::clone(&self.legacy_check_in_flight);
        self.factory.spawn_detached(async move {
            match cluster.has_legacy_alarms().await {
                Ok(true) => {
                    checked.set(true);
                    tracing::warn!(
                        "cluster: found legacy per-node alarm files under alarms/; this version \
                         indexes alarms in system/alarms/ and does not read alarms/. Open idle \
                         Durable Objects with pre-upgrade alarms once after upgrading so their \
                         alarms are re-indexed in system/alarms/ (or start a fresh empty cluster \
                         on a new prefix if existing data is not needed)."
                    );
                }
                Ok(false) => {
                    checked.set(true);
                }
                Err(e) => {
                    tracing::warn!(
                        "cluster: checking for legacy alarms/ files failed \
                         (will retry on next takeover): {e}"
                    );
                }
            }
            in_flight.set(false);
        });
    }

    async fn apply_local_and_commit(
        &self,
        expected_epoch: u64,
        mutation: &AlarmMutation,
    ) -> std::result::Result<(), LocalApplyError> {
        let apply_result = {
            let open = self.open.borrow();
            let Some(open) = open.as_ref().filter(|o| o.epoch == expected_epoch) else {
                return Err(LocalApplyError::Superseded);
            };
            match open.db.apply_mutation(mutation) {
                Ok(changed) => {
                    let needs_sync = changed
                        || self
                            .cluster
                            .has_pending_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
                    Ok((changed, needs_sync))
                }
                Err(e) => Err(e),
            }
        };
        let (changed, needs_sync) = match apply_result {
            Ok(pair) => pair,
            Err(ApplyError::BadRequest(msg)) => {
                return Err(LocalApplyError::Fatal(kj::failed!("{msg}")));
            }
            Err(ApplyError::Storage(e)) => {
                self.discard_if_epoch(expected_epoch);
                return Err(LocalApplyError::Transient(e.description().to_owned()));
            }
        };
        if needs_sync
            && let Err(e) = self
                .cluster
                .sync_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR)
                .await
        {
            return match e {
                cluster::Error::Replica(_) | cluster::Error::NotHere(_) => {
                    self.discard_if_epoch(expected_epoch);
                    Err(LocalApplyError::Superseded)
                }
                other => Err(LocalApplyError::Transient(other.to_string())),
            };
        }
        if changed {
            let new_due = match mutation {
                AlarmMutation::Set { due_ms, .. } => *due_ms,
                AlarmMutation::Opened { due_ms, .. } => Some(*due_ms),
            };
            if let Some(due) = new_due
                && self
                    .leader_next_wake_ms
                    .get()
                    .is_none_or(|scheduled| due < scheduled)
            {
                self.leader_next_wake_ms.set(Some(due));
                self.wake_notify.notify_one();
            }
        }
        Ok(())
    }

    fn discard_if_epoch(&self, epoch: u64) {
        let mut open = self.open.borrow_mut();
        if open.as_ref().is_some_and(|o| o.epoch == epoch) {
            open.take();
            self.leader_next_wake_ms.set(None);
            self.cluster
                .discard_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            self.wake_notify.notify_one();
        }
    }

    fn forget_remote_leader(&self, node: &str) {
        self.cluster
            .forget_route(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, node);
        let mut cached = self.cached_leader.borrow_mut();
        if cached.as_ref().is_some_and(|(n, _)| n == node) {
            *cached = None;
        }
    }

    /// Gracefully hands off the System DO during `SIGTERM` drain: stops
    /// accepting new local/remote writes, uploads any pending WAL frames, and
    /// releases `system/alarms/leader.json` so a surviving node claims it
    /// immediately without waiting for the lease to expire.
    pub(crate) async fn hand_off(&self, deadline: Instant) -> bool {
        // Reject new local/remote writes immediately while waiting for any
        // in-flight open/restore holding `open_lock`.
        self.handed_off.set(true);
        let Ok(_guard) = tokio::time::timeout_at(deadline, self.open_lock.lock()).await else {
            tracing::warn!("cluster: waiting for System DO open_lock during handoff timed out");
            self.cluster
                .abandon_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            return false;
        };
        let Some(open) = self.open.borrow_mut().take() else {
            return true;
        };
        let epoch = open.epoch;
        // Close SQLite before `hand_off_actor` uploads and releases. Once
        // SQLite is closed and `handed_off` is set, nothing can write the
        // System DO here any more, so return `true` even if the bucket release
        // fails or times out (allowing cluster deregistration to proceed).
        drop(open);
        let handoff =
            self.cluster
                .hand_off_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, epoch);
        match tokio::time::timeout_at(deadline, handoff).await {
            Ok(Ok(true)) => {}
            Ok(Ok(false)) => {
                self.cluster
                    .abandon_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            }
            Ok(Err(e)) => {
                tracing::warn!("cluster: handing off System DO alarm index: {e}");
                self.cluster
                    .abandon_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            }
            Err(_) => {
                tracing::warn!("cluster: handing off System DO alarm index timed out");
                self.cluster
                    .abandon_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR);
            }
        }
        true
    }

    /// Sends a fire-and-forget 1-hop wake to `leader` when a local wake
    /// discovers another live non-draining node currently leads the user DO.
    pub(crate) async fn forward_wake(
        &self,
        namespace_hash: &str,
        actor: &str,
        name: Option<&[u8]>,
        due_ms: u64,
        leader: &str,
    ) {
        if leader == self.cluster.node() {
            return;
        }
        if !self.try_mark_forward(namespace_hash, actor) {
            return;
        }
        let now = cluster::now_ms();
        let Some(address) = self.cluster.serving_address(leader, now) else {
            return;
        };
        let wake = AlarmWake {
            namespace: namespace_hash.to_owned(),
            actor: actor.to_owned(),
            due_ms,
            name_b64: encode_alarm_name(name),
            hops: 1,
        };
        if let Err(e) = self.send_peer_json(leader, &address, WAKE_URL, &wake).await {
            tracing::debug!(
                "forwarding alarm wake for {namespace_hash}/{actor} to {leader}: {}",
                e.description()
            );
        }
    }

    /// Main cluster alarms loop:
    /// - When this node leads the System DO (including while draining user DOs
    ///   before `hand_off` runs), sleeps on a local timer until the earliest
    ///   due alarm in served namespaces (zero bucket ops while idle) and
    ///   dispatches fire-and-forget wakes to live non-draining serving nodes.
    /// - When this node does not lead the System DO (and is not draining),
    ///   checks cached leader liveness against in-memory `Registry` (zero
    ///   bucket ops while leader is healthy) and claims the System DO promptly
    ///   if it becomes unowned.
    pub(crate) async fn run_loop(node: Rc<ClusterNode>, poll_interval: Duration) {
        let Some(system) = node.system_alarms() else {
            return;
        };
        let mut membership_rx = node.cluster.subscribe_membership();
        let mut unowned_ticks: u32 = 0;

        loop {
            if system.handed_off.get() {
                tokio::time::sleep(poll_interval).await;
                continue;
            }

            // If leadership was lost out-of-band, close the local handle before checking status.
            if system.open.borrow().is_some()
                && !node
                    .cluster
                    .holds_actor(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR)
            {
                system.open.borrow_mut().take();
                system.leader_next_wake_ms.set(None);
            }

            let is_leader = system.open.borrow().is_some();
            if is_leader {
                unowned_ticks = 0;
                let sleep_for = system.leader_tick(&node, &system, poll_interval);
                wait_for_wakeup(sleep_for, &system.wake_notify, &mut membership_rx).await;
                continue;
            }

            if node.cluster.is_draining() {
                tokio::time::sleep(poll_interval).await;
                continue;
            }

            if system.follower_tick(&node, &mut unowned_ticks).await {
                continue;
            }

            wait_for_wakeup(poll_interval, &system.wake_notify, &mut membership_rx).await;
        }
    }

    /// Checks whether the remote System DO leader is still alive; inspects
    /// `leader.json` and claims ownership if unowned. Returns `true` when this
    /// node just became leader and should immediately run a leader tick.
    async fn follower_tick(
        self: &Rc<Self>,
        node: &Rc<ClusterNode>,
        unowned_ticks: &mut u32,
    ) -> bool {
        // Non-leader path: zero bucket I/O while the cached leader is still
        // live and non-draining in our in-memory peer table.
        let now = cluster::now_ms();
        let cached_alive = self
            .cached_leader
            .borrow()
            .as_ref()
            .is_some_and(|(leader, _)| node.cluster.listed_serving(leader, now));
        if cached_alive {
            *unowned_ticks = 0;
            return false;
        }

        // Cached leader is unknown, draining, or dead: inspect leader.json
        // without claiming so non-preferred nodes do not stampede.
        match node
            .cluster
            .inspect_leader(SYSTEM_ALARMS_NAMESPACE, SYSTEM_ALARMS_ACTOR, now)
            .await
        {
            Ok(Some(info)) if !info.draining && info.node != node.cluster.node() => {
                // Only cache the remote leader once it has finished opening its
                // claimed epoch (`from == epoch`). If it is still restoring and
                // fails + releases `leader.json`, the next tick re-inspects and
                // a healthy peer takes over.
                if info.opened {
                    *self.cached_leader.borrow_mut() = Some((info.node, info.address));
                } else {
                    *self.cached_leader.borrow_mut() = None;
                }
                *unowned_ticks = 0;
            }
            Ok(Some(info)) if info.node == node.cluster.node() && self.can_claim_locally() => {
                // Already recorded as leader (e.g. an unopened claim): finish opening.
                match self.acquire_and_open(now).await {
                    Ok(Route::Led(_)) => {
                        *unowned_ticks = 0;
                        return true;
                    }
                    Ok(Route::Remote { .. }) => {
                        // Do not cache here: the winner may not have finished
                        // opening yet; the next tick's `inspect_leader` checks
                        // `info.opened` before caching.
                        *self.cached_leader.borrow_mut() = None;
                        *unowned_ticks = 0;
                    }
                    Ok(Route::Releasing(_)) => {}
                    Err(e) => {
                        tracing::warn!(
                            "reopening System DO alarm index failed: {}",
                            e.description()
                        );
                    }
                }
            }
            Ok(Some(_)) => {
                // Current leader is draining or local open is backed off; wait for takeover.
                *self.cached_leader.borrow_mut() = None;
                *unowned_ticks = 0;
            }
            Ok(None) => {
                *self.cached_leader.borrow_mut() = None;
                if !self.can_claim_locally() {
                    return false;
                }
                let serving = node.cluster.serving_nodes(now);
                if !serving.is_empty() {
                    *unowned_ticks = unowned_ticks.saturating_add(1);
                }
                if should_claim_unowned(node.cluster.node(), &serving, *unowned_ticks) {
                    match self.acquire_and_open(now).await {
                        Ok(Route::Led(_)) => {
                            *unowned_ticks = 0;
                            return true;
                        }
                        Ok(Route::Remote { .. }) => {
                            // Do not cache here: the winner may not have
                            // finished opening yet; the next tick's
                            // `inspect_leader` checks `info.opened` before
                            // caching.
                            *self.cached_leader.borrow_mut() = None;
                            *unowned_ticks = 0;
                        }
                        Ok(Route::Releasing(_)) => {}
                        Err(e) => {
                            tracing::warn!(
                                "claiming/opening System DO alarm index failed: {}",
                                e.description()
                            );
                        }
                    }
                }
            }
            Err(e) => {
                tracing::warn!("inspecting System DO alarm index leader failed: {e}");
            }
        }
        false
    }

    fn is_wake_in_flight(&self, namespace: &str, actor: &str) -> bool {
        self.in_flight_wakes
            .borrow()
            .get(namespace)
            .is_some_and(|actors| actors.contains(actor))
    }

    fn start_wake_guard(
        &self,
        namespace: &str,
        actor: &str,
        target_peer: Option<&str>,
    ) -> InFlightWakeGuard {
        self.in_flight_wakes
            .borrow_mut()
            .entry(namespace.to_owned())
            .or_default()
            .insert(actor.to_owned());
        let target_peer = target_peer.map(|peer| {
            let mut peers = self.in_flight_per_peer.borrow_mut();
            *peers.entry(peer.to_owned()).or_insert(0) += 1;
            peer.to_owned()
        });
        InFlightWakeGuard {
            in_flight: Rc::clone(&self.in_flight_wakes),
            in_flight_per_peer: Rc::clone(&self.in_flight_per_peer),
            notify: Rc::clone(&self.wake_notify),
            namespace: namespace.to_owned(),
            actor: actor.to_owned(),
            target_peer,
        }
    }

    fn peer_wakes_in_flight(&self, peer: &str) -> usize {
        self.in_flight_per_peer
            .borrow()
            .get(peer)
            .copied()
            .unwrap_or(0)
    }

    /// Performs one synchronous leader tick: queries due alarms for currently
    /// served namespaces (skipping rows whose `owner_node` is still live and
    /// serving until `due_ms + lease_ms` so healthy owners fire locally without
    /// redundant leader wakes), acquires bounded wake permits before spawning
    /// fire-and-forget wake tasks, records backoff in memory, and computes how
    /// long to sleep before the next tick.
    fn leader_tick(
        &self,
        node: &Rc<ClusterNode>,
        system: &Rc<Self>,
        max_sleep: Duration,
    ) -> Duration {
        let now = cluster::now_ms();
        let grace_ms = self.cluster.timing().lease_ms;
        let served = self.cluster.served_namespaces(now);
        let mut serving_cache: HashMap<String, Vec<String>> = HashMap::new();
        let any_peer_in_flight = !self.in_flight_per_peer.borrow().is_empty();
        let mut earliest_deferred: Option<u64> = None;
        let due = {
            let open = self.open.borrow();
            let Some(open) = open.as_ref() else {
                return max_sleep;
            };
            match open.db.query_due(
                &served,
                now,
                WAKES_PER_TICK,
                |ns, actor, due_ms, owner_node| {
                    if self.is_wake_in_flight(ns, actor) {
                        return true;
                    }
                    let serving = serving_cache
                        .entry(ns.to_owned())
                        .or_insert_with(|| self.cluster.serving_nodes_for(ns, now));
                    if serving.is_empty() {
                        return true;
                    }
                    if let Some(wake_at) =
                        healthy_owner_deferred_until(serving, owner_node, due_ms, grace_ms, now)
                    {
                        earliest_deferred =
                            Some(earliest_deferred.map_or(wake_at, |e| e.min(wake_at)));
                        return true;
                    }
                    if !any_peer_in_flight {
                        return false;
                    }
                    let attempt = open.db.wake_attempts(ns, actor);
                    let Some(target) = wake_target(serving, ns, actor, owner_node, attempt) else {
                        return true;
                    };
                    target != self.cluster.node()
                        && self.peer_wakes_in_flight(target) >= MAX_IN_FLIGHT_WAKES_PER_PEER
                },
            ) {
                Ok(due) => due,
                Err(e) => {
                    tracing::warn!("querying System DO due alarms: {}", e.description());
                    return max_sleep;
                }
            }
        };

        let full_batch = due.len() >= WAKES_PER_TICK;
        let mut dispatched = 0usize;
        for alarm in due {
            let serving = serving_cache
                .entry(alarm.namespace.clone())
                .or_insert_with(|| self.cluster.serving_nodes_for(&alarm.namespace, now));
            if self.dispatch_due_alarm(node, system, alarm, serving, now) {
                dispatched += 1;
            }
        }

        if full_batch && dispatched > 0 {
            self.leader_next_wake_ms.set(Some(
                now.saturating_add(u64::try_from(BACKLOG_YIELD.as_millis()).unwrap_or(u64::MAX)),
            ));
            return BACKLOG_YIELD;
        }
        let next_wake = {
            let open = self.open.borrow();
            match open.as_ref() {
                Some(open) => match open.db.next_wake_ms(&served, now) {
                    Ok(next) => next,
                    Err(e) => {
                        tracing::warn!("querying next System DO wake: {}", e.description());
                        None
                    }
                },
                None => None,
            }
        };
        let next_wake = match (next_wake, earliest_deferred) {
            (Some(a), Some(b)) => Some(a.min(b)),
            (a, b) => a.or(b),
        };
        let sleep_for = match next_wake {
            Some(at) => Duration::from_millis(at.saturating_sub(now)).min(max_sleep),
            None => max_sleep,
        };
        self.leader_next_wake_ms.set(Some(
            now.saturating_add(u64::try_from(sleep_for.as_millis()).unwrap_or(u64::MAX)),
        ));
        sleep_for
    }

    fn dispatch_due_alarm(
        &self,
        node: &Rc<ClusterNode>,
        system: &Rc<Self>,
        alarm: DueAlarm,
        serving: &[String],
        now: u64,
    ) -> bool {
        if serving.is_empty() {
            return false;
        }
        let Some(attempt) = self
            .open
            .borrow()
            .as_ref()
            .map(|open| open.db.wake_attempts(&alarm.namespace, &alarm.actor))
        else {
            return false;
        };
        let Some(target) = wake_target(
            serving,
            &alarm.namespace,
            &alarm.actor,
            alarm.owner_node.as_deref(),
            attempt,
        ) else {
            return false;
        };
        let target = target.to_owned();
        if target == self.cluster.node() {
            let guard = self.start_wake_guard(&alarm.namespace, &alarm.actor, None);
            self.record_alarm_backoff(&alarm.namespace, &alarm.actor, now);
            let wake = make_alarm_wake(alarm);
            let wake_node = Rc::clone(node);
            node.spawn_detached(async move {
                let _guard = guard;
                if let Err(e) = wake_node.schedule_local_wake(&wake) {
                    tracing::warn!(
                        "scheduling local alarm wake for {}/{}: {}",
                        wake.namespace,
                        wake.actor,
                        e.description()
                    );
                }
            });
            return true;
        }
        if let Some(address) = self.cluster.serving_address(&target, now) {
            if self.peer_wakes_in_flight(&target) >= MAX_IN_FLIGHT_WAKES_PER_PEER {
                return false;
            }
            let Ok(permit) = Arc::clone(&self.wake_semaphore).try_acquire_owned() else {
                return false;
            };
            let guard = self.start_wake_guard(&alarm.namespace, &alarm.actor, Some(&target));
            self.record_alarm_backoff(&alarm.namespace, &alarm.actor, now);
            let wake = make_alarm_wake(alarm);
            spawn_remote_wake(node, system, target, address, wake, permit, guard);
            return true;
        }
        false
    }

    fn record_alarm_backoff(&self, namespace: &str, actor: &str, now_ms: u64) {
        if let Some(open) = self.open.borrow().as_ref() {
            open.db
                .record_wake_attempt(namespace, actor, now_ms, self.wake_retry_ms);
        }
    }

    /// Sends a JSON `POST` to `url` (`MUTATE_URL` or `WAKE_URL`) on `peer_node`
    /// over the existing authenticated peer CONNECT session.
    async fn send_peer_json<T: serde::Serialize>(
        &self,
        peer_node: &str,
        address: &str,
        url: &str,
        payload: &T,
    ) -> Result<PeerAlarmStatus> {
        let cluster_node = self
            .node
            .borrow()
            .upgrade()
            .ok_or_else(|| kj::disconnected!("cluster node is gone"))?;
        let body = serde_json::to_vec(payload).map_err(|e| kj::failed!("{e}"))?;
        let deadline = Instant::now() + PEER_RPC_TIMEOUT;
        let channel = tokio::time::timeout_at(
            deadline,
            cluster_node.peer_alarm_service(peer_node, address),
        )
        .await
        .map_err(|_| kj::disconnected!("peer alarm RPC connect timed out"))??;
        let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
        let interface = channel.start_request(metadata)?;
        let mut headers = Headers::new(header_table(&self.factory));
        headers.set(HeaderId::CONTENT_TYPE, "application/json");
        let length = u64::try_from(body.len()).unwrap_or(u64::MAX);
        let mut call = ffi::http_call(
            interface,
            Method::POST.into(),
            url,
            headers.as_ref().as_ffi(),
            length,
        )?;
        tokio::time::timeout_at(deadline, async {
            AsyncOutputStream::from(ffi::http_call_body(call.as_mut()))
                .write(&body)
                .await?;
            let mut answer = ffi::http_call_response(call, "").await?;
            let mut text = Vec::new();
            let mut chunk = [0u8; 4096];
            loop {
                let read = answer.body.as_mut().try_read(&mut chunk, 1).await?;
                if read == 0 {
                    break;
                }
                if text.len() < 4096 {
                    let take = (4096 - text.len()).min(read);
                    text.extend_from_slice(&chunk[..take]);
                }
            }
            let msg = String::from_utf8_lossy(&text).into_owned();
            Ok(match answer.status {
                200..=299 => PeerAlarmStatus::Ok,
                409 | 503 => PeerAlarmStatus::Moved,
                400 | 403 | 413 => PeerAlarmStatus::BadRequest(msg),
                404 => PeerAlarmStatus::NotFound,
                code => PeerAlarmStatus::ServerError(format!("{code} {msg}")),
            })
        })
        .await
        .map_err(|_| kj::disconnected!("peer alarm RPC timed out"))?
    }
}

/// Returns `Some(wake_at)` when `owner_node` is still live and serving the
/// namespace and `due_ms + grace_ms` has not yet elapsed (`wake_at > now_ms`),
/// letting the owner's own local scheduler fire the alarm without a redundant
/// System DO wake.
fn healthy_owner_deferred_until(
    serving: &[String],
    owner_node: Option<&str>,
    due_ms: u64,
    grace_ms: u64,
    now_ms: u64,
) -> Option<u64> {
    let owner = owner_node?;
    if !serving.iter().any(|n| n == owner) {
        return None;
    }
    let wake_at = due_ms.saturating_add(grace_ms);
    (wake_at > now_ms).then_some(wake_at)
}

fn make_alarm_wake(alarm: DueAlarm) -> AlarmWake {
    AlarmWake {
        namespace: alarm.namespace,
        actor: alarm.actor,
        due_ms: alarm.due_ms,
        name_b64: encode_alarm_name(alarm.name.as_deref()),
        hops: 0,
    }
}

fn spawn_remote_wake(
    node: &Rc<ClusterNode>,
    system: &Rc<SystemAlarms>,
    target: String,
    address: String,
    wake: AlarmWake,
    permit: tokio::sync::OwnedSemaphorePermit,
    guard: InFlightWakeGuard,
) {
    let system = Rc::clone(system);
    node.spawn_detached(async move {
        let _permit = permit;
        let _guard = guard;
        match system
            .send_peer_json(&target, &address, WAKE_URL, &wake)
            .await
        {
            Ok(PeerAlarmStatus::Ok) => {}
            Ok(PeerAlarmStatus::Moved | PeerAlarmStatus::NotFound) => {
                tracing::debug!(
                    "wake target {target} declined {}/{}",
                    wake.namespace,
                    wake.actor
                );
            }
            Ok(PeerAlarmStatus::BadRequest(msg) | PeerAlarmStatus::ServerError(msg)) => {
                tracing::warn!(
                    "wake target {target} error for {}/{}: {msg}",
                    wake.namespace,
                    wake.actor
                );
            }
            Err(e) => {
                tracing::debug!(
                    "sending alarm wake for {}/{} to {target}: {}",
                    wake.namespace,
                    wake.actor,
                    e.description()
                );
            }
        }
    });
}

enum MutateAttempt {
    Done(Result<()>),
    Retry { reset_backoff: bool, err: String },
}

enum LocalApplyError {
    Superseded,
    Fatal(crate::Error),
    Transient(String),
}

async fn wait_for_wakeup(
    sleep_for: Duration,
    notify: &Notify,
    membership_rx: &mut tokio::sync::watch::Receiver<u64>,
) {
    let mut timer = std::pin::pin!(tokio::time::sleep(sleep_for).fuse());
    let mut notified = std::pin::pin!(notify.notified().fuse());
    let mut membership = std::pin::pin!(membership_rx.changed().fuse());
    futures::select! {
        () = timer => {}
        () = notified => {}
        _ = membership => {}
    }
}

#[cfg(test)]
#[path = "alarm_system-test.rs"]
mod tests;
