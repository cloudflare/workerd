// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Cluster mode (`Config.cluster`): this instance's membership in a cluster whose shared state
//! is a bucket (the `cluster` crate), and the port peers reach it on.
//!
//! The port speaks HTTP/1.1 through kj-hyper. `CONNECT`, its MAC in `cf-cluster-auth`, opens the
//! one capnp session an instance keeps to each peer: the tunnel carries `WorkerdDebugPort`,
//! whose `getActor` gives a `WorkerdBootstrap` for one Durable Object, so HTTP, WebSockets and
//! JS RPC to the object cross unchanged. A request for an object this instance
//! does not own routes on through its own channel to the leader. `GET /ready` answers whether
//! the instance takes traffic: it serves, holds its lease, and was not told to stop.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::collections::HashSet;
use std::future::Future;
use std::path::PathBuf;
use std::pin::Pin;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::time::Duration;
use std::time::SystemTime;

use cluster::Cluster;
use cluster::Layout;
use cluster::Route;
use cluster::SharedCluster;
use cluster_logic::handoff::Budget;
use cluster_logic::handoff::GRACE_MS;
use cluster_logic::lease::Timing;
use cxx::KjException;
use futures::FutureExt;
use futures::TryFutureExt;
use futures::future::Either;
use futures::future::LocalBoxFuture;
use futures::future::Shared;
use kj::http::ConnectResponse;
use kj::http::ConnectSettings;
use kj::http::Headers;
use kj::http::HeadersRef;
use kj::http::Method;
use kj::http::Service;
use kj::http::ServiceResponse;
use kj::http::ServiceResult;
use kj::io::AsyncInputStream;
use kj::io::AsyncIoStream;
use kj_hyper::client::Dialed;
use kj_hyper::server::Connect;
use kj_hyper::server::Handler;
use kj_hyper::server::ServerSettings;
use kj_hyper::server::Shutdown;
use kj_rs::KjOwn;
use tokio::io::AsyncReadExt;
use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;
use tokio::net::TcpStream;
use tokio::sync::Notify;
use tokio::sync::Semaphore;
use tokio::sync::watch;
use tokio::time::Instant;
use worker::AlarmResult;
use worker::Interface;
use worker::ScheduledResult;
use workerd_capnp::cluster_config;

use crate::Result;
use crate::actor::ActorNamespace;
use crate::alarm_system::MAX_ALARM_BODY;
use crate::alarm_system::MUTATE_URL;
use crate::alarm_system::MutateOutcome;
use crate::alarm_system::PEER_RPC_TIMEOUT;
use crate::alarm_system::SystemAlarms;
use crate::alarm_system::WAKE_URL;
use crate::bridge::ffi;
use crate::channels::Channel;
use crate::channels::PendingToken;
use crate::channels::RequestMetadata;
use crate::channels::TokenUsage;
use crate::channels::WorkerInterface;
use crate::channels::attach;
use crate::config::Factory;
use crate::services::header_table;
use crate::services::not_transferable;
use crate::services::send_error;
use crate::services::unsupported;

/// A session's CONNECT carries `<node>.<ms>.<nonce>.<mac>`: see `connect_mac`.
const AUTH_HEADER: &str = "cf-cluster-auth";
/// How far a CONNECT's timestamp may be from this instance's clock.
const AUTH_WINDOW_MS: u64 = 30_000;
/// How long dialing a peer and its answer to the CONNECT may take.
const TUNNEL_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(5);
/// How long a shard thread keeps an unused outbound peer RPC session open when no stub holds it.
const SHARD_PEER_SESSION_IDLE_TIMEOUT: Duration = Duration::from_secs(30);
/// Objects handed off concurrently across the whole process during a bulk drain
/// (`actor::hand_off_all`); request-triggered releases of dormant objects during a drain do not
/// take a slot.
pub const HANDOFFS_AT_ONCE: usize = 32;

/// Process-wide cluster state shared between the coordinator thread and spawned worker / Durable
/// Object shard threads in `--multithreaded` mode.
pub struct SharedClusterNode {
    pub shared: SharedCluster,
    /// `unsafeTimeDivisor`: what the lease's times are divided by.
    pub time_divisor: u64,
    /// How a stop's time is spent (`stopTimeoutMs`).
    pub budget: Budget,
    /// How often the event loop counts its progress while it sleeps: once a lease round.
    pub beat: Duration,
    /// Set once when the coordinator starts draining; shard threads read it for handoff relay
    /// deadlines.
    deadlines: OnceLock<Deadlines>,
    /// Process-wide concurrency limit for bulk-drain actor handoffs (`actor::hand_off_all`)
    /// across all worker threads.
    handoff_slots: Arc<Semaphore>,
    /// Objects (`<namespace hash>/<root key>`) currently handing off across all shard threads, so
    /// re-entrant cross-shard drain calls are admitted (`ClusterNode::hands_off`).
    handing_off: Mutex<HashSet<String>>,
    /// Monotonic counter bumped whenever an object is inserted into `handing_off`, waking cross-
    /// shard drain waiters so they can re-check `Cause::admitted_by`.
    handing_off_ver: watch::Sender<u64>,
}

impl SharedClusterNode {
    pub fn deadlines(&self) -> Option<Deadlines> {
        self.deadlines.get().copied()
    }

    pub fn handoff_slots(&self) -> &Arc<Semaphore> {
        &self.handoff_slots
    }

    fn mark_handing_off(&self, object: String) {
        {
            self.handing_off
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner)
                .insert(object);
        }
        self.handing_off_ver.send_modify(|v| *v = v.wrapping_add(1));
    }

    fn unmark_handing_off(&self, object: &str) {
        self.handing_off
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .remove(object);
    }

    fn is_handing_off(&self, object: &str) -> bool {
        self.handing_off
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .contains(object)
    }

    fn watch_handing_off(&self) -> watch::Receiver<u64> {
        self.handing_off_ver.subscribe()
    }
}

/// This instance's cluster: the crate's state and the factory sessions to leaders start from.
pub struct ClusterNode {
    pub cluster: Rc<Cluster>,
    /// Process-wide shared cluster handle (same `Arc` on coordinator and every DO shard thread).
    shared: Arc<SharedClusterNode>,
    factory: Rc<Factory>,
    /// One session per peer instance at its address, dropped on disconnect (and on idle expiry on
    /// shard threads once no live stub references it).
    sessions: Rc<Sessions<Rc<CachedSession>>>,
    /// Idle expiration for cached outbound peer sessions (`Some` on DO shard threads so
    /// `shards × peers` sockets don't stay open indefinitely).
    peer_session_idle: Option<Duration>,
    /// The address peers dial, which their CONNECTs are bound to.
    advertise: String,
    /// The nonces of CONNECTs accepted within twice the window, by timestamp.
    nonces: RefCell<HashMap<String, u64>>,
    /// The clustered namespaces, by their part of the bucket's keys.
    namespaces: RefCell<HashMap<String, Weak<ActorNamespace>>>,
    /// `ALARMS_INTERVAL`, unless a test shortens it.
    alarms_interval: Duration,
    /// Cluster-wide System DO alarm index (`Some` on the single-loop or coordinator
    /// node; `None` on `--multithreaded` worker threads, which forward via `AlarmHub`).
    system_alarms: Option<Rc<SystemAlarms>>,
    /// The requests the debug port has in flight here; a peer's are its session's.
    peer_requests: Rc<Count>,
    /// The sessions peers have open here (`PeerConnection::connect`).
    peer_sessions: Rc<Count>,
    /// Set once this instance stops its peers' sessions (`stop_peer_sessions`): from then on it
    /// starts none of their requests, and accepts no session.
    refusing_peers: Rc<Signal>,
    /// Whether the application's listeners are served and the instance was not told to stop
    /// (`Ready`).
    ready: Cell<bool>,
    /// How long a stop waits from its drain's start to leave: the leases a service granted
    /// here (the cache's), else 0.
    pub leave_wait_ms: Cell<u64>,
    /// The `cache` services a peer's session reaches here (`ServerHandle::resolve_peer_entrypoint`).
    pub caches: RefCell<HashSet<String>>,
    /// Whether the lease thread watches this thread's event loop (`ready`).
    watched: Cell<bool>,
}

/// When the phases of this instance's stop end (`cluster_logic::handoff::Budget`).
#[derive(Clone, Copy)]
pub struct Deadlines {
    pub in_flight: Instant,
    pub handoff: Instant,
    pub release: Instant,
    /// Leaving the cluster waits for this: a peer that lists this instance gone serves its cache
    /// keys at once, so the read leases it granted until it drained must have run out. Now,
    /// without a `cache` service.
    pub leave: Instant,
    pub grace: Instant,
    pub connections: Instant,
    pub stop: Instant,
}

/// A count, and its waiters for it to reach zero.
#[derive(Default)]
pub struct Count {
    count: Cell<usize>,
    none: Notify,
}

/// The instance takes traffic as far as its listeners go, until this is dropped: they are served,
/// and it was not told to stop.
pub struct Ready(Rc<ClusterNode>);

impl Drop for Ready {
    fn drop(&mut self) {
        self.0.ready.set(false);
    }
}

/// One of a `Count`, until it is dropped.
pub struct Counted(Rc<Count>);

impl Drop for Counted {
    fn drop(&mut self) {
        let count = self.0.count.get() - 1;
        self.0.count.set(count);
        if count == 0 {
            self.0.none.notify_waiters();
        }
    }
}

impl Count {
    /// Counts one until the guard is dropped.
    fn add(self: &Rc<Self>) -> Counted {
        self.count.set(self.count.get() + 1);
        Counted(Rc::clone(self))
    }

    /// Resolves once the count is zero.
    async fn none(&self) {
        loop {
            let none = self.none.notified();
            if self.count.get() == 0 {
                return;
            }
            none.await;
        }
    }
}

/// A flag that is set once, and its waiters for it.
#[derive(Default)]
struct Signal {
    set: Cell<bool>,
    notify: Notify,
}

impl Signal {
    fn is_set(&self) -> bool {
        self.set.get()
    }

    fn set(&self) {
        self.set.set(true);
        self.notify.notify_waiters();
    }

    async fn wait(&self) {
        loop {
            let set = self.notify.notified();
            if self.set.get() {
                return;
            }
            set.await;
        }
    }
}

/// How often a non-leader checks the System DO alarm index (when no cached live
/// leader is known) and upper bound on the leader's sleep timer.
const ALARMS_INTERVAL: Duration = Duration::from_secs(5);

pub struct RpcConnection {
    client: KjOwn<ffi::RpcClient>,
    /// Set once the session it runs over disconnected: nothing sent on it arrives.
    down: Rc<Cell<bool>>,
}

struct CachedSession {
    conn: Rc<RpcConnection>,
    last_used: Cell<Instant>,
}

type Dial<V> = LocalBoxFuture<'static, std::result::Result<V, String>>;

/// A peer instance's id and the address it is dialed at.
type Peer = (String, String);

/// One value per peer instance and its address, a session.
///
/// The callers that arrive while it is being made share the attempt, and a
/// failed attempt is forgotten, so the next caller makes another. Each
/// instance has a session of its own, also where instances share an address:
/// a session dialed to one passed its CONNECT, which another must pass for
/// itself.
pub struct Sessions<V> {
    map: RefCell<HashMap<Peer, Shared<Dial<V>>>>,
}

impl<V> Default for Sessions<V> {
    fn default() -> Self {
        Self {
            map: RefCell::default(),
        }
    }
}

impl<V: Clone + 'static> Sessions<V> {
    /// The value for instance `node` at `address`: the one made, the one being
    /// made, or one `make(node, address)` makes.
    pub async fn get(
        &self,
        node: &str,
        address: &str,
        make: impl FnOnce(&str, &str) -> Dial<V>,
    ) -> std::result::Result<V, String> {
        let key: Peer = (node.to_owned(), address.to_owned());
        let attempt = self.map.borrow().get(&key).cloned();
        let attempt = attempt.unwrap_or_else(|| {
            let attempt = make(node, address).shared();
            let mut map = self.map.borrow_mut();
            map.insert(key.clone(), attempt.clone());
            attempt
        });
        let result = attempt.clone().await;
        if result.is_err() {
            let mut map = self.map.borrow_mut();
            if map.get(&key).is_some_and(|a| a.ptr_eq(&attempt)) {
                map.remove(&key);
            }
        }
        result
    }

    /// Forgets the value for instance `node` at `address` if it is the one `is`
    /// matches.
    pub fn forget(&self, node: &str, address: &str, is: impl Fn(&V) -> bool) {
        let key: Peer = (node.to_owned(), address.to_owned());
        let mut map = self.map.borrow_mut();
        let made = map.get(&key).and_then(|a| a.peek());
        if made.is_some_and(|r| r.as_ref().is_ok_and(&is)) {
            map.remove(&key);
        }
    }
}

/// Refuses a public cluster or advertised address from the command line or config, or a wildcard
/// cluster address with no address to advertise.
///
/// These are the checks of `bind` that need no bound socket. `serve` makes them before it reads
/// the bucket, so it reports address errors without bucket access. `address` and `advertise` are
/// the values of `--cluster-addr` and `--cluster-advertise`.
pub fn check_addresses(
    conf: cluster_config::Reader<'_>,
    address: Option<&str>,
    advertise: Option<&str>,
) -> Result<()> {
    addresses(conf, address, advertise).map(drop)
}

/// The address to bind and, if one is given, the address to advertise, checked
/// (`check_addresses`).
fn addresses(
    conf: cluster_config::Reader<'_>,
    address: Option<&str>,
    advertise: Option<&str>,
) -> Result<(String, Option<String>)> {
    let address = address.map_or_else(|| text(conf.get_address()), |a| Ok(a.to_owned()))?;
    refuse_public(conf, &address)?;
    let advertise = match advertise {
        Some(advertise) => Some(advertise.to_owned()),
        None if conf.has_advertise() => Some(text(conf.get_advertise())?),
        None => None,
    };
    match &advertise {
        Some(advertise) => refuse_public(conf, advertise)?,
        None if is_wildcard(&address) => return Err(wildcard(&address)),
        None => {}
    }
    Ok((address, advertise))
}

/// Binds the cluster port, before the services start.
/// Returns the listener and the address to advertise.
pub async fn bind(
    conf: cluster_config::Reader<'_>,
    address: Option<&str>,
    advertise: Option<&str>,
) -> Result<(TcpListener, String)> {
    let (address, advertise) = addresses(conf, address, advertise)?;
    let listener = TcpListener::bind(&address)
        .await
        .map_err(|e| kj::failed!("cluster address {address}: {e}"))?;
    let bound = listener.local_addr().map_err(|e| kj::failed!("{e}"))?;
    let advertise = match advertise {
        Some(advertise) => with_bound_port(&advertise, bound.port()),
        // A host name that resolved to a wildcard.
        None if bound.ip().is_unspecified() => return Err(wildcard(&address)),
        None => {
            let advertise = bound.to_string();
            refuse_public(conf, &advertise)?;
            advertise
        }
    };
    Ok((listener, advertise))
}

/// `advertise` with a port of 0 replaced by `port`, the one bound; any other address as it is.
fn with_bound_port(advertise: &str, port: u16) -> String {
    match advertise.rsplit_once(':') {
        Some((host, "0")) => format!("{host}:{port}"),
        _ => advertise.to_owned(),
    }
}

/// Whether `address` is a wildcard IP address, `0.0.0.0` or `[::]` with a port.
fn is_wildcard(address: &str) -> bool {
    address
        .parse::<std::net::SocketAddr>()
        .is_ok_and(|a| a.ip().is_unspecified())
}

fn wildcard(address: &str) -> crate::Error {
    kj::failed!(
        "cluster address {address} is a wildcard, which peers cannot reach: set \
         cluster.advertise or --cluster-advertise"
    )
}

/// Fails for an `address` that is a public IP, unless the config allows it.
fn refuse_public(conf: cluster_config::Reader<'_>, address: &str) -> Result<()> {
    let Ok(ip) = address.parse::<std::net::SocketAddr>().map(|a| a.ip()) else {
        return Ok(());
    };
    if is_public(ip) && !conf.get_unsafe_public_address() {
        return Err(kj::failed!(
            "cluster address {ip} is public, and traffic between instances is not encrypted: \
             use a private network (a VPC, WireGuard, Tailscale), or set \
             cluster.unsafePublicAddress"
        ));
    }
    Ok(())
}

/// Whether `ip` is on a network others route: not loopback, private, link-local, shared
/// (100.64.0.0/10, which Tailscale uses), or a wildcard, which this cannot judge.
fn is_public(ip: std::net::IpAddr) -> bool {
    match ip {
        std::net::IpAddr::V4(v4) => {
            let [a, b, ..] = v4.octets();
            let shared = a == 100 && (64..128).contains(&b);
            let local = v4.is_loopback() || v4.is_private() || v4.is_link_local();
            !(local || shared || v4.is_unspecified())
        }
        std::net::IpAddr::V6(v6) => {
            let local = v6.is_loopback() || v6.is_unique_local() || v6.is_unicast_link_local();
            !(local || v6.is_unspecified())
        }
    }
}

/// Whether `node` has the form of an instance's id (`cluster::random_id`).
fn is_node_id(node: &str) -> bool {
    node.len() == 32 && node.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// The cluster key's MAC of some bytes (`Cluster::mac`).
type Mac<'a> = dyn Fn(&[u8]) -> std::io::Result<Vec<u8>> + 'a;

/// The MAC a CONNECT to instance `node` at `target` carries, at `ms` with `nonce`: a header seen
/// on the wire is refused by any other instance, at any other target, once used, or once stale.
///
/// An address outlives its instance. A peer that dials a dead leader's address reaches whatever
/// took the port since: another instance of the cluster, or of another cluster with the same key
/// and a bucket of its own, which would serve the object from that bucket's state.
fn connect_mac(
    mac: &Mac<'_>,
    node: &str,
    target: &str,
    ms: u64,
    nonce: &str,
) -> std::io::Result<Vec<u8>> {
    mac(format!("workerd cluster connect v2\n{node}\n{target}\n{ms}\n{nonce}").as_bytes())
}

/// The `AUTH_HEADER` of a CONNECT to instance `node` at `target`. `node` comes from a record in
/// the bucket: one that is no instance id is refused, so that the signed text has one reading.
fn connect_auth(
    mac: &Mac<'_>,
    node: &str,
    target: &str,
    ms: u64,
    nonce: &str,
) -> std::io::Result<String> {
    if !is_node_id(node) {
        return Err(std::io::Error::other(format!(
            "a peer's record in the bucket names {node:?}, which is not an instance id"
        )));
    }
    let tag = cluster::hex(&connect_mac(mac, node, target, ms, nonce)?);
    Ok(format!("{node}.{ms}.{nonce}.{tag}"))
}

/// Checks a CONNECT's `AUTH_HEADER` at instance `me`, which peers dial at `advertise`: its MAC,
/// that it is for `me`, its clock against `now`, and that its nonce is not in `nonces`, which
/// then holds it.
fn check_connect_auth(
    mac: &Mac<'_>,
    me: &str,
    advertise: &str,
    header: Option<&[u8]>,
    now: u64,
    nonces: &mut HashMap<String, u64>,
) -> Result<()> {
    let bad = || kj::failed!("cluster CONNECT without a valid {AUTH_HEADER}");
    let header = header
        .and_then(|h| std::str::from_utf8(h).ok())
        .ok_or_else(bad)?;
    let [node, ms, nonce, tag] = header.split('.').collect::<Vec<_>>()[..] else {
        return Err(bad());
    };
    if !is_node_id(node) {
        return Err(bad());
    }
    let ms: u64 = ms.parse().map_err(|_| bad())?;
    let tag = cluster::unhex(tag).ok_or_else(bad)?;
    let expected = connect_mac(mac, node, advertise, ms, nonce).map_err(|e| kj::failed!("{e}"))?;
    if !constant_time_eq(&expected, &tag) {
        return Err(bad());
    }
    if node != me {
        return Err(kj::failed!(
            "cluster CONNECT for instance {node}, which this one ({me}) is not"
        ));
    }
    if now.abs_diff(ms) > AUTH_WINDOW_MS {
        return Err(kj::failed!(
            "cluster CONNECT {}ms off this clock",
            now.abs_diff(ms)
        ));
    }
    nonces.retain(|_, t| now.abs_diff(*t) <= 2 * AUTH_WINDOW_MS);
    if nonces.insert(nonce.to_owned(), ms).is_some() {
        return Err(kj::failed!("cluster CONNECT replayed"));
    }
    Ok(())
}

/// How long a fenced instance waits for the line that says why before it exits, at most. A lease
/// fences seconds before a peer may take over (a quarter of that with a test's
/// `unsafeTimeDivisor` of 4).
const FENCE_LOG_WAIT: Duration = Duration::from_millis(200);
/// What a fenced instance keeps of the time its lease still holds, for its exit to be late by.
const FENCE_SLACK: Duration = Duration::from_millis(20);

/// How long a fenced instance whose lease holds for `remaining` more may wait for the line that
/// says why before it exits: `None` if it must exit at once, with no more of that line than
/// stderr takes without blocking.
fn fence_log_wait(remaining: Duration) -> Option<Duration> {
    let wait = remaining.checked_sub(FENCE_SLACK)?.min(FENCE_LOG_WAIT);
    (!wait.is_zero()).then_some(wait)
}

impl ClusterNode {
    /// Joins the cluster: the crate's state for `conf`, this instance at `address`.
    pub fn new(
        factory: Rc<Factory>,
        conf: cluster_config::Reader<'_>,
        address: String,
        storage_root: Option<PathBuf>,
    ) -> Result<Rc<Self>> {
        let options = conf.get_bucket_options().map_err(|e| capnp(&e))?;
        let divisor = conf.get_unsafe_time_divisor();
        let Some(timing) = Timing::divided(divisor.into()) else {
            return Err(kj::failed!(
                "cluster: unsafeTimeDivisor {divisor} rounds a lease time down to 0 ms"
            ));
        };
        let setup = cluster::Setup {
            url: text(conf.get_bucket())?,
            options: options.iter().map(text).collect::<Result<_>>()?,
            node: cluster::random_id(),
            address: address.clone(),
            timing,
            key: text(conf.get_key())?.into_bytes(),
        };
        // Called on the lease thread, whatever the loop thread is doing. Peers may take this
        // instance's objects over once its lease lapses, so it stops serving first: at once,
        // without the destructors that would wait for the loop. The reason's line may block (on
        // a stalled pipe, or a lock of the logger's), so the exit is armed before it is written,
        // for while the lease still holds. With no time for that, the line goes to stderr as far
        // as a write that does not block takes it.
        let fence = Box::new(|reason: String, remaining: Duration| {
            let message = format!("leaving the cluster: {reason}");
            let Some(wait) = fence_log_wait(remaining) else {
                crate::log::fatal_nonblocking(&message);
                ffi::cli_exit(1);
                return;
            };
            let armed = std::thread::Builder::new()
                .name("cluster-fence".into())
                .spawn(move || {
                    std::thread::sleep(wait);
                    ffi::cli_exit(1);
                });
            if armed.is_ok() {
                crate::log::fatal(&message);
            } else {
                crate::log::fatal_nonblocking(&message);
            }
            ffi::cli_exit(1);
        });
        let cluster = Cluster::new(setup, fence, crate::log::within_thread())
            .map_err(|e| kj::failed!("cluster: {e}"))?;
        let budget = Budget {
            stop_ms: conf.get_stop_timeout_ms().into(),
            accept_ms: GRACE_MS / u64::from(divisor),
        };
        let beat = Duration::from_millis(timing.interval_ms);
        let shared = Arc::new(SharedClusterNode {
            shared: cluster.shared(),
            time_divisor: divisor.into(),
            budget,
            beat,
            deadlines: OnceLock::new(),
            handoff_slots: Arc::new(Semaphore::new(HANDOFFS_AT_ONCE)),
            handing_off: Mutex::new(HashSet::new()),
            handing_off_ver: watch::channel(0).0,
        });
        Ok(Self::from_parts(
            cluster,
            shared,
            factory,
            address,
            None,
            true,
            storage_root,
        ))
    }

    /// Builds a worker-local `ClusterNode` from the coordinator's shared handle.
    ///
    /// Shares the lease, peer table, draining deadlines, handoff concurrency limits, and handoff
    /// set while keeping per-thread bucket, leadership, WAL capture, and idle-expiring peer RPC
    /// state.
    pub fn for_worker(factory: Rc<Factory>, shared: Arc<SharedClusterNode>) -> Result<Rc<Self>> {
        let cluster = shared
            .shared
            .open_worker()
            .map_err(|e| kj::failed!("cluster: {e}"))?;
        let advertise = shared.shared.address().to_owned();
        Ok(Self::from_parts(
            cluster,
            shared,
            factory,
            advertise,
            Some(SHARD_PEER_SESSION_IDLE_TIMEOUT),
            false,
            None,
        ))
    }

    fn from_parts(
        cluster: Rc<Cluster>,
        shared: Arc<SharedClusterNode>,
        factory: Rc<Factory>,
        advertise: String,
        peer_session_idle: Option<Duration>,
        owns_system_alarms: bool,
        storage_root: Option<PathBuf>,
    ) -> Rc<Self> {
        let divisor_u32 = u32::try_from(shared.time_divisor.max(1)).unwrap_or(u32::MAX);
        let system_alarms = owns_system_alarms.then(|| {
            SystemAlarms::new(
                Rc::clone(&cluster),
                Rc::clone(&factory),
                shared.time_divisor,
                storage_root,
            )
        });
        let node = Rc::new(Self {
            cluster,
            shared,
            factory,
            sessions: Rc::default(),
            peer_session_idle,
            advertise,
            nonces: RefCell::default(),
            namespaces: RefCell::default(),
            alarms_interval: ALARMS_INTERVAL / divisor_u32,
            system_alarms,
            peer_requests: Rc::default(),
            peer_sessions: Rc::default(),
            refusing_peers: Rc::default(),
            ready: Cell::new(false),
            leave_wait_ms: Cell::new(0),
            caches: RefCell::default(),
            watched: Cell::new(false),
        });
        if let Some(system) = &node.system_alarms {
            system.attach_node(Rc::downgrade(&node));
        }
        node
    }

    /// `unsafeTimeDivisor`: what the lease's times are divided by.
    pub fn time_divisor(&self) -> u64 {
        self.shared.time_divisor
    }

    /// Thread-safe handle for sharing this node's cluster identity and lease with worker threads.
    pub fn shared(&self) -> Arc<SharedClusterNode> {
        Arc::clone(&self.shared)
    }

    /// Process-wide concurrency limit for actor handoffs across all worker threads.
    pub fn handoff_slots(&self) -> &Arc<Semaphore> {
        self.shared.handoff_slots()
    }

    /// Marks the instance as taking traffic, as far as its listeners go, until the guard is
    /// dropped.
    ///
    /// The first time, the lease thread starts watching this thread's event loop
    /// (`Cluster::watch`). Not before: linking runs in turns as long as itself.
    pub fn ready(self: &Rc<Self>) -> Ready {
        if !self.watched.replace(true) {
            // The loop beats once a round while it sleeps. A loop that cannot be watched serves
            // on, and says that it does; what stops it from being watched lasts, so it is not
            // tried again.
            match kj_rs_tokio::watch_progress(self.shared.beat) {
                Ok(progress) => self.cluster.watch(Box::new(move || progress.count())),
                Err(e) => tracing::warn!(
                    "cluster: the lease thread cannot watch the event loop, so a loop that makes \
                     no progress will not fence this node: {e}"
                ),
            }
        }
        self.ready.set(true);
        Ready(Rc::clone(self))
    }

    /// Starts draining: this instance claims nothing more, and its stop's deadlines run from now.
    pub fn start_draining(&self) -> Deadlines {
        let now = Instant::now();
        let at = |ms| now + Duration::from_millis(ms);
        let budget = self.shared.budget;
        let deadlines = Deadlines {
            in_flight: at(budget.in_flight_ms()),
            handoff: at(budget.handoff_ms()),
            release: at(budget.release_ms()),
            leave: at(self.leave_wait_ms.get()),
            grace: at(budget.grace_ms()),
            connections: at(budget.connections_ms()),
            stop: at(budget.stop_ms),
        };
        let _ = self.shared.deadlines.set(deadlines);
        self.cluster.start_draining();
        let cluster = Rc::clone(&self.cluster);
        self.factory
            .spawn_detached(async move { cluster.announce_draining().await });
        deadlines
    }

    /// Hands off an object this draining instance leads at `epoch` but does not run, once it is
    /// at rest here, unless the handoff's deadline passes first. Answers whether it was released;
    /// one that was not is abandoned (`Cluster::abandon_actor`).
    pub async fn release(&self, namespace: &str, actor: &str, epoch: u64) -> bool {
        let Some(deadlines) = self.shared.deadlines() else {
            return false;
        };
        let release = self.cluster.release_actor(namespace, actor, epoch);
        let released = match tokio::time::timeout_at(deadlines.handoff, release).await {
            Ok(Ok(released)) => released,
            Ok(Err(e)) => {
                tracing::warn!("cluster: handing off {namespace}/{actor}: {e}");
                false
            }
            Err(_) => false,
        };
        if !released {
            self.cluster.abandon_actor(namespace, actor);
        }
        released
    }

    /// When a relay of a peer's request that waited here for its object's handoff must start by,
    /// once this instance stops; none before. A relay still in flight at `handed_off_relay_cutoff`
    /// is cut off as a call that may have run, however long the new owner takes to take the
    /// object over. So it relays only while the call has the time work in flight on an object
    /// being handed off has had, until the `in_flight` deadline; from then on it answers `moved`,
    /// and the peer's caller may send the request where the object went itself.
    pub fn handed_off_relay_deadline(&self) -> Option<Instant> {
        self.shared.deadlines().map(|deadlines| deadlines.in_flight)
    }

    /// When a relay of a peer's request that waited here for its object's handoff is cut off,
    /// once this instance stops; none before: the connections deadline, after which it exits with
    /// the requests it still serves.
    pub fn handed_off_relay_cutoff(&self) -> Option<Instant> {
        self.shared
            .deadlines()
            .map(|deadlines| deadlines.connections)
    }

    /// Starts a request a peer makes here, or the debug port: counted on the peer's `session`,
    /// or else on this instance, until the guard is dropped. Once this instance stops its peers'
    /// sessions it answers a peer's `moved` instead, before anything runs, and the peer sends the
    /// request where the object runs now. The debug port's requests are served as before.
    pub fn peer_request(&self, session: Option<&Rc<Count>>) -> Result<Counted> {
        match session {
            Some(_) if self.refusing_peers.is_set() => Err(moved("this instance is stopping")),
            Some(session) => Ok(session.add()),
            None => Ok(self.peer_requests.add()),
        }
    }

    /// Ends its peers' sessions, once it serves nothing else. It starts none of their requests
    /// from now on, and closes each session once the requests it started on it have ended: the
    /// peer reads `moved` as its reason, which fails every call it still has out on the session,
    /// none of which started here, as `moved` too, so it sends them again where the objects run
    /// now. Resolves once every session has closed, and the debug port's requests have ended.
    pub async fn stop_peer_sessions(&self) {
        self.refusing_peers.set();
        futures::join!(self.peer_requests.none(), self.peer_sessions.none());
    }

    pub fn add_namespace(&self, unique_key: &str, namespace: Weak<ActorNamespace>) {
        let hash = cluster::namespace_hash(unique_key);
        self.namespaces.borrow_mut().insert(hash, namespace);
    }

    /// Sorted, deduplicated `namespace_hash` values of the clustered Durable Object and Workflow
    /// namespaces registered on this node.
    pub fn configured_namespaces(&self) -> Vec<String> {
        let mut namespaces: Vec<String> = self
            .namespaces
            .borrow()
            .iter()
            .filter(|(_, ns)| ns.upgrade().is_some())
            .map(|(hash, _)| hash.clone())
            .collect();
        namespaces.sort();
        namespaces
    }

    /// Updates this instance's configured namespaces and wakes the lease loop to publish them so
    /// the System DO alarm index only sends it wakes for namespaces it serves.
    pub fn publish_namespaces(&self) {
        let namespaces = self.configured_namespaces();
        self.cluster.publish_namespaces(namespaces);
    }

    #[cfg(test)]
    pub(crate) fn namespace(&self, unique_key: &str) -> Option<Rc<ActorNamespace>> {
        let hash = cluster::namespace_hash(unique_key);
        self.namespaces.borrow().get(&hash).and_then(Weak::upgrade)
    }

    pub fn mark_handing_off(&self, object: String) {
        self.shared.mark_handing_off(object);
    }

    pub fn unmark_handing_off(&self, object: &str) {
        self.shared.unmark_handing_off(object);
    }

    /// Subscribes to updates whenever another shard marks an object as handing off.
    pub fn watch_handing_off(&self) -> watch::Receiver<u64> {
        self.shared.watch_handing_off()
    }

    /// Whether this instance is handing off `object`, named `<namespace hash>/<root key>`.
    pub fn hands_off(&self, object: &str) -> bool {
        if self.shared.is_handing_off(object) {
            return true;
        }
        let Some((hash, key)) = object.split_once('/') else {
            return false;
        };
        let namespace = self.namespaces.borrow().get(hash).and_then(Weak::upgrade);
        namespace.is_some_and(|namespace| namespace.hands_off(key))
    }

    pub(crate) fn system_alarms(&self) -> Option<Rc<SystemAlarms>> {
        self.system_alarms.as_ref().map(Rc::clone)
    }

    pub(crate) fn spawn_detached(&self, fut: impl Future<Output = ()> + 'static) {
        self.factory.spawn_detached(fut);
    }

    /// Indexes a Durable Object's alarm (or clears it when `at_ms` is `None`) in
    /// the cluster's System DO alarm index.
    pub(crate) async fn arm_alarm(
        &self,
        unique_key: &str,
        actor: &str,
        epoch: u64,
        seq: u64,
        name: Option<&[u8]>,
        at_ms: Option<u64>,
    ) -> Result<()> {
        let Some(system) = &self.system_alarms else {
            return Err(kj::failed!(
                "System DO alarm index is only available on the coordinator node"
            ));
        };
        let ns_hash = cluster::namespace_hash(unique_key);
        system.arm(&ns_hash, actor, epoch, seq, name, at_ms).await
    }

    /// Reconciles an alarm observed when opening a Durable Object in the
    /// cluster's System DO alarm index.
    pub(crate) async fn opened_alarm(
        &self,
        unique_key: &str,
        actor: &str,
        epoch: u64,
        name: Option<&[u8]>,
        at_ms: u64,
    ) -> Result<()> {
        let Some(system) = &self.system_alarms else {
            return Err(kj::failed!(
                "System DO alarm index is only available on the coordinator node"
            ));
        };
        let ns_hash = cluster::namespace_hash(unique_key);
        system.opened(&ns_hash, actor, epoch, name, at_ms).await
    }

    /// Forwards a 1-hop fire-and-forget wake hint to `leader` when an alarm
    /// triggered here discovers the object is led on another live node.
    pub(crate) async fn forward_alarm_wake(
        &self,
        unique_key: &str,
        actor: &str,
        name: Option<&[u8]>,
        due_ms: u64,
        leader: &str,
    ) {
        let Some(system) = &self.system_alarms else {
            return;
        };
        let ns_hash = cluster::namespace_hash(unique_key);
        system
            .forward_wake(&ns_hash, actor, name, due_ms, leader)
            .await;
    }

    /// Gracefully hands off the System DO alarm index during `SIGTERM` drain,
    /// after user Durable Objects have finished handing off. Reserves a bounded
    /// window up to `deadlines.stop` so an exhausted user-DO handoff budget
    /// cannot skip releasing `system/alarms/leader.json`.
    pub async fn hand_off_system_alarms(&self, deadlines: Deadlines) -> bool {
        let Some(system) = &self.system_alarms else {
            return true;
        };
        let min_budget = Instant::now() + Duration::from_secs(2);
        let deadline = deadlines.handoff.max(min_budget.min(deadlines.stop));
        system.hand_off(deadline).await
    }

    /// Schedules a local fire-and-forget wake hint for `wake`. Returns `Ok(true)`
    /// if the namespace is served here, `Ok(false)` if not served or broken.
    pub(crate) fn schedule_local_wake(&self, wake: &cluster::AlarmWake) -> Result<bool> {
        let namespace = self
            .namespaces
            .borrow()
            .get(&wake.namespace)
            .and_then(Weak::upgrade);
        let Some(namespace) = namespace else {
            return Ok(false);
        };
        if namespace.is_broken() {
            return Ok(false);
        }
        let name = cluster::decode_alarm_name(wake.name_b64.as_deref())
            .map_err(|e| kj::failed!("invalid alarm wake name_b64: {e}"))?;
        if wake.hops >= 1
            && let Some(system) = &self.system_alarms
        {
            system.mark_no_forward(&wake.namespace, &wake.actor);
        }
        namespace.wake_alarm(&wake.actor, name.as_deref(), wake.due_ms)?;
        Ok(true)
    }

    /// Handles an incoming System DO alarm `mutate` RPC from a peer.
    async fn handle_system_alarm_mutate(&self, mutation: cluster::AlarmMutation) -> MutateOutcome {
        let Some(system) = &self.system_alarms else {
            return MutateOutcome::Moved;
        };
        system.handle_remote_mutate(mutation).await
    }

    /// Runs the cluster's System DO alarm loop (monitoring leadership and, when
    /// leading, dispatching fire-and-forget wakes for due alarms). Never returns.
    pub async fn alarms_loop(self: &Rc<Self>) {
        SystemAlarms::run_loop(Rc::clone(self), self.alarms_interval).await;
    }

    /// Where a request for Durable Object `actor` of `namespace` should run.
    /// If this instance leads the object, or claims it now, the result is
    /// `Leader::Here` with the leadership epoch. Otherwise it is
    /// `Leader::Remote`: a stub, over the session to the instance that leads
    /// the object, for the object as class `class` of worker `service`.
    pub async fn route(
        &self,
        namespace: &str,
        service: &str,
        class: &str,
        actor: &str,
        name: Option<&[u8]>,
    ) -> Result<Leader> {
        let now = cluster::now_ms();
        let route = self
            .cluster
            .acquire_or_route(namespace, actor, now)
            .await
            .map_err(|e| match e {
                cluster::Error::NotHere(_) => moved(&format!("{namespace}/{actor}: {e}")),
                e => kj::disconnected!("{namespace}/{actor}: {e}"),
            })?;
        let (node, address, stale) = match route {
            Route::Led(epoch) => return Ok(Leader::Here(epoch)),
            Route::Releasing(epoch) => return Ok(Leader::Releasing(epoch)),
            Route::Remote {
                node,
                address,
                stale,
            } => (node, address, stale),
        };
        if stale {
            let cluster = Rc::clone(&self.cluster);
            let (namespace, actor) = (namespace.to_owned(), actor.to_owned());
            self.factory.spawn_detached(async move {
                let _ = cluster.refresh_route(&namespace, &actor, now).await;
            });
        }
        let session = self.session(&node, &address).await.map_err(|e| {
            // Unreachable: its own record, not the listing, tells whether it still leads the
            // object (`forget_route`).
            self.cluster.forget_route(namespace, actor, &node);
            kj::disconnected!("{namespace}/{actor} on {node}: {e}")
        })?;
        // A channel per stub, so a stub stays with the instance it reached.
        let connection = RpcConnection {
            client: ffi::rpc_client_debug_actor(
                &session.client,
                service,
                class,
                actor,
                name.into(),
            )?,
            down: Rc::clone(&session.down),
        };
        Ok(Leader::Remote(Rc::new(connection), node))
    }

    /// Service `service` on node `node`, over this instance's session to it: an HTTP channel to
    /// what that node's config names so (`WorkerdDebugPort.getEntrypoint`). Fails at once for a
    /// node the listing does not have live, and for one that cannot be reached; its requests
    /// fail as soon as the session does.
    pub async fn peer_service(&self, node: &str, service: &str) -> Result<Rc<dyn Channel>> {
        let address = self
            .cluster
            .address(node, cluster::now_ms())
            .ok_or_else(|| kj::disconnected!("cluster node {node} is not live"))?;
        let session = self
            .session(node, &address)
            .await
            .map_err(|e| kj::disconnected!("cluster node {node}: {e}"))?;
        Ok(Rc::new(PeerService(Rc::new(RpcConnection {
            client: ffi::rpc_client_debug_entrypoint(&session.client, service)?,
            down: Rc::clone(&session.down),
        }))))
    }

    /// The internal System DO alarm endpoint on peer `node` at `address`, over this instance's
    /// authenticated CONNECT session to it (`WorkerdDebugPort.getEntrypoint`).
    pub(crate) async fn peer_alarm_service(
        &self,
        node: &str,
        address: &str,
    ) -> Result<Rc<dyn Channel>> {
        let session = self
            .session(node, address)
            .await
            .map_err(|e| kj::disconnected!("cluster node {node}: {e}"))?;
        Ok(Rc::new(PeerService(Rc::new(RpcConnection {
            client: ffi::rpc_client_debug_system_alarms(&session.client)?,
            down: Rc::clone(&session.down),
        }))))
    }

    /// Channel served over authenticated peer CONNECT sessions for internal System DO alarm
    /// `mutate` and `wake` RPCs (`ServerHandle::resolve_peer_entrypoint`).
    pub(crate) fn system_alarms_channel(self: &Rc<Self>) -> Rc<dyn Channel> {
        Rc::new(SystemAlarmsChannel {
            node: Rc::clone(self),
        })
    }

    /// The session to instance `node` at `address`: the open one, the one
    /// being dialed, or a new one.
    async fn session(&self, node: &str, address: &str) -> std::io::Result<Rc<RpcConnection>> {
        let dial = |node: &str, address: &str| self.dial(node, address);
        let cached = self
            .sessions
            .get(node, address, dial)
            .await
            .map_err(std::io::Error::other)?;
        cached.last_used.set(Instant::now());
        Ok(Rc::clone(&cached.conn))
    }

    fn dial(&self, node: &str, address: &str) -> Dial<Rc<CachedSession>> {
        let cluster = Rc::clone(&self.cluster);
        let factory = Rc::clone(&self.factory);
        let sessions = Rc::clone(&self.sessions);
        let peer_session_idle = self.peer_session_idle;
        let (node, address) = (node.to_owned(), address.to_owned());
        async move {
            // A stalled peer accepts the connection and never answers.
            let tunnel = tokio::time::timeout(TUNNEL_TIMEOUT, tunnel(&cluster, &node, &address));
            let stream = tunnel
                .await
                .map_err(|_| "no answer to CONNECT".to_owned())?
                .map_err(|e| e.to_string())?;
            let session = Rc::new(CachedSession {
                conn: Rc::new(RpcConnection {
                    client: ffi::new_rpc_client(factory.raw(), Dialed::from(stream).into_kj()),
                    down: Rc::default(),
                }),
                last_used: Cell::new(Instant::now()),
            });
            let watched = Rc::clone(&session);
            factory.spawn_detached(watch_peer_session(
                watched,
                sessions,
                node,
                address,
                peer_session_idle,
            ));
            Ok(session)
        }
        .boxed_local()
    }
}

/// Watches an outbound peer RPC session until it disconnects or (on shard threads) stays idle past
/// `idle_timeout` with no live child stubs referencing it.
async fn watch_peer_session(
    watched: Rc<CachedSession>,
    sessions: Rc<Sessions<Rc<CachedSession>>>,
    node: String,
    address: String,
    idle_timeout: Option<Duration>,
) {
    let mut disconnect = std::pin::pin!(ffi::rpc_client_on_disconnect(&watched.conn.client));
    loop {
        let Some(idle) = idle_timeout else {
            let _ = disconnect.as_mut().await;
            watched.conn.down.set(true);
            sessions.forget(&node, &address, |s| Rc::ptr_eq(s, &watched));
            break;
        };
        let deadline = watched.last_used.get() + idle;
        let sleep = std::pin::pin!(tokio::time::sleep_until(deadline));
        match futures::future::select(disconnect.as_mut(), sleep).await {
            Either::Left(_) => {
                watched.conn.down.set(true);
                sessions.forget(&node, &address, |s| Rc::ptr_eq(s, &watched));
                break;
            }
            Either::Right(_) => {
                let now = Instant::now();
                // Every live `Leader::Remote` and `PeerService` holds an `Rc` clone of
                // `watched.conn.down`, so a strong count of 1 proves no stub uses this session.
                if Rc::strong_count(&watched.conn.down) == 1
                    && now >= watched.last_used.get() + idle
                {
                    sessions.forget(&node, &address, |s| Rc::ptr_eq(s, &watched));
                    break;
                }
                if now >= watched.last_used.get() + idle {
                    watched.last_used.set(now);
                }
            }
        }
    }
}

/// A tunnel to instance `node` at `address`, refused by anything else there.
async fn tunnel(cluster: &Cluster, node: &str, address: &str) -> std::io::Result<TcpStream> {
    let mut stream = TcpStream::connect(address).await?;
    stream.set_nodelay(true)?;
    let ms = cluster::now_ms();
    let nonce = cluster::random_id();
    let auth = connect_auth(&|data| cluster.mac(data), node, address, ms, &nonce)?;
    let auth = format!("{AUTH_HEADER}: {auth}");
    let request = format!("CONNECT cluster:1 HTTP/1.1\r\nhost: cluster:1\r\n{auth}\r\n\r\n");
    stream.write_all(request.as_bytes()).await?;
    // The response head, read a byte at a time so that nothing past it is consumed.
    let mut head = Vec::new();
    while !head.ends_with(b"\r\n\r\n") {
        if head.len() > 4096 {
            return Err(std::io::Error::other("response head too long"));
        }
        head.push(stream.read_u8().await?);
    }
    if !head.starts_with(b"HTTP/1.1 200") {
        let status = String::from_utf8_lossy(head.split(|&b| b == b'\r').next().unwrap_or(&[]));
        return Err(std::io::Error::other(format!("refused: {status}")));
    }
    Ok(stream)
}

/// A service on a peer (`ClusterNode::peer_service`).
struct PeerService(Rc<RpcConnection>);

impl Channel for PeerService {
    fn start_request(&self, metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Ok(attach(self.0.start_request(metadata), Rc::clone(&self.0)))
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable("A peer's service"))
    }
}

/// A service here that a peer's session reaches (`ServerHandle::resolve_peer_entrypoint`): each
/// request is counted on the session, and refused once this instance stops its peers' sessions.
pub(crate) struct SessionService {
    pub(crate) node: Rc<ClusterNode>,
    pub(crate) session: Rc<Count>,
    pub(crate) service: Rc<dyn Channel>,
}

impl Channel for SessionService {
    fn start_request(&self, metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        let counted = self.node.peer_request(Some(&self.session))?;
        Ok(attach(self.service.start_request(metadata)?, counted))
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable("A peer's service"))
    }
}

/// Where a Durable Object runs, for a request about to start on it: here at
/// an epoch, or on the node named.
pub enum Leader {
    Here(u64),
    Remote(Rc<RpcConnection>, String),
    /// Here at the epoch, as this instance drains: it is handed off (`ClusterNode::release`),
    /// not served.
    Releasing(u64),
}

/// "Moved, not started": the answer of an instance that does not serve a Durable Object.
///
/// It is given before anything runs. It is a disconnect, which the application sees as
/// retryable, and its details tell it from one: the caller may send the request again to
/// whichever instance serves the object now.
pub fn moved(description: &str) -> crate::Error {
    kj::disconnected!("{description}")
        .with_details(moved_detail_ids().map(|id| (id, vec![])).to_vec())
}

/// The details that make a failure a `moved` answer, all of which it carries.
fn moved_detail_ids() -> [u64; 2] {
    [
        ffi::request_not_delivered_detail_id(),
        ffi::actor_predecessor_rejected_detail_id(),
    ]
}

/// `error`, marked as a failure before the request reached the object: it may be sent again.
pub fn not_delivered(error: crate::Error) -> crate::Error {
    let mut details = error.details().cloned().unwrap_or_default();
    if details
        .iter()
        .any(|(id, _)| *id == ffi::request_not_delivered_detail_id())
    {
        return error;
    }
    details.push((ffi::request_not_delivered_detail_id(), vec![]));
    error.with_details(details)
}

/// Whether `error` is a `moved` answer.
pub fn is_moved(error: &crate::Error) -> bool {
    let has = |id| {
        error
            .details()
            .is_some_and(|d| d.iter().any(|(k, _)| *k == id))
    };
    moved_detail_ids().into_iter().all(has)
}

/// Whether `error`, a failure that C++ owns, is a `moved` answer.
pub fn is_moved_exception(error: &KjException) -> bool {
    moved_detail_ids()
        .into_iter()
        .all(|id| error.detail(id).is_some())
}

impl RpcConnection {
    /// Whether its session disconnected.
    pub fn is_down(&self) -> bool {
        self.down.get()
    }

    /// Starts a request on the remote leader; the caller keeps the session alive with it.
    pub fn start_request(
        &self,
        metadata: KjOwn<ffi::RequestMetadata>,
    ) -> KjOwn<ffi::WorkerInterface> {
        ffi::rpc_client_start_request(&self.client, metadata)
    }
}

// =====================================================================================
// The port

/// Serves the cluster port until the server is dropped.
pub async fn serve(listener: TcpListener, node: Rc<ClusterNode>) {
    let settings = Rc::new(ServerSettings::default());
    let shutdown = Rc::new(Shutdown::new());
    loop {
        let Ok((stream, _)) = listener.accept().await else {
            continue;
        };
        let _ = stream.set_nodelay(true);
        let hangup = kj_rs_io::when_write_disconnected(&stream)
            .err_into()
            .boxed();
        let handler: Rc<dyn Handler> = Rc::new(PeerConnection {
            node: Rc::clone(&node),
        });
        let (settings, shutdown) = (Rc::clone(&settings), Rc::clone(&shutdown));
        let factory = Rc::clone(&node.factory);
        node.factory.spawn_detached(async move {
            let table = header_table(&factory);
            if let Err(e) = kj_hyper::server::serve_connection(
                stream, hangup, table, settings, handler, &shutdown,
            )
            .await
            {
                tracing::warn!("cluster connection failed: {}", e.description());
            }
        });
    }
}

struct PeerConnection {
    node: Rc<ClusterNode>,
}

impl PeerConnection {
    /// Checks a CONNECT's `AUTH_HEADER` (`check_connect_auth`).
    fn verify(&self, header: Option<&[u8]>) -> Result<()> {
        let node = &self.node;
        check_connect_auth(
            &|data| node.cluster.mac(data),
            node.cluster.node(),
            &node.advertise,
            header,
            cluster::now_ms(),
            &mut node.nonces.borrow_mut(),
        )
    }
}

/// Reads up to `limit` bytes from `body`. Returns `Ok(None)` if the body
/// exceeds `limit`.
async fn read_bounded_body(
    mut body: Pin<&mut AsyncInputStream>,
    limit: usize,
) -> Result<Option<Vec<u8>>> {
    let mut buf = Vec::new();
    let mut chunk = [0u8; 4096];
    loop {
        let read = body.as_mut().try_read(&mut chunk, 1).await?;
        if read == 0 {
            return Ok(Some(buf));
        }
        if buf.len() + read > limit {
            return Ok(None);
        }
        buf.extend_from_slice(&chunk[..read]);
    }
}

/// Channel for internal System DO alarm `mutate` and `wake` RPCs over an
/// authenticated peer CONNECT session (`ServerHandle::resolve_peer_entrypoint`).
struct SystemAlarmsChannel {
    node: Rc<ClusterNode>,
}

impl Channel for SystemAlarmsChannel {
    fn start_request(&self, _metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Ok(SystemAlarmsRequest {
            node: Rc::clone(&self.node),
        }
        .into_kj())
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable("System DO alarm service"))
    }
}

struct SystemAlarmsRequest {
    node: Rc<ClusterNode>,
}

impl SystemAlarmsRequest {
    async fn serve(
        &self,
        method: Method,
        url: &[u8],
        body: Pin<&mut AsyncInputStream>,
        response: ServiceResponse<'_>,
    ) -> Result<()> {
        let headers = Headers::new(header_table(&self.node.factory));
        if method != Method::POST || (url != MUTATE_URL.as_bytes() && url != WAKE_URL.as_bytes()) {
            return send_error(response, 404, "Not Found", &headers).await;
        }
        let is_mutate = url == MUTATE_URL.as_bytes();
        if !is_mutate && self.node.cluster.is_draining() {
            return send_error(response, 503, "Service Unavailable", &headers).await;
        }
        let bytes =
            match tokio::time::timeout(PEER_RPC_TIMEOUT, read_bounded_body(body, MAX_ALARM_BODY))
                .await
            {
                Ok(Ok(Some(bytes))) => bytes,
                Ok(Ok(None)) => {
                    return send_error(response, 413, "Payload Too Large", &headers).await;
                }
                Ok(Err(e)) => return Err(e),
                Err(_) => {
                    return send_error(response, 408, "Request Timeout", &headers).await;
                }
            };
        if is_mutate {
            let Ok(mutation) = serde_json::from_slice::<cluster::AlarmMutation>(&bytes) else {
                return send_error(response, 400, "Bad Request", &headers).await;
            };
            return match self.node.handle_system_alarm_mutate(mutation).await {
                MutateOutcome::Ok => send_error(response, 200, "OK", &headers).await,
                MutateOutcome::Moved => send_error(response, 409, "Conflict", &headers).await,
                MutateOutcome::BadRequest(msg) => {
                    tracing::warn!("cluster {MUTATE_URL} bad request: {msg}");
                    send_error(response, 400, "Bad Request", &headers).await
                }
                MutateOutcome::Error(msg) => {
                    tracing::warn!("cluster {MUTATE_URL} failed: {msg}");
                    send_error(response, 500, "Internal Server Error", &headers).await
                }
            };
        }
        let Ok(wake) = serde_json::from_slice::<cluster::AlarmWake>(&bytes) else {
            return send_error(response, 400, "Bad Request", &headers).await;
        };
        if wake.hops > 1 {
            return send_error(response, 400, "Bad Request", &headers).await;
        }
        if cluster::decode_alarm_name(wake.name_b64.as_deref()).is_err() {
            return send_error(response, 400, "Bad Request", &headers).await;
        }
        match self.node.schedule_local_wake(&wake) {
            Ok(true) => send_error(response, 200, "OK", &headers).await,
            Ok(false) => send_error(response, 404, "Not Found", &headers).await,
            Err(e) => {
                tracing::warn!("cluster {WAKE_URL} failed: {}", e.description());
                send_error(response, 500, "Internal Server Error", &headers).await
            }
        }
    }
}

#[async_trait::async_trait(?Send)]
impl Service for SystemAlarmsRequest {
    async fn request<'a>(
        &'a mut self,
        method: Method,
        url: &'a [u8],
        _headers: HeadersRef<'a>,
        body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult {
        Ok(self.serve(method, url, body, response).await?)
    }

    async fn connect<'a>(
        &'a mut self,
        _host: &'a [u8],
        _headers: HeadersRef<'a>,
        _connection: Pin<&'a mut AsyncIoStream>,
        _response: ConnectResponse<'a>,
        _settings: ConnectSettings<'a>,
    ) -> ServiceResult {
        Err(unsupported("System DO alarm service").into())
    }
}

#[async_trait::async_trait(?Send)]
impl Interface for SystemAlarmsRequest {
    async fn run_scheduled(
        &mut self,
        _time: &SystemTime,
        _cron: &str,
    ) -> worker::Result<ScheduledResult> {
        Err(unsupported("System DO alarm service").into())
    }

    async fn run_alarm(
        &mut self,
        _time: &SystemTime,
        _retry_count: u32,
    ) -> worker::Result<AlarmResult> {
        Err(unsupported("System DO alarm service").into())
    }
}

#[async_trait::async_trait(?Send)]
impl Handler for PeerConnection {
    async fn request<'a>(
        &'a self,
        method: Method,
        url: &'a [u8],
        _headers: HeadersRef<'a>,
        _body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> Result<()> {
        let headers = Headers::new(header_table(&self.node.factory));
        if method == Method::GET && url == b"/ready" {
            // Ready to take traffic: serving and not told to stop, a member of the cluster, not
            // draining.
            let cluster = &self.node.cluster;
            return if self.node.ready.get() && cluster.lease_holds() && !cluster.is_draining() {
                send_error(response, 200, "OK", &headers).await
            } else {
                send_error(response, 503, "Service Unavailable", &headers).await
            };
        }
        send_error(response, 404, "Not Found", &headers).await
    }

    async fn connect<'a>(
        &'a self,
        _host: &'a [u8],
        headers: HeadersRef<'a>,
        connect: Connect,
    ) -> Result<()> {
        let table = header_table(&self.node.factory);
        let empty = Headers::new(table);
        if let Err(e) = self.verify(headers.get_by_name(AUTH_HEADER)) {
            tracing::warn!("cluster CONNECT refused: {}", e.description());
            connect.reject(403, "Forbidden", HeadersRef::from(&empty), Some(0))?;
            return Ok(());
        }
        let node = &self.node;
        // A stopping instance's sessions close (`ClusterNode::stop_peer_sessions`). Refused, the
        // peer sends its requests elsewhere: none were sent.
        if node.refusing_peers.is_set() {
            let headers = HeadersRef::from(&empty);
            connect.reject(503, "Service Unavailable", headers, Some(0))?;
            return Ok(());
        }
        let _open = node.peer_sessions.add();
        let tunnel = connect.accept(200, "OK", HeadersRef::from(&empty))?;
        let requests = Rc::<Count>::default();
        let session = Box::new(PeerSession {
            requests: Rc::clone(&requests),
        });
        // Closes once the instance stops its peers' sessions and no request started on this one
        // is in flight.
        let refusing = Rc::clone(&node.refusing_peers);
        let closing = Box::new(ResultTask::new(async move {
            refusing.wait().await;
            requests.none().await;
            Err(moved("this instance stopped"))
        }));
        // A peer holds the cluster key, so it reaches the clustered objects here.
        let factory = node.factory.raw();
        Ok(ffi::factory_accept_cluster_peer(factory, tunnel.into_kj(), session, closing).await?)
    }
}

fn constant_time_eq(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b).fold(0, |acc, (x, y)| acc | (x ^ y)) == 0
}

fn text(reader: capnp::Result<capnp::text::Reader<'_>>) -> Result<String> {
    reader
        .map_err(|e| capnp(&e))?
        .to_string()
        .map_err(|e| kj::failed!("{e}"))
}

fn capnp(e: &capnp::Error) -> crate::Error {
    kj::failed!("{e}")
}

/// A session a peer has open here: the requests started on it, each counted until it ends.
pub struct PeerSession {
    pub(crate) requests: Rc<Count>,
}

/// A Rust future C++ awaits (`result_task_run`), or `None` when the operation already completed
/// synchronously (`ResultTask::ready()`).
pub struct ResultTask(pub Option<LocalBoxFuture<'static, Result<()>>>);

impl ResultTask {
    #[must_use]
    pub fn new(fut: impl Future<Output = Result<()>> + 'static) -> Self {
        Self(Some(Box::pin(fut)))
    }

    #[must_use]
    pub fn ready() -> Self {
        Self(None)
    }

    #[must_use]
    pub fn is_ready(&self) -> bool {
        self.0.is_none()
    }
}

pub async fn result_task_run(task: Box<ResultTask>) -> Result<()> {
    match task.0 {
        Some(fut) => fut.await,
        None => Ok(()),
    }
}

/// What makes one actor's commits durable: `sync_actor` on its object.
pub struct Committer {
    pub cluster: Rc<Cluster>,
    pub namespace: String,
    pub object: String,
    pub epoch: u64,
}

impl Committer {
    pub fn epoch(&self) -> u64 {
        self.epoch
    }

    pub fn commit(&self) -> Box<ResultTask> {
        let cluster = Rc::clone(&self.cluster);
        let (namespace, object) = (self.namespace.clone(), self.object.clone());
        Box::new(ResultTask::new(async move {
            cluster
                .sync_actor(&namespace, &object)
                .await
                .map_err(|e| kj::failed!("{namespace}/{object}: commit failed: {e}"))
        }))
    }
}

/// What dropping `Led` does with the object's local leadership state.
#[derive(Clone, Copy)]
enum LedDrop {
    /// Clean container drop: close capture and evict into dormancy.
    Evict,
    /// Caller runs handoff or eviction itself: only close capture on drop.
    CloseOnly,
    /// Aborted or broken actor: discard capture and dormancy so the next request recovers from
    /// the bucket.
    Discard,
}

/// This instance's leadership of one Durable Object at an epoch.
///
/// Its container holds it while the container is in its namespace's map. Dropping it stops
/// capturing the object and keeps it dormant here, uploading what the bucket lacks; the next
/// request wakes it. Aborted or broken containers call `discard` instead, so a failed local
/// database is never reused as dormant.
pub struct Led {
    node: Rc<ClusterNode>,
    namespace: String,
    actor: String,
    epoch: u64,
    on_drop: Cell<LedDrop>,
    /// The takeover, shared by the requests that wait for it.
    restore: RefCell<Option<futures::future::Shared<LocalBoxFuture<'static, Result<()>>>>>,
}

impl Led {
    pub fn new(node: Rc<ClusterNode>, namespace: &str, actor: &str, epoch: u64) -> Self {
        Self {
            node,
            namespace: namespace.to_owned(),
            actor: actor.to_owned(),
            epoch,
            on_drop: Cell::new(LedDrop::Evict),
            restore: RefCell::new(None),
        }
    }

    /// Leadership epoch for this actor.
    pub fn epoch(&self) -> u64 {
        self.epoch
    }

    /// Whether the object has captured records not yet uploaded to the bucket.
    pub fn has_pending(&self) -> bool {
        self.node
            .cluster
            .has_pending_actor(&self.namespace, &self.actor)
    }

    /// Discards this instance's capture and any dormant state for the object without evicting it
    /// into dormancy, so the next request purges local files and recovers from the bucket.
    pub fn discard(self) {
        self.on_drop.set(LedDrop::Discard);
    }

    /// Closes capture and runs `action` in a server-owned detached task so cancelling the caller's
    /// future cannot leave the object stranded in `retiring`.
    fn retire_detached<F: Future<Output = ()> + 'static>(
        self,
        action: impl FnOnce(Rc<Cluster>, String, String, u64) -> F + 'static,
    ) -> impl Future<Output = ()> + 'static {
        self.on_drop.set(LedDrop::CloseOnly);
        let cluster = Rc::clone(&self.node.cluster);
        let factory = Rc::clone(&self.node.factory);
        let (namespace, actor, epoch) = (self.namespace.clone(), self.actor.clone(), self.epoch);
        drop(self);
        let (tx, rx) = tokio::sync::oneshot::channel();
        factory.spawn_detached(async move {
            action(cluster, namespace, actor, epoch).await;
            let _ = tx.send(());
        });
        async move {
            let _ = rx.await;
        }
    }

    /// Closes capture and awaits eviction into dormancy (used by the test eviction hook).
    /// Runs in a server-owned detached task so cancelling the caller's future cannot leave the
    /// object stranded in `retiring`.
    pub fn evict(self) -> impl Future<Output = ()> + use<> {
        self.retire_detached(|cluster, namespace, actor, epoch| async move {
            cluster.evict_actor(&namespace, &actor, epoch).await;
        })
    }

    /// Closes capture, uploads pending records (such as a `deleteAllDurableObjects()` reset or
    /// queued facet ops) to the bucket, and discards retiring/dormant state so the next request
    /// recovers cleanly from the bucket. Runs in a server-owned detached task so cancelling the
    /// caller cannot strand the object in `retiring`.
    pub fn flush_and_discard(self) -> impl Future<Output = ()> + use<> {
        self.retire_detached(|cluster, namespace, actor, epoch| async move {
            cluster
                .flush_and_discard_actor(&namespace, &actor, epoch)
                .await;
        })
    }

    /// Hands the object off as this instance drains, once it stopped: uploads what the bucket
    /// lacks, then releases it to the next claim. Answers whether it was released.
    pub fn hand_off(self) -> impl Future<Output = bool> + use<> {
        self.on_drop.set(LedDrop::CloseOnly);
        let cluster = Rc::clone(&self.node.cluster);
        let (namespace, actor, epoch) = (self.namespace.clone(), self.actor.clone(), self.epoch);
        drop(self);
        async move {
            match cluster.hand_off_actor(&namespace, &actor, epoch).await {
                Ok(released) => released,
                Err(e) => {
                    tracing::warn!("cluster: handing off {namespace}/{actor}: {e}");
                    false
                }
            }
        }
    }

    pub fn cluster(&self) -> &Rc<Cluster> {
        &self.node.cluster
    }

    /// Takes the object over into the databases `layout` places, once: recovers what earlier
    /// epochs committed and opens this one.
    pub fn restore(&self, layout: Rc<dyn Layout>) -> impl Future<Output = Result<()>> + use<> {
        let mut restore = self.restore.borrow_mut();
        let cluster = Rc::clone(&self.node.cluster);
        let (namespace, actor, epoch) = (self.namespace.clone(), self.actor.clone(), self.epoch);
        restore
            .get_or_insert_with(|| {
                async move {
                    cluster
                        .restore_actor(&namespace, &actor, epoch, &*layout)
                        .await
                        .map_err(|e| kj::failed!("{namespace}/{actor}: takeover failed: {e}"))
                }
                .boxed_local()
                .shared()
            })
            .clone()
    }
}

impl Drop for Led {
    fn drop(&mut self) {
        match self.on_drop.get() {
            LedDrop::Evict => {
                let cluster = Rc::clone(&self.node.cluster);
                cluster.close_actor(&self.namespace, &self.actor);
                let (namespace, actor, epoch) =
                    (self.namespace.clone(), self.actor.clone(), self.epoch);
                self.node.factory.spawn_detached(async move {
                    cluster.evict_actor(&namespace, &actor, epoch).await;
                });
            }
            LedDrop::CloseOnly => {
                self.node.cluster.close_actor(&self.namespace, &self.actor);
            }
            LedDrop::Discard => {
                self.node
                    .cluster
                    .discard_actor(&self.namespace, &self.actor);
            }
        }
    }
}

#[cfg(test)]
#[path = "cluster-test.rs"]
mod tests;
