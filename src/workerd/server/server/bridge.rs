//! The FFI between the Rust server and the C++ worker factory (worker-factory.h).
//!
//! The factory owns everything that needs the isolate: compiling a worker, starting a request on
//! it, constructing actors and their storage, the RPC bootstrap, channel tokens and the inspector.
//! The server owns everything else and reaches the factory through the `extern "C++"` block; the
//! factory reaches back through the `extern "Rust"` block, whose types are the server's channel
//! objects and its I/O channel factory.
//!
//! Ownership rules: a `KjOwn` moves ownership across the boundary in the direction of the call;
//! a `Box` of a Rust type handed to C++ is a cheap handle (an `Rc` inside), so C++ may hold it
//! for as long as the wrapping KJ object lives and clone it through `*_clone`.

#![allow(
    unsafe_code,
    reason = "holds the cxx bridge, which expands to unsafe FFI glue, the safe wrappers over the bridge's `unsafe fn edit_headers`, `unsafe fn new_*_response` and `unsafe fn image_filter_finish` shims, `ThreadLogger`'s `Send`, `ProcessState`'s `Send` and `Sync`, and `EncodedConfig`'s `Send` and `Sync`"
)]

pub use assets_router::mitigations::should_block_image_response;

pub use crate::channels::ActorAlarms;
pub use crate::channels::ActorClassChannel;
pub use crate::channels::ActorHooks;
pub use crate::channels::ActorNamespaceHandle;
pub use crate::channels::ChannelFactory;
pub use crate::channels::ChannelTable;
pub use crate::channels::KeepAlive;
pub use crate::channels::ServerHandle;
pub use crate::channels::SubrequestChannel;
pub use crate::channels::WorkerInterfaceList;
pub use crate::channels::WorkerStub;
pub use crate::channels::actor_class_channel_from_cxx;
pub use crate::channels::empty_actor_hooks_for_test;
pub use crate::channels::empty_actor_namespace_handle_for_test;
pub use crate::channels::subrequest_channel_from_cxx;
pub use crate::cluster::Committer;
pub use crate::cluster::PeerSession;
pub use crate::cluster::ResultTask;
pub use crate::cluster::result_task_run;
pub use crate::config::HostFactory;
pub use crate::config::host_factory_header_table;
pub use crate::container::handle::ContainerHandle;
pub use crate::container::handle::ContainerPort;
pub use crate::container::handle::ContainerProcess;
pub use crate::entry::PendingCommand;
pub use crate::entry::drain_signal;
pub use crate::entry::run_pending_command;
pub use crate::in_process::InProcessServer;
pub use crate::in_process::close_in_process_server;
pub use crate::in_process::new_in_process_server;
pub use crate::listen::udp::UdpFlow;
pub use crate::log::ThreadBody;
pub use crate::log::thread_body_run;
pub use crate::otlp_export::OtlpExportHandle;
pub use crate::otlp_export::otlp_export;
pub use crate::pyodide::pyodide_bundle_fetch;
pub use crate::services::udp::UdpEgress;
pub use crate::tasks::SpawnedTask;
pub use crate::tasks::task_run;
pub use crate::worker::WorkerHandle;
pub use crate::worker::bench_clock_now;
pub use crate::worker::empty_worker_handle_for_test;

#[cxx::bridge(namespace = "workerd::server")]
#[expect(
    clippy::missing_safety_doc,
    reason = "cxx bridge extern decls; safety is uniform"
)]
#[expect(
    clippy::too_many_arguments,
    reason = "the bridge declarations mirror the C++ signatures"
)]
#[expect(clippy::unnecessary_box_returns, reason = "cxx requires a Box")]
pub mod ffi {
    // A JS value that can cross the RPC boundary: the props of an entrypoint, an actor class or
    // a dynamic worker's env. The frankenvalue crate's bridge declares it, and so defines the
    // one `KjOwn<Frankenvalue>` drop a binary may link.
    #[namespace = "workerd"]
    unsafe extern "C++" {
        include!("workerd/io/frankenvalue/ffi.h");
        type Frankenvalue = frankenvalue::Frankenvalue;
    }

    // The runtime's channels, as the io_channels crate's bridge declares them. They have a `Cxx`
    // prefix here, where the server's own channel types have the plain names.
    #[namespace = "workerd::io_channels"]
    unsafe extern "C++" {
        include!("workerd/io/io-channels/ffi.h");
        #[cxx_name = "SubrequestChannel"]
        type CxxSubrequestChannel = io_channels::ffi::SubrequestChannel;
        #[cxx_name = "ActorClassChannel"]
        type CxxActorClassChannel = io_channels::ffi::ActorClassChannel;
        #[cxx_name = "RpcChannel"]
        type CxxRpcChannel = io_channels::ffi::RpcChannel;
    }

    // workerd's C++ `SqliteDatabase::Vfs`, which the sqlite-rs crate's bridge declares.
    #[namespace = "workerd::rust::sqlite_rs"]
    unsafe extern "C++" {
        include!("workerd/rust/sqlite-rs/ffi.h");
        type SqliteVfs = sqlite_rs::SqliteVfs;
    }

    #[namespace = "kj::rust"]
    unsafe extern "C++" {
        type AsyncInputStream = kj::io::ffi::AsyncInputStream;
        type AsyncIoStream = kj::io::ffi::AsyncIoStream;
        type AsyncOutputStream = kj::io::ffi::AsyncOutputStream;
        type HttpMethod = kj::http::ffi::HttpMethod;
        type HttpHeaderTable = kj::http::ffi::HttpHeaderTable;
        type HttpHeaders = kj::http::ffi::HttpHeaders;
        type HttpServiceResponse = kj::http::ffi::HttpServiceResponse;
        type ConnectResponse = kj::http::ffi::ConnectResponse;
    }

    #[namespace = "workerd::io_context"]
    unsafe extern "C++" {
        include!("workerd/io/io-context/ffi.h");
        type IncomingRequest = io_context::IncomingRequest;
    }

    #[namespace = "workerd::rust::worker"]
    unsafe extern "C++" {
        type WorkerInterface = worker::ffi::bridge::WorkerInterface;
        type CustomEvent = worker::ffi::bridge::CustomEvent;
        type CustomEventResult = worker::ffi::bridge::CustomEventResult;
    }

    #[namespace = "workerd::rust::kj_hyper"]
    unsafe extern "C++" {
        type WebSocketErrorHandler = kj_hyper::ffi::WebSocketErrorHandler;
    }

    // =====================================================================================
    // Plain data

    /// A TCP socket bound before the services start, so a worker can learn its own address
    /// (`Worker::Api::getInboundListeners()`).
    #[derive(Clone)]
    struct InboundListener {
        protocol: String,
        address: String,
        port: u16,
    }

    /// An entrypoint the compiled worker exports. `name` is empty for the default export.
    struct EntrypointInfo {
        name: String,
        is_default: bool,
        handlers: Vec<String>,
    }

    /// What the factory learned while compiling a worker.
    struct WorkerInfo {
        entrypoints: Vec<EntrypointInfo>,
        actor_classes: Vec<String>,
        workflow_classes: Vec<String>,
        /// Config errors and warnings, without the `service <name>: ` prefix.
        errors: Vec<String>,
        warnings: Vec<String>,
        /// The `allow_irrevocable_stub_storage` compatibility flag: whether channel tokens the
        /// worker hands out may outlive the process.
        persistent_self_tokens: bool,
        /// Config workers that can start without Pyodide or a module fallback service.
        lazy_eligible: bool,
        /// The URL of the main module, under which the bundle's modules resolve; empty for a
        /// script that is not a module.
        main_module_url: String,
    }

    struct WorkerSpec {
        name: String,
        /// The worker's inbound TCP listeners, for `Worker::Api::getInboundListeners()`.
        inbound_listeners: Vec<InboundListener>,
        /// The `env` object: an encoded `Globals` message (compiled-bindings.capnp), in words.
        /// Unused for dynamic workers, whose env is a `Frankenvalue`.
        globals: Vec<u64>,
        /// `accessBlobHeader`, when set: requests carrying this header have it parsed into the
        /// request's access info.
        access_blob_header: KjMaybe<String>,
        /// Optional per-isolate memory limit in MiB (`0` uses V8's own limits).
        memory_limit_mb: u32,
    }

    /// A header the rewriter sets to `value`, or removes when it has none.
    struct HeaderEdit {
        name: String,
        value: KjMaybe<String>,
    }

    /// One datagram of a UDP flow; `ended` once the flow is over (an idle timeout).
    struct UdpDatagram {
        ended: bool,
        data: Vec<u8>,
    }

    /// Where the config has an actor class's `container` options:
    /// `services[service_index].worker.durableObjectNamespaces[namespace_index]`.
    #[derive(Clone, Debug, PartialEq, Eq)]
    struct ContainerRef {
        service_index: u32,
        namespace_index: u32,
    }

    /// A label of a container.
    struct ContainerLabel {
        name: String,
        value: String,
    }

    /// A directory snapshot `start()` restores.
    struct ContainerSnapshotRestore {
        snapshot_id: String,
        restore_path: String,
    }

    /// Where `start()` takes the image from: `source_text` names it. `Default` is the config's
    /// image (the union's `containerSnapshotId` member, unset).
    enum ContainerSource {
        Default,
        Image,
        Snapshot,
    }

    /// `rpc::Container::StartParams`. A list the params do not have is empty and not `has_`.
    struct ContainerStart {
        entrypoint: Vec<String>,
        has_entrypoint: bool,
        environment: Vec<String>,
        has_environment: bool,
        enable_internet: bool,
        labels: Vec<ContainerLabel>,
        directory_snapshots: Vec<ContainerSnapshotRestore>,
        source: ContainerSource,
        source_text: String,
        /// The `containers_pid_namespace` compatibility flag.
        pid_namespace: bool,
    }

    /// `rpc::Container::ExecOptions` and the command. A field the params do not have is empty
    /// and not `has_`; the PTY's size is meaningful with `pty`.
    struct ContainerExec {
        cmd: Vec<String>,
        env: Vec<String>,
        has_env: bool,
        working_directory: String,
        has_working_directory: bool,
        user: String,
        has_user: bool,
        combined_output: bool,
        pty: bool,
        pty_cols: u16,
        pty_rows: u16,
    }

    /// How a container's egress mapping proxies what it matches.
    enum EgressProtocol {
        Http,
        Https,
        Tcp,
    }

    /// `rpc::Container::DirectorySnapshot`, without the name, which the shim copies.
    struct ContainerDirectorySnapshot {
        id: String,
        size: u64,
        dir: String,
    }

    /// `rpc::Container::ContainerSnapshot`, without the name, which the shim copies.
    struct ContainerImageSnapshot {
        id: String,
        size: u64,
    }

    /// `rpc::Container::InspectInfo`: `started`, or none.
    struct ContainerInspect {
        started: bool,
        labels: Vec<ContainerLabel>,
        image: String,
    }

    /// A facet's id and class, as the actor that owns the facet resolved them.
    struct FacetStartInfo {
        id: KjOwn<ActorIdHandle>,
        actor_class: Box<ActorClassChannel>,
    }

    /// A response to an `HttpCall`: its status and status text, the value of the header asked for
    /// (empty if it has none), and its body.
    struct HttpAnswer {
        status: u32,
        status_text: String,
        header: String,
        body: KjOwn<AsyncInputStream>,
    }

    /// How long one phase of starting a worker took, on the monotonic and thread CPU clocks, in
    /// nanoseconds.
    struct StartupPhaseTiming {
        wall_ns: i64,
        cpu_ns: i64,
    }

    /// How long the phases of starting a worker took, for `workerd bench`; see
    /// `BenchReport.Group.startup` (bench.capnp) for what each covers.
    struct WorkerStartupTiming {
        isolate: StartupPhaseTiming,
        script: StartupPhaseTiming,
        worker: StartupPhaseTiming,
        total: StartupPhaseTiming,
    }

    /// A config error, or else a warning, as the in-process server (in_process.rs) reports it.
    struct ConfigReport {
        error: bool,
        message: String,
    }

    /// The in-process server's `workerd bench`: whether it passed, and its encoded
    /// `BenchReport` (bench.capnp) in words.
    struct BenchOutcome {
        passed: bool,
        report: Vec<u64>,
    }

    /// How a worker's invocations are exported over OTLP (`worker_set_otlp_exporter`).
    struct OtlpExportSettings {
        /// Invocations export their logs too.
        export_logs: bool,
        /// The share of traces without an upstream sampling decision that are exported.
        sample_ratio: f64,
        /// Each span's `service.instance.id`, unless empty.
        instance_id: String,
    }

    /// Where an actor keeps its data.
    struct ActorStorageSpec {
        /// Durable: keep state across requests. Ephemeral: no storage at all.
        durable: bool,
        enable_sql: bool,
        /// The key of the root actor whose storage this actor shares: its own key for a root
        /// actor, its root's for a facet.
        root_key: String,
        /// A facet's number within its root actor's storage; none for a root actor.
        facet_id: KjMaybe<u32>,
        /// The cluster replicates the actor's commits: each waits for `Committer::commit`.
        replicated: bool,
    }

    /// What a channel token is for (`IoChannelFactory::ChannelTokenUsage`): restoring a stub over
    /// RPC, or from Durable Object storage. The values are the C++ enum's.
    #[repr(u32)]
    enum TokenUsage {
        RPC,
        STORAGE,
    }

    /// Which OTLP signal an export request carries: an `ExportTraceServiceRequest` of spans, or an
    /// `ExportLogsServiceRequest` of log records.
    #[repr(u8)]
    enum OtlpSignal {
        TRACES,
        LOGS,
    }

    /// Where a routed Durable Object call originated across an in-process `--multithreaded` loop
    /// session (`factory_accept_loop_port`).
    #[derive(Hash)]
    #[repr(u8)]
    enum LoopOrigin {
        Local,
        DebugPort,
        ClusterPeer,
    }

    // =====================================================================================
    // The command line (bootstrap.h): the process, the factory, the process's logging and exit.

    /// A text of the config, as its bytes. Cap'n Proto does not check that a text is UTF-8, and
    /// the process takes the config's autogates and V8 flags as they are.
    #[namespace = "workerd::server::cli"]
    struct ConfigText {
        bytes: Vec<u8>,
    }

    #[namespace = "workerd::server::cli"]
    struct ProcessLogging {
        verbose: bool,
        structured: bool,
    }

    /// What the process sets up once (`process_start`, factory/per-process.h), in that order: the
    /// perfetto session, the async trace file, tcmalloc, the autogates, the modes, V8.
    #[namespace = "workerd::server::cli"]
    struct ProcessOptions {
        perfetto_trace_path: KjMaybe<String>,
        perfetto_trace_categories: KjMaybe<String>,
        async_trace_path: KjMaybe<String>,
        /// The gates to enable, each `workerd-autogate-<name>`; others are ignored.
        autogates: Vec<ConfigText>,
        v8_flags: Vec<ConfigText>,
        /// Every gate, over `autogates`.
        all_autogates: bool,
        /// Info logging, so that uncaught exceptions are displayed.
        info_logging: bool,
        predictable: bool,
        gc_stress: bool,
        /// Bench mode, on before any worker compiles.
        bench_mode: bool,
        /// V8 background platform thread count (`0` lets V8 choose from host online CPUs).
        v8_background_threads: u32,
    }

    /// Where workers' `console` output goes (`Worker::ConsoleMode`): to an attached inspector
    /// only, or to stdout and stderr too.
    #[namespace = "workerd::server::cli"]
    #[repr(u8)]
    enum ConsoleMode {
        INSPECTOR_ONLY,
        STDOUT,
    }

    /// What one worker factory is built with (`factory_new`).
    #[namespace = "workerd::server::cli"]
    struct FactoryOptions {
        console_mode: ConsoleMode,
        async_trace_stacks: KjMaybe<u32>,
        async_trace_promises: bool,
        experimental: bool,
        pyodide_bundle_disk_cache_dir: KjMaybe<String>,
        python_save_snapshot: bool,
        python_save_baseline_snapshot: bool,
        python_load_snapshot: KjMaybe<String>,
        python_snapshot_dir: KjMaybe<String>,
        /// Every worker's compatibility date; none may specify its own.
        compat_date_override: KjMaybe<String>,
        /// The compatibility date of workers that don't specify one.
        default_compat_date: KjMaybe<String>,
        /// Whether Durable Object storage is written synchronously.
        sync_storage: bool,
        /// Whether requests get tail workers.
        tail_workers: bool,
        /// Every worker uses the new module registry, whatever its flags say.
        force_new_module_registry: bool,
        /// Whether a worker may start from a startup snapshot, under the STARTUP_SNAPSHOT
        /// autogate.
        startup_snapshots: bool,
        /// Whether compiling a Python worker first loads the Pyodide bundle its flags select.
        python_preload: bool,
        /// Whether this factory shares process-wide state (channel token key, named
        /// `MemoryCacheProvider`, and bundled process ID / test clock) across replicated worker
        /// threads (`--multithreaded`).
        share_process_state: bool,
        /// Whether this factory runs under `--multithreaded`.
        multithreaded: bool,
    }

    /// What the binary was built from, as `workerd bench`'s report records it.
    #[namespace = "workerd::server::cli"]
    struct BuildInfo {
        /// The release date of the workerd source.
        workerd_version: String,
        /// "release", "debug", or "sanitizer".
        build_mode: String,
        v8_version: String,
    }

    #[namespace = "workerd"]
    unsafe extern "C++" {
        include!("workerd/util/thread-scopes.h");

        /// Whether the process runs `workerd bench`, which turns bench mode on before any worker
        /// compiles.
        #[cxx_name = "isBenchMode"]
        fn is_bench_mode() -> bool;
    }

    #[namespace = "kj_rs_tokio"]
    unsafe extern "C++" {
        include!("kj-rs-tokio/tokio-event-port.h");

        /// The KJ event loop's context (`kj_rs_tokio::Runtime::context`): the
        /// `kj::Timer` and `kj::EventLoop` the process's C++ runs on.
        type TokioAsyncIoContext = kj_rs_tokio::TokioAsyncIoContext;
    }

    #[namespace = "workerd::server"]
    unsafe extern "C++" {
        include!("workerd/server/factory/per-process.h");

        /// What the process sets up once and every factory shares (factory/per-process.h).
        type ProcessState;
    }

    #[namespace = "workerd::server"]
    unsafe extern "C++" {
        include!("workerd/server/factory/loop-io.h");

        /// The I/O the factories on one loop share (factory/loop-io.h): the loop's timer and
        /// clock, a tokio-backed `kj::Network` over the loop, the disk and entropy. Every factory
        /// built over it holds a reference.
        type LoopIo;
    }

    #[namespace = "workerd::server::cli"]
    unsafe extern "C++" {
        include!("workerd/server/factory/bootstrap.h");

        /// Runs `command` (`run_pending_command`) with the process's logging set up on the C++
        /// stack around it: the crash handler, info logging if `verbose`, and the JSON logger if
        /// `structured` (KJ requires a `kj::ExceptionCallback` to live on the stack of the
        /// thread that installs it). The command's result is the result.
        fn with_process_context(
            logging: &ProcessLogging,
            command: Box<PendingCommand>,
        ) -> Result<i32>;

        /// Sets up the process (`ProcessState::start`, factory/per-process.h): perfetto, the async
        /// trace file, tcmalloc, autogates, the test and bench modes and V8. Once per process:
        /// an error once V8 has started. Other errors mean the process failed to start.
        ///
        /// Every factory built on it holds a reference, so it is torn down -- V8 disposed, the
        /// async trace file ended, the perfetto trace flushed -- once the last factory and this
        /// handle are dropped.
        fn process_start(options: &ProcessOptions) -> Result<KjArc<ProcessState>>;

        /// Every autogate's kebab-case name (util/autogate.h), in the order the gates are
        /// declared. [`ProcessOptions`] takes each as `workerd-autogate-<name>`.
        fn autogate_keys() -> Vec<String>;

        /// The I/O of the factories on `event_loop`, which must be this thread's. It dies before
        /// the Runtime (the timer and the loop must outlive everything on them), and so does every
        /// factory built over it, since each holds a reference.
        fn loop_io_new(event_loop: Pin<&mut TokioAsyncIoContext>) -> Result<KjRc<LoopIo>>;

        /// The worker factory over `config` on `process` and `io`, holding a reference to both,
        /// which it drops after itself, the process's first, and retaining a shared reference to
        /// `config`. An error means the factory could not be built.
        fn factory_new(
            process: &ProcessState,
            io: KjRc<LoopIo>,
            config: KjArc<EncodedConfig>,
            options: &FactoryOptions,
        ) -> Result<KjOwn<WorkerFactory>>;

        /// [`factory_new`] for a factory whose workers the factory of `host` calls into: it
        /// rekeys headers between the header table of `host` and its own
        /// (`WorkerFactory::Options::hostHeaderTable`), and holds `host` until after it is
        /// destroyed.
        fn factory_new_hosted(
            process: &ProcessState,
            io: KjRc<LoopIo>,
            config: KjArc<EncodedConfig>,
            options: &FactoryOptions,
            host: Box<HostFactory>,
        ) -> Result<KjOwn<WorkerFactory>>;

        fn build_info() -> Result<BuildInfo>;

        /// The newest compatibility date a worker may specify: today's, or the build's maximum
        /// if that is earlier. `workerd bench`'s `--compat-date=latest`, and its default.
        fn newest_compat_date() -> Result<String>;

        /// Ends the process with `code` at once, without running destructors (what
        /// `kj::ProcessContext::exit()` does when `KJ_CLEAN_SHUTDOWN` is not set). Does not return.
        fn cli_exit(code: i32);

        /// A log line for KJ's logger, at a `kj::LogSeverity` (`log.rs` maps tracing
        /// levels onto it).
        fn kj_log(severity: u8, file: &str, line: u32, message: &str);

        /// The calling thread's logger, for a thread the process starts to install around its
        /// body (`kj::ExceptionCallback::getThreadInitializer`): the JSON logger under
        /// structured logging.
        type ThreadLogger;
        fn thread_logger() -> KjOwn<ThreadLogger>;
        /// Runs `body` on the calling thread with `logger` installed around it.
        fn run_with_logger(logger: KjOwn<ThreadLogger>, body: Box<ThreadBody>);

        /// One of the command line's own messages under structured logging, at a
        /// `kj::LogSeverity`: a line of the JSON logger's format on stderr, where the logger's
        /// own lines go to stdout. What supervises the process reads the reason of a failed
        /// start from stderr.
        fn json_log_to_stderr(severity: u8, file: &str, line: u32, message: &str);

        /// Writes `text` to stderr with one write that does not block, so that all of it, part
        /// of it or none of it is written, for a process that ends at once. Writes nothing on
        /// Windows.
        fn write_stderr_nonblocking(text: &str);
    }

    // =====================================================================================
    // C++: the factory

    unsafe extern "C++" {
        include!("workerd/server/factory/worker-factory.h");

        /// An immutable, atomically refcounted encoded `Config` message (segment table, then
        /// segments, in 8-byte words), shared across worker factories without copying its bytes.
        type EncodedConfig;

        /// Wraps `config` in a shared [`EncodedConfig`] without copying its backing buffer.
        fn encoded_config_new(config: Vec<u64>) -> KjArc<EncodedConfig>;

        /// Everything shared by the workers of one server: the V8 system, the HTTP header
        /// table, the capnp factories, the channel token handler, the inspector. Created by the
        /// command line (`factory_new`) for the lifetime of a run.
        type WorkerFactory;

        /// The config, as the bytes of an encoded `Config` message the factory and the server
        /// both read. Retained by the factory for the run; every reader into it stays valid.
        fn factory_config<'a>(factory: &'a WorkerFactory) -> &'a [u8];
        fn factory_experimental(factory: &WorkerFactory) -> bool;
        /// Whether requests get tail workers (`WorkerFactory::Options::tailWorkers`): not under
        /// `workerd bench`, unless given `--trace`.
        fn factory_tail_workers(factory: &WorkerFactory) -> bool;
        /// Registers the server as the resolver of channel tokens and debug-port requests.
        /// Tokens cannot be decoded before this.
        fn factory_set_server(factory: &WorkerFactory, server: Box<ServerHandle>);
        /// Adds a background task to the factory's task set; it starts on the next turn of the
        /// event loop. See `Factory::spawn`.
        fn factory_spawn(factory: &WorkerFactory, task: Box<SpawnedTask>);
        /// Drops every background task now. The server's drop does this before it unlinks its
        /// services, as a task may hold an actor and so its worker.
        fn factory_clear_tasks(factory: &WorkerFactory);
        /// Runs the tasks the server's drop spawned (and the tasks those spawn), then drops the
        /// rest. See `Factory::settle_tasks`.
        async fn factory_settle_tasks(factory: &WorkerFactory) -> Result<()>;
        /// The reading of the factory's `kj::Timer`, in nanoseconds since the timer's origin.
        fn factory_timer_now(factory: &WorkerFactory) -> u64;
        /// Completes `nanos` from now on the factory's `kj::Timer`.
        async fn factory_sleep(factory: &WorkerFactory, nanos: u64);
        /// The header table every `kj::HttpHeaders` handed to a worker is built against.
        fn factory_header_table<'a>(factory: &'a WorkerFactory) -> &'a HttpHeaderTable;

        /// Compiles a worker: its script, bindings and exports. Any config error is reported in
        /// the returned info rather than thrown; a worker with errors still exists so that the
        /// server can keep reporting the config's other errors.
        ///
        /// The code comes from the config's `services[config_service]` (a `worker` service) or,
        /// for a dynamic worker, from `dynamic_source`, which is fetched here; its global
        /// outbound and the capabilities in its `env` go into `channels`, which numbers them for
        /// the `env`. Compiling a config worker adds nothing to `channels`.
        async fn factory_new_worker(
            factory: &WorkerFactory,
            spec: &WorkerSpec,
            config_service: KjMaybe<u32>,
            dynamic_source: KjMaybe<KjOwn<DynamicSource>>,
            channels: &mut ChannelTable,
        ) -> Result<KjOwn<CompiledWorker>>;
        /// Compiles a validated config worker on the factory's compiler thread.
        async fn factory_compile_lazy_worker(
            factory: &WorkerFactory,
            spec: &WorkerSpec,
            config_service: u32,
            ctx_exports: &[u64],
        ) -> Result<KjOwn<CompiledWorker>>;
        /// Signals stop, rejects queued and future lazy compilations, and interrupts startup JS
        /// without blocking the calling loop; final thread join happens in `~WorkerFactory`.
        fn factory_stop_compiler(factory: &WorkerFactory);
        /// Reports lazy jobs and selects the test module on worker threads.
        fn factory_enable_compiler_test(factory: &WorkerFactory, worker_id: usize);
        /// Compiles a throwaway copy of the config's worker `services[config_service]`, which
        /// `spec` compiled, in a new isolate, destroys it, and returns how long the phases of
        /// starting it took, for `workerd bench`. The copy has no inspector. Fails if the copy
        /// fails to start.
        async fn factory_start_throwaway_worker(
            factory: &WorkerFactory,
            spec: &WorkerSpec,
            config_service: u32,
        ) -> Result<WorkerStartupTiming>;

        /// Whether the config's assets service `services[config_service]` prefers serving an
        /// asset to a navigation (`assetsSecFetchModeNavigateHeaderPrefersAssetServing`), under
        /// its user worker's compatibility flags, or, with none, its own.
        fn factory_assets_navigation_prefers_asset_serving(
            factory: &WorkerFactory,
            config_service: u32,
        ) -> Result<bool>;
        /// Empty unless the Worker's compatibility flags preclude multithreaded serving.
        fn factory_refused_in_multithreaded(
            factory: &WorkerFactory,
            config_service: u32,
        ) -> Result<String>;

        /// A compiled worker: the isolate, script and `Worker` plus what was learned compiling
        /// them.
        type CompiledWorker;
        fn worker_info(worker: &CompiledWorker) -> WorkerInfo;
        /// Compiles `ctx.exports` from an encoded `Globals` message. Called once, after the
        /// server has numbered the worker's loopback channels.
        fn worker_set_ctx_exports(worker: &CompiledWorker, globals: &[u64]) -> Result<()>;
        /// Installs the exporter for this worker's invocation spans, which hands their requests
        /// to `exporter` (`otlp_export`), with `settings`. Without a call, the worker exports
        /// nothing. The server selects eligible workers when it links their services, once per
        /// worker.
        fn worker_set_otlp_exporter(
            worker: &CompiledWorker,
            exporter: Box<OtlpExportHandle>,
            settings: &OtlpExportSettings,
        );
        /// Cancels the worker's requests still in flight (background work past the response: a
        /// `waitUntil()`, a tail worker's event), each of which holds the worker and its I/O
        /// channels; and drops a dynamic worker's tails, which may refer back to the worker that
        /// loaded it. Releases the worker's OTLP exporter reference too. Called when the server
        /// unlinks the worker.
        fn worker_unlink(worker: &CompiledWorker);
        /// Whether this worker's isolate has exceeded its V8 heap limit and been terminated.
        fn worker_is_condemned(worker: &CompiledWorker) -> bool;
        /// Whether this worker has no requests, actors, waitUntil tasks, or other runtime handles
        /// keeping its isolate alive.
        fn worker_is_idle(worker: &CompiledWorker) -> bool;
        fn worker_watch_termination(worker: &CompiledWorker, handle: Box<WorkerHandle>);
        /// Starts a request on the worker. `channels` is the worker's I/O channel table for this
        /// request; `tails` receive the request's trace once it completes (the server passes none
        /// for a request that is itself a tail worker's, so that tails do not trace themselves,
        /// and none for a dynamic worker, whose tails are its source's and the factory's own).
        /// A static worker's entrypoint mints its own self token, which restores a stub to it.
        fn worker_start_request(
            worker: &CompiledWorker,
            entrypoint: KjMaybe<&str>,
            props: KjMaybe<KjOwn<Frankenvalue>>,
            actor: KjMaybe<&ActorHandle>,
            channels: Box<ChannelFactory>,
            metadata: KjOwn<RequestMetadata>,
            tails: Box<WorkerInterfaceList>,
        ) -> Result<KjOwn<WorkerInterface>>;
        /// Opens a request on the worker for a host that runs code in it in-process, such as
        /// `workerd repl`: an `IncomingRequest`, not yet delivered, whose `IoContext` reaches the
        /// worker's I/O channels through `channels`. It has no entrypoint, props, actor, trace or
        /// tails.
        fn worker_new_incoming_request(
            worker: &CompiledWorker,
            channels: Box<ChannelFactory>,
        ) -> Result<KjOwn<IncomingRequest>>;
        /// Runs an idle actor's captured hook and flushes its writes, without starting a request
        /// through the container's retirement gate or counting the actor as active. `tails`
        /// receive the hook's trace, as they would a request's on `class_name`. Only
        /// `metadata`'s self token is used.
        async fn worker_run_actor_on_hibernate(
            worker: &CompiledWorker,
            actor: &ActorHandle,
            class_name: &str,
            channels: Box<ChannelFactory>,
            tails: Box<WorkerInterfaceList>,
            metadata: KjOwn<RequestMetadata>,
        ) -> Result<()>;
        /// `inner` with `keep` attached: dropped once `inner` has been.
        fn worker_interface_attach(
            inner: KjOwn<WorkerInterface>,
            keep: Box<KeepAlive>,
        ) -> KjOwn<WorkerInterface>;
        /// `channel` as the runtime holds it: a C++ channel as itself, and the server's own in a
        /// `SubrequestChannelHandle`.
        fn subrequest_channel_into_kj(
            channel: Box<SubrequestChannel>,
        ) -> KjRc<CxxSubrequestChannel>;
        /// Runs the `bench()` handler of the request `worker` with `params`, an encoded
        /// `BenchParams` message (bench.capnp) in words. Returns the `BenchReport.Group` the
        /// handler filled in, encoded, without its name. The failures of the handler's code are
        /// in the group; an error means the handler could not be run at all.
        async fn worker_bench(worker: KjOwn<WorkerInterface>, params: &[u64]) -> Result<Vec<u64>>;
        /// Constructs an actor of `class_name` whose storage lives in `storage`. `hooks` is the
        /// actor's way back to the server; `hibernation_manager` is the evicted predecessor's,
        /// whose WebSockets the actor adopts. `container` gives the actor its container's Docker
        /// client: the one a live container with the actor's id already has, else a new one.
        fn worker_new_actor(
            worker: &CompiledWorker,
            class_name: &str,
            props: KjMaybe<KjOwn<Frankenvalue>>,
            id: KjOwn<ActorIdHandle>,
            storage: &ActorStorage,
            spec: &ActorStorageSpec,
            hooks: Box<ActorHooks>,
            hibernation_manager: KjMaybe<KjRc<HibernationManager>>,
            container: KjMaybe<&ContainerRef>,
            container_client: KjMaybe<KjOwn<ContainerCapability>>,
        ) -> Result<KjOwn<ActorHandle>>;

        /// A live actor.
        type ActorHandle;
        /// An actor's `onBroken()`, which does not keep the actor alive: dropping the actor
        /// closes its storage at once, whoever still waits for this.
        type ActorBroken;
        fn actor_on_broken(actor: &ActorHandle) -> KjOwn<ActorBroken>;
        /// Resolves when the actor breaks (an uncaught error, an eviction request, a storage
        /// failure); the error is the reason.
        async fn actor_broken(broken: KjOwn<ActorBroken>) -> Result<()>;
        /// Aborts the actor with `reason`; every in-flight request fails.
        fn actor_abort(actor: &ActorHandle, reason: KjException);
        /// Shuts the actor down without a reason: its background work stops, and nothing is
        /// failed.
        fn actor_stop(actor: &ActorHandle);
        /// Stops the actor's storage, as aborting it with `reason` does first: writes it has yet
        /// to flush fail with `reason`, and so does any later use.
        fn actor_shut_down_storage(actor: &ActorHandle, reason: KjException);
        fn actor_has_on_hibernate_handler(actor: &ActorHandle) -> bool;
        fn actor_is_shared(actor: &ActorHandle) -> bool;
        /// The isolate lock hibernating the actor's WebSockets takes, with no request to take
        /// it on behalf of.
        type ActorLock;
        async fn actor_lock(actor: &ActorHandle) -> Result<KjOwn<ActorLock>>;
        /// Shuts the actor down for eviction: hibernates its WebSockets (given `lock`, if it
        /// has a hibernation manager), then stops its background work with `reason` as the
        /// disconnect reason. Returns false without touching the actor if something still holds
        /// a strong reference to it (a request raced in); the caller retries later.
        fn actor_shutdown(
            actor: &ActorHandle,
            reason: &str,
            lock: KjMaybe<KjOwn<ActorLock>>,
        ) -> Result<bool>;
        /// Resets the actor's SQLite database while its connection is open (`deleteAllActors`).
        /// Fails if it cannot, as while a transaction is open.
        fn actor_reset_storage(actor: &ActorHandle) -> Result<()>;
        /// Closes the actor's database, if it has one; later use of it throws.
        fn actor_close_storage(actor: &ActorHandle);
        /// The actor's hibernation manager, to hand to the actor that replaces it after eviction.
        fn actor_hibernation_manager(actor: &ActorHandle) -> KjMaybe<KjRc<HibernationManager>>;
        type HibernationManager;

        /// A facet's start info, as the actor that owns the facet supplies it; resolving it
        /// yields the facet's id and class.
        type FacetStart;
        async fn facet_start_resolve(start: KjOwn<FacetStart>) -> Result<FacetStartInfo>;

        /// A Durable Object id: a 32-byte id for a durable namespace, or a name for an
        /// ephemeral one.
        type ActorIdHandle;
        fn actor_id_clone(id: &ActorIdHandle) -> KjOwn<ActorIdHandle>;
        /// The key the server files the actor under: the hex id, or the name.
        fn actor_id_key(id: &ActorIdHandle) -> String;
        /// Whether `id` carries a name from `idFromName()` (including the empty string `""`).
        fn actor_id_has_name(id: &ActorIdHandle) -> bool;
        /// The name `idFromName()` was given, or empty: its bytes, which need not be UTF-8.
        fn actor_id_name<'a>(id: &'a ActorIdHandle) -> &'a [u8];
        fn actor_id_from_name(name: &str) -> KjOwn<ActorIdHandle>;
        /// The id of a durable namespace, from its hex text (a debug-port request).
        fn actor_id_from_hex(hex: &str) -> Result<KjOwn<ActorIdHandle>>;
        /// The id `idFromName(name)` gives in the durable namespace `unique_key`, `name` being
        /// its bytes, which need not be UTF-8.
        fn actor_id_from_durable_name(unique_key: &str, name: &[u8]) -> KjOwn<ActorIdHandle>;
        /// The id `idFromString(hex)` gives in the durable namespace `unique_key`: an error if
        /// `hex` is not an id of that namespace.
        fn actor_id_from_durable_string(
            unique_key: &str,
            hex: &str,
        ) -> Result<KjOwn<ActorIdHandle>>;
        /// The id of root actor `actor` (its hex) of the namespace `unique_key`, for running its
        /// alarm: checked against the namespace, and carrying the name the actor was created with
        /// (its bytes, which need not be UTF-8).
        fn actor_id_for_alarm(
            unique_key: &str,
            actor: &str,
            name: KjMaybe<&[u8]>,
        ) -> Result<KjOwn<ActorIdHandle>>;
        /// `WorkerInterface::ALARM_RETRY_START_SECONDS` and `ALARM_RETRY_MAX_TRIES`, which the
        /// alarm scheduler's retry constants copy; a test checks that they are equal.
        fn alarm_retry_start_seconds() -> u64;
        fn alarm_retry_max_tries() -> u32;

        /// The storage of one actor namespace: its directory on disk (or none for in-memory
        /// storage) and the SQLite VFS over it.
        type ActorStorage;
        /// `path` is the namespace's directory; empty for in-memory storage. `actors` is told of
        /// the actors' alarms and the writes SQLite makes.
        fn factory_new_actor_storage(
            factory: &WorkerFactory,
            path: &str,
            unique_key: &str,
            actors: Box<ActorNamespaceHandle>,
        ) -> Result<KjOwn<ActorStorage>>;
        /// The storage's SQLite VFS, which keeps the storage alive.
        fn actor_storage_vfs(storage: &ActorStorage) -> KjOwn<SqliteVfs>;
        /// Deletes the storage of the facet `name` of the actor numbered `parent_facet_id` (none
        /// for the root), and its descendants'. Nothing for a root actor that never had facets.
        fn actor_storage_delete_facet(
            storage: &ActorStorage,
            root_key: &str,
            parent_facet_id: KjMaybe<u32>,
            name: &str,
        ) -> Result<()>;
        /// Replaces the storage of the facet `dst` (and its descendants') with a copy of the
        /// facet `src`'s, both facets of the actor numbered `parent_facet_id`.
        fn actor_storage_clone_facet(
            storage: &ActorStorage,
            root_key: &str,
            parent_facet_id: KjMaybe<u32>,
            src: &str,
            dst: &str,
        ) -> Result<()>;
        /// The number of a named facet of the root actor `root_key`, allocating one if new.
        /// None for in-memory storage (an `ActorCache` per actor), which numbers no facets.
        fn actor_storage_facet_id(
            storage: &ActorStorage,
            root_key: &str,
            parent_facet_id: KjMaybe<u32>,
            name: &str,
        ) -> Result<KjMaybe<u32>>;
        /// Removes the root actor `root_key`'s databases, its facets', and their index.
        fn actor_storage_clear(storage: &ActorStorage, root_key: &str) -> Result<()>;

        /// A channel a Worker gave a container's egress, decoded from its token.
        type EgressChannel;
        /// The channel an egress channel token names.
        fn factory_decode_egress_token(
            factory: &WorkerFactory,
            token: &[u8],
        ) -> Result<KjOwn<EgressChannel>>;
        fn egress_channel_start_request(channel: &EgressChannel) -> Result<KjOwn<WorkerInterface>>;
        /// Hands `tunnel`, a container's connection to `host` whose CONNECT is accepted, to the
        /// channel's `connect()`; fails if the Worker rejects it.
        async fn egress_channel_connect(
            factory: &WorkerFactory,
            channel: &EgressChannel,
            host: &str,
            tunnel: KjOwn<AsyncIoStream>,
        ) -> Result<()>;

        /// A Worker's `ByteStream` a process's output goes to: `capnp::ExplicitEndOutputStream`.
        type ExecOutput;
        async fn exec_output_write(output: Pin<&mut ExecOutput>, data: &[u8]) -> Result<()>;
        /// Ends the stream, and drops it once it has ended.
        async fn exec_output_end(output: KjOwn<ExecOutput>) -> Result<()>;
        fn exec_output_abort(output: Pin<&mut ExecOutput>, reason: KjException);

        /// A container's client as the `rpc::Container::Client` an actor holds.
        type ContainerCapability;
        fn new_container_capability(
            factory: &WorkerFactory,
            client: Box<ContainerHandle>,
        ) -> KjOwn<ContainerCapability>;
        /// Gives `metadata` what made it when an actor's work makes it: the actor's
        /// `ActorHooks::stamp_cause`.
        fn stamp_current_actor_cause(metadata: Pin<&mut RequestMetadata>);

        /// The source of a dynamic worker, as the worker that loads it supplies it; handed
        /// straight to `factory_new_worker`.
        type DynamicSource;

        /// Metadata of one request: the cf blob, the client address, span parents, the token
        /// factory a restored stub should use.
        type RequestMetadata;
        fn new_request_metadata(
            cf_blob_json: KjMaybe<&str>,
            client_address: KjMaybe<&str>,
        ) -> KjOwn<RequestMetadata>;
        /// The cf blob the request carries, as JSON.
        fn request_metadata_cf_blob_json(metadata: &RequestMetadata) -> KjMaybe<String>;
        /// Continue a single valid `traceparent` from a trusted socket.
        fn request_metadata_set_traceparent(
            metadata: Pin<&mut RequestMetadata>,
            headers: &HttpHeaders,
        );
        /// Marks the request as coming through a stub that was, or may be, stored durably.
        fn request_metadata_set_from_persistent_stub(
            metadata: Pin<&mut RequestMetadata>,
            persistent: bool,
        );
        /// The draining cluster node that sent the request on.
        fn request_metadata_forwarded_by(metadata: &RequestMetadata) -> KjMaybe<String>;
        /// Names this draining node as the one that sent the request on.
        fn request_metadata_set_forwarded_by(metadata: Pin<&mut RequestMetadata>, node: &str);
        /// Whether the work of an object being handed off made the request, as its maker said.
        fn request_metadata_from_handoff(metadata: &RequestMetadata) -> bool;
        /// The objects whose work made the request, as its maker said.
        fn request_metadata_caused_by(metadata: &RequestMetadata) -> Vec<String>;
        /// Sets what made the request, also for a peer it is sent to.
        fn request_metadata_set_cause(
            metadata: Pin<&mut RequestMetadata>,
            from_handoff: bool,
            caused_by: Vec<String>,
        );
        /// Makes stubs the request creates for the actor itself restorable: they encode the
        /// actor's namespace and id.
        fn request_metadata_set_actor_self_token(
            factory: &WorkerFactory,
            metadata: Pin<&mut RequestMetadata>,
            unique_key: &str,
            id: &ActorIdHandle,
            persistent: bool,
        );

        /// A `kj::Exception` the factory hands the server as an abort reason. `exception_throw`
        /// throws it: the `Err` is how the server reads it, with its type, description,
        /// location and details.
        #[namespace = "kj"]
        type Exception;
        fn exception_throw(exception: &Exception) -> Result<()>;
        /// `error` the way KJ prints an exception (`kj::str`): `file:line: type: description`.
        /// Without a stack trace, which a `KjError` does not carry.
        fn exception_text(error: KjException) -> String;

        fn frankenvalue_from_json(json: &str) -> KjOwn<Frankenvalue>;
        fn frankenvalue_clone(value: &Frankenvalue) -> KjOwn<Frankenvalue>;
        fn frankenvalue_is_empty(value: &Frankenvalue) -> bool;
        /// An empty object.
        fn frankenvalue_new() -> KjOwn<Frankenvalue>;
        /// Sets the property `name` to a service stub (a `Fetcher` in JS) over `channel`.
        fn frankenvalue_set_service_stub(
            value: Pin<&mut Frankenvalue>,
            name: &str,
            channel: Box<SubrequestChannel>,
        );

        /// Serves a capnp-over-HTTP-CONNECT connection: the peer's `WorkerdBootstrap` dispatches
        /// events to `target`. Resolves when the connection closes.
        async fn factory_accept_bootstrap(
            factory: &WorkerFactory,
            stream: KjOwn<AsyncIoStream>,
            target: Box<SubrequestChannel>,
        ) -> Result<()>;
        /// Serves a debug-port connection, resolving entrypoints and actors through the server
        /// (`factory_set_server`).
        async fn factory_accept_debug_port(
            factory: &WorkerFactory,
            stream: KjOwn<AsyncIoStream>,
        ) -> Result<()>;
        /// Serves a cluster peer's session: the debug port's interface, its `getActor` for
        /// clustered namespaces (`resolve_peer_actor`) and its `getEntrypoint` for the cluster's
        /// caches (`resolve_peer_cache`). Once `closing` fails, the session disconnects with its
        /// error, which fails every call the peer still has out on it; it resolves once the peer
        /// shut its side of the connection too.
        async fn factory_accept_cluster_peer(
            factory: &WorkerFactory,
            stream: KjOwn<AsyncIoStream>,
            session: Box<PeerSession>,
            closing: Box<ResultTask>,
        ) -> Result<()>;
        /// Serves an in-process `--multithreaded` loop session: `WorkerdDebugPort.getActor` for
        /// Durable Objects owned by this worker thread (`resolve_loop_actor`), and `getEntrypoint`
        /// for coordinator-hosted services (`resolve_loop_service`).
        async fn factory_accept_loop_port(
            factory: &WorkerFactory,
            stream: KjOwn<AsyncIoStream>,
            origin: LoopOrigin,
        ) -> Result<()>;
        /// The client side of a capnp-over-HTTP-CONNECT connection to an external server.
        type RpcClient;
        fn new_rpc_client(
            factory: &WorkerFactory,
            stream: KjOwn<AsyncIoStream>,
        ) -> KjOwn<RpcClient>;
        /// An actor over a `WorkerdDebugPort` `session` (a cluster peer session or an in-process
        /// `--multithreaded` loop session). Pipelined: no round trip until its first event. It
        /// keeps the session alive. `actor_name` is `Some(bytes)` when created via `idFromName()`
        /// (including empty `""`), or `None` when unnamed.
        fn rpc_client_debug_actor(
            session: &RpcClient,
            service: &str,
            class_name: &str,
            actor_id: &str,
            actor_name: KjMaybe<&[u8]>,
        ) -> Result<KjOwn<RpcClient>>;
        /// A service on a cluster peer, by `WorkerdDebugPort.getEntrypoint` over `session`: a
        /// worker's default entrypoint, or a service that is not a worker. Pipelined, and it
        /// keeps the session alive, as `rpc_client_debug_actor`.
        fn rpc_client_debug_entrypoint(
            session: &RpcClient,
            service: &str,
        ) -> Result<KjOwn<RpcClient>>;
        /// Sends a custom event (a trace, a JS RPC session, a tail stream, a UDP flow) to the
        /// peer's `WorkerdBootstrap`.
        async fn rpc_client_custom_event(
            client: &RpcClient,
            event: KjOwn<CustomEvent>,
            cf_blob_json: KjMaybe<&str>,
        ) -> Result<CustomEventResult>;
        async fn rpc_client_on_disconnect(client: &RpcClient);
        /// Starts an event on the peer's `WorkerdBootstrap`: HTTP, WebSockets and JS RPC all
        /// cross as capnp. The client must outlive the returned interface.
        fn rpc_client_start_request(
            client: &RpcClient,
            metadata: KjOwn<RequestMetadata>,
        ) -> KjOwn<WorkerInterface>;
        /// Same as `rpc_client_start_request` for in-process multithreaded loop sessions, failing
        /// `ctx.restore()` with a `--multithreaded`-specific error instead of a generic
        /// Frankenvalue error.
        fn rpc_client_start_loop_request(
            client: &RpcClient,
            metadata: KjOwn<RequestMetadata>,
        ) -> KjOwn<WorkerInterface>;
        /// An HTTP request made from Rust: its body is written, then its response awaited.
        type HttpCall;
        /// Starts `method url` with `headers` and a body of `length` bytes on `interface`.
        fn http_call(
            interface: KjOwn<WorkerInterface>,
            method: HttpMethod,
            url: &str,
            headers: &HttpHeaders,
            length: u64,
        ) -> Result<KjOwn<HttpCall>>;
        /// The request's body, to write all `length` bytes to.
        fn http_call_body<'a>(call: Pin<&'a mut HttpCall>) -> Pin<&'a mut AsyncOutputStream>;
        /// Ends the request's body and awaits the response, with the value of `header`, a
        /// name as sent (in lowercase, as `http::HeaderMap` sends it).
        async fn http_call_response(call: KjOwn<HttpCall>, header: &str) -> Result<HttpAnswer>;

        /// The detail ids (`jsg/exception.h`) that mark a request refused before anything ran:
        /// `REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID` and `ACTOR_PREDECESSOR_REJECTED_DETAIL_ID`.
        fn request_not_delivered_detail_id() -> u64;
        fn actor_predecessor_rejected_detail_id() -> u64;
        /// The detail id (`jsg/exception.h`) that marks a request's failure as after it reached
        /// the object: `REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID`.
        fn request_delivered_detail_id() -> u64;

        /// Starts the inspector on `address` on its own thread; every isolate the factory
        /// creates afterwards registers with it. Returns the bound port. With
        /// `stop_on_drain_signal`, that thread stops the inspector on each `drain_signal`.
        fn factory_start_inspector(
            factory: &WorkerFactory,
            address: &str,
            stop_on_drain_signal: bool,
        ) -> Result<u16>;
        /// Ends the inspector's `DevTools` sessions, as their clients closing them would, and stops
        /// it listening. Resolves once they are gone, and with them their references to the
        /// isolates. Resolves at once without an inspector.
        async fn factory_stop_inspector(factory: &WorkerFactory) -> Result<()>;

        // The listeners' shims (worker-factory-listen.c++).

        /// A copy of `headers` with the optional trace parent, `edits` and `injected` applied in order.
        ///
        /// # Safety
        ///
        /// The copy keeps a reference to the header table of `headers`, which the `KjOwn` does
        /// not carry: the caller keeps that table alive for as long as the copy exists.
        unsafe fn edit_headers(
            table: &HttpHeaderTable,
            headers: &HttpHeaders,
            trace_source: KjMaybe<Pin<&mut RequestMetadata>>,
            edits: &[HeaderEdit],
            injected: &[HeaderEdit],
        ) -> Result<KjOwn<HttpHeaders>>;
        /// A response that applies `edits` to the headers of every `send()` and
        /// `acceptWebSocket()` before forwarding to `inner`, which it borrows for its life.
        unsafe fn new_rewriting_response<'a>(
            inner: Pin<&'a mut HttpServiceResponse>,
            table: &HttpHeaderTable,
            edits: &[HeaderEdit],
        ) -> Result<KjOwn<HttpServiceResponse>>;
        /// A response that sends the user Worker's answer to a request for a remote image only
        /// if `should_block_image_response` lets it through, else a 403 whose body
        /// `image_filter_finish` writes. Borrows `inner` for its life.
        unsafe fn new_image_filter_response<'a>(
            inner: Pin<&'a mut HttpServiceResponse>,
        ) -> KjOwn<HttpServiceResponse>;
        async unsafe fn image_filter_finish<'a>(
            response: Pin<&'a mut HttpServiceResponse>,
        ) -> Result<()>;
        /// The `ConnectResponse` of a raw TCP socket's `connect()`: accepting does nothing,
        /// rejecting discards the body.
        fn new_null_connect_response() -> KjOwn<ConnectResponse>;
        /// An in-process server's host (in_process/host.rs) keys its headers by
        /// `WorkerFactory::Options::hostHeaderTable`: a copy of the host's request `headers`
        /// keyed by the factory's table; and responses, which borrow the host's `inner` for
        /// their life, whose headers are copied into the host's table on the way out.
        fn host_request_headers(
            factory: &WorkerFactory,
            headers: &HttpHeaders,
        ) -> Result<KjOwn<HttpHeaders>>;
        unsafe fn new_host_response<'a>(
            factory: &WorkerFactory,
            inner: Pin<&'a mut HttpServiceResponse>,
        ) -> Result<KjOwn<HttpServiceResponse>>;
        unsafe fn new_host_connect_response<'a>(
            factory: &WorkerFactory,
            inner: Pin<&'a mut ConnectResponse>,
        ) -> Result<KjOwn<ConnectResponse>>;
        /// `JsgifyWebSocketErrors`: the WebSocket error handler whose exceptions reach JS as
        /// `Error`s, for every server and client the Rust server runs.
        fn new_jsgify_websocket_errors() -> KjOwn<WebSocketErrorHandler>;
        /// A `connect()` event delivering one UDP flow, addressed as `address`.
        fn new_udp_connect_event(address: &str, flow: Box<UdpFlow>) -> KjOwn<CustomEvent>;
        fn is_udp_egress(event: Pin<&mut CustomEvent>) -> bool;
        fn udp_egress_host(event: Pin<&mut CustomEvent>) -> Result<String>;
        async fn complete_udp_egress(
            event: KjOwn<CustomEvent>,
            socket: Box<UdpEgress>,
        ) -> Result<CustomEventResult>;

        type TokenUsage;
        /// Channel tokens (channel-token.h): what restores a channel later, over RPC or from
        /// Durable Object storage. Encoding a channel whose target is not `persistent` for
        /// storage fails with a `DataCloneError`.
        ///
        /// A token is encoded at once; its bytes are ready at once too unless a channel in the
        /// props has a token of its own that is not (see `PendingToken`). The props are borrowed
        /// for the encoding only.
        fn factory_encode_subrequest_token(
            factory: &WorkerFactory,
            service_name: &str,
            entrypoint: KjMaybe<&str>,
            props: KjMaybe<&Frankenvalue>,
            persistent: bool,
            usage: TokenUsage,
        ) -> Result<KjOwn<PendingToken>>;
        fn factory_encode_actor_class_token(
            factory: &WorkerFactory,
            service_name: &str,
            class_name: &str,
            props: KjMaybe<&Frankenvalue>,
            persistent: bool,
            usage: TokenUsage,
        ) -> Result<KjOwn<PendingToken>>;
        fn factory_encode_actor_token(
            factory: &WorkerFactory,
            unique_key: &str,
            id: &ActorIdHandle,
            persistent: bool,
            usage: TokenUsage,
        ) -> Result<KjOwn<PendingToken>>;
        /// A channel token as `ChannelTokenHandler` encodes it: bytes that are ready at once,
        /// or a promise of them. `SubrequestChannel::getTokenMaybeSync()` hands the ready bytes
        /// out synchronously, which is what lets a stub be stored inline in Durable Object
        /// storage.
        type PendingToken;
    }

    // =====================================================================================
    // Rust: the server's channel objects
    //
    // An async function that borrows its arguments is declared `async unsafe fn f<'a>` with the
    // one lifetime on every reference: the form the bridge requires for a future that is not
    // `'static`. C++ keeps the arguments alive until the promise settles or is destroyed.

    extern "Rust" {
        /// A thread's body, run by `run_with_logger` (log.rs).
        type ThreadBody;
        fn thread_body_run(body: Box<ThreadBody>);

        /// The Rust half of a command, run by `with_process_context` (entry.rs).
        type PendingCommand;
        fn run_pending_command(command: Box<PendingCommand>) -> Result<i32>;

        /// The factory that a factory from `factory_new_hosted` rekeys headers against
        /// (config.rs), and the header table it does that with.
        type HostFactory;
        #[expect(
            clippy::needless_lifetimes,
            reason = "the bridge exposes a returned reference's lifetime to C++ only by name"
        )]
        unsafe fn host_factory_header_table<'a>(host: &'a HostFactory) -> &'a HttpHeaderTable;

        /// The server run inside another program's event loop (in_process.rs), on a factory
        /// that program built: a test, or `workerd repl`. After `mock_internet`, connections to
        /// public addresses go to loopback names instead. `run` is `workerd serve` until `drain`,
        /// with `--debug-port` if `debug_port` is not empty; `start` is `workerd serve` in the
        /// background, until the server is closed, and resolves once it listens; `test` is
        /// `workerd test`; `bench` is `workerd bench` with `params`, an encoded `BenchParams`
        /// message. `next_report` is the next config error or warning, `take_reports` those
        /// reported so far. `connect` and `accept` are the two ends of a `loopback:` name.
        ///
        /// For a host that calls into the server it started, on a factory with a
        /// `hostHeaderTable`: `service` and `socket` are channels to a service and to an http
        /// socket, which `revoke` (or closing the server) revokes along with every request
        /// started on them.
        type InProcessServer;
        fn new_in_process_server(factory: KjOwn<WorkerFactory>) -> Box<InProcessServer>;
        fn mock_internet(self: &InProcessServer);
        async unsafe fn run<'a>(self: &'a InProcessServer, debug_port: &'a str) -> Result<()>;
        async unsafe fn start<'a>(self: &'a InProcessServer) -> Result<()>;
        async unsafe fn test<'a>(
            self: &'a InProcessServer,
            service_pattern: &'a str,
            entrypoint_pattern: &'a str,
        ) -> Result<bool>;
        async unsafe fn bench<'a>(
            self: &'a InProcessServer,
            service_pattern: &'a str,
            entrypoint_pattern: &'a str,
            params: &'a [u64],
        ) -> Result<BenchOutcome>;
        fn drain(self: &InProcessServer);
        fn add_deployment_service(self: &InProcessServer, deployment: &str, service: &str);
        fn add_skipped_deployment_service(self: &InProcessServer, deployment: &str, service: &str);
        async unsafe fn next_report<'a>(self: &'a InProcessServer) -> ConfigReport;
        fn take_reports(self: &InProcessServer) -> Vec<ConfigReport>;
        fn connect(self: &InProcessServer, name: &str) -> Result<KjOwn<AsyncIoStream>>;
        async unsafe fn accept<'a>(
            self: &'a InProcessServer,
            name: &'a str,
        ) -> Result<KjOwn<AsyncIoStream>>;
        /// `entrypoint` (the default without one) of the config's service `name`, resolved as
        /// the debug port's `getEntrypoint` resolves it, with `props` bound if given.
        fn service(
            self: &InProcessServer,
            name: &str,
            entrypoint: KjMaybe<&str>,
            props: KjMaybe<KjOwn<Frankenvalue>>,
        ) -> Result<Box<SubrequestChannel>>;
        /// The object of the config's service `service`'s Durable Object class `class_name`
        /// named by `name` (as `idFromName()` names it) or by `id` (as `idFromString()` does),
        /// one of which is given.
        fn actor(
            self: &InProcessServer,
            service: &str,
            class_name: &str,
            name: KjMaybe<&str>,
            id: KjMaybe<&str>,
        ) -> Result<Box<SubrequestChannel>>;
        /// HTTP requests to the config's http socket `name`, as a client of it would send them.
        fn socket(self: &InProcessServer, name: &str) -> Result<Box<SubrequestChannel>>;
        /// Revokes, with `reason` (what failed requests say), every channel `service`, `actor`
        /// and `socket` handed out. The first reason stands.
        fn revoke(self: &InProcessServer, reason: &str);
        /// Drains and awaits the run `start` started, then ends the server's tasks and drops the
        /// factory, logging an error if a service still holds it.
        async fn close_in_process_server(server: Box<InProcessServer>) -> Result<()>;

        /// A reading of the monotonic and thread CPU clocks that `workerd bench` times with
        /// (`bench_core::clock::now()`): the difference of two readings is how long the code
        /// between them took. The factory times the phases of a throwaway start with it.
        fn bench_clock_now() -> StartupPhaseTiming;

        /// A container's client (container/handle.rs), behind the C++ shim's
        /// `rpc::Container::Server`, which keeps the handle alive while a call runs.
        type ContainerHandle;
        async unsafe fn status<'a>(self: &'a ContainerHandle) -> Result<bool>;
        async unsafe fn start<'a>(
            self: &'a ContainerHandle,
            params: &'a ContainerStart,
        ) -> Result<()>;
        async unsafe fn monitor<'a>(self: &'a ContainerHandle) -> Result<i32>;
        async unsafe fn destroy<'a>(self: &'a ContainerHandle) -> Result<()>;
        async unsafe fn signal<'a>(self: &'a ContainerHandle, signo: u32) -> Result<()>;
        async unsafe fn exec<'a>(
            self: &'a ContainerHandle,
            params: &'a ContainerExec,
            // Not `stdout` and `stderr`, which are macros on Windows.
            out: KjMaybe<KjOwn<ExecOutput>>,
            err: KjMaybe<KjOwn<ExecOutput>>,
        ) -> Result<Box<ContainerProcess>>;
        async unsafe fn tcp_port<'a>(
            self: &'a ContainerHandle,
            port: u16,
        ) -> Result<Box<ContainerPort>>;
        async unsafe fn set_inactivity_timeout<'a>(
            self: &'a ContainerHandle,
            duration_ms: i64,
        ) -> Result<()>;
        async unsafe fn set_egress<'a>(
            self: &'a ContainerHandle,
            protocol: EgressProtocol,
            host_port: &'a str,
            token: &'a [u8],
        ) -> Result<()>;
        async unsafe fn snapshot_directory<'a>(
            self: &'a ContainerHandle,
            dir: &'a str,
        ) -> Result<ContainerDirectorySnapshot>;
        async unsafe fn snapshot_container<'a>(
            self: &'a ContainerHandle,
        ) -> Result<ContainerImageSnapshot>;
        async unsafe fn inspect<'a>(self: &'a ContainerHandle) -> Result<ContainerInspect>;
        async unsafe fn set_labels<'a>(
            self: &'a ContainerHandle,
            labels: &'a [ContainerLabel],
        ) -> Result<()>;

        /// A process a container's `exec()` started, behind `rpc::Container::ProcessHandle`.
        type ContainerProcess;
        fn pid(self: &ContainerProcess) -> i32;
        async unsafe fn wait<'a>(self: &'a ContainerProcess) -> Result<i32>;
        /// The process's stdin; its `shutdownWrite()` ends it.
        fn stdin_writer(self: &ContainerProcess) -> Result<KjOwn<AsyncIoStream>>;
        async unsafe fn kill<'a>(self: &'a ContainerProcess, signo: u32) -> Result<()>;
        async unsafe fn resize<'a>(self: &'a ContainerProcess, cols: u16, rows: u16) -> Result<()>;

        /// A port of a container, behind `rpc::Container::Port`: `connect()` is a tunnel to it.
        type ContainerPort;
        async unsafe fn connect<'a>(self: &'a ContainerPort) -> Result<KjOwn<AsyncIoStream>>;

        /// A worker's handle on the server's OTLP exporter (otlp_export.rs). `otlp_export`
        /// queues an encoded request of `signal` holding `count` spans or log records; it never
        /// fails, and does nothing once the server has unlinked its exporter.
        type OtlpExportHandle;
        fn otlp_export(handle: &OtlpExportHandle, signal: OtlpSignal, request: &[u8], count: u32);

        /// `workerd serve`'s next drain signal (entry.rs), for the inspector's thread to stop the
        /// inspector on: a Worker paused in the debugger blocks the thread that would drain.
        async fn drain_signal();

        /// A background task of the server, run by the factory's task set (`factory_spawn`);
        /// `task_run` is the promise the task set holds.
        type SpawnedTask;
        async fn task_run(task: Box<SpawnedTask>) -> Result<()>;

        /// The bytes of Pyodide bundle `version` (pyodide.rs): read from the disk cache in
        /// `cache_dir`, else downloaded and written to the cache. Empty when there is no bundle
        /// to be had; a bundle is never empty.
        // TODO(cleanup): Return `KjMaybe<Vec<u8>>` rather than an empty `Vec` for no bundle, once
        // the cxx fork's `KjMaybe` supports `Vec` (`check_type_kj_maybe` in
        // src/rust/cxx/syntax/check.rs).
        async unsafe fn pyodide_bundle_fetch<'a>(
            cache_dir: KjMaybe<&'a str>,
            version: &'a str,
            integrity: &'a str,
        ) -> Result<Vec<u8>>;

        /// The server, for the factory's callbacks: resolving channel tokens and debug-port
        /// requests to channels. A weak handle: the server owns the factory, and every call
        /// fails once the server is gone.
        type ServerHandle;
        fn server_clone(self: &ServerHandle) -> Box<ServerHandle>;
        fn resolve_entrypoint(
            self: &ServerHandle,
            service_name: &str,
            entrypoint: KjMaybe<&str>,
            props: KjOwn<Frankenvalue>,
            persistent: bool,
        ) -> Result<Box<SubrequestChannel>>;
        fn resolve_actor_class(
            self: &ServerHandle,
            service_name: &str,
            class_name: KjMaybe<&str>,
            props: KjOwn<Frankenvalue>,
            persistent: bool,
        ) -> Result<Box<ActorClassChannel>>;
        fn resolve_actor(
            self: &ServerHandle,
            unique_key: &str,
            id: KjOwn<ActorIdHandle>,
            persistent: bool,
        ) -> Result<Box<SubrequestChannel>>;
        /// The debug port's `getEntrypoint`: a worker's entrypoint (the default without
        /// `entrypoint`), or a service that is not a worker, with `props` bound if given.
        fn resolve_debug_entrypoint(
            self: &ServerHandle,
            service_name: &str,
            entrypoint: KjMaybe<&str>,
            props: KjMaybe<KjOwn<Frankenvalue>>,
        ) -> Result<Box<SubrequestChannel>>;
        /// The debug port's `getActor`: an actor of `class_name` in the service, by its id (hex
        /// for a durable namespace, the name for an ephemeral one).
        fn resolve_debug_actor(
            self: &ServerHandle,
            service_name: &str,
            class_name: &str,
            actor_id: &str,
        ) -> Result<Box<SubrequestChannel>>;
        /// A cluster peer's `getActor`: an actor of a clustered namespace, by its hex id and
        /// optional name (its bytes, which need not be UTF-8), whose requests `session` counts.
        fn resolve_peer_actor(
            self: &ServerHandle,
            session: &PeerSession,
            service_name: &str,
            class_name: &str,
            actor_id: &str,
            actor_name: KjMaybe<&[u8]>,
        ) -> Result<Box<SubrequestChannel>>;
        /// A cluster peer's `getEntrypoint`: a clustered `cache` service, whose requests
        /// `session` counts.
        fn resolve_peer_cache(
            self: &ServerHandle,
            session: &PeerSession,
            service_name: &str,
        ) -> Result<Box<SubrequestChannel>>;
        /// An in-process `--multithreaded` loop session's `getActor`: an actor owned by this
        /// worker thread, preserving `actor_name` and `origin`.
        fn resolve_loop_actor(
            self: &ServerHandle,
            service_name: &str,
            class_name: &str,
            actor_id: &str,
            actor_name: KjMaybe<&[u8]>,
            origin: LoopOrigin,
        ) -> Result<Box<SubrequestChannel>>;
        /// An in-process `--multithreaded` loop session's `getEntrypoint`: a coordinator-hosted
        /// service (such as a clustered `cache` service).
        fn resolve_loop_service(
            self: &ServerHandle,
            service_name: &str,
        ) -> Result<Box<SubrequestChannel>>;
        /// A session a cluster peer has open here (`ClusterNode`).
        type PeerSession;

        /// A worker's I/O channel table for one request: what its bindings reach.
        type ChannelFactory;
        type WorkerHandle;
        fn subrequest_channel(
            self: &ChannelFactory,
            channel: u32,
            props: KjMaybe<KjOwn<Frankenvalue>>,
            persistent: bool,
        ) -> Result<Box<SubrequestChannel>>;
        fn global_actor(
            self: &ChannelFactory,
            channel: u32,
            id: KjOwn<ActorIdHandle>,
            persistent: bool,
        ) -> Result<Box<SubrequestChannel>>;
        fn colo_local_actor(
            self: &ChannelFactory,
            channel: u32,
            id: &str,
        ) -> Result<Box<SubrequestChannel>>;
        fn actor_class(
            self: &ChannelFactory,
            channel: u32,
            props: KjMaybe<KjOwn<Frankenvalue>>,
            persistent: bool,
        ) -> Result<Box<ActorClassChannel>>;
        /// The RPC channel a dynamic worker's `env` refers to by `channel`.
        fn rpc_channel(self: &ChannelFactory, channel: u32) -> Result<KjRc<CxxRpcChannel>>;
        /// The channel of the worker's cache API outbound, if configured.
        fn cache_channel(self: &ChannelFactory) -> Result<Box<SubrequestChannel>>;
        /// The channel of the worker's Cloudflare Access identity binding, whose props come from
        /// the request's access blob, if the worker has one.
        fn access_binding_channel(self: &ChannelFactory) -> KjMaybe<u32>;
        fn abort_all_actors(self: &ChannelFactory, reason: KjMaybe<&Exception>) -> Result<()>;
        fn delete_all_actors(self: &ChannelFactory, reason: KjMaybe<&Exception>) -> Result<()>;
        async unsafe fn evict_all_actors_for_test<'a>(
            self: &'a ChannelFactory,
            hibernate: bool,
        ) -> Result<()>;
        /// Aborts the isolate. A dynamic worker unloads; a static worker cannot be replaced, so
        /// the error is what ends the process.
        fn abort_isolate(self: &ChannelFactory, reason: &str) -> Result<()>;
        /// Called once when the worker's isolate exceeds its V8 heap limit: unloads a dynamic
        /// worker or recycles a config worker's isolate.
        fn condemn_isolate(self: &WorkerHandle);
        /// Empty handles for C++ factory unit tests.
        fn empty_worker_handle_for_test() -> Box<WorkerHandle>;
        fn empty_actor_namespace_handle_for_test() -> Box<ActorNamespaceHandle>;
        fn empty_actor_hooks_for_test() -> Box<ActorHooks>;
        /// Loads a dynamic worker, reachable as the returned stub's entrypoints and classes.
        fn load_isolate(
            self: &ChannelFactory,
            loader_channel: u32,
            name: KjMaybe<&str>,
            source: KjOwn<DynamicSource>,
        ) -> Result<Box<WorkerStub>>;
        /// Whether this worker has the workerd debug port binding.
        fn has_debug_port(self: &ChannelFactory) -> bool;

        /// A loaded dynamic worker.
        type WorkerStub;
        fn entrypoint(
            self: &WorkerStub,
            name: KjMaybe<&str>,
            props: KjOwn<Frankenvalue>,
        ) -> Box<SubrequestChannel>;
        fn actor_class(
            self: &WorkerStub,
            name: KjMaybe<&str>,
            props: KjOwn<Frankenvalue>,
        ) -> Box<ActorClassChannel>;

        /// Something that can start a request: a worker entrypoint, an actor, an external
        /// server, the network, a directory. The methods that start a request and take the
        /// channel's token are those of a channel of the server's own, which C++ wraps; a C++
        /// channel stored here comes back to C++ as itself, through `cxx_channel`.
        type SubrequestChannel;
        fn subrequest_channel_clone(self: &SubrequestChannel) -> Box<SubrequestChannel>;
        /// The C++ channel this is, if it is one.
        fn cxx_channel(self: &SubrequestChannel) -> KjMaybe<KjRc<CxxSubrequestChannel>>;
        /// A C++ channel, to store.
        fn subrequest_channel_from_cxx(
            channel: KjRc<CxxSubrequestChannel>,
        ) -> Box<SubrequestChannel>;
        fn start_request(
            self: &SubrequestChannel,
            metadata: KjOwn<RequestMetadata>,
        ) -> Result<KjOwn<WorkerInterface>>;
        /// Whether the channel may be handed to another worker, as a stub.
        fn require_allows_transfer(self: &SubrequestChannel) -> Result<()>;
        /// The channel token that restores this channel.
        fn token(self: &SubrequestChannel, usage: TokenUsage) -> Result<KjOwn<PendingToken>>;
        async unsafe fn evict_for_test<'a>(
            self: &'a SubrequestChannel,
            hibernate: bool,
        ) -> Result<()>;

        /// A Durable Object class, from which actors are made.
        type ActorClassChannel;
        fn actor_class_channel_clone(self: &ActorClassChannel) -> Box<ActorClassChannel>;
        fn cxx_channel(self: &ActorClassChannel) -> KjMaybe<KjRc<CxxActorClassChannel>>;
        fn actor_class_channel_from_cxx(
            channel: KjRc<CxxActorClassChannel>,
        ) -> Box<ActorClassChannel>;
        fn require_allows_transfer(self: &ActorClassChannel) -> Result<()>;
        fn token(self: &ActorClassChannel, usage: TokenUsage) -> Result<KjOwn<PendingToken>>;

        /// A worker's channel tables as compiling it fills them: the factory adds a dynamic
        /// worker's channels from its source as it rewrites them into the `env`'s channel
        /// numbers. Each `add_*` returns the channel's number.
        type ChannelTable;
        fn set_global_outbound(self: &mut ChannelTable, channel: Box<SubrequestChannel>);
        fn add_subrequest(self: &mut ChannelTable, channel: Box<SubrequestChannel>) -> u32;
        fn add_actor_class(self: &mut ChannelTable, channel: Box<ActorClassChannel>) -> u32;
        fn add_rpc(self: &mut ChannelTable, channel: KjRc<CxxRpcChannel>) -> u32;

        /// A Durable Object namespace, for its storage.
        type ActorNamespaceHandle;
        /// The namespace's alarms, for a root actor's storage to set its alarm in.
        fn alarms(self: &ActorNamespaceHandle) -> Result<Box<ActorAlarms>>;
        /// Whether the cluster replicates the namespace's actors.
        fn replicated(self: &ActorNamespaceHandle) -> bool;
        /// Called as SQLite opens one of the namespace's files: fails once this instance's
        /// cluster lease has lapsed.
        fn check_open(self: &ActorNamespaceHandle) -> Result<()>;
        /// A write SQLite made to one of the namespace's WAL files.
        fn wal_write(self: &ActorNamespaceHandle, file: &str, offset: u64, data: &[u8]);
        /// The database `file`, a root actor's or a facet's, was deleted with the facet's
        /// descendants.
        fn database_reset(self: &ActorNamespaceHandle, file: &str);
        /// Indexes root actor `actor`'s alarm at `at_ms` (0: cleared) in the cluster: done once
        /// a peer would find it. `name` is the one the actor was created with by
        /// `idFromName()`, or empty: its bytes, which need not be UTF-8.
        fn alarm_set(
            self: &ActorNamespaceHandle,
            actor: &str,
            name: &[u8],
            at_ms: u64,
        ) -> Box<ResultTask>;
        /// Indexes the alarm at `at_ms` that root actor `actor` came with as it opened here,
        /// unless one is indexed no later. `name` is as for `alarm_set`.
        fn alarm_opened(
            self: &ActorNamespaceHandle,
            actor: &str,
            name: &[u8],
            at_ms: u64,
        ) -> Box<ResultTask>;

        /// A namespace's alarms, as a root actor's storage sets them: in the namespace's local
        /// scheduler (or its store once the namespace is gone), or forwarded asynchronously to the
        /// coordinator thread in `--multithreaded` mode.
        type ActorAlarms;
        /// Sets root actor `actor`'s alarm (none: deletes it). `name` is the one the actor was
        /// created with by `idFromName()`, if any: its bytes, which need not be UTF-8. The task
        /// resolves once the alarm is stored: at once for a local namespace, or in
        /// `--multithreaded` mode once the coordinator has persisted it.
        fn schedule(
            self: &ActorAlarms,
            actor: &str,
            name: KjMaybe<&[u8]>,
            scheduled_time_ns: KjMaybe<i64>,
        ) -> Result<Box<ResultTask>>;
        /// Ensures root actor `actor` has an alarm scheduled at `scheduled_time_ns` or earlier
        /// when opening its SQLite database, without clobbering a waiting, running, or retrying
        /// alarm that already covers it.
        fn ensure(
            self: &ActorAlarms,
            actor: &str,
            name: KjMaybe<&[u8]>,
            scheduled_time_ns: i64,
        ) -> Result<Box<ResultTask>>;

        /// An actor's way back to the server: the requests it raises for itself, its facets
        /// (named child actors sharing its storage), and its transitions between idle and active.
        type ActorHooks;
        /// Starts a request the actor raises for itself: an alarm, a hibernated WebSocket's
        /// event.
        fn start_request(
            self: &ActorHooks,
            metadata: KjOwn<RequestMetadata>,
        ) -> Result<KjOwn<WorkerInterface>>;
        fn depth(self: &ActorHooks) -> u32;
        /// The channel of the named facet, starting it if needed once `start` resolves.
        fn facet(
            self: &ActorHooks,
            name: &str,
            start: KjOwn<FacetStart>,
        ) -> Result<Box<SubrequestChannel>>;
        fn abort_facet(self: &ActorHooks, name: &str, reason: &Exception);
        fn delete_facet(self: &ActorHooks, name: &str) -> Result<()>;
        fn clone_facet(self: &ActorHooks, src: &str, dst: &str) -> Result<()>;
        /// Whether the cluster replicates the actor's storage.
        fn replicated(self: &ActorHooks) -> bool;
        /// The actor's first request started.
        fn active(self: &ActorHooks);
        /// The actor's last request ended.
        fn inactive(self: &ActorHooks);
        /// What makes the actor's commits durable, when the cluster replicates it.
        fn committer(self: &ActorHooks) -> Result<Box<Committer>>;
        /// Gives a request the actor's work makes what made it (`Cause`).
        fn stamp_cause(self: &ActorHooks, metadata: Pin<&mut RequestMetadata>);

        type Committer;
        /// Makes the commits captured so far durable.
        fn commit(self: &Committer) -> Box<ResultTask>;
        /// A Rust future C++ awaits with `result_task_run`, or already complete (`is_ready()`).
        type ResultTask;
        fn is_ready(self: &ResultTask) -> bool;
        async fn result_task_run(task: Box<ResultTask>) -> Result<()>;

        /// What a request's interface keeps alive (`worker_interface_attach`).
        type KeepAlive;

        /// One UDP flow (every datagram to and from one peer, until idle), as the
        /// `workerd::DatagramChannel` of a `UdpConnectCustomEvent`.
        type UdpFlow;
        /// Whether the user Worker's answer to a request for a remote image is blocked.
        fn should_block_image_response(status: u16, content_type: &[u8]) -> bool;

        /// The next datagram, or `ended`. One call at a time.
        async unsafe fn receive<'a>(self: &'a UdpFlow) -> Result<UdpDatagram>;
        async unsafe fn send<'a>(self: &'a UdpFlow, datagram: &'a [u8]) -> Result<()>;

        type UdpEgress;
        async unsafe fn udp_receive<'a>(self: &'a UdpEgress) -> Result<UdpDatagram>;
        async unsafe fn udp_send<'a>(self: &'a UdpEgress, datagram: &'a [u8]) -> Result<()>;

        /// The `WorkerInterface`s of a request's tail workers.
        type WorkerInterfaceList;
        fn len(self: &WorkerInterfaceList) -> usize;
        fn is_streaming(self: &WorkerInterfaceList, index: usize) -> bool;
        fn take(self: &mut WorkerInterfaceList, index: usize) -> Result<KjOwn<WorkerInterface>>;
    }
}

// SAFETY: a thread logger is made to be moved to the thread it is for, as `kj::Thread` moves the
// initializer it wraps to the thread it starts; it is used there alone.
unsafe impl Send for ffi::ThreadLogger {}

// SAFETY: the process's state is `kj::AtomicRefcounted` and usable from any thread
// (factory/per-process.h); the bridge reaches it through `const` references only.
unsafe impl Send for ffi::ProcessState {}
// SAFETY: as for `Send`.
unsafe impl Sync for ffi::ProcessState {}

// SAFETY: `EncodedConfig` is `kj::AtomicRefcounted` and holds only an immutable
// `::rust::Vec<uint64_t>` whose buffer is freed through Rust's thread-safe global allocator when
// the last reference drops (factory/worker-factory.h); the bridge reaches it through `const`
// references and `KjArc` only.
unsafe impl Send for ffi::EncodedConfig {}
// SAFETY: as for `Send`.
unsafe impl Sync for ffi::EncodedConfig {}

// =====================================================================================
/// A KJ object that forwards to another, which it borrows for its life; the type carries the
/// borrow.
pub struct Wrapper<'a, T: kj_rs::OwnTarget> {
    wrapper: kj_rs::KjOwn<T>,
    _inner: std::marker::PhantomData<&'a mut T>,
}

impl<T: kj_rs::OwnTarget> Wrapper<'_, T> {
    /// Takes `wrapper`, a KJ object that borrows another for the lifetime the type carries.
    ///
    /// # Safety
    /// `wrapper` must not use what it borrows after that lifetime ends.
    unsafe fn new(wrapper: kj_rs::KjOwn<T>) -> Self {
        Self {
            wrapper,
            _inner: std::marker::PhantomData,
        }
    }

    pub fn as_mut(&mut self) -> std::pin::Pin<&mut T> {
        self.wrapper.as_mut()
    }
}

/// See `ffi::new_rewriting_response`.
pub fn rewriting_response<'a>(
    inner: std::pin::Pin<&'a mut ffi::HttpServiceResponse>,
    table: &ffi::HttpHeaderTable,
    edits: &[ffi::HeaderEdit],
) -> crate::Result<Wrapper<'a, ffi::HttpServiceResponse>> {
    // SAFETY: the wrapper carries `inner`'s lifetime, so it cannot outlive it.
    unsafe {
        Ok(Wrapper::new(ffi::new_rewriting_response(
            inner, table, edits,
        )?))
    }
}

/// See `ffi::new_host_response`.
pub fn host_response<'a>(
    factory: &ffi::WorkerFactory,
    inner: std::pin::Pin<&'a mut ffi::HttpServiceResponse>,
) -> crate::Result<Wrapper<'a, ffi::HttpServiceResponse>> {
    // SAFETY: the wrapper carries `inner`'s lifetime, so it cannot outlive it.
    unsafe { Ok(Wrapper::new(ffi::new_host_response(factory, inner)?)) }
}

/// See `ffi::new_host_connect_response`.
pub fn host_connect_response<'a>(
    factory: &ffi::WorkerFactory,
    inner: std::pin::Pin<&'a mut ffi::ConnectResponse>,
) -> crate::Result<Wrapper<'a, ffi::ConnectResponse>> {
    // SAFETY: the wrapper carries `inner`'s lifetime, so it cannot outlive it.
    unsafe {
        Ok(Wrapper::new(ffi::new_host_connect_response(
            factory, inner,
        )?))
    }
}

/// The headers `edit_headers` returns. Borrows the headers they were copied from, whose header
/// table they share.
pub struct EditedHeaders<'a> {
    headers: kj_rs::KjOwn<ffi::HttpHeaders>,
    _source: std::marker::PhantomData<&'a ffi::HttpHeaders>,
}

impl std::ops::Deref for EditedHeaders<'_> {
    type Target = ffi::HttpHeaders;

    fn deref(&self) -> &ffi::HttpHeaders {
        &self.headers
    }
}

/// See `ffi::edit_headers`.
pub fn edit_headers<'a>(
    table: &ffi::HttpHeaderTable,
    headers: &'a ffi::HttpHeaders,
    trace_source: Option<std::pin::Pin<&mut ffi::RequestMetadata>>,
    edits: &[ffi::HeaderEdit],
    injected: &[ffi::HeaderEdit],
) -> crate::Result<EditedHeaders<'a>> {
    // SAFETY: the wrapper returned borrows `headers`, and their table outlives them.
    let headers =
        unsafe { ffi::edit_headers(table, headers, trace_source.into(), edits, injected) }?;
    Ok(EditedHeaders {
        headers,
        _source: std::marker::PhantomData,
    })
}

/// See `ffi::new_image_filter_response`.
pub struct ImageFilterResponse<'a>(Wrapper<'a, ffi::HttpServiceResponse>);

impl ImageFilterResponse<'_> {
    pub fn as_mut(&mut self) -> std::pin::Pin<&mut ffi::HttpServiceResponse> {
        self.0.as_mut()
    }

    /// Writes the body of the 403, if the response was blocked.
    pub async fn finish(&mut self) -> crate::Result<()> {
        // SAFETY: the response outlives the future, which borrows it.
        Ok(unsafe { ffi::image_filter_finish(self.as_mut()) }.await?)
    }
}

/// See `ffi::new_image_filter_response`.
pub fn image_filter_response(
    inner: std::pin::Pin<&mut ffi::HttpServiceResponse>,
) -> ImageFilterResponse<'_> {
    // SAFETY: the wrapper carries `inner`'s lifetime, so it cannot outlive it.
    ImageFilterResponse(unsafe { Wrapper::new(ffi::new_image_filter_response(inner)) })
}

/// See `ffi::exception_throw`.
impl From<&ffi::Exception> for crate::Error {
    fn from(exception: &ffi::Exception) -> Self {
        match ffi::exception_throw(exception) {
            Err(error) => error.into(),
            Ok(()) => kj::failed!("exception_throw() returned"),
        }
    }
}
