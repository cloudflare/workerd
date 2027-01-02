// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::RefCell;
use std::convert::Infallible;
use std::path::Path;
use std::pin::Pin;
use std::sync::LazyLock;
use std::sync::Mutex;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use bytes::Bytes;
use hyper::body::Body as _;
use hyper::service::service_fn;
use hyper_util::rt::TokioIo;
use kj_rs::KjArc;

use super::*;
use crate::bindings::len_u32;
use crate::multithread::AlarmHub;
use crate::multithread::LoopSessions;
use crate::multithread::WorkerPool;

/// A reporter that collects into a shared list.
fn collecting_reporter() -> (Reporter, Rc<RefCell<Vec<String>>>) {
    let errors = Rc::new(RefCell::new(Vec::new()));
    let sink = Rc::clone(&errors);
    let report = Reporter::new(
        Box::new(move |error| sink.borrow_mut().push(error)),
        Box::new(|_warning| {}),
        true,
    );
    (report, errors)
}

/// The message a config `build` fills in, read back.
fn config_message(
    build: impl FnOnce(config::Builder<'_>),
) -> capnp::message::Reader<capnp::serialize::OwnedSegments> {
    let mut message = capnp::message::Builder::new_default();
    build(message.init_root::<config::Builder>());
    let words = capnp::serialize::write_message_to_words(&message);
    capnp::serialize::read_message(words.as_slice(), ReaderOptions::new()).unwrap()
}

fn actor_configs_of(
    build: impl FnOnce(config::Builder<'_>),
    experimental: bool,
) -> (Result<ActorConfigs>, Vec<String>) {
    let message = config_message(build);
    let config = message.get_root::<config::Reader>().unwrap();
    let (report, errors) = collecting_reporter();
    let result = collect_actor_configs(config, experimental, &report).map_err(capnp_error);
    let errors = errors.borrow().clone();
    (result, errors)
}

#[test]
fn actor_configs_read_durable_and_ephemeral_namespaces() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut service = config.init_services(1).get(0);
            service.set_name("main");
            let mut worker = service.init_worker();
            worker
                .reborrow()
                .get_durable_object_storage()
                .set_in_memory(());
            let mut namespaces = worker.init_durable_object_namespaces(2);
            let mut durable = namespaces.reborrow().get(0);
            durable.set_class_name("Counter");
            durable.set_unique_key("counter-key");
            durable.set_enable_sql(true);
            let mut ephemeral = namespaces.get(1);
            ephemeral.set_class_name("Cache");
            ephemeral.set_ephemeral_local(());
            ephemeral.set_prevent_eviction(true);
        },
        true,
    );
    assert!(errors.is_empty(), "{errors:?}");
    let configs = result.unwrap();
    let main = &configs["main"];
    assert_eq!(
        main.get("Counter"),
        Some(&ActorConfig::Durable {
            unique_key: "counter-key".to_owned(),
            evictable: true,
            enable_sql: true,
            workflow: None,
            container: None,
        })
    );
    assert_eq!(
        main.get("Cache"),
        Some(&ActorConfig::Ephemeral {
            evictable: false,
            enable_sql: false,
        })
    );
    // Config order is kept.
    let names: Vec<&String> = main.keys().collect();
    assert_eq!(names, ["Counter", "Cache"]);
}

#[test]
fn ephemeral_namespaces_need_experimental() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut service = config.init_services(1).get(0);
            service.set_name("main");
            let worker = service.init_worker();
            let mut ns = worker.init_durable_object_namespaces(1).get(0);
            ns.set_class_name("Cache");
            ns.set_ephemeral_local(());
        },
        false,
    );
    result.unwrap();
    assert_eq!(
        errors,
        [
            "Ephemeral objects (Durable Object namespaces with type 'ephemeralLocal') are an \
                 experimental feature which may change or go away in the future. You must run \
                 workerd with `--experimental` to use this feature."
        ]
    );
}

#[test]
fn bundled_modules_need_experimental() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut service = config.init_services(1).get(0);
            service.set_name("kv");
            let worker = service.init_worker();
            worker.init_modules(1).get(0).set_bundled("/workerd/kv.js");
        },
        false,
    );
    result.unwrap();
    assert_eq!(
        errors,
        [
            "Bundled modules are an experimental feature which may change or go away in the \
                 future. You must run workerd with `--experimental` to use this feature."
        ]
    );
}

#[test]
fn durable_classes_need_storage() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut service = config.init_services(1).get(0);
            service.set_name("main");
            let worker = service.init_worker();
            let mut ns = worker.init_durable_object_namespaces(1).get(0);
            ns.set_class_name("Counter");
            ns.set_unique_key("k");
        },
        false,
    );
    result.unwrap();
    assert_eq!(
        errors,
        [
            "Worker service \"main\" implements durable object classes but has \
                 `durableObjectStorage` set to `none`."
        ]
    );
}

#[test]
fn duplicate_service_names_are_reported() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut services = config.init_services(2);
            services.reborrow().get(0).set_name("dup");
            services.reborrow().get(0).set_unspecified(());
            services.reborrow().get(1).set_name("dup");
            services.get(1).init_network();
        },
        false,
    );
    let configs = result.unwrap();
    assert_eq!(configs.len(), 1);
    assert_eq!(errors, ["Config defines multiple services named \"dup\"."]);
}

#[test]
fn unique_key_modifier_is_unimplemented() {
    let (result, errors) = actor_configs_of(
        |config| {
            let mut service = config.init_services(1).get(0);
            service.set_name("main");
            service
                .init_worker()
                .set_durable_object_unique_key_modifier("mod");
        },
        false,
    );
    assert!(result.is_ok());
    assert_eq!(
        errors,
        ["service main: durableObjectUniqueKeyModifier is not implemented yet"]
    );
}

struct NullChannel;

impl Channel for NullChannel {
    fn start_request(&self, _metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        Err(kj::failed!("null"))
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(kj::failed!("null"))
    }
}

fn designator(service: &str, entrypoint: Option<&str>) -> Designator {
    Designator {
        service: service.to_owned(),
        entrypoint: entrypoint.map(str::to_owned),
        props_json: None,
        error_context: "Worker \"w\"'s binding \"b\"".to_owned(),
    }
}

fn leaf_services() -> LinkedHashMap<String, Service> {
    let mut services = LinkedHashMap::new();
    services.insert("net".to_owned(), Service::Leaf(Rc::new(NullChannel)));
    services.insert(
        "bad".to_owned(),
        Service::Leaf(Rc::new(InvalidConfigChannel)),
    );
    services
}

#[test]
fn lookup_of_a_missing_service_is_reported() {
    let services = leaf_services();
    let (report, errors) = collecting_reporter();
    let channel = lookup_service(&services, &report, None, &designator("nope", None));
    assert!(channel.start_request(dummy_metadata()).is_err());
    assert_eq!(
        *errors.borrow(),
        [
            "Worker \"w\"'s binding \"b\" refers to a service \"nope\", but no such service \
                 is defined."
        ]
    );

    let (report, errors) = collecting_reporter();
    lookup_actor_class(&services, &report, None, &designator("nope", None));
    assert_eq!(
        *errors.borrow(),
        [
            "Worker \"w\"'s binding \"b\" refers to a service \"nope\", but no such service \
                 is defined."
        ]
    );
}

#[test]
fn lookup_of_a_leaf_with_an_entrypoint_is_reported() {
    let services = leaf_services();
    let (report, errors) = collecting_reporter();
    lookup_service(&services, &report, None, &designator("net", Some("ep")));
    assert_eq!(
        *errors.borrow(),
        [
            "Worker \"w\"'s binding \"b\" refers to service \"net\" with a named entrypoint \
                 \"ep\", but \"net\" is not a Worker, so does not have any named entrypoints."
        ]
    );

    let (report, errors) = collecting_reporter();
    lookup_service(&services, &report, None, &designator("net", None));
    assert!(errors.borrow().is_empty());
}

#[test]
fn lookup_of_a_leaf_as_an_actor_class_is_reported() {
    let services = leaf_services();
    let (report, errors) = collecting_reporter();
    lookup_actor_class(&services, &report, None, &designator("net", Some("C")));
    lookup_actor_class(&services, &report, None, &designator("net", None));
    assert_eq!(
        *errors.borrow(),
        [
            "Worker \"w\"'s binding \"b\" refers to service \"net\" with a named Durable \
                 Object entrypoint \"C\", but \"net\" is not a Worker, so does not have any named \
                 entrypoints.",
            "Worker \"w\"'s binding \"b\" refers to service \"net\" as a Durable Object \
                 class, but \"net\" is not a Worker, so cannot be used as a class.",
        ]
    );
}

#[test]
fn invalid_services_fail_requests_with_a_js_error() {
    let services = leaf_services();
    let (report, errors) = collecting_reporter();
    let channel = lookup_service(&services, &report, None, &designator("bad", None));
    assert!(errors.borrow().is_empty());
    let expected = "jsg.Error: Service cannot handle requests because its config is invalid.";
    let error = channel.start_request(dummy_metadata()).err().unwrap();
    assert_eq!(error.description(), expected);
    let with_props = channel.for_props(ffi::frankenvalue_new(), false).unwrap();
    let error = with_props.start_request(dummy_metadata()).err().unwrap();
    assert_eq!(error.description(), expected);
}

/// What a reporter's sink collected.
type Messages = Rc<RefCell<Vec<String>>>;

/// A strict reporter that knows the deployments "app" (service "net") and "gone" (skipped,
/// service "missing"), with what it reports as config errors and as deployment errors.
fn deployment_reporter() -> (Reporter, Messages, Messages) {
    cluster_reporter(Deployments::default())
}

/// A strict reporter with `deployments` plus the default "app" and "gone" deployments.
fn cluster_reporter(deployments: Deployments) -> (Reporter, Messages, Messages) {
    let errors = Rc::new(RefCell::new(Vec::new()));
    let logged = Rc::new(RefCell::new(Vec::new()));
    let (error_sink, log_sink) = (Rc::clone(&errors), Rc::clone(&logged));
    let warning_sink = Rc::clone(&logged);
    let mut deployments = Deployments {
        skipped: HashMap::from([("missing".to_owned(), "gone".to_owned())]),
        ..deployments
    };
    deployments
        .services
        .insert("net".to_owned(), "app".to_owned());
    let report = Reporter::new(
        Box::new(move |error| error_sink.borrow_mut().push(error)),
        Box::new(|_warning| {}),
        false,
    )
    .with_deployments(
        deployments,
        Box::new(move |error| log_sink.borrow_mut().push(error)),
        Box::new(move |warning| {
            warning_sink
                .borrow_mut()
                .push(format!("warning: {warning}"));
        }),
    );
    (report, errors, logged)
}

/// A config of the services `names`, all networks.
fn services_config(names: &[&str]) -> capnp::message::Reader<capnp::serialize::OwnedSegments> {
    config_message(|root| {
        let mut services = root.init_services(len_u32(names));
        for (i, name) in (0..).zip(names) {
            let mut service = services.reborrow().get(i);
            service.set_name(name);
            service.init_network();
        }
    })
}

#[test]
fn an_error_in_a_deployments_service_breaks_it_and_lets_the_server_serve() {
    let (report, errors, logged) = deployment_reporter();
    report.service_error("net", "bad");
    assert!(errors.borrow().is_empty());
    assert!(!report.refuses());
    assert!(report.is_broken("net"));
    report.report_broken();
    assert_eq!(
        *logged.borrow(),
        [
            "deployment \"app\": service net: bad",
            "deployment \"app\": service \"net\" cannot handle requests because of the errors \
             above.",
        ]
    );

    report.service_error("node", "bad");
    assert_eq!(*errors.borrow(), ["service node: bad"]);
    assert!(report.refuses());
    assert!(!report.is_broken("node"));
}

#[test]
fn a_reference_from_the_node_to_a_skipped_deployment_fails_without_refusing() {
    let services = leaf_services();
    let (report, errors, logged) = deployment_reporter();
    let channel = lookup_service(&services, &report, None, &designator("missing", None));
    assert!(channel.start_request(dummy_metadata()).is_err());
    lookup_actor_class(
        &services,
        &report,
        Some("node"),
        &designator("missing", None),
    );
    assert!(errors.borrow().is_empty());
    assert!(!report.refuses());
    let error = "deployment \"gone\": Worker \"w\"'s binding \"b\" refers to a service \
                 \"missing\", but no such service is defined. \"missing\" is defined by this \
                 deployment, which was skipped.";
    assert_eq!(*logged.borrow(), [error, error]);
}

#[test]
fn a_bad_reference_is_its_referrers_error_unless_the_node_makes_it_to_a_deployment() {
    let services = leaf_services();
    let (report, errors, logged) = deployment_reporter();
    // The node to a deployment's service: the deployment's error, which breaks nothing.
    lookup_service(
        &services,
        &report,
        Some("node"),
        &designator("net", Some("ep")),
    );
    assert!(errors.borrow().is_empty());
    assert_eq!(logged.borrow().len(), 1);
    assert!(
        logged.borrow()[0].starts_with("deployment \"app\": Worker \"w\"'s binding \"b\""),
        "{:?}",
        logged.borrow()
    );
    assert!(!report.is_broken("net"));

    // A deployment's service to anything: that service's error, which breaks it.
    lookup_service(&services, &report, Some("net"), &designator("nope", None));
    assert!(errors.borrow().is_empty());
    assert!(report.is_broken("net"));

    // The node to its own: the node's error.
    lookup_service(&services, &report, Some("node"), &designator("nope", None));
    assert_eq!(errors.borrow().len(), 1);
    assert!(report.refuses());
}

fn dummy_metadata() -> KjOwn<RequestMetadata> {
    ffi::new_request_metadata(kj_rs::KjMaybe::None, kj_rs::KjMaybe::None)
}

#[test]
fn a_reference_from_the_node_to_an_unknown_service_is_a_deployments_in_a_cluster() {
    let services = leaf_services();
    let (report, errors, logged) = cluster_reporter(Deployments {
        enabled: true,
        ..Deployments::default()
    });
    let message = services_config(&["node", "net"]);
    report
        .set_node_services(message.get_root::<config::Reader>().unwrap())
        .unwrap();
    let channel = lookup_service(&services, &report, None, &designator("nope", None));
    assert!(channel.start_request(dummy_metadata()).is_err());
    assert!(errors.borrow().is_empty());
    assert!(!report.refuses());
    assert_eq!(
        *logged.borrow(),
        [
            "cluster: Worker \"w\"'s binding \"b\" refers to a service \"nope\", but no such \
          service is defined. Neither the instance's config nor a deployment defines \"nope\"."
        ]
    );

    // A reference the node makes to its own service is still the node's error.
    lookup_service(
        &services,
        &report,
        Some("node"),
        &designator("node", Some("ep")),
    );
    assert_eq!(errors.borrow().len(), 1, "{:?}", errors.borrow());
    assert!(report.refuses());
}

#[test]
fn an_unknown_service_may_belong_to_a_deployment_that_could_not_be_read() {
    let services = leaf_services();
    let (report, errors, logged) = cluster_reporter(Deployments {
        enabled: true,
        unreadable: vec!["lost".to_owned(), "gone-too".to_owned()],
        ..Deployments::default()
    });
    let message = services_config(&["node"]);
    report
        .set_node_services(message.get_root::<config::Reader>().unwrap())
        .unwrap();
    lookup_service(&services, &report, Some("node"), &designator("nope", None));
    assert!(errors.borrow().is_empty());
    assert_eq!(
        *logged.borrow(),
        [
            "cluster: Worker \"w\"'s binding \"b\" refers to a service \"nope\", but no such \
          service is defined. Neither the instance's config nor a deployment that was read \
          defines \"nope\". It may belong to a deployment that could not be read: \"lost\", \
          \"gone-too\"."
        ]
    );
}

#[test]
fn a_deployments_warnings_and_broken_services_are_attributed_to_it() {
    let (report, errors, logged) = cluster_reporter(Deployments {
        services: HashMap::from([("net2".to_owned(), "app".to_owned())]),
        ..Deployments::default()
    });
    report.service_warning("net", "careful");
    report.service_error("net", "bad");
    report.service_error("net2", "worse");
    report.error_in("node", "not a deployment's");
    assert_eq!(*errors.borrow(), ["not a deployment's"]);
    report.report_broken();
    assert_eq!(
        *logged.borrow(),
        [
            "warning: deployment \"app\": service net: careful",
            "deployment \"app\": service net: bad",
            "deployment \"app\": service net2: worse",
            "deployment \"app\": services \"net\", \"net2\" cannot handle requests because of \
             the errors above.",
        ]
    );
}

#[test]
fn peer_actor_id_distinguishes_empty_name_from_unnamed_and_rejects_forgeries() {
    let unique_key = "cluster-peer-test-ns";
    let empty_handle = ffi::actor_id_from_durable_name(unique_key, b"");
    let empty_hex = ffi::actor_id_key(&empty_handle);
    let named_handle = ffi::actor_id_from_durable_name(unique_key, b"alpha");
    let named_hex = ffi::actor_id_key(&named_handle);
    assert_ne!(empty_hex, named_hex);

    // Matching empty name (`idFromName("")`) is preserved.
    let resolved_empty = peer_actor_id(Some(unique_key), &empty_hex, Some(b"")).unwrap();
    assert_eq!(ffi::actor_id_key(&resolved_empty), empty_hex);
    assert!(ffi::actor_id_has_name(&resolved_empty));
    assert_eq!(ffi::actor_id_name(&resolved_empty), b"");

    // Matching non-empty name is preserved.
    let resolved_named = peer_actor_id(Some(unique_key), &named_hex, Some(b"alpha")).unwrap();
    assert_eq!(ffi::actor_id_key(&resolved_named), named_hex);
    assert!(ffi::actor_id_has_name(&resolved_named));
    assert_eq!(ffi::actor_id_name(&resolved_named), b"alpha");

    // Absent name stays unnamed even when the hex id equals `idFromName("")`'s id.
    let resolved_unnamed = peer_actor_id(Some(unique_key), &empty_hex, None).unwrap();
    assert_eq!(ffi::actor_id_key(&resolved_unnamed), empty_hex);
    assert!(!ffi::actor_id_has_name(&resolved_unnamed));

    // A forged empty name for another actor id is dropped rather than renaming the object.
    let forged_empty = peer_actor_id(Some(unique_key), &named_hex, Some(b"")).unwrap();
    assert_eq!(ffi::actor_id_key(&forged_empty), named_hex);
    assert!(!ffi::actor_id_has_name(&forged_empty));

    // A forged non-empty name for `idFromName("")`'s actor id is dropped.
    let forged_non_empty = peer_actor_id(Some(unique_key), &empty_hex, Some(b"forged")).unwrap();
    assert_eq!(ffi::actor_id_key(&forged_non_empty), empty_hex);
    assert!(!ffi::actor_id_has_name(&forged_non_empty));

    // Without a namespace unique key, the name cannot be verified and is dropped.
    let no_key = peer_actor_id(None, &empty_hex, Some(b"")).unwrap();
    assert_eq!(ffi::actor_id_key(&no_key), empty_hex);
    assert!(!ffi::actor_id_has_name(&no_key));

    // Invalid hex fails regardless of whether a name was sent.
    assert!(peer_actor_id(Some(unique_key), "not-valid-hex", None).is_err());
    assert!(peer_actor_id(Some(unique_key), "not-valid-hex", Some(b"")).is_err());
}

/// Shared `ProcessState` for tests that spin up a `WorkerFactory` (V8 initializes once per
/// process). Never dropped: the process exits with it.
pub static PROCESS: LazyLock<KjArc<ffi::ProcessState>> = LazyLock::new(|| {
    let options = ffi::ProcessOptions {
        perfetto_trace_path: KjMaybe::None,
        perfetto_trace_categories: KjMaybe::None,
        async_trace_path: KjMaybe::None,
        autogates: Vec::new(),
        v8_flags: Vec::new(),
        all_autogates: false,
        info_logging: false,
        predictable: false,
        gc_stress: false,
        bench_mode: false,
        v8_background_threads: 0,
    };
    ffi::process_start(&options).expect("starting the process")
});

/// Factory options for in-process `Server::start` tests; `experimental` defaults to `false`
/// unless a test enables experimental features such as cluster mode.
fn test_factory_options(experimental: bool, multithreaded: bool) -> ffi::FactoryOptions {
    ffi::FactoryOptions {
        console_mode: ffi::ConsoleMode::STDOUT,
        async_trace_stacks: KjMaybe::None,
        async_trace_promises: false,
        experimental,
        pyodide_bundle_disk_cache_dir: KjMaybe::None,
        python_save_snapshot: false,
        python_save_baseline_snapshot: false,
        python_load_snapshot: KjMaybe::None,
        python_snapshot_dir: KjMaybe::None,
        compat_date_override: KjMaybe::None,
        default_compat_date: KjMaybe::None,
        sync_storage: false,
        tail_workers: false,
        force_new_module_registry: false,
        startup_snapshots: false,
        python_preload: false,
        share_process_state: true,
        multithreaded,
    }
}

fn config_words(build: impl FnOnce(config::Builder<'_>)) -> Vec<u64> {
    let mut message = capnp::message::Builder::new_default();
    build(message.init_root::<config::Builder>());
    to_words(&message)
}

pub fn with_test_factory<F: std::future::Future<Output = ()> + 'static>(
    check: impl FnOnce(Rc<Factory>) -> F + 'static,
) {
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(config_words(|_| {})),
        &test_factory_options(false, false),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        check(Rc::clone(&factory)).await;
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
        let dir = root.join(format!(
            "workerd-config-test-{tag}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        std::fs::create_dir_all(&dir).unwrap();
        Self(dir)
    }

    fn path_str(&self) -> &str {
        self.0.to_str().unwrap()
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

const MINIMAL_DO_WORKER: &str = r#"
import { DurableObject } from "cloudflare:workers";

export class Box extends DurableObject {
  fetch() {
    return new Response("ok");
  }
}

export default {
  fetch() {
    return new Response("ok");
  }
};
"#;

const MINIMAL_WORKFLOW_APP: &str = r#"
import { WorkflowEntrypoint } from "cloudflare:workers";

export class Flow extends WorkflowEntrypoint {
  run() {
    return "ok";
  }
}

export default {
  fetch() {
    return new Response("ok");
  }
};
"#;

const MINIMAL_WORKFLOW_BINDING: &str = r#"
export default {
  fetch() {
    return new Response("ok");
  }
};
"#;

#[derive(Default)]
struct DoWorkerSpec<'a> {
    namespaces: &'a [(&'a str, &'a str)],
    local_disk: Option<&'a str>,
    compatibility_flags: &'a [&'a str],
    missing_binding: bool,
    fail_construction: bool,
}

struct WorkflowAppSpec<'a> {
    engine_service: &'a str,
    workflow_name: &'a str,
    missing_binding: bool,
}

fn init_disk_service(mut svc: service::Builder<'_>, name: &str, path: &str) {
    svc.set_name(name);
    let mut disk = svc.init_disk();
    disk.set_path(path);
    disk.set_writable(true);
}

fn init_do_worker(mut svc: service::Builder<'_>, name: &str, spec: &DoWorkerSpec<'_>) {
    svc.set_name(name);
    let mut worker = svc.init_worker();
    worker.set_compatibility_date("2025-01-01");
    if !spec.compatibility_flags.is_empty() {
        let mut flags = worker
            .reborrow()
            .init_compatibility_flags(len_u32(spec.compatibility_flags));
        for (i, flag) in (0u32..).zip(spec.compatibility_flags) {
            flags.set(i, flag);
        }
    }
    if spec.fail_construction {
        // Requires --experimental; causes `factory_new_worker` to fail with an error when
        // `experimental` is false so a deployment service is replaced by `InvalidConfigChannel`.
        worker.set_module_fallback("localhost:1");
    }
    let mut storage = worker.reborrow().init_durable_object_storage();
    match spec.local_disk {
        Some(disk) => storage.set_local_disk(disk),
        None => storage.set_in_memory(()),
    }
    let mut ns_list = worker
        .reborrow()
        .init_durable_object_namespaces(len_u32(spec.namespaces));
    for (i, (class_name, key)) in (0u32..).zip(spec.namespaces) {
        let mut ns = ns_list.reborrow().get(i);
        ns.set_class_name(class_name);
        ns.set_unique_key(key);
    }
    if spec.missing_binding {
        let mut bindings = worker.reborrow().init_bindings(1);
        let mut missing = bindings.reborrow().get(0);
        missing.set_name("MISSING");
        missing.init_service().set_name("no-such-service");
    }
    let mut modules = worker.init_modules(1);
    modules.reborrow().get(0).set_name("worker.js");
    modules.reborrow().get(0).set_es_module(MINIMAL_DO_WORKER);
}

fn init_workflow_binding(mut svc: service::Builder<'_>, name: &str, disk: &str) {
    svc.set_name(name);
    let mut worker = svc.init_worker();
    worker.set_compatibility_date("2025-02-23");
    worker
        .reborrow()
        .init_durable_object_storage()
        .set_local_disk(disk);
    let mut modules = worker.init_modules(1);
    modules.reborrow().get(0).set_name("worker.js");
    modules
        .reborrow()
        .get(0)
        .set_es_module(MINIMAL_WORKFLOW_BINDING);
}

fn init_workflow_app_with_binding(
    mut svc: service::Builder<'_>,
    name: &str,
    spec: &WorkflowAppSpec<'_>,
    binding_service: &str,
) {
    svc.set_name(name);
    let mut worker = svc.init_worker();
    worker.set_compatibility_date("2025-02-23");
    let mut flags = worker.reborrow().init_compatibility_flags(1);
    flags.set(0, "enable_ctx_exports");
    let mut engine = worker.reborrow().init_workflows_engine();
    {
        let mut actor_class = engine.reborrow().init_actor_class();
        actor_class.set_name(spec.engine_service);
        actor_class.set_entrypoint("Box");
    }
    {
        let mut workflows = engine.init_workflows(1);
        let mut wf = workflows.reborrow().get(0);
        wf.set_class_name("Flow");
        wf.set_name(spec.workflow_name);
        wf.init_binding_service().set_name(binding_service);
    }
    if spec.missing_binding {
        let mut bindings = worker.reborrow().init_bindings(1);
        let mut missing = bindings.reborrow().get(0);
        missing.set_name("MISSING");
        missing.init_service().set_name("no-such-service");
    }
    let mut modules = worker.init_modules(1);
    modules.reborrow().get(0).set_name("worker.js");
    modules
        .reborrow()
        .get(0)
        .set_es_module(MINIMAL_WORKFLOW_APP);
}

fn init_workflow_app(svc: service::Builder<'_>, name: &str, spec: &WorkflowAppSpec<'_>) {
    init_workflow_app_with_binding(svc, name, spec, "wf-binding");
}

fn quiet_reporter(deployments: &[(&str, &str)]) -> Reporter {
    let report = Reporter::new(Box::new(drop), Box::new(drop), true);
    if deployments.is_empty() {
        return report;
    }
    report.with_deployments(
        Deployments {
            services: deployments
                .iter()
                .map(|&(svc, dep)| (svc.to_owned(), dep.to_owned()))
                .collect(),
            ..Deployments::default()
        },
        Box::new(drop),
        Box::new(drop),
    )
}

#[derive(Default)]
struct StartOptions {
    experimental: bool,
    multithread: Option<MultithreadRole>,
    broken_services: HashSet<String>,
}

fn start_test_server(
    words: Vec<u64>,
    report: Reporter,
    options: StartOptions,
    check: impl FnOnce(&Server) + 'static,
) {
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(options.experimental, options.multithread.is_some()),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        if options.multithread.is_some() {
            let message = factory.config().unwrap();
            let config = message.get_root::<config::Reader>().unwrap();
            crate::multithread::refuse_obstacles(&factory, config, &report).unwrap();
        }
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            options.multithread,
            &options.broken_services,
        )
        .await
        .unwrap();
        check(&server);
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

/// Minimal in-memory path-style S3 server on a dedicated background thread so `Cluster::join()`
/// and `Cluster::deregister()` succeed in unit tests without depending on the main event loop.
struct FakeS3 {
    endpoint: String,
    stop: Option<tokio::sync::oneshot::Sender<()>>,
    thread: Option<std::thread::JoinHandle<()>>,
}

type S3Store = Arc<Mutex<(u64, HashMap<String, (String, Bytes)>)>>;

impl FakeS3 {
    fn start() -> Self {
        let (addr_tx, addr_rx) = std::sync::mpsc::channel();
        let (stop_tx, mut stop_rx) = tokio::sync::oneshot::channel();
        let thread = std::thread::spawn(move || {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .unwrap();
            rt.block_on(async move {
                let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
                let addr = listener.local_addr().unwrap();
                addr_tx.send(format!("http://{addr}")).unwrap();
                let store: S3Store = Arc::new(Mutex::new((0, HashMap::new())));
                loop {
                    let accepted = {
                        let accept = std::pin::pin!(listener.accept());
                        match futures::future::select(&mut stop_rx, accept).await {
                            futures::future::Either::Left(_) => break,
                            futures::future::Either::Right((accepted, _)) => accepted,
                        }
                    };
                    let Ok((stream, _)) = accepted else { break };
                    let store = Arc::clone(&store);
                    tokio::spawn(async move {
                        let svc = service_fn(move |req| handle_s3_request(req, Arc::clone(&store)));
                        let _ = hyper::server::conn::http1::Builder::new()
                            .serve_connection(TokioIo::new(stream), svc)
                            .await;
                    });
                }
            });
        });
        let endpoint = addr_rx.recv().unwrap();
        Self {
            endpoint,
            stop: Some(stop_tx),
            thread: Some(thread),
        }
    }
}

impl Drop for FakeS3 {
    fn drop(&mut self) {
        if let Some(stop) = self.stop.take() {
            let _ = stop.send(());
        }
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

async fn handle_s3_request(
    req: http::Request<hyper::body::Incoming>,
    store: S3Store,
) -> std::result::Result<http::Response<String>, Infallible> {
    let method = req.method().clone();
    let path = req.uri().path().to_owned();
    let query = req.uri().query().map(str::to_owned);
    let if_none_match = req
        .headers()
        .get(http::header::IF_NONE_MATCH)
        .and_then(|v| v.to_str().ok())
        .map(str::to_owned);
    let if_match = req
        .headers()
        .get(http::header::IF_MATCH)
        .and_then(|v| v.to_str().ok())
        .map(str::to_owned);
    let mut body = req.into_body();
    let mut bytes = Vec::new();
    while let Some(frame) = std::future::poll_fn(|cx| Pin::new(&mut body).poll_frame(cx)).await {
        if let Ok(frame) = frame
            && let Ok(data) = frame.into_data()
        {
            bytes.extend_from_slice(&data);
        }
    }
    let (status, etag, reply_body) = apply_s3_request(
        &store,
        &method,
        path,
        query.as_deref(),
        if_none_match.as_deref(),
        if_match.as_deref(),
        bytes,
    );
    let mut builder = http::Response::builder().status(status);
    if let Some(etag) = etag {
        builder = builder.header(http::header::ETAG, etag);
    }
    Ok(builder.body(reply_body).unwrap())
}

fn apply_s3_request(
    store: &S3Store,
    method: &http::Method,
    path: String,
    query: Option<&str>,
    if_none_match: Option<&str>,
    if_match: Option<&str>,
    bytes: Vec<u8>,
) -> (http::StatusCode, Option<String>, String) {
    let mut guard = store.lock().unwrap();
    match *method {
        http::Method::PUT => {
            if if_none_match == Some("*") && guard.1.contains_key(&path) {
                (http::StatusCode::PRECONDITION_FAILED, None, String::new())
            } else if let Some(expected) = if_match
                && guard.1.get(&path).map(|(etag, _)| etag.as_str()) != Some(expected)
            {
                (http::StatusCode::PRECONDITION_FAILED, None, String::new())
            } else {
                guard.0 += 1;
                let etag = format!("\"{}\"", guard.0);
                guard.1.insert(path, (etag.clone(), Bytes::from(bytes)));
                (http::StatusCode::OK, Some(etag), String::new())
            }
        }
        http::Method::GET if query.is_some_and(|q| q.contains("list-type=2")) => {
            let raw_prefix = query
                .and_then(|q| q.split('&').find_map(|p| p.strip_prefix("prefix=")))
                .unwrap_or_default();
            let prefix = percent_encoding::percent_decode_str(raw_prefix).decode_utf8_lossy();
            let bucket_prefix = format!("{}/", path.trim_end_matches('/'));
            let mut items: Vec<(String, usize, String)> = guard
                .1
                .iter()
                .filter_map(|(k, (etag, data))| {
                    let key = k.strip_prefix(&bucket_prefix)?;
                    key.starts_with(prefix.as_ref())
                        .then(|| (key.to_owned(), data.len(), etag.clone()))
                })
                .collect();
            drop(guard);
            items.sort_by(|a, b| a.0.cmp(&b.0));
            let mut xml = String::from("<ListBucketResult><IsTruncated>false</IsTruncated>");
            for (key, size, etag) in items {
                let _ = std::fmt::Write::write_fmt(
                    &mut xml,
                    format_args!(
                        "<Contents><Key>{key}</Key>\
                         <LastModified>2026-01-01T00:00:00.000Z</LastModified>\
                         <ETag>{etag}</ETag><Size>{size}</Size></Contents>"
                    ),
                );
            }
            xml.push_str("</ListBucketResult>");
            (http::StatusCode::OK, None, xml)
        }
        http::Method::GET => {
            let found = guard.1.get(&path).cloned();
            drop(guard);
            if let Some((etag, data)) = found {
                (
                    http::StatusCode::OK,
                    Some(etag),
                    String::from_utf8_lossy(&data).into_owned(),
                )
            } else {
                (http::StatusCode::NOT_FOUND, None, String::new())
            }
        }
        http::Method::DELETE => {
            guard.1.remove(&path);
            drop(guard);
            (http::StatusCode::NO_CONTENT, None, String::new())
        }
        _ => (http::StatusCode::METHOD_NOT_ALLOWED, None, String::new()),
    }
}

#[test]
fn namespaces_by_unique_key_skips_replaced_workers() {
    let words = config_words(|root| {
        let mut services = root.init_services(4);
        let dup_spec = DoWorkerSpec {
            namespaces: &[("Box", "dup-key")],
            ..DoWorkerSpec::default()
        };
        init_do_worker(services.reborrow().get(0), "dup", &dup_spec);
        init_do_worker(services.reborrow().get(1), "dup", &dup_spec);
        // Duplicate deployment service "dup-replaced": the first worker compiles and creates
        // "replaced-only-key", then the second fails construction and replaces it with a leaf
        // `InvalidConfigChannel` (unlinking the first worker).
        init_do_worker(
            services.reborrow().get(2),
            "dup-replaced",
            &DoWorkerSpec {
                namespaces: &[("Box", "replaced-only-key")],
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(3),
            "dup-replaced",
            &DoWorkerSpec {
                namespaces: &[("Box", "replaced-only-key")],
                fail_construction: true,
                ..DoWorkerSpec::default()
            },
        );
    });
    let report = quiet_reporter(&[("dup-replaced", "replaced-dep")]);
    start_test_server(words, report, StartOptions::default(), |server| {
        let surviving_dup = server.worker("dup").unwrap().namespace("Box").unwrap();
        let indexed_dup = server
            .namespace_by_unique_key("dup-key")
            .expect("surviving dup namespace should be indexed");
        assert!(indexed_dup.is_linked());
        assert!(Rc::ptr_eq(indexed_dup, &surviving_dup));

        assert!(server.worker("dup-replaced").is_none());
        assert!(
            server
                .namespace_by_unique_key("replaced-only-key")
                .is_none()
        );
    });
}

#[test]
fn namespaces_by_unique_key_skips_broken_deployments() {
    let words = config_words(|root| {
        let mut services = root.init_services(4);
        let broken_shared = DoWorkerSpec {
            namespaces: &[("Box", "shared-key")],
            missing_binding: true,
            ..DoWorkerSpec::default()
        };
        init_do_worker(services.reborrow().get(0), "bad-before", &broken_shared);
        init_do_worker(
            services.reborrow().get(1),
            "good",
            &DoWorkerSpec {
                namespaces: &[("Box", "shared-key")],
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(services.reborrow().get(2), "bad-after", &broken_shared);
        init_do_worker(
            services.reborrow().get(3),
            "bad-only",
            &DoWorkerSpec {
                namespaces: &[("Box", "broken-only-key")],
                missing_binding: true,
                ..DoWorkerSpec::default()
            },
        );
    });
    let report = quiet_reporter(&[
        ("bad-before", "broken-dep-1"),
        ("bad-after", "broken-dep-2"),
        ("bad-only", "broken-dep-3"),
    ]);
    start_test_server(words, report, StartOptions::default(), |server| {
        for name in ["bad-before", "bad-after", "bad-only"] {
            assert!(server.report().is_broken(name));
            assert!(server.worker(name).unwrap().namespace("Box").is_some());
        }
        let good_ns = server.worker("good").unwrap().namespace("Box").unwrap();
        let indexed_shared = server
            .namespace_by_unique_key("shared-key")
            .expect("healthy shared namespace should be indexed");
        assert!(Rc::ptr_eq(indexed_shared, &good_ns));
        assert!(server.namespace_by_unique_key("broken-only-key").is_none());
    });
}

#[test]
fn namespaces_by_unique_key_skips_multithread_incompatible_and_coordinator_broken() {
    let dir = TempDir::new("mt");
    let words = config_words(|root| {
        let mut services = root.init_services(5);
        init_disk_service(services.reborrow().get(0), "storage", dir.path_str());
        // `enable_nodejs_inspector_local_dev` is incompatible with --multithreaded and refused
        // even under --watch's tolerant reporter.
        init_do_worker(
            services.reborrow().get(1),
            "bad-mt",
            &DoWorkerSpec {
                namespaces: &[("Box", "mt-refused-key")],
                local_disk: Some("storage"),
                compatibility_flags: &["nodejs_compat", "enable_nodejs_inspector_local_dev"],
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(2),
            "coord-broken",
            &DoWorkerSpec {
                namespaces: &[("Box", "coord-broken-key")],
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(3),
            "good-mt",
            &DoWorkerSpec {
                namespaces: &[("Box", "mt-disk-key")],
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        // inMemory DO storage is supported under --multithreaded and indexed alongside localDisk.
        init_do_worker(
            services.reborrow().get(4),
            "good-inmem",
            &DoWorkerSpec {
                namespaces: &[("Box", "mt-inmem-key")],
                ..DoWorkerSpec::default()
            },
        );
    });
    let pool = WorkerPool::new(2);
    let (alarm_hub, _rx) = AlarmHub::new();
    let role = MultithreadRole::Worker {
        worker_id: 0,
        worker_count: 2,
        pool,
        alarm_hub,
        sessions: Rc::new(LoopSessions::new()),
    };
    let options = StartOptions {
        experimental: true,
        multithread: Some(role),
        broken_services: HashSet::from(["coord-broken".to_owned()]),
    };
    start_test_server(words, quiet_reporter(&[]), options, |server| {
        assert!(server.report().is_refused("bad-mt"));
        assert!(server.worker("bad-mt").is_none());
        assert!(server.namespace_by_unique_key("mt-refused-key").is_none());

        let coord_broken_ns = server
            .worker("coord-broken")
            .unwrap()
            .namespace("Box")
            .unwrap();
        assert!(coord_broken_ns.is_broken());
        assert!(server.namespace_by_unique_key("coord-broken-key").is_none());

        let good_ns = server.worker("good-mt").unwrap().namespace("Box").unwrap();
        let indexed = server
            .namespace_by_unique_key("mt-disk-key")
            .expect("healthy localDisk namespace should be indexed");
        assert!(indexed.is_linked());
        assert!(Rc::ptr_eq(indexed, &good_ns));

        let inmem_ns = server
            .worker("good-inmem")
            .unwrap()
            .namespace("Box")
            .unwrap();
        let indexed_inmem = server
            .namespace_by_unique_key("mt-inmem-key")
            .expect("healthy inMemory namespace should be indexed under --multithreaded");
        assert!(indexed_inmem.is_linked());
        assert!(Rc::ptr_eq(indexed_inmem, &inmem_ns));
    });
}

#[test]
fn namespaces_by_unique_key_handles_healthy_and_broken_workflows() {
    let dir = TempDir::new("wf");
    let words = config_words(|root| {
        let mut services = root.init_services(7);
        init_disk_service(services.reborrow().get(0), "storage", dir.path_str());
        init_do_worker(
            services.reborrow().get(1),
            "wf-engine-good",
            &DoWorkerSpec::default(),
        );
        init_do_worker(
            services.reborrow().get(2),
            "wf-engine-bad",
            &DoWorkerSpec {
                missing_binding: true,
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_binding(services.reborrow().get(3), "wf-binding", "storage");
        init_workflow_app(
            services.reborrow().get(4),
            "wf-good",
            &WorkflowAppSpec {
                engine_service: "wf-engine-good",
                workflow_name: "good-wf",
                missing_binding: false,
            },
        );
        init_workflow_app(
            services.reborrow().get(5),
            "wf-bad-app",
            &WorkflowAppSpec {
                engine_service: "wf-engine-good",
                workflow_name: "bad-app-wf",
                missing_binding: true,
            },
        );
        init_workflow_app(
            services.reborrow().get(6),
            "wf-bad-engine-app",
            &WorkflowAppSpec {
                engine_service: "wf-engine-bad",
                workflow_name: "bad-engine-wf",
                missing_binding: false,
            },
        );
    });
    let report = quiet_reporter(&[
        ("wf-engine-bad", "broken-engine-dep"),
        ("wf-bad-app", "broken-app-dep"),
    ]);
    start_test_server(words, report, StartOptions::default(), |server| {
        let good_key = workflow_namespace_key("good-wf");
        let good_ns = server
            .worker("wf-good")
            .unwrap()
            .namespace(&good_key)
            .expect("workflow namespace should be attached to app worker");
        let indexed_good = server
            .namespace_by_unique_key(&good_key)
            .expect("healthy workflow namespace should be indexed");
        assert!(indexed_good.is_linked());
        assert!(Rc::ptr_eq(indexed_good, &good_ns));

        assert!(server.report().is_broken("wf-bad-app"));
        let bad_app_key = workflow_namespace_key("bad-app-wf");
        assert!(
            server
                .worker("wf-bad-app")
                .unwrap()
                .namespace(&bad_app_key)
                .is_some()
        );
        assert!(server.namespace_by_unique_key(&bad_app_key).is_none());

        assert!(server.report().is_broken("wf-engine-bad"));
        assert!(!server.report().is_broken("wf-bad-engine-app"));
        let bad_engine_key = workflow_namespace_key("bad-engine-wf");
        let bad_engine_ns = server
            .worker("wf-bad-engine-app")
            .unwrap()
            .namespace(&bad_engine_key)
            .expect("workflow namespace exists on healthy app worker");
        assert!(bad_engine_ns.is_broken());
        assert!(server.namespace_by_unique_key(&bad_engine_key).is_none());
    });
}

fn init_cluster_config(mut root: config::Builder<'_>, endpoint: &str) {
    let mut cluster = root.reborrow().init_cluster();
    cluster.set_bucket("s3://wdtest/cluster");
    cluster.set_address("127.0.0.1:0");
    cluster.set_key("test-cluster-shared-secret-of-32-bytes");
    cluster.set_stop_timeout_ms(5_000);
    cluster.set_unsafe_time_divisor(4);
    let mut opts = cluster.init_bucket_options(5);
    opts.set(0, format!("aws_endpoint={endpoint}"));
    opts.set(1, "aws_region=us-east-1");
    opts.set(2, "aws_access_key_id=wdtest");
    opts.set(3, "aws_secret_access_key=wdtest-secret");
    // Pin path-style requests so `AWS_VIRTUAL_HOSTED_STYLE_REQUEST=true` in the environment
    // cannot reject the loopback IP endpoint.
    opts.set(4, "aws_virtual_hosted_style_request=false");
}

fn cluster_test_words(endpoint: &str, disk_path: &str) -> Vec<u64> {
    config_words(|mut root| {
        init_cluster_config(root.reborrow(), endpoint);
        let mut services = root.init_services(5);
        init_disk_service(services.reborrow().get(0), "storage", disk_path);
        init_do_worker(
            services.reborrow().get(1),
            "good-disk",
            &DoWorkerSpec {
                namespaces: &[("Box", "disk-key")],
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(2),
            "good-mem",
            &DoWorkerSpec {
                namespaces: &[("Box", "mem-key")],
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(3),
            "bad-shadow",
            &DoWorkerSpec {
                namespaces: &[("Box", "disk-key")],
                local_disk: Some("storage"),
                missing_binding: true,
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(4),
            "bad-disk",
            &DoWorkerSpec {
                namespaces: &[("Box", "broken-disk-key")],
                local_disk: Some("storage"),
                missing_binding: true,
                ..DoWorkerSpec::default()
            },
        );
    })
}

async fn own_record_namespaces(node: &ClusterNode) -> Option<Vec<String>> {
    let peers = node.cluster.peers(::cluster::now_ms()).await.unwrap();
    peers
        .into_iter()
        .find(|p| p.node == node.cluster.node())
        .expect("node record should exist")
        .namespaces
}

fn assert_cluster_worker_namespaces(worker_server: &Server) {
    let worker_disk_ns = worker_server
        .namespace_by_unique_key("disk-key")
        .expect("healthy disk namespace should be indexed on multithreaded worker");
    assert!(worker_disk_ns.is_linked());
    assert!(worker_disk_ns.cluster().is_some());
    let worker_mem_ns = worker_server
        .namespace_by_unique_key("mem-key")
        .expect("inMemory namespace should be indexed on multithreaded worker");
    assert!(worker_mem_ns.is_linked());
    assert!(worker_mem_ns.cluster().is_none());
    let worker_cluster = worker_server.cluster().unwrap();
    assert!(worker_cluster.namespace("disk-key").is_none());
    assert!(worker_cluster.namespace("mem-key").is_none());
    assert!(worker_cluster.configured_namespaces().is_empty());
}

#[test]
fn register_cluster_alarms_registers_only_healthy_disk_namespaces_on_coordinator() {
    let s3 = FakeS3::start();
    let dir = TempDir::new("cluster");
    let words = cluster_test_words(&s3.endpoint, dir.path_str());

    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let config = ffi::encoded_config_new(words);
    let coord_factory = Rc::new(Factory::new(
        ffi::factory_new(
            &PROCESS,
            io.clone(),
            config.clone(),
            &test_factory_options(true, false),
        )
        .unwrap(),
    ));
    let worker_factory = Rc::new(Factory::new(
        ffi::factory_new(
            &PROCESS,
            io.clone(),
            config,
            &test_factory_options(true, true),
        )
        .unwrap(),
    ));
    let deps = [("bad-shadow", "broken-dep-1"), ("bad-disk", "broken-dep-2")];
    let result = runtime.block_on(async move {
        let coord = Server::start(
            Rc::clone(&coord_factory),
            &Overrides::default(),
            quiet_reporter(&deps),
            WorkerConfigs::Eager(HashMap::new()),
            Some(ClusterInit::Coordinator {
                address: "127.0.0.1:0".to_owned(),
            }),
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        let coord_cluster = coord.cluster().expect("coordinator should join cluster");
        let good_disk_ns = coord.worker("good-disk").unwrap().namespace("Box").unwrap();
        let registered = coord_cluster
            .namespace("disk-key")
            .expect("healthy disk namespace should register for cluster alarms");
        assert!(Rc::ptr_eq(&registered, &good_disk_ns));
        assert!(coord.namespace_by_unique_key("mem-key").is_some());
        assert!(coord_cluster.namespace("mem-key").is_none());
        assert!(coord.worker("bad-disk").unwrap().namespace("Box").is_some());
        assert!(coord_cluster.namespace("broken-disk-key").is_none());

        // `join()` publishes an explicit empty list (never omitted/`None`) so peers never treat a
        // starting node as legacy before `publish_namespaces` runs.
        let disk_hash = ::cluster::namespace_hash("disk-key");
        assert_eq!(own_record_namespaces(coord_cluster).await, Some(Vec::new()));
        assert_eq!(
            coord_cluster.configured_namespaces(),
            vec![disk_hash.clone()]
        );

        coord_cluster.publish_namespaces();
        let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
        while own_record_namespaces(coord_cluster).await != Some(vec![disk_hash.clone()]) {
            assert!(
                tokio::time::Instant::now() < deadline,
                "coordinator record never published configured namespaces"
            );
            tokio::time::sleep(Duration::from_millis(10)).await;
        }

        // A worker thread sharing the cluster never registers namespaces with `ClusterNode`.
        let (alarm_hub, _rx) = AlarmHub::new();
        let worker_role = MultithreadRole::Worker {
            worker_id: 0,
            worker_count: 1,
            pool: WorkerPool::new(1),
            alarm_hub,
            sessions: Rc::new(LoopSessions::new()),
        };
        let worker_server = Server::start(
            Rc::clone(&worker_factory),
            &Overrides::default(),
            quiet_reporter(&deps),
            WorkerConfigs::Eager(HashMap::new()),
            Some(ClusterInit::Worker(coord_cluster.shared())),
            Some(worker_role),
            &HashSet::new(),
        )
        .await
        .unwrap();
        assert_cluster_worker_namespaces(&worker_server);

        let _ = coord_cluster.cluster.deregister().await;
        drop(worker_server);
        drop(coord);
        crate::entry::shutdown(worker_factory).await.unwrap();
        crate::entry::shutdown(coord_factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

#[test]
fn cluster_duplicate_unique_key_keeps_losing_namespace_local() {
    let s3 = FakeS3::start();
    let loser_dir = TempDir::new("cluster-dup-loser");
    let winner_dir = TempDir::new("cluster-dup-winner");
    // Pre-cluster `.sqlite` database in the losing namespace's directory: if `set_cluster` were
    // called on the losing duplicate, `claim_directory` would refuse to start the server.
    let loser_ns_dir = loser_dir.0.join("dup-disk-key");
    std::fs::create_dir_all(&loser_ns_dir).unwrap();
    std::fs::write(loser_ns_dir.join("preexisting.sqlite"), b"").unwrap();

    let words = config_words(|mut root| {
        init_cluster_config(root.reborrow(), &s3.endpoint);
        let mut services = root.init_services(4);
        init_disk_service(
            services.reborrow().get(0),
            "loser-storage",
            loser_dir.path_str(),
        );
        init_disk_service(
            services.reborrow().get(1),
            "winner-storage",
            winner_dir.path_str(),
        );
        init_do_worker(
            services.reborrow().get(2),
            "loser-disk",
            &DoWorkerSpec {
                namespaces: &[("Box", "dup-disk-key")],
                local_disk: Some("loser-storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(3),
            "winner-disk",
            &DoWorkerSpec {
                namespaces: &[("Box", "dup-disk-key")],
                local_disk: Some("winner-storage"),
                ..DoWorkerSpec::default()
            },
        );
    });

    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(true, false),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let winner_marker = winner_dir.0.join("dup-disk-key").join(".cluster");
    let loser_marker = loser_ns_dir.join(".cluster");
    let result = runtime.block_on(async move {
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            quiet_reporter(&[]),
            WorkerConfigs::Eager(HashMap::new()),
            Some(ClusterInit::Coordinator {
                address: "127.0.0.1:0".to_owned(),
            }),
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        let cluster = server.cluster().expect("server should join cluster");
        let loser_ns = server
            .worker("loser-disk")
            .unwrap()
            .namespace("Box")
            .unwrap();
        let winner_ns = server
            .worker("winner-disk")
            .unwrap()
            .namespace("Box")
            .unwrap();
        assert!(loser_ns.cluster().is_none());
        assert!(winner_ns.cluster().is_some());
        assert!(!loser_marker.exists());
        assert!(winner_marker.exists());

        let indexed = server
            .namespace_by_unique_key("dup-disk-key")
            .expect("winning namespace should be indexed");
        assert!(Rc::ptr_eq(indexed, &winner_ns));
        let registered = cluster
            .namespace("dup-disk-key")
            .expect("winning namespace should register for cluster alarms");
        assert!(Rc::ptr_eq(&registered, &winner_ns));

        let _ = cluster.cluster.deregister().await;
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

#[test]
fn cluster_link_namespaces_failure_does_not_index_unattached_namespace() {
    let s3 = FakeS3::start();
    let good_dir = TempDir::new("cluster-good-node");
    let bad_dep_dir = TempDir::new("cluster-bad-dep");
    // Pre-cluster `.sqlite` file causes the tolerated deployment's `link_namespaces` ->
    // `claim_directory` to fail after `attach_cluster_namespaces` picked it as the winner.
    let bad_ns_dir = bad_dep_dir.0.join("dup-link-fail-key");
    std::fs::create_dir_all(&bad_ns_dir).unwrap();
    std::fs::write(bad_ns_dir.join("preexisting.sqlite"), b"").unwrap();

    let words = config_words(|mut root| {
        init_cluster_config(root.reborrow(), &s3.endpoint);
        let mut services = root.init_services(4);
        init_disk_service(
            services.reborrow().get(0),
            "good-storage",
            good_dir.path_str(),
        );
        init_disk_service(
            services.reborrow().get(1),
            "bad-dep-storage",
            bad_dep_dir.path_str(),
        );
        init_do_worker(
            services.reborrow().get(2),
            "good-node",
            &DoWorkerSpec {
                namespaces: &[("Box", "dup-link-fail-key")],
                local_disk: Some("good-storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(3),
            "bad-dep",
            &DoWorkerSpec {
                namespaces: &[("Box", "dup-link-fail-key")],
                local_disk: Some("bad-dep-storage"),
                ..DoWorkerSpec::default()
            },
        );
    });

    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(true, false),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            quiet_reporter(&[("bad-dep", "dep-link-fail")]),
            WorkerConfigs::Eager(HashMap::new()),
            Some(ClusterInit::Coordinator {
                address: "127.0.0.1:0".to_owned(),
            }),
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        let cluster = server.cluster().expect("server should join cluster");
        let good_ns = server
            .worker("good-node")
            .unwrap()
            .namespace("Box")
            .unwrap();
        let bad_ns = server.worker("bad-dep").unwrap().namespace("Box").unwrap();
        assert!(bad_ns.is_broken());
        assert!(good_ns.cluster().is_none());
        assert!(
            server
                .namespace_by_unique_key("dup-link-fail-key")
                .is_none()
        );
        assert!(cluster.namespace("dup-link-fail-key").is_none());

        let _ = cluster.cluster.deregister().await;
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

#[test]
fn refused_targets_fail_calls_and_warn_each_referrer_once() {
    let (report, errors, logged) = cluster_reporter(Deployments {
        services: HashMap::from([("binder".to_owned(), "client".to_owned())]),
        ..Deployments::default()
    });
    report.refuse_in("net", "unsupported");
    assert!(report.is_refused("net"));
    assert!(report.is_broken("net"));
    assert!(!report.is_refused("other"));
    report.warn_binds_refused(Some("binder"), "other");
    let services = leaf_services();
    let mut target = designator("net", Some("Named"));
    target.props_json = Some("{}".to_owned());
    let channel = lookup_service(&services, &report, Some("binder"), &target);
    let error = channel.start_request(dummy_metadata()).err().unwrap();
    assert_eq!(error.description(), invalid_config_error().description());
    lookup_actor_class(&services, &report, Some("binder"), &target);
    assert!(!report.is_broken("binder"));
    assert!(!report.refuses());
    assert!(errors.borrow().is_empty());
    assert_eq!(
        *logged.borrow(),
        [
            "deployment \"app\": unsupported",
            "warning: deployment \"client\": service binder: binds refused service net",
        ]
    );
}

fn cluster_workflows_config(s3_endpoint: &str, storage_dir: &str) -> Vec<u64> {
    config_words(|mut root| {
        init_cluster_config(root.reborrow(), s3_endpoint);
        let mut services = root.init_services(5);
        init_disk_service(services.reborrow().get(0), "storage", storage_dir);
        init_do_worker(
            services.reborrow().get(1),
            "wf-engine",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_binding(services.reborrow().get(2), "wf-binding", "storage");
        init_workflow_app(
            services.reborrow().get(3),
            "wf-good",
            &WorkflowAppSpec {
                engine_service: "wf-engine",
                workflow_name: "good-wf",
                missing_binding: false,
            },
        );
        init_workflow_app(
            services.reborrow().get(4),
            "wf-broken",
            &WorkflowAppSpec {
                engine_service: "wf-engine",
                workflow_name: "broken-wf",
                missing_binding: true,
            },
        );
    })
}

fn assert_cluster_workflow_wiring(
    coord: &Server,
    worker_server: &Server,
    good_key: &str,
    broken_key: &str,
    good_marker: &Path,
    broken_ns_dir: &Path,
) {
    let coord_cluster = coord.cluster().expect("coordinator should join cluster");
    let good_ns = coord
        .worker("wf-good")
        .unwrap()
        .namespace(good_key)
        .unwrap();
    assert!(good_ns.is_linked());
    assert!(good_ns.cluster().is_some());
    assert!(good_marker.exists());
    assert!(!broken_ns_dir.join(".cluster").exists());
    assert!(!broken_ns_dir.join("metadata.sqlite").exists());
    assert!(
        good_ns
            .apply_forwarded_alarm("deadbeef", None, None)
            .is_ok(),
        "coordinator must own metadata.sqlite for workflow namespace"
    );
    let registered = coord_cluster
        .namespace(good_key)
        .expect("healthy workflow namespace should register for cluster alarms");
    assert!(Rc::ptr_eq(&registered, &good_ns));
    assert!(coord.namespace_by_unique_key(good_key).is_some());
    assert!(coord.namespace_by_unique_key(broken_key).is_none());
    assert!(coord_cluster.namespace(broken_key).is_none());

    let worker_ns = worker_server
        .worker("wf-good")
        .unwrap()
        .namespace(good_key)
        .unwrap();
    assert!(worker_ns.is_linked());
    assert!(worker_ns.cluster().is_some());
    assert!(
        worker_ns
            .apply_forwarded_alarm("deadbeef", None, None)
            .is_err(),
        "worker thread must not open metadata.sqlite for workflow namespace"
    );
    assert!(worker_server.namespace_by_unique_key(good_key).is_some());
    assert!(
        worker_server
            .cluster()
            .unwrap()
            .namespace(good_key)
            .is_none()
    );

    let expected = invalid_config_error();
    let expected_err = expected.description();
    for server in [coord, worker_server] {
        let broken_ns = server
            .worker("wf-broken")
            .unwrap()
            .namespace(broken_key)
            .unwrap();
        assert!(broken_ns.is_broken());
        assert!(!broken_ns.is_linked());
        let Err(err) = broken_ns
            .channel(ffi::actor_id_from_name("broken-id"), false)
            .start_request(dummy_metadata())
        else {
            panic!("broken workflow namespace must reject channel requests");
        };
        assert_eq!(err.description(), expected_err);
        let Err(alarm_err) = broken_ns.actor_for_alarm_local(ffi::actor_id_from_name("broken-id"))
        else {
            panic!("broken workflow namespace must reject alarms");
        };
        assert_eq!(alarm_err.description(), expected_err);
    }
}

#[test]
fn multithreaded_cluster_workflows_wire_coordinator_and_worker_roles() {
    let s3 = FakeS3::start();
    let dir = TempDir::new("mt-cluster-wf");
    let good_key = workflow_namespace_key("good-wf");
    let broken_key = workflow_namespace_key("broken-wf");
    // Pre-cluster SQLite database in the broken deployment's workflow directory: if `set_cluster`
    // ran before `mark_broken_workers` / `attach_cluster_namespaces`, `claim_directory` would fail
    // or write a `.cluster` marker for the broken workflow.
    let broken_ns_dir = dir.0.join(&broken_key);
    std::fs::create_dir_all(&broken_ns_dir).unwrap();
    std::fs::write(broken_ns_dir.join("preexisting.sqlite"), b"").unwrap();

    let words = cluster_workflows_config(&s3.endpoint, dir.path_str());
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let config = ffi::encoded_config_new(words);
    let coord_factory = Rc::new(Factory::new(
        ffi::factory_new(
            &PROCESS,
            io.clone(),
            config.clone(),
            &test_factory_options(true, true),
        )
        .unwrap(),
    ));
    let worker_factory = Rc::new(Factory::new(
        ffi::factory_new(
            &PROCESS,
            io.clone(),
            config,
            &test_factory_options(true, true),
        )
        .unwrap(),
    ));

    let deps = [("wf-broken", "broken-wf-dep")];
    let good_marker = dir.0.join(&good_key).join(".cluster");
    let result = runtime.block_on(async move {
        let pool = WorkerPool::new(2);
        let coord_role = MultithreadRole::Coordinator {
            pool: Arc::clone(&pool),
            sessions: Rc::new(LoopSessions::new()),
        };
        let coord = Server::start(
            Rc::clone(&coord_factory),
            &Overrides::default(),
            quiet_reporter(&deps),
            WorkerConfigs::Coordinator(HashMap::new()),
            Some(ClusterInit::Coordinator {
                address: "127.0.0.1:0".to_owned(),
            }),
            Some(coord_role),
            &HashSet::new(),
        )
        .await
        .unwrap();
        let coord_cluster = coord.cluster().expect("coordinator should join cluster");
        let (alarm_hub, _rx) = AlarmHub::new();
        let worker_role = MultithreadRole::Worker {
            worker_id: 0,
            worker_count: 2,
            pool,
            alarm_hub,
            sessions: Rc::new(LoopSessions::new()),
        };
        let worker_server = Server::start(
            Rc::clone(&worker_factory),
            &Overrides::default(),
            quiet_reporter(&deps),
            WorkerConfigs::Eager(HashMap::new()),
            Some(ClusterInit::Worker(coord_cluster.shared())),
            Some(worker_role),
            &coord.report().broken_services(),
        )
        .await
        .unwrap();

        assert_cluster_workflow_wiring(
            &coord,
            &worker_server,
            &good_key,
            &broken_key,
            &good_marker,
            &broken_ns_dir,
        );

        let _ = coord_cluster.cluster.deregister().await;
        drop(worker_server);
        drop(coord);
        crate::entry::shutdown(worker_factory).await.unwrap();
        crate::entry::shutdown(coord_factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

fn refused_workflows_config(storage_dir: &str) -> Vec<u64> {
    const REFUSED_FLAGS: &[&str] = &["nodejs_compat", "enable_nodejs_inspector_local_dev"];
    config_words(|root| {
        let mut services = root.init_services(8);
        init_disk_service(services.reborrow().get(0), "storage", storage_dir);
        // Refused engine: enables `enable_nodejs_inspector_local_dev`.
        init_do_worker(
            services.reborrow().get(1),
            "refused-engine",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                compatibility_flags: REFUSED_FLAGS,
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_binding(services.reborrow().get(2), "wf-binding", "storage");
        // Healthy app referencing the refused engine.
        init_workflow_app(
            services.reborrow().get(3),
            "app-with-refused-engine",
            &WorkflowAppSpec {
                engine_service: "refused-engine",
                workflow_name: "refused-engine-wf",
                missing_binding: false,
            },
        );
        // Refused app (enables `enable_nodejs_inspector_local_dev` + workflowsEngine).
        let mut refused_app = services.reborrow().get(4);
        init_workflow_app(
            refused_app.reborrow(),
            "refused-app",
            &WorkflowAppSpec {
                engine_service: "refused-engine",
                workflow_name: "refused-app-wf",
                missing_binding: false,
            },
        );
        if let Ok(service::Which::Worker(Ok(worker))) = refused_app.which() {
            let mut flags = worker.init_compatibility_flags(3);
            flags.set(0, "enable_ctx_exports");
            flags.set(1, "nodejs_compat");
            flags.set(2, "enable_nodejs_inspector_local_dev");
        }
        // Healthy engine paired with a refused bindingService.
        init_do_worker(
            services.reborrow().get(5),
            "healthy-engine",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_do_worker(
            services.reborrow().get(6),
            "refused-binding",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                compatibility_flags: REFUSED_FLAGS,
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_app_with_binding(
            services.reborrow().get(7),
            "app-with-refused-binding",
            &WorkflowAppSpec {
                engine_service: "healthy-engine",
                workflow_name: "refused-binding-wf",
                missing_binding: false,
            },
            "refused-binding",
        );
    })
}

#[test]
fn multithreaded_workflows_handle_refused_app_and_engine() {
    let dir = TempDir::new("mt-refused-wf");
    let words = refused_workflows_config(dir.path_str());

    let deployments = Deployments {
        services: HashMap::from([
            ("refused-engine".to_owned(), "dep-engine".to_owned()),
            ("refused-app".to_owned(), "dep-app".to_owned()),
            ("app-with-refused-engine".to_owned(), "dep-good".to_owned()),
            ("refused-binding".to_owned(), "dep-binding".to_owned()),
            (
                "app-with-refused-binding".to_owned(),
                "dep-good-binding".to_owned(),
            ),
        ]),
        ..Deployments::default()
    };
    let (report, errors, logged) = cluster_reporter(deployments);

    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(true, true),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let message = factory.config().unwrap();
        let config = message.get_root::<config::Reader>().unwrap();
        crate::multithread::refuse_obstacles(&factory, config, &report).unwrap();
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Coordinator(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        assert!(!server.report().refuses());
        assert!(!server.report().is_broken("app-with-refused-engine"));
        assert!(
            server
                .worker("app-with-refused-engine")
                .unwrap()
                .namespace(&workflow_namespace_key("refused-engine-wf"))
                .is_none()
        );
        assert!(!server.report().is_broken("app-with-refused-binding"));
        assert!(
            server
                .worker("app-with-refused-binding")
                .unwrap()
                .namespace(&workflow_namespace_key("refused-binding-wf"))
                .is_none()
        );
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
    assert!(errors.borrow().is_empty(), "{:?}", errors.borrow());
    let logged = logged.borrow();
    assert!(
        logged.iter().any(|l| {
            l.contains("service app-with-refused-engine: binds refused service refused-engine")
        }),
        "{logged:?}"
    );
    assert!(
        logged.iter().any(|l| {
            l.contains("service app-with-refused-binding: binds refused service refused-binding")
        }),
        "{logged:?}"
    );
    assert!(
        !logged
            .iter()
            .any(|l| l.contains("is not a Worker") || l.contains("could not initialize")),
        "{logged:?}"
    );
}

#[test]
fn single_threaded_auto_wires_workflow_namespace() {
    let dir = TempDir::new("single-thread-auto-wf");
    let good_key = workflow_namespace_key("auto-wf");
    let words = config_words(|root| {
        let mut services = root.init_services(4);
        init_disk_service(services.reborrow().get(0), "storage", dir.path_str());
        init_do_worker(
            services.reborrow().get(1),
            "wf-engine",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_binding(services.reborrow().get(2), "wf-binding", "storage");
        init_workflow_app(
            services.reborrow().get(3),
            "wf-good",
            &WorkflowAppSpec {
                engine_service: "wf-engine",
                workflow_name: "auto-wf",
                missing_binding: false,
            },
        );
    });

    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let factory = Rc::new(Factory::new(
        ffi::factory_new(
            &PROCESS,
            io.clone(),
            ffi::encoded_config_new(words),
            &test_factory_options(false, true),
        )
        .unwrap(),
    ));
    let result = runtime.block_on(async move {
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            quiet_reporter(&[]),
            WorkerConfigs::Coordinator(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        let ns = server
            .worker("wf-good")
            .unwrap()
            .namespace(&good_key)
            .expect("SingleThreadedAuto must initialize workflow namespace");
        assert!(ns.is_linked());
        assert!(
            ns.apply_forwarded_alarm("deadbeef", None, None).is_ok(),
            "SingleThreadedAuto must own metadata.sqlite for workflow namespace"
        );
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
}

fn mixed_in_memory_workflow_config(storage_dir: &str) -> Vec<u64> {
    const MIXED_WORKFLOW_APP: &str = r#"
import { DurableObject, WorkflowEntrypoint } from "cloudflare:workers";

export class Box extends DurableObject {}

export class Flow extends WorkflowEntrypoint {
  run() {
    return "ok";
  }
}

export default {
  fetch() {
    return new Response("ok");
  }
};
"#;
    config_words(|root| {
        let mut services = root.init_services(6);
        init_disk_service(services.reborrow().get(0), "storage", storage_dir);
        init_do_worker(
            services.reborrow().get(1),
            "wf-engine",
            &DoWorkerSpec {
                local_disk: Some("storage"),
                ..DoWorkerSpec::default()
            },
        );
        init_workflow_binding(services.reborrow().get(2), "wf-binding", "storage");
        // App worker with BOTH its own inMemory DO namespace and a Workflows engine backed by a
        // localDisk bindingService.
        {
            let mut app = services.reborrow().get(3);
            app.set_name("wf-with-inmem-do");
            let mut worker = app.init_worker();
            worker.set_compatibility_date("2025-02-23");
            let mut flags = worker.reborrow().init_compatibility_flags(1);
            flags.set(0, "enable_ctx_exports");
            worker
                .reborrow()
                .init_durable_object_storage()
                .set_in_memory(());
            let mut ns = worker.reborrow().init_durable_object_namespaces(1).get(0);
            ns.set_class_name("Box");
            ns.set_unique_key("app-inmem-do");
            let mut engine = worker.reborrow().init_workflows_engine();
            {
                let mut actor_class = engine.reborrow().init_actor_class();
                actor_class.set_name("wf-engine");
                actor_class.set_entrypoint("Box");
            }
            {
                let mut wf = engine.init_workflows(1).get(0);
                wf.set_class_name("Flow");
                wf.set_name("mixed-wf");
                wf.init_binding_service().set_name("wf-binding");
            }
            let mut modules = worker.init_modules(1);
            modules.reborrow().get(0).set_name("worker.js");
            modules.reborrow().get(0).set_es_module(MIXED_WORKFLOW_APP);
        }
        // A Workflow bindingService itself with inMemory storage must still be rejected.
        {
            let mut bad_binding = services.reborrow().get(4);
            bad_binding.set_name("inmem-wf-binding");
            let mut worker = bad_binding.init_worker();
            worker.set_compatibility_date("2025-02-23");
            worker
                .reborrow()
                .init_durable_object_storage()
                .set_in_memory(());
            let mut modules = worker.init_modules(1);
            modules.reborrow().get(0).set_name("worker.js");
            modules
                .reborrow()
                .get(0)
                .set_es_module(MINIMAL_WORKFLOW_BINDING);
        }
        init_workflow_app_with_binding(
            services.reborrow().get(5),
            "wf-inmem-binding-app",
            &WorkflowAppSpec {
                engine_service: "wf-engine",
                workflow_name: "inmem-binding-wf",
                missing_binding: false,
            },
            "inmem-wf-binding",
        );
    })
}

#[test]
fn multithreaded_in_memory_do_coexists_with_workflows_on_app_worker() {
    let dir = TempDir::new("mt-inmem-wf");
    let mixed_wf_key = workflow_namespace_key("mixed-wf");
    let bad_wf_key = workflow_namespace_key("inmem-binding-wf");
    let words = mixed_in_memory_workflow_config(dir.path_str());

    let deployments = Deployments {
        services: HashMap::from([(
            "wf-inmem-binding-app".to_owned(),
            "dep-inmem-binding".to_owned(),
        )]),
        ..Deployments::default()
    };
    let (report, errors, logged) = cluster_reporter(deployments);

    let pool = WorkerPool::new(2);
    let (alarm_hub, _rx) = AlarmHub::new();
    let role = MultithreadRole::Worker {
        worker_id: 0,
        worker_count: 2,
        pool,
        alarm_hub,
        sessions: Rc::new(LoopSessions::new()),
    };
    let options = StartOptions {
        experimental: false,
        multithread: Some(role),
        broken_services: HashSet::new(),
    };
    start_test_server(words, report, options, move |server| {
        assert!(!server.report().refuses());
        assert!(!server.report().is_broken("wf-with-inmem-do"));

        let app = server.worker("wf-with-inmem-do").unwrap();
        let inmem_ns = app
            .namespace("Box")
            .expect("app worker's own inMemory DO namespace should exist");
        assert!(inmem_ns.is_linked());
        assert!(Rc::ptr_eq(
            server.namespace_by_unique_key("app-inmem-do").unwrap(),
            &inmem_ns
        ));

        let wf_ns = app
            .namespace(&mixed_wf_key)
            .expect("app worker's localDisk Workflow namespace should exist");
        assert!(wf_ns.is_linked());
        assert!(Rc::ptr_eq(
            server.namespace_by_unique_key(&mixed_wf_key).unwrap(),
            &wf_ns
        ));

        assert!(server.namespace_by_unique_key(&bad_wf_key).is_none());
    });
    assert!(errors.borrow().is_empty(), "{:?}", errors.borrow());
    let logged = logged.borrow();
    assert!(
        logged.iter().any(|l| {
            l.contains("inmem-binding-wf")
                && l.contains(
                    "durableObjectStorage.localDisk; in-memory and absent storage are unsupported",
                )
        }),
        "{logged:?}"
    );
}

#[test]
fn refused_node_services_are_never_built_even_with_a_tolerant_reporter() {
    let (strict, _, _) = deployment_reporter();
    strict.refuse_in("main", "unsupported");
    assert!(strict.refuses());
    assert!(strict.is_refused("main"));

    let warnings = Rc::new(RefCell::new(Vec::new()));
    let sink = Rc::clone(&warnings);
    let report = Reporter::new(
        Box::new(|_| {}),
        Box::new(move |w| sink.borrow_mut().push(w)),
        true,
    );
    report.refuse_in("main", "unsupported");
    assert!(!report.refuses());
    assert!(!report.is_broken("main"));
    for _ in 0..2 {
        assert!(report.is_refused("main"));
        report.warn_binds_refused(None, "main");
        report.warn_binds_refused(Some("router"), "main");
    }
    assert_eq!(
        *warnings.borrow(),
        [
            "a socket binds refused service main",
            "service router: binds refused service main",
        ]
    );
}

fn init_kv_worker(
    mut service: service::Builder<'_>,
    name: &str,
    unique_key: &str,
    blobs_disk: &str,
    cache_disk: &str,
    wrapper: bool,
) {
    service.set_name(name);
    let mut w = service.init_worker();
    w.set_compatibility_date("2026-01-01");
    if wrapper {
        let mut modules = w.reborrow().init_modules(2);
        let mut m0 = modules.reborrow().get(0);
        m0.set_name("wrapper.js");
        m0.set_es_module("export { default, KVNamespace } from './kv.js';");
        let mut m1 = modules.get(1);
        m1.set_name("kv.js");
        m1.set_bundled("/workerd/kv.js");
    } else {
        let mut m = w.reborrow().init_modules(1).get(0);
        m.set_name("kv.js");
        m.set_bundled("/workerd/kv.js");
    }
    let mut bindings = w.reborrow().init_bindings(3);
    let mut shard = bindings.reborrow().get(0);
    shard.set_name("SHARD");
    shard
        .init_durable_object_namespace()
        .set_class_name("KVNamespace");
    let mut blobs = bindings.reborrow().get(1);
    blobs.set_name("BLOBS");
    blobs.init_service().set_name(blobs_disk);
    let mut cache = bindings.get(2);
    cache.set_name("BLOB_CACHE");
    cache.init_service().set_name(cache_disk);
    let mut ns = w.reborrow().init_durable_object_namespaces(1).get(0);
    ns.set_class_name("KVNamespace");
    ns.set_unique_key(unique_key);
    ns.set_enable_sql(true);
    w.get_durable_object_storage().set_local_disk(blobs_disk);
}

#[test]
fn kv_blob_cache_dirs_finds_direct_and_wrapped_kv_workers_and_deduplicates() {
    let base = TempDir::new("kv-blob-cache-dirs");
    let cache_a = base.0.join("cache-a");
    let cache_b = base.0.join("cache-b");
    let readonly = base.0.join("readonly");
    let non_kv = base.0.join("non-kv");
    for dir in [&cache_a, &cache_b, &readonly, &non_kv] {
        std::fs::create_dir_all(dir).unwrap();
    }

    let words = {
        let mut message = capnp::message::Builder::new_default();
        let config = message.init_root::<config::Builder>();
        let mut services = config.init_services(9);

        let set_disk = |mut s: service::Builder<'_>, name: &str, path: &PathBuf, writable: bool| {
            s.set_name(name);
            let mut d = s.init_disk();
            d.set_path(path.to_str().unwrap());
            d.set_writable(writable);
        };
        set_disk(services.reborrow().get(0), "disk-a", &cache_a, true);
        set_disk(services.reborrow().get(1), "disk-b", &cache_b, true);
        set_disk(services.reborrow().get(2), "disk-ro", &readonly, false);
        set_disk(services.reborrow().get(3), "disk-non-kv", &non_kv, true);

        init_kv_worker(
            services.reborrow().get(4),
            "kv-direct",
            "kv-direct-ns",
            "disk-a",
            "disk-a",
            false,
        );
        init_kv_worker(
            services.reborrow().get(5),
            "kv-dup",
            "kv-dup-ns",
            "disk-a",
            "disk-a",
            false,
        );
        init_kv_worker(
            services.reborrow().get(6),
            "kv-wrapped",
            "kv-wrapped-ns",
            "disk-b",
            "disk-b",
            true,
        );
        init_kv_worker(
            services.reborrow().get(7),
            "kv-ro",
            "kv-ro-ns",
            "disk-a",
            "disk-ro",
            false,
        );

        let mut plain = services.get(8);
        plain.set_name("plain");
        let mut w = plain.init_worker();
        w.set_compatibility_date("2026-01-01");
        let mut m = w.reborrow().init_modules(1).get(0);
        m.set_name("index.js");
        m.set_es_module("export default { fetch() { return new Response('ok'); } };");
        let mut cache = w.init_bindings(1).get(0);
        cache.set_name("BLOB_CACHE");
        cache.init_service().set_name("disk-non-kv");

        to_words(&message)
    };

    let (report, errors) = collecting_reporter();
    let mut expected = vec![
        std::fs::canonicalize(&cache_a).unwrap().join("c"),
        std::fs::canonicalize(&cache_b).unwrap().join("c"),
    ];
    expected.sort();
    start_test_server(
        words,
        report,
        StartOptions {
            experimental: true,
            ..StartOptions::default()
        },
        move |server| {
            let message = server.factory().config().unwrap();
            let config = message.get_root::<config::Reader>().unwrap();
            let dirs = kv_blob_cache_dirs(config, &server.services, server.report()).unwrap();
            assert_eq!(dirs, expected);
            assert!(server.blob_cache_sweeper.get().is_some());
        },
    );
    assert!(errors.borrow().is_empty(), "{:?}", errors.borrow());
}

#[test]
fn kv_blob_cache_dirs_uses_winning_duplicate_service() {
    let base = TempDir::new("kv-blob-cache-dup");
    let shadowed_dir = base.0.join("shadowed");
    let winning_dir = base.0.join("winning");
    std::fs::create_dir_all(&shadowed_dir).unwrap();
    std::fs::create_dir_all(&winning_dir).unwrap();

    let words = config_words(|root| {
        let mut services = root.init_services(4);
        init_disk_service(
            services.reborrow().get(0),
            "disk-shadowed",
            shadowed_dir.to_str().unwrap(),
        );
        init_disk_service(
            services.reborrow().get(1),
            "disk-winning",
            winning_dir.to_str().unwrap(),
        );
        init_kv_worker(
            services.reborrow().get(2),
            "kv",
            "kv-dup-ns",
            "disk-shadowed",
            "disk-shadowed",
            false,
        );
        init_kv_worker(
            services.reborrow().get(3),
            "kv",
            "kv-dup-ns",
            "disk-winning",
            "disk-winning",
            false,
        );
    });

    let (report, _) = collecting_reporter();
    let expected = vec![std::fs::canonicalize(&winning_dir).unwrap().join("c")];
    start_test_server(
        words,
        report,
        StartOptions {
            experimental: true,
            ..StartOptions::default()
        },
        move |server| {
            let message = server.factory().config().unwrap();
            let config = message.get_root::<config::Reader>().unwrap();
            let dirs = kv_blob_cache_dirs(config, &server.services, server.report()).unwrap();
            assert_eq!(dirs, expected);
        },
    );
}

#[test]
fn factory_bundled_process_id_shares_only_when_requested() {
    let words = config_words(|_| {});
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let encoded = ffi::encoded_config_new(words);

    let shared_opts = test_factory_options(false, false);
    let mut private_opts = test_factory_options(false, false);
    private_opts.share_process_state = false;

    let f_shared_a = Factory::new(
        ffi::factory_new(&PROCESS, io.clone(), encoded.clone(), &shared_opts).unwrap(),
    );
    let f_shared_b = Factory::new(
        ffi::factory_new(&PROCESS, io.clone(), encoded.clone(), &shared_opts).unwrap(),
    );
    let f_private_a = Factory::new(
        ffi::factory_new(&PROCESS, io.clone(), encoded.clone(), &private_opts).unwrap(),
    );
    let f_private_b =
        Factory::new(ffi::factory_new(&PROCESS, io.clone(), encoded, &private_opts).unwrap());

    let shared_a = f_shared_a.bundled_process_id();
    let shared_b = f_shared_b.bundled_process_id();
    let private_a = f_private_a.bundled_process_id();
    let private_b = f_private_b.bundled_process_id();

    assert_eq!(shared_a.len(), 36);
    assert_eq!(shared_a, shared_b);
    assert_eq!(private_a.len(), 36);
    assert_eq!(private_b.len(), 36);
    assert_ne!(private_a, shared_a);
    assert_ne!(private_b, shared_a);
    assert_ne!(private_a, private_b);

    drop((f_shared_a, f_shared_b, f_private_a, f_private_b));
    drop(io);
    drop(runtime);
}

#[test]
fn server_start_cleans_stale_kv_blob_cache_generations_in_background() {
    let base = TempDir::new("kv-blob-cache-clean");
    let root = base.0.join("cache");
    let cache = root.join("c");
    let old_gen = cache.join("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee");
    let stale_flat = cache.join(format!("{}-b-{}", "a".repeat(64), "b".repeat(64)));
    std::fs::create_dir_all(&old_gen).unwrap();
    std::fs::write(old_gen.join("old-blob"), b"prior-gen-blob").unwrap();
    std::fs::write(&stale_flat, b"prior-flat-blob").unwrap();

    let words = config_words(|cfg| {
        let mut services = cfg.init_services(2);
        init_disk_service(services.reborrow().get(0), "disk", root.to_str().unwrap());
        init_kv_worker(
            services.reborrow().get(1),
            "kv",
            "kv-clean-ns",
            "disk",
            "disk",
            false,
        );
    });

    let (report, errors) = collecting_reporter();
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(true, false),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let current_gen_dir = cache.join(factory.bundled_process_id());
    std::fs::create_dir_all(&current_gen_dir).unwrap();
    let active_blob = current_gen_dir.join(format!("{}-b-{}", "c".repeat(64), "d".repeat(64)));
    std::fs::write(&active_blob, b"current-gen-blob").unwrap();

    let result = runtime.block_on(async move {
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        assert!(server.blob_cache_sweeper.get().is_some());

        for _ in 0..200 {
            if !old_gen.exists() && !stale_flat.exists() {
                break;
            }
            factory.sleep(Duration::from_millis(25)).await;
        }
        assert!(!old_gen.exists(), "stale generation should be cleaned");
        assert!(!stale_flat.exists(), "stale flat blob should be cleaned");
        assert!(active_blob.exists(), "active generation must be preserved");

        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
    assert!(errors.borrow().is_empty(), "{:?}", errors.borrow());
}

#[cfg(unix)]
#[test]
fn server_start_tolerates_symlinked_kv_blob_cache_without_touching_target() {
    let base = TempDir::new("kv-blob-cache-symlink");
    // Name the symlinked root before the real root so `kv_blob_cache_dirs` (sorted `BTreeSet`)
    // visits `a-symlink-cache/c` before `z-real-cache/c`: waiting for `z-real-cache`'s stale
    // generation to be cleaned deterministically proves the startup pass ran past the symlink.
    let symlink_root = base.0.join("a-symlink-cache");
    let real_root = base.0.join("z-real-cache");
    let ext = base.0.join("external");
    std::fs::create_dir_all(&symlink_root).unwrap();
    std::fs::create_dir_all(&ext).unwrap();
    let ext_file = ext.join("keep.txt");
    std::fs::write(&ext_file, b"keep").unwrap();
    let cache_link = symlink_root.join("c");
    std::os::unix::fs::symlink(&ext, &cache_link).unwrap();

    let real_old_gen = real_root
        .join("c")
        .join("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee");
    std::fs::create_dir_all(&real_old_gen).unwrap();
    std::fs::write(real_old_gen.join("old-blob"), b"stale").unwrap();
    assert!(
        std::fs::canonicalize(&symlink_root).unwrap() < std::fs::canonicalize(&real_root).unwrap()
    );

    let words = config_words(|cfg| {
        let mut services = cfg.init_services(4);
        init_disk_service(
            services.reborrow().get(0),
            "disk-symlink",
            symlink_root.to_str().unwrap(),
        );
        init_disk_service(
            services.reborrow().get(1),
            "disk-real",
            real_root.to_str().unwrap(),
        );
        init_kv_worker(
            services.reborrow().get(2),
            "kv-symlink",
            "kv-symlink-ns",
            "disk-symlink",
            "disk-symlink",
            false,
        );
        init_kv_worker(
            services.reborrow().get(3),
            "kv-real",
            "kv-real-ns",
            "disk-real",
            "disk-real",
            false,
        );
    });

    let (report, errors) = collecting_reporter();
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(runtime.context()).unwrap();
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(true, false),
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .unwrap();
        assert!(server.blob_cache_sweeper.get().is_some());
        for _ in 0..200 {
            if !real_old_gen.exists() {
                break;
            }
            factory.sleep(Duration::from_millis(25)).await;
        }
        assert!(
            !real_old_gen.exists(),
            "stale generation in second root should be cleaned"
        );
        assert!(cache_link.symlink_metadata().is_ok());
        assert_eq!(std::fs::read(&ext_file).unwrap(), b"keep");
        drop(server);
        crate::entry::shutdown(factory).await.unwrap();
        drop(io);
    });
    drop(runtime);
    result.unwrap();
    assert!(errors.borrow().is_empty(), "{:?}", errors.borrow());
}
