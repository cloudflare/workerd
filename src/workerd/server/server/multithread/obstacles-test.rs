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
fn protected_namespaces_and_empty_workflows_are_supported() {
    let found = collect(|mut config| {
        config.reborrow().init_cluster();
        let mut service = config.init_services(1).get(0);
        service.set_name("app");
        let mut worker = service.init_worker();
        worker.reborrow().init_workflows_engine().init_workflows(0);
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
    });
    assert!(found.is_empty());
}

#[test]
fn isolate_local_storage_and_counters_are_obstacles() {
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
    assert_eq!(found.len(), 2);
    assert_eq!(
        found[0].message,
        "service memory: --multithreaded cannot be used with inMemory Durable Object storage; use localDisk instead."
    );
    assert_eq!(
        found[1].message,
        "service limits: --multithreaded cannot be used with the bundled ratelimit Worker (its counters live in isolate-local memory)."
    );
}

#[test]
fn only_distinct_engine_workers_count_even_without_an_actor_class() {
    let found = collect(|config| {
        let mut services = config.init_services(3);
        let mut app = services.reborrow().get(0);
        app.set_name("app");
        let mut workflows = app.init_worker().init_workflows_engine().init_workflows(6);
        for (i, name) in (0..).zip(["app", "missing", "net", "engine", "engine"]) {
            workflows
                .reborrow()
                .get(i)
                .init_binding_service()
                .set_name(name);
        }
        let mut net = services.reborrow().get(1);
        net.set_name("net");
        net.init_network();
        let mut engine = services.get(2);
        engine.set_name("engine");
        engine.init_worker();
    });
    assert_eq!(found.len(), 2);
    assert_eq!(
        found[0].message,
        "service app: Workflows are not supported with --multithreaded."
    );
    assert_eq!(
        found[1].message,
        "service engine: Workflows are not supported with --multithreaded, and this Worker runs those of service app."
    );
    assert_eq!(found[1].of.as_deref(), Some("app"));
}

#[test]
fn an_engine_follows_only_its_own_deployments_workflow_in_any_order() {
    for order in [
        ["a", "b", "b-workflows"],
        ["b", "a", "b-workflows"],
        ["a", "b-workflows", "b"],
        ["b", "b-workflows", "a"],
        ["b-workflows", "a", "b"],
        ["b-workflows", "b", "a"],
    ] {
        let found = collect(|config| {
            let mut services = config.init_services(3);
            for (i, name) in (0..).zip(order) {
                let mut service = services.reborrow().get(i);
                service.set_name(name);
                let worker = service.init_worker();
                if name != "b-workflows" {
                    let mut engine = worker.init_workflows_engine();
                    engine.reborrow().init_actor_class().set_name("b-workflows");
                    let mut workflow = engine.init_workflows(1).get(0);
                    workflow.set_class_name("Flow");
                    if name == "a" {
                        workflow.init_binding_service().set_name("b-workflows");
                    }
                }
            }
        });
        assert_eq!(found.len(), 4);
        let selected = refused(found, |name| {
            Some(if name == "a" { "A" } else { "B" }.to_owned())
        });
        assert_eq!(selected.len(), 3, "{order:?}");
        assert_eq!(selected[2].service, "b-workflows");
        assert_eq!(selected[2].of.as_deref(), Some("b"), "{order:?}");
    }
}

#[test]
fn an_engine_requires_a_shared_deployment_and_its_own_obstacle_takes_priority() {
    let engine = || Obstacle {
        service: "engine".to_owned(),
        message: "workflow".to_owned(),
        of: Some("app".to_owned()),
    };
    assert!(refused(vec![engine()], |_| None).is_empty());
    assert!(refused(vec![engine()], |name| Some(name.to_owned())).is_empty());
    let own = || Obstacle::own("engine", "inMemory");
    assert_eq!(
        refused(
            vec![engine(), own(), Obstacle::own("engine", "Python")],
            |_| Some("app".to_owned())
        ),
        [own()]
    );
}
