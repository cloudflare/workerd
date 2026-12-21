// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use workerd_capnp::service;
use workerd_capnp::service_designator;
use workerd_capnp::worker;

use super::super::named_config;
use super::super::tests::MAIN;
use super::super::tests::bound_entries;
use super::super::tests::load;
use super::super::tests::load_with_env;
use super::super::tests::project;
use super::super::tests::read;
use super::super::*;
use super::*;
use crate::wasm::tests::module;
use crate::wasm::tests::source_mapping_url;

/// The Durable Object classes of `w`, each as its name, key and whether it is SQLite-backed.
fn do_classes(w: Wrangler) -> Result<Vec<(String, String, bool)>, String> {
    let bound = w.durable_objects.map_or_default(|d| d.bindings);
    let classes = classes(w.exports, &w.migrations, &bound)?;
    Ok(classes
        .into_iter()
        .map(|c| (c.name, c.key, c.sqlite))
        .collect())
}

fn load_project(files: &[(&str, &str)]) -> Result<Config, String> {
    let dir = project(files);
    load(
        dir.join("wrangler.jsonc").to_str().unwrap(),
        &Process::new(None, None, Vec::new()),
        &RunOptions::default(),
        None,
        true,
    )
}

#[test]
fn a_build_output_translates_as_its_wrangler_config_does() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "bundle/index.js", "no_bundle": true,
                 "compatibility_date": "2026-01-01", "compatibility_flags": ["nodejs_compat"],
                 "vars": { "GREETING": "hi", "N": 3 },
                 "secrets": { "required": ["SECRET"] },
                 "kv_namespaces": [{ "binding": "KV", "id": "kv1" }],
                 "r2_buckets": [{ "binding": "BUCKET", "bucket_name": "b1" }],
                 "d1_databases": [{ "binding": "DB", "database_id": "db1" }],
                 "durable_objects": { "bindings": [{ "name": "COUNTER", "class_name": "Counter" }] },
                 "exports": { "Counter": { "type": "durable-object", "storage": "sqlite" } },
                 "queues": { "producers": [{ "binding": "JOBS", "queue": "jobs" }],
                             "consumers": [{ "queue": "jobs", "max_batch_size": 5 }] },
                 "workflows": [{ "binding": "FLOW", "name": "flow", "class_name": "Flow",
                                 "limits": { "steps": 5 } }],
                 "ratelimits": [{ "name": "LIMIT", "namespace_id": "1001",
                                  "simple": { "limit": 10, "period": 60 } }],
                 "secrets_store_secrets": [{ "binding": "KEY", "store_id": "s1",
                                             "secret_name": "key" }],
                 "triggers": { "crons": ["*/5 * * * *"] },
                 "assets": { "directory": "assets", "binding": "ASSETS", "html_handling": "none" } }"#,
        ),
        (
            "worker.config.json",
            r#"{ "name": "app", "compatibilityDate": "2026-01-01",
                 "compatibilityFlags": ["nodejs_compat"],
                 "env": {
                   "GREETING": { "type": "text", "value": "hi" },
                   "N": { "type": "json", "value": 3 },
                   "SECRET": { "type": "secret" },
                   "KV": { "type": "kv", "id": "kv1" },
                   "BUCKET": { "type": "r2", "name": "b1" },
                   "DB": { "type": "d1", "id": "db1" },
                   "COUNTER": { "type": "durable-object", "worker": "app", "exportName": "Counter" },
                   "JOBS": { "type": "queue", "name": "jobs" },
                   "FLOW": { "type": "workflow", "name": "flow", "worker": "app",
                             "exportName": "Flow" },
                   "LIMIT": { "type": "rate-limit", "namespace": "1001",
                              "simple": { "limit": 10, "period": 60 } },
                   "KEY": { "type": "secrets-store-secret", "storeId": "s1", "secretName": "key" },
                   "ASSETS": { "type": "assets" } },
                 "exports": {
                   "Counter": { "type": "durable-object", "storage": "sqlite" },
                   "Flow": { "type": "workflow", "name": "flow", "limits": { "steps": 5 } },
                   "default": { "type": "worker" } },
                 "triggers": [
                   { "type": "scheduled", "schedule": "*/5 * * * *" },
                   { "type": "queue", "name": "jobs", "maxBatchSize": 5 },
                   { "type": "fetch", "pattern": "example.com/*" } ],
                 "assets": { "htmlHandling": "none" },
                 "observability": { "enabled": true },
                 "newField": 1,
                 "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#,
        ),
        ("bundle/index.js", MAIN),
        ("bundle/lib/util.js", "export const x = 1"),
        ("bundle/index.js.map", "{}"),
        ("assets/index.html", "hi"),
    ]);
    let words = |file: &str| {
        load_with_env(
            dir.join(file).to_str().unwrap(),
            true,
            &Vars::default(),
            &|n| n == "SECRET",
        )
        .unwrap()
        .into_words()
    };
    assert_eq!(words("worker.config.json"), words("wrangler.jsonc"));
}

#[test]
fn a_build_output_that_workerd_cannot_read_gives_way_to_wrangler_json() {
    for output in [
        ".cloudflare/output/v0/workers/default/worker.config.json",
        ".cloudflare/output/v1/workers/other/worker.config.json",
    ] {
        let dir = project(&[(output, "{}"), ("wrangler.json", "{}")]);
        let wrangler = dir.join("wrangler.json");
        let path = dir.to_str().unwrap();
        assert_eq!(named_config(path).unwrap().unwrap(), wrangler);
        let project = crate::deploy::project(path, false).unwrap();
        assert_eq!(project, crate::deploy::Project::Worker(wrangler));
    }
}

#[test]
fn jsonc_comments_and_trailing_commas() {
    let src = r#"{
      // a comment
      "url": "https://example.com//x", /* block */
      "quote": "a \" // not a comment",
      "list": [1, 2,],
    }"#;
    let v: Value = serde_json::from_str(&strip_jsonc(src)).unwrap();
    assert_eq!(v["url"], "https://example.com//x");
    assert_eq!(v["quote"], "a \" // not a comment");
    assert_eq!(v["list"], serde_json::json!([1, 2]));
}

#[test]
fn hello() {
    let message = read(
        load_project(&[
            (
                "wrangler.jsonc",
                r#"{ "name": "hello", "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                     "vars": { "GREETING": "hi", "N": 3 } }"#,
            ),
            (
                "index.js",
                "export default { fetch() { return new Response('hi') } }",
            ),
            ("lib/util.js", "export const x = 1"),
            ("README.md", "not a module"),
        ])
        .unwrap(),
    );
    let config = message.get_root::<config::Reader>().unwrap();
    let services = config.get_services().unwrap();
    assert_eq!(services.len(), 2);
    let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
        panic!("expected a worker service")
    };
    let worker = worker.unwrap();
    let worker::Which::Modules(modules) = worker.which().unwrap() else {
        panic!("expected a modules worker")
    };
    let names: Vec<_> = modules
        .unwrap()
        .iter()
        .map(|m| m.get_name().unwrap().to_string().unwrap())
        .collect();
    assert_eq!(names, ["index.js", "lib/util.js"]);
    let bindings = worker.get_bindings().unwrap();
    assert_eq!(bindings.get(0).get_name().unwrap(), "GREETING");
    assert_eq!(bindings.get(1).get_name().unwrap(), "N");
    let socket = config.get_sockets().unwrap().get(0);
    assert_eq!(socket.get_address().unwrap(), "localhost:8787");
    assert_eq!(socket.get_service().unwrap().get_name().unwrap(), "hello");
}

#[test]
fn a_project_directory_names_its_config() {
    const MAIN: (&str, &str) = (
        "index.js",
        "export default { fetch() { return new Response('hi') } }",
    );
    let wrangler_json = |name: &str| {
        format!(
            r#"{{ "name": "{name}", "main": "index.js", "compatibility_date": "2026-01-01",
                  "no_bundle": true }}"#
        )
    };
    let served = |dir: &Path| {
        let path = named_config(dir.to_str().unwrap()).unwrap().unwrap();
        let message = read(
            load(
                path.to_str().unwrap(),
                &Process::new(None, None, Vec::new()),
                &RunOptions::default(),
                None,
                false,
            )
            .unwrap(),
        );
        let config = message.get_root::<config::Reader>().unwrap();
        let service = config.get_services().unwrap().get(0);
        (path, service.get_name().unwrap().to_string().unwrap())
    };

    // wrangler.json comes first, as in wrangler.
    let json = wrangler_json("from-json");
    let jsonc = wrangler_json("from-jsonc");
    let dir = project(&[("wrangler.json", &json), ("wrangler.jsonc", &jsonc), MAIN]);
    assert_eq!(
        served(&dir),
        (dir.join("wrangler.json"), "from-json".to_owned())
    );

    let dir = project(&[("wrangler.jsonc", &jsonc), MAIN]);
    assert_eq!(
        served(&dir),
        (dir.join("wrangler.jsonc"), "from-jsonc".to_owned())
    );

    let dir = project(&[MAIN]);
    let error = named_config(dir.to_str().unwrap()).unwrap_err();
    assert_eq!(
        error,
        format!(
            "{} does not contain .cloudflare/output, wrangler.json or wrangler.jsonc.",
            dir.display()
        )
    );
}

#[test]
fn a_file_names_a_wrangler_config_by_its_extension() {
    let dir = project(&[
        ("app.jsonc", "{}"),
        ("config.capnp", ""),
        ("toml/wrangler.toml", ""),
    ]);
    let app = dir.join("app.jsonc");
    assert_eq!(named_config(app.to_str().unwrap()), Ok(Some(app.clone())));
    let capnp = dir.join("config.capnp");
    assert_eq!(named_config(capnp.to_str().unwrap()), Ok(None));
    let toml = dir.join("toml/wrangler.toml");
    let toml = toml.to_str().unwrap();
    assert_eq!(
        named_config(toml),
        Err(format!(
            "{toml}: wrangler.toml is not supported. Convert it to wrangler.jsonc."
        ))
    );
    let missing = dir.join("missing.json");
    let missing = missing.to_str().unwrap();
    assert_eq!(
        named_config(missing),
        Err(format!("{missing}: No such file."))
    );
}

#[test]
fn deploy_only_fields_are_ignored_and_other_fields_are_errors() {
    const MAIN: (&str, &str) = (
        "index.js",
        "export default { fetch() { return new Response('hi') } }",
    );
    let config = r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
        "observability": { "enabled": true }, "account_id": "a", "workers_dev": false,
        "preview_urls": false, "routes": [{ "pattern": "example.com", "custom_domain": true }],
        "route": "example.com/*", "upload_source_maps": true, "logpush": true }"#;
    load_project(&[("wrangler.jsonc", config), MAIN]).unwrap();
    let wrangler: Wrangler = serde_json::from_str(config).unwrap();
    assert_eq!(
        deploy_only(&wrangler),
        [
            "observability",
            "account_id",
            "workers_dev",
            "preview_urls",
            "routes",
            "route",
            "upload_source_maps",
            "logpush"
        ]
    );
    let containers = r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
        "no_bundle": true, "containers": [] }"#;
    let Err(error) = load_project(&[("wrangler.jsonc", containers), MAIN]) else {
        panic!("containers loaded");
    };
    assert!(error.contains("unknown field `containers`"), "{error}");
}

#[test]
fn durable_objects() {
    let message = read(
        load_project(&[
            (
                "wrangler.jsonc",
                r#"{
                  "name": "counter",
                  "main": "index.js",
                  "compatibility_date": "2026-01-01",
                  "no_bundle": true,
                  "durable_objects": {
                    "bindings": [{ "name": "COUNTER", "class_name": "Counter" }],
                  },
                  "migrations": [
                    { "tag": "v1", "new_sqlite_classes": ["Old"] },
                    { "tag": "v2", "renamed_classes": [{ "from": "Old", "to": "Counter" }] },
                  ],
                }"#,
            ),
            ("index.js", "export class Counter {}"),
        ])
        .unwrap(),
    );
    let config = message.get_root::<config::Reader>().unwrap();
    let services = config.get_services().unwrap();
    assert_eq!(services.len(), 3);
    let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
        panic!("expected a worker service")
    };
    let worker = worker.unwrap();
    let binding = worker.get_bindings().unwrap().get(0);
    assert_eq!(binding.get_name().unwrap(), "COUNTER");
    let worker::binding::Which::DurableObjectNamespace(target) = binding.which().unwrap() else {
        panic!("expected a durable object binding")
    };
    assert_eq!(target.unwrap().get_class_name().unwrap(), "Counter");
    let ns = worker.get_durable_object_namespaces().unwrap().get(0);
    assert_eq!(ns.get_class_name().unwrap(), "Counter");
    // Renamed, the class keeps the storage it was created with.
    let worker::durable_object_namespace::Which::UniqueKey(key) = ns.which().unwrap() else {
        panic!("expected a unique key")
    };
    assert_eq!(key.unwrap(), "counter-Old");
    assert!(ns.get_enable_sql());
    assert_eq!(services.get(1).get_name().unwrap(), "counter-do-storage");
}

#[test]
fn a_deployment_holds_only_the_worker() {
    const COUNTER: &str = r#"{
      "name": "counter",
      "main": "index.js",
      "compatibility_date": "2026-01-01",
      "no_bundle": true,
      "durable_objects": { "bindings": [{ "name": "COUNTER", "class_name": "Counter" }] },
      "migrations": [{ "tag": "v1", "new_sqlite_classes": ["Counter"] }],
    }"#;
    let dir = project(&[
        ("wrangler.jsonc", COUNTER),
        ("index.js", "export class Counter {}"),
    ]);
    let path = dir.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    for (given, name) in [(None, "counter"), (Some("staging"), "staging")] {
        let (loaded, config) = load_deployment(path.to_str().unwrap(), given, &process).unwrap();
        assert_eq!(loaded, name);
        let message = read(config);
        let config = message.get_root::<config::Reader>().unwrap();
        assert!(!config.has_sockets());
        let services = config.get_services().unwrap();
        assert_eq!(services.len(), 1);
        // Named after the deployment, as its classes' storage keys are, so that the same project
        // deployed under two names composes.
        assert_eq!(services.get(0).get_name().unwrap(), name);
        let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
            panic!("expected a worker service")
        };
        let worker = worker.unwrap();
        let ns = worker.get_durable_object_namespaces().unwrap().get(0);
        let worker::durable_object_namespace::Which::UniqueKey(key) = ns.which().unwrap() else {
            panic!("expected a unique key")
        };
        assert_eq!(key.unwrap(), format!("{name}-Counter"));
        let worker::durable_object_storage::Which::LocalDisk(disk) =
            worker.get_durable_object_storage().which().unwrap()
        else {
            panic!("expected local disk storage")
        };
        assert_eq!(disk.unwrap(), CLUSTER_STORAGE);
    }
    assert!(!dir.join(".cloudflare/state").exists());

    let unnamed = project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true }"#,
        ),
        ("index.js", "export default {}"),
    ]);
    let path = unnamed.join("wrangler.jsonc");
    let Err(error) = load_deployment(path.to_str().unwrap(), None, &process) else {
        panic!("expected an error")
    };
    assert!(error.contains("--name"), "{error}");
    let (name, _) = load_deployment(path.to_str().unwrap(), Some("app"), &process).unwrap();
    assert_eq!(name, "app");
}

/// A project named `name` with a Counter Durable Object.
fn counter_project(name: &str) -> PathBuf {
    project(&[
        (
            "wrangler.jsonc",
            &format!(
                r#"{{ "name": "{name}", "main": "index.js", "compatibility_date": "2026-01-01",
                     "no_bundle": true,
                     "durable_objects": {{ "bindings": [{{ "name": "C", "class_name": "Counter" }}] }} }}"#
            ),
        ),
        ("index.js", "export class Counter {}"),
    ])
}

/// The options of `serve --cluster-addr`.
fn joining() -> RunOptions {
    RunOptions {
        cluster_address: Some("127.0.0.1:0".to_owned()),
        ..RunOptions::default()
    }
}

/// A directory for `--data-dir`, not yet created, outside any project.
fn data_dir() -> PathBuf {
    std::path::absolute(project(&[]).join("data")).unwrap()
}

/// The name and path of the disk service that the worker in `config` stores Durable Objects on.
fn storage_of(config: Config) -> (String, String) {
    let message = read(config);
    let config = message.get_root::<config::Reader>().unwrap();
    let services = config.get_services().unwrap();
    let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
        panic!("expected a worker service")
    };
    let worker::durable_object_storage::Which::LocalDisk(disk) = worker
        .unwrap()
        .get_durable_object_storage()
        .which()
        .unwrap()
    else {
        panic!("expected local disk storage")
    };
    let storage = services.get(1);
    assert_eq!(storage.get_name().unwrap(), disk.unwrap());
    let service::Which::Disk(path) = storage.which().unwrap() else {
        panic!("expected a disk service")
    };
    (
        storage.get_name().unwrap().to_string().unwrap(),
        path.unwrap().get_path().unwrap().to_string().unwrap(),
    )
}

#[test]
fn durable_objects_in_a_cluster_are_stored_on_do_storage() {
    let dir = counter_project("counter");
    let path = dir.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    let config = load(path.to_str().unwrap(), &process, &joining(), None, true).unwrap();
    // As the translation makes it: absolute, not canonical, so on Windows not `\\?\`.
    let state = std::path::absolute(&dir)
        .unwrap()
        .join(".cloudflare/state/workerd/v1");
    assert_eq!(
        storage_of(config),
        (
            CLUSTER_STORAGE.to_owned(),
            state.join("do").to_string_lossy().into_owned()
        )
    );
    assert!(state.join("do").is_dir());
}

#[test]
fn a_data_dir_holds_durable_objects_outside_the_project() {
    let process = Process::new(None, None, Vec::new());
    // Joined, apart from the bundled services' directories, which a deployment's storage key could
    // name.
    for (options, service, dir) in [
        (joining(), CLUSTER_STORAGE, Some("do")),
        (RunOptions::default(), "counter-do-storage", None),
    ] {
        let project = counter_project("counter");
        let path = project.join("wrangler.jsonc");
        let data = data_dir();
        let config = load(
            path.to_str().unwrap(),
            &process,
            &options,
            Some(&data),
            true,
        )
        .unwrap();
        let disk = dir.map_or_else(|| data.clone(), |dir| data.join(dir));
        assert_eq!(
            storage_of(config),
            (service.to_owned(), disk.to_string_lossy().into_owned())
        );
        assert!(disk.is_dir());
        assert!(!project.join(".cloudflare").exists());
    }
}

#[test]
fn a_relative_data_dir_is_made_absolute() {
    let project = std::path::absolute(counter_project("counter")).unwrap();
    let path = project.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    // Relative to the working directory, which the crate's tests, run one at a time, may change.
    let cwd = std::env::current_dir().unwrap();
    std::env::set_current_dir(&project).unwrap();
    let config = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        Some(Path::new("data")),
        true,
    );
    std::env::set_current_dir(cwd).unwrap();
    assert_eq!(
        storage_of(config.unwrap()).1,
        project.join("data").to_string_lossy().into_owned()
    );
}

#[test]
fn a_project_in_a_cluster_cannot_be_named_after_its_storage() {
    let path = counter_project(CLUSTER_STORAGE).join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    let Err(error) = load(path.to_str().unwrap(), &process, &joining(), None, true) else {
        panic!("expected an error")
    };
    assert_eq!(
        error,
        "name: \"do-storage\" is the name of the disk service that holds the Durable Objects in a \
         cluster. Choose another name."
    );
    // Outside a cluster, the disk is named after the worker.
    let config = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        true,
    )
    .unwrap();
    assert_eq!(storage_of(config).0, "do-storage-do-storage");
}

/// A project named `name` without Durable Objects, with `files` besides its config and module.
fn plain_project(name: &str, files: &[(&str, &str)]) -> PathBuf {
    let config = format!(
        r#"{{ "name": "{name}", "main": "index.js", "compatibility_date": "2026-01-01",
             "no_bundle": true }}"#
    );
    let mut all = vec![
        ("wrangler.jsonc", config.as_str()),
        ("index.js", "export default {}"),
    ];
    all.extend_from_slice(files);
    project(&all)
}

/// The names and paths of the disk services in `config`.
fn disks_of(config: Config) -> Vec<(String, String)> {
    let message = read(config);
    let config = message.get_root::<config::Reader>().unwrap();
    let services = config.get_services().unwrap();
    services
        .iter()
        .filter_map(|service| match service.which().unwrap() {
            service::Which::Disk(disk) => Some((
                service.get_name().unwrap().to_string().unwrap(),
                disk.unwrap().get_path().unwrap().to_string().unwrap(),
            )),
            _ => None,
        })
        .collect()
}

#[test]
fn a_project_without_durable_objects_in_a_cluster_defines_do_storage() {
    let process = Process::new(None, None, Vec::new());
    let dir = plain_project("hello", &[]);
    let path = dir.join("wrangler.jsonc");
    let path = path.to_str().unwrap();
    // Outside a cluster, there is no disk. Without --experimental there is no Cache API either,
    // which would keep its entries in the state directory.
    let config = load(path, &process, &RunOptions::default(), None, false).unwrap();
    assert_eq!(disks_of(config), []);
    assert!(!dir.join(".cloudflare").exists());
    // In one, the disk holds deployments' Durable Objects, in the --data-dir if given.
    let data = data_dir();
    let config = load(path, &process, &joining(), Some(&data), true).unwrap();
    assert_eq!(
        disks_of(config),
        [(
            CLUSTER_STORAGE.to_owned(),
            data.join("do").to_string_lossy().into_owned()
        )]
    );
    assert!(!dir.join(".cloudflare").exists());
    let config = load(path, &process, &joining(), None, true).unwrap();
    // As the translation makes it: absolute, not canonical, so on Windows not `\\?\`.
    let state = std::path::absolute(&dir)
        .unwrap()
        .join(".cloudflare/state/workerd/v1");
    assert_eq!(
        disks_of(config),
        [(
            CLUSTER_STORAGE.to_owned(),
            state.join("do").to_string_lossy().into_owned()
        )]
    );
    assert!(state.join("do").is_dir());
    // So the worker cannot take its name.
    let path = plain_project(CLUSTER_STORAGE, &[]).join("wrangler.jsonc");
    let Err(error) = load(path.to_str().unwrap(), &process, &joining(), None, true) else {
        panic!("expected an error")
    };
    assert!(
        error.starts_with("name: \"do-storage\" is the name"),
        "{error}"
    );
}

#[test]
fn a_state_directory_that_cannot_be_created_is_an_error() {
    let process = Process::new(None, None, Vec::new());
    for dir in [plain_project("hello", &[]), counter_project("counter")] {
        // A file where the directory would be.
        fs::write(dir.join(".cloudflare"), "").unwrap();
        let path = dir.join("wrangler.jsonc");
        let Err(error) = load(path.to_str().unwrap(), &process, &joining(), None, true) else {
            panic!("expected an error")
        };
        assert!(
            error.ends_with(". Pass --data-dir <dir> to keep state elsewhere."),
            "{error}"
        );
    }
}

#[test]
fn a_data_dir_holds_the_state_of_every_bundled_service() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "kv_namespaces": [{ "binding": "KV" }],
                 "r2_buckets": [{ "binding": "R2", "bucket_name": "files" }],
                 "triggers": { "crons": ["0 * * * *"] },
                 "queues": { "consumers": [{ "queue": "jobs" }] },
                 "workflows": [{ "binding": "R", "name": "reports", "class_name": "Report" }],
                 "d1_databases": [{ "binding": "DB", "database_id": "db" }] }"#,
        ),
        ("index.js", "export default {}"),
    ]);
    let path = dir.join("wrangler.jsonc");
    let data = data_dir();
    let process = Process::new(None, None, Vec::new());
    let config = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        Some(&data),
        true,
    )
    .unwrap();
    let message = read(config);
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let mut paths = Vec::new();
    for service in services {
        match service.which().unwrap() {
            service::Which::Disk(disk) => paths.push(disk.unwrap().get_path().unwrap()),
            service::Which::Cache(cache) => paths.push(cache.unwrap().get_path().unwrap()),
            _ => {}
        }
    }
    // KV's two, R2, cron, Queues, Workflows, D1, and the Cache API.
    assert_eq!(paths.len(), 8);
    for path in paths {
        let path = path.to_str().unwrap();
        assert!(Path::new(path).starts_with(&data), "{path}");
        assert!(Path::new(path).is_dir(), "{path}");
    }
    assert!(!dir.join(".cloudflare").exists());
}

#[test]
fn a_project_in_a_cluster_keeps_kv_blobs_in_the_bucket() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "kv_namespaces": [{ "binding": "KV" }],
                 "queues": { "producers": [{ "binding": "Q", "queue": "jobs" }] },
                 "triggers": { "crons": ["0 * * * *"] } }"#,
        ),
        ("index.js", "export default {}"),
    ]);
    let path = dir.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    let data = data_dir();
    let load = |options: &RunOptions| {
        load(path.to_str().unwrap(), &process, options, Some(&data), true).unwrap()
    };
    let disks = disks_of(load(&joining()));
    let names: Vec<_> = disks.iter().map(|d| &d.0).collect();
    assert_eq!(
        names,
        [
            CLUSTER_STORAGE,
            "app-kv-storage",
            "app-kv-blob-cache",
            "app-cron-storage",
            "app-queues-storage"
        ]
    );
    let message = read(load(&joining()));
    let conf = message.get_root::<config::Reader>().unwrap();
    let services = conf.get_services().unwrap();
    let service::Which::Bucket(bucket) = services.get(5).which().unwrap() else {
        panic!("app-kv-blobs is not a bucket");
    };
    assert_eq!(bucket.unwrap().get_path().unwrap(), "kv");
    // The bundled Workers that know they are in a cluster. Outside one, KV's
    // row cache would hide `wrangler kv key put --local` writes.
    let clustered = |options: &RunOptions| {
        let message = read(load(options));
        let conf = message.get_root::<config::Reader>().unwrap();
        (conf.get_services().unwrap().iter())
            .filter(|s| match s.which().unwrap() {
                service::Which::Worker(w) => (w.unwrap().get_bindings().unwrap().iter())
                    .any(|b| b.get_name().unwrap() == "CLUSTERED"),
                _ => false,
            })
            .map(|s| s.get_name().unwrap().to_string().unwrap())
            .collect::<Vec<_>>()
    };
    assert_eq!(clustered(&joining()), ["app-kv", "app-queues"]);
    assert!(clustered(&RunOptions::default()).is_empty());
    assert!(!dir.join(".cloudflare").exists());
}

#[test]
fn a_bundle_directory_that_cannot_be_created_suggests_no_bundle() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01" }"#,
        ),
        ("index.js", "export default {}"),
        (".wrangler", ""),
    ])
    .err()
    .unwrap();
    assert!(
        error.ends_with(
            ". esbuild bundles `main` there. Set \"no_bundle\": true in the wrangler config to \
             serve the modules as they are."
        ),
        "{error}"
    );
}

#[test]
fn migrations_rename_and_delete() {
    let w: Wrangler = serde_json::from_str(
        r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
             "durable_objects": { "bindings": [{ "name": "B", "class_name": "Bound" }] },
             "migrations": [
               { "tag": "v1", "new_classes": ["A"], "new_sqlite_classes": ["S", "Gone"] },
               { "tag": "v2", "renamed_classes": [{ "from": "A", "to": "A2" }],
                 "deleted_classes": ["Gone"] }
             ] }"#,
    )
    .unwrap();
    assert_eq!(
        do_classes(w).unwrap(),
        [
            ("A2".to_owned(), "A".to_owned(), false),
            ("S".to_owned(), "S".to_owned(), true),
            ("Bound".to_owned(), "Bound".to_owned(), false)
        ]
    );
}

#[test]
fn migrations_follow_wranglers_order_and_checks() {
    let classes = |migrations: &str| {
        let w: Wrangler = serde_json::from_str(&format!(
            r#"{{ "main": "index.js", "compatibility_date": "2026-01-01",
                  "migrations": {migrations} }}"#
        ))
        .unwrap();
        do_classes(w)
    };
    // Deletes apply before new classes, so a class can be re-created in one migration.
    let recreated = r#"[{ "tag": "v1", "new_classes": ["A"] },
                        { "tag": "v2", "deleted_classes": ["A"], "new_sqlite_classes": ["A"] }]"#;
    assert_eq!(
        classes(recreated).unwrap(),
        [("A".to_owned(), "A~1".to_owned(), true)]
    );
    // A key is never reused, so a re-created or renamed-away name starts empty.
    let reused = r#"[{ "tag": "v1", "new_classes": ["A"] },
                     { "tag": "v2", "renamed_classes": [{ "from": "A", "to": "B" }] },
                     { "tag": "v3", "new_classes": ["A"] }]"#;
    assert_eq!(
        classes(reused).unwrap(),
        [
            ("B".to_owned(), "A".to_owned(), false),
            ("A".to_owned(), "A~1".to_owned(), false)
        ]
    );
    let error = classes(
        r#"[{ "tag": "v1", "new_classes": ["A"] },
            { "tag": "v2", "deleted_classes": ["A"],
              "renamed_classes": [{ "from": "A", "to": "B" }] }]"#,
    )
    .unwrap_err();
    assert!(error.contains("renamed class A does not exist"), "{error}");
    let error = classes(r#"[{ "tag": "v1", "deleted_classes": ["A"] }]"#).unwrap_err();
    assert!(error.contains("deleted class A does not exist"), "{error}");
    let error = classes(r#"[{ "tag": "v1", "new_classes": ["A"], "new_sqlite_classes": ["A"] }]"#)
        .unwrap_err();
    assert!(error.contains("new class A already exists"), "{error}");
    let error = classes(
        r#"[{ "tag": "v1", "new_classes": ["A", "B"] },
            { "tag": "v2", "renamed_classes": [{ "from": "A", "to": "B" }] }]"#,
    )
    .unwrap_err();
    assert!(
        error.contains("renamed-to class B already exists"),
        "{error}"
    );
}

#[test]
fn exports() {
    let classes = |exports: &str| {
        let w: Wrangler = serde_json::from_str(&format!(
            r#"{{ "main": "index.js", "compatibility_date": "2026-01-01",
                  "durable_objects": {{ "bindings": [{{ "name": "B", "class_name": "Bound" }}] }},
                  "exports": {exports} }}"#
        ))
        .unwrap();
        do_classes(w)
    };
    let ok = r#"{ "Counter": { "type": "durable-object", "storage": "sqlite" },
                  "Kv": { "type": "durable-object", "storage": "legacy-kv" },
                  "Gone": { "type": "durable-object", "state": "deleted" },
                  "Old": { "type": "durable-object", "state": "renamed",
                           "renamed_to": "Counter" } }"#;
    assert_eq!(
        classes(ok).unwrap(),
        [
            ("Counter".to_owned(), "Old".to_owned(), true),
            ("Kv".to_owned(), "Kv".to_owned(), false),
            ("Bound".to_owned(), "Bound".to_owned(), false)
        ]
    );
    let error = classes(r#"{ "A": { "type": "durable-object" } }"#).unwrap_err();
    assert!(error.contains("A has the wrong fields"), "{error}");
    let error = classes(
        r#"{ "A": { "type": "durable-object", "state": "deleted", "storage": "sqlite" } }"#,
    )
    .unwrap_err();
    assert!(error.contains("A has the wrong fields"), "{error}");
    let error =
        classes(r#"{ "A": { "type": "durable-object", "state": "renamed", "renamed_to": "B" } }"#)
            .unwrap_err();
    assert!(error.contains("which is not live"), "{error}");
    let error = classes(
        r#"{ "A": { "type": "durable-object", "state": "renamed", "renamed_to": "C" },
             "B": { "type": "durable-object", "state": "renamed", "renamed_to": "C" },
             "C": { "type": "durable-object", "storage": "sqlite" } }"#,
    )
    .unwrap_err();
    assert!(
        error.contains("more than one class is renamed to C"),
        "{error}"
    );
    let both: Result<Wrangler, _> = serde_json::from_str(
        r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
             "exports": { "A": { "type": "durable-object", "storage": "sqlite" } },
             "migrations": [{ "tag": "v1", "new_sqlite_classes": ["A"] }] }"#,
    );
    let error = do_classes(both.unwrap()).unwrap_err();
    assert!(error.contains("cannot both"), "{error}");
}

#[test]
fn sample_parses() {
    let src = include_str!("../../../../samples/wrangler/wrangler.jsonc");
    let w: Wrangler = serde_json::from_str(&strip_jsonc(src)).unwrap();
    assert_eq!(
        do_classes(w).unwrap(),
        [("Counter".to_owned(), "Counter".to_owned(), true)]
    );
}

/// The kubernetes sample's app translates for the flags that `kubernetes.yaml` passes: it stores
/// its Durable Objects under the `--data-dir`, and writes nothing to its project, which is
/// read-only in the image.
#[test]
fn kubernetes_sample_translates() {
    let process = Process::new(None, None, Vec::new());
    let app = project(&[
        (
            "wrangler.json",
            include_str!("../../../../samples/kubernetes/app/wrangler.json"),
        ),
        (
            "src/index.js",
            include_str!("../../../../samples/kubernetes/app/src/index.js"),
        ),
    ]);
    // Served from its directory, as the workerd image serves `/app`, joined to a cluster.
    let path = named_config(app.to_str().unwrap()).unwrap().unwrap();
    let data = data_dir();
    let config = load(
        path.to_str().unwrap(),
        &process,
        &joining(),
        Some(&data),
        true,
    )
    .unwrap();
    let message = read(config);
    let names: Vec<String> = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap()
        .iter()
        .map(|service| service.get_name().unwrap().to_string().unwrap())
        .collect();
    // With a data directory, the Cache API keeps its entries in `<name>-cache`.
    assert_eq!(names, ["counter", CLUSTER_STORAGE, "counter-cache"]);
    assert!(data.join("do").is_dir(), "{}", data.display());
    assert!(!app.join(".cloudflare").exists());
}

#[test]
fn a_missing_config_names_the_one_next_to_it() {
    let dir = project(&[("wrangler.jsonc", "{}")]);
    let missing = dir.join("wrangler.json");
    let missing = missing.to_str().unwrap();
    assert_eq!(
        named_config(missing).unwrap_err(),
        format!(
            "{missing}: No such file. Did you mean {}?",
            dir.join("wrangler.jsonc").display()
        )
    );
    let dir = project(&[("wrangler.toml", "")]);
    let missing = dir.join("wrangler.json");
    let missing = missing.to_str().unwrap();
    assert_eq!(
        named_config(missing).unwrap_err(),
        format!(
            "{missing}: No such file. There is a {}, but wrangler.toml is not supported. Convert \
             it to wrangler.jsonc.",
            dir.join("wrangler.toml").display()
        )
    );
    let dir = project(&[("index.js", "")]);
    let missing = dir.join("wrangler.json");
    let missing = missing.to_str().unwrap();
    assert_eq!(
        named_config(missing).unwrap_err(),
        format!("{missing}: No such file.")
    );
}

#[test]
fn unsupported_field_is_an_error() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
                 "kv_namespaces": [{ "binding": "KV", "bogus": "y" }] }"#,
        ),
        ("index.js", ""),
    ])
    .err()
    .unwrap();
    assert!(error.contains("bogus"), "{error}");
}

#[test]
fn kv_namespaces_require_experimental() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
                 "kv_namespaces": [{ "binding": "KV", "id": "x" }] }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("kv bindings"), "{error}");
    assert!(error.contains("--experimental"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("kv bindings"), "{error}");
}

#[test]
fn kv_namespaces_bind_the_kv_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true,
                 "kv_namespaces": [{ "binding": "A", "id": "a", "preview_id": "p" },
                                   { "binding": "B", "remote": true }] }"#,
        ),
        ("index.js", ""),
    ]);
    let config = load(
        dir.join("wrangler.jsonc").to_str().unwrap(),
        &Process::new(None, None, Vec::new()),
        &RunOptions::default(),
        None,
        true,
    )
    .unwrap();
    let message = read(config);
    let conf = message.get_root::<config::Reader>().unwrap();
    let services = conf.get_services().unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(
        names,
        [
            "app",
            "app-kv",
            "app-kv-storage",
            "app-kv-blobs",
            "app-cache"
        ]
    );
    let service::Which::Disk(disk) = services.get(3).which().unwrap() else {
        panic!("not a disk");
    };
    let disk = disk.unwrap();
    assert!(disk.get_writable());
    let blobs = dir.join(".cloudflare/state/workerd/v1/kv/blobs");
    assert!(blobs.is_dir());
    assert_eq!(
        fs::canonicalize(disk.get_path().unwrap().to_str().unwrap()).unwrap(),
        fs::canonicalize(blobs).unwrap()
    );
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let bound: Vec<_> = w
        .unwrap()
        .get_bindings()
        .unwrap()
        .iter()
        .map(|b| {
            let worker::binding::Which::KvNamespace(d) = b.which().unwrap() else {
                panic!("not a kvNamespace");
            };
            let d = d.unwrap();
            let service_designator::props::Which::Json(props) = d.get_props().which().unwrap()
            else {
                panic!("no JSON props");
            };
            let text = |t: capnp::text::Reader<'_>| t.to_str().unwrap().to_owned();
            (
                text(b.get_name().unwrap()),
                text(d.get_name().unwrap()),
                text(props.unwrap()),
            )
        })
        .collect();
    let kv = |b: &str, id: &str| {
        (
            b.into(),
            "app-kv".into(),
            format!(r#"{{"namespace":"{id}"}}"#),
        )
    };
    assert_eq!(bound, [kv("A", "a"), kv("B", "B")]);
}

#[test]
fn caches_are_served_by_the_cache_service() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let names = |experimental| {
        let message = read(
            load(
                path.to_str().unwrap(),
                &process,
                &RunOptions::default(),
                None,
                experimental,
            )
            .unwrap(),
        );
        let conf = message.get_root::<config::Reader>().unwrap();
        let services = conf.get_services().unwrap();
        let service::Which::Worker(w) = services.get(0).which().unwrap() else {
            panic!("not a worker");
        };
        let w = w.unwrap();
        let outbound = w.has_cache_api_outbound().then(|| {
            let d = w.get_cache_api_outbound().unwrap();
            d.get_name().unwrap().to_str().unwrap().to_owned()
        });
        let names: Vec<_> = services
            .iter()
            .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
            .collect();
        let path = services.iter().find_map(|s| match s.which().unwrap() {
            service::Which::Cache(c) => Some(c.unwrap().get_path().unwrap().to_string().unwrap()),
            _ => None,
        });
        (names, outbound, path)
    };
    assert_eq!(names(false), (vec!["app".to_owned()], None, None));
    let (services, outbound, path) = names(true);
    assert_eq!(services, ["app", "app-cache"]);
    assert_eq!(outbound.as_deref(), Some("app-cache"));
    assert_eq!(
        fs::canonicalize(path.unwrap()).unwrap(),
        fs::canonicalize(dir.join(".cloudflare/state/workerd/v1/cache")).unwrap()
    );
}

#[test]
fn r2_buckets_bind_the_r2_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true,
                 "r2_buckets": [{ "binding": "A", "bucket_name": "a", "jurisdiction": "eu" },
                                { "binding": "B", "remote": true }] }"#,
        ),
        ("index.js", ""),
    ]);
    let path = dir.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("r2 bindings"), "{error}");
    assert!(error.contains("--experimental"), "{error}");
    let config = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        true,
    )
    .unwrap();
    let message = read(config);
    let conf = message.get_root::<config::Reader>().unwrap();
    let services = conf.get_services().unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(
        names,
        [
            "app",
            "app-r2",
            "app-r2-storage",
            "app-r2-blobs",
            "app-cache"
        ]
    );
    assert!(dir.join(".cloudflare/state/workerd/v1").is_dir());
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let bound: Vec<_> = w
        .unwrap()
        .get_bindings()
        .unwrap()
        .iter()
        .map(|b| {
            let worker::binding::Which::R2Bucket(d) = b.which().unwrap() else {
                panic!("not an r2Bucket");
            };
            let d = d.unwrap();
            let service_designator::props::Which::Json(props) = d.get_props().which().unwrap()
            else {
                panic!("no JSON props");
            };
            let text = |t: capnp::text::Reader<'_>| t.to_str().unwrap().to_owned();
            (
                text(b.get_name().unwrap()),
                text(d.get_name().unwrap()),
                text(props.unwrap()),
            )
        })
        .collect();
    let r2 = |b: &str, name: &str| {
        (
            b.into(),
            "app-r2".into(),
            format!(r#"{{"bucket":"{name}"}}"#),
        )
    };
    assert_eq!(bound, [r2("A", "a"), r2("B", "B")]);
}

#[test]
fn d1_databases_bind_the_d1_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "d1_databases": [
                   { "binding": "A", "database_name": "a", "database_id": "id-a",
                     "migrations_dir": "m" },
                   { "binding": "B", "database_name": "b" },
                   { "binding": "C", "database_id": "id-c", "preview_database_id": "p" }] }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("d1 bindings"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("d1 bindings"), "{error}");
    let message = read(
        load(
            path.to_str().unwrap(),
            &process,
            &RunOptions::default(),
            None,
            true,
        )
        .unwrap(),
    );
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(names, ["app", "app-d1", "app-d1-storage", "app-cache"]);
    assert!(dir.join(".cloudflare/state/workerd/v1/d1").is_dir());
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let bound: Vec<_> = w
        .unwrap()
        .get_bindings()
        .unwrap()
        .iter()
        .map(|b| {
            let worker::binding::Which::Wrapped(w) = b.which().unwrap() else {
                panic!("not wrapped");
            };
            let w = w.unwrap();
            let fetcher = w.get_inner_bindings().unwrap().get(0);
            let worker::binding::Which::Service(d) = fetcher.which().unwrap() else {
                panic!("not a service");
            };
            let d = d.unwrap();
            let service_designator::props::Which::Json(props) = d.get_props().which().unwrap()
            else {
                panic!("no JSON props");
            };
            let text = |t: capnp::text::Reader<'_>| t.to_str().unwrap().to_owned();
            (
                text(b.get_name().unwrap()),
                text(w.get_module_name().unwrap()),
                text(d.get_name().unwrap()),
                text(props.unwrap()),
            )
        })
        .collect();
    let d1 = |b: &str, id: &str| {
        (
            b.into(),
            "cloudflare-internal:d1-api".into(),
            "app-d1".into(),
            format!(r#"{{"database":"{id}"}}"#),
        )
    };
    assert_eq!(bound, [d1("A", "id-a"), d1("B", "B"), d1("C", "p")]);
}

#[test]
fn secrets_store_secrets_bind_the_secrets_store_worker() {
    let wrangler = r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
        "no_bundle": true, "secrets_store_secrets": [
          { "binding": "A", "store_id": "s1", "secret_name": "api-key" },
          { "binding": "B", "store_id": "s2", "secret_name": "api-key" },
          { "binding": "C", "store_id": "s1", "secret_name": "Db_2" }] }"#;
    let dir = project(&[("wrangler.jsonc", wrangler), ("index.js", "")]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("secrets-store-secret bindings"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("secrets-store-secret bindings"), "{error}");
    let message = read(
        load(
            path.to_str().unwrap(),
            &process,
            &RunOptions::default(),
            None,
            true,
        )
        .unwrap(),
    );
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(names, ["app", "app-secrets-store", "app-cache"]);
    // Nothing is stored but the cache's empty directory.
    let state = dir.join(".cloudflare/state/workerd/v1");
    let stored: Vec<_> = fs::read_dir(&state)
        .unwrap()
        .map(|e| e.unwrap().file_name())
        .collect();
    assert_eq!(stored, ["cache"]);
    assert_eq!(fs::read_dir(state.join("cache")).unwrap().count(), 0);
    let text = |t: capnp::text::Reader<'_>| t.to_str().unwrap().to_owned();
    let bound = |i: u32| -> Vec<String> {
        let service::Which::Worker(w) = services.get(i).which().unwrap() else {
            panic!("not a worker");
        };
        (w.unwrap().get_bindings().unwrap().iter())
            .map(|b| {
                let name = text(b.get_name().unwrap());
                let (target, props) = match b.which().unwrap() {
                    worker::binding::Which::Service(d) => {
                        let d = d.unwrap();
                        let entrypoint = text(d.get_entrypoint().unwrap());
                        (
                            format!("{} {entrypoint}", text(d.get_name().unwrap())),
                            d.get_props(),
                        )
                    }
                    worker::binding::Which::FromEnvironment(v) => {
                        return format!("{name} {}", text(v.unwrap()));
                    }
                    _ => panic!("unexpected binding"),
                };
                let service_designator::props::Which::Json(props) = props.which().unwrap() else {
                    panic!("no JSON props");
                };
                format!("{name} {target} {}", text(props.unwrap()))
            })
            .collect()
    };
    assert_eq!(
        bound(0),
        [
            r#"A app-secrets-store SecretsStoreSecret {"secret_name":"api-key","store_id":"s1"}"#,
            r#"B app-secrets-store SecretsStoreSecret {"secret_name":"api-key","store_id":"s2"}"#,
            r#"C app-secrets-store SecretsStoreSecret {"secret_name":"Db_2","store_id":"s1"}"#,
        ]
    );
    assert_eq!(bound(1), ["env:Db_2 DB_2", "env:api-key API_KEY"]);
}

#[test]
fn secrets_store_secrets_cannot_share_a_variable() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets_store_secrets": [
                   { "binding": "A", "store_id": "s", "secret_name": "api-key" },
                   { "binding": "B", "store_id": "s", "secret_name": "API_KEY" }] }"#,
        ),
        ("index.js", ""),
    ])
    .err()
    .unwrap();
    assert!(error.contains("API_KEY"), "{error}");
}

#[test]
fn bindings_of_every_kind_are_in_name_order() {
    let wrangler = r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
        "no_bundle": true, "vars": { "V": "v" },
        "kv_namespaces": [{ "binding": "KV", "id": "kv" }],
        "r2_buckets": [{ "binding": "R2", "bucket_name": "r2" }],
        "d1_databases": [{ "binding": "D1", "database_id": "d1" }],
        "secrets_store_secrets": [{ "binding": "S", "store_id": "s", "secret_name": "x" }],
        "ratelimits": [{ "name": "L", "namespace_id": "1", "simple": { "limit": 1, "period": 10 } }],
        "assets": { "directory": "public", "binding": "ASSETS" } }"#;
    let config = load_project(&[
        ("wrangler.jsonc", wrangler),
        ("index.js", ""),
        ("public/a.txt", "a"),
    ])
    .unwrap();
    let message = read(config);
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(
        names,
        [
            "app",
            "app-kv",
            "app-kv-storage",
            "app-kv-blobs",
            "app-r2",
            "app-r2-storage",
            "app-r2-blobs",
            "app-secrets-store",
            "app-d1",
            "app-d1-storage",
            "app-ratelimit",
            "app-assets",
            "app-cache",
        ]
    );
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let bound: Vec<_> = (w.unwrap().get_bindings().unwrap().iter())
        .map(|b| b.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(bound, ["ASSETS", "D1", "KV", "L", "R2", "S", "V"]);
}

#[test]
fn ratelimits_bind_the_ratelimit_worker() {
    let wrangler = r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
        "no_bundle": true, "ratelimits": [
          { "name": "A", "namespace_id": "1001", "simple": { "limit": 100, "period": 60 } },
          { "name": "B", "namespace_id": "1002", "simple": { "limit": 5, "period": 10 } }] }"#;
    let dir = project(&[("wrangler.jsonc", wrangler), ("index.js", "")]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("rate-limit bindings"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("rate-limit bindings"), "{error}");
    let message = read(
        load(
            path.to_str().unwrap(),
            &process,
            &RunOptions::default(),
            None,
            true,
        )
        .unwrap(),
    );
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(names, ["app", "app-ratelimit", "app-cache"]);
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let text = |t: capnp::text::Reader<'_>| t.to_str().unwrap().to_owned();
    let bound: Vec<_> = (w.unwrap().get_bindings().unwrap().iter())
        .map(|b| {
            let worker::binding::Which::Service(d) = b.which().unwrap() else {
                panic!("not a service");
            };
            let d = d.unwrap();
            let service_designator::props::Which::Json(props) = d.get_props().which().unwrap()
            else {
                panic!("no JSON props");
            };
            let name = text(b.get_name().unwrap());
            let service = text(d.get_name().unwrap());
            let entrypoint = text(d.get_entrypoint().unwrap());
            format!("{name} {service} {entrypoint} {}", text(props.unwrap()))
        })
        .collect();
    assert_eq!(
        bound,
        [
            r#"A app-ratelimit RateLimit {"limit":100,"namespace":"1001","period":60}"#,
            r#"B app-ratelimit RateLimit {"limit":5,"namespace":"1002","period":10}"#,
        ]
    );
}

#[test]
fn ratelimits_period_is_10_or_60() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "ratelimits": [
                   { "name": "A", "namespace_id": "1", "simple": { "limit": 1, "period": 30 } }] }"#,
        ),
        ("index.js", ""),
    ])
    .err()
    .unwrap();
    assert!(error.contains("10 or 60"), "{error}");
}

#[test]
fn triggers_crons_require_experimental() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01",
                 "triggers": { "crons": ["* * * * *"] } }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("scheduled triggers"), "{error}");
    assert!(error.contains("--experimental"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("scheduled triggers"), "{error}");
}

#[test]
fn triggers_crons_refuse_a_worker_named_like_their_bindings() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "CRONS", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "triggers": { "crons": ["* * * * *"] } }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        true,
    )
    .err()
    .unwrap();
    assert!(error.contains("named CRONS"), "{error}");
}

#[test]
fn triggers_crons_run_on_the_cron_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "triggers": { "crons": ["0 * * * *", "0 12 * * MON"] } }"#,
        ),
        ("index.js", ""),
    ]);
    let config = load(
        dir.join("wrangler.jsonc").to_str().unwrap(),
        &Process::new(None, None, Vec::new()),
        &RunOptions::default(),
        None,
        true,
    )
    .unwrap();
    let message = read(config);
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(names, ["app", "app-cron", "app-cron-storage", "app-cache"]);
    assert!(dir.join(".cloudflare/state/workerd/v1/cron").is_dir());
    let service::Which::Worker(w) = services.get(1).which().unwrap() else {
        panic!("not a worker");
    };
    let bindings = w.unwrap().get_bindings().unwrap();
    let worker::binding::Which::Json(crons) = bindings.get(1).which().unwrap() else {
        panic!("CRONS is not JSON");
    };
    assert_eq!(
        crons.unwrap().to_str().unwrap(),
        r#"{"app":["0 * * * *","0 12 * * MON"]}"#
    );
    assert_eq!(bindings.get(2).get_name().unwrap().to_str().unwrap(), "app");
}

#[test]
fn queues_run_on_the_queues_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "queues": {
                   "producers": [{ "binding": "JOBS", "queue": "jobs" }],
                   "consumers": [{ "queue": "jobs", "max_batch_size": 4,
                                   "dead_letter_queue": "dead" }] } }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let options = RunOptions::default();
    let path = dir.join("wrangler.jsonc");
    let error = load(path.to_str().unwrap(), &process, &options, None, false)
        .err()
        .unwrap();
    assert!(error.contains("queue bindings"), "{error}");
    let message = read(load(path.to_str().unwrap(), &process, &options, None, true).unwrap());
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(
        names,
        ["app", "app-queues", "app-queues-storage", "app-cache"]
    );
    let bindings_of = |i| {
        let service::Which::Worker(w) = services.get(i).which().unwrap() else {
            panic!("not a worker");
        };
        w.unwrap().get_bindings().unwrap()
    };
    let worker::binding::Which::Queue(queue) = bindings_of(0).get(0).which().unwrap() else {
        panic!("JOBS is not a queue");
    };
    let queue = queue.unwrap();
    assert_eq!(queue.get_name().unwrap().to_str().unwrap(), "app-queues");
    let worker::binding::Which::Json(consumers) = bindings_of(1).get(1).which().unwrap() else {
        panic!("CONSUMERS is not JSON");
    };
    assert_eq!(
        consumers.unwrap().to_str().unwrap(),
        r#"{"jobs":{"consumer":"worker","deadLetterQueue":"dead","maxBatchSize":4}}"#
    );
    let worker = bindings_of(1).get(2);
    assert_eq!(worker.get_name().unwrap().to_str().unwrap(), "worker");
}

#[test]
fn a_queue_with_two_consumers_is_an_error() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "queues": { "consumers": [{ "queue": "jobs" }, { "queue": "jobs" }] } }"#,
        ),
        ("index.js", ""),
    ])
    .err()
    .unwrap();
    assert!(
        error.contains(r#"queue "jobs" has more than one consumer"#),
        "{error}"
    );
}

#[test]
fn workflows_run_on_the_workflows_worker() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true, "workflows": [
                   { "binding": "REPORTS", "name": "reports", "class_name": "Report" }] }"#,
        ),
        ("index.js", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let options = RunOptions::default();
    let path = dir.join("wrangler.jsonc");
    let error = load(path.to_str().unwrap(), &process, &options, None, false)
        .err()
        .unwrap();
    assert!(error.contains("workflow bindings"), "{error}");
    let message = read(load(path.to_str().unwrap(), &process, &options, None, true).unwrap());
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(
        names,
        ["app", "app-workflows", "app-workflows-storage", "app-cache"]
    );
    let worker = |i| {
        let service::Which::Worker(w) = services.get(i).which().unwrap() else {
            panic!("not a worker");
        };
        w.unwrap()
    };
    let app = worker(0);
    let worker::binding::Which::Wrapped(wrapped) =
        app.get_bindings().unwrap().get(0).which().unwrap()
    else {
        panic!("REPORTS is not wrapped");
    };
    let wrapped = wrapped.unwrap();
    let module = wrapped.get_module_name().unwrap().to_str().unwrap();
    assert_eq!(module, "cloudflare-internal:workflows-api");
    let engine = app.get_workflows_engine().unwrap();
    let class = engine.get_actor_class().unwrap();
    assert_eq!(class.get_name().unwrap().to_str().unwrap(), "app-workflows");
    assert_eq!(class.get_entrypoint().unwrap().to_str().unwrap(), "Engine");
    let flow = engine.get_workflows().unwrap().get(0);
    assert_eq!(flow.get_class_name().unwrap().to_str().unwrap(), "Report");
    let binding = flow.get_binding_service().unwrap();
    assert_eq!(
        binding.get_entrypoint().unwrap().to_str().unwrap(),
        "WorkflowBinding"
    );
    let instances = worker(1).get_bindings().unwrap().get(0);
    assert_eq!(
        instances.get_name().unwrap().to_str().unwrap(),
        "workflow:reports"
    );
    let worker::binding::Which::DurableObjectNamespace(ns) = instances.which().unwrap() else {
        panic!("reports is not a namespace");
    };
    let ns = ns.unwrap();
    let class = ns.get_class_name().unwrap().to_str().unwrap();
    assert_eq!(class, "miniflare-workflows-reports");
    assert_eq!(ns.get_service_name().unwrap().to_str().unwrap(), "app");
}

#[test]
fn workflow_settings_reach_the_engine() {
    let project = |extra: &str| {
        load_project(&[
            (
                "wrangler.jsonc",
                &format!(
                    r#"{{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                         "no_bundle": true, "workflows": [{{ "binding": "R", "name": "reports",
                         "class_name": "Report", {extra} }}] }}"#
                ),
            ),
            ("index.js", ""),
        ])
    };
    let config = project(
        r#""script_name": "app", "limits": { "steps": 50 }, "concurrency": { "limit": 2 },
           "default_retention": { "success_retention": "1 day" }, "jurisdiction": "eu""#,
    );
    let message = read(config.unwrap());
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let service::Which::Worker(w) = services.get(1).which().unwrap() else {
        panic!("not a worker");
    };
    let binding = w.unwrap().get_bindings().unwrap().get(1);
    assert_eq!(binding.get_name().unwrap().to_str().unwrap(), "WORKFLOWS");
    let worker::binding::Which::Json(json) = binding.which().unwrap() else {
        panic!("WORKFLOWS is not JSON");
    };
    let json: serde_json::Value = serde_json::from_str(json.unwrap().to_str().unwrap()).unwrap();
    let want = serde_json::json!({
        "reports": { "steps": 50, "retention": { "success": "1 day", "error": null } }
    });
    assert_eq!(json, want);
    for (extra, field) in [
        (r#""schedules": "0 * * * *""#, "schedules"),
        (r#""script_name": "other""#, "script_name"),
    ] {
        let error = project(extra).err().unwrap();
        assert!(
            error.contains(&format!("{field} is not supported")),
            "{error}"
        );
    }
    for name in ["-r", "a.b", &"r".repeat(65)] {
        let wrangler = format!(
            r#"{{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "workflows": [{{ "binding": "R", "name": "{name}", "class_name": "R" }}] }}"#
        );
        let error = load_project(&[("wrangler.jsonc", &wrangler), ("index.js", "")]);
        assert!(error.err().unwrap().contains("Workflow names must be"));
    }
    let unnamed = |workflows: &str| {
        let wrangler = format!(
            r#"{{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "workflows": [{workflows}] }}"#
        );
        load_project(&[("wrangler.jsonc", &wrangler), ("index.js", "")])
    };
    // A Worker without a name is served as "main".
    unnamed(r#"{ "binding": "R", "name": "r", "class_name": "R", "script_name": "main" }"#)
        .unwrap();
    for second in [
        r#""class_name": "B""#,
        r#""class_name": "A", "limits": { "steps": 5 }"#,
    ] {
        let error = unnamed(&format!(
            r#"{{ "binding": "A", "name": "r", "class_name": "A" }},
               {{ "binding": "B", "name": "r", {second} }}"#
        ));
        let error = error.err().unwrap();
        assert!(
            error.contains(r#"workflows: "r" has two different settings"#),
            "{error}"
        );
    }
}

#[test]
fn unbundled_typescript_main_is_an_error() {
    let error = load_project(&[
        (
            "wrangler.jsonc",
            r#"{ "main": "src/index.ts", "compatibility_date": "2026-01-01", "no_bundle": true }"#,
        ),
        ("src/index.ts", ""),
    ])
    .err()
    .unwrap();
    assert!(error.contains("no_bundle"), "{error}");
}

/// Held by every test that spawns a process. Writing the stub esbuild while another thread
/// forks would leave the fork holding it open for writing, and running it would fail (ETXTBSY).
static SPAWN: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[test]
fn missing_esbuild_is_explained() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[("index.ts", "export default {}")]);
    let error = bundle(Path::new("/nonexistent/esbuild"), &dir, "index.ts", &|_| {
        Ok(())
    })
    .err()
    .unwrap();
    assert!(error.contains("esbuild not found"), "{error}");
    assert!(error.contains("no_bundle"), "{error}");
}

/// A stand-in for esbuild: a shell script running `body` with `$out` and `$meta` set from
/// `--entry-names=` (its directory) and `--metafile=`, and its arguments in `args.txt`.
#[cfg(unix)]
fn stub_esbuild(dir: &Path, body: &str) -> PathBuf {
    use std::os::unix::fs::PermissionsExt;

    let path = dir.join("esbuild.sh");
    let script = format!(
        "#!/bin/sh\nprintf '%s\\n' \"$@\" > {args}\nfor a; do case $a in \
         --entry-names=*) out=${{a#*=}}; out=${{out%/*}};; \
         --metafile=*) meta=${{a#*=}};; esac; done\n{body}\n",
        args = dir.join("args.txt").display()
    );
    fs::write(&path, script).unwrap();
    fs::set_permissions(&path, fs::Permissions::from_mode(0o755)).unwrap();
    path
}

#[cfg(unix)]
#[test]
fn bundle_reads_esbuild_output_and_watches_inputs() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[
        ("index.ts", ""),
        ("lib.ts", ""),
        ("node_modules/x/index.js", ""),
    ]);
    let esbuild = stub_esbuild(
        &dir,
        r#"echo 'export default {}' > "$out/index.js"; echo wasm > "$out/a.wasm"
echo '{"inputs":{"index.ts":{},"lib.ts":{},"node_modules/x/index.js":{}}}' > "$meta""#,
    );
    let watched = std::cell::RefCell::new(Vec::new());
    let sources = bundle(&esbuild, &dir, "index.ts", &|p| {
        watched.borrow_mut().push(p.to_owned());
        Ok(())
    })
    .unwrap();
    let names: Vec<_> = sources.iter().map(|s| s.name.as_str()).collect();
    assert_eq!(names, ["index.js", "a.wasm"]);
    assert!(watched.borrow().contains(&dir.join("index.ts")));
    // Only the metafile names `lib.ts`.
    assert!(watched.borrow().contains(&dir.join("lib.ts")));
    assert!(
        !watched
            .borrow()
            .iter()
            .any(|p| p.starts_with(dir.join("node_modules")))
    );
    let args = fs::read_to_string(dir.join("args.txt")).unwrap();
    for arg in [
        "index.ts",
        "--bundle",
        "--external:node:*",
        "--external:fs/*",
    ] {
        assert!(args.lines().any(|l| l == arg), "{arg} not in {args}");
    }
    assert!(args.contains("--banner:js=var require"), "{args}");
    assert!(!dir.join(".wrangler/tmp").read_dir().unwrap().any(|_| true));
}

#[cfg(unix)]
#[test]
fn bundle_finds_the_files_wasm_was_copied_from() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[("build/index.js", ""), ("build/index_bg.wasm", "")]);
    // `b.wasm` is not in the metafile's outputs.
    let esbuild = stub_esbuild(
        &dir,
        r#"echo 'export default {}' > "$out/index.js"; echo wasm > "$out/index_bg-ABC.wasm"
echo wasm > "$out/b.wasm"
echo '{"inputs":{},"outputs":{".wrangler/tmp/x/index_bg-ABC.wasm":{"inputs":{"build/index_bg.wasm":{}}},
".wrangler/tmp/x/index.js":{"inputs":{"build/index.js":{}}}}}' > "$meta""#,
    );
    let sources = bundle(&esbuild, &dir, "build/index.js", &|_| Ok(())).unwrap();
    let files: Vec<_> = sources
        .iter()
        .map(|s| (s.name.as_str(), s.file.clone()))
        .collect();
    assert_eq!(
        files,
        [
            ("index.js", None),
            ("b.wasm", None),
            ("index_bg-ABC.wasm", Some(dir.join("build/index_bg.wasm"))),
        ]
    );
}

#[cfg(unix)]
#[test]
fn bundle_serves_the_projects_wasm_files_as_they_are_imported() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[("build/index.js", ""), ("build/index_bg.wasm", "wasm")]);
    // esbuild matches external files by their real path.
    let link = dir.with_extension("link");
    std::os::unix::fs::symlink(&dir, &link).unwrap();
    let esbuild = stub_esbuild(
        &dir,
        r#"echo 'import source m from "./build/index_bg.wasm"' > "$out/index.js"
echo '{"inputs":{"build/index.js":{}},"outputs":{".wrangler/tmp/x/index.js":{"imports":[
{"path":"./build/index_bg.wasm","kind":"import-statement","external":true},
{"path":"./build/index_bg.wasm","kind":"dynamic-import","external":true},
{"path":"node:fs","kind":"import-statement","external":true}]}}}' > "$meta""#,
    );
    let watched = std::cell::RefCell::new(Vec::new());
    let sources = bundle(&esbuild, &link, "build/index.js", &|p| {
        watched.borrow_mut().push(p.to_owned());
        Ok(())
    })
    .unwrap();
    let wasm = link.join("build/index_bg.wasm");
    let files: Vec<_> = sources
        .iter()
        .map(|s| (s.name.as_str(), s.file.clone()))
        .collect();
    assert_eq!(
        files,
        [
            ("index.js", None),
            ("build/index_bg.wasm", Some(wasm.clone()))
        ]
    );
    assert_eq!(sources[1].bytes, b"wasm");
    assert!(watched.borrow().contains(&wasm));
    let args = fs::read_to_string(dir.join("args.txt")).unwrap();
    let external = format!(
        "--external:{}/*.wasm",
        fs::canonicalize(&dir).unwrap().display()
    );
    for arg in ["--supported:import-source=true", &external, "--outdir=."] {
        assert!(args.lines().any(|l| l == arg), "{arg} not in {args}");
    }
}

/// A stand-in for esbuild before 0.25, which does not know `import source`, running `body` when
/// not asked for it.
#[cfg(unix)]
fn stub_old_esbuild(dir: &Path, body: &str) -> PathBuf {
    stub_esbuild(
        dir,
        &format!(
            r#"for a; do [ "$a" = --supported:import-source=true ] && {{
echo '✘ [ERROR] "import-source" is not a valid feature name for the "supported" setting' >&2
exit 1; }}; done
{body}"#
        ),
    )
}

#[cfg(unix)]
#[test]
fn esbuild_before_0_25_bundles_as_without_import_source() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[("index.js", ""), ("a.wasm", "wasm")]);
    let esbuild = stub_old_esbuild(
        &dir,
        r#"echo 'export default {}' > "$out/index.js"; echo wasm > "$out/a-ABC.wasm"
echo '{"inputs":{"index.js":{}}}' > "$meta""#,
    );
    let sources = bundle(&esbuild, &dir, "index.js", &|_| Ok(())).unwrap();
    let names: Vec<_> = sources.iter().map(|s| s.name.as_str()).collect();
    assert_eq!(names, ["index.js", "a-ABC.wasm"]);
    let args = fs::read_to_string(dir.join("args.txt")).unwrap();
    assert!(
        !args
            .lines()
            .any(|l| l.starts_with("--supported:") || l.ends_with("*.wasm")),
        "{args}"
    );

    let esbuild = stub_old_esbuild(&dir, r#"echo 'Expected "from" but found "m"' >&2; exit 1"#);
    let error = bundle(&esbuild, &dir, "index.js", &|_| Ok(()))
        .err()
        .unwrap();
    assert!(error.contains(r#"Expected "from""#), "{error}");
    assert!(error.contains("older than 0.25"), "{error}");
    assert!(error.contains("WORKERD_ESBUILD"), "{error}");
}

#[test]
fn only_a_served_wasm_with_the_inspector_gets_an_absolute_source_map_url() {
    let wasm = module(&[], &source_mapping_url("index_bg.wasm.map"));
    let dir = std::path::absolute(project(&[
        (
            "wrangler.jsonc",
            r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
                 "no_bundle": true }"#,
        ),
        ("index.js", ""),
    ]))
    .unwrap();
    fs::write(dir.join("index_bg.wasm"), &wasm).unwrap();
    let path = dir.join("wrangler.jsonc");
    let process = Process::new(None, None, Vec::new());
    let wasm_of = |config: Config| {
        let message = read(config);
        let config = message.get_root::<config::Reader>().unwrap();
        let service::Which::Worker(worker) = config.get_services().unwrap().get(0).which().unwrap()
        else {
            panic!("expected a worker service")
        };
        let worker::Which::Modules(modules) = worker.unwrap().which().unwrap() else {
            panic!("expected a modules worker")
        };
        let worker::module::Which::Wasm(wasm) = modules.unwrap().get(1).which().unwrap() else {
            panic!("expected a Wasm module")
        };
        wasm.unwrap().to_vec()
    };
    let inspected = RunOptions {
        inspector: Some("127.0.0.1:0".to_owned()),
        ..RunOptions::default()
    };
    let map = url::Url::from_file_path(dir.join("index_bg.wasm.map")).unwrap();
    assert_eq!(
        wasm_of(load(path.to_str().unwrap(), &process, &inspected, None, false).unwrap()),
        module(&[], &source_mapping_url(map.as_str()))
    );
    assert_eq!(
        wasm_of(
            load(
                path.to_str().unwrap(),
                &process,
                &RunOptions::default(),
                None,
                false
            )
            .unwrap()
        ),
        wasm
    );
    let (_, deployment) = load_deployment(path.to_str().unwrap(), None, &process).unwrap();
    assert_eq!(wasm_of(deployment), wasm);
    // The file itself is unchanged.
    assert_eq!(fs::read(dir.join("index_bg.wasm")).unwrap(), wasm);
}

#[cfg(unix)]
#[test]
fn failed_bundle_watches_sources_and_missing_main() {
    let _spawn = SPAWN
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let dir = project(&[("lib.ts", ""), ("README.md", "")]);
    let esbuild = stub_esbuild(&dir, "echo 'syntax error' >&2; exit 1");
    let watched = std::cell::RefCell::new(Vec::new());
    let error = bundle(&esbuild, &dir, "index.ts", &|p| {
        watched.borrow_mut().push(p.to_owned());
        Ok(())
    })
    .err()
    .unwrap();
    assert!(error.contains("syntax error"), "{error}");
    assert!(!error.contains("older than 0.25"), "{error}");
    watched.borrow_mut().sort();
    assert_eq!(
        *watched.borrow(),
        [dir.join("index.ts"), dir.join("lib.ts")]
    );
}

#[test]
fn assets_require_experimental() {
    let dir = project(&[
        (
            "wrangler.jsonc",
            r#"{ "compatibility_date": "2026-01-01", "assets": { "directory": "public" } }"#,
        ),
        ("public/index.html", ""),
    ]);
    let process = Process::new(None, None, Vec::new());
    let path = dir.join("wrangler.jsonc");
    let error = load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        None,
        false,
    )
    .err()
    .unwrap();
    assert!(error.contains("assets"), "{error}");
    assert!(error.contains("--experimental"), "{error}");
    let error = load_deployment(path.to_str().unwrap(), Some("app"), &process)
        .err()
        .unwrap();
    assert!(error.contains("assets"), "{error}");
}

#[test]
fn assets_route_through_the_assets_service() {
    let wrangler = r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
      "compatibility_flags": ["nodejs_compat"], "no_bundle": true,
      "assets": { "directory": "public", "binding": "ASSETS",
                  "not_found_handling": "404-page", "run_worker_first": ["/api/*"] } }"#;
    let config = load_project(&[
        ("wrangler.jsonc", wrangler),
        ("index.js", ""),
        ("public/_headers", "/*\n  X: y\n"),
    ])
    .unwrap();
    let message = read(config);
    let conf = message.get_root::<config::Reader>().unwrap();
    let socket = conf.get_sockets().unwrap().get(0);
    assert_eq!(
        socket.get_service().unwrap().get_name().unwrap(),
        "app-assets"
    );
    let services = conf.get_services().unwrap();
    let names: Vec<_> = services
        .iter()
        .map(|s| s.get_name().unwrap().to_str().unwrap().to_owned())
        .collect();
    assert_eq!(names, ["app", "app-assets", "app-cache"]);

    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let b = w.unwrap().get_bindings().unwrap().get(0);
    assert_eq!(b.get_name().unwrap(), "ASSETS");
    let worker::binding::Which::Service(d) = b.which().unwrap() else {
        panic!("not a service binding");
    };
    let d = d.unwrap();
    assert_eq!(d.get_name().unwrap(), "app-assets");
    assert_eq!(d.get_entrypoint().unwrap(), "AssetWorker");

    let service::Which::Assets(assets) = services.get(1).which().unwrap() else {
        panic!("not assets");
    };
    let assets = assets.unwrap();
    assert!(
        assets
            .get_path()
            .unwrap()
            .to_str()
            .unwrap()
            .ends_with("public")
    );
    assert_eq!(assets.get_user_worker().unwrap().get_name().unwrap(), "app");
    assert!(!assets.has_compatibility_date());
    let config: Value =
        serde_json::from_str(assets.get_config().unwrap().to_str().unwrap()).unwrap();
    assert_eq!(
        config,
        serde_json::json!({
            "html_handling": null,
            "not_found_handling": "404-page",
            "base_path": null,
            "run_worker_first": ["/api/*"],
            "headers": "/*\n  X: y\n",
            "redirects": null,
            "ignore": null,
        })
    );
}

#[test]
fn assets_without_main_serve_only_files() {
    let config = load_project(&[(
        "wrangler.jsonc",
        r#"{ "compatibility_date": "2026-01-01", "assets": { "directory": "." } }"#,
    )])
    .unwrap();
    let message = read(config);
    let conf = message.get_root::<config::Reader>().unwrap();
    let services = conf.get_services().unwrap();
    assert_eq!(services.len(), 1);
    assert_eq!(services.get(0).get_name().unwrap(), "main-assets");
    let service::Which::Assets(assets) = services.get(0).which().unwrap() else {
        panic!("not assets");
    };
    let assets = assets.unwrap();
    assert!(!assets.has_user_worker());
    assert_eq!(assets.get_compatibility_date().unwrap(), "2026-01-01");

    for (wrangler, expected) in [
        (
            r#"{ "compatibility_date": "2026-01-01" }"#,
            "Missing entry-point",
        ),
        (
            r#"{ "compatibility_date": "2026-01-01",
                 "assets": { "directory": ".", "html_handling": "sometimes" } }"#,
            "unknown variant `sometimes`",
        ),
        (
            r#"{ "compatibility_date": "2026-01-01", "vars": { "A": 1 },
                 "assets": { "directory": "." } }"#,
            "env.A needs a Worker, but there is no main module",
        ),
        (
            r#"{ "compatibility_date": "2026-01-01",
                 "assets": { "directory": ".", "binding": "ASSETS" } }"#,
            "env.ASSETS needs a Worker, but there is no main module",
        ),
    ] {
        let error = load_project(&[("wrangler.jsonc", wrangler)]).err().unwrap();
        assert!(error.contains(expected), "{error}");
    }
}

#[test]
fn env_files_bind_strings_over_vars() {
    let wrangler = r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
        "vars": { "A": 1, "B": "b" } }"#;
    let dir = project(&[("wrangler.jsonc", wrangler), ("index.js", "")]);
    let process = Process::new(None, None, Vec::new());
    let options = RunOptions::default();
    let env = Vars(vec![
        ("A".to_owned(), "env".to_owned()),
        ("C".to_owned(), "c".to_owned()),
        ("WORKERD_CLUSTER_KEY".to_owned(), "k".to_owned()),
    ]);
    let path = dir.join("wrangler.jsonc");
    let path = path.to_str().unwrap();
    let message = read(super::super::load(path, &process, &options, None, false, &env).unwrap());
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    let bound: Vec<_> = (w.unwrap().get_bindings().unwrap().iter())
        .map(|b| {
            let worker::binding::Which::Text(t) = b.which().unwrap() else {
                panic!("not text");
            };
            let name = b.get_name().unwrap().to_str().unwrap();
            format!("{name}={}", t.unwrap().to_str().unwrap())
        })
        .collect();
    assert_eq!(bound, ["A=env", "B=b", "C=c"]);
    // Assets alone have no Worker to bind them to.
    let wrangler = r#"{ "compatibility_date": "2026-01-01", "assets": { "directory": "." } }"#;
    let dir = project(&[("wrangler.jsonc", wrangler)]);
    let path = dir.join("wrangler.jsonc");
    super::super::load(path.to_str().unwrap(), &process, &options, None, true, &env).unwrap();
}

#[test]
fn secrets_in_wrangler_config() {
    let wrangler = r#"{ "name": "app", "main": "index.js", "compatibility_date": "2026-01-01",
        "no_bundle": true, "vars": { "A": 1, "B": "b" },
        "secrets": { "required": ["S", "T"] },
        "kv_namespaces": [{ "binding": "KV", "id": "kv1" }] }"#;
    let dir = project(&[("wrangler.jsonc", wrangler), ("index.js", "")]);
    let path = dir.join("wrangler.jsonc");
    let path = path.to_str().unwrap();

    // With `secrets` defined, `--env-file` overrides existing `vars`, excludes undeclared keys,
    // and leaves `secret` and non-var bindings alone.
    let env = Vars(vec![
        ("A".to_owned(), "env".to_owned()),
        ("S".to_owned(), "file".to_owned()),
        ("KV".to_owned(), "k".to_owned()),
        ("EXTRA".to_owned(), "e".to_owned()),
        ("WORKERD_CLUSTER_KEY".to_owned(), "w".to_owned()),
    ]);
    let config = load_with_env(path, true, &env, &|n| n == "S" || n == "T").unwrap();
    assert_eq!(
        bound_entries(config),
        ["A=text:env", "B=text:b", "KV=kv", "S=env:S", "T=env:T"]
    );

    // `secrets: {}` enables explicit secrets mode without `--experimental` or required secrets.
    let wrangler = r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
        "vars": { "A": "a" }, "secrets": {} }"#;
    let dir = project(&[("wrangler.jsonc", wrangler), ("index.js", "")]);
    let config = load_with_env(
        dir.join("wrangler.jsonc").to_str().unwrap(),
        false,
        &env,
        &|_| false,
    )
    .unwrap();
    assert_eq!(bound_entries(config), ["A=text:env"]);

    // Collisions, duplicates, reserved `WORKERD_*` names and unknown fields are errors.
    for (config, want) in [
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "vars": { "A": "a" }, "secrets": { "required": ["A"] } }"#,
            r#""A" is bound more than once"#,
        ),
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets": { "required": ["A", "A"] } }"#,
            r#""A" is bound more than once"#,
        ),
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets": { "required": ["WORKERD_CLUSTER_KEY"] } }"#,
            "WORKERD_* variables are reserved",
        ),
        #[cfg(windows)]
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets": { "required": ["workerd_cluster_key"] } }"#,
            "WORKERD_* variables are reserved",
        ),
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets_store_secrets": [{ "binding": "K", "store_id": "s", "secret_name": "workerd-cluster-key" }] }"#,
            "WORKERD_* variables are reserved",
        ),
        (
            r#"{ "main": "index.js", "compatibility_date": "2026-01-01", "no_bundle": true,
                 "secrets": { "optional": ["A"] } }"#,
            "unknown field `optional`",
        ),
    ] {
        let e = load_project(&[("wrangler.jsonc", config), ("index.js", "")])
            .err()
            .unwrap();
        assert!(e.contains(want), "{e}");
    }
}
