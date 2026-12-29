// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Reads a Worker from `cloudflare.config.json` or a build output. A build output provides its
//! `worker.config.json`, the modules in `bundle/` that its `manifest` lists or a scan finds, and
//! the files in `assets/`, read into a [`Worker`]. Other top-level fields, such as `observability`
//! and `domains`, which apply only to deploys to Cloudflare, are ignored with a warning, as is an
//! unknown field anywhere; a binding, export, trigger or module that workerd cannot run, or a value
//! it does not know, is an error.

#![expect(
    clippy::empty_enums,
    reason = "serde derives an empty field enum for Env::Secret {} and Env::WorkerLoader {}"
)]

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;
use std::path::PathBuf;

use serde::Deserialize;
use serde::de::DeserializeOwned;
use serde::de::IgnoredAny;
use serde_json::Value;

use super::Assets;
use super::Binding;
use super::Check;
use super::Class;
use super::Consumer;
use super::DurableObject;
use super::EnvFiles;
use super::Kind;
use super::Retention;
use super::SimpleLimit;
use super::Source;
use super::State;
use super::Storage;
use super::Watch;
use super::Worker;
use super::Workflow;
use super::exported_classes;

#[derive(Deserialize)]
struct ProjectConfig {
    #[serde(rename = "$schema")]
    _schema: Option<String>,
    #[serde(rename = "accountId")]
    _account_id: Option<String>,
    #[serde(rename = "complianceRegion")]
    _compliance_region: Option<String>,
    #[serde(default)]
    containers: Vec<IgnoredAny>,
    worker: SourceWorker,
    #[serde(flatten)]
    other: BTreeMap<String, Value>,
}

#[derive(Deserialize)]
struct SourceWorker {
    entrypoint: String,
    #[serde(flatten)]
    config: WorkerConfig,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct WorkerConfig {
    name: String,
    compatibility_date: String,
    #[serde(default)]
    compatibility_flags: Vec<String>,
    #[serde(default)]
    env: BTreeMap<String, Value>,
    #[serde(default)]
    exports: BTreeMap<String, Value>,
    #[serde(default)]
    triggers: Vec<Value>,
    assets: Option<Value>,
    manifest: Option<Value>,
    #[serde(flatten)]
    other: BTreeMap<String, Value>,
}

/// An `env` entry.
#[derive(Deserialize)]
#[serde(
    tag = "type",
    rename_all = "kebab-case",
    rename_all_fields = "camelCase",
    deny_unknown_fields
)]
#[expect(
    dead_code,
    reason = "fields that workerd ignores, as for a wrangler config"
)]
enum Env {
    Text {
        value: String,
    },
    Json {
        value: Value,
    },
    #[expect(
        clippy::empty_enum_variants_with_brackets,
        reason = "serde ignores unknown fields on a unit variant of an internally tagged enum"
    )]
    Secret {},
    Kv {
        id: Option<String>,
        dev: Option<IgnoredAny>,
    },
    R2 {
        name: Option<String>,
        jurisdiction: Option<String>,
        dev: Option<IgnoredAny>,
    },
    D1 {
        name: Option<String>,
        id: Option<String>,
        jurisdiction: Option<String>,
        dev: Option<IgnoredAny>,
    },
    DurableObject {
        worker: String,
        export_name: String,
    },
    Queue {
        name: Option<String>,
        delivery_delay: Option<f64>,
        dev: Option<IgnoredAny>,
    },
    Workflow {
        name: String,
        worker: String,
        export_name: String,
    },
    Assets,
    RateLimit {
        namespace: String,
        simple: SimpleLimit,
    },
    SecretsStoreSecret {
        store_id: String,
        secret_name: String,
    },
    #[expect(
        clippy::empty_enum_variants_with_brackets,
        reason = "serde ignores unknown fields on a unit variant of an internally tagged enum"
    )]
    WorkerLoader {},
    #[serde(other)]
    Other,
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "kebab-case", deny_unknown_fields)]
enum Export {
    DurableObject(DurableObjectExport),
    Workflow(WorkflowExport),
    Worker(IgnoredAny),
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
#[expect(dead_code, reason = "transfers are errors, by their state")]
struct DurableObjectExport {
    #[serde(default)]
    state: State,
    storage: Option<Storage>,
    renamed_to: Option<String>,
    container: Option<String>,
    transferred_to: Option<String>,
    transfer_from: Option<String>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
#[expect(
    dead_code,
    reason = "settings that workerd ignores, as for a wrangler config"
)]
struct WorkflowExport {
    name: String,
    limits: Option<Limits>,
    concurrency: Option<Value>,
    schedules: Option<Value>,
    default_retention: Option<Retention>,
    jurisdiction: Option<String>,
    events: Option<Vec<IgnoredAny>>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Limits {
    steps: Option<u32>,
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "kebab-case", deny_unknown_fields)]
enum Trigger {
    Scheduled {
        schedule: String,
    },
    Queue(Consumer),
    Fetch(IgnoredAny),
    #[serde(other)]
    Other,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
struct Manifest {
    r#type: String,
    main_module: String,
    /// Each is parsed on its own, so that a field new to every module is ignored, not ambiguous.
    modules: BTreeMap<String, Value>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Module {
    r#type: String,
}

/// Read `cloudflare.config.json` and bundle its entrypoint after `check` accepts the Worker.
pub(super) fn read_source(file: &Path, watch: Watch, check: Check) -> Result<Worker, String> {
    let source = fs::read_to_string(file).map_err(|e| e.to_string())?;
    let ProjectConfig {
        worker,
        containers,
        other,
        ..
    } = serde_json::from_str(source.trim_start_matches('\u{feff}')).map_err(|e| e.to_string())?;
    for field in other.keys() {
        eprintln!("{}: ignoring \"{field}\"", file.display());
    }
    if !containers.is_empty() {
        return Err("containers are not supported yet".to_owned());
    }
    if worker.entrypoint.is_empty() || worker.entrypoint.starts_with('-') {
        return Err("worker.entrypoint must be a file path".to_owned());
    }
    if worker.config.manifest.is_some() || worker.config.assets.is_some() {
        return Err("manifest and assets require a build output".to_owned());
    }
    // esbuild treats "out=in" as an output name and a different input file.
    if worker.entrypoint.contains('=') {
        return Err("worker.entrypoint cannot contain '='".to_owned());
    }
    let mut w = make_worker(file, worker.config, "worker.")?;
    if let Some((name, _)) = w.env.iter().find(|(_, b)| matches!(b, Binding::Assets)) {
        return Err(format!("env.{name}: assets require a build output"));
    }
    check(&mut w)?;
    let root = file.parent().unwrap_or(file);
    // esbuild needs a literal "./" even on Windows to prevent package lookup.
    let mut entry = worker.entrypoint;
    if !Path::new(&entry).has_root() {
        entry.insert_str(0, "./");
    }
    w.modules = super::esbuild::bundle_main(root, &entry, ".cloudflare/tmp", watch)?;
    Ok(w)
}

/// The fields shared by a source config and a build output.
fn make_worker(file: &Path, c: WorkerConfig, prefix: &str) -> Result<Worker, String> {
    for field in c.other.keys() {
        if field == "unsafe" {
            return Err("unsafe is not supported".to_owned());
        }
        eprintln!("{}: ignoring \"{prefix}{field}\"", file.display());
    }
    let (durable_objects, exported) = exports(file, c.exports)?;
    let classes = exported_classes(&durable_objects)?;
    let (env, workflows) = bindings(file, c.env, &c.name, &classes, &exported)?;
    let (crons, consumers) = triggers(file, c.triggers)?;
    for name in exported
        .keys()
        .filter(|n| !workflows.values().any(|w| w.class == **n))
    {
        eprintln!(
            "{}: ignoring exports.{name}, a Workflow with no binding",
            file.display()
        );
    }
    Ok(Worker {
        name: Some(c.name),
        compatibility_date: c.compatibility_date,
        compatibility_flags: c.compatibility_flags,
        env,
        env_files: EnvFiles::None,
        classes,
        workflows,
        crons,
        consumers,
        assets: None,
        modules: vec![],
    })
}

/// The Worker in a build output, with its modules read after `check` accepts the rest.
pub(super) fn read(file: &Path, watch: Watch, check: Check) -> Result<Worker, String> {
    let source = fs::read_to_string(file).map_err(|e| e.to_string())?;
    let mut c: WorkerConfig = serde_json::from_str(&source).map_err(|e| e.to_string())?;
    let manifest = c.manifest.take();
    let assets = c.assets.take();
    let mut worker = make_worker(file, c, "")?;
    let dir = file.parent().unwrap_or(file);
    let (bundle, files_dir) = (dir.join("bundle"), dir.join("assets"));
    let has_assets = files_dir.is_dir();
    if !bundle.is_dir() && !has_assets {
        return Err(format!(
            "{}: There is neither a bundle/ nor an assets/ directory.",
            dir.display()
        ));
    }
    let assets_binding = worker
        .env
        .iter()
        .find(|(_, b)| matches!(b, Binding::Assets));
    if let (Some((name, _)), false) = (assets_binding, has_assets) {
        return Err(format!("env.{name}: There is no assets/ directory."));
    }
    worker.assets = match (assets, has_assets) {
        (Some(_), false) => {
            eprintln!(
                "{}: ignoring \"assets\": there is no assets/",
                dir.display()
            );
            None
        }
        (None, false) => None,
        (settings, true) => Some(Assets {
            dir: files_dir,
            ..settings.map_or_else(|| Ok(Assets::default()), |a| parse(file, a, "assets"))?
        }),
    };
    check(&mut worker)?;
    // As the reference reader does, a Worker without both is served as assets only.
    worker.modules = match (manifest, bundle.is_dir()) {
        (Some(m), true) => modules(file, &bundle, parse(file, m, "manifest")?, watch)?,
        (Some(_), false) => {
            eprintln!(
                "{}: ignoring the manifest: there is no bundle/",
                dir.display()
            );
            vec![]
        }
        (None, true) => {
            eprintln!("{}: ignoring bundle/: there is no manifest", dir.display());
            vec![]
        }
        (None, false) => vec![],
    };
    Ok(worker)
}

/// The Durable Object classes and the Workflows of `exports`, by name.
type Exports = (
    BTreeMap<String, DurableObject>,
    BTreeMap<String, WorkflowExport>,
);

/// The bindings of `env` and the Workflows they bind, by name.
type Bindings = (BTreeMap<String, Binding>, BTreeMap<String, Workflow>);

/// The Durable Object classes and the Workflows that `exports` of `file` declares.
fn exports(file: &Path, exports: BTreeMap<String, Value>) -> Result<Exports, String> {
    let (mut durable_objects, mut workflows) = (BTreeMap::new(), BTreeMap::new());
    for (name, e) in exports {
        let at = format!("exports.{name}");
        match parse(file, e, &at)? {
            Export::DurableObject(d) if d.container.is_some() => {
                return Err(format!("{at}: containers are not supported yet"));
            }
            Export::DurableObject(d) => {
                let (state, storage, renamed_to) = (d.state, d.storage, d.renamed_to);
                durable_objects.insert(
                    name,
                    DurableObject {
                        state,
                        storage,
                        renamed_to,
                    },
                );
            }
            Export::Workflow(f) if f.events.as_ref().is_some_and(|e| !e.is_empty()) => {
                return Err(format!("{at}: events are not supported"));
            }
            Export::Workflow(f) if f.schedules.is_some() => {
                return Err(format!("{at}: schedules are not supported"));
            }
            Export::Workflow(f) => {
                workflows.insert(name, f);
            }
            Export::Worker(_) => {}
        }
    }
    Ok((durable_objects, workflows))
}

/// The bindings in `env` of the Worker `this` in `file`, whose Durable Object bindings each name
/// one of the live `classes`, and the Workflows they bind, each with the settings of its class in
/// `exported`.
fn bindings(
    file: &Path,
    env: BTreeMap<String, Value>,
    this: &str,
    classes: &[Class],
    exported: &BTreeMap<String, WorkflowExport>,
) -> Result<Bindings, String> {
    let own = |at: &str, worker: &str| {
        if worker == this {
            Ok(())
        } else {
            Err(format!(
                "{at}: \"{worker}\" is another Worker, which is not supported yet"
            ))
        }
    };
    let (mut bindings, mut workflows) = (BTreeMap::new(), BTreeMap::new());
    for (name, b) in env {
        let at = format!("env.{name}");
        let kind = b["type"].clone();
        let binding = match parse(file, b, &at)? {
            Env::Text { value } => Binding::Text(value),
            Env::Json { value } => Binding::Json(value),
            Env::Secret {} => Binding::Secret,
            Env::Kv { id, .. } => Binding::Kv { id },
            Env::R2 { name: bucket, .. } => Binding::R2 { bucket },
            Env::D1 { id, .. } => Binding::D1 { id },
            Env::DurableObject {
                worker,
                export_name,
            } => {
                own(&at, &worker)?;
                if !classes.iter().any(|c| c.name == export_name) {
                    return Err(format!(
                        "{at}: exports has no Durable Object \"{export_name}\""
                    ));
                }
                Binding::DurableObject { class: export_name }
            }
            Env::Queue {
                delivery_delay: Some(_),
                ..
            } => return Err(format!("{at}: deliveryDelay is not supported")),
            Env::Queue { name: queue, .. } => Binding::Queue {
                queue: queue.unwrap_or_else(|| name.clone()),
            },
            Env::Workflow {
                name: workflow,
                worker,
                export_name,
            } => {
                own(&at, &worker)?;
                if workflows
                    .get(&workflow)
                    .is_some_and(|w: &Workflow| w.class != export_name)
                {
                    return Err(format!("{at}: Workflow \"{workflow}\" has two classes"));
                }
                let settings = exported.get(&export_name);
                workflows.insert(
                    workflow.clone(),
                    Workflow {
                        steps: settings.and_then(|f| f.limits.as_ref()?.steps),
                        retention: settings.and_then(|f| f.default_retention.clone()),
                        class: export_name,
                    },
                );
                Binding::Workflow { name: workflow }
            }
            Env::Assets => Binding::Assets,
            Env::RateLimit { namespace, simple } => Binding::RateLimit { namespace, simple },
            Env::SecretsStoreSecret {
                store_id,
                secret_name,
            } => Binding::SecretsStoreSecret {
                store_id,
                secret_name,
            },
            Env::WorkerLoader {} => Binding::WorkerLoader,
            Env::Other => return Err(format!("{at}: {kind} bindings are not supported")),
        };
        bindings.insert(name, binding);
    }
    Ok((bindings, workflows))
}

/// The cron schedules and the queue consumers in `triggers` of `file`, whose routes it ignores.
fn triggers(file: &Path, triggers: Vec<Value>) -> Result<(Vec<String>, Vec<Consumer>), String> {
    let (mut crons, mut consumers) = (vec![], vec![]);
    for (i, t) in triggers.into_iter().enumerate() {
        let at = format!("triggers[{i}]");
        let kind = t["type"].clone();
        match parse(file, t, &at)? {
            Trigger::Scheduled { schedule } => crons.push(schedule),
            Trigger::Queue(consumer) => consumers.push(consumer),
            Trigger::Fetch(_) => eprintln!(
                "{}: ignoring {at}, a route, which applies only to deploys to Cloudflare",
                file.display()
            ),
            Trigger::Other => return Err(format!("{at}: {kind} triggers are not supported")),
        }
    }
    Ok((crons, consumers))
}

/// The modules in `bundle` that `manifest`, of `file`, names, the main module first: those it
/// lists, and if it is partial, the `.js` and `.mjs` files there, as ES modules. Source maps are
/// left out.
fn modules(
    file: &Path,
    bundle: &Path,
    manifest: Manifest,
    watch: Watch,
) -> Result<Vec<Source>, String> {
    let Manifest {
        r#type,
        main_module: main,
        modules: listed,
    } = manifest;
    let mut modules = BTreeMap::new();
    for (name, m) in listed {
        let m: Module = parse(file, m, &format!("manifest.modules.{name}"))?;
        modules.insert(name, m.r#type);
    }
    match (r#type.as_str(), modules.get(&main).cloned().as_deref()) {
        ("complete", Some("esm")) => {}
        ("complete", Some(_)) => {
            return Err(format!(
                "manifest: {main}: The main module is not an ES module."
            ));
        }
        ("complete", None) => {
            return Err(format!(
                "manifest: {main}: A complete manifest lists its main module."
            ));
        }
        // As the reference reader does, the modules it lists take the place of those found.
        ("partial", _) => {
            for path in bundle_files(bundle) {
                let kind = match path.extension().and_then(|e| e.to_str()) {
                    Some("js" | "mjs") => "esm",
                    Some("map") => "sourcemap",
                    _ => continue,
                };
                let name = path.strip_prefix(bundle).unwrap_or(&path).to_string_lossy();
                let name = name.replace('\\', "/");
                modules.entry(name).or_insert_with(|| kind.to_owned());
            }
            if modules.get(&main).is_none_or(|kind| kind != "esm") {
                return Err(format!(
                    "manifest: {main}: The main module is not an ES module in bundle/."
                ));
            }
        }
        (other, _) => return Err(format!("manifest: unknown type \"{other}\"")),
    }
    let mut modules: Vec<_> = modules.into_iter().collect();
    modules.sort_by_key(|(name, _)| *name != main);
    let canonical = |p: &Path| fs::canonicalize(p).map_err(|e| format!("{}: {e}", p.display()));
    let root = canonical(bundle)?;
    if !root.starts_with(canonical(bundle.parent().unwrap_or(bundle))?) {
        return Err(format!(
            "{}: The link leads outside the build output.",
            bundle.display()
        ));
    }
    let mut sources = Vec::new();
    for (name, kind) in modules {
        let kind = match kind.as_str() {
            "esm" => Kind::EsModule,
            "cjs" => Kind::CommonJs,
            "wasm" => Kind::Wasm,
            "text" => Kind::Text,
            "data" => Kind::Data,
            "json" => Kind::Json,
            "sourcemap" => continue,
            other => {
                return Err(format!(
                    "manifest: {name}: {other} modules are not supported"
                ));
            }
        };
        let path = bundle.join(&name);
        watch(&path)?;
        let real = canonical(&path)?;
        if !real.starts_with(&root) {
            return Err(format!("manifest: {name}: The module is outside bundle/."));
        }
        let bytes = fs::read(&real).map_err(|e| format!("{}: {e}", path.display()))?;
        sources.push(Source {
            name,
            kind,
            bytes,
            file: Some(real),
        });
    }
    Ok(sources)
}

/// Every file under `dir`, as the reference reader scans `bundle/`: nothing skipped, symlinks not
/// followed.
fn bundle_files(dir: &Path) -> Vec<PathBuf> {
    let mut files = Vec::new();
    for e in fs::read_dir(dir).into_iter().flatten().flatten() {
        match e.file_type() {
            Ok(t) if t.is_dir() => files.extend(bundle_files(&e.path())),
            Ok(t) if t.is_file() => files.push(e.path()),
            _ => {}
        }
    }
    files
}

/// `value`, at `at` in `file`, as a `T`. A field that `T` does not know is ignored with a warning,
/// since a newer build output may add one; an unknown type or value is an error, since there is
/// nothing to fall back to.
fn parse<T: DeserializeOwned>(file: &Path, mut value: Value, at: &str) -> Result<T, String> {
    loop {
        let e = match serde_json::from_value(value.clone()) {
            Ok(t) => return Ok(t),
            Err(e) => e,
        };
        let message = e.to_string();
        let field = (message.strip_prefix("unknown field `")).and_then(|m| m.split('`').next());
        let Some(path) = field.and_then(|f| remove_field(&mut value, f)) else {
            return Err(format!("{at}: {message}"));
        };
        eprintln!("{}: ignoring \"{at}{path}\"", file.display());
    }
}

/// Removes the field `name` from `value`, if exactly one object in it has one, and answers its
/// path, as `.a[0].b`.
fn remove_field(value: &mut Value, name: &str) -> Option<String> {
    fn count(v: &Value, name: &str) -> usize {
        match v {
            Value::Object(o) => {
                usize::from(o.contains_key(name))
                    + o.values().map(|v| count(v, name)).sum::<usize>()
            }
            Value::Array(a) => a.iter().map(|v| count(v, name)).sum(),
            _ => 0,
        }
    }
    fn take(v: &mut Value, name: &str) -> Option<String> {
        match v {
            Value::Object(o) => {
                if o.remove(name).is_some() {
                    return Some(format!(".{name}"));
                }
                (o.iter_mut()).find_map(|(k, v)| Some(format!(".{k}{}", take(v, name)?)))
            }
            Value::Array(a) => (a.iter_mut().enumerate())
                .find_map(|(i, v)| Some(format!("[{i}]{}", take(v, name)?))),
            _ => None,
        }
    }
    if count(value, name) == 1 {
        take(value, name)
    } else {
        None
    }
}
