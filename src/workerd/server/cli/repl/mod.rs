// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `workerd repl`: evaluates JavaScript typed at a console, in an environment whose `workerd`
//! global loads configs and calls their services (an experimental tool for developing workerd).
//!
//! Two threads share the work. The main thread runs the event loop and the session
//! (environment.rs), which owns V8 and the loaded configs' servers. The `workerd` global is api.rs.
//! The console thread (console.rs) blocks reading input and sends each finished input to the
//! session ([`session`]), so the event loop keeps running -- timers, `waitUntil()`, the loaded
//! servers -- while the console waits for the next line. Piped in without `--interactive`, the
//! input is one script instead, which the console reads to its end. What decides whether an input
//! is finished, and how an input or a script that awaits compiles, is in input.rs. On a terminal,
//! the console keeps the lines typed in the history file (history.rs). On Unix, Ctrl+C abandons an
//! input that awaits (interrupt.rs).

mod api;
mod console;
#[cfg_attr(
    not(unix),
    expect(dead_code, reason = "the console edits lines only on Unix terminals")
)]
mod editor;
mod environment;
#[cfg_attr(
    not(unix),
    expect(
        dead_code,
        reason = "the console saves history only when editing on a Unix terminal"
    )
)]
mod history;
mod input;
#[cfg(unix)]
mod interrupt;
mod local_event_loop;
mod server;
mod session;
#[cfg(unix)]
mod terminal;
mod worker;

use std::io::IsTerminal;

use tokio::sync::mpsc;
use workerd_server::bridge::ffi as server_ffi;
use workerd_server::entry;

use crate::args::ReplArgs;

/// Runs the REPL until its input ends; the exit status, 1 if an input failed, something failed in
/// the background, or the session did.
pub fn run(verbose: bool, args: ReplArgs) -> workerd_server::Result<i32> {
    // Before the REPL starts any thread, each of which blocks the signals then.
    #[cfg(unix)]
    interrupt::take_signals();
    let first_input = args
        .config_file
        .as_deref()
        .map(|path| load_config_input(path, args.const_name.as_deref()));
    let reading = if args.interactive || std::io::stdin().is_terminal() {
        console::Reading::Lines
    } else {
        console::Reading::Script
    };
    let (autogates, v8_flags) = (args.autogates, args.v8_flags);
    let options = environment::Options {
        // An empty `--compat-date=` means today's, as no flag does.
        compat_date: args.compat_date.filter(|date| !date.is_empty()),
        compat_flags: args.compat_flags,
        experimental: args.experimental,
        colors: std::io::stdout().is_terminal() && std::env::var_os("NO_COLOR").is_none(),
    };
    entry::without_config(verbose, move || {
        #[cfg(unix)]
        interrupt::keep_ignoring();
        let mut runtime = kj_rs_tokio::Runtime::new()?;
        // Dropped before the runtime, once the session and its factories are gone, as `workerd
        // serve` drops it.
        let autogates = match autogate_config_names(autogates) {
            Ok(autogates) => autogates,
            Err(message) => {
                eprintln!("{message}");
                return Ok(exit(1));
            }
        };
        let process = match server_ffi::process_start(&process_options(autogates, v8_flags)) {
            Ok(process) => process,
            Err(error) => {
                eprintln!("{}", error.what());
                return Ok(exit(1));
            }
        };
        let registry = server::ServerRegistry::new(
            Box::new(session::CliLoader {
                features: if options.experimental {
                    session::Features::Experimental
                } else {
                    session::Features::Stable
                },
            }),
            None,
        );
        let session =
            match environment::Session::new(&mut runtime, process.clone(), options, registry) {
                Ok(session) => session,
                Err(error) => {
                    eprintln!("{}", error.description());
                    return Ok(exit(1));
                }
            };
        let (requests, received) = mpsc::unbounded_channel();
        let console = std::thread::Builder::new()
            .name("repl-console".to_owned())
            .spawn(move || console::run(requests, first_input, reading))
            .map_err(|error| {
                cxx::KjError::new(
                    cxx::KjExceptionType::Failed,
                    format!("starting the console: {error}"),
                )
            })?;
        let serving = session::serve(session, received, args.input_timeout);
        let code = match runtime.block_on(serving) {
            Ok(Ok(failed_in_background)) => {
                // The session ended because the console did. A console that panicked failed.
                let failed = console.join().unwrap_or(true);
                i32::from(failed || failed_in_background)
            }
            Ok(Err(error)) | Err(error) => {
                eprintln!("*** Uncaught exception ***\n{}", error.description());
                1
            }
        };
        let code = exit(code);
        drop(process);
        drop(runtime);
        Ok(code)
    })
}

/// `names`, each a gate's kebab-case name as `--autogate` takes it, as the process takes them:
/// `workerd-autogate-<name>`. An error, listing the gates, if one names no gate, which the
/// process would ignore.
fn autogate_config_names(names: Vec<String>) -> Result<Vec<String>, String> {
    let keys = server_ffi::autogate_keys();
    names
        .into_iter()
        .map(|name| {
            if keys.contains(&name) {
                Ok(format!("workerd-autogate-{name}"))
            } else {
                Err(format!(
                    "No such autogate: {name}. The autogates are: {}",
                    keys.join(", ")
                ))
            }
        })
        .collect()
}

/// What the process starts with: `autogates`, `--autogate`'s gates as the process names them
/// ([`autogate_config_names`]), and `--v8-flag`'s flags.
fn process_options(autogates: Vec<String>, v8_flags: Vec<String>) -> server_ffi::ProcessOptions {
    let text = |text: String| server_ffi::ConfigText {
        bytes: text.into_bytes(),
    };
    server_ffi::ProcessOptions {
        perfetto_trace_path: None.into(),
        perfetto_trace_categories: None.into(),
        async_trace_path: None.into(),
        autogates: autogates.into_iter().map(text).collect(),
        v8_flags: v8_flags.into_iter().map(text).collect(),
        all_autogates: false,
        info_logging: false,
        predictable: false,
        gc_stress: false,
        bench_mode: false,
        v8_background_threads: workerd_server::multithread::default_v8_background_threads(),
    }
}

/// The input that loads the command line's config into the global `s`.
fn load_config_input(path: &str, const_name: Option<&str>) -> String {
    // A JSON string is a JavaScript string literal.
    let quote = |text: &str| serde_json::Value::from(text).to_string();
    match const_name {
        Some(name) => format!(
            "s = await workerd.loadConfig({}, {{ constName: {} }})",
            quote(path),
            quote(name)
        ),
        None => format!("s = await workerd.loadConfig({})", quote(path)),
    }
}

/// Ends the process with `code` at once, as `workerd serve` does, unless `KJ_CLEAN_SHUTDOWN` asks
/// for everything to be destroyed first; then `code`.
fn exit(code: i32) -> i32 {
    if std::env::var_os("KJ_CLEAN_SHUTDOWN").is_none() {
        server_ffi::cli_exit(code);
    }
    code
}

#[cfg(test)]
#[path = "mod-test.rs"]
mod tests;
