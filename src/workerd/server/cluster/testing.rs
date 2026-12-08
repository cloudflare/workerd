// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! What the tests of the bucket clients and their credentials share.

use std::collections::BTreeSet;
use std::path::PathBuf;
use std::time::Duration;

use crate::fake_http::Request;
use crate::fake_http::Server;
use crate::refresh::Timing;
pub use crate::refresh::tests::runtime;

/// An environment: each variable's value, by name.
pub type Env = Box<dyn Fn(&str) -> Option<String>>;

/// The environment `vars` make.
pub fn env<V: AsRef<str>>(vars: &[(&str, V)]) -> Env {
    let vars: Vec<(String, String)> = vars
        .iter()
        .map(|(name, value)| ((*name).to_owned(), value.as_ref().to_owned()))
        .collect();
    Box::new(move |name| vars.iter().find(|(n, _)| n == name).map(|(_, v)| v.clone()))
}

/// An environment with no variables.
pub fn no_env() -> Env {
    Box::new(|_| None)
}

/// A bucket's options, `pairs`.
pub fn options(pairs: &[(&str, &str)]) -> Vec<(String, String)> {
    pairs
        .iter()
        .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
        .collect()
}

/// A token file named `name`, holding `contents`, in the test's own
/// temporary directory.
pub fn token_file(name: &str, contents: &str) -> PathBuf {
    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let path = root.join(format!("cluster-test-{}-{name}", std::process::id()));
    std::fs::write(&path, contents).unwrap();
    path
}

/// Workload Identity's variables, with the authority `authority` and the
/// token file `file`.
pub fn workload_identity(authority: &str, file: &str) -> Vec<(&'static str, String)> {
    vec![
        ("AZURE_CLIENT_ID", "client".into()),
        ("AZURE_TENANT_ID", "tenant".into()),
        ("AZURE_FEDERATED_TOKEN_FILE", file.into()),
        ("AZURE_AUTHORITY_HOST", authority.into()),
    ]
}

/// A request at most a few seconds, and a pause no test waits through.
pub fn timing() -> Timing {
    Timing {
        attempt: Duration::from_secs(5),
        budget: Duration::from_secs(5),
        pause: Duration::from_millis(1),
        max_pause: Duration::from_millis(1),
        backoff: Duration::from_hours(1),
        max_backoff: Duration::from_hours(1),
    }
}

/// A token issuer, and a store that takes the tokens it issued until a
/// test clears `accepted`. The `n`th token is `t<n>`.
#[derive(Default)]
pub struct Tokens {
    issued: usize,
    pub accepted: BTreeSet<String>,
}

impl Tokens {
    pub fn issue(&mut self) -> String {
        self.issued += 1;
        let token = format!("t{}", self.issued);
        self.accepted.insert(token.clone());
        token
    }

    /// Whether `request` carries a token the store takes.
    pub fn takes(&self, request: &Request) -> bool {
        let token = request.header("authorization");
        let token = token.and_then(|v| v.strip_prefix("Bearer "));
        token.is_some_and(|token| self.accepted.contains(token))
    }
}

/// The path and the `authorization` header of each request received since
/// the last call.
pub fn sent(server: &Server) -> Vec<(String, String)> {
    let header = |r: &Request| r.header("authorization").unwrap_or("").to_owned();
    let requests = server.take();
    requests
        .iter()
        .map(|r| (r.path.clone(), header(r)))
        .collect()
}

pub fn bearer(token: &str) -> String {
    format!("Bearer {token}")
}
