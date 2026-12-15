// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Services that cannot be replicated across the worker pool.

use std::collections::HashSet;

use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::worker;
use workerd_capnp::workflows_engine;

use crate::Result;
use crate::config::Factory;
use crate::config::Reporter;
use crate::config::capnp_error;
use crate::config::text;

#[derive(Debug, PartialEq, Eq)]
struct Obstacle {
    service: String,
    message: String,
    /// A Workflow's engine is refused only alongside its owner in the same deployment.
    of: Option<String>,
}

impl Obstacle {
    fn own(service: &str, reason: &str) -> Self {
        Self {
            service: service.to_owned(),
            message: format!("service {service}: {reason}"),
            of: None,
        }
    }
}

/// Collects obstacles visible in the config. The factory checks compiled compatibility flags.
fn obstacles(config: config::Reader<'_>) -> Result<Vec<Obstacle>> {
    let services = config.get_services().map_err(capnp_error)?;
    let mut workers = HashSet::new();
    for conf in services {
        if matches!(conf.which(), Ok(service::Which::Worker(_))) {
            workers.insert(text(conf.get_name())?);
        }
    }
    let mut found = Vec::new();
    for conf in services {
        let Ok(service::Which::Worker(worker)) = conf.which() else {
            continue;
        };
        let name = text(conf.get_name())?;
        let worker = worker.map_err(capnp_error)?;
        if worker.has_workflows_engine() {
            workflow_obstacles(
                &name,
                worker.get_workflows_engine().map_err(capnp_error)?,
                &workers,
                &mut found,
            )?;
        }
        if matches!(
            worker.get_durable_object_storage().which(),
            Ok(worker::durable_object_storage::Which::InMemory(()))
        ) {
            found.push(Obstacle::own(
                &name,
                "--multithreaded cannot be used with inMemory Durable Object storage; \
                 use localDisk instead.",
            ));
        }
        if let Ok(worker::Which::Modules(modules)) = worker.which()
            && modules.map_err(capnp_error)?.iter().any(|m| {
                matches!(
                    m.which(),
                    Ok(worker::module::Which::Bundled(Ok(path))) if path == "/workerd/ratelimit.js"
                )
            })
        {
            found.push(Obstacle::own(
                &name,
                "--multithreaded cannot be used with the bundled ratelimit Worker \
                 (its counters live in isolate-local memory).",
            ));
        }
    }
    Ok(found)
}

fn workflow_obstacles(
    name: &str,
    engine: workflows_engine::Reader<'_>,
    workers: &HashSet<String>,
    found: &mut Vec<Obstacle>,
) -> Result<()> {
    let workflows = engine.get_workflows().map_err(capnp_error)?;
    if workflows.is_empty() {
        return Ok(());
    }
    found.push(Obstacle::own(
        name,
        "Workflows are not supported with --multithreaded.",
    ));
    // Wrangler puts the engine class and binding in a separate Worker. Keep each distinct
    // reference per owner until we know which deployment supplies the engine.
    let mut seen = HashSet::new();
    let mut add_engine = |service: String| {
        if service != name && workers.contains(&service) && seen.insert(service.clone()) {
            let message = format!(
                "service {service}: Workflows are not supported with --multithreaded, and this \
                 Worker runs those of service {name}."
            );
            found.push(Obstacle {
                service,
                message,
                of: Some(name.to_owned()),
            });
        }
    };
    if engine.has_actor_class() {
        add_engine(text(
            engine.get_actor_class().map_err(capnp_error)?.get_name(),
        )?);
    }
    for workflow in workflows {
        if workflow.has_binding_service() {
            add_engine(text(
                workflow
                    .get_binding_service()
                    .map_err(capnp_error)?
                    .get_name(),
            )?);
        }
    }
    Ok(())
}

/// Refuse each service once, preferring its own obstacle over another Worker's Workflow.
#[must_use]
fn refused(obstacles: Vec<Obstacle>, deployment: impl Fn(&str) -> Option<String>) -> Vec<Obstacle> {
    let (own, parts): (Vec<_>, Vec<_>) = obstacles.into_iter().partition(|o| o.of.is_none());
    let mut seen = HashSet::new();
    let mut refused = Vec::new();
    for obstacle in own.into_iter().chain(parts) {
        if let Some(owner) = &obstacle.of {
            let ours = deployment(&obstacle.service);
            if ours.is_none() || deployment(owner) != ours {
                continue;
            }
        }
        if seen.insert(obstacle.service.clone()) {
            refused.push(obstacle);
        }
    }
    refused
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
            found.push(Obstacle::own(&text(conf.get_name())?, &reason));
        }
    }
    let deployments = &report.deployments().services;
    for obstacle in refused(found, |service| deployments.get(service).cloned()) {
        report.refuse_in(&obstacle.service, obstacle.message);
    }
    Ok(())
}

#[cfg(test)]
#[path = "obstacles-test.rs"]
mod tests;
