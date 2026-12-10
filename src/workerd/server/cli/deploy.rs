//! Implements `workerd deploy` for a cluster bucket.
//!
//! A deployment is a project translated by `project.rs` or a Cap'n Proto config. The
//! command-line options `--bucket`, `--endpoint`, and `--region` name the bucket. The command opens
//! it with the client that instances use. Missing credentials and settings use the same environment
//! variables (`cluster::open_bucket`).
//!
//! The command does not read an instance's config. [`check`] validates the deployment before any
//! upload. `deploy::publish` checks it against the catalog's other deployments before uploading it
//! and again when writing the catalog. At startup, each instance checks deployments in catalog
//! order against its own config and accepted deployments. It skips a deployment as a whole and
//! logs why when the configs do not compose (`deployments.rs`).

use std::fmt::Display;
use std::path::Path;
use std::path::PathBuf;

use cluster::compose;
use cluster::deploy;
use cluster::deploy::Published;

use crate::project;

/// Where a deployment comes from: `<project>` as `workerd deploy` reads it.
#[derive(Debug, PartialEq, Eq)]
pub enum Project {
    /// A project's config, its build output's or its wrangler config, found in its directory or
    /// named.
    Worker(PathBuf),
    /// A Cap'n Proto config: a schema file, or with `--binary` an encoded message.
    Capnp(String),
}

/// Reads `<project>`: a config as [`project::named_config`] finds one for `serve`, else
/// a Cap'n Proto config, as is anything given with `--binary`, `-` for stdin included.
pub fn project(path: &str, binary: bool) -> Result<Project, String> {
    if binary {
        return Ok(Project::Capnp(path.to_owned()));
    }
    if !Path::new(path).exists() {
        return Err(format!("{path}: No such file or directory."));
    }
    Ok(project::named_config(path)?
        .map_or_else(|| Project::Capnp(path.to_owned()), Project::Worker))
}

/// Checks what can be checked of `deployment`, an encoded `Config`, as deployment `name`
/// without the bucket or an instance's config: the name, that it holds only services, and its
/// size. Errors are a line each, as are those of [`publish`].
pub fn check(name: &str, deployment: &[u8]) -> Result<(), Vec<String>> {
    deploy::check_name(name).map_err(|e| lines(&e))?;
    let canonical = compose::deployment_config(name, deployment).map_err(|e| lines(&e))?;
    if canonical.len() > deploy::MAX_CONFIG {
        return Err(vec![format!(
            "deployment \"{name}\" is {} bytes. The maximum size is {} bytes.",
            canonical.len(),
            deploy::MAX_CONFIG
        )]);
    }
    Ok(())
}

/// Publishes `deployment`, an encoded `Config`, as deployment `name` to the bucket `url`, with
/// `options` as for `cluster.bucketOptions`. Answers what the catalog now holds.
pub fn publish(
    url: &str,
    options: &[String],
    name: &str,
    deployment: &[u8],
) -> Result<Published, Vec<String>> {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .map_err(|e| lines(&e))?;
    let bucket = {
        let _runtime = runtime.enter();
        cluster::open_bucket(url, options).map_err(|e| lines(&format!("{url}: {e}")))?
    };
    runtime
        .block_on(deploy::publish(&bucket, name, deployment))
        .map_err(|e| lines(&e))
}

fn lines(e: &dyn Display) -> Vec<String> {
    e.to_string().lines().map(str::to_owned).collect()
}

#[cfg(test)]
#[path = "deploy-test.rs"]
mod tests;
