// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The worker an environment evaluates input in (environment.rs), which never receives an event,
//! and the factories of the session: that worker's, and those of the configs it loads.
//!
//! The worker exists because the APIs need one: an `IoContext` belongs to a worker, and the global
//! scope is a worker's. It is the one worker of a config the REPL writes, compiled on a factory of
//! its own and linked by no server ([`ReplWorker`]). Its main module is empty and it has no
//! bindings and no `ctx.exports`; the environment gives its global scope `workerd`, through which
//! the user loads configs. It has no network and no cache of its own: it reaches the loaded
//! configs through the channels their servers hand out.
//!
//! It always uses the new module registry, whose built-in `node-internal:internal_inspect`
//! renders results (environment.rs), and under which a dynamic `import()` from the REPL
//! resolves as it would from the worker's main module.

use std::rc::Rc;
use std::rc::Weak;

use cxx::KjError;
use cxx::KjExceptionType;
use kj_rs::KjArc;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use workerd_capnp::config;
use workerd_server::Result;
use workerd_server::bindings::no_globals;
use workerd_server::bridge::ffi as server_ffi;
use workerd_server::channels::Channel;
use workerd_server::channels::ChannelFactory;
use workerd_server::channels::ChannelTable;
use workerd_server::channels::PendingToken;
use workerd_server::channels::RequestMetadata;
use workerd_server::channels::SubrequestChannel;
use workerd_server::channels::TokenUsage;
use workerd_server::channels::WorkerInterface;
use workerd_server::config::Factory;
use workerd_server::config::capnp_error;
use workerd_server::worker::FirstWithProps;
use workerd_server::worker::LinkedChannels;

use crate::config::words_from_bytes;

/// The worker's name, which is the config's one service.
const NAME: &str = "repl";
/// The worker's main module, which the REPL never calls into.
const MAIN_MODULE_NAME: &str = "repl.js";
const MAIN_MODULE_BODY: &str = "export default {};";

/// What a session's factories are built from: the process's state and the I/O of the session's
/// event loop.
#[derive(Clone)]
pub struct Resources {
    process: KjArc<server_ffi::ProcessState>,
    io: KjRc<server_ffi::LoopIo>,
}

impl Resources {
    /// The resources of a session on `runtime`'s event loop, which every holder must let go of
    /// before the loop ends, in `process`.
    pub fn new(
        runtime: &mut kj_rs_tokio::Runtime,
        process: KjArc<server_ffi::ProcessState>,
    ) -> std::result::Result<Self, KjError> {
        let io = server_ffi::loop_io_new(runtime.context())?;
        Ok(Self { process, io })
    }
}

/// What an environment's worker is compiled with.
pub struct Options<'a> {
    /// Any valid date, such as 2999-12-31.
    pub compat_date: &'a str,
    /// Every flag, those the REPL adds included (environment.rs).
    pub compat_flags: &'a [String],
    /// `--experimental`, for the compatibility flags and the loaded configs.
    pub experimental: bool,
}

/// An environment's worker, compiled from the config's one service with no server to link it: it
/// receives no events, its `env` and `ctx.exports` are empty, and its global outbound and cache
/// fail with the REPL's messages. The environment opens a request on it ([`Self::new_request`])
/// and runs input in that request's `IoContext`.
pub struct ReplWorker {
    channels: Rc<LinkedChannels>,
    worker: KjOwn<server_ffi::CompiledWorker>,
    info: server_ffi::WorkerInfo,
    /// Outlives the worker. The factories of the configs loaded in the environment hold it too
    /// ([`ConfigFactories`]).
    factory: Rc<Factory>,
}

impl ReplWorker {
    /// The worker on the session's `resources`. Prints the compatibility settings' warnings; an
    /// error, naming the problems, if they are not valid.
    pub async fn new(
        resources: &Resources,
        options: Options<'_>,
    ) -> std::result::Result<Self, KjError> {
        let factory = server_ffi::factory_new(
            &resources.process,
            resources.io.clone(),
            server_ffi::encoded_config_new(config(options.compat_flags)),
            &server_ffi::FactoryOptions {
                // Compiled with FUTURE_FOR_TEST validation, which admits any valid date.
                compat_date_override: Some(options.compat_date.to_owned()).into(),
                force_new_module_registry: true,
                startup_snapshots: false,
                // The worker runs no Python, whatever its flags say: nothing to download.
                python_preload: false,
                ..factory_options(options.experimental)
            },
        )?;
        let factory = Rc::new(Factory::new(factory));
        let globals = no_globals().map_err(capnp_error)?;
        let spec = server_ffi::WorkerSpec {
            name: NAME.to_owned(),
            inbound_listeners: Vec::new(),
            globals: globals.clone(),
            access_blob_header: None.into(),
            memory_limit_mb: 0,
        };
        let mut table = ChannelTable::default();
        let worker = server_ffi::factory_new_worker(
            factory.raw(),
            &spec,
            Some(0).into(),
            None.into(),
            &mut table,
        )
        .await?;
        let info = server_ffi::worker_info(&worker);
        // Fills nothing in, and releases the handle the factory held for it.
        server_ffi::worker_set_ctx_exports(&worker, &globals)?;
        table.set_global_outbound(SubrequestChannel::new(Rc::new(NoNetwork)));
        let channels = Rc::new(LinkedChannels {
            tables: table.finish()?,
            actor: Vec::new(),
            first_with_props: FirstWithProps::default(),
            cache: Some(Rc::new(NoCache)),
            tails: Vec::new(),
            streaming_tails: Vec::new(),
            worker_loaders: Vec::new(),
            access_binding_channel: None,
            has_debug_port: false,
            server: Weak::new(),
            abort_isolate: None,
        });
        for warning in &info.warnings {
            eprintln!("warning: {warning}");
        }
        // The main module cannot fail, so the compatibility settings are all that can.
        if !info.errors.is_empty() {
            return Err(failed(&format!(
                "Invalid compatibility flags:\n  {}",
                info.errors.join("\n  ")
            )));
        }
        Ok(Self {
            channels,
            worker,
            info,
            factory,
        })
    }

    /// The URL of the worker's main module, under which the bundle's modules resolve.
    pub fn main_module_url(&self) -> &str {
        &self.info.main_module_url
    }

    /// A request on the worker, not yet delivered, whose `IoContext` reaches the worker's
    /// channels ([`server_ffi::worker_new_incoming_request`]).
    pub fn new_request(&self) -> Result<KjOwn<server_ffi::IncomingRequest>> {
        server_ffi::worker_new_incoming_request(
            &self.worker,
            Box::new(ChannelFactory(Rc::clone(&self.channels))),
        )
        .map_err(Into::into)
    }

    /// What the servers of the configs loaded in the environment are built from, on the
    /// session's `resources`; `experimental` is `--experimental`.
    pub fn config_factories(&self, resources: &Resources, experimental: bool) -> ConfigFactories {
        ConfigFactories {
            resources: resources.clone(),
            host: Rc::clone(&self.factory),
            experimental,
        }
    }
}

/// What the servers of the configs an environment loads are built from: the session's resources,
/// the factory of the environment's worker, whose header table keys the headers of the requests
/// the REPL sends, and `--experimental`.
pub struct ConfigFactories {
    resources: Resources,
    host: Rc<Factory>,
    experimental: bool,
}

impl ConfigFactories {
    /// A factory for `config`, an encoded `Config` message, whose workers the REPL's call into.
    pub fn new_factory(&self, config: Vec<u64>) -> Result<Factory> {
        Factory::new_hosted(
            &self.resources.process,
            self.resources.io.clone(),
            server_ffi::encoded_config_new(config),
            &factory_options(self.experimental),
            Rc::clone(&self.host),
        )
    }
}

/// The options of a factory of the session, as `workerd serve` builds one without flags.
fn factory_options(experimental: bool) -> server_ffi::FactoryOptions {
    server_ffi::FactoryOptions {
        console_mode: server_ffi::ConsoleMode::STDOUT,
        async_trace_stacks: None.into(),
        async_trace_promises: false,
        experimental,
        pyodide_bundle_disk_cache_dir: None.into(),
        python_save_snapshot: false,
        python_save_baseline_snapshot: false,
        python_load_snapshot: None.into(),
        python_snapshot_dir: None.into(),
        compat_date_override: None.into(),
        default_compat_date: None.into(),
        sync_storage: true,
        tail_workers: true,
        force_new_module_registry: false,
        startup_snapshots: true,
        python_preload: true,
        share_process_state: false,
        multithreaded: false,
    }
}

/// The config of the worker, with `compat_flags`, encoded. It has no date: the factory gives
/// every worker its own (`compat_date_override`).
fn config(compat_flags: &[String]) -> Vec<u64> {
    let mut message = capnp::message::Builder::new_default();
    let mut services = message.init_root::<config::Builder>().init_services(1);
    let mut service = services.reborrow().get(0);
    service.set_name(NAME);
    let mut worker = service.init_worker();
    let mut module = worker.reborrow().init_modules(1).get(0);
    module.set_name(MAIN_MODULE_NAME);
    module.set_es_module(MAIN_MODULE_BODY);
    let mut flags =
        worker.init_compatibility_flags(u32::try_from(compat_flags.len()).unwrap_or(u32::MAX));
    for (index, flag) in (0u32..).zip(compat_flags) {
        flags.set(index, flag.as_str());
    }
    words_from_bytes(&capnp::serialize::write_message_to_words(&message))
}

fn failed(message: &str) -> KjError {
    KjError::new(KjExceptionType::Failed, message.to_owned())
}

fn not_transferable() -> KjError {
    failed("jsg.DOMException(DataCloneError): The REPL's own channels are not transferrable.")
}

/// The worker's global outbound: the REPL has no network of its own.
struct NoNetwork;

impl Channel for NoNetwork {
    fn start_request(&self, _metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Err(failed(
            "jsg.Error: The REPL has no network of its own. Load a config with \
             workerd.loadConfig() and fetch() through one of its services.",
        ))
    }

    fn require_allows_transfer(&self) -> Result<()> {
        Err(not_transferable())
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable())
    }
}

/// The worker's cache: the REPL has none.
struct NoCache;

impl Channel for NoCache {
    fn start_request(&self, _metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Err(failed("jsg.Error: The REPL has no cache."))
    }

    fn require_allows_transfer(&self) -> Result<()> {
        Err(not_transferable())
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable())
    }
}
