// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;

use super::Options;
use super::Test;
use super::parse_options;
use super::run_with;

fn passes() {}

fn fails() {
    panic!("this test fails");
}

const GROUP: &[Test] = &[
    Test::new("krate::b", "two", passes),
    Test::new("krate::a", "one", passes),
    Test::new("krate::a", "three", passes),
];

fn args(args: &[&str]) -> Vec<String> {
    args.iter().map(|&arg| arg.to_owned()).collect()
}

/// The output and exit status of the binary with `args`, and whether its setup ran.
fn run(args_: &[&str], groups: &[&[Test]]) -> (String, u8, bool) {
    let set_up = Cell::new(false);
    let mut out = Vec::new();
    let code = run_with(&args(args_), || set_up.set(true), groups, &mut out);
    (String::from_utf8(out).expect("the output is UTF-8"), code, set_up.get())
}

#[test]
fn names_are_paths_within_the_crate() {
    assert_eq!(Test::new("krate::a::b", "f", passes).name(), "a::b::f");
    assert_eq!(Test::new("krate", "f", passes).name(), "f");
}

#[test]
fn a_terse_list_is_what_the_sharder_reads() {
    let (out, code, set_up) = run(&["--list", "--format=terse"], &[GROUP]);
    assert_eq!(out, "a::one: test\na::three: test\nb::two: test\n");
    assert_eq!(code, 0);
    assert!(!set_up, "listing doesn't set up");
}

#[test]
fn a_pretty_list_counts_the_tests() {
    let (out, _, _) = run(&["--list", "one"], &[GROUP]);
    assert_eq!(out, "a::one: test\n\n1 test, 0 benchmarks\n");
}

#[test]
fn filters_match_substrings_or_exactly() {
    let selected = |args_: &[&str]| {
        let (out, _, _) = run(&[args_, &["--list", "--format", "terse"]].concat(), &[GROUP]);
        out
    };
    assert_eq!(selected(&["a::"]), "a::one: test\na::three: test\n");
    assert_eq!(selected(&["--exact", "a::one", "b::two"]), "a::one: test\nb::two: test\n");
    assert_eq!(selected(&["--exact", "a::"]), "");
    assert_eq!(selected(&["--skip", "one"]), "a::three: test\nb::two: test\n");
    assert_eq!(selected(&["--ignored"]), "");
}

#[test]
fn libtest_options_without_effect_are_accepted() {
    let options = parse_options(&args(&[
        "--nocapture",
        "--test-threads",
        "1",
        "--color=never",
        "-q",
        "x",
    ]))
    .expect("the options parse");
    assert_eq!(
        options,
        Options {
            filters: vec!["x".to_owned()],
            ..Options::default()
        }
    );
}

#[test]
fn unknown_options_are_errors() {
    let (_, code, _) = run(&["--frobnicate"], &[GROUP]);
    assert_eq!(code, 101);
    let (_, code, _) = run(&["--skip"], &[GROUP]);
    assert_eq!(code, 101);
}

#[test]
fn a_run_reports_as_libtest_does() {
    let (out, code, set_up) = run(&["--exact", "a::one", "b::two"], &[GROUP]);
    assert!(set_up);
    assert_eq!(code, 0);
    assert!(
        out.starts_with(
            "\nrunning 2 tests\ntest a::one ... ok\ntest b::two ... ok\n\ntest result: ok. 2 \
             passed; 0 failed; 0 ignored; 0 measured; 1 filtered out; finished in "
        ),
        "{out}"
    );
}

#[test]
fn a_failure_fails_the_run_and_the_others_still_run() {
    const FAILING: &[Test] = &[
        Test::new("krate", "a_fails", fails),
        Test::new("krate", "b_passes", passes),
    ];
    let (out, code, _) = run(&[], &[FAILING]);
    assert_eq!(code, 101);
    assert!(
        out.starts_with(
            "\nrunning 2 tests\ntest a_fails ... FAILED\ntest b_passes ... ok\n\nfailures:\n    \
             a_fails\n\ntest result: FAILED. 1 passed; 1 failed;"
        ),
        "{out}"
    );
}

#[test]
fn tests_run_on_threads_named_after_them() {
    fn named() {
        assert_eq!(std::thread::current().name(), Some("named"));
    }
    let (_, code, _) = run(&[], &[&[Test::new("krate", "named", named)]]);
    assert_eq!(code, 0);
}

#[test]
fn nothing_selected_skips_the_setup() {
    let (out, code, set_up) = run(&["nothing"], &[GROUP]);
    assert_eq!(code, 0);
    assert!(!set_up);
    assert!(out.starts_with("\nrunning 0 tests\n"), "{out}");
}

#[test]
fn duplicate_names_are_errors() {
    let (_, code, _) = run(&[], &[GROUP, GROUP]);
    assert_eq!(code, 101);
}
