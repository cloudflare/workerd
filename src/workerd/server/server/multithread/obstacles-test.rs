// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::RefCell;
use std::rc::Rc;

use super::*;
use crate::bridge::ffi;
use crate::multithread::tests::PROCESS;
use crate::multithread::tests::config_words;
use crate::multithread::tests::test_factory_options;

struct CheckResult {
    refuses: bool,
    services: Vec<String>,
    errors: Vec<String>,
}

fn check(build: impl FnOnce(config::Builder<'_>)) -> CheckResult {
    let words = config_words(build);
    let mut rt = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(rt.context()).unwrap();
    let mut options = test_factory_options();
    options.experimental = true;
    options.multithreaded = true;
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &options,
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let errors = Rc::new(RefCell::new(Vec::<String>::new()));
    let sink = Rc::clone(&errors);
    let report = Reporter::new(
        Box::new(move |e| sink.borrow_mut().push(e)),
        Box::new(|_| {}),
        false,
    );
    let (refuses, services) = rt
        .block_on(async move {
            let message = factory.config().unwrap();
            let config = message.get_root::<config::Reader>().unwrap();
            refuse_obstacles(&factory, config, &report).unwrap();
            let refuses = report.refuses();
            let mut services = Vec::new();
            for conf in config.get_services().unwrap() {
                let name = conf.get_name().unwrap().to_str().unwrap();
                if report.is_refused(name) && !services.iter().any(|n| n == name) {
                    services.push(name.to_owned());
                }
            }
            crate::entry::shutdown(factory).await.unwrap();
            drop(io);
            (refuses, services)
        })
        .unwrap();
    drop(rt);
    let errors = errors.borrow().clone();
    CheckResult {
        refuses,
        services,
        errors,
    }
}

#[test]
fn in_memory_storage_protected_namespaces_workflows_and_bundled_ratelimit_are_allowed() {
    let result = check(|mut config| {
        config.reborrow().init_cluster();
        let mut services = config.init_services(4);
        let mut service = services.reborrow().get(0);
        service.set_name("app");
        let mut worker = service.init_worker();
        worker.set_compatibility_date("2025-01-01");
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

        let mut engine = services.reborrow().get(1);
        engine.set_name("engine");
        let mut engine_worker = engine.init_worker();
        engine_worker.set_compatibility_date("2025-01-01");
        engine_worker
            .get_durable_object_storage()
            .set_local_disk("disk");

        let mut memory = services.reborrow().get(2);
        memory.set_name("memory");
        let mut memory_worker = memory.init_worker();
        memory_worker.set_compatibility_date("2025-01-01");
        memory_worker
            .reborrow()
            .get_durable_object_storage()
            .set_in_memory(());
        let mut mem_ns = memory_worker.init_durable_object_namespaces(1).get(0);
        mem_ns.set_class_name("Mem");
        mem_ns.set_unique_key("mem");

        let mut limits = services.get(3);
        limits.set_name("limits");
        let mut limits_worker = limits.init_worker();
        limits_worker.set_compatibility_date("2025-01-01");
        let mut modules = limits_worker.init_modules(2);
        modules.reborrow().get(0).set_bundled("/workerd/r2.js");
        modules.get(1).set_bundled("/workerd/ratelimit.js");
    });
    assert!(!result.refuses);
    assert!(result.services.is_empty());
    assert!(result.errors.is_empty(), "{:?}", result.errors);
}

#[test]
fn enable_nodejs_inspector_local_dev_is_refused_and_deduplicated_per_service() {
    let result = check(|config| {
        let mut services = config.init_services(3);
        for index in 0..2 {
            let mut inspected = services.reborrow().get(index);
            inspected.set_name("inspected");
            let mut worker = inspected.init_worker();
            worker.set_compatibility_date("2025-01-01");
            let mut flags = worker.init_compatibility_flags(2);
            flags.set(0, "nodejs_compat");
            flags.set(1, "enable_nodejs_inspector_local_dev");
        }
        let mut memory = services.get(2);
        memory.set_name("memory");
        let mut memory_worker = memory.init_worker();
        memory_worker.set_compatibility_date("2025-01-01");
        memory_worker.get_durable_object_storage().set_in_memory(());
    });
    assert!(result.refuses);
    assert_eq!(result.services, ["inspected"]);
    assert_eq!(
        result.errors,
        [
            "service inspected: enable_nodejs_inspector_local_dev is not supported with --multithreaded."
        ]
    );
}

#[test]
fn find_node_obstacle_checks_flags_and_ignores_deployments() {
    use crate::bindings::len_u32;
    use crate::config::to_words;

    let check = |names: &[&str], deployed: &[&str]| {
        let mut message = capnp::message::Builder::new_default();
        let mut services = message
            .init_root::<config::Builder>()
            .init_services(len_u32(names));
        for (index, &name) in (0..).zip(names) {
            let mut service = services.reborrow().get(index);
            service.set_name(name);
            let mut worker = service.init_worker();
            worker.set_compatibility_date("2026-01-01");
            match name {
                "flows" => {
                    worker
                        .init_workflows_engine()
                        .init_workflows(1)
                        .get(0)
                        .set_class_name("Flow");
                }
                "memory" => worker.get_durable_object_storage().set_in_memory(()),
                "inspector" => worker
                    .init_compatibility_flags(1)
                    .set(0, "enable_nodejs_inspector_local_dev"),
                "python" => worker.init_compatibility_flags(1).set(0, "python_workers"),
                _ => {
                    worker
                        .reborrow()
                        .get_durable_object_storage()
                        .set_local_disk("do-storage");
                    let mut ns = worker.reborrow().init_durable_object_namespaces(1).get(0);
                    ns.set_class_name("Counter");
                    ns.set_unique_key("counter");
                    ns.set_prevent_eviction(true);
                    let mut modules = worker.init_modules(2);
                    modules.reborrow().get(0).set_bundled("/workerd/kv.js");
                    modules.get(1).set_bundled("/workerd/ratelimit.js");
                }
            }
        }
        let words = to_words(&message);
        let mut deployments = Deployments::default();
        for &name in deployed {
            deployments
                .services
                .insert(name.to_owned(), name.to_owned());
        }
        find_node_obstacle(&words, true, &deployments).unwrap()
    };

    // preventEviction DOs, inMemory DOs, bundled kv/ratelimit Workers, Workflows, and Python
    // Workers are supported.
    assert_eq!(check(&["clean", "memory", "flows", "python"], &[]), None);

    let found = check(&["clean", "inspector"], &[]).expect("expected node obstacle");
    assert_eq!(found.service, "inspector");
    assert!(
        found.message.contains("enable_nodejs_inspector_local_dev"),
        "{found:?}"
    );

    // The same obstacle in a deployment does not prevent node-wide multithreading.
    assert_eq!(check(&["clean", "inspector"], &["inspector"]), None);
}
