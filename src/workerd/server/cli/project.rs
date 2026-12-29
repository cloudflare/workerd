// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A project's [`Worker`] translated into a workerd `Config`. [`build_output`] reads the build
//! output or `cloudflare.config.json`. [`wrangler`] converts Wrangler configs to the same model.
//!
//! Durable Objects are stored on disk in the state directory, `.cloudflare/state/workerd/v1/` in
//! the project unless `--data-dir` names another, one directory per class, named `<name>-<key>` by
//! its storage key (see [`exported_classes`]). The disk service is named `<name>-do-storage`, or
//! [`CLUSTER_STORAGE`] when `--cluster-addr` joins the config to a cluster, which defines it even
//! for a project without Durable Objects, in the state directory's `do/`. The bundled Workers'
//! disks and the Cache API's entries are in the state directory too. `workerd compile` translates
//! for a server that joins no cluster. Joined, KV keeps its large values in the cluster's bucket.
//!
//! Every binding but `text`, `json`, `secret`, `durable-object` and `worker-loader`, every trigger
//! and assets need `--experimental`. `kv` bindings are bindings to the Worker `<name>-kv` (the
//! bundled module `/workerd/kv.js`), with the namespace's `id` (else its binding name) in their
//! props. Its objects are in the state directory's `kv/`, and its large values in `kv/blobs/`
//! there. `r2` bindings are bindings to the Worker `<name>-r2` (the bundled module
//! `/workerd/r2.js`) in the same way, with the bucket's name (else the binding name) in their
//! props. Its objects are in the state directory's `r2/`, one store object per R2 object.
//! `scheduled` triggers are the schedule of the Worker `<name>-cron` (the bundled module
//! `/workerd/cron.js`), whose objects are in the state directory's `cron/`. Queues are served by
//! the Worker `<name>-queues` (the bundled module `/workerd/queues.js`): each `queue` binding is a
//! producer, and each `queue` trigger a consumer that delivers to this Worker; its messages are in
//! the state directory's `queues/`. Workflows run on the Worker `<name>-workflows` (the bundled
//! module `/workerd/workflows.js`), the engine of this Worker's `workflowsEngine`; each `workflow`
//! binding is the Workflow API over it, and its instances are in the state directory's
//! `workflows/`. Its step limit and default retention apply. `secret` bindings become
//! `fromEnvironment` bindings of the same name. If unset, `serve` fails and `test`, `bench`, and
//! `repl` warn and omit the binding. `compile` defers the lookup to runtime.
//! `d1` bindings are the D1 API over the Worker `<name>-d1` (the bundled module `/workerd/d1.js`),
//! with the database's `id`, else the binding name, in their props; migrations are not applied. Its
//! databases are in the state directory's `d1/`. `secrets-store-secret` bindings are the entrypoint
//! `SecretsStoreSecret` of the Worker `<name>-secrets-store` (the bundled module
//! `/workerd/secrets-store.js`), the store and secret name in their props. A secret's value is the
//! variable [`secret_variable`] names after its name, read when the server starts and never
//! stored; a Worker can only `get()` it, as on Cloudflare. `rate-limit` bindings are the
//! entrypoint `RateLimit` of the Worker `<name>-ratelimit` (the bundled module
//! `/workerd/ratelimit.js`), its settings in their props, so they are called over JS RPC; it keeps
//! its counts in memory. Assets are served by the assets service `<name>-assets`, which routes each
//! request to this Worker or to a file as Cloudflare does; an `assets` binding is its `AssetWorker`
//! entrypoint. A Worker without modules serves only the files. Under `--experimental` the Worker's
//! `caches` are served by the cache service `<name>-cache`, its entries in the state directory's
//! `cache/`; without it, `caches` throw "No Cache was configured". The server listens on
//! `localhost:8787`, as `wrangler dev` does, to `<name>-assets` if there are assets, else to the
//! worker; `--socket-addr http=<addr>` overrides the address.
//!
//! For `workerd deploy`, [`load_deployment`] translates the same Worker into a cluster deployment
//! (`cluster::compose`), which holds only services: the worker, named after the deployment, with
//! no socket, and its Durable Objects stored on the disk service [`CLUSTER_STORAGE`], which each
//! node's own config defines. A deployment cannot have the bindings, triggers and assets that need
//! `--experimental` yet.

use std::borrow::Cow;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::fs;
use std::path::Path;
use std::path::PathBuf;

use cluster::compose::workflow_namespace_key;
use serde::Deserialize;
use serde::Serialize;
use serde_json::Value;
use serde_json::json;
use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::service_designator;
use workerd_capnp::worker;
use workerd_server::run::RunOptions;

use crate::config::Config;
use crate::config::words_from_bytes;
use crate::dotenv::Vars;
use crate::process::Process;
use crate::wasm;

#[path = "build_output.rs"]
mod build_output;
#[path = "esbuild.rs"]
mod esbuild;
#[path = "wrangler.rs"]
mod wrangler;

const SOURCE_CONFIG: &str = "cloudflare.config.json";
const DEFAULT_ADDRESS: &str = "localhost:8787";

/// The disk service that holds Durable Objects in a cluster. A deployment's are stored on the
/// node's, since a deployment may define no disk. A node that serves a project and joins a
/// cluster with `--cluster-addr` defines it, so that the node can serve deployments with Durable
/// Objects too. Each class's objects are in a directory of their own on it, named by the class's
/// storage key, which names the worker.
pub const CLUSTER_STORAGE: &str = "do-storage";

/// The directory of [`CLUSTER_STORAGE`] in the state directory. It is apart from the bundled
/// services' directories, such as `cache/` and `d1/`, which a deployment's storage key could
/// otherwise name.
const CLUSTER_STORAGE_DIR: &str = "do";

/// A Worker from a project config or build output, modeled on `worker.config.json`.
struct Worker {
    /// Required by a build output; a wrangler config's Worker is `main` if served.
    name: Option<String>,
    compatibility_date: String,
    compatibility_flags: Vec<String>,
    /// The bindings, by name.
    env: BTreeMap<String, Binding>,
    /// How `--env-file` variables apply to `env`.
    env_files: EnvFiles,
    /// The Durable Object classes, each with the key its objects are stored under.
    classes: Vec<Class>,
    /// The Workflows that bindings name, by name.
    workflows: BTreeMap<String, Workflow>,
    crons: Vec<String>,
    consumers: Vec<Consumer>,
    assets: Option<Assets>,
    /// The modules, the main module first; none for a Worker of assets only.
    modules: Vec<Source>,
}

impl Worker {
    /// Whether a binding is of the build output's binding type `kind`.
    fn uses(&self, kind: &str) -> bool {
        self.env.values().any(|b| b.kind() == kind)
    }
}

/// Only Wrangler configs bind `--env-file` entries as variables. With `secrets`, they override
/// existing `vars`. Without it, they also bind new keys outside `WORKERD_*`.
#[derive(Clone, Copy, PartialEq, Eq)]
enum EnvFiles {
    None,
    VarsOnly,
    All,
}

enum Binding {
    Text(String),
    Json(Value),
    Secret,
    Kv {
        id: Option<String>,
    },
    R2 {
        bucket: Option<String>,
    },
    D1 {
        id: Option<String>,
    },
    DurableObject {
        class: String,
    },
    Queue {
        queue: String,
    },
    Workflow {
        name: String,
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
    WorkerLoader,
}

impl Binding {
    /// The binding's `type` in a build output.
    fn kind(&self) -> &'static str {
        match self {
            Self::Text(_) => "text",
            Self::Json(_) => "json",
            Self::Secret => "secret",
            Self::Kv { .. } => "kv",
            Self::R2 { .. } => "r2",
            Self::D1 { .. } => "d1",
            Self::DurableObject { .. } => "durable-object",
            Self::Queue { .. } => "queue",
            Self::Workflow { .. } => "workflow",
            Self::Assets => "assets",
            Self::RateLimit { .. } => "rate-limit",
            Self::SecretsStoreSecret { .. } => "secrets-store-secret",
            Self::WorkerLoader => "worker-loader",
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SimpleLimit {
    limit: u64,
    period: u64,
}

struct Class {
    name: String,
    key: String,
    sqlite: bool,
}

/// A Workflow: the class that runs it, and its settings.
#[derive(PartialEq)]
struct Workflow {
    class: String,
    steps: Option<u32>,
    retention: Option<Retention>,
}

/// How long a Workflow keeps its instances, as a build output's `defaultRetention` has it.
#[derive(Clone, PartialEq, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Retention {
    #[serde(rename(deserialize = "successRetention"))]
    success: Option<Value>,
    #[serde(rename(deserialize = "errorRetention"))]
    error: Option<Value>,
}

/// A queue consumer, as a build output's `queue` trigger has it.
#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
struct Consumer {
    #[serde(rename = "name")]
    queue: String,
    dead_letter_queue: Option<String>,
    max_batch_size: Option<u32>,
    max_batch_timeout: Option<u32>,
    max_concurrency: Option<u32>,
    max_retries: Option<u32>,
    retry_delay: Option<u32>,
}

/// The files in `dir`, served as a build output's `assets` settings say.
#[derive(Default, Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
struct Assets {
    #[serde(skip)]
    dir: PathBuf,
    html_handling: Option<HtmlHandling>,
    not_found_handling: Option<NotFoundHandling>,
    base_path: Option<String>,
    run_worker_first: Option<RunWorkerFirst>,
}

#[derive(Deserialize, Serialize)]
#[serde(rename_all = "kebab-case")]
enum HtmlHandling {
    AutoTrailingSlash,
    ForceTrailingSlash,
    DropTrailingSlash,
    None,
}

#[derive(Deserialize, Serialize)]
#[serde(rename_all = "kebab-case")]
enum NotFoundHandling {
    SinglePageApplication,
    #[serde(rename = "404-page")]
    Page404,
    None,
}

#[derive(Deserialize, Serialize)]
#[serde(untagged)]
enum RunWorkerFirst {
    All(bool),
    Rules(Vec<String>),
}

/// A Durable Object export: its lifecycle, as `exports` declares it.
struct DurableObject {
    state: State,
    storage: Option<Storage>,
    renamed_to: Option<String>,
}

#[derive(Deserialize, Default, PartialEq)]
#[serde(rename_all = "kebab-case")]
enum State {
    #[default]
    Created,
    Deleted,
    Renamed,
}

#[derive(Deserialize, PartialEq)]
#[serde(rename_all = "kebab-case")]
enum Storage {
    Sqlite,
    LegacyKv,
}

enum Kind {
    EsModule,
    CommonJs,
    Wasm,
    Text,
    Data,
    Json,
}

/// The config of the project in `dir`: its build output's entry Worker ([`output_config`]), else
/// `cloudflare.config.json`, else its wrangler config. Run `cf build` for `cloudflare.config.ts`.
pub fn project_config(dir: &Path) -> Result<PathBuf, String> {
    let json = dir.join(SOURCE_CONFIG);
    let has_json = json.is_file();
    let source = has_json.then_some(Ok(json)).or_else(|| wrangler::find(dir));
    let ts = dir.join("cloudflare.config.ts");
    let path = dir.display();
    match (output_config(dir), source) {
        (Some(Ok(output)), Some(Ok(source))) => {
            let source = source.display();
            note(&format!("{path}: using the build output, not {source}"));
            Ok(output)
        }
        (Some(Err(error)), Some(Ok(source))) if has_json => Err(format!(
            "{error} Pass {} explicitly to use the source.",
            source.display()
        )),
        (Some(Err(error)), Some(Ok(wrangler))) => {
            note(&format!("{error} Using {}.", wrangler.display()));
            Ok(wrangler)
        }
        (Some(output), _) => output,
        (None, Some(Ok(json))) if has_json => {
            if ts.is_file() {
                return Err(format!(
                    "{path}: Found both cloudflare.config.ts and {SOURCE_CONFIG}."
                ));
            }
            if let Some(Ok(wrangler)) = wrangler::find(dir) {
                let wrangler = wrangler.display();
                note(&format!("{path}: using {SOURCE_CONFIG}, not {wrangler}"));
            }
            Ok(json)
        }
        (None, Some(config)) => config,
        (None, None) if ts.is_file() => Err(format!(
            "{path}: There is no build output. Run `cf build` to write it from cloudflare.config.ts."
        )),
        (None, None) => Err(format!(
            "{path} does not contain .cloudflare/output, {SOURCE_CONFIG}, wrangler.json or wrangler.jsonc."
        )),
    }
}

/// Prints `message` once, since `serve` looks up its config twice: for its state directory, and
/// to load it.
fn note(message: &str) {
    static NOTE: std::sync::Once = std::sync::Once::new();
    NOTE.call_once(|| eprintln!("{message}"));
}

/// The `worker.config.json` of the entry Worker of the build output in project `dir`,
/// `.cloudflare/output/v1/workers/default/`, else why workerd cannot read the build output; `None`
/// if there is none.
fn output_config(dir: &Path) -> Option<Result<PathBuf, String>> {
    let output = dir.join(".cloudflare/output");
    let entries = match fs::read_dir(&output) {
        Ok(entries) => entries,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return None,
        Err(e) => return Some(Err(format!("{}: {e}", output.display()))),
    };
    let mut versions: Vec<u32> = entries
        .filter_map(|e| {
            e.ok()?
                .file_name()
                .to_str()?
                .strip_prefix('v')?
                .parse()
                .ok()
        })
        .collect();
    versions.sort_unstable();
    let file = output.join("v1/workers/default/worker.config.json");
    let error = match versions[..] {
        [] => return None,
        [1] if file.is_file() => return Some(Ok(file)),
        [1] => "There is no v1/workers/default/worker.config.json.".to_owned(),
        [0] => "This build output uses the older v0 format. Upgrade the tool that wrote it and \
                rebuild."
            .to_owned(),
        [v] => {
            format!("This build output uses format v{v}, but workerd reads v1. Upgrade workerd.")
        }
        _ => "There is a build output in more than one format. Delete it and rebuild.".to_owned(),
    };
    Some(Err(format!("{}: {error}", output.display())))
}

/// Project directories and JSON configs can use `--data-dir`.
pub fn is_project_config(path: &str) -> bool {
    Path::new(path).is_dir() || wrangler::is_config(path)
}

/// The config that `<config-file>` names for `serve`, `test`, `bench`, `compile` and `fuzzilli`:
/// a directory's [`project_config`] or an explicit JSON config. Other paths name Cap'n Proto configs.
pub fn named_config(path: &str) -> Result<Option<PathBuf>, String> {
    let given = Path::new(path);
    if given.is_dir() {
        return project_config(given).map(Some);
    }
    if given.ends_with("cloudflare.config.ts") {
        return Err(format!(
            "{path}: Run `cf build` and pass the project directory."
        ));
    }
    if given.ends_with("worker.config.json") {
        return Err(format!(
            "{path}: Name the project that holds .cloudflare/output, not its worker.config.json."
        ));
    }
    wrangler::named_config(path)
}

/// How `check_bindings` handles declared `secret` bindings missing from the environment.
enum SecretEnv<'a> {
    Require(&'a dyn Fn(&str) -> bool),
    Warn(&'a dyn Fn(&str) -> bool),
    Skip,
}

/// What a project's Worker is translated into.
enum Target<'a> {
    /// A config to serve with `options`: the worker named after the config's `name`, else `main`,
    /// a socket, and a disk service for Durable Objects (see [`served_storage`]). Its state is
    /// under `data_dir` (`--data-dir`), else under `.cloudflare/state/workerd/v1` in the project.
    /// Its Worker also gets `env` according to `Worker::env_files`; `secrets` controls whether
    /// declared `secret` bindings must be present in the environment.
    Serve {
        options: &'a RunOptions,
        data_dir: Option<&'a Path>,
        experimental: bool,
        env: &'a Vars,
        secrets: SecretEnv<'a>,
    },
    /// A cluster deployment, services only: the worker named `name`, else after the config's
    /// `name`, and its Durable Objects stored on the node's [`CLUSTER_STORAGE`].
    Deployment { name: Option<&'a str> },
}

/// The disk service that holds the Durable Objects of the worker `name`, with `classes`, in a
/// served config, and the directory of that service if the config defines it.
///
/// If `joining` a cluster with `--cluster-addr`, the config defines [`CLUSTER_STORAGE`] even
/// without Durable Objects of its own, for deployments' ones. Otherwise the config defines
/// `<name>-do-storage` if it has Durable Objects. The directory, created here, is
/// [`CLUSTER_STORAGE_DIR`] in `storage`, the state directory, or for `<name>-do-storage` the
/// state directory itself, whose classes' directories are named `<name>-<key>`.
fn served_storage(
    storage: &Path,
    name: &str,
    classes: &[Class],
    joining: bool,
) -> Result<(String, Option<PathBuf>), String> {
    let service = if joining {
        CLUSTER_STORAGE.to_owned()
    } else {
        // Named after the worker, so it cannot collide with it.
        format!("{name}-do-storage")
    };
    if name == service {
        return Err(format!(
            "name: \"{name}\" is the name of the disk service that holds the Durable Objects in a \
             cluster. Choose another name."
        ));
    }
    if !joining && classes.is_empty() {
        return Ok((service, None));
    }
    let dir = if joining {
        storage.join(CLUSTER_STORAGE_DIR)
    } else {
        storage.to_owned()
    };
    create_state_dir(&dir)?;
    Ok((service, Some(dir)))
}

/// The config `workerd serve` runs with `options` for the project config at `path`, its state
/// under `data_dir` if given, its Worker also bound to `env`.
pub fn load(
    path: &str,
    process: &Process,
    options: &RunOptions,
    data_dir: Option<&Path>,
    experimental: bool,
    env: &Vars,
) -> Result<Config, String> {
    let has_env = |name: &str| std::env::var_os(name).is_some();
    let target = Target::Serve {
        options,
        data_dir,
        experimental,
        env,
        secrets: SecretEnv::Require(&has_env),
    };
    translate(path, process, &target).map(|(_, config)| config)
}

/// Like [`load`], but warns and omits missing secrets for `test`, `bench`, and `repl`.
pub fn load_optional_secrets(
    path: &str,
    process: &Process,
    options: &RunOptions,
    data_dir: Option<&Path>,
    experimental: bool,
) -> Result<Config, String> {
    let has_env = |name: &str| std::env::var_os(name).is_some();
    let env = Vars::default();
    let target = Target::Serve {
        options,
        data_dir,
        experimental,
        env: &env,
        secrets: SecretEnv::Warn(&has_env),
    };
    translate(path, process, &target).map(|(_, config)| config)
}

/// The config `workerd compile` builds for the project config at `path`; skips the missing-secret
/// check since the compiled binary reads declared secrets from its runtime environment.
pub fn compile(path: &str, process: &Process) -> Result<Config, String> {
    let options = RunOptions::default();
    let env = Vars::default();
    let target = Target::Serve {
        options: &options,
        data_dir: None,
        experimental: true,
        env: &env,
        secrets: SecretEnv::Skip,
    };
    translate(path, process, &target).map(|(_, config)| config)
}

/// The name `serve` gives a Worker whose config names none.
const SERVED_NAME: &str = "main";

/// The state directory in a project, unless `--data-dir` names another. It is workerd's, beside the
/// `v3/` that cf and wrangler give Miniflare, so that workerd versions its state itself and writes
/// nothing that Miniflare does.
const STATE_DIR: &str = ".cloudflare/state/workerd/v1";

/// The state directory of the config `file`: `data_dir` (`--data-dir`) if given, else
/// [`STATE_DIR`] in its [`project_root`].
pub fn state_dir(file: &Path, data_dir: Option<&Path>) -> Result<PathBuf, String> {
    match data_dir {
        Some(dir) => std::path::absolute(dir).map_err(|e| format!("--data-dir: {e}")),
        None => Ok(project_root(file).join(STATE_DIR)),
    }
}

/// The project of the config `file`: its directory, or for a Worker of a build output, the project
/// that holds `.cloudflare/output/v1/workers/<worker>/`.
fn project_root(file: &Path) -> &Path {
    let dir = file.parent().unwrap_or(file);
    let workers = dir
        .parent()
        .filter(|w| w.ends_with(".cloudflare/output/v1/workers"));
    workers.and_then(|w| w.ancestors().nth(4)).unwrap_or(dir)
}

/// The deployment `workerd deploy` publishes for the project config at `path`, and its name:
/// `name`, else the config's `name`.
pub fn load_deployment(
    path: &str,
    name: Option<&str>,
    process: &Process,
) -> Result<(String, Config), String> {
    translate(path, process, &Target::Deployment { name })
}

#[expect(clippy::too_many_lines, reason = "a service per bundled Worker")]
fn translate(path: &str, process: &Process, target: &Target) -> Result<(String, Config), String> {
    let watch = |p: &Path| {
        process
            .watch_file(p.as_os_str().as_encoded_bytes())
            .map_err(|e| e.description().to_owned())
    };
    // Not `canonicalize`, whose `\\?\` paths on Windows kj cannot parse.
    let file = std::path::absolute(path).map_err(|e| e.to_string())?;
    watch(&file)?;
    let check = |w: &mut Worker| {
        check_experimental(w, target)?;
        check_bindings(w, target)
    };
    let mut w = if file.ends_with(SOURCE_CONFIG) {
        build_output::read_source(&file, &watch, &check)?
    } else if file.ends_with("worker.config.json") {
        build_output::read(&file, &watch, &check)?
    } else {
        wrangler::read(&file, &watch, &check)?
    };
    if let Target::Serve { env, .. } = target
        && !w.modules.is_empty()
        && w.env_files != EnvFiles::None
    {
        let store_vars: BTreeSet<String> = (w.env.values())
            .filter_map(|b| match b {
                Binding::SecretsStoreSecret { secret_name, .. } => {
                    Some(secret_variable(secret_name))
                }
                _ => None,
            })
            .collect();
        for (k, v) in &env.0 {
            let key = env_key(k);
            if key.starts_with("WORKERD_") || store_vars.contains(key.as_ref()) {
                continue;
            }
            match w.env.get_mut(k) {
                Some(b @ (Binding::Text(_) | Binding::Json(_))) => *b = Binding::Text(v.clone()),
                Some(_) if w.env_files == EnvFiles::All => {
                    return Err(format!("--env-file: \"{k}\" is bound more than once"));
                }
                None if w.env_files == EnvFiles::All => {
                    w.env.insert(k.clone(), Binding::Text(v.clone()));
                }
                _ => {}
            }
        }
    }
    if let Target::Serve { options, .. } = target
        && options.inspector.is_some()
    {
        for source in &mut w.modules {
            if let (Kind::Wasm, Some(file)) = (&source.kind, &source.file)
                && let Some(wasm) = wasm::with_absolute_source_map_url(&source.bytes, file)
            {
                source.bytes = wasm;
            }
        }
    }

    let name = match target {
        Target::Serve { .. } => w.name.clone().unwrap_or_else(|| SERVED_NAME.to_owned()),
        Target::Deployment { name } => name
            .map(str::to_owned)
            .or_else(|| w.name.clone())
            .ok_or("This deployment needs a name. Set \"name\" in the config or pass --name.")?,
    };
    if w.modules.is_empty() {
        assets_only(&w)?;
    }
    let workers = u32::from(!w.modules.is_empty());

    // Durable Objects and the bundled Workers keep their state here.
    let data_dir = match target {
        Target::Serve { data_dir, .. } => *data_dir,
        Target::Deployment { .. } => None,
    };
    let storage = state_dir(&file, data_dir)?;
    let joining =
        matches!(target, Target::Serve { options, .. } if options.cluster_address.is_some());
    if matches!(target, Target::Serve { data_dir: None, .. }) {
        check_old_state(project_root(&file))?;
    }
    let (storage_service, disk) = match target {
        Target::Serve { .. } => served_storage(&storage, &name, &w.classes, joining)?,
        Target::Deployment { .. } => (CLUSTER_STORAGE.to_owned(), None),
    };
    let mut message = capnp::message::Builder::new_default();
    let mut conf = message.init_root::<config::Builder>();
    let do_storage = u32::from(disk.is_some());
    let cache = u32::from(
        workers == 1
            && matches!(
                target,
                Target::Serve {
                    experimental: true,
                    ..
                }
            ),
    );
    let mut services = conf.reborrow().init_services(
        workers
            + do_storage
            + cache
            + (3 + u32::from(joining)) * u32::from(w.uses("kv"))
            + 3 * u32::from(w.uses("r2"))
            + u32::from(w.uses("secrets-store-secret"))
            + 2 * u32::from(!w.crons.is_empty())
            + 2 * u32::from(w.uses("queue") || !w.consumers.is_empty())
            + 2 * u32::from(!w.workflows.is_empty())
            + 2 * u32::from(w.uses("d1"))
            + u32::from(w.uses("rate-limit"))
            + u32::from(w.assets.is_some()),
    );
    let at = workers + do_storage;
    let at = bundled_services(&mut services, at, &name, &storage, &w, joining)?;
    if let Some(assets) = &w.assets {
        assets_services(&mut services, at, &name, assets, &w, &watch)?;
    }

    if workers == 1 {
        let mut service = services.reborrow().get(0);
        service.set_name(&name);
        let mut worker = service.init_worker();
        worker.set_compatibility_date(&w.compatibility_date);
        worker
            .set_compatibility_flags(&w.compatibility_flags[..])
            .map_err(|e| e.to_string())?;
        set_modules(worker.reborrow(), &w.modules)?;
        set_bindings(worker.reborrow(), &w, &name);
        if !w.workflows.is_empty() {
            set_workflows_engine(worker.reborrow(), &name, &w.workflows);
        }
        set_durable_objects(worker, &w.classes, &name, &storage_service);
    }
    if cache == 1 {
        cache_service(&mut services, &name, &storage)?;
    }
    if let Some(path) = disk {
        disk_service(services.get(workers), &storage_service, &path);
    }

    if matches!(target, Target::Serve { .. }) {
        let mut socket = conf.init_sockets(1).get(0);
        socket.set_name("http");
        socket.set_address(DEFAULT_ADDRESS);
        socket.reborrow().init_http();
        let target = match &w.assets {
            Some(_) => format!("{name}-assets"),
            None => name.clone(),
        };
        socket.init_service().set_name(target);
    }

    let config = Config::from_words(&words_from_bytes(
        &capnp::serialize::write_message_to_words(&message),
    ))
    .map_err(|e| e.to_string())?;
    Ok((name, config))
}

/// Refuses project `root` while it still has the state directory that workerd used before,
/// `.wrangler/state/workerd`, which it no longer reads, so that its state is not left behind
/// while new writes go to [`STATE_DIR`].
fn check_old_state(root: &Path) -> Result<(), String> {
    let (old, new) = (root.join(".wrangler/state/workerd"), root.join(STATE_DIR));
    if !old.is_dir() {
        return Ok(());
    }
    let (o, n) = (old.display(), new.display());
    let keep = format!("or pass --data-dir={o} to keep using it");
    Err(if new.exists() {
        format!(
            "{o}: workerd no longer reads this directory. A project's state is now in {n}, which \
             exists too. Move what you need from {o} there and delete it, {keep}."
        )
    } else {
        format!(
            "{o}: workerd no longer reads this directory. A project's state is now in {n}. Move \
             it there, delete it, {keep}:\n\n  mkdir -p '{}' && mv '{o}' '{n}'",
            new.parent().unwrap_or(root).display()
        )
    })
}

/// A Worker without modules serves its assets only, and has no Worker for its bindings, Durable
/// Objects and triggers.
fn assets_only(w: &Worker) -> Result<(), String> {
    let field = (w.env.keys().next().map(|name| format!("env.{name}")))
        .or_else(|| (!w.classes.is_empty()).then(|| "exports".to_owned()))
        .or_else(|| {
            (!w.crons.is_empty() || !w.consumers.is_empty()).then(|| "triggers".to_owned())
        });
    match (field, &w.assets) {
        (_, None) => Err("Missing entry-point to Worker script or to assets directory".to_owned()),
        (Some(field), _) => Err(format!(
            "{field} needs a Worker, but there is no main module"
        )),
        (None, _) => Ok(()),
    }
}

/// The Durable Object namespaces of `classes`, stored on the disk service `storage`.
fn set_durable_objects(
    mut worker: worker::Builder<'_>,
    classes: &[Class],
    name: &str,
    storage: &str,
) {
    if !classes.is_empty() {
        let mut ns = worker
            .reborrow()
            .init_durable_object_namespaces(classes.len() as u32);
        for (i, class) in (0u32..).zip(classes) {
            let mut n = ns.reborrow().get(i);
            n.set_class_name(&class.name);
            n.set_unique_key(format!("{name}-{}", class.key));
            n.set_enable_sql(class.sqlite);
        }
        worker.init_durable_object_storage().set_local_disk(storage);
    }
}

fn set_modules(worker: worker::Builder<'_>, sources: &[Source]) -> Result<(), String> {
    let mut ms = worker.init_modules(sources.len() as u32);
    for (i, source) in sources.iter().enumerate() {
        let Source {
            name, kind, bytes, ..
        } = source;
        let mut m = ms.reborrow().get(i as u32);
        m.set_name(name);
        let text = || std::str::from_utf8(bytes).map_err(|_| format!("{name}: not UTF-8"));
        match kind {
            Kind::EsModule => m.set_es_module(text()?),
            Kind::CommonJs => m.set_common_js_module(text()?),
            Kind::Text => m.set_text(text()?),
            Kind::Wasm => m.set_wasm(bytes),
            Kind::Data => m.set_data(bytes),
            Kind::Json => m.set_json(text()?),
        }
    }
    Ok(())
}

/// Bindings other than `text`, `json`, `secret`, `durable-object` and `worker-loader`, triggers
/// and assets need `--experimental`, and a deployment cannot have them yet.
fn check_experimental(w: &Worker, target: &Target) -> Result<(), String> {
    let bindings = (w.env.iter())
        .filter(|(_, b)| {
            !matches!(
                b.kind(),
                "text" | "json" | "secret" | "durable-object" | "worker-loader"
            )
        })
        .map(|(name, b)| (format!("env.{name}"), format!("{} bindings", b.kind())));
    let others = [
        (!w.crons.is_empty(), "triggers", "scheduled triggers"),
        (!w.consumers.is_empty(), "triggers", "queue triggers"),
        (w.assets.is_some(), "assets", "assets"),
    ];
    let others = (others.into_iter())
        .filter(|(used, ..)| *used)
        .map(|(_, field, what)| (field.to_owned(), what.to_owned()));
    let Some((field, what)) = bindings.chain(others).next() else {
        return Ok(());
    };
    match target {
        Target::Serve {
            experimental: true, ..
        } => Ok(()),
        Target::Serve { .. } => Err(format!(
            "{field}: {what} are an experimental feature which may change or go away in the \
             future. You must run workerd with `--experimental` to use them."
        )),
        Target::Deployment { .. } => Err(format!("{field}: A deployment cannot have {what} yet.")),
    }
}

/// Compare environment names with the uppercase workerd and Secrets Store names.
fn env_key(name: &str) -> Cow<'_, str> {
    if cfg!(windows) {
        Cow::Owned(name.to_ascii_uppercase())
    } else {
        Cow::Borrowed(name)
    }
}

/// The environment variable holding the secret `secret_name`: upper-cased, with characters other
/// than letters and digits as `_`.
fn secret_variable(secret_name: &str) -> String {
    (secret_name.chars())
        .map(|c| match c {
            'a'..='z' | 'A'..='Z' | '0'..='9' => c.to_ascii_uppercase(),
            _ => '_',
        })
        .collect()
}

/// A rate limit's period is 10 or 60 seconds, as on Cloudflare. Two Secrets Store secrets of
/// different names cannot read the same variable, and an unset one is a warning. Declared `secret`
/// bindings are forbidden in deployments. Warn mode omits missing secrets as Miniflare does.
/// `worker-loader` binding names cannot be empty.
fn check_bindings(w: &mut Worker, target: &Target) -> Result<(), String> {
    let mut names = BTreeMap::new();
    let mut missing = Vec::new();
    for (binding, b) in &w.env {
        match b {
            Binding::Secret => {
                if env_key(binding).starts_with("WORKERD_") {
                    return Err(format!(
                        "env.{binding}: WORKERD_* variables are reserved for workerd"
                    ));
                }
                match target {
                    Target::Deployment { .. } => {
                        return Err(format!(
                            "env.{binding}: A deployment cannot have secret bindings."
                        ));
                    }
                    Target::Serve {
                        secrets: SecretEnv::Require(has) | SecretEnv::Warn(has),
                        ..
                    } if !has(binding) => missing.push(binding.clone()),
                    Target::Serve { .. } => {}
                }
            }
            Binding::RateLimit { simple, .. } if ![10, 60].contains(&simple.period) => {
                return Err(format!("env.{binding}: simple.period must be 10 or 60"));
            }
            Binding::SecretsStoreSecret { secret_name, .. } => {
                let variable = secret_variable(secret_name);
                if variable.starts_with("WORKERD_") {
                    return Err(format!(
                        "env.{binding}: WORKERD_* variables are reserved for workerd"
                    ));
                }
                if std::env::var_os(&variable).is_none() {
                    let old = format!("WORKERD_SECRET_{variable}");
                    if std::env::var_os(&old).is_some() {
                        eprintln!(
                            "env.{binding}: {variable} is not set ({old} is set; the \
                             WORKERD_SECRET_ prefix was removed); \"{secret_name}\" is not found"
                        );
                    } else {
                        eprintln!(
                            "env.{binding}: {variable} is not set; \"{secret_name}\" is not found"
                        );
                    }
                }
                match names.insert(variable.clone(), secret_name) {
                    Some(other) if other != secret_name => {
                        return Err(format!(
                            "env.{binding}: \"{other}\" and \"{secret_name}\" would both read \
                             {variable}"
                        ));
                    }
                    _ => {}
                }
            }
            Binding::WorkerLoader if binding.is_empty() => {
                return Err("worker-loader binding name cannot be empty".to_owned());
            }
            _ => {}
        }
    }
    if !missing.is_empty() {
        let s = if missing.len() == 1 { "" } else { "s" };
        let list = missing.join(", ");
        match target {
            Target::Serve {
                secrets: SecretEnv::Warn(_),
                ..
            } => {
                eprintln!("warning: missing secret{s}: {list} (not set in the environment)");
                for name in missing {
                    w.env.remove(&name);
                }
            }
            _ => {
                return Err(format!(
                    "missing secret{s}: {list}. Set the missing variables in --env-file or \
                     export them in the shell and restart workerd."
                ));
            }
        }
    }
    Ok(())
}

/// The KV, R2, Secrets Store, cron, Queues, Workflows, D1 and rate-limiting services `w` asks
/// for, with their disks under `storage`, from `services[at]`, set up for a cluster if
/// `joining`, and the index after them. Each is named after the worker, `<name>-<kind>`, so it
/// cannot collide with it.
fn bundled_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    mut at: u32,
    name: &str,
    storage: &Path,
    w: &Worker,
    joining: bool,
) -> Result<u32, String> {
    if w.uses("kv") {
        let dir = storage.join("kv");
        kv_services(services, at, &format!("{name}-kv"), &dir, joining)?;
        at += 3 + u32::from(joining);
    }
    if w.uses("r2") {
        r2_services(services, at, &format!("{name}-r2"), storage)?;
        at += 3;
    }
    if w.uses("secrets-store-secret") {
        secrets_service(services.reborrow().get(at), name, w);
        at += 1;
    }
    if !w.crons.is_empty() {
        cron_services(services, at, name, &storage.join("cron"), &w.crons)?;
        at += 2;
    }
    if w.uses("queue") || !w.consumers.is_empty() {
        let dir = storage.join("queues");
        queues_services(services, at, name, &dir, &w.consumers, joining)?;
        at += 2;
    }
    if !w.workflows.is_empty() {
        let dir = storage.join("workflows");
        workflows_services(services, at, name, &dir, w)?;
        at += 2;
    }
    if w.uses("d1") {
        let dir = storage.join("d1");
        d1_services(services, at, &format!("{name}-d1"), &dir)?;
        at += 2;
    }
    if w.uses("rate-limit") {
        let service = services.reborrow().get(at);
        stateless_worker(service, &format!("{name}-ratelimit"), "ratelimit.js", 0);
        at += 1;
    }
    Ok(at)
}

/// The assets service `<target>-assets` at `services[at]`, which the socket serves: the files
/// of `assets.dir`, and `target` if `w` has modules. Its config holds the text of the
/// directory's `_headers`, `_redirects` and `.assetsignore`, which are watched.
fn assets_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    target: &str,
    assets: &Assets,
    w: &Worker,
    watch: Watch,
) -> Result<(), String> {
    let dir = &assets.dir;
    if !dir.is_dir() {
        return Err(format!("assets: {}: not a directory", dir.display()));
    }
    let text = |file| {
        let path = dir.join(file);
        watch(&path)?;
        match fs::read_to_string(&path) {
            Ok(text) => Ok(Some(text)),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
            Err(e) => Err(format!("{}: {e}", path.display())),
        }
    };
    let config = json!({
        "html_handling": assets.html_handling,
        "not_found_handling": assets.not_found_handling,
        "base_path": assets.base_path,
        "run_worker_first": assets.run_worker_first,
        "headers": text("_headers")?,
        "redirects": text("_redirects")?,
        "ignore": text(".assetsignore")?,
    });
    let mut service = services.reborrow().get(at);
    service.set_name(format!("{target}-assets"));
    let mut service = service.init_assets();
    service.set_path(dir.to_string_lossy());
    service.set_config(config.to_string());
    if w.modules.is_empty() {
        service.set_compatibility_date(&w.compatibility_date);
        service
            .set_compatibility_flags(&w.compatibility_flags[..])
            .map_err(|e| e.to_string())?;
    } else {
        service.init_user_worker().set_name(target);
    }
    Ok(())
}

/// The D1 Worker `name` at `services[at]`, then its disk `dir`.
fn d1_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    name: &str,
    dir: &Path,
) -> Result<(), String> {
    let disk = format!("{name}-storage");
    create_state_dir(dir)?;
    disk_service(services.reborrow().get(at + 1), &disk, dir);
    let service = services.reborrow().get(at);
    let class = Some(("DATABASE", "D1Database"));
    bundled_worker(service, name, "d1.js", &[], class, 1);
    Ok(())
}

/// Creates `dir`, a directory of the state directory.
fn create_state_dir(dir: &Path) -> Result<(), String> {
    fs::create_dir_all(dir).map_err(|e| {
        format!(
            "{}: {e}. Pass --data-dir <dir> to keep state elsewhere.",
            dir.display()
        )
    })
}

/// The KV Worker `name` at `services[at]`, then its disks under `dir`. If `joining` a cluster,
/// its large values are in the cluster's bucket, cached on the disk `<name>-blob-cache`.
fn kv_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    name: &str,
    dir: &Path,
    joining: bool,
) -> Result<(), String> {
    let what = if joining { "blob-cache" } else { "blobs" };
    let blobs = dir.join(what);
    for (i, what, path) in [(at + 1, "storage", dir), (at + 2, what, &blobs)] {
        let service = format!("{name}-{what}");
        create_state_dir(path)?;
        disk_service(services.reborrow().get(i), &service, path);
    }
    if joining {
        let mut service = services.reborrow().get(at + 3);
        service.set_name(format!("{name}-blobs"));
        service.init_bucket().set_path("kv");
    }
    let service = services.reborrow().get(at);
    let n = 2 + 2 * u32::from(joining);
    let class = Some(("SHARD", "KVNamespace"));
    let mut bindings = bundled_worker(service, name, "kv.js", &[], class, n);
    let mut blobs = bindings.reborrow().get(1);
    blobs.set_name("BLOBS");
    blobs.init_service().set_name(format!("{name}-blobs"));
    if joining {
        let mut cache = bindings.reborrow().get(2);
        cache.set_name("BLOB_CACHE");
        cache.init_service().set_name(format!("{name}-blob-cache"));
        clustered(bindings.get(3));
    }
    Ok(())
}

/// The binding `CLUSTERED`, which tells a bundled Worker that it runs in a cluster.
fn clustered(mut binding: worker::binding::Builder<'_>) {
    binding.set_name("CLUSTERED");
    binding.set_json("true");
}

/// The Worker `name` of the bundled module `/workerd/<module>`, without Durable Objects or a
/// disk, and `n` bindings, returned.
fn stateless_worker<'a>(
    mut service: service::Builder<'a>,
    name: &str,
    module: &str,
    n: u32,
) -> capnp::struct_list::Builder<'a, worker::binding::Owned> {
    service.set_name(name);
    let mut w = service.init_worker();
    let mut m = w.reborrow().init_modules(1).get(0);
    m.set_name(module);
    m.set_bundled(format!("/workerd/{module}"));
    w.set_compatibility_date("2026-01-01");
    w.init_bindings(n)
}

/// The Secrets Store Worker `<name>-secrets-store`, each secret's variable bound as
/// `env:<secret_name>`.
fn secrets_service(service: service::Builder<'_>, name: &str, w: &Worker) {
    let names: BTreeSet<_> = (w.env.values())
        .filter_map(|b| match b {
            Binding::SecretsStoreSecret { secret_name, .. } => Some(secret_name),
            _ => None,
        })
        .collect();
    let name = format!("{name}-secrets-store");
    let n = names.len() as u32;
    let mut bindings = stateless_worker(service, &name, "secrets-store.js", n);
    for (i, secret) in (0u32..).zip(names) {
        let mut b = bindings.reborrow().get(i);
        b.set_name(format!("env:{secret}"));
        b.set_from_environment(secret_variable(secret));
    }
}

/// The R2 Worker `name` at `services[at]`, then its disk, `storage`, and its `BLOBS`, a bucket
/// service storing the objects in `storage/r2/`, or in a cluster in the cluster's bucket.
fn r2_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    name: &str,
    storage: &Path,
) -> Result<(), String> {
    let disk = format!("{name}-storage");
    create_state_dir(storage)?;
    disk_service(services.reborrow().get(at + 1), &disk, storage);
    let mut service = services.reborrow().get(at + 2);
    service.set_name(format!("{name}-blobs"));
    let mut bucket = service.init_bucket();
    bucket.set_path("r2");
    bucket.set_local_disk(disk);
    let service = services.reborrow().get(at);
    let mut blobs = bundled_worker(service, name, "r2.js", &[], None, 1).get(0);
    blobs.set_name("BLOBS");
    blobs.init_service().set_name(format!("{name}-blobs"));
    Ok(())
}

/// A writable disk service `name` at `path`.
fn disk_service(mut service: service::Builder<'_>, name: &str, path: &Path) {
    service.set_name(name);
    let mut disk = service.init_disk();
    disk.set_path(path.to_string_lossy());
    disk.set_writable(true);
}

/// The cache service `<name>-cache`, last in `services`, its entries under `storage`, as the Cache
/// API backend of the Worker, `services[0]`.
fn cache_service(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    name: &str,
    storage: &Path,
) -> Result<(), String> {
    let dir = storage.join("cache");
    let cache = format!("{name}-cache");
    create_state_dir(&dir)?;
    let last = services.len() - 1;
    let mut service = services.reborrow().get(last);
    service.set_name(&cache);
    service.init_cache().set_path(dir.to_string_lossy());
    let Ok(service::Which::Worker(Ok(worker))) = services.reborrow().get(0).which() else {
        unreachable!("services[0] is the Worker");
    };
    worker.init_cache_api_outbound().set_name(&cache);
    Ok(())
}

/// The Worker `name` of the bundled module `/workerd/<module>`, with `flags`, its Durable Objects
/// on the disk `<name>-storage`, and `n` bindings, returned. With `class`, the SQLite-backed
/// Durable Object class `class` is the first binding, `binding`.
fn bundled_worker<'a>(
    mut service: service::Builder<'a>,
    name: &str,
    module: &str,
    flags: &[&str],
    class: Option<(&str, &str)>,
    n: u32,
) -> capnp::struct_list::Builder<'a, worker::binding::Owned> {
    service.set_name(name);
    let mut w = service.init_worker();
    let mut m = w.reborrow().init_modules(1).get(0);
    m.set_name(module);
    m.set_bundled(format!("/workerd/{module}"));
    w.set_compatibility_date("2026-01-01");
    let mut list = w.reborrow().init_compatibility_flags(flags.len() as u32);
    for (i, flag) in (0u32..).zip(flags) {
        list.set(i, flag);
    }
    if let Some((_, class)) = class {
        let mut ns = w.reborrow().init_durable_object_namespaces(1).get(0);
        ns.set_class_name(class);
        ns.set_unique_key(class);
        ns.set_enable_sql(true);
    }
    w.reborrow()
        .init_durable_object_storage()
        .set_local_disk(format!("{name}-storage"));
    let mut bindings = w.init_bindings(n);
    if let Some((binding, class)) = class {
        let mut b = bindings.reborrow().get(0);
        b.set_name(binding);
        b.init_durable_object_namespace().set_class_name(class);
    }
    bindings
}

/// The cron Worker `<target>-cron` at `services[at]`, running `crons` on the Worker `target`,
/// then its disk `dir`.
fn cron_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    target: &str,
    dir: &Path,
    crons: &[String],
) -> Result<(), String> {
    // The target's binding sits beside these two.
    if matches!(target, "SCHEDULE" | "CRONS") {
        return Err(format!(
            "A Worker named {target} cannot have triggers.crons."
        ));
    }
    let name = format!("{target}-cron");
    create_state_dir(dir)?;
    disk_service(
        services.reborrow().get(at + 1),
        &format!("{name}-storage"),
        dir,
    );
    let flags = ["service_binding_extra_handlers"];
    let service = services.reborrow().get(at);
    let class = Some(("SCHEDULE", "Schedule"));
    let mut bindings = bundled_worker(service, &name, "cron.js", &flags, class, 3);
    let mut list = bindings.reborrow().get(1);
    list.set_name("CRONS");
    list.set_json(json!({ target: crons }).to_string());
    let mut binding = bindings.get(2);
    binding.set_name(target);
    binding.init_service().set_name(target);
    Ok(())
}

/// The bindings of the worker `name`, those to bundled Workers to the ones [`bundled_services`]
/// names after it.
fn set_bindings(worker: worker::Builder<'_>, w: &Worker, name: &str) {
    // The service `<name>-<service>`, its entrypoint `entrypoint`, with `props`.
    let designate = |mut d: service_designator::Builder<'_>, service, entrypoint, props: Value| {
        d.set_name(format!("{name}-{service}"));
        if let Some(entrypoint) = entrypoint {
            d.set_entrypoint(entrypoint);
        }
        if !props.is_null() {
            d.init_props().set_json(props.to_string());
        }
    };
    let mut bs = worker.init_bindings(w.env.len() as u32);
    for (i, (binding, b)) in (0u32..).zip(&w.env) {
        let mut out = bs.reborrow().get(i);
        out.set_name(binding);
        match b {
            Binding::Text(text) => out.set_text(text),
            Binding::Json(value) => out.set_json(value.to_string()),
            Binding::Secret => out.set_from_environment(binding),
            Binding::DurableObject { class } => {
                out.init_durable_object_namespace().set_class_name(class);
            }
            Binding::Kv { id } => {
                let props = json!({ "namespace": id.as_ref().unwrap_or(binding) });
                designate(out.init_kv_namespace(), "kv", None, props);
            }
            Binding::R2 { bucket } => {
                let props = json!({ "bucket": bucket.as_ref().unwrap_or(binding) });
                designate(out.init_r2_bucket(), "r2", None, props);
            }
            Binding::Queue { queue } => {
                designate(out.init_queue(), "queues", None, json!({ "queue": queue }));
            }
            Binding::Workflow { name: workflow } => {
                let fetcher = wrapped(out, "cloudflare-internal:workflows-api");
                workflow_binding(fetcher, name, workflow);
            }
            Binding::D1 { id } => {
                let props = json!({ "database": id.as_ref().unwrap_or(binding) });
                designate(
                    wrapped(out, "cloudflare-internal:d1-api"),
                    "d1",
                    None,
                    props,
                );
            }
            Binding::SecretsStoreSecret {
                store_id,
                secret_name,
            } => {
                let props = json!({ "store_id": store_id, "secret_name": secret_name });
                let entrypoint = Some("SecretsStoreSecret");
                designate(out.init_service(), "secrets-store", entrypoint, props);
            }
            Binding::RateLimit { namespace, simple } => {
                let props = json!({
                    "namespace": namespace,
                    "limit": simple.limit,
                    "period": simple.period,
                });
                designate(out.init_service(), "ratelimit", Some("RateLimit"), props);
            }
            Binding::Assets => {
                designate(
                    out.init_service(),
                    "assets",
                    Some("AssetWorker"),
                    Value::Null,
                );
            }
            Binding::WorkerLoader => {
                out.init_worker_loader();
            }
        }
    }
}

/// The binding `b` as the API `module` over the service its `fetcher` names, returned.
fn wrapped<'a>(b: worker::binding::Builder<'a>, module: &str) -> service_designator::Builder<'a> {
    let mut wrapped = b.init_wrapped();
    wrapped.set_module_name(module);
    let mut fetcher = wrapped.init_inner_bindings(1).get(0);
    fetcher.set_name("fetcher");
    fetcher.init_service()
}

/// The Workflow API of the Workflow `workflow` of the worker `name`: the entrypoint
/// `WorkflowBinding` of `<name>-workflows`, the Workflow in its props.
fn workflow_binding(mut designator: service_designator::Builder<'_>, name: &str, workflow: &str) {
    designator.set_name(format!("{name}-workflows"));
    designator.set_entrypoint("WorkflowBinding");
    let props = json!({ "workflow": workflow });
    designator.init_props().set_json(props.to_string());
}

/// The worker `name`'s `workflowsEngine`: the class `Engine` of `<name>-workflows` runs each of
/// `workflows`.
fn set_workflows_engine(
    worker: worker::Builder<'_>,
    name: &str,
    workflows: &BTreeMap<String, Workflow>,
) {
    let mut engine = worker.init_workflows_engine();
    let mut class = engine.reborrow().init_actor_class();
    class.set_name(format!("{name}-workflows"));
    class.set_entrypoint("Engine");
    let mut list = engine.init_workflows(workflows.len() as u32);
    for (i, (workflow_name, w)) in (0u32..).zip(workflows) {
        let mut workflow = list.reborrow().get(i);
        workflow.set_class_name(&w.class);
        workflow.set_name(workflow_name);
        workflow_binding(workflow.init_binding_service(), name, workflow_name);
    }
}

const PRESERVE_NON_RETRYABLE: &str = "workflows_preserve_non_retryable_error_message";

/// The Workflows Worker `<target>-workflows` at `services[at]`, then its disk under `dir`, which
/// holds the instances: a namespace binding to each Workflow's instances, named after it.
fn workflows_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    target: &str,
    dir: &Path,
    w: &Worker,
) -> Result<(), String> {
    let name = format!("{target}-workflows");
    create_state_dir(dir)?;
    disk_service(
        services.reborrow().get(at + 1),
        &format!("{name}-storage"),
        dir,
    );
    let mut config = serde_json::Map::new();
    for (workflow, settings) in &w.workflows {
        let ok = |c: char| c.is_ascii_alphanumeric() || c == '_';
        let mut chars = workflow.chars();
        if workflow.len() > 64 || !chars.next().is_some_and(ok) || !chars.all(|c| ok(c) || c == '-')
        {
            return Err(format!(
                "Workflow \"{workflow}\": Workflow names must be 1-64 characters long, start \
                 with a letter, number, or underscore, and may only contain letters, numbers, \
                 underscores, or hyphens."
            ));
        }
        let mut entry = json!({});
        if let Some(steps) = settings.steps {
            entry["steps"] = steps.into();
        }
        if let Some(r) = &settings.retention {
            entry["retention"] = json!(r);
        }
        config.insert(workflow.clone(), entry);
    }
    let service = services.reborrow().get(at);
    let n = w.workflows.len() as u32;
    // The engine reports a step's NonRetryableError as the Worker's flags ask.
    let flag = |f: &str| w.compatibility_flags.iter().any(|g| g == f);
    let preserve = flag(PRESERVE_NON_RETRYABLE)
        || (w.compatibility_date.as_str() >= "2026-05-14"
            && !flag("workflows_replace_non_retryable_error_message"));
    let flags: &[&str] = if preserve {
        &[PRESERVE_NON_RETRYABLE]
    } else {
        &[]
    };
    let mut bindings = bundled_worker(service, &name, "workflows.js", flags, None, n + 1);
    for (i, workflow) in (0u32..).zip(w.workflows.keys()) {
        let mut b = bindings.reborrow().get(i);
        b.set_name(format!("workflow:{workflow}"));
        let mut ns = b.init_durable_object_namespace();
        ns.set_class_name(workflow_namespace_key(workflow));
        ns.set_service_name(target);
    }
    let mut b = bindings.get(n);
    b.set_name("WORKFLOWS");
    b.set_json(Value::Object(config).to_string());
    Ok(())
}

/// The Queues Worker `<target>-queues` at `services[at]`, then its disk under `dir`. Its
/// consumers deliver to `target`, bound as `worker`. If `joining` a cluster, each instance's
/// producers send to shards of their own (`CLUSTERED`).
fn queues_services(
    services: &mut capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    target: &str,
    dir: &Path,
    consumers: &[Consumer],
    joining: bool,
) -> Result<(), String> {
    let name = format!("{target}-queues");
    create_state_dir(dir)?;
    disk_service(
        services.reborrow().get(at + 1),
        &format!("{name}-storage"),
        dir,
    );
    let mut settings_ = serde_json::Map::new();
    for c in consumers {
        let mut settings = json!({ "consumer": "worker" });
        for (key, v) in [
            ("maxBatchSize", c.max_batch_size),
            ("maxBatchTimeout", c.max_batch_timeout),
            ("maxRetries", c.max_retries),
            ("retryDelay", c.retry_delay),
            ("maxConcurrency", c.max_concurrency),
        ] {
            if let Some(v) = v {
                settings[key] = v.into();
            }
        }
        if let Some(dlq) = &c.dead_letter_queue {
            settings["deadLetterQueue"] = dlq.as_str().into();
        }
        if settings_.insert(c.queue.clone(), settings).is_some() {
            return Err(format!(
                "triggers: queue \"{}\" has more than one consumer",
                c.queue
            ));
        }
    }
    let consumed = !settings_.is_empty();
    let flags = ["service_binding_extra_handlers"];
    let service = services.reborrow().get(at);
    let class = Some(("SHARD", "QueueShard"));
    let n = 2 + u32::from(consumed) + u32::from(joining);
    let mut bindings = bundled_worker(service, &name, "queues.js", &flags, class, n);
    let mut list = bindings.reborrow().get(1);
    list.set_name("CONSUMERS");
    list.set_json(Value::Object(settings_).to_string());
    if consumed {
        let mut binding = bindings.reborrow().get(2);
        binding.set_name("worker");
        binding.init_service().set_name(target);
    }
    if joining {
        clustered(bindings.get(n - 1));
    }
    Ok(())
}

/// A module.
struct Source {
    name: String,
    kind: Kind,
    bytes: Vec<u8>,
    /// The file it was read from, unless esbuild wrote it.
    file: Option<PathBuf>,
}
type Watch<'a> = &'a dyn Fn(&Path) -> Result<(), String>;
/// What a front end calls on its [`Worker`] before it reads the modules, so that a Worker that
/// workerd refuses is never bundled.
type Check<'a> = &'a dyn Fn(&mut Worker) -> Result<(), String>;

/// Every file under `dir`, outside `node_modules` and dot-directories, in a stable order.
fn files(dir: &Path) -> Vec<PathBuf> {
    let mut entries: Vec<_> = fs::read_dir(dir)
        .into_iter()
        .flatten()
        .filter_map(Result::ok)
        .filter(|e| {
            let name = e.file_name();
            let name = name.to_string_lossy();
            !name.starts_with('.') && name != "node_modules"
        })
        // `file_type` does not follow symlinks, so a symlink cycle cannot recurse.
        .map(|e| (e.path(), e.file_type().is_ok_and(|t| t.is_dir())))
        .collect();
    entries.sort();
    entries
        .into_iter()
        .flat_map(|(p, dir)| if dir { files(&p) } else { vec![p] })
        .collect()
}

/// The Durable Object classes of the live `exports`. A class keeps its key across renames:
/// `exports` holds no history, so a class is keyed by its name, or by its old name while its
/// `renamed` entry remains, and a `deleted` entry leaves the class's objects on disk.
fn exported_classes(exports: &BTreeMap<String, DurableObject>) -> Result<Vec<Class>, String> {
    let renamed_to = |c: &str| -> Vec<&String> {
        (exports.iter())
            .filter(|(_, e)| e.renamed_to.as_deref() == Some(c))
            .map(|(from, _)| from)
            .collect()
    };
    let live = |c: &str| exports.get(c).is_some_and(|e| e.state == State::Created);
    let mut classes = Vec::new();
    for (c, e) in exports {
        match (&e.state, &e.storage, &e.renamed_to) {
            (State::Created, Some(storage), None) => {
                // A renamed class keeps the old class's key, and so its objects.
                let key = renamed_to(c).first().map_or(c, |from| *from);
                classes.push(Class {
                    name: c.clone(),
                    key: key.clone(),
                    sqlite: *storage == Storage::Sqlite,
                });
            }
            (State::Deleted, None, None) => {}
            (State::Renamed, None, Some(to)) if renamed_to(to).len() > 1 => {
                return Err(format!("exports: more than one class is renamed to {to}"));
            }
            (State::Renamed, None, Some(to)) if live(to) => {}
            (State::Renamed, None, Some(to)) => {
                return Err(format!(
                    "exports: {c} is renamed to {to}, which is not live"
                ));
            }
            _ => return Err(format!("exports: {c} has the wrong fields for its state")),
        }
    }
    Ok(classes)
}

#[cfg(test)]
#[path = "project-test.rs"]
mod tests;
