// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::MutexGuard;
use std::time::Duration;

use cluster_logic::lease::Timing;
use serde::Deserialize;
use serde::Serialize;
use tokio::sync::watch;

use crate::Bucket;
use crate::Error;
use crate::Guard;
use crate::Result;
use crate::Version;

/// Which Durable Object namespaces are currently advertised by at least one live
/// non-draining cluster node.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ServedNamespaces {
    /// At least one live non-draining legacy node omits `namespaces` and may
    /// serve any namespace.
    All,
    /// Exact sorted, deduplicated set of `namespace_hash` values advertised
    /// across all live non-draining nodes.
    Only(Vec<String>),
}

/// One instance's record in `nodes/<node>.json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct NodeRecord {
    /// The instance's identity: 16 random bytes, hex, new each start.
    pub node: String,
    /// Where peers reach it, `host:port`.
    pub address: String,
    /// The instance is live until this time and must renew before it.
    pub expires_ms: u64,
    /// The process that wrote it.
    #[serde(default)]
    pub instance: u64,
    /// The instance is stopping: it hands its objects off, and peers
    /// choose it for none.
    #[serde(default)]
    pub draining: bool,
    /// Counts this process's writes of the record, so that no two have
    /// one body: S3's version of an object (its `ETag`) is a hash of the
    /// body, and a version that came back would let a late write of ours
    /// replace a record it was not sent for. Older processes write none.
    #[serde(default)]
    pub write: u64,
    /// Sorted, deduplicated `namespace_hash` values of the clustered Durable
    /// Object and Workflow namespaces configured on this instance. Absent
    /// (`None`) on older processes that do not advertise namespaces; `Some([])`
    /// means no clustered namespaces are configured (or namespaces have not yet
    /// been published during startup).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub namespaces: Option<Vec<String>>,
}

/// Peer listing and cluster membership state shared between the coordinator thread and worker
/// shard threads in `--multithreaded` mode. Locks are only held briefly around in-memory reads and
/// updates, never across `.await`.
#[derive(Default)]
struct PeerTable {
    /// Live peers' records, as of the last listing.
    listed: BTreeMap<String, NodeRecord>,
    /// When the latest listing that succeeded started, and the nodes it
    /// found live, sorted: unlike `listed`, nothing else changes it.
    listing: Option<(u64, Vec<String>)>,
    /// Monotonic sequence assigned when each listing starts, and the
    /// highest started sequence for which the bucket answered (including
    /// `Error::Codec` on a corrupt record) or failed to answer (any other
    /// error, such as `Error::Refused` 500/503, `Error::Http`, or a
    /// timeout). Ordering by start sequence keeps overlapping listings and
    /// normal in-flight listings from spuriously marking the bucket stalled.
    list_seq: u64,
    list_ok_seq: u64,
    list_err_seq: u64,
    /// This instance left the cluster: it renews its record no more.
    left: bool,
    /// This instance drains, which its record says from its next renewal.
    draining: bool,
    /// Sorted, deduplicated `namespace_hash` values this instance advertises
    /// in its own record, or `None` when namespaces are not advertised.
    namespaces: Option<Vec<String>>,
}

/// Shareable handle to a [`Registry`]'s peer table so multiple threads in one process share the
/// coordinator's `nodes/` listings, `draining` state, and `left` flag without duplicating bucket
/// list loops.
#[derive(Clone)]
pub struct SharedPeers {
    table: Arc<Mutex<PeerTable>>,
    membership: watch::Sender<u64>,
}

impl Default for SharedPeers {
    fn default() -> Self {
        Self {
            table: Arc::new(Mutex::new(PeerTable::default())),
            membership: watch::channel(0).0,
        }
    }
}

impl SharedPeers {
    fn lock(&self) -> MutexGuard<'_, PeerTable> {
        self.table
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn notify_membership(&self) {
        self.membership.send_modify(|v| *v = v.wrapping_add(1));
    }
}

/// This instance's membership: it publishes its own record and reads its
/// peers'. A peer whose lease expired is dead; nothing else is.
pub struct Registry {
    bucket: Bucket,
    node: String,
    address: String,
    ttl_ms: u64,
    /// The version of our own record we last wrote, so a renewal replaces
    /// exactly that and notices anyone else's write.
    own: RefCell<Option<Version>>,
    /// Random per process: a renewal whose answer was lost may still have
    /// landed, and this tells that write from another writer's.
    instance: u64,
    shared: SharedPeers,
    /// The last `NodeRecord::write`.
    writes: Cell<u64>,
    /// How long a renewal waits to write again when its guard failed on a
    /// version that is still current.
    contended_pause: Duration,
}

fn node_key(node: &str) -> String {
    format!("nodes/{node}.json")
}

/// Outcome of reading a single node record from the bucket without mutating the shared peer table.
enum FetchedNode {
    Absent,
    Expired(NodeRecord),
    Live(NodeRecord),
}

/// Whether `candidate` is at least as recent as `existing` for the same node.
///
/// Every write by a process increments `NodeRecord::write` (including `start_draining` and
/// `deregister`, which resets `expires_ms` to 0), so comparing `write` when both records come from
/// the same `instance` preserves ordering across renewals, draining transitions, and deregistration.
fn supersedes(candidate: &NodeRecord, existing: &NodeRecord) -> bool {
    if candidate.instance == existing.instance && candidate.write > 0 && existing.write > 0 {
        return candidate.write >= existing.write;
    }
    (candidate.expires_ms, candidate.draining) >= (existing.expires_ms, existing.draining)
}

impl Registry {
    pub fn new(bucket: Bucket, node: &str, address: &str, ttl_ms: u64) -> Self {
        let shared = SharedPeers::default();
        shared.lock().namespaces = Some(Vec::new());
        Self::from_shared(bucket, node, address, ttl_ms, shared)
    }

    pub(crate) fn from_shared(
        bucket: Bucket,
        node: &str,
        address: &str,
        ttl_ms: u64,
        shared: SharedPeers,
    ) -> Self {
        Self {
            bucket,
            node: node.to_owned(),
            address: address.to_owned(),
            ttl_ms,
            own: RefCell::new(None),
            instance: std::hash::BuildHasher::hash_one(
                &std::collections::hash_map::RandomState::new(),
                std::time::SystemTime::now(),
            ),
            shared,
            writes: Cell::new(0),
            contended_pause: Duration::from_millis(Timing::DEFAULT.contended_pause_ms),
        }
    }

    pub(crate) fn shared(&self) -> SharedPeers {
        self.shared.clone()
    }

    /// With `Timing::contended_pause_ms` for a lease whose times are not
    /// the default.
    #[must_use]
    pub const fn contended_pause(mut self, pause: Duration) -> Self {
        self.contended_pause = pause;
        self
    }

    /// With the `namespace_hash` values this instance advertises in its own
    /// record (`set_namespaces`).
    #[cfg(test)]
    #[must_use]
    pub fn with_namespaces(self, namespaces: Vec<String>) -> Self {
        self.set_namespaces(namespaces);
        self
    }

    /// Omits `namespaces` (`None`) in this instance's record to simulate a
    /// legacy node in tests.
    #[cfg(test)]
    #[must_use]
    pub fn without_namespaces(self) -> Self {
        self.shared.lock().namespaces = None;
        self
    }

    /// Sets the `namespace_hash` values this instance advertises in its record
    /// from its next renewal, sorted and deduplicated. Returns whether the
    /// advertised set changed.
    pub fn set_namespaces(&self, mut namespaces: Vec<String>) -> bool {
        namespaces.sort();
        namespaces.dedup();
        let next = Some(namespaces);
        let mut table = self.shared.lock();
        if table.namespaces == next {
            return false;
        }
        table.namespaces = next;
        true
    }

    /// The `namespace_hash` values this instance advertises in its own record.
    pub fn namespaces(&self) -> Option<Vec<String>> {
        self.shared.lock().namespaces.clone()
    }

    /// How long a write waits to go again when its guard failed on a
    /// version that is still current (`Timing::contended_pause_ms`).
    pub const fn pause_when_contended(&self) -> Duration {
        self.contended_pause
    }

    /// The next `NodeRecord::write`.
    fn next_write(&self) -> u64 {
        self.writes.set(self.writes.get() + 1);
        self.writes.get()
    }

    pub fn node(&self) -> &str {
        &self.node
    }

    /// Where this instance listens.
    pub fn advertise(&self) -> &str {
        &self.address
    }

    /// Where peer `node` listens, as of the last listing.
    pub fn address(&self, node: &str) -> Option<String> {
        self.shared
            .lock()
            .listed
            .get(node)
            .map(|r| r.address.clone())
    }

    /// Publish or renew this instance's record; answers the new expiry. The
    /// first write requires the key to be absent (the node id is fresh per
    /// process), and every later one requires our last version, so a record
    /// someone else wrote fences this process instead of being overwritten.
    pub async fn renew(&self, now_ms: u64) -> Result<u64> {
        let expires_ms = now_ms + self.ttl_ms;
        let key = node_key(&self.node);
        let mut guard = self
            .own
            .borrow()
            .clone()
            .map_or(Guard::Absent, Guard::Match);
        loop {
            // A renewal that lands after `deregister` would bring this
            // instance back to life.
            if self.left() {
                return Err(Error::NotHere(format!("{} left the cluster", self.node)));
            }
            // Built for each attempt, so that a renewal that races
            // `start_draining` or `set_namespaces` retries with the latest state.
            let body = serde_json::to_vec(&NodeRecord {
                node: self.node.clone(),
                address: self.address.clone(),
                expires_ms,
                instance: self.instance,
                draining: self.is_draining(),
                write: self.next_write(),
                namespaces: self.namespaces(),
            })?;
            let sent = match &guard {
                Guard::Match(version) => Some(version.clone()),
                Guard::Absent => None,
            };
            match self.bucket.put_if(&key, body, guard).await {
                Ok(Some(version)) => {
                    self.own.replace(Some(version));
                    return Ok(expires_ms);
                }
                Ok(None) | Err(Error::OutcomeUnknown(_)) => {}
                Err(error) => return Err(error),
            }
            // Not the version we know, or a refusal of this renewal's own
            // write, whose first answer was lost. If this process wrote it,
            // earlier renewals landed and only their answers were lost
            // (timed-out rounds on the fleet, or a request sent again after
            // it stalled that landed first), and one may land between our
            // read and write: retry. Anything else is another writer. The
            // record tells this process's writes from others', not one of
            // them from another, and need not: only a write that answers its
            // version renews the lease. Each of our writes names the version
            // it replaces, and no two of our writes have one body
            // (`NodeRecord::write`), so no version of ours comes back once
            // replaced: a late write lands only while the version it names
            // is current, and is refused after.
            let Some((current, version)) = self.bucket.get(&key).await? else {
                return Err(Error::Fenced(self.node.clone()));
            };
            let current: NodeRecord = serde_json::from_slice(&current)?;
            if current.instance != self.instance {
                return Err(Error::Fenced(self.node.clone()));
            }
            // Refused, but the version it named is still there: a write of
            // ours to it is in progress, which the bucket answered with a
            // conflict (R2's 409), and the read does not show yet. Writing
            // again at once would race it again.
            if sent.as_ref() == Some(&version) {
                tokio::time::sleep(self.contended_pause).await;
            }
            guard = Guard::Match(version);
        }
    }

    /// Expire this instance's record on a clean shutdown, so peers stop
    /// routing to it before its lease would have run out. A renewal of ours
    /// that lands first is expired too; no renewal starts after this.
    pub async fn deregister(&self) -> Result<()> {
        self.leave();
        let Some(mut version) = self.own.take() else {
            return Ok(());
        };
        let key = node_key(&self.node);
        for _ in 0..DEREGISTER_ATTEMPTS {
            let record = NodeRecord {
                node: self.node.clone(),
                address: self.address.clone(),
                expires_ms: 0,
                instance: self.instance,
                draining: true,
                write: self.next_write(),
                namespaces: self.namespaces(),
            };
            let body = serde_json::to_vec(&record)?;
            let guard = Guard::Match(version);
            match self.bucket.put_if(&key, body, guard).await {
                Ok(Some(_)) => return Ok(()),
                Ok(None) | Err(Error::OutcomeUnknown(_)) => {}
                Err(error) => return Err(error),
            }
            let Some((current, current_version)) = self.bucket.get(&key).await? else {
                return Ok(());
            };
            let current: NodeRecord = serde_json::from_slice(&current)?;
            if current.instance != self.instance {
                return Err(Error::Fenced(self.node.clone()));
            }
            version = current_version;
        }
        Err(Error::Contended(key))
    }

    /// Marks this instance's record as draining from its next renewal.
    pub fn start_draining(&self) {
        self.shared.lock().draining = true;
    }

    /// Whether `start_draining` has been called on this registry (or any registry sharing its peer
    /// table).
    pub fn is_draining(&self) -> bool {
        self.shared.lock().draining
    }

    /// Marks this instance as having left the cluster, without writing its
    /// record: for the registry that reads the peers while another, on the
    /// lease thread, writes the record (`keeper::Thread`).
    pub fn leave(&self) {
        self.shared.lock().left = true;
    }

    /// Whether this instance left: `deregister` or `leave` ran.
    pub fn left(&self) -> bool {
        self.shared.lock().left
    }

    /// Whether `node` held a lease past `now_ms` at the last listing. No
    /// I/O: a route checks it on every use.
    pub fn listed_live(&self, node: &str, now_ms: u64) -> bool {
        self.shared
            .lock()
            .listed
            .get(node)
            .is_some_and(|record| record.expires_ms > now_ms)
    }

    /// A peer's record while its lease holds, from the last listing when it
    /// was there: routing asks on every request, and a GET per request was
    /// most of a routed request's time.
    pub async fn live(&self, node: &str, now_ms: u64) -> Result<Option<NodeRecord>> {
        if let Some(record) = self.shared.lock().listed.get(node).cloned()
            && record.expires_ms > now_ms
        {
            return Ok(Some(record));
        }
        self.fetch(node, now_ms).await
    }

    /// A peer's record while its lease holds, read now, whatever the last
    /// listing said.
    pub async fn live_now(&self, node: &str, now_ms: u64) -> Result<Option<NodeRecord>> {
        self.fetch(node, now_ms).await
    }

    /// Reads a peer's record from the bucket (and sweeps long-dead records) without
    /// mutating the shared peer table.
    async fn read_node(&self, node: &str, now_ms: u64) -> Result<FetchedNode> {
        let Some((body, _)) = self.bucket.get(&node_key(node)).await? else {
            return Ok(FetchedNode::Absent);
        };
        let record: NodeRecord = serde_json::from_slice(&body)?;
        if record.expires_ms + DEAD_RECORD_TTLS * self.ttl_ms < now_ms {
            // A fenced or crashed instance leaves its record, every restart
            // adds one, and every listing read them all: 40 after an
            // afternoon of fleet tests. One this long expired belongs to a
            // process that fenced long ago; were it still running, its next
            // renewal's conditional write would fail and fence it. No process
            // takes its node id again, so a late copy of this deletion
            // (`http::Repeat::Delete`) deletes nothing written since.
            self.bucket.delete(&node_key(node)).await?;
        }
        if record.expires_ms <= now_ms {
            Ok(FetchedNode::Expired(record))
        } else {
            Ok(FetchedNode::Live(record))
        }
    }

    /// A peer's record while its lease holds. Updates the cached peer table only if no newer
    /// listing or fresher record for the same node is already cached, so a delayed read never
    /// resurrects a dead peer or overwrites a newer renewal or draining flag.
    async fn fetch(&self, node: &str, now_ms: u64) -> Result<Option<NodeRecord>> {
        match self.read_node(node, now_ms).await? {
            FetchedNode::Absent => {
                let mut table = self.shared.lock();
                if table.listing.as_ref().is_none_or(|(at, _)| *at <= now_ms) {
                    table.listed.remove(node);
                }
                drop(table);
                Ok(None)
            }
            FetchedNode::Expired(record) => {
                let mut table = self.shared.lock();
                if table
                    .listed
                    .get(node)
                    .is_some_and(|existing| supersedes(&record, existing))
                {
                    table.listed.remove(node);
                }
                drop(table);
                Ok(None)
            }
            FetchedNode::Live(record) => {
                // Until the next listing: one read serves every request that finds
                // the listing stale, and a stale listing is when the bucket is busy.
                let mut table = self.shared.lock();
                if table.listing.as_ref().is_none_or(|(at, _)| *at <= now_ms)
                    && table
                        .listed
                        .get(node)
                        .is_none_or(|existing| supersedes(&record, existing))
                {
                    table.listed.insert(node.to_owned(), record.clone());
                }
                drop(table);
                Ok(Some(record))
            }
        }
    }

    /// Allocates a start sequence number for a listing attempt.
    pub(crate) fn start_list(&self) -> u64 {
        let mut table = self.shared.lock();
        table.list_seq += 1;
        table.list_seq
    }

    /// Records that listing `seq` timed out before reaching the bucket.
    pub(crate) fn list_timed_out(&self, seq: u64) {
        let mut table = self.shared.lock();
        table.list_err_seq = table.list_err_seq.max(seq);
    }

    /// Every live instance, this one included when its lease holds.
    pub async fn peers(&self, now_ms: u64) -> Result<Vec<NodeRecord>> {
        let seq = self.start_list();
        self.peers_seq(now_ms, seq).await
    }

    /// Like `peers`, tagged with a pre-allocated start `seq` so callers
    /// that wrap the call in a timeout can report timeouts with the same
    /// sequence.
    pub(crate) async fn peers_seq(&self, now_ms: u64, seq: u64) -> Result<Vec<NodeRecord>> {
        let result = self.peers_inner(now_ms).await;
        let mut table = self.shared.lock();
        match &result {
            Ok(_) | Err(Error::Codec(_)) => {
                table.list_ok_seq = table.list_ok_seq.max(seq);
            }
            Err(_) => {
                table.list_err_seq = table.list_err_seq.max(seq);
            }
        }
        drop(table);
        result
    }

    async fn peers_inner(&self, now_ms: u64) -> Result<Vec<NodeRecord>> {
        // The records are read concurrently: a lease round is bounded, and
        // reading them one after another made it time out on R2's spikes.
        let listed = self.bucket.list("nodes/").await?;
        let nodes = listed.iter().filter_map(|entry| {
            entry
                .key
                .strip_prefix("nodes/")
                .and_then(|key| key.strip_suffix(".json"))
        });
        let nodes: Vec<_> = nodes.collect();
        let fetched =
            futures::future::join_all(nodes.iter().map(|n| self.read_node(n, now_ms))).await;
        let mut peers = Vec::new();
        for record in fetched {
            if let FetchedNode::Live(record) = record? {
                peers.push(record);
            }
        }
        let listed_map: BTreeMap<_, _> =
            peers.iter().map(|p| (p.node.clone(), p.clone())).collect();
        let mut live: Vec<_> = peers.iter().map(|p| p.node.clone()).collect();
        live.sort();
        let changed = {
            let mut table = self.shared.lock();
            // Listings overlap (`Leadership::successor` lists too): the latest
            // started is kept. `now_ms` is when this one started, or earlier.
            if table.listing.as_ref().is_none_or(|(at, _)| *at <= now_ms) {
                let changed = membership_changed(&table.listed, &listed_map);
                table.listed = listed_map;
                table.listing = Some((now_ms, live));
                changed
            } else {
                false
            }
        };
        if changed {
            self.shared.notify_membership();
        }
        Ok(peers)
    }

    /// Subscribes to changes in the live peer set, draining flags, or
    /// advertised namespaces observed by [`Registry::peers`].
    pub fn subscribe_membership(&self) -> watch::Receiver<u64> {
        self.shared.membership.subscribe()
    }

    /// Whether the most recently started listing whose outcome is known
    /// failed (any error other than `Error::Codec`, or a `list_round`
    /// timeout) and no later-started listing has heard back from the bucket
    /// since. Normal in-flight listings, cancelled calls, and corrupt
    /// records do not set this.
    pub fn stalled(&self) -> bool {
        let table = self.shared.lock();
        table.list_err_seq > table.list_ok_seq
    }

    /// When the latest listing that succeeded started, and the live nodes it
    /// found, this one included, sorted.
    pub fn listing(&self) -> Option<(u64, Vec<String>)> {
        self.shared.lock().listing.clone()
    }

    /// The live nodes, this one included, as of the last listing.
    pub fn listed_nodes(&self, now_ms: u64) -> Vec<String> {
        let table = self.shared.lock();
        table
            .listed
            .values()
            .filter(|r| r.expires_ms > now_ms)
            .map(|r| r.node.clone())
            .collect()
    }

    /// The live nodes that are not draining, as of the last listing: those
    /// that may take objects on.
    pub fn serving_nodes(&self, now_ms: u64) -> Vec<String> {
        self.serving_where(now_ms, |_| true)
    }

    /// Whether `node` held a non-draining lease past `now_ms` at the last listing.
    pub fn listed_serving(&self, node: &str, now_ms: u64) -> bool {
        self.shared
            .lock()
            .listed
            .get(node)
            .is_some_and(|r| r.expires_ms > now_ms && !r.draining)
    }

    /// Where `node` listens, while the last listing has it live and not draining.
    pub fn serving_address(&self, node: &str, now_ms: u64) -> Option<String> {
        self.shared
            .lock()
            .listed
            .get(node)
            .filter(|r| r.expires_ms > now_ms && !r.draining)
            .map(|r| r.address.clone())
    }

    /// The live, non-draining nodes as of the last listing that serve `namespace`:
    /// those advertising `namespace`, plus legacy nodes whose record omits
    /// `namespaces` (`None`).
    pub fn serving_nodes_for(&self, namespace: &str, now_ms: u64) -> Vec<String> {
        self.serving_where(now_ms, |r| {
            r.namespaces
                .as_ref()
                .is_none_or(|ns| ns.iter().any(|n| n == namespace))
        })
    }

    /// The union of `namespace_hash` values advertised by live non-draining
    /// nodes as of the last listing, or [`ServedNamespaces::All`] if any live
    /// non-draining legacy node omits `namespaces`.
    pub fn served_namespaces(&self, now_ms: u64) -> ServedNamespaces {
        let table = self.shared.lock();
        let mut union = BTreeSet::new();
        for record in table
            .listed
            .values()
            .filter(|r| r.expires_ms > now_ms && !r.draining)
        {
            match &record.namespaces {
                None => return ServedNamespaces::All,
                Some(namespaces) => union.extend(namespaces.iter().cloned()),
            }
        }
        drop(table);
        ServedNamespaces::Only(union.into_iter().collect())
    }

    fn serving_where(&self, now_ms: u64, mut keep: impl FnMut(&NodeRecord) -> bool) -> Vec<String> {
        let table = self.shared.lock();
        table
            .listed
            .values()
            .filter(|r| r.expires_ms > now_ms && !r.draining && keep(r))
            .map(|r| r.node.clone())
            .collect()
    }
}

/// Whether `next` differs from `prev` in live node IDs, draining flags,
/// addresses, or advertised namespaces (ignoring routine `expires_ms` / `write`
/// lease renewals so steady-state listings do not wake observers).
fn membership_changed(
    prev: &BTreeMap<String, NodeRecord>,
    next: &BTreeMap<String, NodeRecord>,
) -> bool {
    if prev.len() != next.len() {
        return true;
    }
    prev.iter().zip(next.iter()).any(|((ka, a), (kb, b))| {
        ka != kb
            || a.address != b.address
            || a.draining != b.draining
            || a.namespaces != b.namespaces
    })
}

/// How many lease lifetimes past its expiry a node record is deleted.
const DEAD_RECORD_TTLS: u64 = 10;
/// How many renewals of ours in flight a deregistration outlasts.
const DEREGISTER_ATTEMPTS: usize = 4;

#[cfg(test)]
#[path = "registry-test.rs"]
mod tests;
