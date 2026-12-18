// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Services that cannot be replicated across the worker pool.

use std::collections::HashSet;

use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::worker;

use crate::Result;
use crate::config::Factory;
use crate::config::Reporter;
use crate::config::capnp_error;
use crate::config::text;

#[derive(Debug, PartialEq, Eq)]
struct Obstacle {
    service: String,
    message: String,
}

impl Obstacle {
    fn new(service: &str, reason: &str) -> Self {
        Self {
            service: service.to_owned(),
            message: format!("service {service}: {reason}"),
        }
    }
}

/// Collects obstacles visible in the config. The factory checks compiled compatibility flags.
fn obstacles(config: config::Reader<'_>) -> Result<Vec<Obstacle>> {
    let mut found = Vec::new();
    for conf in config.get_services().map_err(capnp_error)? {
        let Ok(service::Which::Worker(worker)) = conf.which() else {
            continue;
        };
        let name = text(conf.get_name())?;
        let worker = worker.map_err(capnp_error)?;
        if matches!(
            worker.get_durable_object_storage().which(),
            Ok(worker::durable_object_storage::Which::InMemory(()))
        ) {
            found.push(Obstacle::new(
                &name,
                "--multithreaded cannot be used with inMemory Durable Object storage; \
                 use localDisk instead.",
            ));
        }
    }
    Ok(found)
}

/// Refuse each service once, keeping its first obstacle.
#[must_use]
fn refused(obstacles: Vec<Obstacle>) -> Vec<Obstacle> {
    let mut seen = HashSet::new();
    obstacles
        .into_iter()
        .filter(|obstacle| seen.insert(obstacle.service.clone()))
        .collect()
}

/// The coordinator and every worker make the same decision before constructing services.
pub fn refuse_obstacles(
    factory: &Factory,
    config: config::Reader<'_>,
    report: &Reporter,
) -> Result<()> {
    let mut found = obstacles(config)?;
    for (index, conf) in (0..).zip(config.get_services().map_err(capnp_error)?) {
        if let Some(reason) = factory.refused_in_multithreaded(index)? {
            found.push(Obstacle::new(&text(conf.get_name())?, &reason));
        }
    }
    for obstacle in refused(found) {
        report.refuse_in(&obstacle.service, obstacle.message);
    }
    Ok(())
}

#[cfg(test)]
#[path = "obstacles-test.rs"]
mod tests;
