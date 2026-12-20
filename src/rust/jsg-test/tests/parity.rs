// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The parity suite: checks that Rust JSG converts JavaScript values as C++ JSG does.
//!
//! `parity/corpus.js` lists values that a conversion might treat differently in C++ and in Rust.
//! A suite is a file of subjects, each a C++ JSG or Rust JSG conversion of one kind, and a golden
//! file that records, per kind, what C++ JSG does with each value. Every subject must match it,
//! except where the golden file's `[divergences]` section lists a difference for a Rust subject;
//! such a difference must still occur, so a fix fails the suite until its line is removed.
//!
//! While C++ JSG has a conversion, its C++ subjects keep the golden file true to it. Once C++ JSG
//! loses the conversion, its subjects go, and the golden file remains what Rust is held to.
//!
//! On failure the message lists every subject's outcomes in the golden file's format, so a new
//! corpus value or a change to C++ JSG is recorded by copying the lines of a C++ subject.

use std::fmt::Write;

use super::cpp_interop::new_cpp;
use crate::Harness;
use crate::cpp_interop::ParityRustProbe;
use crate::cpp_interop::ffi;

const CORPUS: &str = include_str!("../parity/corpus.js");
const RUNNER: &str = include_str!("../parity/runner.js");

struct Suite {
    name: &'static str,
    subjects: &'static str,
    golden: &'static str,
}

/// The side whose subjects define the golden file.
const CPP: &str = "cpp";
const RUST: &str = "rust";

/// Declares the suite `parity/<name>.js` with `parity/<name>.golden`, and its two tests: one
/// that holds the C++ subjects to the golden file, and one that holds the Rust subjects to it.
macro_rules! parity_suite {
    ($name:ident, $cpp_test:ident, $rust_test:ident) => {
        mod $name {
            pub(super) const SUITE: super::Suite = super::Suite {
                name: stringify!($name),
                subjects: include_str!(concat!("../parity/", stringify!($name), ".js")),
                golden: include_str!(concat!("../parity/", stringify!($name), ".golden")),
            };
        }

        #[test]
        fn $cpp_test() {
            check(&$name::SUITE, CPP);
        }

        #[test]
        fn $rust_test() {
            check(&$name::SUITE, RUST);
        }
    };
}

parity_suite!(
    resources,
    cpp_jsg_unwraps_resources_as_recorded,
    rust_jsg_unwraps_resources_as_cpp_jsg_does
);
parity_suite!(
    unions,
    cpp_jsg_converts_unions_as_recorded,
    rust_jsg_converts_unions_as_cpp_jsg_does
);
parity_suite!(
    arrays,
    cpp_jsg_converts_arrays_as_recorded,
    rust_jsg_converts_arrays_as_cpp_jsg_does
);
parity_suite!(
    strings,
    cpp_jsg_converts_strings_as_recorded,
    rust_jsg_converts_strings_as_cpp_jsg_does
);
parity_suite!(
    functions,
    cpp_jsg_converts_functions_as_recorded,
    rust_jsg_converts_functions_as_cpp_jsg_does
);
parity_suite!(
    structs,
    cpp_jsg_converts_structs_as_recorded,
    rust_jsg_converts_structs_as_cpp_jsg_does
);

struct Subject {
    name: String,
    side: String,
    section: String,
    outcomes: Vec<(String, String)>,
}

struct Divergence {
    subject: String,
    id: String,
    outcome: String,
}

#[derive(Default)]
struct Golden {
    sections: Vec<(String, Vec<(String, String)>)>,
    divergences: Vec<Divergence>,
}

impl Golden {
    fn parse(text: &str) -> Self {
        let mut golden = Self::default();
        let mut in_divergences = false;
        for line in text.lines() {
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            if let Some(name) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
                in_divergences = name == "divergences";
                if !in_divergences {
                    assert!(golden.section(name).is_none(), "[{name}] occurs twice");
                    golden.sections.push((name.to_owned(), Vec::new()));
                }
                continue;
            }
            let fields: Vec<&str> = line.split('\t').collect();
            if in_divergences {
                let [subject, id, outcome] = fields[..] else {
                    panic!("a divergence needs a subject, a value id and an outcome: {line:?}");
                };
                assert!(
                    golden.divergence(subject, id).is_none(),
                    "[divergences] lists `{id}` for `{subject}` twice"
                );
                golden.divergences.push(Divergence {
                    subject: subject.to_owned(),
                    id: id.to_owned(),
                    outcome: outcome.to_owned(),
                });
            } else {
                let [id, outcome] = fields[..] else {
                    panic!("a golden line needs a value id and an outcome: {line:?}");
                };
                let (section, lines) = golden
                    .sections
                    .last_mut()
                    .unwrap_or_else(|| panic!("a golden line before any section: {line:?}"));
                assert!(
                    lookup(lines, id).is_none(),
                    "[{section}] has two lines for `{id}`"
                );
                lines.push((id.to_owned(), outcome.to_owned()));
            }
        }
        golden
    }

    fn section(&self, name: &str) -> Option<&[(String, String)]> {
        self.sections
            .iter()
            .find(|(section, _)| section == name)
            .map(|(_, lines)| lines.as_slice())
    }

    fn divergence(&self, subject: &str, id: &str) -> Option<&str> {
        self.divergences
            .iter()
            .find(|d| d.subject == subject && d.id == id)
            .map(|d| d.outcome.as_str())
    }
}

fn lookup<'a>(lines: &'a [(String, String)], id: &str) -> Option<&'a str> {
    lines
        .iter()
        .find(|(line_id, _)| line_id == id)
        .map(|(_, outcome)| outcome.as_str())
}

/// The expression a `parity/*.js` file holds, without the `;` the formatter ends it with, so it
/// can be put in parentheses.
fn expression(source: &str) -> &str {
    source.trim_end().trim_end_matches(';')
}

/// Runs every subject of `suite` on every corpus value.
fn run(suite: &Suite) -> Vec<Subject> {
    let mut json = String::new();
    Harness::new().run_in_context(|lock, ctx| {
        // SAFETY: the constructor is called with the lock's isolate, in its scope.
        let cpp_probe = new_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_parity_probe_new(isolate)
        });
        ctx.set_global(lock, "cppProbe", cpp_probe);
        let rust_probe = jsg::Rc::new(lock, ParityRustProbe);
        ctx.set_global(lock, "rustProbe", rust_probe);
        let code = format!(
            "({})({}, {})",
            expression(RUNNER),
            expression(CORPUS),
            expression(suite.subjects)
        );
        json = ctx.eval(lock, &code).unwrap();
        Ok(())
    });
    let json: serde_json::Value = serde_json::from_str(&json).unwrap();
    let text = |value: &serde_json::Value| value.as_str().unwrap().to_owned();
    json.as_array()
        .unwrap()
        .iter()
        .map(|subject| Subject {
            name: text(&subject["name"]),
            side: text(&subject["side"]),
            section: text(&subject["section"]),
            outcomes: subject["outcomes"]
                .as_array()
                .unwrap()
                .iter()
                .map(|pair| (text(&pair[0]), text(&pair[1])))
                .collect(),
        })
        .collect()
}

/// A problem with a line of `[divergences]` that no outcome reveals: it must name a Rust subject
/// and a value of the corpus, and list an outcome other than the golden one. Whether the subject
/// still diverges so is checked with its outcomes.
fn check_divergence(
    golden: &Golden,
    subjects: &[Subject],
    divergence: &Divergence,
) -> Option<String> {
    let Some(subject) = subjects.iter().find(|s| s.name == divergence.subject) else {
        return Some(format!(
            "[divergences] names `{}`, which is not a subject",
            divergence.subject
        ));
    };
    if subject.side == CPP {
        return Some(format!(
            "[divergences] lists `{}`, a C++ subject: C++ subjects define the golden file",
            subject.name
        ));
    }
    if !subject.outcomes.iter().any(|(id, _)| *id == divergence.id) {
        return Some(format!(
            "[divergences] lists `{}` for `{}`, which is not in the corpus",
            divergence.id, subject.name
        ));
    }
    let recorded = golden
        .section(&subject.section)
        .and_then(|lines| lookup(lines, &divergence.id));
    if recorded == Some(divergence.outcome.as_str()) {
        return Some(format!(
            "[divergences] lists the golden outcome of `{}` for `{}`, so it is no divergence: \
             remove the line",
            divergence.id, subject.name
        ));
    }
    None
}

/// Checks the subjects of `side` against the golden file of `suite`, and panics with every
/// difference found.
fn check(suite: &Suite, side: &str) {
    let golden = Golden::parse(suite.golden);
    let subjects = run(suite);
    let mut problems = Vec::new();

    for divergence in &golden.divergences {
        if let Some(problem) = check_divergence(&golden, &subjects, divergence) {
            problems.push(problem);
        }
    }

    for (section, _) in &golden.sections {
        if !subjects.iter().any(|s| s.section == *section) {
            problems.push(format!("[{section}] is the section of no subject"));
        }
    }

    let mine: Vec<&Subject> = subjects.iter().filter(|s| s.side == side).collect();
    assert!(!mine.is_empty(), "{} has no {side} subjects", suite.name);
    let mut record = String::new();
    for subject in mine {
        let Some(expected) = golden.section(&subject.section) else {
            problems.push(format!(
                "{}: the golden file has no [{}]",
                subject.name, subject.section
            ));
            continue;
        };
        writeln!(record, "\n{} [{}]:", subject.name, subject.section).unwrap();
        for (id, actual) in &subject.outcomes {
            writeln!(record, "{id}\t{actual}").unwrap();
            let Some(recorded) = lookup(expected, id) else {
                problems.push(format!(
                    "{}: [{}] has no line for `{id}`",
                    subject.name, subject.section
                ));
                continue;
            };
            match golden.divergence(&subject.name, id) {
                None if recorded != actual => problems.push(format!(
                    "{}: `{id}`\n    C++ JSG (golden): {recorded}\n    this subject:     {actual}",
                    subject.name
                )),
                Some(listed) if listed != actual => problems.push(format!(
                    "{}: `{id}` no longer diverges as [divergences] says{}\n    listed: \
                     {listed}\n    now:    {actual}",
                    subject.name,
                    if recorded == actual {
                        "; it matches C++ JSG now, so remove the line"
                    } else {
                        ""
                    },
                )),
                _ => {}
            }
        }
        for (id, _) in expected {
            if !subject
                .outcomes
                .iter()
                .any(|(outcome_id, _)| outcome_id == id)
            {
                problems.push(format!(
                    "[{}] has a line for `{id}`, which is not in the corpus",
                    subject.section
                ));
            }
        }
    }

    assert!(
        problems.is_empty(),
        "{} problems in parity/{}.golden:\n\n{}\n\nOutcomes, in the golden file's format:\n{record}",
        problems.len(),
        suite.name,
        problems.join("\n"),
    );
}
