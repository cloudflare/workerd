// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The service graph, built from the config in three passes.
//!
//! The passes: the actor configs of every worker (needed before any worker compiles, so bindings
//! to another worker's classes can be checked), then every service in config order, then the
//! links between them. The `Server` owns the graph for the run and resolves channel tokens and
//! debug-port requests into it.

use std::cell::Cell;
use std::cell::OnceCell;
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::collections::HashMap;
use std::collections::HashSet;
use std::path::PathBuf;
use std::ptr;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;

use capnp::message::ReaderOptions;
use capnp::serialize::BufferSegments;
use futures::future::LocalBoxFuture;
use hashlink::LinkedHashMap;
use kj_rs::KjArc;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::service_designator;
use workerd_capnp::tracing_options;
use workerd_capnp::worker;
use workerd_capnp::workflows_engine;

use crate::Result;
use crate::actor::ActorNamespace;
use crate::bindings::ActorConfig;
use crate::bindings::ActorConfigMap;
use crate::bindings::ActorConfigs;
use crate::bindings::Designator;
use crate::bindings::WorkerLoaderDesignator;
use crate::bindings::Workflow;
use crate::bindings::workflow_namespace_key;
use crate::bridge::ffi;
use crate::channels::ActorClass;
use crate::channels::ActorClassChannel;
use crate::channels::ActorIdHandle;
use crate::channels::Channel;
use crate::channels::ChannelTable;
use crate::channels::Frankenvalue;
use crate::channels::NewActor;
use crate::channels::PendingToken;
use crate::channels::Persistent;
use crate::channels::RequestMetadata;
use crate::channels::ServerHandle;
use crate::channels::SubrequestChannel;
use crate::channels::TokenUsage;
use crate::channels::WorkerInterface;
use crate::cluster::ClusterNode;
use crate::cluster::PeerSession;
use crate::cluster::SessionService;
use crate::cluster::SharedClusterNode;
use crate::container::registry::Containers;
use crate::isolate_cache::InFlightCompileGuard;
use crate::isolate_cache::IsolateCache;
use crate::isolate_cache::IsolateLimits;
use crate::isolate_cache::begin_compile;
use crate::isolate_cache::evict_isolates;
use crate::isolate_cache::try_begin_sweep;
use crate::listen::loopback::Loopback;
use crate::loader::WorkerLoaderNamespace;
use crate::multithread::MultithreadRole;
use crate::multithread::ThreadConfig;
use crate::otlp_export::ExporterOptions;
use crate::otlp_export::OtlpExporter;
use crate::services::DiskDirectoryService;
use crate::services::assets::Assets;
use crate::services::bucket::Home;
use crate::services::kv_blob_cache::KV_BLOB_CACHE_SWEEP_TARGET_BYTES;
use crate::services::kv_blob_cache::clean_stale_blob_cache_generations;
use crate::services::kv_blob_cache::sweep_blob_cache_dirs;
use crate::tasks::TaskHandle;
use crate::worker::FirstWithProps;
use crate::worker::LinkedChannels;
use crate::worker::WorkerService;
use crate::worker::WorkerStartup;

/// The C++ worker factory: everything the workers of one run share, owned for the run.
pub struct Factory {
    inner: KjOwn<ffi::WorkerFactory>,
    loopback: Loopback,
    containers: Containers,
    /// Dynamic workers whose stubs were dropped, to unlink (`unlink_later`).
    dropped_workers: RefCell<Vec<Rc<WorkerService>>>,
    /// Per-loop LRU tracker for lazy-compiled config Worker isolates (uncapped in
    /// single-threaded mode).
    isolates: Rc<RefCell<IsolateCache<WorkerService>>>,
    /// Worker ID for test-only eviction logging (`WORKERD_TEST_LAZY_COMPILE=1` under
    /// `--control-fd`).
    eviction_test_id: Cell<Option<usize>>,
}

impl Factory {
    #[must_use]
    pub fn new(inner: KjOwn<ffi::WorkerFactory>) -> Self {
        Self {
            inner,
            loopback: Loopback::default(),
            containers: Containers::default(),
            dropped_workers: RefCell::default(),
            isolates: Rc::default(),
            eviction_test_id: Cell::new(None),
        }
    }

    /// Sets the per-loop isolate eviction limits (`max_isolates = None` disables eviction).
    pub fn set_isolate_limits(&self, limits: IsolateLimits) {
        self.isolates.borrow_mut().set_limits(limits);
    }

    /// Enables test-only eviction logs tagged with `worker_id` (matching `lazy job` / `lazy drain`).
    pub fn enable_eviction_test_log(&self, worker_id: usize) {
        self.eviction_test_id.set(Some(worker_id));
    }

    pub(crate) fn log_eviction_for_test(&self, service_name: Option<&str>) {
        if let Some(worker_id) = self.eviction_test_id.get()
            && let Some(name) = service_name
        {
            tracing::warn!("lazy evict {worker_id} {name}");
        }
    }

    /// Records a lazy-eligible compilation starting on this loop and evicts idle isolates so
    /// `live + in_flight <= cap` when possible. Dropping the returned guard decrements `in_flight`.
    pub(crate) fn begin_compile(self: &Rc<Self>) -> InFlightCompileGuard {
        let (guard, over_cap) = begin_compile(&self.isolates);
        if over_cap {
            self.maybe_start_sweep();
        }
        guard
    }

    /// Registers a freshly published lazy-eligible isolate as most recently used.
    pub(crate) fn register_isolate(&self, service: &Rc<WorkerService>) {
        self.isolates.borrow_mut().register(service);
    }

    /// Marks an already-compiled isolate as most recently used in O(1).
    pub(crate) fn touch_isolate(&self, service: &WorkerService) {
        self.isolates.borrow_mut().touch(ptr::from_ref(service));
    }

    /// Removes `service` from the LRU (on unlink, condemnation, recycle, or drop).
    pub(crate) fn remove_isolate(&self, service: &WorkerService) {
        self.remove_isolate_ptr(ptr::from_ref(service));
    }

    pub(crate) fn remove_isolate_ptr(&self, ptr: *const WorkerService) {
        self.isolates.borrow_mut().remove(ptr);
    }

    /// Post-publish eviction: evicts idle isolates down to `cap` and schedules a periodic deferred
    /// sweep if busy isolates still leave the loop over cap.
    pub(crate) fn evict_over_cap(self: &Rc<Self>) {
        if evict_isolates(&self.isolates, false) {
            self.maybe_start_sweep();
        }
    }

    fn maybe_start_sweep(self: &Rc<Self>) {
        let Some(guard) = try_begin_sweep(&self.isolates) else {
            return;
        };
        let factory = Rc::downgrade(self);
        self.spawn_detached(async move {
            let _guard = guard;
            loop {
                let Some(factory) = factory.upgrade() else {
                    return;
                };
                let interval = factory.isolates.borrow().sweep_interval();
                factory.sleep(interval).await;
                if !evict_isolates(&factory.isolates, false) {
                    return;
                }
            }
        });
    }

    /// Unlinks `worker` on the next turn of the event loop, or when the server goes, if that is
    /// first: the server's drop drops the tasks that have not run, this one's included, and a
    /// worker never unlinked keeps its links, and with them this factory.
    pub fn unlink_later(self: &Rc<Self>, worker: Rc<WorkerService>) {
        // The task unlinks every worker in the list, so only the first worker needs one.
        let first = {
            let mut workers = self.dropped_workers.borrow_mut();
            workers.push(worker);
            workers.len() == 1
        };
        if first {
            let factory = Rc::clone(self);
            self.spawn_detached(async move { factory.unlink_dropped_workers() });
        }
    }

    /// Unlinks the workers `unlink_later` was given.
    pub fn unlink_dropped_workers(&self) {
        loop {
            let workers = std::mem::take(&mut *self.dropped_workers.borrow_mut());
            if workers.is_empty() {
                return;
            }
            for worker in workers {
                worker.unlink();
            }
        }
    }

    /// The clients of the actors' containers.
    #[must_use]
    pub fn containers(&self) -> &Containers {
        &self.containers
    }

    /// A factory over `config` whose workers `host`'s call into ([`ffi::factory_new_hosted`]),
    /// which rekeys headers between `host`'s header table and its own. It holds `host`.
    pub fn new_hosted(
        process: &ffi::ProcessState,
        io: KjRc<ffi::LoopIo>,
        config: KjArc<ffi::EncodedConfig>,
        options: &ffi::FactoryOptions,
        host: Rc<Self>,
    ) -> Result<Self> {
        let inner =
            ffi::factory_new_hosted(process, io, config, options, Box::new(HostFactory(host)))?;
        Ok(Self::new(inner))
    }

    /// The `loopback:` namespace of this server's sockets and external services.
    #[must_use]
    pub fn loopback(&self) -> &Loopback {
        &self.loopback
    }

    /// The factory, for the bridge functions.
    #[must_use]
    pub fn raw(&self) -> &ffi::WorkerFactory {
        &self.inner
    }

    /// The config message; `get_root::<config::Reader>()` gives the `Config`. Configs can
    /// legitimately be very large and are not malicious: the traversal limit is off.
    pub fn config(&self) -> Result<capnp::message::Reader<BufferSegments<&[u8]>>> {
        let options = *ReaderOptions::new().traversal_limit_in_words(None);
        capnp::serialize::read_message_from_flat_slice(
            &mut ffi::factory_config(&self.inner),
            options,
        )
        .map_err(capnp_error)
    }

    #[must_use]
    pub fn experimental(&self) -> bool {
        ffi::factory_experimental(&self.inner)
    }

    /// The navigation flag of the assets service `services[service]`.
    pub fn assets_navigation_prefers_asset_serving(&self, service: u32) -> Result<bool> {
        Ok(ffi::factory_assets_navigation_prefers_asset_serving(
            &self.inner,
            service,
        )?)
    }

    /// Why the compatibility flags of `services[service]` preclude multithreaded serving.
    pub fn refused_in_multithreaded(&self, service: u32) -> Result<Option<String>> {
        let reason = ffi::factory_refused_in_multithreaded(&self.inner, service)?;
        Ok((!reason.is_empty()).then_some(reason))
    }

    /// Whether requests get tail workers: not under `workerd bench`, unless given `--trace`.
    #[must_use]
    pub fn tail_workers(&self) -> bool {
        ffi::factory_tail_workers(&self.inner)
    }

    /// The process UUID shared by bundled server Workers via `workerd:bundled`.
    #[must_use]
    pub fn bundled_process_id(&self) -> String {
        ffi::factory_bundled_process_id(&self.inner)
    }

    /// Committed on-disk byte count tracked for KV `BLOB_CACHE` admission before a sweep scan.
    #[must_use]
    pub fn committed_blob_cache_bytes(&self) -> u64 {
        ffi::factory_committed_blob_cache_bytes(&self.inner)
    }

    /// Reconciles the shared KV `BLOB_CACHE` committed byte counter to the on-disk size measured
    /// by a sweep, preserving commits that finished after `committed_before_scan` and leaving
    /// in-flight PUT reservations untouched.
    pub fn reconcile_blob_cache_bytes(&self, committed_before_scan: u64, disk_bytes: u64) {
        ffi::factory_reconcile_blob_cache_bytes(&self.inner, committed_before_scan, disk_bytes);
    }

    /// The reading of the factory's `kj::Timer`, which the server's own delays run on, as the
    /// time since the timer's origin.
    #[must_use]
    pub fn now(&self) -> Duration {
        Duration::from_nanos(ffi::factory_timer_now(&self.inner))
    }

    /// Completes `delay` from now on the factory's `kj::Timer`.
    pub async fn sleep(&self, delay: Duration) {
        // A longer delay would overflow the timer's `kj::TimePoint`; this one is about 146 years.
        const MAX_NANOS: u64 = i64::MAX.unsigned_abs() / 2;
        let nanos = u64::try_from(delay.as_nanos()).map_or(MAX_NANOS, |n| n.min(MAX_NANOS));
        // A timer's delay does not fail.
        let _ = ffi::factory_sleep(&self.inner, nanos).await;
    }
}

/// The factory that a factory from [`Factory::new_hosted`] rekeys headers against, held by that
/// factory until after it is destroyed, since it refers to this one's header table.
pub struct HostFactory(Rc<Factory>);

pub fn host_factory_header_table(host: &HostFactory) -> &ffi::HttpHeaderTable {
    ffi::factory_header_table(host.0.raw())
}

/// A malformed config message; the CLI checked the message, so this is a bug.
// Callers pass this directly to `map_err`, which hands over the error by value.
#[expect(
    clippy::needless_pass_by_value,
    reason = "pass by value to support map_err"
)]
pub fn capnp_error(error: capnp::Error) -> crate::Error {
    let extra = error.extra();
    kj::failed!("{extra}")
}

/// `message`, encoded (segment table, then segments) in words.
pub fn to_words<A: capnp::message::Allocator>(message: &capnp::message::Builder<A>) -> Vec<u64> {
    capnp::serialize::write_message_to_words(message)
        .as_chunks::<8>()
        .0
        .iter()
        .map(|&word| u64::from_ne_bytes(word))
        .collect()
}

/// An encoded message (segment table, then segments) in words, read. The messages are the
/// config and the factory's, which can legitimately be very large and are not malicious: the
/// traversal limit is off.
pub fn read_words(
    words: &[u64],
) -> capnp::Result<capnp::message::Reader<capnp::serialize::OwnedSegments>> {
    let bytes = bench_core::words_to_bytes(words);
    let options = *ReaderOptions::new().traversal_limit_in_words(None);
    capnp::serialize::read_message(bytes.as_slice(), options)
}

/// A text field of the config, owned.
pub fn text(text: capnp::Result<capnp::text::Reader<'_>>) -> Result<String> {
    text.and_then(|text| text.to_string().map_err(capnp::Error::from))
        .map_err(capnp_error)
}

/// An optional text field of the config: `has` is its `has_*` accessor's answer.
pub fn optional_text(
    has: bool,
    get: capnp::Result<capnp::text::Reader<'_>>,
) -> Result<Option<String>> {
    if has { text(get).map(Some) } else { Ok(None) }
}

/// Reports config errors and warnings.
///
/// Every error in the node's config is reported. Once the services are built, the server refuses
/// to serve if there was one, unless the reporter is `tolerant` (`--watch`, where someone is about
/// to fix the config, and the in-process server).
///
/// `workerd serve` supplies [`Deployments`] to attribute an error in a deployment's service to
/// that deployment. The error does not make the server refuse. It marks the service as broken, so
/// every request and actor construction fails. An error in a node-owned reference to a
/// deployment's service, a service of a skipped deployment, or an otherwise undefined service in
/// cluster mode is logged as a deployment error but marks no service as broken. `workerd test`
/// does not enable this attribution.
pub struct Reporter {
    error: Box<dyn Fn(String)>,
    warning: Box<dyn Fn(String)>,
    tolerant: bool,
    had_errors: Cell<bool>,
    deployments: Deployments,
    /// Where the deployments' errors and warnings go.
    deployment_error: Option<Box<dyn Fn(String)>>,
    deployment_warning: Option<Box<dyn Fn(String)>>,
    /// The deployments' services an error was reported for, by deployment.
    broken: RefCell<BTreeMap<String, BTreeSet<String>>>,
    /// The services the node's own config defines (`set_node_services`).
    node_services: RefCell<HashSet<String>>,
    /// Services that must never be built, even with a tolerant reporter.
    refused: RefCell<HashSet<String>>,
    /// Each referrer gets one warning per refused target. Sockets share the referrer `None`.
    refused_referrers: RefCell<HashSet<(Option<String>, String)>>,
}

/// Tracks which services came from cluster deployments.
#[derive(Clone, Debug, Default)]
pub struct Deployments {
    /// The deployment name for each service appended to the node's config, by service name.
    pub services: HashMap<String, String>,
    /// The deployment name for each service absent because its deployment was skipped, by service
    /// name.
    pub skipped: HashMap<String, String>,
    /// Whether the node serves cluster deployments. A reference from the node's config to a
    /// service that the node does not define is then treated as a deployment reference.
    pub enabled: bool,
    /// The deployments that could not be read, whose services are unknown.
    pub unreadable: Vec<String>,
    /// Messages from reading and composing the deployments, in the order the server prints them.
    pub log: Vec<DeploymentLog>,
}

/// One line of [`Deployments::log`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DeploymentLog {
    Info(String),
    Error(String),
}

impl Reporter {
    #[must_use]
    pub fn new(error: Box<dyn Fn(String)>, warning: Box<dyn Fn(String)>, tolerant: bool) -> Self {
        Self {
            error,
            warning,
            tolerant,
            had_errors: Cell::new(false),
            deployments: Deployments::default(),
            deployment_error: None,
            deployment_warning: None,
            broken: RefCell::new(BTreeMap::new()),
            node_services: RefCell::default(),
            refused: RefCell::default(),
            refused_referrers: RefCell::default(),
        }
    }

    /// Enables deployment attribution for `workerd serve`.
    ///
    /// Errors and warnings attributed to a deployment go to `error` and `warning`. The `error`
    /// callback must not count them as errors in the node's config.
    #[must_use]
    pub fn with_deployments(
        self,
        deployments: Deployments,
        error: Box<dyn Fn(String)>,
        warning: Box<dyn Fn(String)>,
    ) -> Self {
        Self {
            deployments,
            deployment_error: Some(error),
            deployment_warning: Some(warning),
            ..self
        }
    }

    #[must_use]
    pub const fn deployments(&self) -> &Deployments {
        &self.deployments
    }

    /// Records the services of `config` that the node's own config defines, before the services
    /// are built: the implicit `internet` service and every service that no deployment defined.
    pub fn set_node_services(&self, config: config::Reader<'_>) -> Result<()> {
        let mut node = HashSet::from(["internet".to_owned()]);
        for service in config.get_services().map_err(capnp_error)? {
            let name = text(service.get_name())?;
            if !self.from_deployment(&name) {
                node.insert(name);
            }
        }
        *self.node_services.borrow_mut() = node;
        Ok(())
    }

    pub fn error(&self, message: impl Into<String>) {
        self.had_errors.set(true);
        (self.error)(message.into());
    }

    /// Whether an error was reported that the server must not serve with.
    #[must_use]
    pub fn refuses(&self) -> bool {
        self.had_errors.get() && !self.tolerant
    }

    pub fn warning(&self, message: impl Into<String>) {
        (self.warning)(message.into());
    }

    /// Reports an error in the config of `service`.
    ///
    /// An error in a deployment's service is attributed to that deployment and marks the service
    /// as broken. Any other error is an error in the node's config.
    pub fn error_in(&self, service: &str, message: impl Into<String>) {
        match self.deployments.services.get(service) {
            Some(deployment) => {
                self.broken
                    .borrow_mut()
                    .entry(deployment.clone())
                    .or_default()
                    .insert(service.to_owned());
                self.deployment_log(deployment, &message.into());
            }
            None => self.error(message),
        }
    }

    /// Records an error that prevents building the service or running its binding factories.
    pub fn refuse_in(&self, service: &str, message: impl Into<String>) {
        self.refused.borrow_mut().insert(service.to_owned());
        self.error_in(service, message);
    }

    #[must_use]
    pub fn is_refused(&self, service: &str) -> bool {
        self.refused.borrow().contains(service)
    }

    /// Warns once per `(referrer, target)` pair when `referrer` binds a refused service `target`.
    pub fn warn_binds_refused(&self, referrer: Option<&str>, target: &str) {
        if !self.is_refused(target) {
            return;
        }
        let key = (referrer.map(str::to_owned), target.to_owned());
        if self.refused_referrers.borrow_mut().insert(key) {
            let message = format!("binds refused service {target}");
            match referrer {
                Some(name) => self.service_warning(name, message),
                None => self.warning(format!("a socket {message}")),
            }
        }
    }

    /// Reports an error as `service <name>: <message>` through [`error_in`](Self::error_in).
    pub fn service_error(&self, service: &str, message: impl AsRef<str>) {
        self.error_in(service, format!("service {service}: {}", message.as_ref()));
    }

    /// Reports a warning as `service <name>: <message>`, attributed to `service`'s deployment if
    /// it came from one.
    pub fn service_warning(&self, service: &str, message: impl AsRef<str>) {
        let message = format!("service {service}: {}", message.as_ref());
        match (
            self.deployments.services.get(service),
            &self.deployment_warning,
        ) {
            (Some(deployment), Some(warning)) => {
                warning(format!("deployment \"{deployment}\": {message}"));
            }
            _ => self.warning(message),
        }
    }

    /// Reports an invalid reference from `referrer` to service `target`.
    ///
    /// `None` means a socket refers to `target`. A reference to a skipped deployment's service is
    /// that deployment's error. Otherwise, an error from a deployment service belongs to that
    /// service and marks it broken. An error from the node's config is logged as a deployment
    /// error when `target` belongs to a deployment or, in cluster mode, when the node does not
    /// define it. These reference errors mark no service as broken; the reference fails its
    /// requests. Every other error belongs to the node's config.
    pub fn reference_error(&self, referrer: Option<&str>, target: &str, message: String) {
        if let Some(deployment) = self.deployments.skipped.get(target) {
            let message =
                format!("{message} \"{target}\" is defined by this deployment, which was skipped.");
            self.deployment_log(deployment, &message);
        } else if let Some(referrer) = referrer.filter(|referrer| self.from_deployment(referrer)) {
            self.error_in(referrer, message);
        } else if let Some(deployment) = self.deployments.services.get(target) {
            let message = format!("{message} \"{target}\" is defined by this deployment.");
            self.deployment_log(deployment, &message);
        } else if self.deployments.enabled && !self.node_services.borrow().contains(target) {
            // TODO(soon): Name the deployment from the manifests, which should record each
            //   deployment's services and actor namespace keys, unreadable ones' included.
            let unreadable = &self.deployments.unreadable;
            let message = if unreadable.is_empty() {
                format!(
                    "cluster: {message} Neither the instance's config nor a deployment defines \
                     \"{target}\"."
                )
            } else {
                let names: Vec<_> = unreadable.iter().map(|name| format!("{name:?}")).collect();
                format!(
                    "cluster: {message} Neither the instance's config nor a deployment that was \
                     read defines \"{target}\". It may belong to a deployment that could not be \
                     read: {}.",
                    names.join(", ")
                )
            };
            self.unattributed(message);
        } else if let Some(referrer) = referrer {
            self.error_in(referrer, message);
        } else {
            self.error(message);
        }
    }

    /// Reports a service reference error as `service <name>: <message>`.
    pub fn service_reference_error(&self, service: &str, target: &str, message: impl AsRef<str>) {
        let message = format!("service {service}: {}", message.as_ref());
        self.reference_error(Some(service), target, message);
    }

    /// Returns whether `service` came from a deployment that was merged.
    #[must_use]
    pub fn from_deployment(&self, service: &str) -> bool {
        self.deployments.services.contains_key(service)
    }

    /// Returns whether an error marked the deployment service `service` as broken.
    #[must_use]
    pub fn is_broken(&self, service: &str) -> bool {
        let Some(deployment) = self.deployments.services.get(service) else {
            return false;
        };
        self.broken
            .borrow()
            .get(deployment)
            .is_some_and(|services| services.contains(service))
    }

    /// Names of all deployment services marked broken by errors on this reporter.
    #[must_use]
    pub fn broken_services(&self) -> HashSet<String> {
        self.broken.borrow().values().flatten().cloned().collect()
    }

    /// Reports the broken services of each deployment.
    ///
    /// The report says that each listed service fails every request.
    pub fn report_broken(&self) {
        for (deployment, services) in self.broken.borrow().iter() {
            let names: Vec<_> = services.iter().map(|s| format!("\"{s}\"")).collect();
            let message = if names.len() == 1 {
                format!(
                    "service {} cannot handle requests because of the errors above.",
                    names[0]
                )
            } else {
                format!(
                    "services {} cannot handle requests because of the errors above.",
                    names.join(", ")
                )
            };
            self.deployment_log(deployment, &message);
        }
    }

    fn deployment_log(&self, deployment: &str, message: &str) {
        self.unattributed(format!("deployment \"{deployment}\": {message}"));
    }

    /// Logs an error without adding a deployment prefix.
    fn unattributed(&self, message: String) {
        match &self.deployment_error {
            Some(error) => error(message),
            None => self.error(message),
        }
    }
}

/// The CLI's substitutions for config values, by service or socket name.
#[derive(Clone, Default)]
pub struct Overrides {
    /// `--directory-path`: a disk or cache service's path.
    pub directories: HashMap<String, String>,
    /// `--external-addr`: an external service's address.
    pub externals: HashMap<String, String>,
}

/// One named service of the config.
pub enum Service {
    Worker(Rc<WorkerService>),
    /// An external server or a network: a channel and nothing more. A service whose config was
    /// rejected (the error was reported) is an [`InvalidConfigChannel`], which stands in so that
    /// the rest of the config can be checked.
    Leaf(Rc<dyn Channel>),
    Disk(Rc<DiskDirectoryService>),
    Assets(Rc<Assets>),
}

impl Service {
    /// The service as a channel: a worker's default entrypoint, or the leaf itself.
    #[must_use]
    pub fn channel(&self) -> Rc<dyn Channel> {
        match self {
            Self::Worker(worker) => worker.default_entrypoint(),
            Self::Leaf(channel) => Rc::clone(channel),
            Self::Disk(disk) => Rc::clone(disk) as Rc<dyn Channel>,
            Self::Assets(assets) => assets.channel(false),
        }
    }

    #[must_use]
    pub fn as_worker(&self) -> Option<&Rc<WorkerService>> {
        match self {
            Self::Worker(worker) => Some(worker),
            _ => None,
        }
    }
}

/// Rejects every request to a service whose config is invalid.
///
/// A deployment service that fails construction is replaced by this channel and remains served.
/// Other invalid services use it while the server collects config errors before deciding whether
/// to serve.
pub struct InvalidConfigChannel;

/// The error of a request to a service whose config is invalid.
#[must_use]
pub fn invalid_config_error() -> crate::Error {
    kj::failed!("jsg.Error: Service cannot handle requests because its config is invalid.")
}

impl Channel for InvalidConfigChannel {
    fn start_request(&self, metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        let _ = metadata;
        Err(invalid_config_error())
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(kj::failed!(
            "a service with an invalid config has no channel token"
        ))
    }

    fn for_props(
        &self,
        _props: KjOwn<Frankenvalue>,
        _persistent: Persistent,
    ) -> Result<Rc<dyn Channel>> {
        Ok(Rc::new(Self))
    }
}

/// The actor class of a designator the config got wrong.
pub struct InvalidConfigActorClass;

impl ActorClass for InvalidConfigActorClass {
    fn is_broken(&self) -> bool {
        true
    }

    fn new_actor(&self, request: NewActor<'_>) -> Result<KjOwn<ffi::ActorHandle>> {
        let _ = request;
        Err(kj::failed!(
            "jsg.Error: Cannot instantiate Durable Object class because its config is invalid."
        ))
    }

    fn start_request(
        &self,
        metadata: KjOwn<RequestMetadata>,
        actor: &ffi::ActorHandle,
    ) -> Result<KjOwn<WorkerInterface>> {
        let _ = (metadata, actor);
        Err(kj::failed!(
            "an actor of an invalid config's class cannot exist"
        ))
    }

    fn run_on_hibernate<'a>(
        &'a self,
        _metadata: KjOwn<RequestMetadata>,
        _actor: &'a ffi::ActorHandle,
    ) -> LocalBoxFuture<'a, Result<()>> {
        Box::pin(async {
            Err(kj::failed!(
                "an actor of an invalid config's class cannot exist"
            ))
        })
    }

    fn require_allows_transfer(&self) -> Result<()> {
        Err(kj::failed!(
            "an invalid config's class cannot be transferred"
        ))
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(kj::failed!(
            "an invalid config's class has no channel token"
        ))
    }
}

/// The `workerLoader` namespaces: shared by id, or one per binding without an id.
#[derive(Default)]
struct WorkerLoaders {
    by_id: HashMap<String, Rc<WorkerLoaderNamespace>>,
    anonymous: Vec<Rc<WorkerLoaderNamespace>>,
}

/// The services by name, in config order.
///
/// A worker and its Durable Object namespaces refer to each other, a cycle only
/// `WorkerService::unlink` breaks, so dropping the services unlinks every worker: at teardown,
/// and when the graph is abandoned half built.
#[derive(Default)]
pub struct Services(LinkedHashMap<String, Service>);

impl Services {
    fn insert(&mut self, name: String, service: Service) {
        // The first pass reports duplicate names.
        if let Some(Service::Worker(replaced)) = self.0.insert(name, service) {
            replaced.unlink();
        }
    }
}

impl Drop for Services {
    fn drop(&mut self) {
        for worker in self.0.values().filter_map(Service::as_worker) {
            worker.unlink();
        }
    }
}

/// The server: the service graph of one run.
pub struct Server {
    report: Reporter,
    otlp: Option<OtlpTracing>,
    services: Services,
    /// Durable namespaces by `uniqueKey`, for actor tokens and cross-thread alarm scheduling;
    /// populated once after Pass 3 linking (`finalize_workers`).
    namespaces_by_unique_key: OnceCell<HashMap<String, Rc<ActorNamespace>>>,
    worker_loaders: RefCell<WorkerLoaders>,
    /// Periodic sweeper enforcing the disk budget for KV `BLOB_CACHE` directories (`<root>/c`).
    blob_cache_sweeper: OnceCell<TaskHandle>,
    /// This instance's cluster, in cluster mode.
    cluster: Option<Rc<ClusterNode>>,
    /// Whether this server is part of a `--multithreaded` run.
    multithreaded: bool,
    /// Declared last, so that it is dropped last: the services (and their isolates) refer to it.
    factory: Rc<Factory>,
}

/// How a [`Server`] participates in cluster mode.
pub enum ClusterInit {
    /// Primary node (single-threaded or multithreaded coordinator): joins the cluster and owns the
    /// lease thread, cluster port, alarm index, and clustered `cache` services.
    Coordinator { address: String },
    /// Multithreaded worker thread: opens a worker-local `ClusterNode` sharing the coordinator's
    /// lease and peer table, and proxies clustered `cache` services to the coordinator.
    Worker(Arc<SharedClusterNode>),
}

struct OtlpTracing {
    collector: String,
    exporter: OtlpExporter,
}

impl OtlpTracing {
    /// `instance_id`, in a cluster, is each span's `service.instance.id`.
    fn from_config(
        factory: &Rc<Factory>,
        config: config::Reader<'_>,
        services: &Services,
        instance_id: &str,
        report: &Reporter,
    ) -> Result<Option<Self>> {
        let tracing = config.get_tracing().map_err(capnp_error)?;
        if !tracing.has_otlp() {
            return Ok(None);
        }
        let mut errors = Vec::new();
        let designator = Designator::from_reader(
            tracing.get_otlp().map_err(capnp_error)?,
            "tracing.otlp".to_owned(),
            &mut errors,
        )
        .map_err(capnp_error)?;
        for error in errors {
            report.error(error);
        }
        let collector = lookup_service(&services.0, report, None, &designator);
        Ok(Some(Self {
            collector: designator.service,
            exporter: OtlpExporter::new(
                factory,
                &collector,
                &ExporterOptions {
                    path: text(tracing.get_otlp_path())?.trim_end_matches('/'),
                    export_logs: tracing.get_export_logs(),
                    json: matches!(
                        tracing.get_protocol(),
                        Ok(tracing_options::Protocol::HttpJson)
                    ),
                    sample_ratio: tracing.get_sample_ratio(),
                    batch_delay: Duration::from_millis(u64::from(tracing.get_batch_delay())),
                    instance_id,
                },
            ),
        }))
    }
}

impl Server {
    /// The collector's own worker is excluded across all of its entrypoints. Dynamic workers
    /// have no configured service name and are eligible too.
    pub fn otlp_exporter(&self, service: Option<&str>) -> Option<&OtlpExporter> {
        let otlp = self.otlp.as_ref()?;
        if service == Some(otlp.collector.as_str()) {
            return None;
        }
        Some(&otlp.exporter)
    }

    #[must_use]
    pub fn factory(&self) -> &Rc<Factory> {
        &self.factory
    }

    #[must_use]
    pub fn report(&self) -> &Reporter {
        &self.report
    }

    /// What a socket's `ServiceDesignator` resolves to; see [`lookup_service`].
    pub fn lookup(&self, designator: &Designator) -> Rc<dyn Channel> {
        lookup_service(&self.services.0, &self.report, None, designator)
    }

    #[must_use]
    pub fn cluster(&self) -> Option<&Rc<ClusterNode>> {
        self.cluster.as_ref()
    }

    /// Every service, in config order.
    pub fn services(&self) -> impl Iterator<Item = (&str, &Service)> {
        self.services
            .0
            .iter()
            .map(|(name, service)| (name.as_str(), service))
    }

    /// Every worker service, in config order.
    pub(crate) fn workers(&self) -> impl Iterator<Item = (&str, &Rc<WorkerService>)> {
        self.services
            .0
            .iter()
            .filter_map(|(name, service)| Some((name.as_str(), service.as_worker()?)))
    }

    /// Looks up a worker service by config name.
    #[must_use]
    pub fn worker(&self, name: &str) -> Option<&Rc<WorkerService>> {
        self.services.0.get(name)?.as_worker()
    }

    /// Looks up a durable namespace by `uniqueKey`.
    #[must_use]
    pub fn namespace_by_unique_key(&self, unique_key: &str) -> Option<&Rc<ActorNamespace>> {
        self.namespaces_by_unique_key
            .get()
            .and_then(|namespaces| namespaces.get(unique_key))
    }

    /// Whether this server is part of a `--multithreaded` run.
    #[must_use]
    pub const fn is_multithreaded(&self) -> bool {
        self.multithreaded
    }

    /// Aborts every evictable actor. `reason` becomes the error of the actors' in-flight requests.
    /// The actors are aborted on a later turn (`ActorNamespace::abort_all`).
    pub fn abort_all_actors(&self, reason: Option<&crate::Error>) {
        for (_, worker) in self.workers() {
            for (_, namespace) in worker.namespaces() {
                if namespace.is_evictable() {
                    namespace.abort_all(reason);
                }
            }
        }
    }

    /// Aborts every actor at once, including namespaces with `preventEviction`, as the server or a
    /// worker thread shuts down. Finishes any deferred aborts, cancels background work, and breaks
    /// stub cycles between actors before the tasks that would have run them are cleared.
    pub fn shutdown_all_actors(&self, reason: Option<&crate::Error>) {
        for (_, worker) in self.workers() {
            for (_, namespace) in worker.namespaces() {
                namespace.abort_all_now(reason);
            }
        }
    }

    /// Aborts every evictable actor and deletes its storage.
    pub fn delete_all_actors(&self, reason: Option<&crate::Error>) -> Result<()> {
        for (_, worker) in self.workers() {
            for (_, namespace) in worker.namespaces() {
                if namespace.is_evictable() {
                    namespace.delete_all(reason)?;
                }
            }
        }
        Ok(())
    }
}

impl Drop for Server {
    fn drop(&mut self) {
        if let Some(otlp) = &self.otlp {
            otlp.exporter.unlink();
        }
        // Actors may have background work, which aborting them cancels. The run's background
        // tasks (tasks.rs) go too: one may hold an actor, and so its class's worker.
        self.shutdown_all_actors(Some(&kj::disconnected!("Server shutting down.")));
        ffi::factory_clear_tasks(self.factory.raw());
        // The dynamic workers go before `services` unlinks the config's.
        let loaders = std::mem::take(&mut *self.worker_loaders.borrow_mut());
        for loader in loaders.by_id.values().chain(&loaders.anonymous) {
            loader.unlink();
        }
        self.factory.unlink_dropped_workers();
    }
}

/// The config's first pass: every worker's `durableObjectNamespaces`, checked.
///
/// Every service gets an entry, so that a binding to a class of a service that is not a worker
/// is a lookup failure rather than a missing entry.
pub fn collect_actor_configs(
    config: config::Reader<'_>,
    experimental: bool,
    report: &Reporter,
) -> capnp::Result<ActorConfigs> {
    // Every `uniqueKey` in the config, which no Workflow namespace key may collide with. The pass
    // over each service below reports a key that cannot be read.
    let mut durable_namespace_keys = HashSet::new();
    for service_conf in config.get_services()? {
        let Ok(service::Which::Worker(Ok(worker_conf))) = service_conf.which() else {
            continue;
        };
        for ns in worker_conf
            .get_durable_object_namespaces()
            .into_iter()
            .flatten()
        {
            if let Ok(worker::durable_object_namespace::Which::UniqueKey(Ok(key))) = ns.which()
                && let Ok(key) = key.to_string()
            {
                durable_namespace_keys.insert(key);
            }
        }
    }
    let mut workflow_namespace_keys = HashSet::new();

    let mut actor_configs = ActorConfigs::new();
    for (service_index, service_conf) in (0..).zip(config.get_services()?) {
        let name = service_conf.get_name()?.to_string()?;
        let configs = collect_service_actor_configs(
            &name,
            service_index,
            service_conf,
            experimental,
            &durable_namespace_keys,
            &mut workflow_namespace_keys,
            report,
        );
        let configs = match configs {
            Err(error) if report.from_deployment(&name) => {
                report.service_error(&name, capnp_error(error).description());
                ActorConfigMap::new()
            }
            configs => configs?,
        };
        if actor_configs.insert(name.clone(), configs).is_some() {
            report.error(format!(
                "Config defines multiple services named \"{name}\"."
            ));
        }
    }
    Ok(actor_configs)
}

/// Bundled modules (`Worker.Module.bundled`) need `--experimental`.
fn check_bundled(
    name: &str,
    worker: worker::Reader<'_>,
    experimental: bool,
    report: &Reporter,
) -> capnp::Result<()> {
    let bundled = match worker.which() {
        Ok(worker::Which::Modules(modules)) => modules?
            .iter()
            .any(|m| matches!(m.which(), Ok(worker::module::Which::Bundled(_)))),
        _ => false,
    };
    if bundled && !experimental {
        report.error_in(
            name,
            "Bundled modules are an experimental feature which may change or go away in the \
             future. You must run workerd with `--experimental` to use this feature.",
        );
    }
    Ok(())
}

/// [`collect_actor_configs`] for the service `name`, whose config is `service_conf`.
fn collect_service_actor_configs(
    name: &str,
    service_index: u32,
    service_conf: service::Reader<'_>,
    experimental: bool,
    durable_namespace_keys: &HashSet<String>,
    workflow_namespace_keys: &mut HashSet<String>,
    report: &Reporter,
) -> capnp::Result<ActorConfigMap> {
    let mut configs = ActorConfigMap::new();
    let Ok(service::Which::Worker(worker_conf)) = service_conf.which() else {
        return Ok(configs);
    };
    let worker_conf = worker_conf?;
    check_bundled(name, worker_conf, experimental, report)?;
    let mut had_durable = false;
    for (namespace_index, ns) in (0..).zip(worker_conf.get_durable_object_namespaces()?) {
        let class_name = ns.get_class_name()?.to_string()?;
        match ns.which() {
            Ok(worker::durable_object_namespace::Which::UniqueKey(unique_key)) => {
                had_durable = true;
                configs.insert(
                    class_name,
                    ActorConfig::Durable {
                        unique_key: unique_key?.to_string()?,
                        evictable: !ns.get_prevent_eviction(),
                        enable_sql: ns.get_enable_sql(),
                        workflow: None,
                        container: ns.has_container().then_some(ffi::ContainerRef {
                            service_index,
                            namespace_index,
                        }),
                    },
                );
            }
            Ok(worker::durable_object_namespace::Which::EphemeralLocal(())) => {
                if !experimental {
                    report.error_in(
                        name,
                        "Ephemeral objects (Durable Object namespaces with type \
                         'ephemeralLocal') are an experimental feature which may change \
                         or go away in the future. You must run workerd with \
                         `--experimental` to use this feature.",
                    );
                }
                configs.insert(
                    class_name,
                    ActorConfig::Ephemeral {
                        evictable: !ns.get_prevent_eviction(),
                        enable_sql: ns.get_enable_sql(),
                    },
                );
            }
            Err(capnp::NotInSchema(_)) => report.error_in(
                name,
                format!(
                    "Encountered unknown DurableObjectNamespace type in service \"{name}\", \
                 class \"{class_name}\". Was the config compiled with a newer version of \
                 the schema?"
                ),
            ),
        }
    }

    if worker_conf.has_workflows_engine() {
        collect_workflow_configs(
            name,
            worker_conf.get_workflows_engine()?,
            durable_namespace_keys,
            workflow_namespace_keys,
            &mut configs,
            report,
        )?;
    }

    match worker_conf.get_durable_object_storage().which() {
        Ok(worker::durable_object_storage::Which::None(())) if had_durable => {
            report.error_in(
                name,
                format!(
                    "Worker service \"{name}\" implements durable object classes but has \
                 `durableObjectStorage` set to `none`."
                ),
            );
        }
        Ok(_) => {}
        Err(capnp::NotInSchema(_)) => report.error_in(
            name,
            format!(
                "Encountered unknown durableObjectStorage type in service \"{name}\". Was the \
             config compiled with a newer version of the schema?"
            ),
        ),
    }

    // Meant for parameterized workers; nothing implements it, so nothing may set it.
    // TODO(someday): implement it, so that a Worker with Durable Objects can be
    // `inherit`ed, as a bundled Worker's config constant would be.
    if worker_conf.has_durable_object_unique_key_modifier() {
        report.service_error(
            name,
            "durableObjectUniqueKeyModifier is not implemented yet",
        );
    }
    Ok(configs)
}

/// The first pass over one worker's `workflowsEngine`: checks it, and for every valid Workflow
/// synthesizes the `Durable` config of the namespace backing it, keyed by
/// [`workflow_namespace_key`]. What the Workflow names in other services (the engine's class, the
/// `bindingService`) is resolved by [`init_workflows`] once every service exists.
fn collect_workflow_configs(
    name: &str,
    engine: workflows_engine::Reader<'_>,
    durable_namespace_keys: &HashSet<String>,
    workflow_namespace_keys: &mut HashSet<String>,
    configs: &mut ActorConfigMap,
    report: &Reporter,
) -> capnp::Result<()> {
    let error = |message: String| report.error_in(name, message);
    let has_actor_class =
        engine.has_actor_class() && !engine.get_actor_class()?.get_name()?.is_empty();
    if !has_actor_class {
        error(format!(
            "Worker service \"{name}\"'s workflowsEngine is missing actorClass."
        ));
    }
    let mut classes = HashSet::new();
    let mut names = HashSet::new();
    for workflow in engine.get_workflows()? {
        let class_name = workflow.get_class_name()?.to_string()?;
        let workflow_name = workflow.get_name()?.to_string()?;
        let mut valid = has_actor_class;

        if class_name.is_empty() {
            error(format!(
                "Worker service \"{name}\" configures a Workflow without className."
            ));
            valid = false;
        } else if !classes.insert(class_name.clone()) {
            error(format!(
                "Worker service \"{name}\" configures multiple Workflows for class \
                 \"{class_name}\"."
            ));
            valid = false;
        }

        if workflow_name.is_empty() {
            error(format!(
                "Worker service \"{name}\" configures a Workflow without name."
            ));
            valid = false;
        } else if workflow_name.contains(['/', '\\']) {
            error(format!(
                "Worker service \"{name}\" configures Workflow name \"{workflow_name}\" \
                 containing a path separator."
            ));
            valid = false;
        } else if !names.insert(workflow_name.clone()) {
            error(format!(
                "Worker service \"{name}\" configures multiple Workflows named \
                 \"{workflow_name}\"."
            ));
            valid = false;
        }

        if !workflow.has_binding_service() || workflow.get_binding_service()?.get_name()?.is_empty()
        {
            error(format!(
                "Worker service \"{name}\"'s Workflow \"{workflow_name}\" is missing \
                 bindingService."
            ));
            valid = false;
        }

        if !valid {
            continue;
        }
        let key = workflow_namespace_key(&workflow_name);
        let conflict = if configs.contains_key(&key) {
            format!(
                "Worker service \"{name}\"'s Workflow namespace conflicts with Durable Object \
                 class \"{key}\"."
            )
        } else if durable_namespace_keys.contains(&key) {
            format!(
                "Workflow ActorNamespace key \"{key}\" conflicts with a Durable Object namespace \
                 unique key."
            )
        } else if !workflow_namespace_keys.insert(key.clone()) {
            format!("Workflow ActorNamespace key \"{key}\" is configured by more than one Worker.")
        } else {
            String::new()
        };
        if !conflict.is_empty() {
            error(conflict);
            continue;
        }
        let mut errors = Vec::new();
        let binding_service = Designator::from_reader(
            workflow.get_binding_service()?,
            format!("Worker \"{name}\"'s Workflow \"{workflow_name}\"'s bindingService"),
            &mut errors,
        )?;
        for error in errors {
            report.service_error(name, error);
        }
        configs.insert(
            key.clone(),
            ActorConfig::Durable {
                unique_key: key,
                // Workflow actors must not be evicted mid-run, and their state is SQL-backed.
                evictable: false,
                enable_sql: true,
                workflow: Some(Box::new(Workflow {
                    name: workflow_name,
                    class_name,
                    binding_service,
                })),
                container: None,
            },
        );
    }
    Ok(())
}

/// The pass after every service exists: for each Workflow the first pass found valid, resolves
/// the engine's actor class and the Workflow's `bindingService`, builds the props that tell the
/// engine which class it runs, and creates the namespace the first pass synthesized as one served
/// by the engine's class (`WorkerService::init_workflow_namespace`).
fn init_workflows(
    config: config::Reader<'_>,
    services: &LinkedHashMap<String, Service>,
    actor_configs: &ActorConfigs,
    report: &Reporter,
) -> Result<()> {
    for service_conf in config.get_services().map_err(capnp_error)? {
        let name = text(service_conf.get_name())?;
        if report.is_refused(&name) {
            continue;
        }
        let Ok(service::Which::Worker(worker_conf)) = service_conf.which() else {
            continue;
        };
        let result = worker_conf.map_err(capnp_error).and_then(|worker_conf| {
            if !worker_conf.has_workflows_engine() {
                return Ok(());
            }
            let conf = worker_conf.get_workflows_engine().map_err(capnp_error)?;
            init_service_workflows(&name, conf, services, actor_configs, report)
        });
        tolerate_deployment(report, &name, result)?;
    }
    Ok(())
}

/// [`init_workflows`] for the worker `name`, whose `workflowsEngine` is `conf`.
fn init_service_workflows(
    name: &str,
    conf: workflows_engine::Reader<'_>,
    services: &LinkedHashMap<String, Service>,
    actor_configs: &ActorConfigs,
    report: &Reporter,
) -> Result<()> {
    let Some(Service::Worker(app)) = services.get(name) else {
        report.service_error(
            name,
            format!("Worker service \"{name}\" could not initialize its workflowsEngine."),
        );
        return Ok(());
    };
    let Some(engine) = WorkflowEngine::resolve(name, conf, app, services, report)? else {
        return Ok(());
    };
    for (key, config) in actor_configs.get(name).into_iter().flatten() {
        let ActorConfig::Durable {
            workflow: Some(workflow),
            ..
        } = config
        else {
            continue;
        };
        engine.init_workflow(workflow, key, config)?;
    }
    Ok(())
}

/// Converts a setup failure for a deployment service into a reported config error.
///
/// The error marks that service as broken. A setup failure for a node-owned service is returned.
fn tolerate_deployment(report: &Reporter, name: &str, result: Result<()>) -> Result<()> {
    match result {
        Err(error) if report.from_deployment(name) => {
            report.service_error(name, error.description());
            Ok(())
        }
        result => result,
    }
}

/// One worker's `workflowsEngine`, resolved: the app worker whose Workflows it runs, the engine
/// worker and the name of its class.
struct WorkflowEngine<'a> {
    /// The app worker's service name, which the errors are reported under.
    name: &'a str,
    app: &'a Rc<WorkerService>,
    engine: &'a Rc<WorkerService>,
    engine_name: String,
    engine_class: Option<String>,
    services: &'a LinkedHashMap<String, Service>,
    report: &'a Reporter,
}

impl<'a> WorkflowEngine<'a> {
    /// Resolves `conf`'s `actorClass` to its worker, or none after reporting why it cannot be
    /// (nothing, after the first pass reported the class missing).
    fn resolve(
        name: &'a str,
        conf: workflows_engine::Reader<'_>,
        app: &'a Rc<WorkerService>,
        services: &'a LinkedHashMap<String, Service>,
        report: &'a Reporter,
    ) -> Result<Option<Self>> {
        if !conf.has_actor_class() {
            return Ok(None);
        }
        let designator = conf.get_actor_class().map_err(capnp_error)?;
        let engine_name = text(designator.get_name())?;
        if engine_name.is_empty() {
            return Ok(None);
        }
        if !matches!(
            designator.get_props().which(),
            Ok(service_designator::props::Which::Empty(()))
        ) {
            report.service_error(
                name,
                "workflowsEngine.actorClass must not specify props; Workflow props are supplied \
                 by the runtime.",
            );
            return Ok(None);
        }
        let Some(engine_service) = services.get(&engine_name) else {
            report.service_reference_error(
                name,
                &engine_name,
                format!(
                    "workflowsEngine.actorClass refers to a service \"{engine_name}\", but no \
                     such service is defined."
                ),
            );
            return Ok(None);
        };
        if report.is_refused(&engine_name) {
            report.warn_binds_refused(Some(name), &engine_name);
            return Ok(None);
        }
        let Service::Worker(engine) = engine_service else {
            report.service_reference_error(
                name,
                &engine_name,
                format!(
                    "workflowsEngine.actorClass refers to service \"{engine_name}\", but it is \
                     not a Worker."
                ),
            );
            return Ok(None);
        };
        let engine_class = optional_text(designator.has_entrypoint(), designator.get_entrypoint())?;
        Ok(Some(Self {
            name,
            app,
            engine,
            engine_name,
            engine_class,
            services,
            report,
        }))
    }

    /// Creates the namespace backing `workflow`, keyed `key`, on the app worker; or reports why it
    /// cannot.
    fn init_workflow(&self, workflow: &Workflow, key: &str, config: &ActorConfig) -> Result<()> {
        let (workflow_name, class_name) = (workflow.name.as_str(), workflow.class_name.as_str());
        if self.app.has_actor_class(key) {
            self.report.service_error(
                self.name,
                format!(
                    "Workflow \"{workflow_name}\" namespace \"{key}\" conflicts with an exported \
                     Durable Object class."
                ),
            );
            return Ok(());
        }
        if !self.app.has_workflow_class(class_name) {
            self.report.service_error(
                self.name,
                format!(
                    "Workflow \"{workflow_name}\" refers to class \"{class_name}\", but the \
                     Worker exports no such WorkflowEntrypoint."
                ),
            );
            return Ok(());
        }
        let Some(disk) = self.binding_storage(workflow_name, &workflow.binding_service) else {
            return Ok(());
        };

        // The one engine class serves every Workflow, so a Workflow's identity travels in its
        // actors' props: `workflowClass` is a stub to the app worker's `WorkflowEntrypoint` (the
        // user code the engine runs), `workflowClassName` and `workflowName` name it. That is
        // why `workflowsEngine.actorClass` may carry no props of its own.
        let names = serde_json::json!({
            "workflowClassName": class_name,
            "workflowName": workflow_name,
        });
        let mut props = ffi::frankenvalue_from_json(&names.to_string());
        ffi::frankenvalue_set_service_stub(
            props.as_mut(),
            "workflowClass",
            SubrequestChannel::new(self.app.loopback_entrypoint(Some(class_name))?),
        );

        let engine_class = self.engine_class.as_deref();
        let Some(actor_class) = self.engine.actor_class(engine_class, Some(props), false) else {
            self.report.service_reference_error(
                self.name,
                &self.engine_name,
                format!(
                    "workflowsEngine.actorClass refers to service \"{}\" with Durable Object \
                     entrypoint \"{}\", but no such class is exported.",
                    self.engine_name,
                    engine_class.unwrap_or("default")
                ),
            );
            return Ok(());
        };
        // The namespace's storage is the `bindingService` worker's directory.
        let storage_path = match self.services.get(disk) {
            Some(Service::Disk(disk)) => disk.writable_path(),
            _ => None,
        };
        if storage_path.is_none() {
            self.report.service_error(
                self.name,
                format!(
                    "Workflow ActorNamespace \"{key}\" could not resolve its bindingService's \
                     durableObjectStorage.localDisk."
                ),
            );
        }
        // Restore-token persistence follows the engine's compatibility flags, not the app's.
        self.app.init_workflow_namespace(
            key,
            config.clone(),
            actor_class,
            storage_path,
            self.engine,
        );
        Ok(())
    }

    /// The `localDisk` storage service of the worker a Workflow's `bindingService` names (which
    /// the Workflow's namespace takes), once the worker is checked to export the stateless
    /// entrypoint the designator names; or none after reporting why it cannot serve.
    fn binding_storage(&self, workflow_name: &str, designator: &Designator) -> Option<&'a str> {
        let binding_name = &designator.service;
        let Some(binding_service) = self.services.get(binding_name) else {
            self.report.service_reference_error(
                self.name,
                binding_name,
                format!(
                    "Workflow \"{workflow_name}\"'s bindingService refers to a service \
                     \"{binding_name}\", but no such service is defined."
                ),
            );
            return None;
        };
        if self.report.is_refused(binding_name) {
            self.report
                .warn_binds_refused(Some(self.name), binding_name);
            return None;
        }
        let Service::Worker(binding) = binding_service else {
            self.report.service_reference_error(
                self.name,
                binding_name,
                format!(
                    "Workflow \"{workflow_name}\"'s bindingService refers to service \
                     \"{binding_name}\", but it is not a Worker."
                ),
            );
            return None;
        };
        let entrypoint = designator.entrypoint.as_deref();
        if !binding.has_stateless_entrypoint(entrypoint) {
            self.report.service_reference_error(
                self.name,
                binding_name,
                format!(
                    "Workflow \"{workflow_name}\"'s bindingService Worker does not export \
                     WorkerEntrypoint \"{}\".",
                    entrypoint.unwrap_or("default")
                ),
            );
            return None;
        }
        let disk = binding.storage();
        if disk.is_none() {
            self.report.service_error(
                self.name,
                format!(
                    "Workflow \"{workflow_name}\"'s bindingService Worker must configure \
                     durableObjectStorage.localDisk; in-memory and absent storage are unsupported."
                ),
            );
        }
        disk
    }
}

/// What a `ServiceDesignator` in the config of `referrer` (a service, or with `None` a socket)
/// resolves to, or the invalid-config stand-in after the error was reported.
pub fn lookup_service(
    services: &LinkedHashMap<String, Service>,
    report: &Reporter,
    referrer: Option<&str>,
    designator: &Designator,
) -> Rc<dyn Channel> {
    let Designator {
        service: target,
        entrypoint,
        props_json,
        error_context: context,
    } = designator;
    let Some(service) = services.get(target) else {
        report.reference_error(
            referrer,
            target,
            format!("{context} refers to a service \"{target}\", but no such service is defined."),
        );
        return Rc::new(InvalidConfigChannel);
    };
    if report.is_refused(target) {
        report.warn_binds_refused(referrer, target);
        return Rc::new(InvalidConfigChannel);
    }
    let props = configured_props(props_json.as_deref());

    if let Service::Assets(assets) = service
        && entrypoint.as_deref().is_none_or(|e| e == "AssetWorker")
    {
        return assets.channel(entrypoint.is_some());
    }
    let Service::Worker(worker) = service else {
        if let Some(entrypoint) = entrypoint {
            report.reference_error(
                referrer,
                target,
                format!(
                    "{context} refers to service \"{target}\" with a named entrypoint \
                 \"{entrypoint}\", but \"{target}\" is not a Worker, so does not have any \
                 named entrypoints."
                ),
            );
        } else if !ffi::frankenvalue_is_empty(&props) {
            report.reference_error(
                referrer,
                target,
                format!(
                    "{context} refers to service \"{target}\" and provides a `props` value, but \
                 \"{target}\" is not a Worker, so cannot accept `props`"
                ),
            );
        }
        return service.channel();
    };
    if let Some(channel) = worker.entrypoint(entrypoint.as_deref(), Some(props), false) {
        channel
    } else if let Some(entrypoint) = entrypoint {
        report.reference_error(
            referrer,
            target,
            format!(
                "{context} refers to service \"{target}\" with a named entrypoint \
             \"{entrypoint}\", but \"{target}\" has no such named entrypoint."
            ),
        );
        Rc::new(InvalidConfigChannel)
    } else {
        report.reference_error(
            referrer,
            target,
            format!(
                "{context} refers to service \"{target}\", but does not specify an \
             entrypoint, and the service does not have a default entrypoint."
            ),
        );
        Rc::new(InvalidConfigChannel)
    }
}

/// A configured designator's props, empty for `props.empty`: only a `ctx.exports` template goes
/// without props, and a configured binding is never one.
fn configured_props(props_json: Option<&str>) -> KjOwn<ffi::Frankenvalue> {
    props_json.map_or_else(ffi::frankenvalue_new, ffi::frankenvalue_from_json)
}

/// What a `ServiceDesignator` naming a Durable Object class in the config of service `referrer`
/// resolves to, or the invalid-config stand-in after the error was reported.
pub fn lookup_actor_class(
    services: &LinkedHashMap<String, Service>,
    report: &Reporter,
    referrer: Option<&str>,
    designator: &Designator,
) -> Rc<dyn ActorClass> {
    let Designator {
        service: target,
        entrypoint,
        props_json,
        error_context: context,
    } = designator;
    let Some(service) = services.get(target) else {
        report.reference_error(
            referrer,
            target,
            format!("{context} refers to a service \"{target}\", but no such service is defined."),
        );
        return Rc::new(InvalidConfigActorClass);
    };
    if report.is_refused(target) {
        report.warn_binds_refused(referrer, target);
        return Rc::new(InvalidConfigActorClass);
    }
    let props = configured_props(props_json.as_deref());

    let Service::Worker(worker) = service else {
        if let Some(entrypoint) = entrypoint {
            report.reference_error(
                referrer,
                target,
                format!(
                    "{context} refers to service \"{target}\" with a named Durable Object \
                 entrypoint \"{entrypoint}\", but \"{target}\" is not a Worker, so does not \
                 have any named entrypoints."
                ),
            );
        } else {
            report.reference_error(
                referrer,
                target,
                format!(
                    "{context} refers to service \"{target}\" as a Durable Object class, but \
                 \"{target}\" is not a Worker, so cannot be used as a class."
                ),
            );
        }
        return Rc::new(InvalidConfigActorClass);
    };
    if let Some(class) = worker.actor_class(entrypoint.as_deref(), Some(props), false) {
        class
    } else if let Some(entrypoint) = entrypoint {
        report.reference_error(
            referrer,
            target,
            format!(
                "{context} refers to service \"{target}\" with a Durable Object entrypoint \
             \"{entrypoint}\", but \"{target}\" has no such exported entrypoint class."
            ),
        );
        Rc::new(InvalidConfigActorClass)
    } else {
        report.reference_error(
            referrer,
            target,
            format!(
                "{context} refers to service \"{target}\", but does not specify an \
             entrypoint, and the service does export a Durable Object class as its \
             default entrypoint."
            ),
        );
        Rc::new(InvalidConfigActorClass)
    }
}

/// A worker thread receives the validated services, including their inbound listeners.
/// Other servers bind the listeners before compiling the services.
pub enum WorkerConfigs<'a> {
    Eager(HashMap<String, Vec<ffi::InboundListener>>),
    Coordinator(HashMap<String, Vec<ffi::InboundListener>>),
    Replicate(&'a ThreadConfig),
}

impl WorkerConfigs<'_> {
    fn startup(&mut self, name: &str) -> Option<WorkerStartup> {
        Some(match self {
            Self::Eager(listeners) => {
                WorkerStartup::Eager(listeners.remove(name).unwrap_or_default())
            }
            Self::Coordinator(listeners) => {
                WorkerStartup::Coordinator(listeners.remove(name).unwrap_or_default())
            }
            Self::Replicate(config) => WorkerStartup::Replica {
                metadata: Arc::clone(config.workers.get(name)?),
                broken: config.broken_services.contains(name),
            },
        })
    }
}

impl Server {
    /// Builds the service graph: the actor configs, then every service in config order, then
    /// the links. Config errors go to `report`; the graph exists either way, so that the CLI can
    /// report every error before it refuses to serve.
    ///
    /// `broken_services` names services already known to be broken on the coordinator (for
    /// `--multithreaded` worker threads).
    #[expect(clippy::too_many_lines, reason = "the config's passes, in order")]
    pub async fn start(
        factory: Rc<Factory>,
        overrides: &Overrides,
        report: Reporter,
        mut workers: WorkerConfigs<'_>,
        cluster_init: Option<ClusterInit>,
        multithread: Option<MultithreadRole>,
        broken_services: &HashSet<String>,
    ) -> Result<Rc<Self>> {
        let message = factory.config()?;
        let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
        report.set_node_services(config)?;

        // First pass: the actor configs, which bindings to other workers' classes are checked
        // against.
        let actor_configs =
            collect_actor_configs(config, factory.experimental(), &report).map_err(capnp_error)?;

        // Second pass: the services.
        let mut services = Services::default();
        let service_confs = config.get_services().map_err(capnp_error)?;
        for (index, service_conf) in (0..).zip(service_confs) {
            let name = text(service_conf.get_name())?;
            if report.is_refused(&name) {
                services.insert(name, Service::Leaf(Rc::new(InvalidConfigChannel)));
                continue;
            }
            let service = make_service(
                &factory,
                &name,
                index,
                service_conf,
                &actor_configs,
                &mut workers,
                overrides,
                &report,
            )
            .await;
            let service = match service {
                Err(error)
                    if report.from_deployment(&name)
                        || error.exception_type() == cxx::KjExceptionType::Overloaded =>
                {
                    invalid_on_error(&name, &report, Err(error))
                }
                service => service?,
            };
            services.insert(name, service);
        }

        if !services.0.contains_key("internet") {
            let internet = crate::services::make_default_network_service(
                &factory,
                config.get_internet_proxy().map_err(capnp_error)?,
                &report,
            );
            services.0.insert(
                "internet".to_owned(),
                invalid_on_error("internet", &report, internet.map(Service::Leaf)),
            );
        }

        let cluster = match cluster_init {
            Some(ClusterInit::Coordinator { address }) if config.has_cluster() => {
                let storage_root = cluster_storage_root(&services, config);
                let node = make_cluster(&factory, config, address, storage_root, &report)?;
                if let Some(node) = &node {
                    // Actor databases open only under a lease, which the lease thread keeps from
                    // here on, however long linking takes: it watches the event loop only once the
                    // node serves (`ClusterNode::ready`).
                    node.cluster
                        .join()
                        .await
                        .map_err(|e| kj::failed!("joining the cluster: {e}"))?;
                }
                node
            }
            Some(ClusterInit::Worker(shared)) => {
                Some(ClusterNode::for_worker(Rc::clone(&factory), shared)?)
            }
            _ => None,
        };

        let multithreaded = multithread.is_some() || !matches!(workers, WorkerConfigs::Eager(_));

        // Every service exists: wire each worker's Workflows to the engine that runs them before
        // attaching multithreaded roles and linking namespaces in Pass 3.
        init_workflows(config, &services.0, &actor_configs, &report)?;
        if let Some(role) = &multithread {
            for worker in services.0.values().filter_map(Service::as_worker) {
                for (_, namespace) in worker.namespaces() {
                    namespace.set_multithread(role.clone());
                }
            }
        }
        cluster_services(
            config,
            &mut services,
            cluster.as_ref(),
            multithread.as_ref(),
            overrides,
            &factory,
            &report,
        )?;

        let instance_id = cluster.as_ref().map_or("", |node| node.cluster.node());
        let otlp = OtlpTracing::from_config(&factory, config, &services, instance_id, &report)?;

        let server = Rc::new(Self {
            report,
            otlp,
            services,
            namespaces_by_unique_key: OnceCell::new(),
            worker_loaders: RefCell::new(WorkerLoaders::default()),
            blob_cache_sweeper: OnceCell::new(),
            cluster,
            multithreaded,
            factory,
        });
        let handle = Box::new(ServerHandle(Rc::downgrade(&server)));
        ffi::factory_set_server(server.factory.raw(), handle);

        // Third pass: link worker channels first so binding and reference errors are recorded
        // before attaching winning namespaces to the cluster and opening their storage.
        let mut worker_storage = Vec::new();
        for (name, worker) in server.workers() {
            match server.link_worker_channels(name, worker) {
                Ok(storage_path) => {
                    worker_storage.push((name.to_owned(), Rc::clone(worker), storage_path));
                }
                Err(error) => tolerate_deployment(&server.report, name, Err(error))?,
            }
        }
        for (name, service) in &server.services.0 {
            if let Service::Assets(assets) = service {
                assets.link(|d| lookup_service(&server.services.0, &server.report, Some(name), d));
            }
        }

        // Mark workers already known to be broken before picking cluster winners so
        // `ActorNamespace::is_broken()` also reflects broken Workflow engine workers.
        server.mark_broken_workers(broken_services);
        let cluster_winners = server.attach_cluster_namespaces();
        for (name, worker, storage_path) in worker_storage {
            tolerate_deployment(
                &server.report,
                &name,
                worker.link_namespaces(storage_path.as_deref()),
            )?;
        }

        server.finalize_workers(broken_services, cluster_winners);
        server.report.report_broken();
        if !server.report.refuses()
            && multithread
                .as_ref()
                .is_none_or(MultithreadRole::is_coordinator)
        {
            let message = server.factory.config()?;
            let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
            let dirs = kv_blob_cache_dirs(config, &server.services, &server.report)?;
            if !dirs.is_empty() {
                let current_gen = server.factory.bundled_process_id();
                let task = spawn_kv_blob_cache_sweeper(&server.factory, dirs, current_gen);
                let _ = server.blob_cache_sweeper.set(task);
            }
        }
        Ok(server)
    }

    /// Marks workers known to be broken from config/linking errors or coordinator-reported
    /// failures.
    fn mark_broken_workers(&self, broken_services: &HashSet<String>) {
        for (name, worker) in self.workers() {
            if self.report.is_broken(name) || broken_services.contains(name) {
                worker.set_broken();
            }
        }
    }

    /// Collects the winning healthy durable namespace per `uniqueKey` (last healthy worker wins).
    fn healthy_unique_key_namespaces(&self) -> HashMap<String, Rc<ActorNamespace>> {
        let mut winners = HashMap::new();
        for (_, worker) in self.workers() {
            for (_, namespace) in worker.namespaces() {
                if namespace.is_broken() {
                    continue;
                }
                if let Some(unique_key) = namespace.unique_key() {
                    winners.insert(unique_key.to_owned(), namespace);
                }
            }
        }
        winners
    }

    /// Attaches only the winning healthy durable namespace per `uniqueKey` to the cluster before
    /// [`WorkerService::link_namespaces`] opens storage, and returns those winners so
    /// [`Self::finalize_workers`] indexes only cluster-attached namespaces.
    fn attach_cluster_namespaces(&self) -> Option<HashMap<String, Rc<ActorNamespace>>> {
        let cluster = self.cluster.as_ref()?;
        let winners = self.healthy_unique_key_namespaces();
        for namespace in winners.values() {
            namespace.set_cluster(Rc::clone(cluster));
        }
        Some(winners)
    }

    /// Marks broken workers and indexes surviving, healthy durable namespaces by `uniqueKey`.
    ///
    /// Runs after Pass 3 linking so duplicate replacements, deployment link failures,
    /// coordinator-reported `broken_services`, and Workflow namespaces whose engine worker broke
    /// are all excluded from `namespaces_by_unique_key` and cluster alarm serving.
    fn finalize_workers(
        &self,
        broken_services: &HashSet<String>,
        cluster_winners: Option<HashMap<String, Rc<ActorNamespace>>>,
    ) {
        // Re-mark broken workers in case `link_namespaces` failed for a tolerated deployment.
        self.mark_broken_workers(broken_services);

        let namespaces_by_unique_key = match cluster_winners {
            Some(mut winners) => {
                winners.retain(|_, namespace| !namespace.is_broken());
                winners
            }
            None => self.healthy_unique_key_namespaces(),
        };
        if self.cluster.is_some() {
            for namespace in namespaces_by_unique_key.values() {
                namespace.register_cluster_alarms();
            }
        }
        let inserted = self
            .namespaces_by_unique_key
            .set(namespaces_by_unique_key)
            .is_ok();
        debug_assert!(inserted, "namespaces_by_unique_key populated twice");
    }

    /// Resolves everything `worker`'s config names into its channel table and returns the
    /// directory of its `localDisk` Durable Object storage service, if any.
    fn link_worker_channels(
        self: &Rc<Self>,
        name: &str,
        worker: &Rc<WorkerService>,
    ) -> Result<Option<String>> {
        let Some(pending) = worker.take_pending_link() else {
            return Err(kj::failed!("service \"{name}\" was already linked"));
        };
        let report = &self.report;
        let services = &self.services.0;
        let lookup =
            |designator: &Designator| lookup_service(services, report, Some(name), designator);
        let lookup_class =
            |designator: &Designator| lookup_actor_class(services, report, Some(name), designator);

        // Every loop has its own channels, in the order the coordinator numbered them.
        let mut table = ChannelTable::default();
        table.set_global_outbound(SubrequestChannel::new(lookup(&pending.global_outbound)));
        for designator in &pending.bindings.subrequest {
            table.add_subrequest(SubrequestChannel::new(lookup(designator)));
        }
        for entrypoint in &pending.loopback.subrequest_entrypoints {
            table.add_subrequest(SubrequestChannel::new(
                worker.loopback_entrypoint(entrypoint.as_deref())?,
            ));
        }
        // The access binding's entrypoint is a template: its props are each request's identity.
        let access_binding_channel = if let Some(designator) = &pending.access_binding
            && let Some(channel) = self.access_binding(name, designator)?
        {
            Some(table.add_subrequest(SubrequestChannel::new(channel)))
        } else {
            None
        };

        for designator in &pending.bindings.actor_classes {
            table.add_actor_class(ActorClassChannel::new(lookup_class(designator)));
        }
        for class_name in &pending.loopback.actor_classes {
            table.add_actor_class(ActorClassChannel::new(
                worker.loopback_actor_class(class_name)?,
            ));
        }

        // A namespace binding whose service or class does not exist was reported by the
        // bindings compiler; its channel stays empty.
        let mut actor: Vec<Option<Rc<ActorNamespace>>> = Vec::new();
        for designator in &pending.bindings.actors {
            if let Some(service) = &designator.service
                && report.is_refused(service)
            {
                report.warn_binds_refused(Some(name), service);
            }
            let target = match &designator.service {
                Some(service) => services.get(service).and_then(Service::as_worker),
                None => Some(worker),
            };
            actor.push(target.and_then(|target| target.namespace(&designator.class_name)));
        }
        for class_name in &pending.loopback.actor_namespaces {
            actor.push(worker.namespace(class_name));
        }

        let cache = pending.cache_api_outbound.as_ref().map(lookup);

        let storage_path = self.storage_path(name, pending.storage.as_deref());

        let tail = |designator: &Designator| self.tail(name, designator);
        let mut tails: Vec<_> = pending.tails.iter().filter_map(tail).collect();
        let mut streaming_tails: Vec<_> = pending.streaming_tails.iter().filter_map(tail).collect();
        // Without tail workers, the tails are only looked up, for their config errors.
        if !self.factory.tail_workers() {
            tails.clear();
            streaming_tails.clear();
        }

        let worker_loaders = pending
            .bindings
            .worker_loaders
            .iter()
            .map(|designator| self.worker_loader(name, designator))
            .collect();

        worker.link_channels(LinkedChannels {
            tables: table.finish()?,
            actor,
            first_with_props: FirstWithProps::default(),
            cache,
            tails,
            streaming_tails,
            worker_loaders,
            access_binding_channel,
            has_debug_port: pending.bindings.has_debug_port,
            server: Rc::downgrade(self),
            abort_isolate: None,
        })?;
        Ok(storage_path)
    }

    /// The entrypoint of the `accessBindingService` `designator` of worker `name`, or `None`
    /// after reporting why there is none.
    fn access_binding(
        &self,
        name: &str,
        designator: &Designator,
    ) -> Result<Option<Rc<dyn Channel>>> {
        let target = &designator.service;
        let context = &designator.error_context;
        let entrypoint = designator.entrypoint.as_deref();
        if self.report.is_refused(target) {
            self.report.warn_binds_refused(Some(name), target);
            return Ok(Some(Rc::new(InvalidConfigChannel)));
        }
        let error = match self.services.0.get(target) {
            Some(Service::Worker(worker)) if worker.has_loopback_entrypoint(entrypoint) => {
                return worker.loopback_entrypoint(entrypoint).map(Some);
            }
            Some(Service::Worker(_)) => match entrypoint {
                Some(entrypoint) => format!(
                    "{context} refers to service \"{target}\" with a named entrypoint \
                     \"{entrypoint}\", but \"{target}\" has no such named entrypoint."
                ),
                None => format!(
                    "{context} refers to service \"{target}\", but does not specify an \
                     entrypoint, and the service does not have a default entrypoint."
                ),
            },
            Some(_) => format!("{context} refers to service \"{target}\", but it is not a Worker."),
            None => {
                format!(
                    "{context} refers to a service \"{target}\", but no such service is defined."
                )
            }
        };
        self.report.reference_error(Some(name), target, error);
        Ok(None)
    }

    /// The channel of the tail worker `designator` of worker `name`, or `None` for a tail that
    /// could only fail, which would fail every request it tails: one whose service is missing
    /// (the lookup reported it) or already known to be broken. A worker found broken later is
    /// skipped when a request starts (`WorkerService::start_tail`).
    fn tail(&self, name: &str, designator: &Designator) -> Option<Rc<dyn Channel>> {
        let channel = lookup_service(&self.services.0, &self.report, Some(name), designator);
        let target = &designator.service;
        (self.services.0.contains_key(target)
            && !self.report.is_broken(target)
            && !self.report.is_refused(target))
        .then_some(channel)
    }

    /// The directory a worker's Durable Objects persist to: the writable path of its
    /// `durableObjectStorage` disk service. `None` for in-memory storage, and after reporting a
    /// disk service that is missing, read-only, or not a disk.
    fn storage_path(&self, name: &str, disk_name: Option<&str>) -> Option<String> {
        let disk_name = disk_name?;
        match self.services.0.get(disk_name) {
            Some(Service::Disk(disk)) => {
                let path = disk.writable_path();
                if path.is_none() {
                    self.report.service_error(
                        name,
                        format!(
                            "durableObjectStorage config refers to the disk service \
                             \"{disk_name}\", but that service is defined read-only."
                        ),
                    );
                }
                path.map(str::to_owned)
            }
            Some(_) => {
                self.report.service_error(
                    name,
                    format!(
                        "durableObjectStorage config refers to the service \"{disk_name}\", \
                         but that service is not a local disk service."
                    ),
                );
                None
            }
            None => {
                self.report.service_error(
                    name,
                    format!(
                        "durableObjectStorage config refers to a service \"{disk_name}\", but \
                         no such service is defined."
                    ),
                );
                None
            }
        }
    }

    /// The loader namespace of one `workerLoader` binding: shared with every binding of the same
    /// id, or the binding's own when it has none.
    fn worker_loader(
        self: &Rc<Self>,
        service: &str,
        designator: &WorkerLoaderDesignator,
    ) -> Rc<WorkerLoaderNamespace> {
        let mut loaders = self.worker_loaders.borrow_mut();
        let create = || {
            WorkerLoaderNamespace::new(
                Rc::downgrade(self),
                designator.name.clone(),
                designator.memory_limit_mb,
            )
        };
        if let Some(id) = &designator.id {
            let loader = loaders.by_id.entry(id.clone()).or_insert_with(create);
            if loader.memory_limit_mb() != designator.memory_limit_mb {
                self.report.service_error(
                    service,
                    format!(
                        "workerLoader bindings sharing id \"{id}\" must specify the same \
                         limits.memoryMb."
                    ),
                );
            }
            return Rc::clone(loader);
        }
        let loader = create();
        loaders.anonymous.push(Rc::clone(&loader));
        loader
    }
}

/// Replaces a service that fails construction with one that rejects every request.
///
/// The construction error is reported against `name`. Deployment attribution can let the server
/// serve the replacement; an error in a node-owned service counts toward refusal.
fn invalid_on_error(name: &str, report: &Reporter, service: Result<Service>) -> Service {
    match service {
        Ok(service) => service,
        Err(error) => {
            report.service_error(name, error.description());
            Service::Leaf(Rc::new(InvalidConfigChannel))
        }
    }
}

/// The second pass for one service: what its config says it serves.
#[expect(
    clippy::too_many_arguments,
    reason = "everything one service takes from the config pass"
)]
async fn make_service(
    factory: &Rc<Factory>,
    name: &str,
    index: u32,
    conf: service::Reader<'_>,
    actor_configs: &ActorConfigs,
    workers: &mut WorkerConfigs<'_>,
    overrides: &Overrides,
    report: &Reporter,
) -> Result<Service> {
    match conf.which() {
        Ok(service::Which::Unspecified(())) => {
            report.error_in(
                name,
                format!("Service named \"{name}\" does not specify what to serve."),
            );
            Ok(Service::Leaf(Rc::new(InvalidConfigChannel)))
        }
        Ok(service::Which::External(external)) => {
            let external = external.map_err(capnp_error)?;
            // The command line's overrides are for the node's own services.
            let address = overrides
                .externals
                .get(name)
                .filter(|_| !report.from_deployment(name))
                .map(String::as_str);
            Ok(invalid_on_error(
                name,
                report,
                crate::services::make_external_service(name, external, address, factory)
                    .map(Service::Leaf),
            ))
        }
        Ok(service::Which::Network(network)) => {
            let network = network.map_err(capnp_error)?;
            Ok(invalid_on_error(
                name,
                report,
                crate::services::make_network_service(network, factory).map(Service::Leaf),
            ))
        }
        Ok(service::Which::Worker(worker)) => {
            let worker = worker.map_err(capnp_error)?;
            // A deployment service that threw during validation has no metadata.
            let Some(startup) = workers.startup(name) else {
                return Ok(Service::Leaf(Rc::new(InvalidConfigChannel)));
            };
            WorkerService::new(
                Rc::clone(factory),
                name,
                index,
                worker,
                actor_configs,
                startup,
                report,
            )
            .await
            .map(Service::Worker)
        }
        Ok(service::Which::Disk(disk)) => {
            let disk = disk.map_err(capnp_error)?;
            let path = overrides
                .directories
                .get(name)
                .filter(|_| !report.from_deployment(name))
                .map(String::as_str);
            Ok(invalid_on_error(
                name,
                report,
                crate::services::make_disk_directory_service(name, disk, path, factory)
                    .map(Service::Disk),
            ))
        }
        Ok(service::Which::Assets(assets)) => {
            if !factory.experimental() {
                report.error_in(
                    name,
                    "Assets services are an experimental feature which may change or go away in \
                     the future. You must run workerd with `--experimental` to use this feature.",
                );
                return Ok(Service::Leaf(Rc::new(InvalidConfigChannel)));
            }
            let assets = assets.map_err(capnp_error)?;
            Ok(invalid_on_error(
                name,
                report,
                crate::services::assets::make_assets_service(name, index, assets, factory, report)
                    .map(Service::Assets),
            ))
        }
        // Made once the cluster, if any, is joined (`cluster_services`).
        Ok(service::Which::Bucket(_) | service::Which::Cache(_)) => {
            Ok(Service::Leaf(Rc::new(InvalidConfigChannel)))
        }
        Err(capnp::NotInSchema(_)) => {
            report.error_in(name, format!(
                "Service named \"{name}\" has unrecognized type. Was the config compiled with a \
                 newer version of the schema?"
            ));
            Ok(Service::Leaf(Rc::new(InvalidConfigChannel)))
        }
    }
}

/// Channel tokens, debug-port requests and the REPL's Durable Objects, resolved into the graph.
impl ServerHandle {
    pub(crate) fn resolve_entrypoint(
        &self,
        service_name: &str,
        entrypoint: KjMaybe<&str>,
        props: KjOwn<Frankenvalue>,
        persistent: bool,
    ) -> Result<Box<SubrequestChannel>> {
        let entrypoint: Option<&str> = entrypoint.into();
        self.server()?
            .stub_worker(service_name)?
            .entrypoint(entrypoint, Some(props), persistent)
            .map(SubrequestChannel::new)
            .ok_or_else(|| {
                kj::failed!(
                    "jsg.Error: Stub refers to a an entrypoint of the target service that doesn't \
                     exist: {}",
                    entrypoint.unwrap_or("default")
                )
            })
    }

    pub(crate) fn resolve_actor_class(
        &self,
        service_name: &str,
        class_name: KjMaybe<&str>,
        props: KjOwn<Frankenvalue>,
        persistent: bool,
    ) -> Result<Box<ActorClassChannel>> {
        let class_name: Option<&str> = class_name.into();
        self.server()?
            .stub_worker(service_name)?
            .actor_class(class_name, Some(props), persistent)
            .map(ActorClassChannel::new)
            .ok_or_else(|| {
                kj::failed!(
                    "jsg.Error: Stub refers to a an entrypoint of the target service that doesn't \
                     exist: {}",
                    class_name.unwrap_or("default")
                )
            })
    }

    pub(crate) fn resolve_actor(
        &self,
        unique_key: &str,
        id: KjOwn<ActorIdHandle>,
        persistent: bool,
    ) -> Result<Box<SubrequestChannel>> {
        let server = self.server()?;
        let namespace = server.namespace_by_unique_key(unique_key).ok_or_else(|| {
            kj::failed!(
                "couldn't deserialize actor stub pointing at unknown namespace; namespaceKey = \
                 {unique_key}"
            )
        })?;
        Ok(SubrequestChannel::new(namespace.channel(id, persistent)))
    }

    /// The debug port's `getEntrypoint`: any service, a worker's by entrypoint. Its errors name
    /// what the request asked for, where a channel token's name the stub.
    pub(crate) fn resolve_debug_entrypoint(
        &self,
        service_name: &str,
        entrypoint: KjMaybe<&str>,
        props: KjMaybe<KjOwn<Frankenvalue>>,
    ) -> Result<Box<SubrequestChannel>> {
        let entrypoint: Option<&str> = entrypoint.into();
        let props: Option<KjOwn<Frankenvalue>> = props.into();
        let server = self.server()?;
        let service = server.debug_service(service_name)?;
        let Some(worker) = service.as_worker() else {
            if entrypoint.is_some() {
                return Err(kj::failed!(
                    "jsg.Error: Worker does not support named entrypoints"
                ));
            }
            return Ok(SubrequestChannel::new(match props {
                Some(props) => service.channel().for_props(props, false)?,
                None => service.channel(),
            }));
        };
        worker
            .entrypoint(
                entrypoint,
                Some(props.unwrap_or_else(ffi::frankenvalue_new)),
                false,
            )
            .map(SubrequestChannel::new)
            .ok_or_else(|| {
                kj::failed!(
                    "jsg.Error: Worker does not export an entrypoint named \"{}\"",
                    entrypoint.unwrap_or("(default)")
                )
            })
    }

    pub(crate) fn resolve_debug_actor(
        &self,
        service_name: &str,
        class_name: &str,
        actor_id: &str,
    ) -> Result<Box<SubrequestChannel>> {
        let namespace = self.actor_namespace(service_name, class_name)?;
        Ok(SubrequestChannel::new(match namespace.unique_key() {
            Some(_) => namespace.peer_channel(ffi::actor_id_from_hex(actor_id)?, None),
            None => namespace.channel_by_name(actor_id, false),
        }))
    }

    /// The namespace of service `service_name`'s Durable Object class `class_name`, and the id of
    /// its object `key` names.
    pub(crate) fn resolve_actor_key(
        &self,
        service_name: &str,
        class_name: &str,
        key: ActorKey<'_>,
    ) -> Result<(Rc<ActorNamespace>, KjOwn<ActorIdHandle>)> {
        let namespace = self.actor_namespace(service_name, class_name)?;
        let id = match (namespace.unique_key(), key) {
            (Some(unique_key), ActorKey::Name(name)) => {
                ffi::actor_id_from_durable_name(unique_key, name.as_bytes())
            }
            (Some(unique_key), ActorKey::Id(id)) => {
                ffi::actor_id_from_durable_string(unique_key, id)?
            }
            (None, ActorKey::Name(name)) => ffi::actor_id_from_name(name),
            (None, ActorKey::Id(_)) => {
                return Err(kj::failed!(
                    "jsg.TypeError: The objects of the ephemeral Durable Object class \
                     \"{class_name}\" have names, not ids."
                ));
            }
        };
        Ok((namespace, id))
    }

    fn actor_namespace(&self, service_name: &str, class_name: &str) -> Result<Rc<ActorNamespace>> {
        let server = self.server()?;
        let service = server.debug_service(service_name)?;
        let worker = service
            .as_worker()
            .ok_or_else(|| kj::failed!("jsg.Error: Worker does not support Durable Objects"))?;
        worker.namespace(class_name).ok_or_else(|| {
            kj::failed!(
                "jsg.Error: Worker does not export a Durable Object class named \"{class_name}\""
            )
        })
    }
}

/// How the REPL names a Durable Object.
#[derive(Clone, Copy)]
pub enum ActorKey<'a> {
    /// The name `idFromName()` takes; an ephemeral object's name.
    Name(&'a str),
    /// A durable object's id, as `idFromString()` takes it.
    Id(&'a str),
}

/// Builds the `ActorIdHandle` for a cluster peer's `getActor` call.
///
/// Uses `actor_name` (including empty `b""` from `idFromName("")`) only if hashing it under
/// `unique_key` reproduces `actor_id`, so that a peer with a bug cannot rename the object.
fn peer_actor_id(
    unique_key: Option<&str>,
    actor_id: &str,
    actor_name: Option<&[u8]>,
) -> Result<KjOwn<ActorIdHandle>> {
    let named = unique_key
        .zip(actor_name)
        .map(|(key, name)| ffi::actor_id_from_durable_name(key, name))
        .filter(|id| ffi::actor_id_key(id) == actor_id);
    match named {
        Some(id) => Ok(id),
        None => Ok(ffi::actor_id_from_hex(actor_id)?),
    }
}

impl ServerHandle {
    pub(crate) fn resolve_peer_actor(
        &self,
        session: &PeerSession,
        service_name: &str,
        class_name: &str,
        actor_id: &str,
        actor_name: KjMaybe<&[u8]>,
    ) -> Result<Box<SubrequestChannel>> {
        let server = self.server()?;
        let namespace = server
            .debug_service(service_name)?
            .as_worker()
            .and_then(|worker| worker.namespace(class_name))
            .filter(|namespace| namespace.cluster().is_some())
            .ok_or_else(|| {
                kj::failed!(
                    "jsg.Error: no clustered Durable Object class \"{class_name}\" in \
                     \"{service_name}\""
                )
            })?;
        let id = peer_actor_id(namespace.unique_key(), actor_id, actor_name.into())?;
        let session = Rc::clone(&session.requests);
        Ok(SubrequestChannel::new(
            namespace.peer_channel(id, Some(session)),
        ))
    }

    /// A cluster peer's `getEntrypoint`: either the internal System DO alarm
    /// endpoint (`service == ""` and `entrypoint == "system-alarms"`), or a
    /// clustered `cache` service (`entrypoint == ""`).
    pub(crate) fn resolve_peer_entrypoint(
        &self,
        session: &PeerSession,
        service_name: &str,
        entrypoint: &str,
    ) -> Result<Box<SubrequestChannel>> {
        let server = self.server()?;
        let node = server
            .cluster()
            .ok_or_else(|| kj::failed!("jsg.Error: cluster mode is not enabled"))?;
        if service_name.is_empty() && entrypoint == crate::alarm_system::SYSTEM_ALARMS_ENTRYPOINT {
            return Ok(SubrequestChannel::new(Rc::new(SessionService {
                node: Rc::clone(node),
                session: Rc::clone(&session.requests),
                service: node.system_alarms_channel(),
            })));
        }
        if !entrypoint.is_empty() {
            return Err(kj::failed!(
                "jsg.Error: no clustered entrypoint \"{entrypoint}\""
            ));
        }
        if !node.caches.borrow().contains(service_name) {
            return Err(kj::failed!(
                "jsg.Error: no clustered cache \"{service_name}\""
            ));
        }
        Ok(SubrequestChannel::new(Rc::new(SessionService {
            node: Rc::clone(node),
            session: Rc::clone(&session.requests),
            service: server.debug_service(service_name)?.channel(),
        })))
    }

    /// An in-process `--multithreaded` loop session's `getActor`: binds a channel to the actor
    /// owned by this worker thread, preserving `actor_name` (including empty `""`) and `origin`.
    pub(crate) fn resolve_loop_actor(
        &self,
        service_name: &str,
        class_name: &str,
        actor_id: &str,
        actor_name: KjMaybe<&[u8]>,
        origin: ffi::LoopOrigin,
    ) -> Result<Box<SubrequestChannel>> {
        let namespace = self.actor_namespace(service_name, class_name)?;
        let id = match namespace.unique_key() {
            Some(unique_key) => ffi::actor_id_for_alarm(unique_key, actor_id, actor_name)?,
            None => ffi::actor_id_from_name(actor_id),
        };
        let channel = if namespace.cluster().is_some() {
            namespace.local_routed_channel(id, origin)
        } else {
            namespace.local_actor_channel(id)
        };
        Ok(SubrequestChannel::new(channel))
    }

    /// An in-process `--multithreaded` loop session's `getEntrypoint`: a coordinator-hosted
    /// service (such as a `cache` service).
    pub(crate) fn resolve_loop_service(
        &self,
        service_name: &str,
    ) -> Result<Box<SubrequestChannel>> {
        Ok(SubrequestChannel::new(
            self.server()?.service_channel(service_name)?,
        ))
    }
}

impl Server {
    /// Channel of the configured service named `service_name` (used by `--multithreaded` worker
    /// threads proxying coordinator-owned services such as `cache` and local-disk `bucket`
    /// services).
    pub(crate) fn service_channel(&self, service_name: &str) -> Result<Rc<dyn Channel>> {
        Ok(self.debug_service(service_name)?.channel())
    }

    /// The service a debug-port request names.
    fn debug_service(&self, service_name: &str) -> Result<&Service> {
        self.services
            .0
            .get(service_name)
            .ok_or_else(|| kj::failed!("jsg.Error: Worker \"{service_name}\" not found"))
    }

    /// The worker a channel token names.
    fn stub_worker(&self, service_name: &str) -> Result<&Rc<WorkerService>> {
        let service = self.services.0.get(service_name).ok_or_else(|| {
            kj::failed!("jsg.Error: Stub refers to a service that doesn't exist: {service_name}")
        })?;
        service.as_worker().ok_or_else(|| {
            kj::failed!("jsg.Error: Stub refers to a service that is not a Worker: {service_name}")
        })
    }
}

#[cfg(test)]
#[path = "config-test.rs"]
pub(crate) mod tests;

/// Replaces the stand-ins of the services made once the cluster, if any, is joined: each `bucket`
/// with the directory it names, of the cluster's bucket or without a cluster of its `localDisk`,
/// and each `cache` with one whose entries the cluster's nodes share, else in its directory.
fn cluster_services(
    config: config::Reader<'_>,
    services: &mut Services,
    cluster: Option<&Rc<ClusterNode>>,
    multithread: Option<&MultithreadRole>,
    overrides: &Overrides,
    factory: &Rc<Factory>,
    report: &Reporter,
) -> Result<()> {
    for conf in config.get_services().map_err(capnp_error)? {
        let name = text(conf.get_name())?;
        let bucket = match conf.which() {
            Ok(service::Which::Bucket(bucket)) => bucket,
            Ok(service::Which::Cache(cache)) => {
                // Keep every cache service (clustered or local disk) on the coordinator so
                // concurrent worker threads never race on disk expiry/rename/unlink.
                if let Some(proxy) = multithread.and_then(|role| {
                    role.coordinator_service_channel(Rc::clone(factory), name.clone())
                }) {
                    services.0.insert(name, Service::Leaf(proxy));
                    continue;
                }
                let cache = cache.map_err(capnp_error)?;
                let path = overrides
                    .directories
                    .get(&name)
                    .filter(|_| !report.from_deployment(&name))
                    .map(String::as_str);
                let made = crate::services::cache::make_cache_service(
                    &name, cache, path, factory, cluster,
                );
                let service = invalid_on_error(&name, report, made.map(Service::Leaf));
                services.0.insert(name, service);
                continue;
            }
            _ => continue,
        };
        let bucket = bucket.map_err(capnp_error)?;
        // Proxy local-disk buckets (`Home::Disk`, non-cluster) to the coordinator just like
        // `Cache` services so concurrent worker threads never race on the local lock file or
        // block their event loops on `flock(2)`.
        if cluster.is_none()
            && let Some(proxy) = multithread
                .and_then(|role| role.coordinator_service_channel(Rc::clone(factory), name.clone()))
        {
            services.0.insert(name, Service::Leaf(proxy));
            continue;
        }
        let disk = text(bucket.get_local_disk())?;
        let disk = match services.0.get(&disk) {
            Some(Service::Disk(disk)) => disk.writable_path().map(PathBuf::from),
            _ => None,
        };
        let home = match (cluster, &disk) {
            (Some(cluster), _) => Home::Cluster(cluster),
            (None, Some(_)) if !factory.experimental() => {
                report.service_error(&name, "A bucket service requires --experimental.");
                continue;
            }
            (None, Some(disk)) => Home::Disk(disk),
            (None, None) => {
                report.service_error(
                    &name,
                    "A bucket service requires Config.cluster, or localDisk naming a writable \
                     disk service.",
                );
                continue;
            }
        };
        let made = crate::services::bucket::make_bucket_service(bucket, home, factory);
        let channel: Rc<dyn Channel> = match made {
            Ok(service) => Rc::new(service),
            Err(error) => {
                report.service_error(&name, error.description());
                continue;
            }
        };
        services.0.insert(name, Service::Leaf(channel));
    }
    Ok(())
}

/// How often the server sweeps KV `BLOB_CACHE` directories to enforce
/// [`KV_BLOB_CACHE_SWEEP_TARGET_BYTES`] across all roots via periodic FIFO-by-mtime eviction
/// (not exact LRU).
const KV_BLOB_CACHE_SWEEP_INTERVAL: Duration = Duration::from_secs(30);

/// Age after which an orphaned `Temporary::beside` `.tmp` file in a KV `BLOB_CACHE` directory is
/// removed during a periodic sweep.
const KV_BLOB_CACHE_TMP_MAX_AGE: Duration = Duration::from_secs(300);

/// Collects writable `<root>/c` directories bound as `BLOB_CACHE` by any healthy KV worker
/// (any worker whose modules include `bundled = "/workerd/kv.js"`).
fn kv_blob_cache_dirs(
    config: config::Reader<'_>,
    services: &Services,
    report: &Reporter,
) -> Result<Vec<PathBuf>> {
    // Under `--watch` tolerant mode, duplicate service names keep the last definition (matching
    // `Server::start`).
    let mut winning_services: HashMap<String, service::Reader<'_>> = HashMap::new();
    for service_conf in config.get_services().map_err(capnp_error)? {
        winning_services.insert(text(service_conf.get_name())?, service_conf);
    }
    let mut dirs = BTreeSet::new();
    for (name, service_conf) in winning_services {
        let Ok(service::Which::Worker(worker_conf)) = service_conf.which() else {
            continue;
        };
        if report.is_broken(&name)
            || report.is_refused(&name)
            || services.0.get(&name).and_then(Service::as_worker).is_none()
        {
            continue;
        }
        let worker_conf = worker_conf.map_err(capnp_error)?;
        let Ok(worker::Which::Modules(modules)) = worker_conf.which() else {
            continue;
        };
        let is_kv = modules.map_err(capnp_error)?.iter().any(|module| {
            matches!(
                module.which(),
                Ok(worker::module::Which::Bundled(Ok(path))) if path == "/workerd/kv.js"
            )
        });
        if !is_kv {
            continue;
        }
        if let Ok(bindings) = worker_conf.get_bindings() {
            for binding in bindings {
                if binding.get_name().ok().and_then(|n| n.to_str().ok()) != Some("BLOB_CACHE") {
                    continue;
                }
                let Ok(worker::binding::Which::Service(Ok(designator))) = binding.which() else {
                    continue;
                };
                let Some(disk_name) = designator.get_name().ok().and_then(|n| n.to_str().ok())
                else {
                    continue;
                };
                if let Some(Service::Disk(disk)) = services.0.get(disk_name)
                    && let Some(root) = disk.writable_root()
                {
                    let root = std::fs::canonicalize(root).unwrap_or_else(|_| root.to_path_buf());
                    dirs.insert(root.join("c"));
                }
            }
        }
    }
    Ok(dirs.into_iter().collect())
}

/// Signals cooperative cancellation to an in-flight blocking sweep when the sweeper task drops.
struct CancelOnDrop(Arc<AtomicBool>);

impl Drop for CancelOnDrop {
    fn drop(&mut self) {
        self.0.store(true, Ordering::Relaxed);
    }
}

/// Spawns one background task that removes stale generation entries under `<root>/c` on startup
/// (retrying on subsequent ticks any directory whose cleanup failed, while avoiding synchronous
/// cache rotation or sweeping during `Server::start()`) and enforces one combined
/// [`KV_BLOB_CACHE_SWEEP_TARGET_BYTES`] budget across all `<root>/c/<current_gen>` directories
/// every [`KV_BLOB_CACHE_SWEEP_INTERVAL`] thereafter via FIFO-by-mtime eviction (not exact LRU),
/// reconciling the shared `BLOB_CACHE` byte counter only when every directory sweeps cleanly.
fn spawn_kv_blob_cache_sweeper(
    factory: &Rc<Factory>,
    dirs: Vec<PathBuf>,
    current_gen: String,
) -> TaskHandle {
    let factory_weak = Rc::downgrade(factory);
    let dirs: Arc<[PathBuf]> = dirs.into();
    let current_gen: Arc<str> = current_gen.into();
    let cancelled = Arc::new(AtomicBool::new(false));
    let cancel_guard = CancelOnDrop(Arc::clone(&cancelled));
    factory.spawn(async move {
        let _cancel_guard = cancel_guard;
        let mut pending_stale: Vec<PathBuf> = dirs.to_vec();
        let gen_startup = Arc::clone(&current_gen);
        let cancelled_startup = Arc::clone(&cancelled);
        let Ok(remaining) = tokio::task::spawn_blocking(move || {
            pending_stale.retain(|dir| {
                cancelled_startup.load(Ordering::Relaxed)
                    || !clean_stale_blob_cache_generations(dir, &gen_startup, &cancelled_startup)
            });
            pending_stale
        })
        .await
        else {
            return;
        };
        let mut pending_stale = remaining;
        loop {
            let committed_before = {
                let Some(factory) = factory_weak.upgrade() else {
                    return;
                };
                factory.sleep(KV_BLOB_CACHE_SWEEP_INTERVAL).await;
                if cancelled.load(Ordering::Relaxed) {
                    return;
                }
                factory.committed_blob_cache_bytes()
            };
            let dirs_run = Arc::clone(&dirs);
            let gen_run = Arc::clone(&current_gen);
            let cancelled_run = Arc::clone(&cancelled);
            let Ok((remaining_stale, swept_bytes)) = tokio::task::spawn_blocking(move || {
                if !pending_stale.is_empty() {
                    pending_stale.retain(|dir| {
                        cancelled_run.load(Ordering::Relaxed)
                            || !clean_stale_blob_cache_generations(dir, &gen_run, &cancelled_run)
                    });
                }
                let swept_bytes = sweep_blob_cache_dirs(
                    &dirs_run,
                    &gen_run,
                    KV_BLOB_CACHE_SWEEP_TARGET_BYTES,
                    KV_BLOB_CACHE_TMP_MAX_AGE,
                    &cancelled_run,
                );
                (pending_stale, swept_bytes)
            })
            .await
            else {
                return;
            };
            pending_stale = remaining_stale;
            if let Some(total_bytes) = swept_bytes
                && !cancelled.load(Ordering::Relaxed)
                && let Some(factory) = factory_weak.upgrade()
            {
                factory.reconcile_blob_cache_bytes(committed_before, total_bytes);
            }
        }
    })
}

/// Selects a writable local disk directory for internal cluster state (such as the System DO alarm
/// index SQLite files), preferring `do-storage` and then a writable disk referenced as a worker's
/// `durableObjectStorage.localDisk` (never falling back to an arbitrary Worker-bound disk service
/// that may be exposed via HTTP or `allowDotfiles`). Diskless setups fall back to a private temp
/// directory. Avoids any subdirectory name that collides with a configured Durable Object
/// namespace `uniqueKey` or an existing `.cluster` namespace directory.
fn cluster_storage_root(services: &Services, config: config::Reader<'_>) -> Option<PathBuf> {
    let mut do_disks: HashSet<String> = HashSet::new();
    let mut unique_keys: HashSet<String> = HashSet::new();
    if let Ok(conf_services) = config.get_services() {
        for service in conf_services {
            let Ok(service::Which::Worker(Ok(worker))) = service.which() else {
                continue;
            };
            if let Ok(worker::durable_object_storage::Which::LocalDisk(Ok(disk))) =
                worker.get_durable_object_storage().which()
                && let Ok(name) = disk.to_str()
            {
                do_disks.insert(name.to_owned());
            }
            if let Ok(namespaces) = worker.get_durable_object_namespaces() {
                for ns in namespaces {
                    if let Ok(worker::durable_object_namespace::Which::UniqueKey(Ok(key))) =
                        ns.which()
                        && let Ok(key) = key.to_str()
                    {
                        unique_keys.insert(key.to_owned());
                    }
                }
            }
        }
    }

    let root = if let Some(Service::Disk(disk)) = services.0.get("do-storage")
        && let Some(root) = disk.writable_root()
    {
        Some(root.to_path_buf())
    } else {
        services
            .0
            .iter()
            .filter(|(name, _)| do_disks.contains(name.as_str()))
            .filter_map(|(name, service)| match service {
                Service::Disk(disk) => disk.writable_root().map(|root| (name.as_str(), root)),
                _ => None,
            })
            .min_by_key(|(name, _)| *name)
            .map(|(_, root)| root.to_path_buf())
    }?;

    // Pick a parent directory name that does not collide with any configured DO namespace
    // `uniqueKey` or any existing cluster namespace directory (which holds `.cluster`).
    for idx in 0u32..1024 {
        let name = if idx == 0 {
            ".workerd-system-alarms".to_owned()
        } else {
            format!(".workerd-system-alarms-{idx}")
        };
        let candidate = root.join(&name);
        if !unique_keys.contains(&name)
            && !candidate.join(".cluster").exists()
            && !candidate.is_file()
        {
            return Some(candidate);
        }
    }
    None
}

/// The cluster of `Config.cluster`, joined at `address`. `None` after reporting a config error.
fn make_cluster(
    factory: &Rc<Factory>,
    config: config::Reader<'_>,
    address: String,
    storage_root: Option<PathBuf>,
    report: &Reporter,
) -> Result<Option<Rc<ClusterNode>>> {
    if !factory.experimental() {
        report.error("Cluster mode is experimental; it requires --experimental.".to_owned());
        return Ok(None);
    }
    let conf = config.get_cluster().map_err(capnp_error)?;
    // The MAC's other inputs cross the wire, so a short key falls to an offline search.
    if text(conf.get_key())?.len() < 32 {
        report.error(
            "cluster.key must be at least 32 bytes. Fix it in the config, or set \
             WORKERD_CLUSTER_KEY or a file named by WORKERD_CLUSTER_KEY_FILE, which override it."
                .to_owned(),
        );
        return Ok(None);
    }
    Ok(Some(ClusterNode::new(
        Rc::clone(factory),
        conf,
        address,
        storage_root,
    )?))
}
