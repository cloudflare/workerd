// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The `serve`, `test` and `bench` commands: the command line's Rust half, and the process's
//! schedule.
//!
//! The command line (cli/lib.rs) parses the arguments into [`RunOptions`] and calls
//! [`serve`] / [`test`] / [`bench`]. Each sets up the process's logging (`with_process_context`),
//! creates the event loop -- a `kj_rs_tokio::Runtime`, the KJ loop with tokio running whenever it
//! sleeps -- sets up the process (`process_start`: perfetto, autogates, V8; `process.rs` reads its
//! settings out of the config), builds the loop's I/O (`loop_io_new`) and the worker factory on
//! the process and that I/O (`factory_new`),
//! then blocks on `server_serve` / `server_test` / `server_bench`, which run the server
//! (`run.rs`). Every config error is printed, and the server then does not serve; unless
//! `--watch` is on, in which case it serves what it can, waits for the config to change and the
//! process re-executes itself.
//!
//! Exit: status 0 when the run completes, 1 if any error was reported or the run failed (the
//! failure is printed as `*** Uncaught exception ***`). However the run ended, the factory, the
//! loop's I/O and the process's handle have been dropped by then and, with them, V8 and the
//! perfetto session.
//! Unless `KJ_CLEAN_SHUTDOWN` is set the process ends right there, without running the remaining
//! destructors, like `kj::ProcessContext::exit()`; with it, the Runtime is torn down and `main`
//! returns the status.

use std::future::Future;
use std::rc::Rc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;

use futures::Stream;
use futures::StreamExt;
use futures::future::Either;
use futures::future::LocalBoxFuture;
use kj_rs::KjOwn;

use crate::Result;
use crate::bench;
use crate::bridge::ffi;
use crate::config::DeploymentLog;
use crate::config::Deployments;
use crate::config::Factory;
use crate::config::Reporter;
use crate::log::Severity;
use crate::multithread::MultithreadHost;
use crate::process::BenchOptions;
use crate::process::ServeOrTestOptions;
use crate::process::TestOptions;
use crate::process::command_options;
use crate::process::config_settings;
use crate::run::PreReload;
use crate::run::RunOptions;

/// Replaces the current process with a fresh run of the same command line under `--watch`.
pub type Reload = Box<dyn FnOnce() -> !>;

/// `--watch`: fails if watching does; a config change resolves to a [`Reload`] action so the
/// server can flush coordinator-side state before `exec` replaces the process.
pub type Watch = LocalBoxFuture<'static, Result<Reload>>;

/// Whether an error was reported (`error`): the exit status is then 1.
static HAD_ERRORS: AtomicBool = AtomicBool::new(false);

/// Threading mode for `workerd serve`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ServeMode {
    SingleThreaded,
    /// `--multithreaded` was requested without `--loops`, and cgroup CPU/memory sizing resolved to
    /// one loop. Runs on a single event loop (skipping worker pool startup) while still enforcing
    /// multithreading compatibility checks and keeping lazy isolate compilation and memory-scaled
    /// LRU eviction.
    SingleThreadedAuto,
    Multithreaded {
        loops: usize,
    },
}

enum CommandMode {
    Serve(ServeMode),
    Test(TestOptions),
    Bench(BenchOptions),
}

/// Runs `workerd serve` (see the module doc); the exit status, if the process is to go on.
pub fn serve(
    verbose: bool,
    config: Vec<u64>,
    options: ServeOrTestOptions,
    mut run_options: RunOptions,
    mode: ServeMode,
    watch: Option<Watch>,
) -> Result<i32> {
    let lazy_single_thread = matches!(mode, ServeMode::SingleThreadedAuto);
    run_options.python_save_snapshot_flag = if options.python_save_snapshot {
        Some("--python-save-snapshot")
    } else if options.python_save_baseline_snapshot {
        Some("--python-save-baseline-snapshot")
    } else {
        None
    };
    let command = move |factory, structured, host| {
        run_options.multithread_host = host;
        run_options.lazy_single_thread = lazy_single_thread;
        server_serve(factory, run_options, watch, structured)
    };
    run(verbose, config, options, CommandMode::Serve(mode), command)
}

/// Runs `workerd test` (see the module doc); the exit status, if the process is to go on.
/// `patterns` are the `<service-pattern>` and `<entrypoint-pattern>` globs.
pub fn test(
    verbose: bool,
    config: Vec<u64>,
    options: ServeOrTestOptions,
    test: TestOptions,
    run_options: RunOptions,
    patterns: (String, String),
    watch: Option<Watch>,
) -> Result<i32> {
    let command = move |factory, structured, _| {
        server_test(factory, run_options, patterns, watch, structured)
    };
    run(verbose, config, options, CommandMode::Test(test), command)
}

/// Runs `workerd bench` (see the module doc); the exit status, if the process is to go on.
/// `patterns` are the `<service-pattern>` and `<entrypoint-pattern>` globs.
pub fn bench(
    verbose: bool,
    config: Vec<u64>,
    options: ServeOrTestOptions,
    bench: bench::Options,
    run_options: RunOptions,
    patterns: (String, String),
    watch: Option<Watch>,
) -> Result<i32> {
    let dates = bench.compat_dates()?;
    let process = bench.process(&dates);
    let command = move |factory, structured, _| {
        server_bench(
            factory,
            run_options,
            patterns,
            (bench, dates),
            watch,
            structured,
        )
    };
    run(
        verbose,
        config,
        options,
        CommandMode::Bench(process),
        command,
    )
}

/// Runs `command`, a command that serves no config of its own (`workerd repl`).
///
/// The process's logging is set up around it as for `serve`: the crash handler, and info logging
/// if `verbose`; logging is not structured. The command's result is the result.
pub fn without_config(
    verbose: bool,
    command: impl FnOnce() -> Result<i32> + 'static,
) -> Result<i32> {
    let command = Box::new(PendingCommand(Box::new(command)));
    let logging = ffi::ProcessLogging {
        verbose,
        structured: false,
    };
    Ok(ffi::with_process_context(&logging, command)?)
}

/// A command's Rust half, for the C++ frame that sets up the process's logging around it
/// (`with_process_context`).
pub struct PendingCommand(Box<dyn FnOnce() -> Result<i32>>);

#[expect(
    clippy::boxed_local,
    reason = "the bridge hands an opaque Rust type to C++ and back as a Box"
)]
pub fn run_pending_command(command: Box<PendingCommand>) -> Result<i32> {
    (command.0)()
}

/// The process's schedule (see the module doc): the logging, the loop, the process, the
/// factory, the command, the exit.
fn run<Fut: Future<Output = Result<()>> + 'static>(
    verbose: bool,
    config: Vec<u64>,
    options: ServeOrTestOptions,
    mode: CommandMode,
    command: impl FnOnce(KjOwn<ffi::WorkerFactory>, bool, Option<MultithreadHost>) -> Fut + 'static,
) -> Result<i32> {
    let settings = config_settings(&config)?;
    let structured = settings.structured_logging;
    let command = move || {
        crate::log::set_structured(structured);
        let mut runtime = kj_rs_tokio::Runtime::new()?;
        let multithreaded = matches!(
            mode,
            CommandMode::Serve(ServeMode::SingleThreadedAuto | ServeMode::Multithreaded { .. })
        );
        let (test, bench, multithread, v8_threads_override) = match mode {
            CommandMode::Serve(ServeMode::SingleThreaded | ServeMode::SingleThreadedAuto) => {
                (None, None, None, None)
            }
            CommandMode::Serve(ServeMode::Multithreaded { loops }) => (
                None,
                None,
                Some((options.clone(), loops)),
                Some(crate::multithread::v8_background_threads_for(loops)),
            ),
            CommandMode::Test(test) => (Some(test), None, None, None),
            CommandMode::Bench(bench) => (None, Some(bench), None, None),
        };
        let (mut process_options, mut factory_options) =
            command_options(settings, options, test, bench)?;
        if let Some(threads) = v8_threads_override {
            process_options.v8_background_threads = threads;
        }
        let process = ffi::process_start(&process_options)?;
        let io = ffi::loop_io_new(runtime.context())?;
        let config = ffi::encoded_config_new(config);
        let host = multithread.map(|(serve_options, worker_count)| MultithreadHost {
            process: process.clone(),
            config: config.clone(),
            serve_options,
            worker_count,
        });
        factory_options.share_process_state = host.is_some();
        factory_options.multithreaded = multithreaded;
        let factory = ffi::factory_new(&process, io.clone(), config, &factory_options)?;
        // The command owns the factory and drops it when it completes (`shutdown`), then the
        // loop's I/O and the process's handle go after it: the factory holds both too, so each is
        // torn down with whichever of its references goes last, V8 with the process. If the
        // command does not complete, `block_on` drops all three before returning.
        let result = runtime.block_on(async move {
            let result = command(factory, structured, host).await;
            drop(io);
            drop(process);
            result
        });
        if let Err(failure) = result.and_then(|result| result) {
            let failure = ffi::exception_text(cxx::KjException::from(failure));
            let message = format!("*** Uncaught exception ***\n{failure}");
            error(structured, &message);
        }
        let code = i32::from(HAD_ERRORS.load(Ordering::Relaxed));
        if std::env::var_os("KJ_CLEAN_SHUTDOWN").is_none() {
            ffi::cli_exit(code);
        }
        drop(runtime);
        Ok(code)
    };
    let command = Box::new(PendingCommand(Box::new(command)));
    let logging = ffi::ProcessLogging {
        verbose,
        structured,
    };
    Ok(ffi::with_process_context(&logging, command)?)
}

/// Reports an error -- a config error, failed tests, the run's failure -- and makes the exit
/// status 1.
fn error(structured: bool, message: &str) {
    HAD_ERRORS.store(true, Ordering::Relaxed);
    report(structured, Severity::Error, message);
}

/// Writes one of the command line's own messages to stderr: as it is, or, under structured
/// logging, as a line of the JSON logger's format. stderr is where what supervises the process
/// looks for the reason of a failed start; the logger's own lines go to stdout.
fn report(structured: bool, severity: Severity, message: &str) {
    if structured {
        ffi::json_log_to_stderr(severity as u8, file!(), line!(), message);
    } else {
        eprintln!("{message}");
    }
}

/// Where config errors and warnings go (see `report`). With `--watch` the server serves despite
/// the errors, since this is a development server and someone is about to fix the config.
///
/// Messages produced while loading `deployments` are printed here. Deployment errors and warnings
/// do not make the server refuse or change its exit status.
fn reporter(watching: bool, structured: bool, deployments: Deployments) -> Reporter {
    for line in &deployments.log {
        match line {
            DeploymentLog::Info(message) => report(structured, Severity::Info, message),
            DeploymentLog::Error(message) => report(structured, Severity::Error, message),
        }
    }
    Reporter::new(
        Box::new(move |message| error(structured, &message)),
        Box::new(move |message| report(structured, Severity::Warning, &message)),
        watching,
    )
    .with_deployments(
        deployments,
        Box::new(move |message| report(structured, Severity::Error, &message)),
        Box::new(move |message| report(structured, Severity::Warning, &message)),
    )
}

/// Runs `command` alongside the watcher, if any: a config change runs `before_reload` and then
/// replaces the process instead.
async fn with_watch<T>(
    command: impl Future<Output = Result<T>>,
    watch: Option<&mut Watch>,
    before_reload: impl FnOnce(),
) -> Result<T> {
    let Some(watch) = watch else {
        return command.await;
    };
    let command = std::pin::pin!(command);
    match futures::future::select(command, watch).await {
        Either::Left((result, _)) => result,
        Either::Right((Ok(reload), _)) => {
            before_reload();
            reload()
        }
        Either::Right((Err(err), _)) => Err(err),
    }
}

/// SIGTERM, or on Windows Ctrl-Break (`CTRL_BREAK_EVENT`, the console event a parent can send a
/// process group, where Ctrl-C is the interactive interrupt): the signal to drain gracefully, each
/// time it arrives. Signals that arrive before the stream is polled again count as one. The
/// handler is installed by the call, so that a signal during startup is pending once the server
/// is up.
fn sigterm() -> impl Stream<Item = ()> {
    #[cfg(unix)]
    let signal = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate());
    #[cfg(windows)]
    let signal = tokio::signal::windows::ctrl_break();
    let signal = match signal {
        Ok(signal) => Some(signal),
        Err(e) => {
            tracing::error!("drain signal handler: {e}");
            None
        }
    };
    // Without a handler the stream waits forever rather than end. Once the handler stops
    // receiving (`recv()` answers `None`), it yields one last signal, then waits forever.
    futures::stream::unfold(signal, |signal| async move {
        let Some(mut signal) = signal else {
            return std::future::pending().await;
        };
        let received = signal.recv().await;
        Some(((), received.map(|()| signal)))
    })
}

/// The next drain signal (`sigterm`), on the inspector's thread (`factory_start_inspector`).
///
/// A Worker paused in the debugger blocks the thread that would take the signal and drain, so the
/// inspector takes it too, and ends its sessions to resume the Worker.
pub async fn drain_signal() {
    std::pin::pin!(sigterm()).next().await;
}

/// `workerd serve`: serves `factory`'s config until SIGTERM drains it (or a `--watch` reload
/// replaces the process). A listener failure is the error.
async fn server_serve(
    factory: KjOwn<ffi::WorkerFactory>,
    mut options: RunOptions,
    mut watch: Option<Watch>,
    structured: bool,
) -> Result<()> {
    crate::log::install();
    if options.lazy_single_thread && options.multithread_host.is_none() {
        let cpus = std::thread::available_parallelism().map_or(1, std::num::NonZeroUsize::get);
        let mem_mib = crate::cgroup_memory_limit_bytes().map(|b| b / (1024 * 1024));
        if let Some(mib) = mem_mib {
            tracing::warn!(
                "--multithreaded resolved to single-threaded mode \
                 (cpus={cpus}, cgroup_memory_limit={mib} MiB); \
                 lazy isolate eviction remains enabled"
            );
        } else {
            tracing::warn!(
                "--multithreaded resolved to single-threaded mode (cpus={cpus}); \
                 lazy isolate eviction remains enabled"
            );
        }
    }
    let deployments = std::mem::take(&mut options.deployments);
    options.announce = Some(Box::new(move |line| {
        report(structured, Severity::Info, line);
    }));
    let report = reporter(watch.is_some(), structured, deployments);
    let factory = Rc::new(Factory::new(factory));
    #[cfg(target_os = "linux")]
    factory.spawn_detached(crate::memory::watch());
    let pre_reload = watch.as_ref().map(|_| PreReload::default());
    let result = with_watch(
        crate::run::run_with_pre_reload(
            Rc::clone(&factory),
            options,
            report,
            sigterm(),
            pre_reload.clone(),
        ),
        watch.as_mut(),
        || {
            if let Some(hook) = &pre_reload {
                hook.run();
            }
        },
    )
    .await;
    let shutdown = shutdown(factory).await;
    result?;
    shutdown
}

/// Tears the run down once the server is gone: ends the factory's background tasks, then drops
/// the factory and, with it, the last of the isolates, V8 and the perfetto session. A factory
/// still shared at this point is a leaked service.
pub(crate) async fn shutdown(factory: Rc<Factory>) -> Result<()> {
    factory.settle_tasks().await?;
    if Rc::try_unwrap(factory).is_err() {
        tracing::error!(
            "the worker factory is still referenced after the server was dropped; a service leaked"
        );
    }
    Ok(())
}

/// Runs `command` -- `run::test` or `run::bench` -- on `factory` with loopback sockets enabled,
/// alongside the watcher, then tears the run down (`shutdown`).
async fn run_local<T, Fut: Future<Output = Result<T>>>(
    factory: KjOwn<ffi::WorkerFactory>,
    watch: &mut Option<Watch>,
    structured: bool,
    command: impl FnOnce(Rc<Factory>, Reporter) -> Fut,
) -> Result<T> {
    crate::log::install();
    // Only `serve` composes deployments.
    let report = reporter(watch.is_some(), structured, Deployments::default());
    let factory = Rc::new(Factory::new(factory));
    // Loopback sockets are for tests and benchmarks only.
    factory.loopback().enable();
    let result = with_watch(command(Rc::clone(&factory), report), watch.as_mut(), || {}).await;
    let shutdown = shutdown(factory).await;
    let result = result?;
    shutdown?;
    Ok(result)
}

/// `workerd test`: runs the tests of `factory`'s config. Under `--watch`, waits for a change
/// afterwards instead of returning.
async fn server_test(
    factory: KjOwn<ffi::WorkerFactory>,
    options: RunOptions,
    (service_pattern, entrypoint_pattern): (String, String),
    mut watch: Option<Watch>,
    structured: bool,
) -> Result<()> {
    let passed = run_local(factory, &mut watch, structured, |factory, report| {
        crate::run::test(
            factory,
            options,
            report,
            &service_pattern,
            &entrypoint_pattern,
        )
    })
    .await?;
    if passed == Some(false) {
        error(structured, "Tests failed!");
    }
    if let Some(watch) = watch {
        // Under --watch the process stays for the next change rather than exiting.
        watch.await?();
    }
    Ok(())
}

/// `workerd bench`: runs the benchmarks of `factory`'s config and writes the report, as `bench`
/// asks, with the workers' compatibility dates `dates`. Under `--watch`, waits for a change
/// afterwards instead of returning.
async fn server_bench(
    factory: KjOwn<ffi::WorkerFactory>,
    options: RunOptions,
    (service_pattern, entrypoint_pattern): (String, String),
    (bench, dates): (bench::Options, bench::CompatDates),
    mut watch: Option<Watch>,
    structured: bool,
) -> Result<()> {
    let results = run_local(factory, &mut watch, structured, |factory, report| {
        crate::run::bench(
            factory,
            options,
            report,
            &service_pattern,
            &entrypoint_pattern,
            bench.params(),
        )
    })
    .await?;
    if let Some(mut results) = results {
        results.set_environment(&bench, &dates)?;
        results.write(&bench)?;
        if !results.passed() {
            error(structured, "Benchmarks failed!");
        }
    }
    if let Some(watch) = watch {
        // Under --watch the process stays for the next change rather than exiting.
        watch.await?();
    }
    Ok(())
}
