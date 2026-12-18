// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A worker service: a worker, its entrypoints and actor classes, and the I/O channel
//! table its requests see.
//!
//! `WorkerService::new` compiles the worker or uses the coordinator's validated exports, and
//! keeps every designator its bindings name as a [`PendingLink`]. Once every
//! service exists the server resolves those into a [`LinkedChannels`] table and calls `link`.
//! Until then the service starts no requests.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::collections::HashSet;
use std::ptr;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;

use ::worker::Interface;
use futures::FutureExt;
use futures::channel::oneshot;
use futures::future::LocalBoxFuture;
use futures::future::RemoteHandle;
use futures::future::Shared;
use hashlink::LinkedHashMap;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use workerd_capnp::service_designator;
use workerd_capnp::worker;

use crate::Result;
use crate::actor::ActorNamespace;
use crate::actor::IsolateFacets;
use crate::bindings::ActorConfig;
use crate::bindings::ActorConfigMap;
use crate::bindings::ActorConfigs;
use crate::bindings::CompiledBindings;
use crate::bindings::Designator;
use crate::bindings::Exports;
use crate::bindings::LoopbackGlobals;
use crate::bindings::MAX_ISOLATE_MEMORY_MB;
use crate::bindings::SPECIAL_SUBREQUEST_CHANNEL_COUNT;
use crate::bindings::compile_bindings;
use crate::bindings::len_u32;
use crate::bindings::loopback_globals;
use crate::bridge::ffi;
use crate::channels::ActorClass;
use crate::channels::ActorClassChannel;
use crate::channels::ActorIdHandle;
use crate::channels::Channel;
use crate::channels::ChannelFactory;
use crate::channels::ChannelTable;
use crate::channels::CompiledPin;
use crate::channels::DynamicSource;
use crate::channels::Frankenvalue;
use crate::channels::NewActor;
use crate::channels::PendingToken;
use crate::channels::Persistent;
use crate::channels::RequestMetadata;
use crate::channels::SubrequestChannel;
use crate::channels::Tables;
use crate::channels::Tail;
use crate::channels::TokenUsage;
use crate::channels::WorkerEntrypoint;
use crate::channels::WorkerInterface;
use crate::channels::WorkerInterfaceList;
use crate::channels::WorkerStub;
use crate::config::Factory;
use crate::config::Reporter;
use crate::config::Server;
use crate::config::capnp_error;
use crate::config::invalid_config_error;
use crate::config::text;
use crate::isolate_cache::EvictableIsolate;
use crate::isolate_cache::InFlightCompileGuard;
use crate::loader::WorkerLoaderNamespace;
use crate::loader::dynamic_transfer_error;

/// What the link stage resolves for a worker: every designator its config names, and the loopback
/// channels `ctx.exports` was numbered with.
pub struct PendingLink {
    pub global_outbound: Designator,
    pub cache_api_outbound: Option<Designator>,
    pub bindings: CompiledBindings,
    pub loopback: LoopbackGlobals,
    pub tails: Vec<Designator>,
    pub streaming_tails: Vec<Designator>,
    /// `durableObjectStorage.localDisk`: the disk service whose directory holds the storage.
    pub storage: Option<String>,
    /// `accessBindingService`: the worker whose entrypoint receives the request's Access identity.
    pub access_binding: Option<Designator>,
}

/// The first subrequest and actor class channels that may take props; see
/// [`LinkedChannels::first_with_props`].
#[derive(Clone, Copy, Default)]
pub struct FirstWithProps {
    pub subrequest: u32,
    pub actor_class: u32,
}

/// The I/O channel table of a linked worker: what each channel number its bindings hold reaches.
/// One per worker, shared by every request. The runtime's `IoChannelFactory`.
///
/// A config worker's bindings are the server's own channels. A dynamic worker's global outbound
/// and `env` are what its source supplies, C++ channels among them.
pub struct LinkedChannels {
    /// The subrequest table holds the two global-outbound slots, the bindings' channels (a
    /// dynamic worker's `env`), then the loopback entrypoints (and the access binding's
    /// entrypoint, if any); the actor class table, the bindings' classes, then the loopback
    /// classes; the RPC table, a dynamic worker's `env`'s RPC channels.
    pub tables: Tables,
    /// Indexed by actor channel; `None` when the binding's config was invalid.
    pub actor: Vec<Option<Rc<ActorNamespace>>>,
    /// The first subrequest and actor class channels that may take props. A dynamic worker's
    /// `env` channels come before them and never do, even one that is the server's own: only a
    /// `ctx.exports` template takes props. Zero for a config worker.
    pub first_with_props: FirstWithProps,
    pub cache: Option<Rc<dyn Channel>>,
    pub tails: Vec<Rc<dyn Channel>>,
    pub streaming_tails: Vec<Rc<dyn Channel>>,
    pub worker_loaders: Vec<Rc<WorkerLoaderNamespace>>,
    /// The subrequest channel whose props come from the request's Access blob.
    pub access_binding_channel: Option<u32>,
    pub has_debug_port: bool,
    pub server: Weak<Server>,
    /// How a dynamic worker unloads itself; a static worker aborting its isolate ends the
    /// process.
    pub abort_isolate: Option<Box<dyn Fn()>>,
}

/// What a config worker needs to recompile itself (for `workerd bench` startup timing or to
/// recycle its isolate after exceeding a V8 heap limit).
struct RecycleSpec {
    service_index: u32,
    spec: ffi::WorkerSpec,
    loopback_globals: Vec<u64>,
}

/// Borrowed view of a config worker's recompilation inputs (from `config_spec` in single-threaded
/// mode or `metadata.config` in multithreaded mode).
struct RecompileSpec<'a> {
    service_index: u32,
    spec: &'a ffi::WorkerSpec,
    loopback_globals: &'a [u64],
}

/// Validated on the coordinator. All loops number the same exports in the same order.
pub struct WorkerMetadata {
    /// The default export's handlers, if the worker has a default export.
    default_handlers: Option<HashSet<String>>,
    /// Named exports with their handlers, in export order (loopback channels follow it).
    /// Workflow classes are among them.
    named_entrypoints: LinkedHashMap<String, HashSet<String>>,
    /// Exported Durable Object classes, in export order.
    actor_classes: Vec<String>,
    /// Exported `WorkflowEntrypoint` classes, which `named_entrypoints` also lists (a Workflow
    /// class is a stateless entrypoint at runtime).
    workflow_classes: Vec<String>,
    /// The `allow_irrevocable_stub_storage` flag: whether tokens to this worker may be stored.
    persistent_self_tokens: bool,
    /// Shared only in multithreaded mode. A single-threaded server releases these inputs
    /// after linking, except for the spec retained by the benchmark runner or memory-limited
    /// isolate recycling.
    config: Option<ValidatedConfig>,
}

struct ValidatedConfig {
    index: u32,
    spec: ffi::WorkerSpec,
    link: Arc<PendingLink>,
    lazy: bool,
}

pub enum WorkerStartup {
    Eager(Vec<ffi::InboundListener>),
    Coordinator(Vec<ffi::InboundListener>),
    Replica {
        metadata: Arc<WorkerMetadata>,
        broken: bool,
    },
}

type Startup = Shared<LocalBoxFuture<'static, Result<Rc<KjOwn<ffi::CompiledWorker>>>>>;

/// Lifecycle state of a worker's isolate on this loop.
enum IsolateState {
    /// Lazy config worker before first dispatch (or broken replica). Not condemned.
    Uncompiled,
    /// Live (or freshly condemned, pending recycle or unload) compiled isolate.
    Compiled(Rc<KjOwn<ffi::CompiledWorker>>),
    /// Condemned isolate taken out for recycling or dynamic-worker unload.
    Condemned,
}

/// Which compilation path is publishing a freshly built isolate into [`IsolateState`].
#[derive(Clone, Copy)]
enum PublishKind {
    /// Lazy first compile (or recompile after eviction): requires [`IsolateState::Uncompiled`]
    /// and clears `self.startup`.
    Lazy,
    /// Memory-limit recycle: replaces [`IsolateState::Condemned`].
    Recycle,
}

/// How [`WorkerService::take_for_retire`] transitions [`IsolateState`] when retiring an isolate.
#[derive(Clone, Copy)]
enum RetireMode {
    /// Unlink background work and remove from the LRU while leaving [`IsolateState`] untouched.
    UnlinkOnly,
    /// Transition `Compiled` -> `Uncompiled` (leaving `Condemned` untouched), unlink, and drop.
    ResetToUncompiled,
    /// Transition any state -> `Condemned`, unlink any prior `Compiled` isolate, and drop.
    Condemn,
}

/// A linked service can receive calls before its isolate exists.
pub struct WorkerService {
    /// The service's name in the config; none for a dynamic worker, which no token can name.
    service_name: Option<String>,
    worker: RefCell<IsolateState>,
    metadata: Arc<WorkerMetadata>,
    startup: RefCell<Option<Startup>>,
    /// Keep a failed restart until config reload, so later requests don't retry compilation.
    recompiling: RefCell<Option<Shared<RemoteHandle<Result<()>>>>>,
    /// Retained for `workerd bench` and for single-threaded config workers with a V8 heap limit
    /// (so a condemned isolate can be recycled cleanly). Multithreaded workers reuse
    /// `metadata.config`.
    config_spec: Option<RecycleSpec>,
    /// `durableObjectStorage.localDisk`'s disk service, which a Workflow's namespace takes its
    /// storage from.
    storage: Option<String>,
    pending: RefCell<Option<Arc<PendingLink>>>,
    channels: RefCell<Option<Rc<LinkedChannels>>>,
    /// The namespaces of the classes the config gives storage to, by class name, in config
    /// order. Cleared by `unlink`: each namespace's class refers back to this service.
    namespaces: RefCell<LinkedHashMap<String, Rc<ActorNamespace>>>,
    /// Per-Workflow storage directories (from each Workflow's `bindingService` worker), keyed by
    /// Workflow namespace key, applied when [`Self::link_namespaces`] links every namespace.
    /// An absent key means a regular Durable Object namespace (which uses the worker's own
    /// `storage_path`); `Some(None)` records a Workflow whose `bindingService` storage could not
    /// be resolved so [`Self::link_namespaces`] does not fall back to the app worker's disk.
    workflow_storage: RefCell<HashMap<String, Option<String>>>,
    isolate_namespaces: RefCell<Vec<Weak<ActorNamespace>>>,
    isolate_facets: IsolateFacets,
    /// Whether this worker rejects every request and actor construction because of config errors
    /// attributed to its deployment.
    broken: Cell<bool>,
    /// Declared last so `worker`, `startup`, `recompiling`, `channels`, and `namespaces` always
    /// drop before the factory they borrow.
    factory: Rc<Factory>,
}

impl WorkerService {
    /// Compiles the worker `conf` (the config's service `service_index`, named `name`) and
    /// prepares its link. Config errors are reported, not returned: a worker with errors still
    /// exists so that the rest of the config's errors can be found.
    pub async fn new(
        factory: Rc<Factory>,
        name: &str,
        service_index: u32,
        conf: worker::Reader<'_>,
        actor_configs: &ActorConfigs,
        startup: WorkerStartup,
        report: &Reporter,
    ) -> Result<Rc<Self>> {
        let (inbound_listeners, coordinator) = match startup {
            WorkerStartup::Eager(inbound) => (inbound, false),
            WorkerStartup::Coordinator(inbound) => (inbound, true),
            WorkerStartup::Replica { metadata, broken } => {
                return Self::replica(factory, &metadata, actor_configs, broken, report).await;
            }
        };
        let empty = ActorConfigMap::new();
        let local_actor_configs = actor_configs.get(name).unwrap_or(&empty);
        let (spec, bindings) = config_bindings(
            name,
            conf,
            actor_configs,
            local_actor_configs,
            factory.experimental(),
            inbound_listeners,
            report,
        )?;
        let mut table = ChannelTable::default();
        let compiled = ffi::factory_new_worker(
            factory.raw(),
            &spec,
            KjMaybe::Some(service_index),
            KjMaybe::None,
            &mut table,
        )
        .await?;

        let info = ffi::worker_info(&compiled);
        let had_errors = report_worker_info(name, &info, report);

        let (default_handlers, named_entrypoints) = split_entrypoints(info.entrypoints);
        let named_names: Vec<String> = named_entrypoints.keys().cloned().collect();
        let exports = Exports {
            has_default_entrypoint: default_handlers.is_some(),
            named_entrypoints: &named_names,
            workflow_classes: &info.workflow_classes,
            actor_classes: &info.actor_classes,
        };
        let loopback = loopback_globals(
            &exports,
            local_actor_configs,
            |class| bindings.workflow_binding_channels.get(class).copied(),
            len_u32(&bindings.subrequest),
            len_u32(&bindings.actors),
            len_u32(&bindings.actor_classes),
        )
        .map_err(capnp_error)?;
        set_exports(&compiled, &loopback.globals)?;

        if (table.subrequest_len(), table.actor_class_len()) != (0, 0) {
            return Err(kj::failed!(
                "compiling config worker {name} added channels to its table"
            ));
        }
        let link =
            Arc::new(pending_link(name, conf, bindings, loopback, report).map_err(capnp_error)?);
        let lazy = info.lazy_eligible && !had_errors;
        let (worker, config, config_spec) = if coordinator {
            // Validation includes compiling ctx.exports. The coordinator can discard the isolate
            // and start its own on first dispatch, just like a worker thread.
            let worker = if lazy {
                IsolateState::Uncompiled
            } else {
                IsolateState::Compiled(Rc::new(compiled))
            };
            let config = ValidatedConfig {
                index: service_index,
                spec,
                link: Arc::clone(&link),
                lazy,
            };
            (worker, Some(config), None)
        } else {
            let keep_spec = ffi::is_bench_mode() || spec.memory_limit_mb != 0;
            let config_spec = keep_spec.then(|| RecycleSpec {
                service_index,
                spec,
                loopback_globals: link.loopback.globals.clone(),
            });
            (IsolateState::Compiled(Rc::new(compiled)), None, config_spec)
        };
        let metadata = Arc::new(WorkerMetadata {
            default_handlers,
            named_entrypoints,
            actor_classes: info.actor_classes,
            workflow_classes: info.workflow_classes,
            persistent_self_tokens: info.persistent_self_tokens,
            config,
        });
        Ok(Self::from_config(
            factory,
            name,
            local_actor_configs,
            worker,
            metadata,
            link,
            config_spec,
        ))
    }

    /// Every replica starts with the coordinator's channel numbers. Workers that are not
    /// lazy-eligible (module fallback, snapshot creation, or errored under `--watch`) compile
    /// eagerly on this loop without failing pool startup so tolerant watch mode stays up.
    async fn replica(
        factory: Rc<Factory>,
        metadata: &Arc<WorkerMetadata>,
        actor_configs: &ActorConfigs,
        broken: bool,
        report: &Reporter,
    ) -> Result<Rc<Self>> {
        let config = metadata.config.as_ref().ok_or_else(invalid_config_error)?;
        let name = &config.spec.name;
        let worker = if broken || config.lazy {
            IsolateState::Uncompiled
        } else {
            let mut table = ChannelTable::default();
            let compiled = ffi::factory_new_worker(
                factory.raw(),
                &config.spec,
                KjMaybe::Some(config.index),
                KjMaybe::None,
                &mut table,
            )
            .await?;
            let info = ffi::worker_info(&compiled);
            report_worker_info(name, &info, report);
            set_exports(&compiled, &config.link.loopback.globals)?;
            IsolateState::Compiled(Rc::new(compiled))
        };
        let empty = ActorConfigMap::new();
        let local = actor_configs.get(name).unwrap_or(&empty);
        Ok(Self::from_config(
            factory,
            name,
            local,
            worker,
            Arc::clone(metadata),
            Arc::clone(&config.link),
            None,
        ))
    }

    fn from_config(
        factory: Rc<Factory>,
        name: &str,
        local_actor_configs: &ActorConfigMap,
        worker: IsolateState,
        metadata: Arc<WorkerMetadata>,
        pending: Arc<PendingLink>,
        config_spec: Option<RecycleSpec>,
    ) -> Rc<Self> {
        let compiled = match &worker {
            IsolateState::Compiled(compiled) => Some(Rc::clone(compiled)),
            IsolateState::Uncompiled | IsolateState::Condemned => None,
        };
        let this = Rc::new(Self {
            factory,
            service_name: Some(name.to_owned()),
            worker: RefCell::new(worker),
            metadata,
            startup: RefCell::default(),
            recompiling: RefCell::new(None),
            config_spec,
            storage: pending.storage.clone(),
            pending: RefCell::new(Some(pending)),
            channels: RefCell::new(None),
            namespaces: RefCell::new(LinkedHashMap::new()),
            workflow_storage: RefCell::default(),
            isolate_namespaces: RefCell::default(),
            isolate_facets: IsolateFacets::default(),
            broken: Cell::new(false),
        });
        this.init_namespaces(local_actor_configs);
        if let Some(compiled) = compiled {
            this.watch_termination(&compiled);
        }
        this
    }
}

fn report_worker_info(name: &str, info: &ffi::WorkerInfo, report: &Reporter) -> bool {
    for error in &info.errors {
        report.service_error(name, error.clone());
    }
    for warning in &info.warnings {
        report.service_warning(name, warning.clone());
    }
    !info.errors.is_empty()
}

fn check_startup(compiled: &ffi::CompiledWorker) -> Result<()> {
    if ffi::worker_is_condemned(compiled) {
        ffi::worker_unlink(compiled);
        return Err(kj::overloaded!("Worker has exceeded memory limit."));
    }
    Ok(())
}

fn set_exports(compiled: &ffi::CompiledWorker, globals: &[u64]) -> Result<()> {
    let result = ffi::worker_set_ctx_exports(compiled, globals);
    check_startup(compiled)?;
    Ok(result?)
}

fn worker_memory_limit_mb(name: &str, conf: worker::Reader<'_>, report: &Reporter) -> Result<u32> {
    let mb = conf.get_limits().map_err(capnp_error)?.get_memory_mb();
    if mb > MAX_ISOLATE_MEMORY_MB {
        report.service_error(
            name,
            format!(
                "Worker \"{name}\" limits.memoryMb ({mb}) cannot exceed {MAX_ISOLATE_MEMORY_MB} MiB."
            ),
        );
        return Ok(0);
    }
    Ok(mb)
}

/// Interpret the config bindings once. Every replica links the same designators.
fn config_bindings(
    name: &str,
    conf: worker::Reader<'_>,
    actor_configs: &ActorConfigs,
    local_actor_configs: &ActorConfigMap,
    experimental: bool,
    inbound_listeners: Vec<ffi::InboundListener>,
    report: &Reporter,
) -> Result<(ffi::WorkerSpec, CompiledBindings)> {
    let mut bindings =
        compile_bindings(name, conf, actor_configs, local_actor_configs, experimental)
            .map_err(capnp_error)?;
    for error in std::mem::take(&mut bindings.errors) {
        report.service_error(name, error);
    }
    for (target, error) in std::mem::take(&mut bindings.reference_errors) {
        report.service_reference_error(name, &target, error);
    }

    let access_blob_header = if !conf.has_access_blob_header() {
        None
    } else if experimental {
        Some(text(conf.get_access_blob_header())?)
    } else {
        report.service_error(
            name,
            format!(
                "Worker \"{name}\" has accessBlobHeader configured but this is an experimental \
                     feature. You must run workerd with `--experimental` to use this feature."
            ),
        );
        None
    };

    let spec = ffi::WorkerSpec {
        name: name.to_owned(),
        inbound_listeners,
        globals: std::mem::take(&mut bindings.globals),
        access_blob_header: access_blob_header.into(),
        memory_limit_mb: worker_memory_limit_mb(name, conf, report)?,
    };
    Ok((spec, bindings))
}

/// The compiled worker's entrypoints, split into the default export's handlers and the named
/// exports' (in export order).
type SplitEntrypoints = (
    Option<HashSet<String>>,
    LinkedHashMap<String, HashSet<String>>,
);

fn split_entrypoints(entrypoints: Vec<ffi::EntrypointInfo>) -> SplitEntrypoints {
    let mut default_handlers = None;
    let mut named_entrypoints = LinkedHashMap::new();
    for entrypoint in entrypoints {
        let handlers: HashSet<String> = entrypoint.handlers.into_iter().collect();
        if entrypoint.is_default {
            default_handlers = Some(handlers);
        } else {
            named_entrypoints.insert(entrypoint.name, handlers);
        }
    }
    (default_handlers, named_entrypoints)
}

impl WorkerService {
    /// Compiles a dynamic worker from `source` and links it at once. Its table holds the
    /// channels the source's global outbound and `env` supply, then its own `ctx.exports`; the
    /// factory keeps the source's tails. A dynamic worker has no config, so no namespaces, no
    /// pending link and no name a token could carry; `name` is for error logs. Compilation
    /// errors fail the load rather than being reported.
    pub async fn new_dynamic(
        factory: Rc<Factory>,
        name: String,
        source: KjOwn<DynamicSource>,
        memory_limit_mb: u32,
        server: Weak<Server>,
        abort_isolate: Box<dyn Fn()>,
    ) -> Result<Rc<Self>> {
        let spec = ffi::WorkerSpec {
            name,
            inbound_listeners: Vec::new(),
            globals: Vec::new(),
            access_blob_header: KjMaybe::None,
            memory_limit_mb,
        };
        // The source's global outbound, if it gives one, replaces the null one.
        let mut table = ChannelTable::default();
        table.set_global_outbound(SubrequestChannel::new(Rc::new(NullGlobalOutbound)));
        let compiled = ffi::factory_new_worker(
            factory.raw(),
            &spec,
            KjMaybe::None,
            KjMaybe::Some(source),
            &mut table,
        )
        .await?;

        check_startup(&compiled).inspect_err(|_| abort_isolate())?;
        let info = ffi::worker_info(&compiled);
        if !info.errors.is_empty() {
            return Err(kj::failed!(
                "jsg.Error: Failed to start Worker:\n{}",
                info.errors.join("\n")
            ));
        }
        for warning in &info.warnings {
            tracing::warn!("{warning}");
        }

        let (default_handlers, named_entrypoints) = split_entrypoints(info.entrypoints);
        let named_names: Vec<String> = named_entrypoints.keys().cloned().collect();
        let exports = Exports {
            has_default_entrypoint: default_handlers.is_some(),
            named_entrypoints: &named_names,
            workflow_classes: &info.workflow_classes,
            actor_classes: &info.actor_classes,
        };
        // `ctx.exports` is numbered after the env's channels, which never take props.
        let first_with_props = FirstWithProps {
            subrequest: SPECIAL_SUBREQUEST_CHANNEL_COUNT + table.subrequest_len(),
            actor_class: table.actor_class_len(),
        };
        let loopback = loopback_globals(
            &exports,
            &ActorConfigMap::new(),
            |_| None,
            table.subrequest_len(),
            0,
            table.actor_class_len(),
        )
        .map_err(capnp_error)?;
        set_exports(&compiled, &loopback.globals).inspect_err(|_| abort_isolate())?;

        let compiled = Rc::new(compiled);
        let this = Rc::new(Self {
            factory,
            service_name: None,
            worker: RefCell::new(IsolateState::Compiled(Rc::clone(&compiled))),
            metadata: Arc::new(WorkerMetadata {
                default_handlers,
                named_entrypoints,
                actor_classes: info.actor_classes,
                workflow_classes: info.workflow_classes,
                persistent_self_tokens: info.persistent_self_tokens,
                config: None,
            }),
            startup: RefCell::default(),
            recompiling: RefCell::new(None),
            config_spec: None,
            storage: None,
            pending: RefCell::new(None),
            channels: RefCell::new(None),
            namespaces: RefCell::new(LinkedHashMap::new()),
            workflow_storage: RefCell::default(),
            isolate_namespaces: RefCell::default(),
            isolate_facets: IsolateFacets::default(),
            broken: Cell::new(false),
        });

        this.watch_termination(&compiled);
        this.link_dynamic(&loopback, table, first_with_props, server, abort_isolate)?;
        Ok(this)
    }

    fn link_dynamic(
        self: &Rc<Self>,
        loopback: &LoopbackGlobals,
        mut table: ChannelTable,
        first_with_props: FirstWithProps,
        server: Weak<Server>,
        abort_isolate: Box<dyn Fn()>,
    ) -> Result<()> {
        for entrypoint in &loopback.subrequest_entrypoints {
            table.add_subrequest(SubrequestChannel::new(
                self.loopback_entrypoint(entrypoint.as_deref())?,
            ));
        }
        for class_name in &loopback.actor_classes {
            table.add_actor_class(ActorClassChannel::new(
                self.loopback_actor_class(class_name)?,
            ));
        }
        self.link_channels(LinkedChannels {
            tables: table.finish()?,
            actor: Vec::new(),
            first_with_props,
            cache: None,
            tails: Vec::new(),
            streaming_tails: Vec::new(),
            worker_loaders: Vec::new(),
            access_binding_channel: None,
            has_debug_port: false,
            server,
            abort_isolate: Some(abort_isolate),
        })
    }
}

fn designators(
    list: capnp::struct_list::Reader<'_, service_designator::Owned>,
    context: &str,
    errors: &mut Vec<String>,
) -> capnp::Result<Vec<Designator>> {
    list.iter()
        .map(|reader| Designator::from_reader(reader, context.to_owned(), errors))
        .collect()
}

/// Everything the link stage needs from `conf`, beyond the bindings.
fn pending_link(
    name: &str,
    conf: worker::Reader<'_>,
    bindings: CompiledBindings,
    loopback: LoopbackGlobals,
    report: &Reporter,
) -> capnp::Result<PendingLink> {
    let mut errors = Vec::new();
    let global_outbound = Designator::from_reader(
        conf.get_global_outbound()?,
        format!("Worker \"{name}\"'s globalOutbound"),
        &mut errors,
    )?;
    let cache_api_outbound = if conf.has_cache_api_outbound() {
        Some(Designator::from_reader(
            conf.get_cache_api_outbound()?,
            format!("Worker \"{name}\"'s cacheApiOutbound"),
            &mut errors,
        )?)
    } else {
        None
    };
    let tails = designators(
        conf.get_tails()?,
        &format!("Worker \"{name}\"'s tails"),
        &mut errors,
    )?;
    let streaming_tails = designators(
        conf.get_streaming_tails()?,
        &format!("Worker \"{name}\"'s streaming tails"),
        &mut errors,
    )?;
    // In-memory storage has no disk; an unknown kind was reported by the config's first pass.
    let storage = match conf.get_durable_object_storage().which() {
        Ok(worker::durable_object_storage::Which::LocalDisk(disk)) => Some(disk?.to_string()?),
        _ => None,
    };
    let access_binding = if conf.has_access_binding_service() {
        Some(Designator::from_reader(
            conf.get_access_binding_service()?,
            format!("Worker \"{name}\"'s accessBindingService"),
            &mut errors,
        )?)
    } else {
        None
    };
    for error in errors {
        report.service_error(name, error);
    }
    Ok(PendingLink {
        global_outbound,
        cache_api_outbound,
        bindings,
        loopback,
        tails,
        streaming_tails,
        storage,
        access_binding,
    })
}

impl WorkerService {
    /// One namespace per class the config gives storage to. A class without a matching export
    /// gets a namespace anyway: calls to it fail at runtime, not at startup. A Workflow's
    /// namespace is another worker's class over another worker's storage, created once every
    /// service exists (`init_workflow_namespace`).
    fn init_namespaces(self: &Rc<Self>, configs: &ActorConfigMap) {
        let mut namespaces = self.namespaces.borrow_mut();
        for (class_name, config) in configs {
            if let ActorConfig::Durable {
                workflow: Some(_), ..
            } = config
            {
                continue;
            }
            if !self.metadata.actor_classes.contains(class_name) {
                tracing::warn!(
                    "A DurableObjectNamespace in the config referenced the class \"{class_name}\", \
                     but no such Durable Object class is exported from the worker. Please make \
                     sure the class name matches, it is exported, and the class extends \
                     'DurableObject'. Attempts to call to this Durable Object class will fail at \
                     runtime, but historically this was not a startup-time error. Future versions \
                     of workerd may make this a startup-time error."
                );
            }
            let actor_class: Rc<dyn ActorClass> = Rc::new(ActorClassImpl {
                worker: Rc::clone(self),
                class_name: class_name.clone(),
                props: None,
                persistent: false,
            });
            let namespace = ActorNamespace::new(
                Rc::clone(&self.factory),
                self.service_name.clone().unwrap_or_default(),
                class_name.clone(),
                config.clone(),
                actor_class,
                self.metadata.persistent_self_tokens,
            );
            self.isolate_namespaces
                .borrow_mut()
                .push(Rc::downgrade(&namespace));
            namespaces.insert(class_name.clone(), namespace);
        }
    }

    /// Creates the namespace backing one configured Workflow, keyed by `key`, its unique key.
    /// Its actors are `actor_class`, the engine's class with the Workflow's props bound, and its
    /// storage is opened in `storage_path`, the directory of the Workflow's `bindingService`
    /// worker, when [`Self::link_namespaces`] runs (after multithreaded roles and cluster
    /// attachment are configured).
    pub fn init_workflow_namespace(
        &self,
        key: &str,
        config: ActorConfig,
        actor_class: Rc<dyn ActorClass>,
        storage_path: Option<&str>,
        engine: &Self,
    ) {
        let namespace = ActorNamespace::new(
            Rc::clone(&self.factory),
            self.service_name.clone().unwrap_or_default(),
            key.to_owned(),
            config,
            actor_class,
            engine.metadata.persistent_self_tokens,
        );
        engine
            .isolate_namespaces
            .borrow_mut()
            .push(Rc::downgrade(&namespace));
        self.workflow_storage
            .borrow_mut()
            .insert(key.to_owned(), storage_path.map(str::to_owned));
        self.namespaces
            .borrow_mut()
            .insert(key.to_owned(), namespace);
    }

    /// The factory the worker was compiled by, for its namespaces' storage, containers and
    /// tokens.
    #[must_use]
    pub fn factory(&self) -> &Rc<Factory> {
        &self.factory
    }

    /// The service's config name, which restores a stub to the worker. A dynamic worker has
    /// none, so it cannot be reached from another worker as a stub: nothing could reload it from
    /// a token.
    pub fn transferable_name(&self) -> Result<&str> {
        self.service_name
            .as_deref()
            .ok_or_else(dynamic_transfer_error)
    }

    /// Whether the worker exports the Durable Object class `name`.
    #[must_use]
    pub fn has_actor_class(&self, name: &str) -> bool {
        self.metadata
            .actor_classes
            .iter()
            .any(|class| class == name)
    }

    /// Whether the worker exports the `WorkflowEntrypoint` class `name`.
    #[must_use]
    pub fn has_workflow_class(&self, name: &str) -> bool {
        self.metadata
            .workflow_classes
            .iter()
            .any(|class| class == name)
    }

    /// Whether the worker exports a plain stateless entrypoint: the `WorkerEntrypoint` named
    /// `name`, or the default export when `name` is none. A Workflow class is not one: a
    /// `WorkflowEntrypoint` cannot be, for one, another Workflow's `bindingService`.
    #[must_use]
    pub fn has_stateless_entrypoint(&self, name: Option<&str>) -> bool {
        match name {
            Some(name) => {
                self.metadata.named_entrypoints.contains_key(name) && !self.has_workflow_class(name)
            }
            None => self.has_default_entrypoint(),
        }
    }

    /// The disk service of the worker's `localDisk` Durable Object storage, which a Workflow's
    /// `bindingService` worker must have to provide the Workflow's storage.
    #[must_use]
    pub fn storage(&self) -> Option<&str> {
        self.storage.as_deref()
    }

    #[must_use]
    pub fn has_default_entrypoint(&self) -> bool {
        self.metadata.default_handlers.is_some()
    }

    /// Whether `entrypoint` (the default when `None`) exports `handler`, e.g. `fetch` or `test`.
    #[must_use]
    pub fn has_handler(&self, entrypoint: Option<&str>, handler: &str) -> bool {
        let handlers = match entrypoint {
            Some(name) => self.metadata.named_entrypoints.get(name),
            None => self.metadata.default_handlers.as_ref(),
        };
        handlers.is_some_and(|handlers| handlers.contains(handler))
    }

    /// The named entrypoints, in export order.
    pub fn entrypoint_names(&self) -> impl Iterator<Item = &str> {
        self.metadata.named_entrypoints.keys().map(String::as_str)
    }

    /// Times starting this worker in new isolates, for `workerd bench`: starts throwaway copies
    /// of it as `params` (an encoded `BenchParams` message) ask, and returns the encoded startup
    /// `BenchReport.Group`, without its name; see `bench_core::startup::time_startup`. Only
    /// for a config worker under `workerd bench`, which keeps the spec to start copies from.
    pub async fn bench_startup(&self, params: &[u64]) -> Result<Vec<u64>> {
        let Some(spec) = &self.config_spec else {
            return Err(kj::failed!(
                "startup is timed only for config workers under `workerd bench`"
            ));
        };
        let (factory, service_index, worker_spec) =
            (self.factory.raw(), spec.service_index, &spec.spec);
        bench_core::startup::time_startup(params, || async move {
            ffi::factory_start_throwaway_worker(factory, worker_spec, service_index)
                .await
                .map(startup_timing)
                .map_err(|error| error.what().to_owned())
        })
        .await
        .map_err(|error| kj::failed!("{error}"))
    }

    /// The namespace of `class_name`, if the config gives the class storage.
    #[must_use]
    pub fn namespace(&self, class_name: &str) -> Option<Rc<ActorNamespace>> {
        self.namespaces.borrow().get(class_name).cloned()
    }

    /// Every namespace, in config order.
    #[must_use]
    pub fn namespaces(&self) -> Vec<(String, Rc<ActorNamespace>)> {
        self.namespaces
            .borrow()
            .iter()
            .map(|(name, namespace)| (name.clone(), Rc::clone(namespace)))
            .collect()
    }

    /// The channel of an entrypoint (the default when `name` is `None`), with `props` bound.
    /// `None` when there is no such named entrypoint. A worker without a default export still
    /// yields a channel for the default entrypoint, whose requests fail: it is not a config
    /// error, and configs depend on it.
    #[must_use]
    pub fn entrypoint(
        self: &Rc<Self>,
        name: Option<&str>,
        props: Option<KjOwn<Frankenvalue>>,
        persistent: Persistent,
    ) -> Option<Rc<dyn Channel>> {
        let entrypoint = if let Some(name) = name {
            // A Durable Object class named as an entrypoint is accepted, with no handlers:
            // calls to it fail at runtime.
            if !self.metadata.named_entrypoints.contains_key(name) && !self.has_actor_class(name) {
                return None;
            }
            Some(name.to_owned())
        } else {
            None
        };
        Some(Rc::new(EntrypointChannel {
            worker: Rc::clone(self),
            entrypoint,
            props,
            persistent,
        }))
    }

    /// The default entrypoint's channel, with no props: the worker as a service.
    #[must_use]
    pub fn default_entrypoint(self: &Rc<Self>) -> Rc<dyn Channel> {
        Rc::new(EntrypointChannel {
            worker: Rc::clone(self),
            entrypoint: None,
            props: None,
            persistent: false,
        })
    }

    /// The `ctx.exports` channel of an entrypoint: the template its props specialize.
    /// Whether the worker exports `name`, or a default handler for `None`.
    #[must_use]
    pub fn has_loopback_entrypoint(&self, name: Option<&str>) -> bool {
        match name {
            Some(name) => self.metadata.named_entrypoints.contains_key(name),
            None => self.metadata.default_handlers.is_some(),
        }
    }

    pub fn loopback_entrypoint(self: &Rc<Self>, name: Option<&str>) -> Result<Rc<dyn Channel>> {
        if !self.has_loopback_entrypoint(name) {
            return Err(kj::failed!(
                "getLoopbackEntrypoint() called for entrypoint that doesn't exist"
            ));
        }
        Ok(Rc::new(EntrypointChannel {
            worker: Rc::clone(self),
            entrypoint: name.map(str::to_owned),
            props: None,
            persistent: false,
        }))
    }

    /// The Durable Object class `name` with `props` bound; `None` when the worker exports no
    /// such class (or `name` is `None`: a default export is never a class).
    #[must_use]
    pub fn actor_class(
        self: &Rc<Self>,
        name: Option<&str>,
        props: Option<KjOwn<Frankenvalue>>,
        persistent: Persistent,
    ) -> Option<Rc<dyn ActorClass>> {
        let class_name = self
            .metadata
            .actor_classes
            .iter()
            .find(|class| Some(class.as_str()) == name)?;
        Some(Rc::new(ActorClassImpl {
            worker: Rc::clone(self),
            class_name: class_name.clone(),
            props,
            persistent,
        }))
    }

    /// The `ctx.exports` class of `name`: the template its props specialize.
    pub fn loopback_actor_class(self: &Rc<Self>, name: &str) -> Result<Rc<dyn ActorClass>> {
        self.actor_class(Some(name), None, false).ok_or_else(|| {
            kj::failed!("getLoopbackActorClass() called for actor class that doesn't exist")
        })
    }
}

impl WorkerService {
    /// The designators awaiting the link stage. Taken once, by the server's third pass.
    pub fn take_pending_link(&self) -> Option<Arc<PendingLink>> {
        self.pending.borrow_mut().take()
    }

    /// Installs the worker's channel table and OTLP exporter. Call [`Self::link_namespaces`]
    /// afterwards to open its Durable Object namespaces' storage.
    pub fn link_channels(&self, channels: LinkedChannels) -> Result<()> {
        if self.channels.borrow().is_some() {
            return Err(kj::failed!("already called link_channels()"));
        }
        if let Some(worker) = self.current_compiled() {
            self.install_exporter(&worker, &channels);
        }
        *self.channels.borrow_mut() = Some(Rc::new(channels));
        Ok(())
    }

    /// Opens the namespaces' storage. `storage_path` is the directory of the worker's `localDisk`
    /// storage service, if any; a Workflow's namespace opens its `bindingService` worker's
    /// directory recorded by [`Self::init_workflow_namespace`].
    pub fn link_namespaces(&self, storage_path: Option<&str>) -> Result<()> {
        let workflow_storage = self.workflow_storage.borrow();
        for (class_name, namespace) in self.namespaces.borrow().iter() {
            if namespace.is_broken() || namespace.is_linked() {
                continue;
            }
            let path = match workflow_storage.get(class_name) {
                Some(path) => path.as_deref(),
                None => storage_path,
            };
            namespace.link(path)?;
        }
        Ok(())
    }

    fn install_exporter(&self, worker: &ffi::CompiledWorker, channels: &LinkedChannels) {
        let server = channels.server.upgrade();
        let exporter = server
            .as_ref()
            .and_then(|server| server.otlp_exporter(self.service_name.as_deref()));
        if let Some(exporter) = exporter {
            ffi::worker_set_otlp_exporter(worker, exporter.handle(), &exporter.settings);
        }
    }

    pub(crate) fn metadata(&self) -> Arc<WorkerMetadata> {
        Arc::clone(&self.metadata)
    }

    fn recompile_spec(&self) -> Option<RecompileSpec<'_>> {
        if let Some(spec) = &self.config_spec {
            Some(RecompileSpec {
                service_index: spec.service_index,
                spec: &spec.spec,
                loopback_globals: &spec.loopback_globals,
            })
        } else {
            self.metadata.config.as_ref().map(|config| RecompileSpec {
                service_index: config.index,
                spec: &config.spec,
                loopback_globals: &config.link.loopback.globals,
            })
        }
    }

    fn can_recycle(&self) -> bool {
        self.recompile_spec()
            .is_some_and(|spec| spec.spec.memory_limit_mb != 0)
    }

    fn is_evictable(&self) -> bool {
        !self.broken.get()
            && self
                .metadata
                .config
                .as_ref()
                .is_some_and(|config| config.lazy)
    }

    /// Returns the live compiled isolate without mutating LRU order.
    fn current_compiled(&self) -> Option<Rc<KjOwn<ffi::CompiledWorker>>> {
        match &*self.worker.borrow() {
            IsolateState::Compiled(worker) => Some(Rc::clone(worker)),
            IsolateState::Uncompiled | IsolateState::Condemned => None,
        }
    }

    /// Returns the live compiled isolate and marks it most recently used in the per-loop LRU.
    fn pin_compiled(&self) -> Option<Rc<KjOwn<ffi::CompiledWorker>>> {
        let worker = self.current_compiled()?;
        self.factory.touch_isolate(self);
        Some(worker)
    }

    /// Refreshes LRU order and returns `true` when `worker` is still the live isolate.
    fn pin_if_current(&self, worker: &Rc<KjOwn<ffi::CompiledWorker>>) -> bool {
        let is_current = self
            .current_compiled()
            .is_some_and(|cur| Rc::ptr_eq(&cur, worker));
        if is_current {
            self.factory.touch_isolate(self);
        }
        is_current
    }

    fn compiled(&self) -> Result<Rc<KjOwn<ffi::CompiledWorker>>> {
        if let Some(worker) = self.pin_compiled() {
            return Ok(worker);
        }
        match &*self.worker.borrow() {
            IsolateState::Uncompiled => Err(kj::failed!("Worker has not started")),
            IsolateState::Condemned => Err(kj::overloaded!("Worker is restarting.")),
            IsolateState::Compiled(_) => unreachable!(),
        }
    }

    fn is_uncompiled(&self) -> bool {
        matches!(&*self.worker.borrow(), IsolateState::Uncompiled)
    }

    fn is_compiled(&self) -> bool {
        matches!(
            &*self.worker.borrow(),
            IsolateState::Compiled(worker) if !ffi::worker_is_condemned(worker)
        )
    }

    fn begin_compile(&self) -> Option<InFlightCompileGuard> {
        self.is_evictable().then(|| self.factory.begin_compile())
    }

    /// Publishes a freshly compiled isolate into [`IsolateState::Compiled`], installs its OTLP
    /// exporter and termination watcher, registers it in the per-loop LRU if lazy-evictable, and
    /// runs post-publish eviction while the returned `Rc` pins the new isolate
    /// (`strong_count >= 2`). Releases the `RefCell` borrow before dropping any prior state or
    /// calling into `ffi::worker_unlink()` / `Factory::evict_over_cap()`.
    fn publish_compiled(
        self: &Rc<Self>,
        compiled: KjOwn<ffi::CompiledWorker>,
        channels: &LinkedChannels,
        in_flight: Option<InFlightCompileGuard>,
        kind: PublishKind,
    ) -> Result<Rc<KjOwn<ffi::CompiledWorker>>> {
        if self.broken.get() {
            ffi::worker_unlink(&compiled);
            return Err(invalid_config_error());
        }
        self.install_exporter(&compiled, channels);
        let compiled = Rc::new(compiled);
        let replaced = {
            let mut state = self.worker.borrow_mut();
            if matches!(kind, PublishKind::Lazy) && !matches!(*state, IsolateState::Uncompiled) {
                drop(state);
                ffi::worker_unlink(&compiled);
                return Err(kj::failed!("Worker already started"));
            }
            std::mem::replace(&mut *state, IsolateState::Compiled(Rc::clone(&compiled)))
        };
        drop(replaced);
        self.watch_termination(&compiled);
        if matches!(kind, PublishKind::Lazy) {
            drop(self.startup.take());
        }
        drop(in_flight);
        if self.is_evictable() {
            self.factory.register_isolate(self);
            // `compiled` stays live on this stack (`Rc::strong_count >= 2`), protecting the
            // freshly published isolate from being evicted by `evict_over_cap()`.
            self.factory.evict_over_cap();
        }
        Ok(compiled)
    }

    /// Extracts any compiled isolate according to `mode`, releasing the `RefCell` borrow before
    /// the caller unlinks or drops it.
    fn take_for_retire(&self, mode: RetireMode) -> Option<Rc<KjOwn<ffi::CompiledWorker>>> {
        let mut state = self.worker.borrow_mut();
        match mode {
            RetireMode::UnlinkOnly => match &*state {
                IsolateState::Compiled(worker) => Some(Rc::clone(worker)),
                IsolateState::Uncompiled | IsolateState::Condemned => None,
            },
            RetireMode::ResetToUncompiled => match &*state {
                IsolateState::Compiled(_) => {
                    let IsolateState::Compiled(worker) =
                        std::mem::replace(&mut *state, IsolateState::Uncompiled)
                    else {
                        unreachable!();
                    };
                    Some(worker)
                }
                IsolateState::Uncompiled | IsolateState::Condemned => None,
            },
            RetireMode::Condemn => match std::mem::replace(&mut *state, IsolateState::Condemned) {
                IsolateState::Compiled(worker) => Some(worker),
                IsolateState::Uncompiled | IsolateState::Condemned => None,
            },
        }
    }

    /// Removes the worker from the per-loop LRU and retires any live isolate according to `mode`,
    /// calling `ffi::worker_unlink()` and dropping the isolate outside the `RefCell` borrow.
    fn retire_isolate(&self, mode: RetireMode) {
        self.factory.remove_isolate(self);
        if let Some(worker) = self.take_for_retire(mode) {
            ffi::worker_unlink(&worker);
        }
    }

    /// Removes the worker from the per-loop LRU, drops in-flight compile/recycle futures, and
    /// unlinks any retired isolate outside every `RefCell` borrow. Returns the retired handle so
    /// callers can control when it drops relative to `namespaces` / `channels`.
    fn teardown_isolate(&self, mode: RetireMode) -> Option<Rc<KjOwn<ffi::CompiledWorker>>> {
        self.factory.remove_isolate(self);
        let startup = self.startup.borrow_mut().take();
        let recompiling = self.recompiling.borrow_mut().take();
        let retired = self.take_for_retire(mode);
        if let Some(worker) = &retired {
            ffi::worker_unlink(worker);
        }
        drop((startup, recompiling));
        retired
    }

    fn unlink_with_mode(&self, mode: RetireMode) {
        self.isolate_facets.abort_all(None);
        let retired = self.teardown_isolate(mode);
        let namespaces = std::mem::take(&mut *self.namespaces.borrow_mut());
        let channels = self.channels.borrow_mut().take();
        drop((namespaces, channels, retired));
    }

    /// Whether this worker's current isolate has exceeded its V8 heap limit.
    /// An uncompiled lazy worker has no isolate yet and is not condemned.
    #[must_use]
    pub fn is_condemned(&self) -> bool {
        match &*self.worker.borrow() {
            IsolateState::Uncompiled => false,
            IsolateState::Compiled(worker) => ffi::worker_is_condemned(worker),
            IsolateState::Condemned => true,
        }
    }

    pub(crate) fn abort_facets(&self) {
        let reason = kj::overloaded!("Worker has exceeded memory limit.");
        self.isolate_facets.abort_all(Some(&reason));
    }

    fn watch_termination(self: &Rc<Self>, compiled: &ffi::CompiledWorker) {
        ffi::worker_watch_termination(compiled, Box::new(WorkerHandle(Rc::downgrade(self))));
    }

    /// Starts recycling a condemned config worker's isolate in the background, sharing one
    /// recompile future across concurrent callers. Returns `None` for dynamic, uncapped, or
    /// not-yet-compiled workers.
    fn ensure_recycle(self: &Rc<Self>) -> Option<Shared<RemoteHandle<Result<()>>>> {
        if let Some(existing) = self.recompiling.borrow().clone() {
            return Some(existing);
        }
        if !self.can_recycle()
            || self.broken.get()
            || self.channels.borrow().is_none()
            || !self.is_condemned()
        {
            return None;
        }
        let weak = Rc::downgrade(self);
        let future = self
            .factory
            .spawn(async move {
                let worker = weak
                    .upgrade()
                    .ok_or_else(|| kj::disconnected!("Worker is gone."))?;
                let result = worker.recycle_inner().await;
                if let Err(error) = &result {
                    tracing::error!(
                        "failed to recycle Worker isolate after memory limit: {}",
                        ffi::exception_text(error.clone().into()),
                    );
                } else {
                    drop(worker.recompiling.take());
                }
                result
            })
            .shared();
        // An abort can reenter ensure_recycle(). Publish the task and drop LRU membership before
        // detaching actors.
        *self.recompiling.borrow_mut() = Some(future.clone());
        self.factory.remove_isolate(self);

        let reason = kj::overloaded!("Worker has exceeded memory limit.");
        for namespace in self
            .isolate_namespaces
            .borrow()
            .iter()
            .filter_map(Weak::upgrade)
        {
            namespace.abort_all(Some(&reason));
        }
        self.isolate_facets.abort_all(Some(&reason));
        Some(future)
    }

    async fn recycle_inner(self: &Rc<Self>) -> Result<()> {
        let Some(spec) = self.recompile_spec() else {
            return Ok(());
        };
        self.retire_isolate(RetireMode::Condemn);

        let in_flight = self.begin_compile();
        let mut table = ChannelTable::default();
        let compiled = ffi::factory_new_worker(
            self.factory.raw(),
            spec.spec,
            KjMaybe::Some(spec.service_index),
            KjMaybe::None,
            &mut table,
        )
        .await?;
        let Some(channels) = self.channels.borrow().clone() else {
            ffi::worker_unlink(&compiled);
            return Ok(());
        };
        check_startup(&compiled)?;
        let errors = ffi::worker_info(&compiled).errors;
        if !errors.is_empty() {
            ffi::worker_unlink(&compiled);
            return Err(kj::failed!(
                "Failed to restart Worker:\n{}",
                errors.join("\n")
            ));
        }
        set_exports(&compiled, spec.loopback_globals)?;
        self.publish_compiled(compiled, &channels, in_flight, PublishKind::Recycle)?;
        Ok(())
    }

    /// Waits for either lazy compilation or isolate recycling to finish before dispatch, returning
    /// a pinned handle to the compiled isolate so idle LRU eviction cannot collect it before the
    /// caller dispatches. Keeps one compile future per loop, including its deterministic error;
    /// cancellation of a caller leaves the next caller able to resume it.
    async fn when_ready(self: &Rc<Self>) -> Result<Rc<KjOwn<ffi::CompiledWorker>>> {
        loop {
            if self.broken.get() {
                return Err(invalid_config_error());
            }
            if !self.can_recycle() && self.is_condemned() {
                return Err(kj::overloaded!("Worker has exceeded memory limit."));
            }
            if self.channels.borrow().is_none() {
                return Err(kj::disconnected!("Worker unlinked"));
            }
            if let Some(recycle) = self.ensure_recycle() {
                recycle.await?;
                continue;
            }
            if let Some(compiled) = self.pin_compiled() {
                return Ok(compiled);
            }
            let startup = if let Some(startup) = self.startup.borrow().clone() {
                startup
            } else {
                let startup = self.compile();
                *self.startup.borrow_mut() = Some(startup.clone());
                startup
            };
            let worker = startup.await?;
            // Re-check after waking: the isolate may have been broken, unlinked, condemned,
            // recycled, or evicted between compilation completing and this task resuming.
            if self.broken.get()
                || self.channels.borrow().is_none()
                || self.is_condemned()
                || self.recompiling.borrow().is_some()
            {
                continue;
            }
            if self.pin_if_current(&worker) {
                return Ok(worker);
            }
        }
    }

    fn compile(self: &Rc<Self>) -> Startup {
        let service = Rc::downgrade(self);
        let factory = Rc::clone(&self.factory);
        let metadata = self.metadata();
        let in_flight = self.begin_compile();
        let (tx, rx) = oneshot::channel();
        // Drive compilation as a factory-owned background task so that if all request waiters
        // cancel or disconnect, compilation still completes (releasing `in_flight` and publishing
        // the isolate into the LRU cache instead of stranding the reservation). Delivering the
        // result over a oneshot avoids `RemoteHandle` panicking waiters if `Server::drop` clears
        // tasks while a waiter holds a `Shared` clone, and keeps the published `CompiledWorker`
        // pinned (`Rc::strong_count >= 2`) while queued waiters await wakeup.
        self.factory.spawn_detached(async move {
            let result = async {
                let config = metadata.config.as_ref().ok_or_else(invalid_config_error)?;
                let result = ffi::factory_compile_lazy_worker(
                    factory.raw(),
                    &config.spec,
                    config.index,
                    &config.link.loopback.globals,
                )
                .await;
                // Unlink can run while the job is queued or compiling. Never reinstall the
                // exporter or publish an isolate on a service whose links have been cleared.
                let service = service
                    .upgrade()
                    .ok_or_else(|| kj::disconnected!("Worker unlinked"))?;
                let channels = service
                    .channels
                    .borrow()
                    .clone()
                    .ok_or_else(|| kj::disconnected!("Worker unlinked"))?;
                let worker = match result {
                    Ok(worker) => worker,
                    Err(error) => match error.r#type() {
                        cxx::KjExceptionType::Disconnected => {
                            drop(service.startup.take());
                            return Err(crate::Error::from(error));
                        }
                        cxx::KjExceptionType::Overloaded => {
                            drop(service.startup.take());
                            let name = &config.spec.name;
                            let server = channels.server.upgrade();
                            let deployment = server
                                .as_ref()
                                .and_then(|s| s.report().deployments().services.get(name));
                            let prefix = deployment
                                .map_or_else(String::new, |d| format!(r#"deployment "{d}": "#));
                            tracing::error!(
                                "{prefix}service {name}: lazy compilation failed transiently: {error}"
                            );
                            return Err(kj::overloaded!("jsg.Error: Worker failed to start."));
                        }
                        _ => {
                            let name = &config.spec.name;
                            let server = channels.server.upgrade();
                            let deployment = server
                                .as_ref()
                                .and_then(|s| s.report().deployments().services.get(name));
                            let prefix = deployment
                                .map_or_else(String::new, |d| format!(r#"deployment "{d}": "#));
                            tracing::error!("{prefix}service {name}: lazy compilation failed: {error}");
                            // Keep startup diagnostics in the server log. All callers get the same
                            // error, and deterministic startup failures stay cached on this loop.
                            return Err(kj::failed!("jsg.Error: Worker failed to start."));
                        }
                    },
                };
                check_startup(&worker)?;
                service.publish_compiled(worker, &channels, in_flight, PublishKind::Lazy)
            }
            .await;
            let _ = tx.send(result);
        });
        async move {
            rx.await
                .unwrap_or_else(|_| Err(kj::disconnected!("server stopped")))
        }
        .boxed_local()
        .shared()
    }

    /// Cancels the worker's background work, then drops the namespaces and the channel table, so
    /// that the graph's reference cycles are gone before the services are. The background work
    /// goes first: it holds the channels and the actors.
    /// Each is taken out of its cell before it is dropped, so that nothing a destructor reaches
    /// finds the cell borrowed.
    pub fn unlink(&self) {
        self.unlink_with_mode(RetireMode::UnlinkOnly);
    }

    /// Makes every request and actor construction fail because the config is invalid.
    pub fn set_broken(&self) {
        self.broken.set(true);
        drop(self.teardown_isolate(RetireMode::ResetToUncompiled));
        for namespace in self.namespaces.borrow().values() {
            namespace.set_broken();
        }
    }

    fn channels(&self) -> Result<Rc<LinkedChannels>> {
        self.channels
            .borrow()
            .clone()
            .ok_or_else(|| kj::failed!("link() has not been called"))
    }

    /// Starts a request on `entrypoint` (the default when `None`), on `actor` if the entrypoint
    /// is a Durable Object class. `is_tracer` marks a request that is itself a tail worker's,
    /// which gets no tail workers of its own.
    pub fn start_request(
        self: &Rc<Self>,
        entrypoint: Option<&str>,
        props: Option<KjOwn<Frankenvalue>>,
        actor: Option<&ffi::ActorHandle>,
        metadata: KjOwn<RequestMetadata>,
        is_tracer: bool,
    ) -> Result<KjOwn<WorkerInterface>> {
        if self.broken.get() {
            return Err(invalid_config_error());
        }
        if !self.can_recycle() && self.is_condemned() {
            return Err(kj::overloaded!("Worker has exceeded memory limit."));
        }
        if self.ensure_recycle().is_some() {
            if actor.is_some() {
                return Err(kj::overloaded!("Worker has exceeded memory limit."));
            }
            let worker = Rc::clone(self);
            let entrypoint = entrypoint.map(str::to_owned);
            return Ok(::worker::PromisedInterface::new(async move {
                let compiled = worker.when_ready().await?;
                worker.start_request_compiled(
                    &compiled,
                    entrypoint.as_deref(),
                    props,
                    None,
                    metadata,
                    is_tracer,
                )
            })
            .into_kj());
        }
        let compiled = self.compiled()?;
        self.start_request_compiled(&compiled, entrypoint, props, actor, metadata, is_tracer)
    }

    fn start_request_compiled(
        self: &Rc<Self>,
        compiled: &Rc<KjOwn<ffi::CompiledWorker>>,
        entrypoint: Option<&str>,
        props: Option<KjOwn<Frankenvalue>>,
        actor: Option<&ffi::ActorHandle>,
        metadata: KjOwn<RequestMetadata>,
        is_tracer: bool,
    ) -> Result<KjOwn<WorkerInterface>> {
        let channels = self.channels()?;

        // The test event is not traced; a test of span tracing can still tail a request the
        // test makes.
        let tails = if entrypoint == Some("test") {
            Vec::new()
        } else {
            self.start_tails(&channels, is_tracer)?
        };

        ffi::worker_start_request(
            compiled,
            entrypoint.into(),
            props.into(),
            actor.into(),
            Box::new(ChannelFactory(channels)),
            metadata,
            WorkerInterfaceList::new(tails),
        )
        .map_err(Into::into)
    }

    /// Starts the worker's tails, buffered and streaming, for one of its events.
    fn start_tails(
        self: &Rc<Self>,
        channels: &LinkedChannels,
        is_tracer: bool,
    ) -> Result<Vec<Tail>> {
        let mut tails = Vec::new();
        for (list, streaming) in [(&channels.tails, false), (&channels.streaming_tails, true)] {
            for tail in list {
                if let Some(worker) = self.start_tail(tail, is_tracer)? {
                    tails.push(Tail {
                        streaming,
                        worker: Some(worker),
                    });
                }
            }
        }
        Ok(tails)
    }

    /// Starts a tail worker for one of this worker's events: a request or an onHibernate handler.
    /// A tail that is an entrypoint of this same worker is started as a tracer, and not at all
    /// when the event being tailed is already a tracer's: a worker tailing itself must not
    /// recurse. Only the direct self-reference is caught; a cycle through another worker is not.
    fn start_tail(
        self: &Rc<Self>,
        tail: &Rc<dyn Channel>,
        is_tracer: bool,
    ) -> Result<Option<KjOwn<WorkerInterface>>> {
        let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
        match tail.worker_entrypoint() {
            // A tail worker that cannot handle requests is skipped rather than failing the
            // request it tails.
            Some(target) if target.worker.broken.get() => Ok(None),
            Some(target) if ptr::eq(target.worker, self.as_ref()) => {
                if is_tracer {
                    return Ok(None);
                }
                let props = target.props.map(ffi::frankenvalue_clone);
                self.start_request(target.entrypoint, props, None, metadata, true)
                    .map(Some)
            }
            _ => tail.start_request(metadata).map(Some),
        }
    }

    /// The token of `entrypoint` with `props` bound, as the runtime encodes it.
    fn token(
        &self,
        entrypoint: Option<&str>,
        props: Option<&Frankenvalue>,
        persistent: Persistent,
        usage: TokenUsage,
    ) -> Result<KjOwn<PendingToken>> {
        Ok(ffi::factory_encode_subrequest_token(
            self.factory.raw(),
            self.transferable_name()?,
            entrypoint.into(),
            props.into(),
            persistent,
            usage,
        )?)
    }
}

/// One entrypoint of a worker, with props bound or, for a `ctx.exports` template, not yet.
///
/// `persistent` is set only for a channel that came from `ctx.exports` in a worker with
/// `allow_irrevocable_stub_storage`, or was restored from a token that recorded that.
struct EntrypointChannel {
    worker: Rc<WorkerService>,
    /// `None` is the default entrypoint.
    entrypoint: Option<String>,
    props: Option<KjOwn<Frankenvalue>>,
    persistent: Persistent,
}

impl Channel for EntrypointChannel {
    fn start_request(
        &self,
        mut metadata: KjOwn<RequestMetadata>,
    ) -> Result<KjOwn<WorkerInterface>> {
        if self.worker.broken.get() {
            return Err(invalid_config_error());
        }
        // A restored persistent stub tells the target so that it re-verifies that it still allows
        // persistent stubs; a bit already set by an outer hop is kept.
        ffi::request_metadata_set_from_persistent_stub(metadata.as_mut(), self.persistent);
        // A template called without props runs with empty props.
        let props = self.props.as_deref().map(ffi::frankenvalue_clone);
        if !self.worker.is_uncompiled() {
            return self.worker.start_request(
                self.entrypoint.as_deref(),
                props,
                None,
                metadata,
                false,
            );
        }
        let worker = Rc::clone(&self.worker);
        let entrypoint = self.entrypoint.clone();
        Ok(::worker::PromisedInterface::new(async move {
            let compiled = worker.when_ready().await?;
            worker.start_request_compiled(
                &compiled,
                entrypoint.as_deref(),
                props,
                None,
                metadata,
                false,
            )
        })
        .into_kj())
    }

    fn require_allows_transfer(&self) -> Result<()> {
        self.worker.transferable_name().map(drop)
    }

    fn token(&self, usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        self.worker.token(
            self.entrypoint.as_deref(),
            self.props.as_deref(),
            self.persistent,
            usage,
        )
    }

    /// Specializes a `ctx.exports` template; a channel that already has props cannot be.
    fn for_props(
        &self,
        props: KjOwn<Frankenvalue>,
        persistent: Persistent,
    ) -> Result<Rc<dyn Channel>> {
        if self.props.is_some() {
            return Err(kj::failed!("can't override props for this service"));
        }
        Ok(Rc::new(Self {
            worker: Rc::clone(&self.worker),
            entrypoint: self.entrypoint.clone(),
            props: Some(props),
            persistent,
        }))
    }

    fn worker_entrypoint(&self) -> Option<WorkerEntrypoint<'_>> {
        Some(WorkerEntrypoint {
            worker: &self.worker,
            entrypoint: self.entrypoint.as_deref(),
            props: self.props.as_deref(),
        })
    }
}

/// One Durable Object class of a worker, with props bound or, for a `ctx.exports` template, not
/// yet.
struct ActorClassImpl {
    worker: Rc<WorkerService>,
    class_name: String,
    props: Option<KjOwn<Frankenvalue>>,
    persistent: Persistent,
}

impl ActorClass for ActorClassImpl {
    fn is_broken(&self) -> bool {
        self.worker.broken.get()
    }

    fn start_recycle(&self) {
        drop(self.worker.ensure_recycle());
    }

    fn when_ready(&self) -> LocalBoxFuture<'_, Result<Option<CompiledPin>>> {
        Box::pin(async move { Ok(Some(CompiledPin::new(self.worker.when_ready().await?))) })
    }

    fn is_ready(&self) -> bool {
        self.worker.is_compiled()
    }

    fn new_actor(&self, request: NewActor<'_>) -> Result<KjOwn<ffi::ActorHandle>> {
        if self.worker.broken.get() {
            return Err(invalid_config_error());
        }
        // A template used without props constructs the actor with empty props.
        let props = self.props.as_deref().map(ffi::frankenvalue_clone);
        let compiled = self.worker.compiled()?;
        self.worker.isolate_facets.track(&request.hooks);
        ffi::worker_new_actor(
            &compiled,
            &self.class_name,
            props.into(),
            request.id,
            request.storage,
            &request.spec,
            request.hooks,
            request.hibernation_manager.into(),
            request.container.into(),
            request
                .container_client
                .map(capnp_kj::client_into_kj)
                .into(),
        )
        .map_err(Into::into)
    }

    /// Props are not passed per request: the actor was constructed with them.
    fn start_request(
        &self,
        metadata: KjOwn<RequestMetadata>,
        actor: &ffi::ActorHandle,
    ) -> Result<KjOwn<WorkerInterface>> {
        self.worker
            .start_request(Some(&self.class_name), None, Some(actor), metadata, false)
    }

    fn run_on_hibernate<'a>(
        &'a self,
        metadata: KjOwn<RequestMetadata>,
        actor: &'a ffi::ActorHandle,
    ) -> LocalBoxFuture<'a, Result<()>> {
        Box::pin(async move {
            let channels = self.worker.channels()?;
            let tails = self.worker.start_tails(&channels, false)?;
            let compiled = self.worker.compiled()?;
            Ok(ffi::worker_run_actor_on_hibernate(
                &compiled,
                actor,
                &self.class_name,
                Box::new(ChannelFactory(channels)),
                WorkerInterfaceList::new(tails),
                metadata,
            )
            .await?)
        })
    }

    fn require_allows_transfer(&self) -> Result<()> {
        self.worker.transferable_name().map(drop)
    }

    /// A template (no props) is not serializable: `ctx.exports` classes must be specialized
    /// before they can be sent anywhere.
    fn token(&self, usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        let service_name = self.worker.transferable_name()?;
        let props = self
            .props
            .as_deref()
            .ok_or_else(|| kj::failed!("an unspecialized loopback actor class has no token"))?;
        Ok(ffi::factory_encode_actor_class_token(
            self.worker.factory.raw(),
            service_name,
            &self.class_name,
            Some(props).into(),
            self.persistent,
            usage,
        )?)
    }

    fn for_props(
        &self,
        props: KjOwn<Frankenvalue>,
        persistent: Persistent,
    ) -> Result<Rc<dyn ActorClass>> {
        if self.props.is_some() {
            return Err(kj::failed!("can't override props for this actor class"));
        }
        Ok(Rc::new(Self {
            worker: Rc::clone(&self.worker),
            class_name: self.class_name.clone(),
            props: Some(props),
            persistent,
        }))
    }
}

/// The global outbound of a dynamic worker whose source gave it none: every request fails.
///
/// Nothing normally refers to it, but a `Fetcher` for the `next` outbound pulled off an incoming
/// `Request` points at it. Transfer is refused because nothing needs it; were it allowed, the
/// error of `start_request` would mislead once transferred.
struct NullGlobalOutbound;

fn null_global_outbound_transfer_error() -> crate::Error {
    kj::failed!("jsg.DOMException(DataCloneError): The null global outbound is not transferrable.")
}

impl Channel for NullGlobalOutbound {
    fn start_request(&self, _metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Err(kj::failed!(
            "jsg.Error: This worker is not permitted to access the internet via global functions \
             like fetch(). It must use capabilities (such as bindings in 'env') to talk to the \
             outside world."
        ))
    }

    fn require_allows_transfer(&self) -> Result<()> {
        Err(null_global_outbound_transfer_error())
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(null_global_outbound_transfer_error())
    }
}

impl LinkedChannels {
    fn subrequest(&self, channel: u32) -> Result<&SubrequestChannel> {
        self.tables
            .subrequest
            .get(channel as usize)
            .ok_or_else(|| kj::failed!("invalid subrequest channel number"))
    }

    fn namespace(&self, channel: u32) -> Result<&Rc<ActorNamespace>> {
        self.actor
            .get(channel as usize)
            .ok_or_else(|| kj::failed!("invalid actor channel number"))?
            .as_ref()
            .ok_or_else(|| kj::failed!("jsg.Error: Actor namespace configuration was invalid."))
    }
}

impl Drop for WorkerService {
    fn drop(&mut self) {
        self.factory.remove_isolate_ptr(ptr::from_ref(self));
    }
}

impl EvictableIsolate for WorkerService {
    fn try_evict_idle(&self) -> bool {
        if !self.is_evictable() || self.channels.borrow().is_none() {
            return false;
        }
        if self.startup.borrow().is_some() || self.recompiling.borrow().is_some() {
            return false;
        }
        let evicted = {
            let mut state = self.worker.borrow_mut();
            let IsolateState::Compiled(compiled) = &*state else {
                return false;
            };
            if Rc::strong_count(compiled) != 1 || !ffi::worker_is_idle(compiled) {
                return false;
            }
            std::mem::replace(&mut *state, IsolateState::Uncompiled)
        };
        // Drop the isolate outside the `RefCell` borrow. Calling `worker_unlink()` is unnecessary:
        // `worker_is_idle()` confirmed `waitUntilTasks` is empty and no external references remain,
        // so `~CompiledWorker::Impl()` releases `terminationWatcher` and the OTLP exporter directly.
        drop(evicted);
        self.factory
            .log_eviction_for_test(self.service_name.as_deref());
        true
    }
}

pub struct WorkerHandle(Weak<WorkerService>);

#[must_use]
pub fn empty_worker_handle_for_test() -> Box<WorkerHandle> {
    Box::new(WorkerHandle(Weak::new()))
}

impl WorkerHandle {
    pub(crate) fn condemn_isolate(&self) {
        let Some(worker) = self.0.upgrade() else {
            return;
        };
        if worker.can_recycle() {
            drop(worker.ensure_recycle());
        } else if worker.is_condemned()
            && let Ok(channels) = worker.channels()
        {
            worker.abort_facets();
            if let Some(abort) = &channels.abort_isolate {
                abort();
            }
            let factory = Rc::clone(worker.factory());
            factory.spawn_detached(async move {
                worker.unlink_with_mode(RetireMode::Condemn);
            });
        }
    }
}

impl ChannelFactory {
    /// With props, the channel must be a `ctx.exports` template to specialize.
    pub(crate) fn subrequest_channel(
        &self,
        channel: u32,
        props: KjMaybe<KjOwn<Frankenvalue>>,
        persistent: bool,
    ) -> Result<Box<SubrequestChannel>> {
        let target = self.0.subrequest(channel)?;
        Ok(Box::new(match Option::from(props) {
            Some(_) if channel < self.0.first_with_props.subrequest => {
                return Err(kj::failed!("can't override props for this service"));
            }
            Some(props) => target.for_props(props, persistent)?,
            None => target.clone(),
        }))
    }

    pub(crate) fn global_actor(
        &self,
        channel: u32,
        id: KjOwn<ActorIdHandle>,
        persistent: bool,
    ) -> Result<Box<SubrequestChannel>> {
        let namespace = self.0.namespace(channel)?;
        // The bindings compiler only makes durable bindings to durable namespaces.
        if namespace.unique_key().is_none() {
            return Err(kj::failed!(
                "expected a durable namespace on this actor channel"
            ));
        }
        Ok(SubrequestChannel::new(namespace.channel(id, persistent)))
    }

    pub(crate) fn colo_local_actor(
        &self,
        channel: u32,
        id: &str,
    ) -> Result<Box<SubrequestChannel>> {
        let namespace = self.0.namespace(channel)?;
        if namespace.unique_key().is_some() {
            return Err(kj::failed!(
                "expected an ephemeral namespace on this actor channel"
            ));
        }
        Ok(SubrequestChannel::new(namespace.channel_by_name(id, false)))
    }

    pub(crate) fn actor_class(
        &self,
        channel: u32,
        props: KjMaybe<KjOwn<Frankenvalue>>,
        persistent: bool,
    ) -> Result<Box<ActorClassChannel>> {
        let class = self
            .0
            .tables
            .actor_class
            .get(channel as usize)
            .ok_or_else(|| kj::failed!("invalid actor class channel number"))?;
        Ok(Box::new(match Option::from(props) {
            Some(_) if channel < self.0.first_with_props.actor_class => {
                return Err(kj::failed!("can't override props for this actor class"));
            }
            Some(props) => class.for_props(props, persistent)?,
            None => class.clone(),
        }))
    }

    pub(crate) fn rpc_channel(&self, channel: u32) -> Result<KjRc<ffi::CxxRpcChannel>> {
        self.0
            .tables
            .rpc
            .get(channel as usize)
            .map(|channel| channel.as_kj().clone())
            .ok_or_else(|| kj::failed!("invalid RPC channel number"))
    }

    pub(crate) fn cache_channel(&self) -> Result<Box<SubrequestChannel>> {
        let cache = self.0.cache.clone();
        Ok(SubrequestChannel::new(cache.ok_or_else(|| {
            kj::failed!("jsg.Error: No Cache was configured")
        })?))
    }

    pub(crate) fn access_binding_channel(&self) -> KjMaybe<u32> {
        self.0.access_binding_channel.into()
    }

    pub(crate) fn abort_all_actors(&self, reason: KjMaybe<&ffi::Exception>) -> Result<()> {
        let reason = Option::<&ffi::Exception>::from(reason).map(crate::Error::from);
        if let Some(server) = self.0.server.upgrade() {
            if server.is_multithreaded() {
                return Err(kj::not_implemented!(
                    "abortAllDurableObjects() is not supported in --multithreaded mode"
                ));
            }
            server.abort_all_actors(reason.as_ref());
        }
        Ok(())
    }

    pub(crate) fn delete_all_actors(&self, reason: KjMaybe<&ffi::Exception>) -> Result<()> {
        let reason = Option::<&ffi::Exception>::from(reason).map(crate::Error::from);
        match self.0.server.upgrade() {
            Some(server) if server.is_multithreaded() => Err(kj::not_implemented!(
                "deleteAllDurableObjects() is not supported in --multithreaded mode"
            )),
            Some(server) => server.delete_all_actors(reason.as_ref()),
            None => Ok(()),
        }
    }

    pub(crate) async fn evict_all_actors_for_test(&self, hibernate: bool) -> Result<()> {
        if self
            .0
            .server
            .upgrade()
            .is_some_and(|server| server.is_multithreaded())
        {
            return Err(kj::not_implemented!(
                "evictAllDurableObjects() is not supported in --multithreaded mode"
            ));
        }
        let namespaces = self.0.actor.iter().flatten();
        let evictions = namespaces.map(|namespace| namespace.evict_all_for_test(hibernate));
        futures::future::try_join_all(evictions).await?;
        Ok(())
    }

    /// A dynamic worker unloads. A static worker cannot be replaced, so the call fails; the
    /// runtime treats that failure as fatal and the process ends.
    pub(crate) fn abort_isolate(&self, reason: &str) -> Result<()> {
        match &self.0.abort_isolate {
            Some(abort) => {
                abort();
                Ok(())
            }
            None => Err(kj::failed!(
                "abortIsolate() called, terminating process; reason = {reason}"
            )),
        }
    }

    pub(crate) fn load_isolate(
        &self,
        loader_channel: u32,
        name: KjMaybe<&str>,
        source: KjOwn<DynamicSource>,
    ) -> Result<Box<WorkerStub>> {
        let loader = self
            .0
            .worker_loaders
            .get(loader_channel as usize)
            .ok_or_else(|| kj::failed!("invalid worker loader channel number"))?;
        Ok(Box::new(WorkerStub(loader.load(name.into(), source)?)))
    }

    pub(crate) fn has_debug_port(&self) -> bool {
        self.0.has_debug_port
    }
}

/// See `bench_clock_now` in bridge.rs.
pub fn bench_clock_now() -> ffi::StartupPhaseTiming {
    let now = bench_core::clock::now();
    ffi::StartupPhaseTiming {
        wall_ns: now.wall_ns,
        cpu_ns: now.cpu_ns,
    }
}

/// The timing of a start, as the factory measured it.
fn startup_timing(timing: ffi::WorkerStartupTiming) -> bench_core::startup::StartupTiming {
    let phase = |phase: ffi::StartupPhaseTiming| bench_core::Timing {
        wall_ns: phase.wall_ns,
        cpu_ns: phase.cpu_ns,
    };
    bench_core::startup::StartupTiming {
        isolate: phase(timing.isolate),
        script: phase(timing.script),
        worker: phase(timing.worker),
        total: phase(timing.total),
    }
}
