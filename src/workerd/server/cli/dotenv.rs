// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `.env` files for `--env-file`, parsed and expanded as wrangler reads them (workers-sdk
//! ca55031d). [`parse`] is dotenv 16.3.1's `parse()` and [`expand`] is dotenv-expand 12.0.2's
//! `expand()`, both `lib/main.js`, the versions wrangler bundles. Not ported: dotenv's
//! `DOTENV_KEY` vault, and two accidents of dotenv-expand's JavaScript: `$&`, `$$` and the like in
//! a substituted value (`String.prototype.replace`), and an expression without an operator split
//! on the string `"null"` (`split(null)`).
//!
//! As wrangler does, the files are used twice: [`load_into_process`] adds them to this process's
//! environment (`wrangler/src/index.ts`), and a wrangler config's Worker gets them as string
//! bindings, expanded without the environment (`wrangler/src/dev/dev-vars.ts`).

#![allow(
    unsafe_code,
    reason = "std::env::set_var, which is safe while no other thread runs"
)]

use std::collections::HashSet;
use std::ffi::OsString;
use std::fs;
use std::path::PathBuf;
use std::sync::LazyLock;
use std::sync::OnceLock;

use regex::Regex;

/// JavaScript's `\s`, which `String.prototype.trim` also removes.
const JS_SPACE: &str = concat!(
    r"[\t\n\x0B\x0C\r \x{A0}\x{1680}\x{2000}-\x{200A}",
    r"\x{2028}\x{2029}\x{202F}\x{205F}\x{3000}\x{FEFF}]",
);

/// dotenv's `LINE`, with JavaScript's `\s`, `\w` and `.`.
static LINE: LazyLock<Regex> = LazyLock::new(|| {
    let line = concat!(
        r"(?m)^\s*(?:export\s+)?([A-Za-z0-9_.-]+)(?:\s*=\s*?|:\s+?)",
        r#"(\s*'(?:\\'|[^'])*'|\s*"(?:\\"|[^"])*"|\s*`(?:\\`|[^`])*`|[^#\r\n]+)?"#,
        r"\s*(?:#[^\n\r\x{2028}\x{2029}]*)?$",
    );
    regex(&line.replace(r"\s", JS_SPACE))
});

/// dotenv-expand's reference, `(?<!\\)\${([^{}]+)}|(?<!\\)\$([A-Za-z_][A-Za-z0-9_]*)`, with the
/// look-behind as a character before it.
static REFERENCE: LazyLock<Regex> =
    LazyLock::new(|| regex(r"(?:^|[^\\])(\$\{([^{}]+)\}|\$([A-Za-z_][A-Za-z0-9_]*))"));

static OPERATOR: LazyLock<Regex> = LazyLock::new(|| regex(r":\+|\+|:-|-"));

#[expect(
    clippy::unwrap_used,
    reason = "a constant pattern, which the tests compile"
)]
fn regex(pattern: &str) -> Regex {
    Regex::new(pattern).unwrap()
}

/// Variables in the order each name first appeared, as in a JavaScript object.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct Vars(pub Vec<(String, String)>);

impl Vars {
    fn get(&self, key: &str) -> Option<&str> {
        self.0
            .iter()
            .find(|(k, _)| k == key)
            .map(|(_, v)| v.as_str())
    }

    fn set(&mut self, key: &str, value: String) {
        match self.0.iter_mut().find(|(k, _)| k == key) {
            Some((_, v)) => *v = value,
            None => self.0.push((key.to_owned(), value)),
        }
    }
}

const fn is_js_space(c: char) -> bool {
    matches!(
        c,
        '\t' | '\n' | '\x0B' | '\x0C' | '\r' | ' ' | '\u{A0}' | '\u{1680}'
    ) || matches!(c, '\u{2000}'..='\u{200A}')
        || matches!(
            c,
            '\u{2028}' | '\u{2029}' | '\u{202F}' | '\u{205F}' | '\u{3000}' | '\u{FEFF}'
        )
}

/// dotenv's `parse()`: the variables of a `.env` file.
pub fn parse(src: &str) -> Vars {
    let src = src.replace("\r\n", "\n").replace('\r', "\n");
    let mut vars = Vars::default();
    for c in LINE.captures_iter(&src) {
        let value = c
            .get(2)
            .map_or("", |m| m.as_str())
            .trim_matches(is_js_space);
        let quoted =
            value.len() > 1 && value.starts_with(['\'', '"', '`']) && value.ends_with(&value[..1]);
        let mut stripped = if quoted {
            &value[1..value.len() - 1]
        } else {
            value
        }
        .to_owned();
        if value.starts_with('"') {
            stripped = stripped.replace(r"\n", "\n").replace(r"\r", "\r");
        }
        vars.set(&c[1], stripped);
    }
    vars
}

/// dotenv-expand's `expand()`: each of `parsed`'s values in turn expanded against `env` and the
/// values before it, or `env`'s own value where that is not empty and differs; then each added to
/// `env`, which is returned.
pub fn expand(parsed: &Vars, mut env: Vars) -> Vars {
    let mut running = Vars::default();
    for (key, value) in &parsed.0 {
        let value = match env.get(key) {
            Some(own) if !own.is_empty() && own != *value => own.to_owned(),
            _ => expand_value(value, &env, &running),
        };
        running.set(key, value.replace(r"\$", "$"));
    }
    for (key, value) in running.0 {
        env.set(&key, value);
    }
    env
}

/// dotenv-expand's `expandValue()`.
fn expand_value(value: &str, env: &Vars, running: &Vars) -> String {
    let lookup = |key: &str| env.get(key).or_else(|| running.get(key)).unwrap_or("");
    let mut result = value.to_owned();
    let mut seen = HashSet::new();
    while let Some(c) = REFERENCE.captures(&result) {
        let template = c[1].to_owned();
        let Some(expression) = c.get(2).or_else(|| c.get(3)) else {
            break;
        };
        let expression = expression.as_str().to_owned();
        seen.insert(result.clone());
        let op = OPERATOR.find(&expression);
        let key = op.map_or(&expression[..], |m| &expression[..m.start()]);
        let rest = op.map_or("", |m| &expression[m.end()..]);
        let with = match op.map(|m| m.as_str()) {
            Some(":+" | "+") if lookup(key).is_empty() => "",
            Some(":+" | "+") => rest,
            _ if lookup(key).is_empty() || seen.contains(lookup(key)) => rest,
            _ => lookup(key),
        };
        result = result.replacen(&template, with, 1);
        if running.get(key) == Some(&result[..]) {
            break;
        }
    }
    result
}

/// The `--env-file` files merged, a later file winning, as wrangler's `loadDotEnv` merges them,
/// and their absolute paths. Unlike wrangler, a file that cannot be read is an error.
pub fn read(paths: &[String]) -> Result<(Vars, Vec<PathBuf>), String> {
    let mut vars = Vars::default();
    let mut read = Vec::with_capacity(paths.len());
    for path in paths {
        let bytes = fs::read(path).map_err(|e| format!("--env-file={path}: {e}"))?;
        for (k, v) in parse(&String::from_utf8_lossy(&bytes)).0 {
            vars.set(&k, v);
        }
        read.push(std::path::absolute(path).map_err(|e| format!("--env-file={path}: {e}"))?);
    }
    Ok((vars, read))
}

static ORIGINAL: OnceLock<Vec<(OsString, OsString)>> = OnceLock::new();

/// This process's environment before [`load_into_process`] changed it, for `--watch`'s reload to
/// start again from.
#[cfg(unix)]
pub fn original_environment() -> Option<&'static [(OsString, OsString)]> {
    ORIGINAL.get().map(Vec::as_slice)
}

/// Adds `parsed` to this process's environment, as wrangler does to its own: a variable already
/// set to a non-empty value keeps it, and values may refer to the environment. Call it before
/// starting any thread.
pub fn load_into_process(parsed: &Vars) {
    if parsed.0.is_empty() {
        return;
    }
    let environment = ORIGINAL.get_or_init(|| std::env::vars_os().collect());
    let own = environment
        .iter()
        .filter_map(|(k, v)| Some((k.to_str()?.to_owned(), v.to_str()?.to_owned())));
    let merged = expand(parsed, Vars(own.collect()));
    // Leave shell values untouched. dotenv-expand unescapes `\$` even in those values.
    // Check before writing because differently cased keys can name one variable on Windows.
    let keys: Vec<_> = parsed
        .0
        .iter()
        .map(|(key, _)| key)
        .filter(|key| std::env::var_os(key).is_none_or(|v| v.is_empty()))
        .collect();
    for key in keys {
        let value = merged.get(key).unwrap_or_default();
        if !value.contains('\0') {
            // SAFETY: no other thread runs yet to read the environment.
            unsafe { std::env::set_var(key, value) };
        }
    }
}

#[cfg(test)]
#[path = "dotenv-test.rs"]
mod tests;
