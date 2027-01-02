// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! What `serve`, `test` and `bench` set up before the server runs.
//!
//! The settings the config gives the process (structured logging, autogates, V8 flags), and the
//! command's options, split into what the process sets up once (`ffi::ProcessOptions`, for
//! `process_start`) and what the worker factory is built with (`ffi::FactoryOptions`, for
//! `factory_new`).

use workerd_capnp::config;

use crate::Result;
use crate::bridge::ffi;
use crate::config::capnp_error;
use crate::config::read_words;

/// The options of `serve`, `test` and `bench`: for the process (perfetto, the async trace file),
/// or for the worker factory (async tracing, experimental, Python).
#[expect(
    clippy::struct_excessive_bools,
    reason = "one field per command-line flag"
)]
#[derive(Clone, Default)]
pub struct ServeOrTestOptions {
    pub perfetto_trace_path: Option<String>,
    pub perfetto_trace_categories: Option<String>,
    pub async_trace_path: Option<String>,
    pub async_trace_stacks: Option<u32>,
    pub async_trace_promises: bool,
    pub experimental: bool,
    pub pyodide_bundle_disk_cache_dir: Option<String>,
    pub python_save_snapshot: bool,
    pub python_save_baseline_snapshot: bool,
    pub python_load_snapshot: Option<String>,
    pub python_snapshot_dir: Option<String>,
}

/// The options of `test`: logging, V8 modes, autogates, the compatibility date every worker
/// gets.
#[expect(
    clippy::struct_excessive_bools,
    reason = "one field per command-line flag"
)]
pub struct TestOptions {
    pub no_verbose: bool,
    pub predictable: bool,
    pub gc_stress: bool,
    pub all_autogates: bool,
    pub compat_date: Option<String>,
}

/// The options of `bench`: logging, autogates, the compatibility dates workers get, whether
/// requests get tail workers. Bench mode is on whenever they are given.
pub struct BenchOptions {
    pub no_verbose: bool,
    pub all_autogates: bool,
    /// Every worker's date; none may specify its own.
    pub compat_date: Option<String>,
    /// The date of workers that don't specify one.
    pub default_compat_date: Option<String>,
    pub trace: bool,
}

/// What an encoded `Config` message sets for the process, read from it once.
pub struct ConfigSettings {
    /// Whether the config asks for structured logging: `logging.structuredLogging`, or the older
    /// top-level `structuredLogging` if `logging` is unset.
    pub structured_logging: bool,
    /// The config's autogates and V8 flags, or why they cannot be read. `command_options` returns
    /// the error, so that it is reported where the process starts, inside the process's logging.
    // TODO(cleanup): This keeps where the error is reported compatible with the C++ that read the
    // config. Return it from `config_settings` instead.
    flags: Result<ConfigFlags>,
}

struct ConfigFlags {
    autogates: Vec<ffi::ConfigText>,
    v8_flags: Vec<ffi::ConfigText>,
}

/// The settings `config`, an encoded `Config` message, gives the process. A config that cannot
/// be read is an error.
pub fn config_settings(config: &[u64]) -> Result<ConfigSettings> {
    let message = read_words(config).map_err(capnp_error)?;
    let config: config::Reader<'_> = message.get_root().map_err(capnp_error)?;
    config_settings_from(config)
}

/// The settings a decoded `Config` reader gives the process.
pub(crate) fn config_settings_from(config: config::Reader<'_>) -> Result<ConfigSettings> {
    let structured_logging = if config.has_logging() {
        config
            .get_logging()
            .map_err(capnp_error)?
            .get_structured_logging()
    } else {
        config.get_structured_logging()
    };
    let flags = texts(config.get_autogates()).and_then(|autogates| {
        let v8_flags = texts(config.get_v8_flags())?;
        Ok(ConfigFlags {
            autogates,
            v8_flags,
        })
    });
    Ok(ConfigSettings {
        structured_logging,
        flags,
    })
}

/// The command's options and the config's autogates and V8 flags (`settings`), as the process
/// and the factory take them.
///
/// `serve_or_test` comes with `test`'s or `bench`'s options, at most one of them given.
pub fn command_options(
    settings: ConfigSettings,
    serve_or_test: ServeOrTestOptions,
    test: Option<TestOptions>,
    bench: Option<BenchOptions>,
) -> Result<(ffi::ProcessOptions, ffi::FactoryOptions)> {
    let ConfigFlags {
        autogates,
        v8_flags,
    } = settings.flags?;

    let mut factory = serve_factory_options(&serve_or_test);
    let ServeOrTestOptions {
        perfetto_trace_path,
        perfetto_trace_categories,
        async_trace_path,
        ..
    } = serve_or_test;
    let mut process = ffi::ProcessOptions {
        perfetto_trace_path: perfetto_trace_path.into(),
        perfetto_trace_categories: perfetto_trace_categories.into(),
        async_trace_path: async_trace_path.into(),
        autogates,
        v8_flags,
        all_autogates: false,
        info_logging: false,
        predictable: false,
        gc_stress: false,
        bench_mode: false,
        v8_background_threads: crate::multithread::default_v8_background_threads(),
    };
    if let Some(test) = test {
        // Info logging so that uncaught exceptions are displayed.
        process.info_logging = !test.no_verbose;
        process.predictable = test.predictable;
        process.gc_stress = test.gc_stress;
        process.all_autogates = test.all_autogates;
        factory.compat_date_override = test.compat_date.into();
        factory.sync_storage = false;
    }
    if let Some(bench) = bench {
        process.bench_mode = true;
        process.info_logging = !bench.no_verbose;
        process.all_autogates = bench.all_autogates;
        factory.compat_date_override = bench.compat_date.into();
        factory.default_compat_date = bench.default_compat_date.into();
        factory.tail_workers = bench.trace;
    }
    Ok((process, factory))
}

/// Builds `ffi::FactoryOptions` for a `serve` worker factory from `options`.
#[must_use]
pub fn serve_factory_options(options: &ServeOrTestOptions) -> ffi::FactoryOptions {
    ffi::FactoryOptions {
        console_mode: ffi::ConsoleMode::STDOUT,
        async_trace_stacks: options.async_trace_stacks.into(),
        async_trace_promises: options.async_trace_promises,
        experimental: options.experimental,
        pyodide_bundle_disk_cache_dir: options.pyodide_bundle_disk_cache_dir.clone().into(),
        python_save_snapshot: options.python_save_snapshot,
        python_save_baseline_snapshot: options.python_save_baseline_snapshot,
        python_load_snapshot: options.python_load_snapshot.clone().into(),
        python_snapshot_dir: options.python_snapshot_dir.clone().into(),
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

/// The texts of `list`, a list of the config's, as their bytes, whether or not they are UTF-8.
// TODO(cleanup): Bytes keep a config whose autogate or V8 flag is not UTF-8 working as it did
// when C++ read the config. Read them as `String`s and return an error for such a config instead.
fn texts(list: capnp::Result<capnp::text_list::Reader<'_>>) -> Result<Vec<ffi::ConfigText>> {
    let list = list.map_err(capnp_error)?;
    list.iter()
        .map(|text| {
            let bytes = text.map_err(capnp_error)?.as_bytes().to_vec();
            Ok(ffi::ConfigText { bytes })
        })
        .collect()
}

#[cfg(test)]
#[path = "process-test.rs"]
mod tests;
