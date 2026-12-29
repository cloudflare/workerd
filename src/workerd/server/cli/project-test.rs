// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use workerd_capnp::service;
use workerd_capnp::worker;

use super::*;

/// A fresh directory in the test's temp directory holding `files`.
pub(super) fn project(files: &[(&str, &str)]) -> PathBuf {
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;

    static COUNTER: AtomicUsize = AtomicUsize::new(0);
    let tmp = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let dir = tmp.join(format!(
        "workerd-project-test-{}-{}",
        std::process::id(),
        COUNTER.fetch_add(1, Ordering::Relaxed)
    ));
    for (name, contents) in files {
        let path = dir.join(name);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, contents).unwrap();
    }
    dir
}

pub(super) fn read(config: Config) -> capnp::message::Reader<capnp::serialize::OwnedSegments> {
    let bytes: Vec<u8> = config
        .into_words()
        .iter()
        .flat_map(|w| w.to_ne_bytes())
        .collect();
    capnp::serialize::read_message(bytes.as_slice(), capnp::message::ReaderOptions::new()).unwrap()
}

/// [`super::load`] without `--env-file` variables.
pub(super) fn load(
    path: &str,
    process: &Process,
    options: &RunOptions,
    data_dir: Option<&Path>,
    experimental: bool,
) -> Result<Config, String> {
    super::load(
        path,
        process,
        options,
        data_dir,
        experimental,
        &Vars::default(),
    )
}

/// [`super::translate`] for `serve` with a test environment predicate.
pub(super) fn load_with_env(
    path: &str,
    experimental: bool,
    env: &Vars,
    has_env: &dyn Fn(&str) -> bool,
) -> Result<Config, String> {
    let process = Process::new(None, None, Vec::new());
    let options = RunOptions::default();
    let target = Target::Serve {
        options: &options,
        data_dir: None,
        experimental,
        env,
        secrets: SecretEnv::Require(has_env),
    };
    translate(path, &process, &target).map(|(_, config)| config)
}

/// The first Worker's bindings as `name=kind[:value]` strings.
pub(super) fn bound_entries(config: Config) -> Vec<String> {
    let message = read(config);
    let services = (message.get_root::<config::Reader>().unwrap().get_services()).unwrap();
    let service::Which::Worker(w) = services.get(0).which().unwrap() else {
        panic!("not a worker");
    };
    (w.unwrap().get_bindings().unwrap().iter())
        .map(|b| {
            let name = b.get_name().unwrap().to_str().unwrap();
            match b.which().unwrap() {
                worker::binding::Which::Text(t) => {
                    format!("{name}=text:{}", t.unwrap().to_str().unwrap())
                }
                worker::binding::Which::FromEnvironment(v) => {
                    format!("{name}=env:{}", v.unwrap().to_str().unwrap())
                }
                worker::binding::Which::KvNamespace(_) => format!("{name}=kv"),
                worker::binding::Which::WorkerLoader(_) => format!("{name}=worker-loader"),
                _ => panic!("unexpected binding"),
            }
        })
        .collect()
}

pub(super) const MAIN: &str = "export default { fetch() { return new Response('hi') } }";

/// The entry Worker of a project's build output.
pub(super) const WORKER: &str = ".cloudflare/output/v1/workers/default";

/// The config the Worker directory `dir` holds, as `serve` reads it.
pub(super) fn load_worker(dir: &Path, experimental: bool) -> Result<Config, String> {
    let path = named_config(dir.to_str().unwrap())?.unwrap();
    load(
        path.to_str().unwrap(),
        &Process::new(None, None, Vec::new()),
        &RunOptions::default(),
        None,
        experimental,
    )
}

#[test]
fn cloudflare_json_precedes_wrangler_unless_named_explicitly() {
    let dir = project(&[
        (
            "cloudflare.config.json",
            r#"{"worker":{"name":"app","compatibilityDate":"2026-01-01"}}"#,
        ),
        (
            "wrangler.json",
            r#"{"main":"index.js","compatibility_date":"2026-01-01","no_bundle":true}"#,
        ),
        ("index.js", MAIN),
    ]);
    for path in [&dir, &dir.join("cloudflare.config.json")] {
        let error = load_worker(path, false).err().unwrap();
        assert!(error.contains("entrypoint"), "{error}");
    }
    load_worker(&dir.join("wrangler.json"), false).unwrap();
}

#[test]
fn source_config_checks_fields_before_bundling() {
    for (field, value, expected) in [
        (
            "entrypoint",
            json!(""),
            "worker.entrypoint must be a file path",
        ),
        (
            "entrypoint",
            json!("--help"),
            "worker.entrypoint must be a file path",
        ),
        (
            "entrypoint",
            json!("app=v2.ts"),
            "worker.entrypoint cannot contain '='",
        ),
        (
            "manifest",
            json!({}),
            "manifest and assets require a build output",
        ),
        (
            "assets",
            json!({}),
            "manifest and assets require a build output",
        ),
        (
            "env",
            json!({"FILES": {"type": "assets"}}),
            "env.FILES: assets require a build output",
        ),
    ] {
        let mut config = json!({"worker": {
            "name": "app", "compatibilityDate": "2026-01-01", "entrypoint": "index.js"
        }});
        config["worker"][field] = value;
        let dir = project(&[(SOURCE_CONFIG, &config.to_string())]);
        assert_eq!(load_worker(&dir, false).err().unwrap(), expected);
    }
}

#[test]
fn source_config_accepts_a_bom_and_unknown_fields() {
    let config = json!({"future": {}, "worker": {
        "name": "app", "compatibilityDate": "2026-01-01", "entrypoint": "index.js", "future": true
    }});
    let dir = project(&[(SOURCE_CONFIG, &format!("\u{feff}{config}"))]);
    let result = build_output::read_source(&dir.join(SOURCE_CONFIG), &|_| unreachable!(), &|w| {
        assert_eq!(w.name.as_deref(), Some("app"));
        Err("checked".to_owned())
    });
    assert_eq!(result.err().unwrap(), "checked");
}

#[test]
fn explicit_project_config_errors_suggest_the_next_step() {
    let dir = project(&[(SOURCE_CONFIG, "{}"), ("cloudflare.config.ts", "")]);
    let ts = dir.join("cloudflare.config.ts");
    assert!(
        named_config(ts.to_str().unwrap())
            .unwrap_err()
            .contains("cf build")
    );
    let missing = dir.join("wrangler.json");
    let error = named_config(missing.to_str().unwrap()).unwrap_err();
    assert!(error.ends_with(&format!(
        "Did you mean {}?",
        dir.join(SOURCE_CONFIG).display()
    )));
}

#[test]
fn a_project_with_a_build_output_serves_its_entry_worker() {
    const CONFIG: &str = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "exports": { "Counter": { "type": "durable-object", "storage": "sqlite" } },
        "manifest": { "type": "complete", "mainModule": "index.js",
                      "modules": { "index.js": { "type": "esm" },
                                   "data.json": { "type": "json" } } } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), CONFIG),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
        (&format!("{WORKER}/bundle/data.json"), "{}"),
        ("cloudflare.config.json", "{}"),
        ("wrangler.json", "{}"),
    ]);
    let file = dir.join(WORKER).join("worker.config.json");
    assert_eq!(named_config(dir.to_str().unwrap()).unwrap().unwrap(), file);
    let message = read(load_worker(&dir, false).unwrap());
    let config = message.get_root::<config::Reader>().unwrap();
    let service::Which::Worker(worker) = config.get_services().unwrap().get(0).which().unwrap()
    else {
        panic!("expected a worker service")
    };
    let worker::Which::Modules(modules) = worker.unwrap().which().unwrap() else {
        panic!("expected a modules worker")
    };
    let modules: Vec<_> = (modules.unwrap().iter())
        .map(|m| {
            let json = matches!(m.which().unwrap(), worker::module::Which::Json(_));
            (m.get_name().unwrap().to_string().unwrap(), json)
        })
        .collect();
    assert_eq!(
        modules,
        [
            ("index.js".to_owned(), false),
            ("data.json".to_owned(), true)
        ]
    );
    // The project keeps the state, and deploy, like serve, uses the build output.
    assert!(dir.join(".cloudflare/state/workerd/v1").is_dir());
    let deployed = crate::deploy::project(dir.to_str().unwrap(), false).unwrap();
    assert_eq!(deployed, crate::deploy::Project::Worker(file.clone()));
    // A worker.config.json is not a config to name, nor is its directory a project.
    let error = named_config(file.to_str().unwrap()).unwrap_err();
    assert!(error.ends_with("not its worker.config.json."), "{error}");
    let error = named_config(dir.join(WORKER).to_str().unwrap()).unwrap_err();
    assert!(
        error.contains("does not contain .cloudflare/output"),
        "{error}"
    );
}

#[test]
fn a_build_output_that_workerd_cannot_run_is_an_error() {
    let partial = |fields: &str| {
        format!(
            r#""manifest": {{ "type": "partial", "mainModule": "index.js", "modules": {{}} }},
                {fields}"#
        )
    };
    for (fields, error) in [
        (
            partial(r#""env": { "B": { "type": "browser" } }"#),
            r#"env.B: "browser" bindings are not supported"#,
        ),
        (
            partial(r#""env": { "J": { "type": "json", "value": { "x": 1 }, "x": 2 } }"#),
            "env.J: unknown field `x`",
        ),
        (
            partial(
                r#""env": { "C": { "type": "durable-object", "worker": "w", "exportName": "C" } }"#,
            ),
            r#"env.C: "w" is another Worker"#,
        ),
        (
            partial(
                r#""env": { "C": { "type": "durable-object", "worker": "app", "exportName": "C" } },
                   "exports": { "C": { "type": "durable-object", "state": "deleted" } }"#,
            ),
            r#"env.C: exports has no Durable Object "C""#,
        ),
        (
            partial(
                r#""exports": { "C": { "type": "durable-object", "storage": "sqlite",
                                       "container": "c" } }"#,
            ),
            "exports.C: containers are not supported yet",
        ),
        (
            partial(r#""triggers": [{ "type": "email", "addresses": [] }]"#),
            r#"triggers[0]: "email" triggers are not supported"#,
        ),
        (partial(r#""unsafe": {}"#), "unsafe is not supported"),
        (
            partial(
                r#""env": {
                    "A": { "type": "workflow", "name": "w", "worker": "app", "exportName": "A" },
                    "B": { "type": "workflow", "name": "w", "worker": "app", "exportName": "B" } }"#,
            ),
            r#"env.B: Workflow "w" has two classes"#,
        ),
        (
            partial(r#""env": { "A": { "type": "assets" } }"#),
            "env.A: There is no assets/ directory.",
        ),
        (
            r#""manifest": { "type": "complete", "mainModule": "index.js",
                             "modules": { "index.js": { "type": "cjs" } } }"#
                .to_owned(),
            "manifest: index.js: The main module is not an ES module.",
        ),
        (
            r#""manifest": { "type": "complete", "mainModule": "index.js",
                             "modules": { "index.js": { "type": "esm" },
                                          "../worker.config.json": { "type": "text" } } }"#
                .to_owned(),
            "manifest: ../worker.config.json: The module is outside bundle/.",
        ),
        (
            r#""manifest": { "type": "partial", "mainModule": "main.js", "modules": {} }"#
                .to_owned(),
            "manifest: main.js: The main module is not an ES module in bundle/.",
        ),
        (
            r#""manifest": { "type": "complete", "mainModule": "index.js", "modules": {} }"#
                .to_owned(),
            "manifest: index.js: A complete manifest lists its main module.",
        ),
        (
            r#""manifest": { "type": "complete", "mainModule": "index.js",
                             "modules": { "index.js": { "type": "esm" },
                                          "m.py": { "type": "python" } } }"#
                .to_owned(),
            "manifest: m.py: python modules are not supported",
        ),
    ] {
        let config = format!(r#"{{ "name": "app", "compatibilityDate": "2026-01-01", {fields} }}"#);
        let dir = project(&[
            (&format!("{WORKER}/worker.config.json"), &config),
            (&format!("{WORKER}/bundle/index.js"), MAIN),
        ]);
        let e = load_worker(&dir, true).err().unwrap();
        assert!(e.contains(error), "{e}");
    }
}

#[cfg(unix)]
#[test]
fn a_build_output_serves_no_bundle_from_outside_it() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        ("src/index.js", MAIN),
    ]);
    std::os::unix::fs::symlink(dir.join("src"), dir.join(WORKER).join("bundle")).unwrap();
    let e = load_worker(&dir, true).err().unwrap();
    assert!(
        e.ends_with("The link leads outside the build output."),
        "{e}"
    );
}

#[test]
fn unknown_fields_in_a_build_output_are_ignored() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "env": { "KV": { "type": "kv", "idd": "x" },
                 "S": { "type": "secret", "newField": 1 },
                 "LOADER": { "type": "worker-loader", "newField": 1 },
                 "RL": { "type": "rate-limit", "namespace": "1",
                         "simple": { "limit": 1, "period": 60, "burst": 2 } } },
        "exports": { "C": { "type": "durable-object", "storage": "sqlite", "newField": 1 } },
        "triggers": [{ "type": "scheduled", "schedule": "* * * * *", "region": "eu" }],
        "manifest": { "type": "partial", "mainModule": "index.js", "hash": "x",
                      "modules": { "a.js": { "type": "esm", "size": 1 },
                                   "b.js": { "type": "esm", "size": 1 } } } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
        (&format!("{WORKER}/bundle/a.js"), ""),
        (&format!("{WORKER}/bundle/b.js"), ""),
    ]);
    let path = named_config(dir.to_str().unwrap()).unwrap().unwrap();
    load_with_env(path.to_str().unwrap(), true, &Vars::default(), &|n| {
        n == "S"
    })
    .unwrap();
}

#[test]
fn secrets_and_env_files_on_a_build_output() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "env": { "A": { "type": "text", "value": "a" },
                 "S": { "type": "secret" },
                 "T": { "type": "secret" } },
        "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
    ]);
    let path = named_config(dir.to_str().unwrap()).unwrap().unwrap();
    let path = path.to_str().unwrap();
    let empty = Vars::default();

    // Missing secrets fail at startup; deployments refuse secret bindings.
    let e = load_with_env(path, false, &empty, &|_| false)
        .err()
        .unwrap();
    assert!(e.contains("missing secrets: S, T"), "{e}");
    let e = load_with_env(path, false, &empty, &|n| n == "S")
        .err()
        .unwrap();
    assert!(e.contains("missing secret: T"), "{e}");
    let process = Process::new(None, None, Vec::new());
    let e = load_deployment(path, Some("app"), &process).err().unwrap();
    assert!(
        e.contains("env.S: A deployment cannot have secret bindings."),
        "{e}"
    );

    // Secrets bind `fromEnvironment` without `--experimental`; `--env-file` neither overrides
    // `text` bindings nor adds undeclared keys; `compile` skips the missing-secret check.
    let vars = Vars(vec![
        ("A".to_owned(), "env".to_owned()),
        ("S".to_owned(), "from-file".to_owned()),
        ("EXTRA".to_owned(), "x".to_owned()),
        ("WORKERD_CLUSTER_KEY".to_owned(), "k".to_owned()),
    ]);
    let served = load_with_env(path, false, &vars, &|n| n == "S" || n == "T").unwrap();
    assert_eq!(bound_entries(served), ["A=text:a", "S=env:S", "T=env:T"]);
    let compiled = super::compile(path, &process).unwrap();
    assert_eq!(bound_entries(compiled), ["A=text:a", "S=env:S", "T=env:T"]);

    // `test`/`bench`/`repl` warn and omit only the missing secret.
    let target = Target::Serve {
        options: &RunOptions::default(),
        data_dir: None,
        experimental: false,
        env: &empty,
        secrets: SecretEnv::Warn(&|n| n == "S"),
    };
    let (_, warned) = translate(path, &process, &target).unwrap();
    assert_eq!(bound_entries(warned), ["A=text:a", "S=env:S"]);
}

#[test]
fn a_project_with_state_where_workerd_kept_it_before_is_refused() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
        (".wrangler/state/workerd/kv/data", ""),
    ]);
    let e = load_worker(&dir, false).err().unwrap();
    assert!(
        e.contains("workerd no longer reads this directory") && e.contains(" && mv "),
        "{e}"
    );
    assert!(!dir.join(".cloudflare/state").exists());
    fs::create_dir_all(dir.join(STATE_DIR)).unwrap();
    let e = load_worker(&dir, false).err().unwrap();
    assert!(e.contains("which exists too"), "{e}");
    // --data-dir names the state directory, so the old one is not in the way.
    let path = named_config(dir.to_str().unwrap()).unwrap().unwrap();
    let data = dir.join(".wrangler/state/workerd");
    let process = Process::new(None, None, Vec::new());
    load(
        path.to_str().unwrap(),
        &process,
        &RunOptions::default(),
        Some(&data),
        false,
    )
    .unwrap();
}

#[test]
fn a_partial_manifest_takes_every_js_file_in_bundle() {
    // It may list its main module, as the reference reader allows.
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "manifest": { "type": "partial", "mainModule": "index.js",
                      "modules": { "index.js": { "type": "esm" } } } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
        (&format!("{WORKER}/bundle/.vite/a.js"), ""),
        (&format!("{WORKER}/bundle/node_modules/b.mjs"), ""),
        (&format!("{WORKER}/bundle/c.txt"), ""),
    ]);
    let message = read(load_worker(&dir, false).unwrap());
    let config = message.get_root::<config::Reader>().unwrap();
    let service::Which::Worker(worker) = config.get_services().unwrap().get(0).which().unwrap()
    else {
        panic!("expected a worker service")
    };
    let worker::Which::Modules(modules) = worker.unwrap().which().unwrap() else {
        panic!("expected a modules worker")
    };
    let names: Vec<_> = (modules.unwrap().iter())
        .map(|m| m.get_name().unwrap().to_string().unwrap())
        .collect();
    assert_eq!(names, ["index.js", ".vite/a.js", "node_modules/b.mjs"]);
}

#[test]
fn a_project_whose_build_output_workerd_cannot_read_is_an_error() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01" }"#;
    let worker = format!("{WORKER}/worker.config.json");
    for (files, error) in [
        (
            &[(worker.as_str(), config)][..],
            "There is neither a bundle/ nor an assets/ directory.",
        ),
        (
            &[(
                ".cloudflare/output/v2/workers/default/worker.config.json",
                config,
            )],
            "This build output uses format v2, but workerd reads v1. Upgrade workerd.",
        ),
        (
            &[
                (
                    ".cloudflare/output/v2/workers/default/worker.config.json",
                    config,
                ),
                ("cloudflare.config.json", "{}"),
            ],
            "cloudflare.config.json explicitly to use the source.",
        ),
        (
            &[(
                ".cloudflare/output/v0/workers/default/worker.config.json",
                config,
            )],
            "uses the older v0 format. Upgrade the tool that wrote it and rebuild.",
        ),
        (
            &[(
                ".cloudflare/output/v1/workers/other/worker.config.json",
                config,
            )],
            "There is no v1/workers/default/worker.config.json.",
        ),
        (
            &[
                ("cloudflare.config.ts", ""),
                ("cloudflare.config.json", "{}"),
            ],
            "Found both cloudflare.config.ts and cloudflare.config.json.",
        ),
        (
            &[("cloudflare.config.ts", "")],
            "There is no build output. Run `cf build` to write it from cloudflare.config.ts.",
        ),
    ] {
        let e = load_worker(&project(files), false).err().unwrap();
        assert!(e.ends_with(error), "{e}");
    }
}

#[test]
fn worker_loader_in_build_output_and_source_config() {
    let config = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "env": { "LOADER": { "type": "worker-loader" },
                 "OTHER": { "type": "worker-loader" } },
        "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#;
    let dir = project(&[
        (&format!("{WORKER}/worker.config.json"), config),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
    ]);
    // Works without --experimental and emits anonymous workerLoader bindings with no limits.
    let built = load_worker(&dir, false).unwrap();
    let message = read(built);
    let root = message.get_root::<config::Reader>().unwrap();
    let services = root.get_services().unwrap();
    assert_eq!(services.len(), 1);
    let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
        panic!("expected a worker service");
    };
    let bindings = worker.unwrap().get_bindings().unwrap();
    assert_eq!(bindings.len(), 2);
    for (i, expected_name) in [(0, "LOADER"), (1, "OTHER")] {
        let binding = bindings.get(i);
        assert_eq!(binding.get_name().unwrap(), expected_name);
        let worker::binding::Which::WorkerLoader(loader) = binding.which().unwrap() else {
            panic!("expected a workerLoader binding");
        };
        assert!(!loader.has_id());
        assert!(!loader.has_limits());
    }

    // WORKERD_ISOLATE_MEMORY_MB fills missing limits on project worker-loader bindings.
    let with_mem = load_worker(&dir, false)
        .unwrap()
        .with_environment(|name| (name == "WORKERD_ISOLATE_MEMORY_MB").then(|| "64".into()))
        .unwrap();
    let message = read(with_mem);
    let services = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_services()
        .unwrap();
    let service::Which::Worker(worker) = services.get(0).which().unwrap() else {
        panic!("expected a worker service");
    };
    for binding in worker.unwrap().get_bindings().unwrap() {
        let worker::binding::Which::WorkerLoader(loader) = binding.which().unwrap() else {
            panic!("expected a workerLoader binding");
        };
        assert_eq!(loader.get_limits().unwrap().get_memory_mb(), 64);
    }

    // Deployments support worker-loader bindings and pass deployment validation.
    let path = named_config(dir.to_str().unwrap()).unwrap().unwrap();
    let process = Process::new(None, None, Vec::new());
    let (name, deployment) = load_deployment(path.to_str().unwrap(), None, &process).unwrap();
    assert_eq!(name, "app");
    assert_eq!(crate::deploy::check(&name, &deployment.to_bytes()), Ok(()));
    assert_eq!(
        bound_entries(deployment),
        ["LOADER=worker-loader", "OTHER=worker-loader"]
    );

    // cloudflare.config.json parses worker-loader in worker.env before bundling.
    let source = json!({
        "worker": {
            "name": "app",
            "compatibilityDate": "2026-01-01",
            "entrypoint": "index.js",
            "env": { "LOADER": { "type": "worker-loader" } }
        }
    });
    let source_dir = project(&[(SOURCE_CONFIG, &source.to_string())]);
    let result =
        build_output::read_source(&source_dir.join(SOURCE_CONFIG), &|_| unreachable!(), &|w| {
            assert!(matches!(w.env.get("LOADER"), Some(Binding::WorkerLoader)));
            Err("checked".to_owned())
        });
    assert_eq!(result.err().unwrap(), "checked");

    // Empty binding names and assets-only workers with worker-loader are rejected.
    let empty_name = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "env": { "": { "type": "worker-loader" } },
        "manifest": { "type": "partial", "mainModule": "index.js", "modules": {} } }"#;
    let empty_dir = project(&[
        (&format!("{WORKER}/worker.config.json"), empty_name),
        (&format!("{WORKER}/bundle/index.js"), MAIN),
    ]);
    assert_eq!(
        load_worker(&empty_dir, false).err().unwrap(),
        "worker-loader binding name cannot be empty"
    );

    let assets_only_cfg = r#"{ "name": "app", "compatibilityDate": "2026-01-01",
        "env": { "LOADER": { "type": "worker-loader" } } }"#;
    let assets_dir = project(&[
        (&format!("{WORKER}/worker.config.json"), assets_only_cfg),
        (&format!("{WORKER}/assets/index.html"), "hi"),
    ]);
    assert_eq!(
        load_worker(&assets_dir, true).err().unwrap(),
        "env.LOADER needs a Worker, but there is no main module"
    );
}
