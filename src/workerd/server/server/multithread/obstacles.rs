// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Services that cannot be replicated across the worker pool.

use std::collections::HashSet;

use workerd_capnp::config;

use crate::Result;
use crate::bridge::ffi;
use crate::config::Deployments;
use crate::config::Factory;
use crate::config::Reporter;
use crate::config::capnp_error;
use crate::config::text;

#[derive(Debug, PartialEq, Eq)]
pub struct Obstacle {
    pub service: String,
    pub message: String,
}

impl Obstacle {
    fn new(service: &str, reason: &str) -> Self {
        Self {
            service: service.to_owned(),
            message: format!("service {service}: {reason}"),
        }
    }
}

/// Checks node-owned services' compiled compatibility flags before V8 starts so
/// `--multithreaded=auto` can fall back cleanly to single-threaded serving. Deployment-owned
/// obstacles are ignored because [`refuse_obstacles`] isolates them per deployment while the node
/// continues serving multithreaded.
pub fn find_node_obstacle(
    raw_config: &[u64],
    experimental: bool,
    deployments: &Deployments,
) -> Result<Option<Obstacle>> {
    Ok(
        ffi::config_refusals_for_multithreaded(raw_config, experimental)?
            .into_iter()
            .find(|refusal| !deployments.services.contains_key(&refusal.service))
            .map(|refusal| Obstacle::new(&refusal.service, &refusal.reason)),
    )
}

/// The coordinator and every worker make the same decision before constructing services.
pub fn refuse_obstacles(
    factory: &Factory,
    config: config::Reader<'_>,
    report: &Reporter,
) -> Result<()> {
    let mut seen = HashSet::new();
    for (index, conf) in (0..).zip(config.get_services().map_err(capnp_error)?) {
        if let Some(reason) = factory.refused_in_multithreaded(index)? {
            let service = text(conf.get_name())?;
            if seen.insert(service.clone()) {
                report.refuse_in(&service, format!("service {service}: {reason}"));
            }
        }
    }
    Ok(())
}

#[cfg(test)]
#[path = "obstacles-test.rs"]
mod tests;
