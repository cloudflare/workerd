// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A test main for Rust test binaries that must set up process state on the main thread before
//! any test runs, which libtest's generated `main` gives no way to do.
//!
//! V8 is the case in point. When its platform starts, it allocates a memory protection key and
//! only the starting thread, and the threads that thread starts, may read the memory tagged with
//! it. Under the address sanitizer, the leak check at exit runs on the main thread and reads V8's
//! pages. If V8 started on a libtest test thread, the check faults. With this main, V8 starts on
//! the main thread, as it does in `kj_test` and in `workerd` itself.
//!
//! A test binary built with `wd_rust_test(main_thread_setup = True)` declares its tests with
//! [`tests!`] in each module that has some, and its `main` with [`main!`]:
//!
//! ```ignore
//! wd_test_main::main!(setup = harness::start_process; harness::tests, http);
//! ```
//!
//! The binary takes the libtest options that `//build/rust/test_sharder` and developers use:
//! filters, `--exact`, `--skip`, `--list` with `--format=terse`, `--ignored` and
//! `--include-ignored`. The options that only shape libtest's own running (`--nocapture`,
//! `--test-threads`, `--color` and others) are accepted and have no effect. Each test runs on a
//! thread of its own, named after the test, one at a time, in name order; the output, and exit
//! status 101 on a failure, are libtest's.

use std::io::Write;
use std::process::ExitCode;
use std::time::Instant;

/// A test of the binary.
pub struct Test {
    /// `module_path!()` of the test's module.
    module: &'static str,
    function: &'static str,
    body: fn(),
}

impl Test {
    #[doc(hidden)]
    #[must_use]
    pub const fn new(module: &'static str, function: &'static str, body: fn()) -> Self {
        Self {
            module,
            function,
            body,
        }
    }

    /// The test's name as libtest gives it: its path within the crate.
    fn name(&self) -> String {
        match self.module.split_once("::") {
            Some((_crate, module)) => format!("{module}::{}", self.function),
            None => self.function.to_owned(),
        }
    }
}

/// Declares the module's tests, the functions named, as `TESTS` for [`main!`]. A test function
/// takes nothing, returns nothing, and fails by panicking.
///
/// A test function that is not named here is dead code, which the lint build rejects, and so is
/// a module whose `TESTS` [`main!`] does not name.
#[macro_export]
macro_rules! tests {
    ($($test:ident),* $(,)?) => {
        /// The module's tests, for the crate's `wd_test_main::main!`.
        pub(crate) const TESTS: &[$crate::Test] =
            &[$($crate::Test::new(::std::module_path!(), ::std::stringify!($test), $test)),*];
    };
}

/// Defines the binary's `main`: runs `setup` on the main thread, then the tests of each module
/// named, which declared them with [`tests!`].
#[macro_export]
macro_rules! main {
    (setup = $setup:expr; $($($module:ident)::+),+ $(,)?) => {
        fn main() -> ::std::process::ExitCode {
            $crate::run($setup, &[$($($module::)+TESTS),+])
        }
    };
}

/// Runs the tests that the command line selects, as libtest does, after `setup`. Use [`main!`].
pub fn run(setup: impl FnOnce(), groups: &[&[Test]]) -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let code = run_with(&args, setup, groups, &mut std::io::stdout());
    ExitCode::from(code)
}

/// What the command line asks for.
#[derive(Debug, Default, PartialEq, Eq)]
struct Options {
    mode: Mode,
    terse: bool,
    exact: bool,
    /// Only the ignored tests, of which there are none.
    ignored: bool,
    filters: Vec<String>,
    skips: Vec<String>,
}

/// What the binary does.
#[derive(Debug, Default, PartialEq, Eq)]
enum Mode {
    #[default]
    Run,
    List,
    Help,
}

/// libtest's options that take a value, as `--name value` or `--name=value`, and have no effect
/// here.
const IGNORED_WITH_VALUE: &[&str] = &["--test-threads", "--color", "--logfile", "-Z"];
/// libtest's flags that have no effect here.
const IGNORED_FLAGS: &[&str] = &[
    "--nocapture",
    "--no-capture",
    "--show-output",
    "--include-ignored",
    "--test",
    "--quiet",
    "-q",
    "--force-run-in-process",
    "--fail-fast",
    "--report-time",
    "--ensure-time",
    "--shuffle",
];

fn parse_options(args: &[String]) -> Result<Options, String> {
    let mut options = Options::default();
    let mut args = args.iter();
    while let Some(arg) = args.next() {
        let (flag, inline) = match arg.split_once('=') {
            Some((flag, value)) if flag.starts_with('-') => (flag, Some(value.to_owned())),
            _ => (arg.as_str(), None),
        };
        let mut value = || match inline.clone() {
            Some(value) => Ok(value),
            None => args
                .next()
                .cloned()
                .ok_or_else(|| format!("Argument to option '{flag}' missing")),
        };
        match flag {
            "--list" => options.mode = Mode::List,
            "--exact" => options.exact = true,
            "--ignored" => options.ignored = true,
            "-h" | "--help" => options.mode = Mode::Help,
            "--skip" => options.skips.push(value()?),
            "--format" => match value()?.as_str() {
                "terse" => options.terse = true,
                "pretty" => options.terse = false,
                other => {
                    return Err(format!(
                        "argument for --format must be pretty or terse (was {other})"
                    ));
                }
            },
            "--bench" => return Err("benchmarks are not supported".to_owned()),
            flag if IGNORED_WITH_VALUE.contains(&flag) => drop(value()?),
            flag if IGNORED_FLAGS.contains(&flag) => {}
            flag if flag.starts_with('-') => return Err(format!("Unrecognized option: '{flag}'")),
            filter => options.filters.push(filter.to_owned()),
        }
    }
    Ok(options)
}

impl Options {
    fn matches(&self, pattern: &str, name: &str) -> bool {
        if self.exact {
            name == pattern
        } else {
            name.contains(pattern)
        }
    }

    fn selects(&self, name: &str) -> bool {
        !self.ignored
            && (self.filters.is_empty() || self.filters.iter().any(|f| self.matches(f, name)))
            && !self.skips.iter().any(|skip| self.matches(skip, name))
    }
}

const USAGE: &str = "Usage: [OPTIONS] [FILTERS...]

Options:
        --list          List all tests
        --format pretty|terse
                        Format of the list
        --exact         Exactly match filters rather than by substring
        --skip FILTER   Skip tests whose names contain FILTER (this flag can be used multiple
                        times)
        --ignored       Run only ignored tests (there are none)
    -h, --help          Display this message

The tests run one at a time, each on a thread of its own, after the binary's setup has run on the
main thread. libtest's other options are accepted and have no effect.
";

fn run_with(args: &[String], setup: impl FnOnce(), groups: &[&[Test]], out: &mut dyn Write) -> u8 {
    let options = match parse_options(args) {
        Ok(options) => options,
        Err(message) => {
            eprintln!("error: {message}");
            return 101;
        }
    };
    if options.mode == Mode::Help {
        drop(write!(out, "{USAGE}"));
        return 0;
    }
    let mut tests: Vec<(String, fn())> = groups
        .iter()
        .flat_map(|group| group.iter())
        .map(|test| (test.name(), test.body))
        .collect();
    tests.sort_by(|a, b| a.0.cmp(&b.0));
    if let Some(pair) = tests.windows(2).find(|pair| pair[0].0 == pair[1].0) {
        eprintln!("error: two tests are named {}", pair[0].0);
        return 101;
    }
    let total = tests.len();
    tests.retain(|(name, _)| options.selects(name));

    if options.mode == Mode::List {
        for (name, _) in &tests {
            drop(writeln!(out, "{name}: test"));
        }
        if !options.terse {
            let count = tests.len();
            drop(writeln!(
                out,
                "\n{count} {}, 0 benchmarks",
                plural(count, "test")
            ));
        }
        return 0;
    }

    let started = Instant::now();
    if !tests.is_empty() {
        setup();
    }
    let count = tests.len();
    drop(writeln!(out, "\nrunning {count} {}", plural(count, "test")));
    let mut failures: Vec<String> = Vec::new();
    for (name, body) in tests {
        drop(write!(out, "test {name} ... "));
        drop(out.flush());
        let passed = std::thread::Builder::new()
            .name(name.clone())
            .spawn(body)
            .is_ok_and(|thread| thread.join().is_ok());
        drop(writeln!(out, "{}", if passed { "ok" } else { "FAILED" }));
        if !passed {
            failures.push(name);
        }
    }

    if !failures.is_empty() {
        drop(writeln!(out, "\nfailures:"));
        for name in &failures {
            drop(writeln!(out, "    {name}"));
        }
    }
    let failed = failures.len();
    drop(writeln!(
        out,
        "\ntest result: {}. {} passed; {failed} failed; 0 ignored; 0 measured; {} filtered out; \
         finished in {:.2}s\n",
        if failed == 0 { "ok" } else { "FAILED" },
        count - failed,
        total - count,
        started.elapsed().as_secs_f64(),
    ));
    drop(out.flush());
    if failed == 0 { 0 } else { 101 }
}

fn plural(count: usize, noun: &str) -> String {
    if count == 1 {
        noun.to_owned()
    } else {
        format!("{noun}s")
    }
}

#[cfg(test)]
#[path = "lib-test.rs"]
mod tests;
