//! The `workerd` command-line entry point.
//!
//! `main()` finds the executable (a config compiled in by `workerd compile` selects a different
//! command line), parses the command line, produces the encoded config (C++ compiles schema
//! files), and hands the command to the server crate (`workerd_server::entry`), whose C++
//! driver (bootstrap.c++) sets up the process and runs the Rust server. In cluster mode `serve`
//! first joins a config without a cluster to one with `--cluster-addr` and adds the deployments in
//! the cluster's bucket to the config ([`deployments`]), and `deploy` publishes one ([`deploy`]).
//! `repl` evaluates JavaScript typed at a console ([`repl`]).
//! [`process::Process`] is the `--watch` half: the files to watch, and the reload.

// Seven modules allow `unsafe`: bridge.rs and repl/bridge.rs, whose `cxx::bridge` macros expand
// to FFI declarations; socket_fd.rs, where a descriptor number from the command line becomes an
// owned descriptor; rseq.rs, which reads a glibc symbol and edits the environment before any
// thread starts; dotenv.rs, which adds `--env-file` variables to it then; repl/terminal.rs,
// which puts the terminal in raw mode; and repl/interrupt.rs, which takes SIGINT. Everything else
// is safe code over std, socket2 and the bridges.

mod args;
mod bridge;
mod config;
mod deploy;
mod deployments;
mod dotenv;
mod help;
mod process;
mod project;
mod repl;
#[cfg(target_os = "linux")]
mod rseq;
#[cfg(target_os = "linux")]
pub use rseq::reexec_without_glibc_rseq;
mod socket_fd;
mod wasm;
mod watch;

use std::fmt::Display;
use std::io::IsTerminal;
use std::path::Path;
use std::path::PathBuf;
use std::process::ExitCode;
use std::sync::OnceLock;

use clap::CommandFactory;
use clap::FromArgMatches;
use clap::error::ErrorKind;
use workerd_server::config::Overrides;
use workerd_server::entry;
use workerd_server::run::RunOptions;

use crate::bridge::ffi;
use crate::config::ClusterError;
use crate::config::ClusterFlags;
use crate::config::Config;
use crate::config::Env;
use crate::dotenv::Vars;
use crate::process::Executable;
use crate::process::Process;
use crate::socket_fd::InheritedSocket;
use crate::watch::Watcher;

/// Runs workerd with this process's arguments.
pub fn main() -> ExitCode {
    let program_name = std::env::args_os().next().map_or_else(
        || "workerd".to_owned(),
        |arg0| arg0.to_string_lossy().into_owned(),
    );

    let executable = Executable::find();
    if executable.is_none() {
        eprintln!(
            "Unable to find and open the program executable, so unable to determine if there is a \
             compiled-in config file. Proceeding on the assumption that there is not."
        );
    }
    let embedded_config = match executable
        .as_ref()
        .map(Executable::read_embedded_config)
        .transpose()
    {
        Ok(config) => config.flatten(),
        Err(error) => {
            eprintln!(
                "{program_name}: failed to read the config compiled into this executable: {error}"
            );
            return ExitCode::FAILURE;
        }
    };

    let result = match embedded_config {
        Some(embedded_config) => run_compiled(executable, &embedded_config),
        None => run_command(parse(args::Main::command()), executable),
    };

    match result {
        Ok(code) => u8::try_from(code).map_or(ExitCode::FAILURE, ExitCode::from),
        Err(error) => {
            eprintln!("*** Uncaught exception ***\n{}", error.description());
            ExitCode::FAILURE
        }
    }
}

/// Serves the config compiled into this executable.
fn run_compiled(
    executable: Option<Executable>,
    embedded_config: &[u64],
) -> workerd_server::Result<i32> {
    type T = args::CompiledMain;

    let args: T = parse(T::command());
    check_serve_or_test::<T>(&args.serve_or_test);
    if args.serve_or_test.data_dir.is_some() {
        usage_error::<T>(
            "--data-dir: the config compiled into this executable fixed its directories when it \
             was compiled. Pass --directory-path to move a disk service.",
        );
    }
    let config = Config::from_words(embedded_config).unwrap_or_else(|error| {
        usage_error::<T>(format!("the config compiled into this executable: {error}"))
    });
    let (_, env_read) = env_files::<T>(&args.serve.env_files);
    let watcher = watcher::<T>(&args.serve_or_test, executable.as_ref());
    let mode = if args.serve.multithreaded {
        entry::ServeMode::Multithreaded
    } else {
        entry::ServeMode::SingleThreaded
    };
    let (options, inherited_sockets) = serve_options::<T>(args.serve, &args.serve_or_test);
    let process = Process::new(executable, watcher, inherited_sockets);
    watch_env_files::<T>(&process, &env_read);
    let config = with_environment(config);
    let (config, options) =
        with_cluster::<T>(config, &args.serve_or_test, options, &process, false);
    let config = with_telemetry(config, None, args.serve_or_test.experimental);
    entry::serve(
        args.global.verbose,
        config.into_words(),
        (&args.serve_or_test).into(),
        options,
        mode,
        watching(process),
    )
}

fn run_command(args: args::Main, executable: Option<Executable>) -> workerd_server::Result<i32> {
    type T = args::Main;

    let verbose = args.global.verbose;

    match args.command {
        args::Command::Serve {
            config,
            const_name,
            serve_or_test,
            serve,
        } => run_serve(
            verbose,
            config,
            const_name.const_name,
            &serve_or_test,
            serve,
            executable,
        ),
        args::Command::Compile {
            config,
            const_name,
            config_only,
        } => {
            run_compile(config, const_name.const_name, config_only, executable);
            Ok(0)
        }
        args::Command::Fuzzilli {
            config,
            serve_or_test,
        } => {
            if !ffi::fuzzilli_supported() {
                exit_with(&T::command().error(
                    ErrorKind::InvalidSubcommand,
                    "unrecognized subcommand 'fuzzilli'",
                ));
            }
            check_serve_or_test::<T>(&serve_or_test);
            let watcher = watcher::<T>(&serve_or_test, executable.as_ref());
            let process = Process::new(executable, watcher, Vec::new());
            let options = run_options(&serve_or_test);
            let config = load_config::<T>(
                config,
                None,
                &process,
                LoadTarget::Test(&options, &serve_or_test),
            );
            entry::test(
                verbose,
                config.into_words(),
                (&serve_or_test).into(),
                (&args::TestArgs::default()).into(),
                options,
                patterns(args::TestFilter::default()),
                watching(process),
            )
        }
        args::Command::Test {
            config,
            serve_or_test,
            test,
        } => run_test(verbose, config, &serve_or_test, test, executable),
        args::Command::Bench {
            config,
            serve_or_test,
            bench,
        } => run_bench(verbose, config, &serve_or_test, bench, executable),
        args::Command::Deploy {
            project,
            const_name,
            deploy,
        } => Ok(run_deploy(&project, const_name, &deploy, executable)),
        args::Command::Repl { repl } => {
            if !repl.experimental {
                usage_error::<T>(
                    "The repl command is experimental. Pass --experimental to use it.",
                );
            }
            repl::run(verbose, repl)
        }
    }
}

/// `workerd deploy`: publishes the project as a deployment of the cluster whose bucket
/// `--bucket` names; the exit status.
fn run_deploy(
    project: &str,
    const_name: Option<String>,
    args: &args::DeployArgs,
    executable: Option<Executable>,
) -> i32 {
    type T = args::Main;

    if !args.experimental {
        usage_error::<T>("The deploy command is experimental. Pass --experimental to use it.");
    }
    let options = args
        .bucket_options()
        .unwrap_or_else(|e| usage_error::<T>(e));
    let failed = |errors: Vec<String>| {
        for error in errors {
            eprintln!("deploy: {error}");
        }
        1
    };
    let process = Process::new(executable, None, Vec::new());
    let (name, deployment) = match deploy::project(project, args.binary) {
        Ok(deploy::Project::Worker(path)) => {
            if let Some(name) = const_name {
                usage_error::<T>(format!(
                    "A build output or wrangler config has no named constants. Remove the \
                     <const-name> argument \"{name}\"."
                ));
            }
            if !args.import_paths.is_empty() {
                usage_error::<T>(
                    "--import-path applies to Cap'n Proto configs, not to build outputs or \
                     wrangler configs.",
                );
            }
            let path = path.to_string_lossy();
            match project::load_deployment(&path, args.name.as_deref(), &process) {
                Ok(loaded) => loaded,
                Err(error) => {
                    let error = format!("{path}: {error}");
                    return failed(error.lines().map(str::to_owned).collect());
                }
            }
        }
        Ok(deploy::Project::Capnp(config_file)) => {
            let Some(name) = args.name.clone() else {
                usage_error::<T>(format!(
                    "{config_file} is a Cap'n Proto deployment. Pass --name to name it."
                ));
            };
            let config = args::ConfigFileArgs {
                import_paths: args.import_paths.clone(),
                binary: args.binary,
                config_file,
            };
            let config = load_config::<T>(config, const_name, &process, LoadTarget::Compile);
            (name, config)
        }
        Err(error) => usage_error::<T>(error),
    };
    let deployment = deployment.to_bytes();
    if let Err(errors) = deploy::check(&name, &deployment) {
        return failed(errors);
    }
    match deploy::publish(&args.bucket, &options, &name, &deployment) {
        Ok(published) => {
            println!(
                "catalog revision {} selects deployment \"{name}\" version {}",
                published.revision, published.version
            );
            0
        }
        Err(errors) => failed(errors),
    }
}

/// `workerd compile`: the config, encoded, either on its own (`--config-only`) or appended to a
/// copy of this executable.
fn run_compile(
    config: args::ConfigFileArgs,
    const_name: Option<String>,
    config_only: bool,
    executable: Option<Executable>,
) {
    type T = args::Main;

    if std::io::stdout().is_terminal() {
        eprintln!(
            "Refusing to write binary to the terminal. Please use `>` to send the output to a file."
        );
        std::process::exit(1);
    }
    if !config_only && executable.is_none() {
        usage_error::<T>(
            "Unable to find and open the program's own executable, so cannot produce a new binary \
             with compiled-in config.",
        );
    }
    let process = Process::new(executable, None, Vec::new());
    // The binary checks `--experimental` when it runs (the server, for bundled modules).
    let config = load_config::<T>(config, const_name, &process, LoadTarget::Compile);
    let written = if config_only {
        config.write_to_stdout()
    } else {
        process.write_compiled_binary(&config.into_words())
    };
    written.unwrap_or_else(|error| usage_error::<T>(format!("writing to stdout: {error}")));
}

/// `workerd serve`: serves the config.
fn run_serve(
    verbose: bool,
    config: args::ConfigFileArgs,
    const_name: Option<String>,
    serve_or_test: &args::ServeOrTestArgs,
    serve: args::ServeArgs,
    executable: Option<Executable>,
) -> workerd_server::Result<i32> {
    type T = args::Main;

    check_serve_or_test::<T>(serve_or_test);
    let (env, env_read) = env_files::<T>(&serve.env_files);
    let watcher = watcher::<T>(serve_or_test, executable.as_ref());
    let mode = if serve.multithreaded {
        entry::ServeMode::Multithreaded
    } else {
        entry::ServeMode::SingleThreaded
    };
    let (options, inherited_sockets) = serve_options::<T>(serve, serve_or_test);
    let process = Process::new(executable, watcher, inherited_sockets);
    watch_env_files::<T>(&process, &env_read);
    let state = state_dir(&config, serve_or_test.data_dir.as_deref());
    let config = load_config::<T>(
        config,
        const_name,
        &process,
        LoadTarget::Serve(&options, serve_or_test, &env),
    );
    let config = with_environment(config);
    let (config, options) = with_cluster::<T>(config, serve_or_test, options, &process, true);
    let config = with_telemetry(config, state.as_deref(), serve_or_test.experimental);
    entry::serve(
        verbose,
        config.into_words(),
        serve_or_test.into(),
        options,
        mode,
        watching(process),
    )
}

/// `workerd test`: the tests of the config.
fn run_test(
    verbose: bool,
    config: args::ConfigFileArgs,
    serve_or_test: &args::ServeOrTestArgs,
    mut test: args::TestArgs,
    executable: Option<Executable>,
) -> workerd_server::Result<i32> {
    type T = args::Main;

    check_serve_or_test::<T>(serve_or_test);
    let filter = test.filter.take().unwrap_or_default();
    let watcher = watcher::<T>(serve_or_test, executable.as_ref());
    let process = Process::new(executable, watcher, Vec::new());
    let options = RunOptions {
        socket_addresses: args::override_map(std::mem::take(&mut test.socket_addr_overrides)),
        ..run_options(serve_or_test)
    };
    let config = load_config::<T>(
        config,
        filter.const_name.clone(),
        &process,
        LoadTarget::Test(&options, serve_or_test),
    );
    entry::test(
        verbose,
        config.into_words(),
        serve_or_test.into(),
        (&test).into(),
        options,
        patterns(filter),
        watching(process),
    )
}

/// `workerd bench`: the benchmarks of the config.
fn run_bench(
    verbose: bool,
    config: args::ConfigFileArgs,
    serve_or_test: &args::ServeOrTestArgs,
    mut bench: args::BenchArgs,
    executable: Option<Executable>,
) -> workerd_server::Result<i32> {
    type T = args::Main;

    check_serve_or_test::<T>(serve_or_test);
    let filter = bench.filter.take().unwrap_or_default();
    let watcher = watcher::<T>(serve_or_test, executable.as_ref());
    let process = Process::new(executable, watcher, Vec::new());
    let options = run_options(serve_or_test);
    let config = load_config::<T>(
        config,
        filter.test.const_name.clone(),
        &process,
        LoadTarget::Test(&options, serve_or_test),
    );
    entry::bench(
        verbose,
        config.into_words(),
        serve_or_test.into(),
        bench.options(filter.case_pattern),
        options,
        patterns(filter.test),
        watching(process),
    )
}

/// Parses this process's arguments with `command`, exiting on `--help`, `--version`, and usage
/// errors like `kj::MainBuilder` did: usage errors exit with status 1, and `--version` prints
/// "workerd <version>" and "v8 <version>" from every subcommand.
fn parse<T: FromArgMatches>(command: clap::Command) -> T {
    let version = release_version();
    let result = command
        .version(version)
        .propagate_version(true)
        .try_get_matches()
        .and_then(|matches| T::from_arg_matches(&matches));
    match result {
        Ok(args) => args,
        Err(error) if error.kind() == ErrorKind::DisplayVersion => {
            println!("workerd {version}");
            if let Ok(build) = workerd_server::bridge::ffi::build_info() {
                println!("v8 {}", build.v8_version);
            }
            std::process::exit(0);
        }
        Err(error) => exit_with(&error),
    }
}

/// Prints `error` and exits: with status 1 for usage errors, 0 for `--help`.
fn exit_with(error: &clap::Error) -> ! {
    let _ = error.print();
    std::process::exit(i32::from(error.use_stderr()));
}

/// Reports a usage error found after parsing, e.g. a config file that does not exist.
fn usage_error<T: CommandFactory>(message: impl Display) -> ! {
    exit_with(&T::command().error(ErrorKind::ValueValidation, message))
}

/// The release version, for `--version`; clap holds it for the process's life.
pub(crate) fn release_version() -> &'static str {
    static VERSION: OnceLock<String> = OnceLock::new();
    VERSION.get_or_init(|| String::from_utf8_lossy(ffi::release_version()).into_owned())
}

#[derive(Clone, Copy)]
enum LoadTarget<'a> {
    Serve(&'a RunOptions, &'a args::ServeOrTestArgs, &'a Vars),
    Test(&'a RunOptions, &'a args::ServeOrTestArgs),
    Compile,
}

/// The config to run: a schema file compiled now (the compiler registers every file it reads with
/// the process's watcher before reading it), a build output or wrangler config translated now for
/// `target`, or an encoded message read from a file or stdin. Exits with a usage error on a
/// problem with the file itself. Parse errors in a schema file are printed; without `--watch` they
/// end the process, with it the process waits for the files to change and reloads.
fn load_config<T: CommandFactory>(
    config: args::ConfigFileArgs,
    const_name: Option<String>,
    process: &Process,
    target: LoadTarget<'_>,
) -> Config {
    let args::ConfigFileArgs {
        import_paths,
        binary,
        config_file,
    } = config;
    let data_dir = match target {
        LoadTarget::Serve(_, s, ..) | LoadTarget::Test(_, s) => s.data_dir.as_deref(),
        LoadTarget::Compile => None,
    };
    if data_dir.is_some() && (binary || !project::is_project_config(&config_file)) {
        usage_error::<T>(
            "--data-dir: only a build output or wrangler config keeps its state there. A Cap'n \
             Proto config names its disk services' directories, or takes them from \
             --directory-path.",
        );
    }
    for dir in &import_paths {
        if !std::path::Path::new(dir).is_dir() {
            usage_error::<T>(format!("--import-path={dir}: No such directory."));
        }
    }
    if binary {
        // An encoded message has no named constants.
        if let Some(name) = const_name {
            usage_error::<T>(format!(
                "{name}: No such constant is defined in the config file."
            ));
        }
        return if config_file == "-" {
            Config::read_stdin().unwrap_or_else(|error| usage_error::<T>(format!("-: {error}")))
        } else {
            Config::read_file(&config_file)
                .unwrap_or_else(|message| usage_error::<T>(format!("{config_file}: {message}")))
        };
    }
    if config_file == "-" {
        usage_error::<T>("-: Reading config from stdin is only allowed with --binary.");
    }
    if let Some(path) =
        project::named_config(&config_file).unwrap_or_else(|error| usage_error::<T>(error))
    {
        if let Some(name) = const_name {
            usage_error::<T>(format!(
                "{name}: A build output or wrangler config has no named constants."
            ));
        }
        let path = path.to_string_lossy();
        let loaded = match target {
            LoadTarget::Serve(options, serve_or_test, env) => project::load(
                &path,
                process,
                options,
                serve_or_test.data_dir.as_deref().map(Path::new),
                serve_or_test.experimental,
                env,
            ),
            LoadTarget::Test(options, serve_or_test) => project::load_optional_secrets(
                &path,
                process,
                options,
                serve_or_test.data_dir.as_deref().map(Path::new),
                serve_or_test.experimental,
            ),
            LoadTarget::Compile => project::compile(&path, process),
        };
        return loaded
            .unwrap_or_else(|error| config_errors(&[format!("{path}: {error}")], process));
    }

    let compiled = ffi::compile_config(
        &config_file,
        &import_paths,
        const_name.as_deref().into(),
        process,
    )
    .unwrap_or_else(|error| usage_error::<T>(format!("{config_file}: {error}")));
    if compiled.errors.is_empty() {
        return Config::from_words(&compiled.message)
            .unwrap_or_else(|error| usage_error::<T>(format!("{config_file}: {error}")));
    }

    config_errors(&compiled.errors, process)
}

/// Overrides settings in `config` with those the environment sets, for `serve` and a compiled
/// binary only, so that `compile` never embeds the environment, and checks them. An
/// unusable variable or setting ends the process, even under `--watch`, because the cause can lie
/// outside the config files.
fn with_environment(config: Config) -> Config {
    config
        .with_shutdown_delay_environment(|name: &str| std::env::var_os(name))
        .unwrap_or_else(|error| {
            eprintln!("{error}");
            std::process::exit(1);
        })
}

/// The state directory of `config` if it names a build output or wrangler config; errors are left
/// to [`load_config`].
fn state_dir(config: &args::ConfigFileArgs, data_dir: Option<&str>) -> Option<PathBuf> {
    let path = project::named_config(&config.config_file).ok().flatten()?;
    let file = std::path::absolute(path).ok()?;
    let data_dir = data_dir.map(Path::new);
    project::state_dir(&file, data_dir).ok()
}

/// Points `config`'s tracing at the collector the environment names
/// ([`Config::with_telemetry_environment`]), once [`with_cluster`] has settled whether it is in a
/// cluster. `state` is a project's state directory. An unusable variable ends the
/// process, as in [`with_environment`].
fn with_telemetry(config: Config, state: Option<&Path>, experimental: bool) -> Config {
    config
        .with_telemetry_environment(&cluster_var, state, experimental)
        .unwrap_or_else(|error| {
            eprintln!("{error}");
            std::process::exit(1);
        })
}

/// The value of the environment variable `name` for [`Config::with_cluster`]: `None` when it is
/// unset or empty. One that is not UTF-8 ends the process, as an unusable
/// `WORKERD_SHUTDOWN_DELAY_MS` does, rather than count as unset.
fn cluster_var(name: &str) -> Option<String> {
    match std::env::var(name) {
        Ok(value) => Some(value).filter(|value| !value.is_empty()),
        Err(std::env::VarError::NotPresent) => None,
        // The value is not shown: it may be the cluster key.
        Err(std::env::VarError::NotUnicode(_)) => {
            eprintln!("{name}: not UTF-8 text.");
            std::process::exit(1);
        }
    }
}

/// Joins `config` to a cluster with `--cluster-addr` if it has none, `can_join` (not for a
/// compiled config) and a writable disk service `do-storage`, takes its cluster key, bucket and
/// stop timeout from the environment where it sets them ([`Config::with_cluster`]), then adds
/// cluster deployments to `config` and records their service sources in `options`.
///
/// Only joining happens without `--experimental`, so that the server refuses the cluster as it
/// refuses one in the config. A public cluster address or an error in `config` found during
/// composition is a config error. A deployment that does not compose is skipped. A cluster key or
/// bucket that is missing or whose environment variable is unusable, or a bucket that cannot be
/// opened or read, ends the process, even under `--watch`, because the cause can lie outside the
/// config files. See `deployments.rs`.
fn with_cluster<T: CommandFactory>(
    config: Config,
    serve_or_test: &args::ServeOrTestArgs,
    mut options: RunOptions,
    process: &Process,
    can_join: bool,
) -> (Config, RunOptions) {
    let flags = ClusterFlags {
        address: options.cluster_address.as_deref(),
        advertise: options.cluster_advertise.as_deref(),
        can_join,
    };
    let environment = serve_or_test
        .experimental
        .then_some(&cluster_var as Env<'_>);
    let config = match config.with_cluster(&flags, environment) {
        Ok(config) => config,
        Err(ClusterError::Usage(error)) => usage_error::<T>(error),
        Err(ClusterError::Environment(error)) => {
            eprintln!("{error}");
            std::process::exit(1);
        }
    };
    if !serve_or_test.experimental {
        return (config, options);
    }
    let address = options.cluster_address.as_deref();
    let advertise = options.cluster_advertise.as_deref();
    match deployments::add(config, address, advertise) {
        Ok((config, deployments)) => {
            options.deployments = deployments;
            (config, options)
        }
        Err(deployments::Failure::Config(errors)) => config_errors(&errors, process),
        Err(deployments::Failure::Remote(errors)) => {
            for error in errors {
                eprintln!("{error}");
            }
            std::process::exit(1);
        }
    }
}

/// Prints errors in the config. Without `--watch` they end the process; with it the process waits
/// for the files to change and reloads.
fn config_errors(errors: &[impl Display], process: &Process) -> ! {
    for error in errors {
        eprintln!("{error}");
    }
    let Some(watcher) = process.watcher() else {
        std::process::exit(1);
    };
    // In --watch mode, it's annoying if the server exits and stops watching. Wait for someone to
    // fix the config.
    eprintln!("Can't start server due to config errors, waiting for config files to change...");
    if let Err(error) = watcher.block_until_changes() {
        eprintln!("--watch: {}", error.description());
        std::process::exit(1);
    }
    process.reload()
}

/// The `--env-file` files `paths`, added to this process's environment: their variables for a
/// wrangler config's bindings, and the files read. Exits with a usage error on a file it cannot
/// read. Call it before any thread starts.
fn env_files<T: CommandFactory>(paths: &[String]) -> (Vars, Vec<PathBuf>) {
    let (parsed, read) = dotenv::read(paths).unwrap_or_else(|error| usage_error::<T>(error));
    dotenv::load_into_process(&parsed);
    (dotenv::expand(&parsed, Vars::default()), read)
}

/// Watches the `--env-file` files `read` under `--watch`.
fn watch_env_files<T: CommandFactory>(process: &Process, read: &[PathBuf]) {
    for path in read {
        process
            .watch_file(path.as_os_str().as_encoded_bytes())
            .unwrap_or_else(|e| {
                usage_error::<T>(format!("{}: {}", path.display(), e.description()))
            });
    }
}

/// Starts watching for `--watch`, exiting with a usage error where it cannot work.
fn watcher<T: CommandFactory>(
    serve_or_test: &args::ServeOrTestArgs,
    executable: Option<&Executable>,
) -> Option<Watcher> {
    if !serve_or_test.watch {
        return None;
    }
    // Reloading re-executes the server, which is not implemented on Windows.
    #[cfg(windows)]
    {
        let _ = executable;
        usage_error::<T>(
            "--watch: File watching is not yet implemented on your OS. Sorry! Pull requests \
             welcome!",
        );
    }
    #[cfg(not(windows))]
    {
        let Some(executable) = executable else {
            usage_error::<T>(
                "--watch: Can't use --watch when we're unable to find our own executable.",
            );
        };
        Some(
            Watcher::with_executable(executable.path())
                .unwrap_or_else(|error| usage_error::<T>(format!("--watch: {error}"))),
        )
    }
}

/// Rejects `--perfetto-trace` on builds without perfetto.
fn check_serve_or_test<T: CommandFactory>(serve_or_test: &args::ServeOrTestArgs) {
    if serve_or_test.perfetto_trace.is_some() && !ffi::perfetto_supported() {
        exit_with(&T::command().error(
            ErrorKind::UnknownArgument,
            "--perfetto-trace: perfetto tracing is not supported by this build",
        ));
    }
}

/// The `serve` options for the server, taking ownership of every `--socket-fd` socket (the
/// server gets a duplicate). A socket given both an address and a descriptor, or a descriptor that
/// is not a listening socket, is a usage error.
fn serve_options<T: CommandFactory>(
    serve: args::ServeArgs,
    serve_or_test: &args::ServeOrTestArgs,
) -> (RunOptions, Vec<InheritedSocket>) {
    if let Some(name) = args::socket_overridden_twice(&serve) {
        usage_error::<T>(format!(
            "socket '{name}' is given both --socket-addr and --socket-fd; use one"
        ));
    }
    let mut inherited = Vec::with_capacity(serve.socket_fd_overrides.len());
    let mut socket_fds = std::collections::HashMap::new();
    for args::SocketFd { name, fd } in serve.socket_fd_overrides {
        let socket = InheritedSocket::take(fd).unwrap_or_else(|error| {
            let message = match error {
                socket_fd::Error::NotListening => {
                    format!("Socket for {name} is not listening.")
                }
                error => error.to_string(),
            };
            usage_error::<T>(format!("--socket-fd={name}={fd}: {message}"))
        });
        let duplicate = socket
            .duplicate_for_server()
            .unwrap_or_else(|error| usage_error::<T>(format!("--socket-fd={name}={fd}: {error}")));
        socket_fds.insert(name, duplicate);
        inherited.push(socket);
    }
    let control = serve.control_fd.map(|fd| {
        socket_fd::control_file(fd)
            .unwrap_or_else(|error| usage_error::<T>(format!("--control-fd={fd}: {error}")))
    });
    let options = RunOptions {
        socket_addresses: args::override_map(serve.socket_addr_overrides),
        socket_fds,
        control,
        debug_port: serve.debug_port,
        cluster_address: serve.cluster_address,
        cluster_advertise: serve.cluster_advertise,
        ..run_options(serve_or_test)
    };
    (options, inherited)
}

/// The options `serve`, `test` and `bench` share: `--directory-path`, `--external-addr` and
/// `--inspector-addr`.
fn run_options(serve_or_test: &args::ServeOrTestArgs) -> RunOptions {
    RunOptions {
        overrides: Overrides {
            directories: args::override_map(serve_or_test.directory_overrides.clone()),
            externals: args::override_map(serve_or_test.external_overrides.clone()),
        },
        inspector: serve_or_test.inspector_addr.clone(),
        ..RunOptions::default()
    }
}

/// The `<service-pattern>` and `<entrypoint-pattern>` globs; `*` when not given.
fn patterns(filter: args::TestFilter) -> (String, String) {
    let any = || "*".to_owned();
    (
        filter.service_pattern.unwrap_or_else(any),
        filter.entrypoint_pattern.unwrap_or_else(any),
    )
}

/// `process` as the server's `--watch` half, when watching: a config change reloads it.
fn watching(process: Process) -> Option<entry::Watch> {
    process.is_watching().then(|| -> entry::Watch {
        Box::pin(async move {
            process::wait_for_changes(&process).await?;
            process.reload()
        })
    })
}
