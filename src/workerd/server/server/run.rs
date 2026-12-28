// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `workerd serve`, `workerd test` and `workerd bench`: bind the sockets, build the service
//! graph, listen, and either wait for the drain signal or run the tests or benchmarks.

use std::cell::RefCell;
use std::collections::HashMap;
use std::collections::HashSet;
use std::future::Future;
use std::io::Write;
use std::pin::Pin;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::time::Duration;

use futures::FutureExt;
use futures::Stream;
use futures::StreamExt;
use futures::future::Either;
use futures::future::FusedFuture;
use futures::future::LocalBoxFuture;
use futures::stream::FuturesUnordered;
use kj_rs::KjMaybe;
use tokio::sync::oneshot;
use tokio::sync::watch;
use worker::CxxWorkerInterface;
use worker::Interface;
use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::socket;

use crate::Result;
use crate::actor;
use crate::bench;
use crate::bindings::Designator;
use crate::bindings::len_u32;
use crate::bridge::ffi;
use crate::channels::Channel;
use crate::cluster;
use crate::cluster::ClusterNode;
use crate::cluster::Ready;
use crate::config::ClusterInit;
use crate::config::Deployments;
use crate::config::Factory;
use crate::config::Overrides;
use crate::config::Reporter;
use crate::config::Server;
use crate::config::WorkerConfigs;
use crate::config::capnp_error;
use crate::config::text;
use crate::isolate_cache::IsolateLimits;
use crate::listen;
use crate::listen::BoundSocket;
use crate::listen::HttpSocket;
use crate::listen::ListenContext;
use crate::listen::StreamListener;
use crate::listen::TcpTls;
use crate::listen::stream::Acceptor;
use crate::listen::stream::AcceptorPhase;
use crate::listen::stream::SharedStream;
use crate::log;
use crate::multithread::AlarmHub;
use crate::multithread::AlarmReceivers;
use crate::multithread::HttpSpec;
use crate::multithread::LoopSessions;
use crate::multithread::MultithreadHost;
use crate::multithread::MultithreadRole;
use crate::multithread::MultithreadRuntime;
use crate::multithread::ShutdownMode;
use crate::multithread::SocketSpec;
use crate::multithread::TcpSpec;
use crate::multithread::ThreadConfig;
use crate::multithread::WorkerPool;
use crate::multithread::refuse_obstacles;
use crate::services::network::tls_options;
use crate::services::rewriter::HttpRewriter;
use crate::worker::WorkerService;

/// Where `serve` prints a line for a person.
pub type Announce = Box<dyn Fn(&str)>;

type PreReloadHook = Box<dyn FnOnce()>;

/// Coordinator-side callback run right before `--watch` replaces the process with `exec`.
///
/// Used in `--multithreaded` mode to flush buffered alarm schedules into `metadata.sqlite`
/// synchronously without waiting on worker threads (which may be wedged during development).
#[derive(Clone, Default)]
pub(crate) struct PreReload(Rc<RefCell<Option<PreReloadHook>>>);

impl PreReload {
    pub(crate) fn set(&self, hook: impl FnOnce() + 'static) {
        *self.0.borrow_mut() = Some(Box::new(hook));
    }

    pub(crate) fn run(&self) {
        if let Some(hook) = self.0.borrow_mut().take() {
            hook();
        }
    }
}

/// The command line's choices for a run.
#[derive(Default)]
pub struct RunOptions {
    /// `--directory-path` and `--external-addr`; `--socket-addr` goes in `socket_addresses`.
    pub overrides: Overrides,
    /// `--socket-addr`, by socket name.
    pub socket_addresses: HashMap<String, String>,
    /// `--socket-fd`, by socket name: the listening sockets, as the descriptors duplicated for
    /// the server to own.
    pub socket_fds: HashMap<String, socket2::Socket>,
    /// `--inspector-addr`.
    pub inspector: Option<String>,
    /// `--control-fd`: where the `listen` events go, one JSON object per line.
    pub control: Option<std::fs::File>,
    /// `--debug-port`.
    pub debug_port: Option<String>,
    /// Where `serve` tells a person each socket's URL, unless a tool reads `--control-fd`.
    pub announce: Option<Announce>,
    /// `--cluster-addr` and `--cluster-advertise`.
    pub cluster_address: Option<String>,
    pub cluster_advertise: Option<String>,
    /// The source deployment of each appended service and of each service left absent because its
    /// deployment was skipped.
    pub deployments: Deployments,
    /// Sent the server once `run` has started every listener; dropped unsent if the config is
    /// refused or the start fails. `--control-fd`'s `listen` events, for a server embedded in this
    /// process. A run given it serves until drained, even with nothing to listen on.
    pub started: Option<oneshot::Sender<Weak<Server>>>,
    /// Drain as soon as told to, rather than serving on through `Config.shutdownDelayMs`.
    pub drain_at_once: bool,
    /// When `Some`, enables `--multithreaded` mode: serve stateless connections on a pool of worker
    /// threads with replicated Workers and hash-shard each Durable Object namespace across bounded
    /// shard threads. Populated by `entry::serve`.
    pub multithread_host: Option<MultithreadHost>,
    /// When `true` and `multithread_host` is `None` (because `--multithreaded` auto-sized to 1
    /// loop on a small container), still enforce `--multithreaded` startup and runtime
    /// restrictions so scaling a container up cannot break a previously working `--multithreaded`
    /// deployment, and retain lazy isolate compilation and memory-scaled LRU eviction on the
    /// single serving loop.
    pub lazy_single_thread: bool,
    /// `--python-save-snapshot` or `--python-save-baseline-snapshot`, when set (refused under
    /// `--multithreaded`).
    pub python_save_snapshot_flag: Option<&'static str>,
}

/// The control channel (`--control-fd`), written line by line; a failed write is logged. The
/// events are formatted by hand to keep their fields in a fixed order, `port` last: consumers
/// include shell scripts that cut the port off the end of the line.
/// Without a control channel, the socket URLs go to `RunOptions::announce`.
struct Control(Option<std::fs::File>, Option<Announce>);

impl Control {
    fn write(&mut self, line: &str) {
        if let Some(file) = &mut self.0
            && let Err(e) = file.write_all(line.as_bytes())
        {
            tracing::error!("--control-fd: {e}");
        }
    }

    fn listen(&mut self, socket: &str, port: u16, url: Option<String>) {
        if let (None, Some(announce), Some(url)) = (&self.0, &self.1, url) {
            announce(&format!("Listening on {url}"));
        }
        let socket = serde_json::Value::from(socket);
        self.write(&format!(
            "{{\"event\":\"listen\",\"socket\":{socket},\"port\":{port}}}\n"
        ));
    }

    fn listen_inspector(&mut self, port: u16) {
        self.write(&format!(
            "{{\"event\":\"listen-inspector\",\"port\":{port}}}\n"
        ));
    }

    fn listen_cluster(&mut self, listener: &tokio::net::TcpListener) -> Result<()> {
        let port = listener
            .local_addr()
            .map_err(|e| kj::failed!("{e}"))?
            .port();
        self.write(&format!(
            "{{\"event\":\"listen-cluster\",\"port\":{port}}}\n"
        ));
        Ok(())
    }
}

/// The server's listener futures; each ends when the server has drained, or fails fatally.
type Listeners = FuturesUnordered<LocalBoxFuture<'static, Result<()>>>;

/// Everything set up before either command diverges: the graph, the listeners, the drain
/// signal.
///
/// Field order is drop order: `drain` and `listeners` drop before `multithread` so
/// `supervise_workers` restores the worker exit receiver before `MultithreadRuntime::drop` runs
/// `stop_sync()`, and `server` drops last so the coordinator factory and namespaces stay alive
/// until worker threads have stopped and buffered alarms have been flushed.
struct Running {
    drain: Rc<watch::Sender<bool>>,
    listeners: Listeners,
    multithread: Option<MultithreadRuntime>,
    server: Rc<Server>,
}

/// Binds the sockets, starts the inspector, builds the service graph, and starts the listeners.
fn report_unmatched_socket_overrides(options: &RunOptions, report: &Reporter) {
    for name in options
        .socket_addresses
        .keys()
        .chain(options.socket_fds.keys())
    {
        report.error(format!(
            "Config did not define any socket named \"{name}\" to match the override provided \
             on the command line."
        ));
    }
}

/// Validates `--multithreaded` prerequisites before binding sockets or building services.
/// Returns `true` when the server should refuse to start.
fn check_multithread(
    factory: &Factory,
    config: config::Reader<'_>,
    options: &RunOptions,
    report: &Reporter,
) -> Result<bool> {
    if options.multithread_host.is_none() && !options.lazy_single_thread {
        return Ok(false);
    }
    if options.inspector.is_some() {
        report.error("--multithreaded cannot be used with --inspector-addr.");
        return Ok(true);
    }
    if let Some(flag) = options.python_save_snapshot_flag {
        report.error(format!("--multithreaded cannot be used with {flag}."));
        return Ok(true);
    }
    refuse_obstacles(factory, config, report)?;
    Ok(report.refuses())
}

/// Config errors go to `report`; there is nothing to run (`None`) if it refuses to serve with
/// them. `for_test` exempts the `TEST_TMPDIR` directory override from the unmatched-override
/// check.
async fn start(
    factory: Rc<Factory>,
    mut options: RunOptions,
    report: Reporter,
    for_test: bool,
    pre_reload: Option<PreReload>,
) -> Result<Option<Running>> {
    let message = factory.config()?;
    let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
    if check_multithread(&factory, config, &options, &report)? {
        return Ok(None);
    }

    let (drain, draining) = watch::channel(false);
    let drain = Rc::new(drain);
    let has_control_fd = options.control.is_some();
    let (multithread_role, mut multithread_setup) =
        prepare_multithread(&factory, &mut options, Rc::clone(&drain), pre_reload)?.unzip();
    let mut control = Control(options.control.take(), options.announce.take());
    let bound = listen::bind_sockets(
        config,
        &mut options.socket_addresses,
        &mut options.socket_fds,
        factory.loopback(),
        &report,
        multithread_setup.as_mut().map(|setup| &mut setup.acceptor),
    )
    .await?;
    report_unmatched_socket_overrides(&options, &report);

    // The inspector starts before any isolate exists, so that every isolate registers with it.
    if let Some(address) = &options.inspector {
        // Outside a test, this is `workerd serve`, which drains on SIGTERM (`run`).
        let stop_on_drain_signal = !for_test;
        let port = ffi::factory_start_inspector(factory.raw(), address, stop_on_drain_signal)?;
        control.listen_inspector(port);
    }

    let cluster_port = bind_cluster(config, &options).await?;
    let cluster_init = cluster_port
        .as_ref()
        .map(|(_, address)| ClusterInit::Coordinator {
            address: address.clone(),
        });
    let worker_configs = if multithread_role.is_some() {
        WorkerConfigs::Coordinator(bound.inbound)
    } else {
        single_thread_worker_configs(&factory, &options, has_control_fd, bound.inbound)
    };
    let server = Box::pin(Server::start(
        Rc::clone(&factory),
        &options.overrides,
        report,
        worker_configs,
        cluster_init,
        multithread_role,
        &HashSet::new(),
    ))
    .await?;
    report_unmatched_overrides(&server, &options.overrides, config, for_test)?;

    let context = Rc::new(ListenContext {
        factory: Rc::clone(&factory),
        draining,
    });
    // Binding order is reverse drop order: on an early `?`, `listeners` drops before `multithread`
    // (closing accept sockets and listener futures before `stop_sync()`), and `server` drops last.
    let Some(StartedListeners {
        multithread,
        mut listeners,
        listening,
    }) = start_socket_listeners(
        &factory,
        &context,
        config,
        bound.sockets,
        &server,
        multithread_setup,
    )
    .await?
    else {
        return Ok(None);
    };
    // The cluster's event goes before the sockets', so a consumer that stops reading at a
    // socket's has it.
    if let (Some(node), Some((listener, _))) = (server.cluster(), cluster_port) {
        start_cluster(&factory, node, listener, &mut control)?;
    }
    for socket in listening {
        control.listen(&socket.name, socket.port, socket.url);
    }
    listeners.extend(crate::cron::start(&context, &server, config, for_test)?);

    if let Some(address) = &options.debug_port {
        let listener = listen::listen(address, 0, factory.loopback()).await?;
        control.listen("debug-port", listener.port()?, None);
        listeners.push(Box::pin(listen::listen_debug_port(
            Rc::clone(&context),
            listener,
        )));
    }
    if let Some(started) = options.started.take() {
        // The host reaches an embedded server through its own channels too, so the server serves
        // until the drain even if no socket, trigger or port keeps a listener running.
        let mut draining = context.draining.clone();
        listeners.push(Box::pin(async move {
            // The sender is the run's, which outlives its listeners.
            let _ = draining.wait_for(|draining| *draining).await;
            Ok(())
        }));
        // The receiver may be gone; nothing else depends on the signal.
        let _ = started.send(Rc::downgrade(&server));
    }

    Ok(Some(Running {
        drain,
        listeners,
        multithread,
        server,
    }))
}

/// Bind before building services so the joining node can publish its address in the lease.
async fn bind_cluster(
    config: config::Reader<'_>,
    options: &RunOptions,
) -> Result<Option<(tokio::net::TcpListener, String)>> {
    if !config.has_cluster() {
        return Ok(None);
    }
    let conf = config.get_cluster().map_err(capnp_error)?;
    let address = options.cluster_address.as_deref();
    let advertise = options.cluster_advertise.as_deref();
    cluster::bind(conf, address, advertise).await.map(Some)
}

/// Runs this instance's part in the cluster: schedules publication of its configured namespaces
/// on the lease thread, then starts the peer port, peer listing, compaction, and System DO alarm
/// loop. They run for the life of the process, as does the lease, which the lease thread keeps from
/// `join` on; a lease the instance cannot keep ends it (`ClusterNode::new`).
fn start_cluster(
    factory: &Rc<Factory>,
    node: &Rc<ClusterNode>,
    listener: tokio::net::TcpListener,
    control: &mut Control,
) -> Result<()> {
    node.publish_namespaces();
    control.listen_cluster(&listener)?;
    factory.spawn_detached(cluster::serve(listener, Rc::clone(node)));
    let cluster = Rc::clone(&node.cluster);
    factory.spawn_detached(async move { cluster.list_loop().await });
    let cluster = Rc::clone(&node.cluster);
    factory.spawn_detached(async move { cluster.tier_loop().await });
    let node = Rc::clone(node);
    factory.spawn_detached(async move { node.alarms_loop().await });
    Ok(())
}

/// A socket that listens, as its `listen` event reports it.
struct ListeningSocket {
    name: String,
    port: u16,
    url: Option<String>,
}

struct PreparedSocket {
    designator: Designator,
    channel: Rc<dyn Channel>,
    listening: ListeningSocket,
}

fn prepare_socket(
    sock: socket::Reader<'_>,
    bound: &BoundSocket,
    address: &str,
    server: &Server,
) -> Result<PreparedSocket> {
    let name = text(sock.get_name())?;
    let mut errors = Vec::new();
    let designator = Designator::from_reader(
        sock.get_service().map_err(capnp_error)?,
        format!("Socket \"{name}\""),
        &mut errors,
    )
    .map_err(capnp_error)?;
    for error in errors {
        server.report().error(error);
    }
    let channel = server.lookup(&designator);
    let port = listen::bound_port(bound)?;
    let url = listen::url(sock, address, port);
    Ok(PreparedSocket {
        listening: ListeningSocket { name, port, url },
        designator,
        channel,
    })
}

enum BuiltSocket {
    Udp(LocalBoxFuture<'static, Result<()>>),
    Http {
        listener: StreamListener,
        socket: Rc<HttpSocket>,
    },
    Tcp {
        listener: StreamListener,
        spec: TcpSpec,
        channel: Rc<dyn Channel>,
    },
    SharedHttp(SharedStream, HttpSpec),
    SharedTcp(SharedStream, TcpSpec),
}

struct CollectedSockets {
    listening: Vec<ListeningSocket>,
    built: Vec<BuiltSocket>,
}

/// Validates and prepares every bound socket of the config before starting listeners. A socket
/// whose service does not resolve is reported as a config error.
fn collect_sockets(
    context: &Rc<ListenContext>,
    config: config::Reader<'_>,
    bound: Vec<Option<(BoundSocket, String)>>,
    server: &Server,
) -> Result<CollectedSockets> {
    let mut listening = Vec::new();
    let mut built = Vec::new();
    let sockets = config.get_sockets().map_err(capnp_error)?;
    for (config_index, (sock, bound)) in (0u32..).zip(sockets.iter().zip(bound)) {
        // A socket that failed to bind already reported its error.
        let Some((bound, address)) = bound else {
            continue;
        };
        let prepared = prepare_socket(sock, &bound, &address, server)?;
        listening.push(prepared.listening);
        if let Some(socket) = build_socket(
            context,
            sock,
            config_index,
            bound,
            &address,
            (prepared.designator, prepared.channel),
            server,
        )? {
            built.push(socket);
        }
    }
    Ok(CollectedSockets { listening, built })
}

struct MultithreadSetup {
    acceptor: Acceptor,
    acceptor_phase: watch::Sender<AcceptorPhase>,
    draining: Rc<watch::Sender<bool>>,
    test_compiler: bool,
    isolate_limits: IsolateLimits,
    host: MultithreadHost,
    pool: Arc<WorkerPool>,
    alarm_hub: Arc<AlarmHub>,
    alarm_rx: AlarmReceivers,
    coordinator_sessions: Rc<LoopSessions>,
    overrides: Overrides,
    pre_reload: Option<PreReload>,
}

/// Parses a positive integer test override from `name` when `--control-fd` is active.
fn control_fd_positive_env<T>(has_control_fd: bool, name: &str) -> Option<T>
where
    T: std::str::FromStr + Default + PartialOrd,
{
    has_control_fd
        .then(|| {
            std::env::var(name)
                .ok()
                .and_then(|value| value.parse::<T>().ok())
                .filter(|value| *value > T::default())
        })
        .flatten()
}

fn single_thread_worker_configs(
    factory: &Factory,
    options: &RunOptions,
    has_control_fd: bool,
    inbound: HashMap<String, Vec<ffi::InboundListener>>,
) -> WorkerConfigs<'static> {
    if options.lazy_single_thread {
        debug_assert!(
            options.inspector.is_none(),
            "check_multithread rejects --inspector-addr when lazy_single_thread is set"
        );
        factory.set_isolate_limits(isolate_limits_with_test_overrides(
            has_control_fd,
            IsolateLimits::for_single_thread(),
        ));
        WorkerConfigs::Coordinator(inbound)
    } else {
        WorkerConfigs::Eager(inbound)
    }
}

fn isolate_limits_with_test_overrides(
    has_control_fd: bool,
    mut limits: IsolateLimits,
) -> IsolateLimits {
    if let Some(cap) = control_fd_positive_env(has_control_fd, "WORKERD_TEST_MAX_ISOLATES_PER_LOOP")
    {
        limits.max_isolates = Some(cap);
    }
    if let Some(interval_ms) =
        control_fd_positive_env(has_control_fd, "WORKERD_TEST_SWEEP_INTERVAL_MS")
    {
        limits.sweep_interval = Duration::from_millis(interval_ms);
    }
    limits
}

fn prepare_multithread(
    factory: &Factory,
    options: &mut RunOptions,
    draining: Rc<watch::Sender<bool>>,
    pre_reload: Option<PreReload>,
) -> Result<Option<(MultithreadRole, MultithreadSetup)>> {
    let Some(host) = options.multithread_host.take() else {
        return Ok(None);
    };
    debug_assert!(
        host.worker_count >= 2,
        "multithread host requires at least 2 worker threads"
    );
    let pool = WorkerPool::new(host.worker_count);
    let (acceptor_phase, phase) = watch::channel(AcceptorPhase::Starting);
    let acceptor = Acceptor::start(phase, pool.worker_count())?;
    let (alarm_hub, alarm_rx) = AlarmHub::new();
    let coordinator_sessions = Rc::new(LoopSessions::new());
    let role = MultithreadRole::Coordinator {
        pool: Arc::clone(&pool),
        sessions: Rc::clone(&coordinator_sessions),
    };
    let has_control_fd = options.control.is_some();
    let isolate_limits = isolate_limits_with_test_overrides(
        has_control_fd,
        IsolateLimits::for_multithread(host.worker_count),
    );
    factory.set_isolate_limits(isolate_limits);
    let setup = MultithreadSetup {
        acceptor,
        acceptor_phase,
        draining,
        test_compiler: has_control_fd
            && std::env::var("WORKERD_TEST_LAZY_COMPILE").as_deref() == Ok("1"),
        isolate_limits,
        host,
        pool,
        alarm_hub,
        alarm_rx,
        coordinator_sessions,
        overrides: options.overrides.clone(),
        pre_reload,
    };
    Ok(Some((role, setup)))
}

struct StartedListeners {
    listening: Vec<ListeningSocket>,
    listeners: Listeners,
    multithread: Option<MultithreadRuntime>,
}

/// Starts the coordinator's listeners and collects the sockets served on the worker pool.
fn start_local_listeners(
    context: &Rc<ListenContext>,
    built: Vec<BuiltSocket>,
    listeners: &Listeners,
) -> Vec<(SocketSpec, SharedStream)> {
    let mut shared = Vec::new();
    for socket in built {
        match socket {
            BuiltSocket::Udp(listener) => listeners.push(listener),
            BuiltSocket::Http { listener, socket } => {
                listeners.push(Box::pin(listen::listen_http(
                    Rc::clone(context),
                    listener,
                    socket,
                )));
            }
            BuiltSocket::Tcp {
                listener,
                spec,
                channel,
            } => {
                listeners.push(Box::pin(listen::listen_tcp(
                    Rc::clone(context),
                    listener,
                    channel,
                    spec.tls,
                    spec.authority,
                )));
            }
            BuiltSocket::SharedHttp(stream, spec) => shared.push((SocketSpec::Http(spec), stream)),
            BuiltSocket::SharedTcp(stream, spec) => shared.push((SocketSpec::Tcp(spec), stream)),
        }
    }
    shared
}

async fn start_socket_listeners(
    factory: &Rc<Factory>,
    context: &Rc<ListenContext>,
    config: config::Reader<'_>,
    bound: Vec<Option<(BoundSocket, String)>>,
    server: &Rc<Server>,
    multithread_setup: Option<MultithreadSetup>,
) -> Result<Option<StartedListeners>> {
    let CollectedSockets { listening, built } = collect_sockets(context, config, bound, server)?;
    // Every config error is reported by now; a config that is refused gets no `listen` event and
    // spawns no worker threads.
    if server.report().refuses() {
        return Ok(None);
    }
    let listeners = Listeners::new();
    let shared = start_local_listeners(context, built, &listeners);
    let Some(setup) = multithread_setup else {
        return Ok(Some(StartedListeners {
            listening,
            listeners,
            multithread: None,
        }));
    };

    let mut worker_shares: Vec<_> = (0..setup.pool.worker_count())
        .map(|_| Vec::with_capacity(shared.len()))
        .collect();
    let mut specs = Vec::with_capacity(shared.len());
    let mut fatals = Vec::with_capacity(shared.len());
    for (index, (spec, stream)) in shared.into_iter().enumerate() {
        specs.push(spec);
        fatals.push(stream.fatal);
        for (worker, share) in worker_shares.iter_mut().zip(stream.shares) {
            worker.push((index, share));
        }
    }
    let alarm_drain = setup.alarm_rx.drain_handle();
    let (stop_serving, stop_serving_rx) = watch::channel(false);
    if let Some(pre_reload) = setup.pre_reload {
        let drain_server = Rc::downgrade(server);
        let drain_handle = alarm_drain.clone();
        let drain_stop = stop_serving.clone();
        pre_reload.set(move || {
            let _ = drain_stop.send_replace(true);
            drain_handle.drain(&drain_server);
        });
    }
    let pump_task = factory.spawn(crate::multithread::pump_alarms(
        Rc::downgrade(server),
        setup.alarm_rx,
        stop_serving_rx,
    ));
    let thread_config = Arc::new(ThreadConfig {
        test_compiler: setup.test_compiler,
        isolate_limits: setup.isolate_limits,
        host: setup.host,
        overrides: setup.overrides,
        deployments: server.report().deployments().clone(),
        broken_services: server.report().broken_services(),
        workers: server
            .workers()
            .map(|(name, worker)| (name.to_owned(), worker.metadata()))
            .collect(),
        sockets: specs,
        draining: context.draining.clone(),
        pool: Arc::clone(&setup.pool),
        alarm_hub: setup.alarm_hub,
        cluster: server.cluster().map(|node| node.shared()),
    });
    // Own the threads and acceptor before waiting for readiness so cancelling startup joins them.
    let runtime = MultithreadRuntime::new(
        setup.pool,
        setup.coordinator_sessions,
        setup.acceptor,
        setup.acceptor_phase,
        setup.draining,
        Rc::downgrade(factory),
        Rc::downgrade(server),
        alarm_drain,
        stop_serving,
        pump_task,
    );
    runtime.pool.start(&thread_config, worker_shares).await?;
    listeners.push(Box::pin(
        Arc::clone(&runtime.pool).supervise_workers(context.draining.clone()),
    ));
    if !fatals.is_empty() {
        listeners.push(Box::pin(crate::multithread::supervise_acceptor(
            fatals,
            context.draining.clone(),
        )));
    }
    Ok(Some(StartedListeners {
        listening,
        listeners,
        multithread: Some(runtime),
    }))
}

fn tcp_tls_from_config(tcp: socket::tcp::Reader<'_>, name: &str) -> Result<Option<TcpTls>> {
    if !tcp.has_tls_options() {
        return Ok(None);
    }
    let config =
        kj_hyper::tls::server_config(&tls_options(tcp.get_tls_options().map_err(capnp_error)?)?)?;
    Ok(Some(match tcp.get_tls_mode() {
        Ok(socket::TcpTlsMode::Implicit) => TcpTls::Implicit(config),
        Ok(socket::TcpTlsMode::StartTls) => TcpTls::StartTls(config),
        Err(capnp::NotInSchema(_)) => {
            return Err(kj::failed!(
                "Encountered unknown tlsMode in \"{name}\". Was the config \
                 compiled with a newer version of the schema?"
            ));
        }
    }))
}

/// Builds a local listener or the settings each worker needs to serve a shared socket.
fn build_socket(
    context: &Rc<ListenContext>,
    sock: socket::Reader<'_>,
    config_index: u32,
    bound: BoundSocket,
    address: &str,
    (designator, channel): (Designator, Rc<dyn Channel>),
    server: &Server,
) -> Result<Option<BuiltSocket>> {
    let name = text(sock.get_name())?;
    let wrong_kind = || kj::failed!("socket \"{name}\" was bound as the wrong kind");
    let (options, physical_protocol, tls) = match sock.which() {
        Ok(socket::Which::Http(options)) => (options.map_err(capnp_error)?, "http", None),
        Ok(socket::Which::Https(https)) => {
            let options = tls_options(https.get_tls_options().map_err(capnp_error)?)?;
            let tls = kj_hyper::tls::server_config(&options)?;
            (
                https.get_options().map_err(capnp_error)?,
                "https",
                Some(tls),
            )
        }
        Ok(socket::Which::Tcp(tcp)) => {
            let tls = tcp_tls_from_config(tcp, &name)?;
            // Use the bound port for the connect() authority even when configured with port 0.
            let authority = format!(
                "{}:{}",
                listen::host_of_address(address),
                listen::bound_port(&bound)?
            );
            let spec = TcpSpec {
                designator,
                tls,
                authority,
            };
            return Ok(Some(match bound {
                BoundSocket::Stream(listener) => BuiltSocket::Tcp {
                    listener,
                    spec,
                    channel,
                },
                BoundSocket::Shared(stream) => BuiltSocket::SharedTcp(stream, spec),
                BoundSocket::Datagram(_) => return Err(wrong_kind()),
            }));
        }
        Ok(socket::Which::Udp(udp)) => {
            // Use the bound port for the connect() localAddress even when configured with port 0.
            let local_address = format!(
                "{}:{}",
                listen::host_of_address(address),
                listen::bound_port(&bound)?
            );
            let BoundSocket::Datagram(socket) = bound else {
                return Err(wrong_kind());
            };
            let listener = listen::udp::listen_udp(
                Rc::clone(context),
                socket,
                channel,
                local_address,
                Duration::from_millis(udp.get_idle_timeout_ms().into()),
                udp.get_max_pending_bytes() as usize,
            );
            return Ok(Some(BuiltSocket::Udp(Box::pin(listener))));
        }
        Err(capnp::NotInSchema(_)) => {
            server.report().error(format!(
                "Encountered unknown socket type in \"{name}\". Was the config compiled with a \
                 newer version of the schema?"
            ));
            return Ok(None);
        }
    };
    let rewriter = HttpRewriter::new(options)?;
    Ok(Some(match bound {
        BoundSocket::Stream(listener) => BuiltSocket::Http {
            listener,
            socket: Rc::new(HttpSocket {
                channel,
                rewriter: Rc::new(rewriter),
                physical_protocol,
                tls,
            }),
        },
        BoundSocket::Shared(stream) => BuiltSocket::SharedHttp(
            stream,
            HttpSpec {
                designator,
                config_index,
                physical_protocol,
                tls,
            },
        ),
        BoundSocket::Datagram(_) => return Err(wrong_kind()),
    }))
}

/// Reports the `--external-addr` and `--directory-path` overrides that name no service of their
/// kind.
fn report_unmatched_overrides(
    server: &Server,
    overrides: &Overrides,
    config: config::Reader<'_>,
    for_test: bool,
) -> Result<()> {
    let mut externals: Vec<&str> = overrides.externals.keys().map(String::as_str).collect();
    let mut directories: Vec<&str> = overrides.directories.keys().map(String::as_str).collect();
    for conf in config.get_services().map_err(capnp_error)? {
        let name = text(conf.get_name())?;
        // The overrides are for the node's own services, so whether one matches does not depend
        // on the bucket's deployments.
        if server.report().from_deployment(&name) {
            continue;
        }
        match conf.which() {
            Ok(service::Which::External(_)) => externals.retain(|n| *n != name),
            Ok(service::Which::Disk(_) | service::Which::Cache(_)) => {
                directories.retain(|n| *n != name);
            }
            _ => {}
        }
    }
    for name in externals {
        server.report().error(format!(
            "Config did not define any external service named \"{name}\" to match the override \
             provided on the command line."
        ));
    }
    for name in directories {
        // Due to a historical bug, `workerd test` didn't check for the existence of unmatched
        // overrides, and our own tests became dependent on the ability to override TEST_TMPDIR
        // even if it was not used in the config.
        if for_test && name == "TEST_TMPDIR" {
            continue;
        }
        server.report().error(format!(
            "Config did not define any disk service named \"{name}\" to match the override \
             provided on the command line."
        ));
    }
    Ok(())
}

/// Drives the listeners until they all end (the server drained) or one fails.
async fn serve_listeners(listeners: &mut Listeners) -> Result<()> {
    while let Some(result) = listeners.next().await {
        result?;
    }
    Ok(())
}

/// `workerd serve`: serves until told to drain, then stops accepting connections, lets the open
/// ones finish, and stops the actors' containers. A listener failing is fatal and is the error
/// returned.
///
/// Each item of `drain`, which never ends, is a drain signal. After the first, the server serves
/// on for the config's `shutdownDelayMs`, or until the next signal, then drains (`drain_due`).
///
/// In a cluster, the instance first hands its Durable Objects off while it keeps serving, then
/// leaves the cluster, and accepts requests for a grace period at least; the cluster's
/// `stopTimeoutMs` bounds this from the end of the shutdown delay, apart from brief bounded
/// deregister and peer-session flush windows that may extend past it on a late drain.
pub async fn run(
    factory: Rc<Factory>,
    options: RunOptions,
    report: Reporter,
    drain: impl Stream<Item = ()>,
) -> Result<()> {
    run_with_pre_reload(factory, options, report, drain, None).await
}

pub(crate) async fn run_with_pre_reload(
    factory: Rc<Factory>,
    options: RunOptions,
    report: Reporter,
    drain: impl Stream<Item = ()>,
    pre_reload: Option<PreReload>,
) -> Result<()> {
    let delay = if options.drain_at_once {
        Duration::ZERO
    } else {
        shutdown_delay(&factory)?
    };
    // Binding order is reverse drop order: on cancellation or an early `?`, `draining` and
    // `listeners` drop before `multithread` (so `supervise_workers` restores `pool.exits` before
    // `MultithreadRuntime::drop` runs `stop_sync()`), and `server` drops last.
    let Some(Running {
        server,
        multithread,
        mut listeners,
        drain: draining,
    }) = start(factory, options, report, false, pre_reload).await?
    else {
        return Ok(());
    };

    // A SIGTERM that arrived while the server started reaches `drain` only once the runtime has
    // polled its drivers, which a start that never had to wait may not have let it do. tokio wakes
    // a task that yields only after it has polled them, so the check below sees such a signal.
    tokio::task::yield_now().await;
    let mut drain = std::pin::pin!(drain);
    let pending = drain.next().now_or_never().is_some();
    if !pending && let Some(mt) = multithread.as_ref() {
        mt.begin_serving();
    }
    // From here on the lease thread watches the event loop. The cluster port answers ready
    // until the instance is told to drain or this returns.
    let ready = server.cluster().map(ClusterNode::ready);
    let drain = std::pin::pin!(drain_due(server.factory(), delay, pending, ready, drain));
    let mut stop = None;
    // Draining stops the accept loops; the listeners then end once their connections have.
    let serve_result = {
        let mut serving = std::pin::pin!(serve_listeners(&mut listeners).fuse());
        match futures::future::select(serving.as_mut(), drain).await {
            Either::Left((result, _)) => result,
            Either::Right(((), _)) => {
                async {
                    // DevTools sessions go first: a request paused in the debugger would not finish,
                    // and a session's isolate must not outlive the server.
                    ffi::factory_stop_inspector(server.factory().raw()).await?;
                    if let Some(node) = server.cluster() {
                        stop = Some(
                            drain_cluster(&server, node, multithread.as_ref(), serving.as_mut())
                                .await?,
                        );
                    }
                    if let Some(mt) = multithread.as_ref() {
                        mt.begin_draining();
                    } else {
                        draining.send_replace(true);
                    }
                    if let Some((node, deadlines)) = &stop {
                        finish_cluster_connections(
                            node,
                            *deadlines,
                            multithread.as_ref(),
                            serving.as_mut(),
                        )
                        .await
                    } else {
                        serving.await
                    }
                }
                .await
            }
        }
    };
    // Drop any remaining listener futures (such as a timed-out or cancelled `supervise_workers`)
    // before shutting down the worker pool so `RestoreExits` restores the worker exit receiver for
    // `MultithreadRuntime::shutdown`.
    drop(listeners);

    let deadlines = stop
        .as_ref()
        .map(|(_, deadlines)| *deadlines)
        .or_else(|| server.cluster().and_then(|node| node.shared().deadlines()));
    let stop_deadline = deadlines.map(|deadlines| deadlines.stop);
    let stopped = if let Some(multithread) = multithread {
        multithread.begin_draining();
        multithread.noting(&serve_result);
        let mode = if serve_result.is_ok() {
            deadlines.map_or(ShutdownMode::Graceful, |deadlines| {
                ShutdownMode::GracefulUntil(deadlines.connections)
            })
        } else {
            ShutdownMode::Abort
        };
        multithread
            .shutdown(server.factory(), mode, stop_deadline)
            .await
    } else {
        ffi::factory_stop_compiler(server.factory().raw());
        Ok(())
    };
    serve_result.and(stopped)?;
    stop_containers(&server, stop_deadline).await;
    Ok(())
}

/// Best-effort minimum window for `deregister` once all Durable Objects are stopped and
/// `deadlines.leave` has passed. Granted from `now` even if stopping ran past `deadlines.stop`,
/// so deregistration never times out immediately with zero time to expire the node's record.
const DEREGISTER_MIN_WAIT: Duration = Duration::from_millis(500);

/// Best-effort flush window for `ClusterNode::stop_peer_sessions` after `deadlines.connections`
/// expires. Granted from `now` even if a late drain already overran `deadlines.stop`, so peer
/// requests woken as handoffs ended get a turn to answer `moved` and close their sessions cleanly
/// instead of failing as `Peer disconnected.`. Matches `PEER_CLOSE_TIMEOUT` (1 s) in
/// `factory/worker-factory-rpc.c++`, which bounds how long a closing peer session waits for the
/// peer to read `Abort` and close its side.
const PEER_SESSION_FLUSH: Duration = Duration::from_secs(1);

/// Best-effort deadline for `Cluster::deregister` once all Durable Objects are stopped and
/// `deadlines.leave` has passed: `deadlines.connections`, or `DEREGISTER_MIN_WAIT` from `now` if
/// later, so a late drain past `deadlines.stop` still gets a bounded window to deregister.
fn deregister_deadline(
    now: tokio::time::Instant,
    deadlines: cluster::Deadlines,
) -> tokio::time::Instant {
    deadlines.connections.max(now + DEREGISTER_MIN_WAIT)
}

/// Waits until `deadlines.leave` has passed, returning `false` if `deadlines.leave` is after
/// `deadlines.connections` (and not yet reached) so a node with active cache read leases does not
/// wait past `connections` or deregister early.
async fn wait_until_leave_due(deadlines: cluster::Deadlines) -> bool {
    if tokio::time::Instant::now() >= deadlines.leave {
        return true;
    }
    if deadlines.leave > deadlines.connections {
        return false;
    }
    tokio::time::sleep_until(deadlines.leave).await;
    true
}

/// Hands off clustered Durable Objects while the server keeps serving, deregisters from the
/// cluster, and serves through the grace period.
async fn drain_cluster<F>(
    server: &Server,
    node: &Rc<ClusterNode>,
    multithread: Option<&MultithreadRuntime>,
    mut serving: std::pin::Pin<&mut F>,
) -> Result<(Rc<ClusterNode>, cluster::Deadlines)>
where
    F: std::future::Future<Output = Result<()>> + futures::future::FusedFuture,
{
    // A draining instance claims nothing more and hands its clustered objects off,
    // `preventEviction` or not, while it serves on: a request for one waits for it and
    // then goes where it runs next. Then it leaves the cluster, so peers take over what
    // it did not hand off, accepts requests until the grace period ends, as load
    // balancers may still send some, and lets its connections finish, its peers' sessions
    // last (`ClusterNode::stop_peer_sessions`).
    let deadlines = node.start_draining();
    let handoff = std::pin::pin!(async {
        let stopped = if let Some(multithread) = multithread {
            multithread
                .pool
                .hand_off_all(deadlines, node.handoff_slots())
                .await
        } else {
            let workers = server
                .services()
                .filter_map(|(_, service)| service.as_worker());
            let namespaces: Vec<_> = workers
                .flat_map(|worker| worker.namespaces())
                .map(|(_, ns)| ns)
                .filter(|ns| ns.cluster().is_some())
                .collect();
            actor::hand_off_all(&namespaces, deadlines, node.handoff_slots()).await
        };
        // Hand off the System DO alarm index after user Durable Objects have
        // drained so any final alarm writes from draining user DOs still commit
        // locally, and surviving nodes can claim the System DO immediately on
        // release without waiting for our cluster lease to expire.
        let sys_stopped = node.hand_off_system_alarms(deadlines).await;
        stopped && sys_stopped
    });
    let stopped = match futures::future::select(serving.as_mut(), handoff).await {
        Either::Left((result, handoff)) => {
            result?;
            handoff.await
        }
        Either::Right((stopped, _)) => stopped,
    };
    // Released before the lease goes, so nothing is served after it, and gone no
    // sooner than `leave`, so no cache copy outlives it either. Until the
    // deregistration lands (milliseconds after that, or the lease's 20 s if it fails),
    // a peer that reads this node's record still finds it live and routes here again.
    // With objects still running, which stopping very many can leave, it stays a
    // member: peers take over every object it did not hand off once its lease
    // expires, after this process exited.
    if stopped {
        if wait_until_leave_due(deadlines).await {
            // All Durable Objects are already stopped: even if stopping them ran past
            // `connections` or `stop`, give deregistration a bounded best-effort window to expire
            // the node's record so peers take over its unreleased objects at once rather than
            // waiting out the lease.
            let leave_by = deregister_deadline(tokio::time::Instant::now(), deadlines);
            match tokio::time::timeout_at(leave_by, node.cluster.deregister()).await {
                Ok(Ok(())) => {}
                Ok(Err(e)) => tracing::warn!("leaving the cluster: {e}"),
                Err(_) => tracing::warn!("leaving the cluster timed out"),
            }
        } else {
            tracing::warn!(
                "skipping cluster deregistration: the connections deadline came before the \
                 leave deadline"
            );
        }
    } else {
        tracing::warn!(
            "Durable Objects still run at the release deadline: staying a cluster \
             member, so that peers take over its objects once this node's lease \
             expires"
        );
    }
    let grace = std::pin::pin!(tokio::time::sleep_until(deadlines.grace));
    if let Either::Left((result, _)) = futures::future::select(serving.as_mut(), grace).await {
        result?;
    }
    Ok((Rc::clone(node), deadlines))
}

async fn finish_cluster_connections<F>(
    node: &ClusterNode,
    deadlines: cluster::Deadlines,
    multithread: Option<&MultithreadRuntime>,
    mut serving: std::pin::Pin<&mut F>,
) -> Result<()>
where
    F: std::future::Future<Output = Result<()>> + futures::future::FusedFuture,
{
    let wait_connections = async {
        if !serving.is_terminated() {
            serving.as_mut().await?;
        }
        if let Some(multithread) = multithread {
            futures::join!(
                multithread.drain_connections(ShutdownMode::GracefulUntil(deadlines.connections)),
                node.stop_peer_sessions(),
            );
        } else {
            node.stop_peer_sessions().await;
        }
        Ok::<_, crate::Error>(())
    };
    finish_cluster_connections_with(deadlines, wait_connections, || node.stop_peer_sessions()).await
}

async fn finish_cluster_connections_with<C, F, Fut>(
    deadlines: cluster::Deadlines,
    wait_connections: C,
    flush_peer_sessions: F,
) -> Result<()>
where
    C: std::future::Future<Output = Result<()>>,
    F: FnOnce() -> Fut,
    Fut: std::future::Future<Output = ()>,
{
    let finished = tokio::time::timeout_at(deadlines.connections, wait_connections);
    if let Ok(result) = finished.await {
        result?;
    } else {
        tracing::warn!(
            "stopping with requests in flight at the connections deadline: they end \
             as the process exits"
        );
        // Peer requests woken as handoffs ended have not run on their objects and only need a
        // turn to answer `moved` and close their sessions cleanly; otherwise exiting drops the
        // peer sockets and peers treat the disconnect as after delivery.
        let flush = tokio::time::timeout(PEER_SESSION_FLUSH, flush_peer_sessions());
        if flush.await.is_err() {
            tracing::warn!(
                "stopping with peer sessions still open after the flush deadline: they end \
                 as the process exits"
            );
        }
    }
    Ok(())
}

/// Once all incoming requests have drained, stops container-enabled actors so they cannot race
/// their terminal Docker cleanup, then waits for it, until `until` at most, while their
/// namespaces remain available.
pub(crate) async fn stop_containers(server: &Server, until: Option<tokio::time::Instant>) {
    let workers = server
        .services()
        .filter_map(|(_, service)| service.as_worker());
    for (_, namespace) in workers.flat_map(|worker| worker.namespaces()) {
        namespace.begin_container_cleanup(until).await;
    }
    let cleanup = server.factory().containers().shutdown();
    match until {
        None => cleanup.await,
        Some(until) => {
            if tokio::time::timeout_at(until, cleanup).await.is_err() {
                tracing::warn!("leaving containers behind at the stop deadline");
            }
        }
    }
}

/// The config's `shutdownDelayMs`.
fn shutdown_delay(factory: &Factory) -> Result<Duration> {
    let message = factory.config()?;
    let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
    Ok(Duration::from_millis(config.get_shutdown_delay_ms().into()))
}

/// Resolves when `run` is to drain. That is at once if a signal was `pending` as the server
/// started: it was never ready, so nothing sends it traffic to serve through the delay. Otherwise
/// it is `delay` (`Config.shutdownDelayMs`) after the next item of `drain`, or on the item after
/// it, whichever comes first. Load balancers go on sending connections for a while, which are
/// served as before meanwhile, and a cluster node keeps its Durable Objects and its place in the
/// cluster. Its readiness probe fails from the signal on (`ready` is dropped), so that what routes
/// by it sends no more.
async fn drain_due(
    factory: &Factory,
    delay: Duration,
    pending: bool,
    ready: Option<Ready>,
    mut drain: Pin<&mut impl Stream<Item = ()>>,
) {
    if pending {
        return;
    }
    drain.next().await;
    drop(ready);
    if delay.is_zero() {
        return;
    }
    let seconds = delay.as_secs_f64();
    tracing::warn!(
        "drain signal received: serving for {seconds:.1} s more (shutdownDelayMs), then \
         draining; a second signal drains at once"
    );
    let delay = std::pin::pin!(factory.sleep(delay));
    futures::future::select(delay, drain.next()).await;
}

/// An entrypoint `workerd test` or `workerd bench` runs a handler of.
struct Target {
    channel: Rc<dyn Channel>,
    /// "service" or "service:entrypoint".
    name: String,
    /// The entrypoint's service and its name.
    service: (String, Rc<WorkerService>),
}
type Targets = Vec<Target>;

/// Starts the server for `workerd test` or `workerd bench`, and selects the entrypoints that
/// match the patterns (globs as the `glob` crate reads them, matched against the whole name) and
/// export `handler`. `None` for a config `report` refuses, whose handlers do not run.
async fn start_local(
    factory: Rc<Factory>,
    options: RunOptions,
    report: Reporter,
    (service_pattern, entrypoint_pattern): (&str, &str),
    handler: &str,
) -> Result<Option<(Running, Targets)>> {
    let glob = |pattern: &str| {
        glob::Pattern::new(pattern).map_err(|e| kj::failed!("{handler} filter \"{pattern}\": {e}"))
    };
    let (services, entrypoints) = (glob(service_pattern)?, glob(entrypoint_pattern)?);
    let Some(running) = Box::pin(start(factory, options, report, true, None)).await? else {
        return Ok(None);
    };

    let mut targets = Vec::new();
    for (name, service) in running.server.services() {
        if !services.matches(name) {
            continue;
        }
        let Some(worker) = service.as_worker() else {
            continue;
        };
        let target = |channel: Rc<dyn Channel>, target_name: String| Target {
            channel,
            name: target_name,
            service: (name.to_owned(), Rc::clone(worker)),
        };
        if worker.has_handler(None, handler) && entrypoints.matches("default") {
            targets.push(target(service.channel(), name.to_owned()));
        }
        for entrypoint in worker.entrypoint_names() {
            if entrypoints.matches(entrypoint)
                && worker.has_handler(Some(entrypoint), handler)
                && let Some(channel) = worker.entrypoint(Some(entrypoint), None, false)
            {
                targets.push(target(channel, format!("{name}:{entrypoint}")));
            }
        }
    }
    Ok(Some((running, targets)))
}

impl Running {
    /// Runs `handlers` while the listeners serve; a listener failing meanwhile is fatal, as in
    /// `run()`.
    ///
    /// `handlers` runs as a task of the KJ loop: each handler starts in the turn after the one
    /// before it returned, ahead of the events that one left queued (its tail workers'
    /// deliveries), where this future, on tokio, would resume only once tokio next runs: once
    /// the loop is idle, or at a busy poll. The task should hold the channels, not the server,
    /// whose drop clears the tasks.
    async fn alongside<T: 'static>(
        &mut self,
        handlers: impl Future<Output = Result<T>> + 'static,
    ) -> Result<T> {
        let handlers = self.server.factory().spawn(handlers);
        let serving = std::pin::pin!(serve_listeners(&mut self.listeners));
        match futures::future::select(handlers, serving).await {
            Either::Left((result, _)) => result,
            Either::Right((result, handlers)) => {
                result?;
                handlers.await
            }
        }
    }
}

/// `workerd test`: runs the `test()` handler of every entrypoint matching the patterns (see
/// `start_local`).
///
/// The sockets listen meanwhile (tests can configure them). True if every test passed and there
/// was at least one; `None` for a config `report` refuses, whose tests do not run.
pub async fn test(
    factory: Rc<Factory>,
    options: RunOptions,
    report: Reporter,
    service_pattern: &str,
    entrypoint_pattern: &str,
) -> Result<Option<bool>> {
    let patterns = (service_pattern, entrypoint_pattern);
    let Some((mut running, cases)) =
        start_local(factory, options, report, patterns, "test").await?
    else {
        return Ok(None);
    };

    // Test harnesses match these lines; they are debug-level because info logging is
    // optional and a warning or error would confuse people.
    let run_one = |channel: Rc<dyn Channel>, name: String| async move {
        log::debug(&format!("[ TEST ] {name}"));
        let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
        let mut worker = CxxWorkerInterface::new(channel.start_request(metadata)?);
        let start = std::time::Instant::now();
        let result = worker.test().await?;
        let duration = start.elapsed();
        let verdict = if result { "PASS" } else { "FAIL" };
        log::debug(&format!("[ {verdict} ] {name} ({duration:?})"));
        Ok::<bool, crate::Error>(result)
    };

    let (passed, failed) = running
        .alongside(async move {
            let (mut passed, mut failed) = (0u32, 0u32);
            for Target { channel, name, .. } in cases {
                if run_one(channel, name).await? {
                    passed += 1;
                } else {
                    failed += 1;
                }
            }
            Ok((passed, failed))
        })
        .await?;

    if passed + failed == 0 {
        tracing::error!("No tests found!");
    }
    Ok(Some(passed > 0 && failed == 0))
}

/// `workerd bench`: runs the `bench()` handler of every entrypoint matching the patterns.
///
/// The entrypoints are selected as in `start_local`, and their handlers run as `test()` runs
/// `test()` handlers. Then the startup of each of their services' workers is timed in new
/// isolates.
///
/// The handlers and the startup timing get `params`, an encoded `BenchParams` message
/// (bench.capnp). Returns the report, with a group for each handler, then a startup group for
/// each service; `None` for a config `report` refuses, whose handlers do not run. The startup
/// groups go last so that the isolates they create and destroy don't disturb the handlers'
/// measurements.
pub async fn bench(
    factory: Rc<Factory>,
    options: RunOptions,
    report: Reporter,
    service_pattern: &str,
    entrypoint_pattern: &str,
    params: Vec<u64>,
) -> Result<Option<bench::Report>> {
    let patterns = (service_pattern, entrypoint_pattern);
    let Some((mut running, targets)) =
        start_local(factory, options, report, patterns, "bench").await?
    else {
        return Ok(None);
    };
    if targets.is_empty() {
        tracing::error!("No benchmarks found!");
        return Ok(Some(bench::Report::new(0)));
    }

    let mut services: Vec<(String, Rc<WorkerService>)> = Vec::new();
    if !bench::skips_startup(&params)? {
        for target in &targets {
            if !services.iter().any(|(name, _)| *name == target.service.0) {
                services.push(target.service.clone());
            }
        }
    }
    let results = running
        .alongside(async move {
            let groups = len_u32(&targets) + len_u32(&services);
            let mut results = bench::Report::new(groups);
            for Target { channel, name, .. } in targets {
                results.run_group(&*channel, &name, &params).await?;
            }
            for (name, worker) in services {
                results.run_startup(&worker, &name, &params).await?;
            }
            Ok(results)
        })
        .await?;
    Ok(Some(results))
}

#[cfg(test)]
#[path = "run-test.rs"]
mod tests;
