// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn collect(build: impl FnOnce(config::Builder<'_>)) -> Vec<Obstacle> {
    let mut message = capnp::message::Builder::new_default();
    build(message.init_root());
    obstacles(message.get_root_as_reader().unwrap()).unwrap()
}

#[test]
fn protected_namespaces_and_workflows_are_supported() {
    let found = collect(|mut config| {
        config.reborrow().init_cluster();
        let mut services = config.init_services(2);
        let mut service = services.reborrow().get(0);
        service.set_name("app");
        let mut worker = service.init_worker();
        {
            let mut engine = worker.reborrow().init_workflows_engine();
            engine.reborrow().init_actor_class().set_name("engine");
            let mut workflow = engine.init_workflows(1).get(0);
            workflow.set_class_name("Flow");
            workflow.set_name("flow");
            workflow.init_binding_service().set_name("engine");
        }
        worker
            .reborrow()
            .get_durable_object_storage()
            .set_local_disk("disk");
        let mut namespaces = worker.init_durable_object_namespaces(2);
        let mut durable = namespaces.reborrow().get(0);
        durable.set_unique_key("counter");
        durable.set_prevent_eviction(true);
        let mut ephemeral = namespaces.get(1);
        ephemeral.set_ephemeral_local(());
        ephemeral.set_prevent_eviction(true);

        let mut engine = services.get(1);
        engine.set_name("engine");
        engine
            .init_worker()
            .get_durable_object_storage()
            .set_local_disk("disk");
    });
    assert!(found.is_empty());
}

#[test]
fn in_memory_storage_is_an_obstacle_while_bundled_ratelimit_is_allowed() {
    let found = collect(|config| {
        let mut services = config.init_services(2);
        let mut memory = services.reborrow().get(0);
        memory.set_name("memory");
        memory
            .init_worker()
            .get_durable_object_storage()
            .set_in_memory(());
        let mut limits = services.get(1);
        limits.set_name("limits");
        let mut modules = limits.init_worker().init_modules(2);
        modules.reborrow().get(0).set_bundled("/workerd/r2.js");
        modules.get(1).set_bundled("/workerd/ratelimit.js");
    });
    assert_eq!(found.len(), 1);
    assert_eq!(
        found[0].message,
        "service memory: --multithreaded cannot be used with inMemory Durable Object storage; use localDisk instead."
    );
}

#[test]
fn refused_deduplicates_per_service_keeping_first_obstacle() {
    let first = Obstacle::new("engine", "inMemory");
    let second = Obstacle::new("engine", "inspector");
    assert_eq!(
        refused(vec![first, second]),
        [Obstacle::new("engine", "inMemory")]
    );
}
