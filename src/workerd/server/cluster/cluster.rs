// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! One instance's view of the cluster: what the server calls.
//!
//! Runs on the server's loop thread, inside its tokio `current_thread`
//! runtime, but for the lease, which a thread of its own keeps
//! (`keeper.rs`).

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::path::Path;
use std::rc::Rc;
use std::time::Duration;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use cluster_logic::Membership;
use cluster_logic::lease::Timing;
use tokio::time::timeout;

use crate::Bucket;
use crate::Claim;
use crate::Error;
use crate::Guard;
use crate::LeaderInfo;
use crate::Leadership;
use crate::Registry;
use crate::Result;
use crate::ServedNamespaces;
use crate::Version;
use crate::azure::AzureBlob;
use crate::gcs::Gcs;
use crate::hmac_sha256;
use crate::http::Repeat;
use crate::http::prompt;
use crate::keeper;
use crate::keeper::Fence;
use crate::keeper::Held;
#[cfg(test)]
use crate::keeper::Keeper;
use crate::keeper::Lessee;
use crate::keeper::LoopWatch;
use crate::keeper::Progress;
use crate::keeper::WatchHandle;
use crate::keeper::Within;
use crate::leader::Layout;
use crate::leader::LeaderLimits;
use crate::leader::Leaders;
use crate::leadership::Led;
use crate::registry::SharedPeers;
use crate::s3::S3;

/// The bucket layout's version, the last element of every key's prefix.
const FORMAT: &str = "v1";

/// Claims a new object retries when another node opened it first.
const FRESH_ATTEMPTS: usize = 3;

pub struct Setup {
    /// `s3://<bucket>/<prefix>`, `gs://<bucket>/<prefix>` or
    /// `az://<container>/<prefix>`.
    pub url: String,
    /// `name=value` bucket options (see `S3::new`, `Gcs::new` and
    /// `AzureBlob::new`).
    pub options: Vec<String>,
    /// This instance's identity, fresh per process.
    pub node: String,
    /// Where peers reach this instance: `host:port`.
    pub address: String,
    /// This instance's lease: `Timing::DEFAULT`, unless a test shortens it.
    pub timing: Timing,
    /// The cluster secret: MACs every peer call.
    pub key: Vec<u8>,
}

/// Where a Durable Object runs.
pub enum Route {
    /// Here, at this leadership epoch: take it over with `restore_actor`.
    Led(u64),
    /// On another instance. `stale`: the record names a node that looks
    /// dead, so the caller should `refresh_route` in the background.
    Remote {
        node: String,
        address: String,
        stale: bool,
    },
    /// Here at this epoch, but this instance drains: `release_actor`, then
    /// route the request again, to whoever claims the object.
    Releasing(u64),
}

/// Thread-safe handle to the process's shared cluster state in `--multithreaded` mode.
///
/// Carries the node identity, lease state, peer listing table, watchdog, and tier/evict
/// concurrency limits for worker and Durable Object shard threads.
#[derive(Clone)]
pub struct SharedCluster {
    url: String,
    options: Vec<String>,
    node: String,
    address: String,
    timing: Timing,
    key: Vec<u8>,
    held: Held,
    peers: SharedPeers,
    limits: LeaderLimits,
    watch: Option<WatchHandle>,
}

impl SharedCluster {
    pub fn node(&self) -> &str {
        &self.node
    }

    pub fn address(&self) -> &str {
        &self.address
    }

    /// Builds a worker-local [`Cluster`] from this shared handle.
    ///
    /// Shares the node identity, lease expiry, peer table, and tier/evict concurrency limits while
    /// keeping a per-thread bucket client, leadership cache, and WAL capture.
    pub fn open_worker(&self) -> Result<Rc<Cluster>> {
        let bucket = open_bucket(&self.url, &self.options)?;
        Ok(self.open_worker_with_bucket(bucket))
    }

    fn open_worker_with_bucket(&self, bucket: Bucket) -> Rc<Cluster> {
        let registry = Registry::from_shared(
            bucket.clone(),
            &self.node,
            &self.address,
            self.timing.lease_ms,
            self.peers.clone(),
        )
        .contended_pause(ms(self.timing.contended_pause_ms));
        let registry = Rc::new(registry);
        Rc::new(Cluster {
            leaders: Leaders::with_limits(bucket.clone(), self.limits.clone()),
            leadership: Leadership::new(bucket.clone(), registry.clone()),
            lessee: Lessee::Shared(self.held.clone()),
            bucket,
            registry,
            claims: RefCell::new(HashMap::new()),
            url: self.url.clone(),
            options: self.options.clone(),
            key: self.key.clone(),
            timing: self.timing,
            registered: Cell::new(None),
        })
    }

    /// Registers a worker or shard thread's event loop with the lease thread's watchdog until the
    /// returned guard is dropped.
    pub fn watch(&self, progress: Progress) -> Option<LoopWatch> {
        self.watch.as_ref().map(|handle| handle.watch(progress))
    }
}

pub struct Cluster {
    registry: Rc<Registry>,
    leadership: Leadership,
    leaders: Leaders,
    /// Claims won but not yet taken over, for `restore_actor`.
    claims: RefCell<HashMap<String, Led>>,
    bucket: Bucket,
    url: String,
    options: Vec<String>,
    key: Vec<u8>,
    lessee: Lessee,
    timing: Timing,
    /// When the registration, `join`'s renewal, answered.
    registered: Cell<Option<u64>>,
}

impl Cluster {
    /// This instance's part in the cluster `setup` names, its lease kept on
    /// a thread of its own, which runs `within` the process's setup for its
    /// threads. `fence` ends the process once the lease cannot be kept, or
    /// once the loop it watches (`watch`) makes no progress.
    pub fn new(setup: Setup, fence: Fence, within: Within) -> Result<Rc<Self>> {
        let bucket = open_bucket(&setup.url, &setup.options)?;
        // The lease thread's client is its own: a bucket's client belongs
        // to the thread that made it.
        let (url, options) = (setup.url.clone(), setup.options.clone());
        let open = move || open_bucket(&url, &options);
        Self::threaded(bucket, open, setup, fence, within)
    }

    /// Over `bucket`, its lease kept on a thread of its own over the bucket
    /// `open` opens there.
    fn threaded(
        bucket: Bucket,
        open: impl FnOnce() -> Result<Bucket> + Send + 'static,
        setup: Setup,
        fence: Fence,
        within: Within,
    ) -> Result<Rc<Self>> {
        let lessee = Lessee::Thread(keeper::Thread::spawn(
            open,
            setup.node.clone(),
            setup.address.clone(),
            setup.timing,
            fence,
            within,
        )?);
        Ok(Self::with(bucket, setup, |_| lessee))
    }

    /// Over `bucket`, not the one `setup` names, its lease kept by whoever
    /// calls `renew`.
    #[cfg(test)]
    pub(crate) fn over(bucket: Bucket, setup: Setup) -> Rc<Self> {
        let timing = setup.timing;
        Self::with(bucket.clone(), setup, |registry| {
            Lessee::Here(Box::new(Keeper::new(bucket, Rc::clone(registry), timing)))
        })
    }

    fn with(
        bucket: Bucket,
        setup: Setup,
        lessee: impl FnOnce(&Rc<Registry>) -> Lessee,
    ) -> Rc<Self> {
        let registry = Registry::new(
            bucket.clone(),
            &setup.node,
            &setup.address,
            setup.timing.lease_ms,
        );
        let registry = Rc::new(registry.contended_pause(ms(setup.timing.contended_pause_ms)));
        Rc::new(Self {
            leaders: Leaders::new(bucket.clone()),
            leadership: Leadership::new(bucket.clone(), registry.clone()),
            lessee: lessee(&registry),
            bucket,
            registry,
            claims: RefCell::new(HashMap::new()),
            url: setup.url,
            options: setup.options,
            key: setup.key,
            timing: setup.timing,
            registered: Cell::new(None),
        })
    }

    /// Returns a thread-safe handle for spawning worker-local `Cluster` clients sharing this
    /// node's lease, peer table, and tier/evict concurrency limits.
    pub fn shared(&self) -> SharedCluster {
        SharedCluster {
            url: self.url.clone(),
            options: self.options.clone(),
            node: self.registry.node().to_owned(),
            address: self.registry.advertise().to_owned(),
            timing: self.timing,
            key: self.key.clone(),
            held: self.lessee.held().clone(),
            peers: self.registry.shared(),
            limits: self.leaders.limits(),
            watch: self.lessee.watch_handle(),
        }
    }

    /// The bucket below `<prefix>services/<path>/`, apart from the cluster's
    /// own state (`ClusterBucket` in workerd.capnp).
    pub fn services(&self, path: &str) -> Bucket {
        self.bucket
            .at(&format!("{}services/{path}", self.bucket.prefix()))
    }

    pub fn node(&self) -> &str {
        self.registry.node()
    }

    /// Renews this node's record as of `now_ms`, on this thread.
    #[cfg(test)]
    pub(crate) async fn renew(&self, now_ms: u64) -> Result<u64> {
        self.registry.renew(now_ms).await
    }

    /// Expires this instance's membership: it renews its lease no more,
    /// and peers take over what it still leads.
    pub async fn deregister(&self) -> Result<()> {
        self.registry.leave();
        self.lessee.deregister().await
    }

    /// Checks whether the bucket contains any legacy per-node alarm files under
    /// `alarms/` from an earlier version (one `max = 1` listing).
    pub async fn has_legacy_alarms(&self) -> Result<bool> {
        let page = self.bucket.page("alarms/", None, None, 1, None).await?;
        Ok(!page.entries.is_empty() || !page.prefixes.is_empty())
    }

    /// Live peers' records, as the bucket lists them now.
    pub async fn peers(&self, now_ms: u64) -> Result<Vec<crate::NodeRecord>> {
        self.registry.peers(now_ms).await
    }

    /// Where `node` listens, while the listing has it live.
    pub fn address(&self, node: &str, now_ms: u64) -> Option<String> {
        self.registry
            .listed_live(node, now_ms)
            .then(|| self.registry.address(node))?
    }

    pub async fn acquire_or_route(&self, ns: &str, actor: &str, now_ms: u64) -> Result<Route> {
        let mut claim = self.leadership.acquire_or_route(ns, actor, now_ms).await?;
        // Named open here, but not open here. Evicted here with the bucket
        // holding the epoch: resume it (`take_over`); a stale leader that
        // writes on cannot acknowledge, since every acknowledgement rereads
        // leader.json. Otherwise, dropped after a failure or evicted before its
        // upload completed: recover it at the next epoch.
        if let Claim::Led(led) = &claim
            && led.recover.is_none()
            && !self.leaders.holds(ns, actor)
            && self.leaders.dormant(ns, actor) != Some(led.epoch)
        {
            let next = self.leadership.advance(ns, actor, led.epoch).await?;
            // Changed meanwhile, by another claim here: claim what it left.
            claim = match next {
                Some(next) => Claim::Led(next),
                None => self.leadership.acquire_or_route(ns, actor, now_ms).await?,
            };
        }
        // A new object opens here, where losing the race still routes.
        for _ in 0..FRESH_ATTEMPTS {
            let Claim::Led(led) = &claim else { break };
            if led.recover.is_none_or(|from| from != 0)
                || self
                    .leaders
                    .open_fresh(&self.leadership, ns, actor, led)
                    .await?
            {
                break;
            }
            claim = self.leadership.acquire_or_route(ns, actor, now_ms).await?;
        }
        if matches!(claim, Claim::Led(_)) && self.is_draining() {
            return Err(crate::Error::NotHere(format!(
                "{ns}/{actor}: this node is draining"
            )));
        }
        Ok(match claim {
            Claim::Led(led) => {
                let epoch = led.epoch;
                let key = format!("{ns}/{actor}");
                self.claims.borrow_mut().insert(key, led);
                Route::Led(epoch)
            }
            Claim::Route {
                node,
                address,
                stale,
            } => Route::Remote {
                node,
                address,
                stale,
            },
            Claim::Releasing(epoch) => Route::Releasing(epoch),
        })
    }

    /// Hand off an object this draining instance stopped, whose capture
    /// `close_actor` closed: upload what the bucket lacks, then write the
    /// leader record as leaderless (`Leadership::release`). Nothing writes the
    /// object here any more, so no write can follow the release; the next
    /// leader's epoch fences anything else. Answers whether it was released.
    pub async fn hand_off_actor(&self, ns: &str, actor: &str, epoch: u64) -> Result<bool> {
        self.leaders.retire(ns, actor);
        let _ = self.leaders.evict(ns, actor, epoch).await;
        self.release_actor(ns, actor, epoch).await
    }

    /// Hand off an object this draining instance leads but does not serve,
    /// once no capture, eviction or compaction of it is in flight here: the
    /// next leader reads the files a compaction deletes. The caller bounds
    /// the wait.
    pub async fn release_actor(&self, ns: &str, actor: &str, epoch: u64) -> Result<bool> {
        while self.leaders.busy(ns, actor) {
            tokio::time::sleep(BUSY_POLL).await;
        }
        let released = self.leadership.release(ns, actor, epoch).await?;
        if released {
            self.leaders.forget(ns, actor);
            tracing::info!("cluster: {ns}/{actor} epoch {epoch} handed off");
        }
        Ok(released)
    }

    /// Gives up on handing off an object this draining instance failed to
    /// release (`Leadership::abandon`).
    pub fn abandon_actor(&self, ns: &str, actor: &str) {
        self.leadership.abandon(ns, actor);
    }

    /// Take a claimed object over: recover what earlier epochs committed
    /// into the databases `layout` places, and open the claimed epoch.
    pub async fn restore_actor(
        &self,
        ns: &str,
        actor: &str,
        epoch: u64,
        layout: &dyn Layout,
    ) -> Result<()> {
        let claim = self.claims.borrow_mut().remove(&format!("{ns}/{actor}"));
        let led = claim.filter(|led| led.epoch == epoch).ok_or_else(|| {
            crate::Error::Replica(format!("{ns}/{actor}: no claim at epoch {epoch}"))
        })?;
        self.leaders
            .take_over(&self.leadership, ns, actor, &led, layout)
            .await
    }

    /// Make an object's captured commits durable in the bucket.
    pub async fn sync_actor(&self, ns: &str, actor: &str) -> Result<()> {
        self.leaders.commit(&self.leadership, ns, actor).await
    }

    /// Stop capturing an object that left this node cleanly, keeping it for
    /// its eviction.
    pub fn close_actor(&self, ns: &str, actor: &str) {
        self.leaders.retire(ns, actor);
    }

    /// Stop capturing an object that broke or was aborted, discarding it so it
    /// is not kept dormant and the next request restores from the bucket.
    pub fn discard_actor(&self, ns: &str, actor: &str) {
        self.leaders.close(ns, actor);
    }

    /// Capture the database at `path` of an object's facet, lane
    /// `lane`, before it opens.
    pub fn open_lane(&self, ns: &str, actor: &str, path: &str, lane: &str) -> Result<()> {
        self.leaders.open_lane(ns, actor, Path::new(path), lane)
    }

    /// An object's facet with lane prefix `prefix` and its
    /// descendants were deleted.
    pub fn delete_lanes(&self, ns: &str, actor: &str, prefix: &str) -> Result<()> {
        self.leaders.delete_lanes(ns, actor, prefix)
    }

    /// An object's facet with lane prefix `dst` and its descendants
    /// were replaced by copies of the facet with prefix `src`'s.
    pub fn clone_lanes(
        &self,
        ns: &str,
        actor: &str,
        src: &str,
        dst: &str,
        layout: &dyn Layout,
    ) -> Result<()> {
        self.leaders.clone_lanes(ns, actor, src, dst, layout)
    }

    /// One of namespace `ns`'s databases was deleted, before anything
    /// writes a new one.
    pub fn database_reset(&self, ns: &str, file: &str) {
        let (actor, file) = object_file(file);
        self.leaders.database_reset(ns, actor, file);
    }

    /// A write SQLite made to a WAL file in namespace `ns`'s storage.
    pub fn wal_write(&self, ns: &str, file: &str, offset: u64, data: &[u8]) {
        if let Some(db) = file.strip_suffix("-wal") {
            let (actor, db) = object_file(db);
            self.leaders.wal_write(ns, actor, db, offset, data);
        }
    }

    /// Compact the logs of objects led here in the bucket.
    pub async fn tier(&self) {
        self.leaders.tier().await;
    }

    /// Keep an object workerd evicted, uploading what the bucket lacks.
    pub async fn evict_actor(&self, ns: &str, actor: &str, epoch: u64) {
        if let Some(tiered) = self.leaders.evict(ns, actor, epoch).await {
            tracing::info!("cluster: {ns}/{actor} epoch {epoch} dormant at {tiered}");
        }
    }

    /// Whether an object has captured records not yet uploaded to the bucket.
    pub fn has_pending_actor(&self, ns: &str, actor: &str) -> bool {
        self.leaders.has_pending(ns, actor)
    }

    /// Upload pending captured records for an object (such as a
    /// `deleteAllDurableObjects()` reset or queued facet ops) and discard its
    /// retiring and dormant state.
    pub async fn flush_and_discard_actor(&self, ns: &str, actor: &str, epoch: u64) {
        self.leaders.flush_and_discard(ns, actor, epoch).await;
    }

    /// The cluster's lease timing parameters.
    pub const fn timing(&self) -> Timing {
        self.timing
    }

    /// Live non-draining nodes as of the last peer listing.
    pub fn serving_nodes(&self, now_ms: u64) -> Vec<String> {
        self.registry.serving_nodes(now_ms)
    }

    /// Live non-draining nodes serving `namespace` as of the last peer listing.
    pub fn serving_nodes_for(&self, namespace: &str, now_ms: u64) -> Vec<String> {
        self.registry.serving_nodes_for(namespace, now_ms)
    }

    /// Union of namespaces advertised by live non-draining nodes as of the last peer listing.
    pub fn served_namespaces(&self, now_ms: u64) -> ServedNamespaces {
        self.registry.served_namespaces(now_ms)
    }

    /// Whether `node` was live and not draining as of the last peer listing.
    pub fn listed_serving(&self, node: &str, now_ms: u64) -> bool {
        self.registry.listed_serving(node, now_ms)
    }

    /// Where `node` listens, while the last listing has it live and not draining.
    pub fn serving_address(&self, node: &str, now_ms: u64) -> Option<String> {
        self.registry.serving_address(node, now_ms)
    }

    /// Subscribes to changes in the live peer set, draining flags, or advertised namespaces.
    pub fn subscribe_membership(&self) -> tokio::sync::watch::Receiver<u64> {
        self.registry.subscribe_membership()
    }

    /// Whether this node currently holds an open leader slot for `(ns, actor)`.
    pub fn holds_actor(&self, ns: &str, actor: &str) -> bool {
        self.leaders.holds(ns, actor)
    }

    /// Read-only inspection of `(ns, actor)`'s current live leader without claiming it.
    pub async fn inspect_leader(
        &self,
        ns: &str,
        actor: &str,
        now_ms: u64,
    ) -> Result<Option<LeaderInfo>> {
        self.leadership.inspect_leader(ns, actor, now_ms).await
    }

    /// Whether a live peer currently leads `(ns, actor)` in the bucket, without claiming.
    pub async fn led_elsewhere(&self, ns: &str, actor: &str, now_ms: u64) -> Result<bool> {
        self.leadership.led_elsewhere(ns, actor, now_ms).await
    }

    pub async fn refresh_route(&self, ns: &str, actor: &str, now_ms: u64) -> Result<()> {
        self.leadership.refresh_route(ns, actor, now_ms).await
    }

    /// `node` answered that it does not serve the object (`Leadership::forget_route`).
    pub fn forget_route(&self, ns: &str, actor: &str, node: &str) {
        self.leadership.forget_route(ns, actor, node);
    }

    /// The MAC a peer call carries. The cluster key is used only through
    /// labelled derivations, so no two uses share a key: this, with each
    /// message labelled, and the channel token key.
    ///
    /// # Errors
    /// Returns an error if `BoringSSL` cannot compute the MAC.
    pub fn mac(&self, data: &[u8]) -> std::io::Result<Vec<u8>> {
        hmac_sha256(&self.key, data)
    }
}

impl Cluster {
    /// Starts keeping this node's lease, for the life of the process: the
    /// lease thread renews it from here on, and ends the process once it
    /// cannot (`keeper::Fence`).
    fn keep_lease(&self) {
        match &self.lessee {
            Lessee::Thread(thread) => thread.maintain(),
            Lessee::Shared(_) => {}
            #[cfg(test)]
            Lessee::Here(_) => {}
        }
    }

    /// Lists the peers every `Timing::interval_ms` until this instance
    /// leaves the cluster. When a round fails to reach the bucket or times
    /// out, cached routes stay valid until a later listing succeeds
    /// (`Registry::stalled`); failures are logged, never fatal. Never
    /// returns.
    pub async fn list_loop(&self) {
        let timing = self.timing;
        loop {
            if self.registry.left() {
                std::future::pending::<()>().await;
            }
            match self.list_round(&timing).await {
                Ok(Ok(_)) => {}
                Ok(Err(e)) => tracing::warn!("listing the cluster failed: {e}"),
                Err(_) => tracing::warn!("listing the cluster timed out"),
            }
            tokio::time::sleep(ms(timing.interval_ms)).await;
        }
    }

    /// Compacts the logs of objects led here. Never returns.
    pub async fn tier_loop(&self) {
        loop {
            tokio::time::sleep(TIER_INTERVAL).await;
            self.tier().await;
        }
    }

    /// Updates the `namespace_hash` values configured on this instance and
    /// wakes the lease loop to publish them so the System DO alarm leader
    /// only dispatches wakes to it for namespaces it serves.
    pub fn publish_namespaces(&self, namespaces: Vec<String>) {
        self.lessee.publish_namespaces(namespaces);
    }

    /// Stops claiming before the claim reaches the bucket. The lease is
    /// still renewed, so that the objects this instance leads stay where
    /// they are until it hands them off; then `deregister`.
    pub fn start_draining(&self) {
        self.leadership.may_claim.set(false);
        self.registry.start_draining();
        self.lessee.start_draining();
    }

    /// Publishes that this instance drains, so that peers choose it for no
    /// object or alarm, and lists the peers, so that it chooses none that
    /// drains too. Peers that list it before learn of it from its answers.
    pub async fn announce_draining(&self) {
        self.lessee.announce_draining().await;
        let timing = self.timing;
        let _ = self.list_round(&timing).await;
    }

    /// A listing of the peers bounded by `Timing::list_timeout_ms`, its
    /// stalled requests sent again as a lease round's renewal's are
    /// (`Keeper::renew_round`), after a shorter wait. Its deletions may be:
    /// it deletes only long-dead node records, whose node ids no process
    /// takes again (`Registry::fetch`).
    async fn list_round(
        &self,
        timing: &Timing,
    ) -> std::result::Result<Result<Vec<crate::NodeRecord>>, tokio::time::error::Elapsed> {
        let seq = self.registry.start_list();
        let repeat = &[Repeat::Read, Repeat::Delete];
        let peers = self.registry.peers_seq(now_ms(), seq);
        let result = timeout(
            ms(timing.list_timeout_ms),
            prompt(ms(timing.list_attempt_ms), repeat, peers),
        )
        .await;
        if result.is_err() {
            self.registry.list_timed_out(seq);
        }
        result
    }

    /// Whether `start_draining` ran: this node claims nothing more.
    pub fn is_draining(&self) -> bool {
        !self.leadership.may_claim.get() || self.registry.is_draining()
    }

    /// The first renewal, before the node links its services, and the
    /// start of the rounds that keep the lease (`keep_lease`). Linking opens
    /// every namespace's storage, which opens only under a lease, and on a
    /// slow disk takes longer than one: the lease thread renews it
    /// meanwhile, whatever turns linking takes.
    pub async fn join(&self) -> Result<()> {
        let probe = format!("nodes/{}.probe", self.node());
        check_conditional_writes(&self.bucket, &probe, ms(self.timing.contended_pause_ms)).await?;
        self.lessee.take_lease().await?;
        self.registered.set(Some(now_ms()));
        self.keep_lease();
        Ok(())
    }

    /// From here on, the lease thread watches the event loop that
    /// `progress` counts, and fences the node once it makes no progress for
    /// `Timing::stall_ms`. For once the node serves: linking, after `join`,
    /// runs in turns as long as itself.
    pub fn watch(&self, progress: Progress) {
        self.lessee.watch(progress);
    }

    /// Whether this node's lease holds now: an actor database opens only
    /// while it does.
    pub fn lease_holds(&self) -> bool {
        self.lessee.held().holds(now_ms())
    }

    /// What this node knows of the membership, for what routes by it.
    pub fn membership(&self) -> Membership {
        Membership {
            listing: self.registry.listing(),
            registered: self.registered.get(),
            lease_until: self.lessee.held().holds_until(),
            draining: self.is_draining(),
        }
    }
}

/// How often the logs of objects led here are checked for compaction.
const TIER_INTERVAL: Duration = Duration::from_secs(2);
/// How often a release checks whether an object's eviction ended.
const BUSY_POLL: Duration = Duration::from_millis(10);

/// The cluster's part of the bucket `url` names, under the layout's version.
///
/// `url` is `s3://<bucket>/<prefix>` (`s3.rs`), `gs://<bucket>/<prefix>`
/// (`gcs.rs`) or `az://<container>/<prefix>` (`azure.rs`), the schemes of
/// `options::BUCKET_SCHEMES`; every key of the layout is relative to what
/// this answers. `options` are `name=value` (see `S3::new`, `Gcs::new` and
/// `AzureBlob::new`).
pub fn open_bucket(url: &str, options: &[String]) -> Result<Bucket> {
    let options: Vec<_> = options
        .iter()
        .filter_map(|option| option.split_once('='))
        .map(|(key, value)| (key.to_owned(), value.to_owned()))
        .collect();
    let at = |prefix: String| format!("{prefix}/{FORMAT}");
    match url.split_once("://").map(|(scheme, _)| scheme) {
        Some("s3") => {
            let (s3, prefix) = S3::new(url, &options)?;
            Ok(Bucket::new(s3, &at(prefix)))
        }
        Some("gs") => {
            let (gcs, prefix) = Gcs::new(url, &options)?;
            Ok(Bucket::new(gcs, &at(prefix)))
        }
        Some("az") => {
            let (azure, prefix) = AzureBlob::new(url, &options)?;
            Ok(Bucket::new(azure, &at(prefix)))
        }
        _ => Err(Error::Config(format!(
            "{url}: expected {}",
            crate::options::bucket_url_forms()
        ))),
    }
}

const fn ms(ms: u64) -> Duration {
    Duration::from_millis(ms)
}

/// The object and file name of a database file, `<actor>.sqlite` or a
/// facet's `<actor>.<n>.sqlite`, under whatever directory SQLite was given.
fn object_file(path: &str) -> (&str, &str) {
    let name = path.rsplit(['/', '\\']).next().unwrap_or(path);
    (name.split('.').next().unwrap_or(name), name)
}

pub fn now_ms() -> u64 {
    let since = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    u64::try_from(since.as_millis()).unwrap_or(u64::MAX)
}

/// Refuse a store that ignores write preconditions: fencing and the
/// deployment catalog rest on them. GCS's S3 API, for one, ignores
/// `If-Match` on a PUT. `key` is an object only this check writes. Each
/// write's body differs, so that no two writes could share an S3 `ETag`,
/// and so that what the object holds says which write an unknown outcome
/// was (`Bucket::put_if_settled`, which waits `pause` to write again).
///
/// Also refuse a store whose listing under `key` does not show the newly
/// created object. A store that accepts only virtual-hosted-style requests
/// may keep a path-style request's object under `<bucket>/`, so its reads and
/// writes agree even though it stores objects under different keys than the
/// requests name. Only a listing detects that mismatch.
pub(crate) async fn check_conditional_writes(
    bucket: &Bucket,
    key: &str,
    pause: Duration,
) -> Result<()> {
    let put = |body: &[u8], guard| bucket.put_if_settled(key, body.to_vec(), guard, pause);
    // A write refused each time while its condition held, as far as the
    // reads after them tell, is refused.
    let held = |written: Result<Option<Version>>| match written {
        Err(Error::OutcomeUnknown(_)) => Ok(None),
        written => written,
    };
    let created = held(put(b"1", Guard::Absent).await)?;
    let listed = bucket.list(key).await;
    let again = held(put(b"2", Guard::Absent).await)?;
    let (replaced, stale) = match &created {
        Some(first) => {
            let replaced = held(put(b"3", Guard::Match(first.clone())).await)?;
            let stale = held(put(b"4", Guard::Match(first.clone())).await)?;
            (replaced, stale)
        }
        None => (None, None),
    };
    bucket.delete(key).await?;
    if again.is_some() || stale.is_some() {
        return Err(Error::Config(
            "the bucket ignores conditional writes (If-None-Match and If-Match on S3 and \
             Azure, x-goog-if-generation-match on Cloud Storage)"
                .into(),
        ));
    }
    // A store that compares versions as it should, but answers ones that
    // never match: a weak `ETag` (`W/"..."`) fails `If-Match`'s strong
    // comparison.
    if created.is_none() || replaced.is_none() {
        return Err(Error::Config(
            "the bucket refused a conditional write whose condition held: creating an absent \
             object, or replacing the version the bucket had just answered for it"
                .into(),
        ));
    }
    let addressing = "For an s3:// bucket, set aws_virtual_hosted_style_request or \
                      AWS_VIRTUAL_HOSTED_STYLE_REQUEST to the store's addressing style";
    match listed {
        Ok(entries) if entries.iter().any(|entry| entry.key == key) => Ok(()),
        Ok(_) => Err(Error::Config(format!(
            "a listing of the bucket under {key} does not show the object just written there: \
             the store may keep objects under other keys than requests name, as one that takes \
             only virtual-hosted-style requests does with path-style ones. {addressing}"
        ))),
        Err(error) => Err(Error::Config(format!(
            "a listing of the bucket under {key} failed ({error}): the credentials may not \
             allow listing it, which the cluster needs, or the store may take only \
             virtual-hosted-style requests. {addressing}"
        ))),
    }
}

#[cfg(test)]
#[path = "cluster-test.rs"]
mod tests;
