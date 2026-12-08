// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A bucket's configuration: its URL, `<scheme>://<name>[/<prefix>]`
//! (`ClusterConfig.bucket`), and its options (`bucketOptions`).

use crate::Error;
use crate::Result;

/// The schemes of a bucket's URL, each with what its name names: S3's
/// (`s3.rs`), Cloud Storage's (`gcs.rs`) and Azure Blob Storage's
/// (`azure.rs`).
pub const BUCKET_SCHEMES: [(&str, &str); 3] =
    [("s3", "bucket"), ("gs", "bucket"), ("az", "container")];

/// The forms of a bucket's URL, for an error that expected one.
pub fn bucket_url_forms() -> String {
    let forms: Vec<_> = BUCKET_SCHEMES
        .iter()
        .map(|(scheme, noun)| form(scheme, noun))
        .collect();
    let (last, rest) = forms.split_last().map_or(("", &[][..]), |(l, r)| (l, r));
    format!("{} or {last}", rest.join(", "))
}

fn form(scheme: &str, noun: &str) -> String {
    format!("{scheme}://<{noun}>[/<prefix>]")
}

/// `url`, `<scheme>://<noun>[/<prefix>]`, as its `noun`'s name and the
/// prefix; else what was expected. A name is not empty and holds no white
/// space.
pub fn split_bucket_url<'a>(
    url: &'a str,
    scheme: &str,
    noun: &str,
) -> std::result::Result<(&'a str, &'a str), String> {
    let rest = url
        .strip_prefix(scheme)
        .and_then(|rest| rest.strip_prefix("://"));
    let rest = rest.ok_or_else(|| format!("expected {}", form(scheme, noun)))?;
    let (name, prefix) = rest.split_once('/').unwrap_or((rest, ""));
    if name.is_empty() || name.contains(char::is_whitespace) {
        return Err(format!("expected a {noun} name in {}", form(scheme, noun)));
    }
    Ok((name, prefix))
}

/// `split_bucket_url`, owned, with a config error that names `url`.
pub fn bucket_url(url: &str, scheme: &str, noun: &str) -> Result<(String, String)> {
    let (name, prefix) = split_bucket_url(url, scheme, noun)
        .map_err(|why| Error::Config(format!("{url}: {why}")))?;
    Ok((name.to_owned(), prefix.to_owned()))
}

/// A bucket's options, each of which falls back to its environment
/// variable.
pub struct Options<'a> {
    given: &'a [(String, String)],
    /// The options the bucket takes, each with its environment variable.
    names: &'a [(&'a str, &'a str)],
    env: &'a dyn Fn(&str) -> Option<String>,
}

impl<'a> Options<'a> {
    /// The options `given` of a `scheme` bucket, which takes `names`; an
    /// error for any other.
    pub fn new(
        scheme: &str,
        names: &'a [(&'a str, &'a str)],
        given: &'a [(String, String)],
        env: &'a dyn Fn(&str) -> Option<String>,
    ) -> Result<Self> {
        let known = |name: &str| names.iter().any(|(option, _)| *option == name);
        if let Some((name, _)) = given.iter().find(|(name, _)| !known(name)) {
            let takes = match names {
                [] => "no bucketOptions".to_owned(),
                names => {
                    let names: Vec<_> = names.iter().map(|(option, _)| *option).collect();
                    names.join(", ")
                }
            };
            return Err(Error::Config(format!(
                "{scheme}:// buckets take {takes}, but {name} is set"
            )));
        }
        Ok(Self { given, names, env })
    }

    /// The option `name`, else, when it is not given, its environment
    /// variable's value. An empty value is no value: an option given empty
    /// is unset, whatever its variable holds.
    pub fn get(&self, name: &str) -> Option<String> {
        let given = self.given.iter().find(|(option, _)| option == name);
        let given = given.map(|(_, value)| value.clone());
        given
            .or_else(|| (self.env)(self.var(name)))
            .filter(|value| !value.is_empty())
    }

    /// `get`, else an error that names the option and its variable.
    pub fn required(&self, name: &str) -> Result<String> {
        self.get(name)
            .ok_or_else(|| Error::Config(format!("set {name} or {}", self.var(name))))
    }

    fn var(&self, name: &str) -> &str {
        let found = self.names.iter().find(|(option, _)| *option == name);
        found.map_or("", |(_, var)| var)
    }
}

#[cfg(test)]
#[path = "options-test.rs"]
mod tests;
