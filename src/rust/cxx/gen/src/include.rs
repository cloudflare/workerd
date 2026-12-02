use std::ops::Deref;
use std::ops::DerefMut;

use syntax::IncludeKind;
use syntax::{self};

use crate::out::Content;
use crate::out::OutFile;

/// The complete contents of the "rust/cxx.h" header, which every generated file includes.
pub static HEADER: &str = include_str!("../../include/cxx.h");

/// A header to #include.
///
/// The cxxbridge tool does not parse or even require the given paths to exist;
/// they simply go into the generated C++ code as #include lines.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Include {
    /// The header's path, not including the enclosing quotation marks or angle
    /// brackets.
    pub path: String,
    /// Whether to emit `#include "path"` or `#include <path>`.
    pub kind: IncludeKind,
}

/// The includes of a generated file: the bridge's own `include!`s, and the headers its
/// generated code needs beyond "rust/cxx.h", which every generated file includes.
///
/// The standard headers that "rust/cxx.h" already includes aren't tracked.
/// The flags are for the headers that only some bridges need: the heavier standard headers, and
/// the kj-rs and JSG headers, which also need dependencies that not every bridge has.
#[derive(Default, PartialEq)]
pub struct Includes<'a> {
    pub custom: Vec<Include>,
    pub functional: bool,
    pub memory: bool,
    pub vector: bool,
    pub content: Content<'a>,
    pub kj_date: bool,
    pub kj_rs: bool,
    pub jsg: bool,
}

impl Includes<'_> {
    pub fn new() -> Self {
        Includes::default()
    }

    pub fn insert(&mut self, include: impl Into<Include>) {
        self.custom.push(include.into());
    }
}

pub fn write(out: &mut OutFile) {
    let header = out.header;
    let include = &mut out.include;
    let out = &mut include.content;

    if header {
        writeln!(out, "#pragma once");
    }

    for include in &include.custom {
        match include.kind {
            IncludeKind::Quoted => {
                writeln!(out, "#include \"{}\"", include.path.escape_default());
            }
            IncludeKind::Bracketed => {
                writeln!(out, "#include <{}>", include.path);
            }
        }
    }

    let Includes {
        custom: _,
        functional,
        memory,
        vector,
        kj_date,
        kj_rs,
        jsg,
        content: _,
    } = *include;

    if functional {
        writeln!(out, "#include <functional>");
    }
    if memory {
        writeln!(out, "#include <memory>");
    }
    if vector {
        writeln!(out, "#include <vector>");
    }
    if kj_date {
        writeln!(out, "#include \"kj-rs/date.h\"");
    }
    if kj_rs {
        writeln!(out, "#include \"kj-rs/kj-rs.h\"");
    }
    if jsg {
        writeln!(out, "#include <workerd/jsg/jsg.h>");
    }
    writeln!(out, "#include \"rust/cxx.h\"");
}

impl<'i> Extend<&'i Include> for Includes<'_> {
    fn extend<I: IntoIterator<Item = &'i Include>>(&mut self, iter: I) {
        self.custom.extend(iter.into_iter().cloned());
    }
}

impl From<&syntax::Include> for Include {
    fn from(include: &syntax::Include) -> Self {
        Self {
            path: include.path.clone(),
            kind: include.kind,
        }
    }
}

impl<'a> Deref for Includes<'a> {
    type Target = Content<'a>;

    fn deref(&self) -> &Self::Target {
        &self.content
    }
}

impl DerefMut for Includes<'_> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        &mut self.content
    }
}
