// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A `wrangler.json` / `wrangler.jsonc` config, converted into the [`Worker`] a build output
//! describes. Nothing else in workerd reads wrangler's format: this module, its tests and its
//! calls in `project.rs` are wrangler config support.
//!
//! As wrangler does, `main` is bundled with esbuild (`WORKERD_ESBUILD`, else the project's
//! `node_modules/.bin/esbuild`, else `esbuild` on `PATH`), with the same platform, conditions and
//! externals; every input esbuild read outside `node_modules` is watched. The project's `.wasm`
//! files stay external, as `import source` needs, each a module named by its path from the
//! project root; esbuild copies the others. esbuild before 0.25, which has no `import source`,
//! copies them all. Under `no_bundle: true`, `main` must be an ES module and the modules it imports
//! are found by scanning its directory with wrangler's default module rules. A module keeps the
//! file it was read from (for a module esbuild copied, the input the metafile names), so that
//! `--inspector-addr` can make a `.wasm` module's source map URL absolute. Supported fields:
//! `name`, `main`, `compatibility_date`, `compatibility_flags`, `vars`, `secrets`,
//! `durable_objects`, `exports`, `migrations`, `kv_namespaces`, `r2_buckets`, `triggers` (`crons`),
//! `queues`, `workflows`, `d1_databases`, `secrets_store_secrets`, `ratelimits`, `assets`,
//! `no_bundle` and `$schema`. Fields that apply
//! only to deploys to Cloudflare ([`deploy_only`]) are ignored with a warning. Any other field is
//! an error rather than silently ignored. `preview_id`, `preview_bucket_name`, `jurisdiction` and
//! `remote` are ignored; a D1 database is named by its `preview_database_id`, else its
//! `database_id`, as `wrangler dev` names local databases. A Workflow's `concurrency` is ignored;
//! its `schedules`, and a `script_name` other than this Worker's, are errors.

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;
use std::path::PathBuf;

use serde::Deserialize;
use serde::de::IgnoredAny;
use serde_json::Value;

use super::Binding;
use super::Check;
use super::Class;
use super::DurableObject;
use super::EnvFiles;
use super::HtmlHandling;
use super::Kind;
use super::NotFoundHandling;
use super::Retention;
use super::RunWorkerFirst;
use super::SERVED_NAME;
use super::SimpleLimit;
use super::Source;
use super::State;
use super::Storage;
use super::Watch;
use super::Worker;
use super::exported_classes;
use super::files;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Wrangler {
    #[serde(rename = "$schema")]
    _schema: Option<String>,
    name: Option<String>,
    main: Option<String>,
    compatibility_date: String,
    #[serde(default)]
    compatibility_flags: Vec<String>,
    #[serde(default)]
    vars: BTreeMap<String, Value>,
    secrets: Option<Secrets>,
    durable_objects: Option<DurableObjects>,
    #[serde(default)]
    exports: BTreeMap<String, Export>,
    #[serde(default)]
    migrations: Vec<Migration>,
    #[serde(default)]
    kv_namespaces: Vec<KvNamespace>,
    #[serde(default)]
    r2_buckets: Vec<R2Bucket>,
    #[serde(default)]
    triggers: Triggers,
    #[serde(default)]
    queues: Queues,
    #[serde(default)]
    workflows: Vec<Workflow>,
    #[serde(default)]
    d1_databases: Vec<D1Database>,
    #[serde(default)]
    secrets_store_secrets: Vec<SecretsStoreSecret>,
    #[serde(default)]
    ratelimits: Vec<Ratelimit>,
    #[serde(default)]
    no_bundle: bool,
    assets: Option<Assets>,
    observability: Option<IgnoredAny>,
    account_id: Option<IgnoredAny>,
    workers_dev: Option<IgnoredAny>,
    preview_urls: Option<IgnoredAny>,
    routes: Option<IgnoredAny>,
    route: Option<IgnoredAny>,
    upload_source_maps: Option<IgnoredAny>,
    logpush: Option<IgnoredAny>,
}

/// The fields of `wrangler` that apply only to deploys to Cloudflare, which workerd ignores.
fn deploy_only(wrangler: &Wrangler) -> Vec<&'static str> {
    [
        ("observability", &wrangler.observability),
        ("account_id", &wrangler.account_id),
        ("workers_dev", &wrangler.workers_dev),
        ("preview_urls", &wrangler.preview_urls),
        ("routes", &wrangler.routes),
        ("route", &wrangler.route),
        ("upload_source_maps", &wrangler.upload_source_maps),
        ("logpush", &wrangler.logpush),
    ]
    .into_iter()
    .filter_map(|(field, value)| value.is_some().then_some(field))
    .collect()
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Secrets {
    #[serde(default)]
    required: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SecretsStoreSecret {
    binding: String,
    store_id: String,
    secret_name: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Ratelimit {
    name: String,
    namespace_id: String,
    simple: SimpleLimit,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Assets {
    directory: String,
    binding: Option<String>,
    html_handling: Option<HtmlHandling>,
    not_found_handling: Option<NotFoundHandling>,
    base_path: Option<String>,
    run_worker_first: Option<RunWorkerFirst>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct D1Database {
    binding: String,
    database_id: Option<String>,
    preview_database_id: Option<String>,
    #[serde(rename = "database_name")]
    _database_name: Option<String>,
    #[serde(rename = "migrations_table")]
    _migrations_table: Option<String>,
    #[serde(rename = "migrations_dir")]
    _migrations_dir: Option<String>,
    #[serde(rename = "migrations_pattern")]
    _migrations_pattern: Option<String>,
    #[serde(rename = "database_internal_env")]
    _database_internal_env: Option<String>,
    #[serde(rename = "remote")]
    _remote: Option<bool>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Workflow {
    binding: String,
    name: String,
    class_name: String,
    script_name: Option<String>,
    limits: Option<WorkflowLimits>,
    #[serde(rename = "concurrency")]
    _concurrency: Option<Value>,
    schedules: Option<Value>,
    default_retention: Option<WorkflowRetention>,
    #[serde(rename = "jurisdiction")]
    _jurisdiction: Option<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct WorkflowLimits {
    steps: Option<u32>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct WorkflowRetention {
    success_retention: Option<Value>,
    error_retention: Option<Value>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
struct Queues {
    #[serde(default)]
    producers: Vec<Producer>,
    #[serde(default)]
    consumers: Vec<Consumer>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Producer {
    binding: String,
    queue: String,
    #[serde(rename = "remote")]
    _remote: Option<bool>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Consumer {
    queue: String,
    max_batch_size: Option<u32>,
    max_batch_timeout: Option<u32>,
    max_retries: Option<u32>,
    dead_letter_queue: Option<String>,
    retry_delay: Option<u32>,
    max_concurrency: Option<u32>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
struct Triggers {
    #[serde(default)]
    crons: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct KvNamespace {
    binding: String,
    id: Option<String>,
    #[serde(rename = "preview_id")]
    _preview_id: Option<String>,
    #[serde(rename = "remote")]
    _remote: Option<bool>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct R2Bucket {
    binding: String,
    bucket_name: Option<String>,
    #[serde(rename = "preview_bucket_name")]
    _preview_bucket_name: Option<String>,
    #[serde(rename = "jurisdiction")]
    _jurisdiction: Option<String>,
    #[serde(rename = "remote")]
    _remote: Option<bool>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct DurableObjects {
    bindings: Vec<DurableObjectBinding>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct DurableObjectBinding {
    name: String,
    class_name: String,
}

/// An `exports` entry: a Durable Object class and its lifecycle state.
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Export {
    #[serde(rename = "type")]
    _type: ExportType,
    #[serde(default)]
    state: State,
    storage: Option<Storage>,
    renamed_to: Option<String>,
}

#[derive(Deserialize)]
#[serde(rename_all = "kebab-case")]
enum ExportType {
    DurableObject,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Migration {
    #[serde(rename = "tag")]
    _tag: Option<String>,
    #[serde(default)]
    new_classes: Vec<String>,
    #[serde(default)]
    new_sqlite_classes: Vec<String>,
    #[serde(default)]
    renamed_classes: Vec<Rename>,
    #[serde(default)]
    deleted_classes: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Rename {
    from: String,
    to: String,
}

/// wrangler's default module rules, by extension.
fn kind_of(path: &Path) -> Option<Kind> {
    match path.extension()?.to_str()? {
        "js" | "mjs" => Some(Kind::EsModule),
        "cjs" => Some(Kind::CommonJs),
        "wasm" => Some(Kind::Wasm),
        "txt" | "html" | "sql" => Some(Kind::Text),
        "bin" => Some(Kind::Data),
        _ => None,
    }
}

pub(super) fn is_config(path: &str) -> bool {
    let ext = Path::new(path).extension().unwrap_or_default();
    ext.eq_ignore_ascii_case("json") || ext.eq_ignore_ascii_case("jsonc")
}

/// The wrangler config in `dir`, in the order wrangler looks: `wrangler.json`, then
/// `wrangler.jsonc`; else an error for a `wrangler.toml`, which is not supported.
pub(super) fn find(dir: &Path) -> Option<Result<PathBuf, String>> {
    let found = (["wrangler.json", "wrangler.jsonc"].iter())
        .map(|name| dir.join(name))
        .find(|path| path.is_file());
    match found {
        Some(path) => Some(Ok(path)),
        None if dir.join("wrangler.toml").exists() => Some(Err(format!(
            "{}: wrangler.toml is not supported. Convert it to wrangler.jsonc.",
            dir.display()
        ))),
        None => None,
    }
}

/// The wrangler config `path` names, a `.json` or `.jsonc` file; `None` for any other path. A
/// `.toml` file is an error.
pub(super) fn named_config(path: &str) -> Result<Option<PathBuf>, String> {
    let given = Path::new(path);
    if given
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("toml"))
    {
        return Err(format!(
            "{path}: wrangler.toml is not supported. Convert it to wrangler.jsonc."
        ));
    }
    if !is_config(path) {
        return Ok(None);
    }
    if !given.is_file() {
        return Err(missing_config(path));
    }
    Ok(Some(given.to_owned()))
}

/// The error for a wrangler config at `path` that does not exist, naming a wrangler config next to
/// it under another of the names wrangler looks for, if there is one.
fn missing_config(path: &str) -> String {
    let given = Path::new(path);
    let dir = given.parent().unwrap_or_else(|| Path::new(""));
    let other = ["wrangler.json", "wrangler.jsonc", "wrangler.toml"]
        .into_iter()
        .map(|name| dir.join(name))
        .find(|candidate| candidate.as_path() != given && candidate.is_file());
    match other {
        Some(other) if other.extension().is_some_and(|ext| ext == "toml") => format!(
            "{path}: No such file. There is a {}, but wrangler.toml is not supported. Convert it \
             to wrangler.jsonc.",
            other.display()
        ),
        Some(other) => format!("{path}: No such file. Did you mean {}?", other.display()),
        None => format!("{path}: No such file."),
    }
}

/// The Worker of the wrangler config `file`, its modules bundled with esbuild, or scanned under
/// `no_bundle`, once `check` accepts the rest.
#[expect(clippy::too_many_lines, reason = "one wrangler field after another")]
pub(super) fn read(file: &Path, watch: Watch, check: Check) -> Result<Worker, String> {
    let source = strip_jsonc(&fs::read_to_string(file).map_err(|e| e.to_string())?);
    let w: Wrangler = serde_json::from_str(&source).map_err(|e| e.to_string())?;
    for field in deploy_only(&w) {
        eprintln!(
            "{}: ignoring \"{field}\", which applies only to deploys to Cloudflare",
            file.display()
        );
    }
    let root = file.parent().unwrap_or(file);
    let bound = w.durable_objects.map_or_default(|d| d.bindings);
    let classes = classes(w.exports, &w.migrations, &bound)?;

    let env_files = if w.secrets.is_some() {
        EnvFiles::VarsOnly
    } else {
        EnvFiles::All
    };
    let vars = (w.vars.into_iter()).map(|(name, value)| match value {
        Value::String(text) => (name, Binding::Text(text)),
        value => (name, Binding::Json(value)),
    });
    let bindings = vars
        .chain(
            w.secrets
                .into_iter()
                .flat_map(|s| s.required)
                .map(|name| (name, Binding::Secret)),
        )
        .chain(bound.into_iter().map(|d| {
            let class = d.class_name;
            (d.name, Binding::DurableObject { class })
        }))
        .chain((w.kv_namespaces.into_iter()).map(|k| (k.binding, Binding::Kv { id: k.id })))
        .chain((w.r2_buckets.into_iter()).map(|r| {
            let bucket = r.bucket_name;
            (r.binding, Binding::R2 { bucket })
        }))
        .chain((w.d1_databases.into_iter()).map(|d| {
            let id = d.preview_database_id.or(d.database_id);
            (d.binding, Binding::D1 { id })
        }))
        .chain((w.queues.producers.into_iter()).map(|p| {
            let queue = p.queue;
            (p.binding, Binding::Queue { queue })
        }))
        .chain((w.secrets_store_secrets.into_iter()).map(|s| {
            let (store_id, secret_name) = (s.store_id, s.secret_name);
            (
                s.binding,
                Binding::SecretsStoreSecret {
                    store_id,
                    secret_name,
                },
            )
        }))
        .chain((w.ratelimits.into_iter()).map(|r| {
            let (namespace, simple) = (r.namespace_id, r.simple);
            (r.name, Binding::RateLimit { namespace, simple })
        }))
        .chain((w.workflows.iter()).map(|f| {
            let name = f.name.clone();
            (f.binding.clone(), Binding::Workflow { name })
        }))
        .chain((w.assets.as_ref().and_then(|a| a.binding.clone())).map(|b| (b, Binding::Assets)));
    let mut env = BTreeMap::new();
    for (name, binding) in bindings {
        if env.insert(name.clone(), binding).is_some() {
            return Err(format!("\"{name}\" is bound more than once"));
        }
    }

    let mut workflows = BTreeMap::new();
    for f in w.workflows {
        let unsupported = |field| {
            Err(format!(
                "workflows: \"{}\": {field} is not supported",
                f.name
            ))
        };
        if f.script_name
            .is_some_and(|s| s != w.name.as_deref().unwrap_or(SERVED_NAME))
        {
            return unsupported("script_name");
        }
        if f.schedules.is_some() {
            return unsupported("schedules");
        }
        let retention = (f.default_retention).map(|r| Retention {
            success: r.success_retention,
            error: r.error_retention,
        });
        let steps = f.limits.and_then(|l| l.steps);
        let workflow = super::Workflow {
            class: f.class_name,
            steps,
            retention,
        };
        if workflows.get(&f.name).is_some_and(|w| *w != workflow) {
            return Err(format!(
                "workflows: \"{}\" has two different settings",
                f.name
            ));
        }
        workflows.insert(f.name, workflow);
    }
    let consumers = (w.queues.consumers.into_iter())
        .map(|c| super::Consumer {
            queue: c.queue,
            dead_letter_queue: c.dead_letter_queue,
            max_batch_size: c.max_batch_size,
            max_batch_timeout: c.max_batch_timeout,
            max_concurrency: c.max_concurrency,
            max_retries: c.max_retries,
            retry_delay: c.retry_delay,
        })
        .collect();
    let assets = w.assets.map(|a| super::Assets {
        dir: root.join(a.directory),
        html_handling: a.html_handling,
        not_found_handling: a.not_found_handling,
        base_path: a.base_path,
        run_worker_first: a.run_worker_first,
    });
    let mut worker = Worker {
        name: w.name,
        compatibility_date: w.compatibility_date,
        compatibility_flags: w.compatibility_flags,
        env,
        env_files,
        classes,
        workflows,
        crons: w.triggers.crons,
        consumers,
        assets,
        modules: vec![],
    };
    check(&mut worker)?;
    worker.modules = match &w.main {
        None => vec![],
        Some(main) if w.no_bundle => unbundled(root, main, watch)?,
        Some(main) => bundle(&esbuild(root), root, main, watch)?,
    };
    Ok(worker)
}

/// The Durable Object classes, from the live `exports` entries ([`exported_classes`]) or
/// `migrations` applied in order, plus any `bound` class neither mentions (not SQLite-backed, as
/// in wrangler). A key is never reused: a class created under a name an earlier class was keyed
/// by (since deleted or renamed) gets `<name>~<n>` and starts empty, as in production.
fn classes(
    exports: BTreeMap<String, Export>,
    migrations: &[Migration],
    bound: &[DurableObjectBinding],
) -> Result<Vec<Class>, String> {
    if !exports.is_empty() && !migrations.is_empty() {
        return Err("exports and migrations cannot both declare Durable Objects".to_owned());
    }
    let exports = (exports.into_iter())
        .map(|(c, e)| {
            let (state, storage, renamed_to) = (e.state, e.storage, e.renamed_to);
            (
                c,
                DurableObject {
                    state,
                    storage,
                    renamed_to,
                },
            )
        })
        .collect();
    let mut classes = exported_classes(&exports)?;
    let mut used: Vec<String> = classes.iter().map(|c| c.key.clone()).collect();
    let mut key = |c: &str| {
        let k = std::iter::once(c.to_owned())
            .chain((1..=used.len()).map(|n| format!("{c}~{n}")))
            .find(|k| !used.contains(k))
            .unwrap_or_default();
        used.push(k.clone());
        k
    };
    for m in migrations {
        // In wrangler's order: deletes, then renames, then new classes.
        let find = |classes: &[Class], c: &str, what: &str| {
            let i = classes.iter().position(|class| class.name == c);
            i.ok_or_else(|| format!("migrations: {what} class {c} does not exist"))
        };
        for c in &m.deleted_classes {
            classes.remove(find(&classes, c, "deleted")?);
        }
        for r in &m.renamed_classes {
            let i = find(&classes, &r.from, "renamed")?;
            if find(&classes, &r.to, "").is_ok() {
                return Err(format!(
                    "migrations: renamed-to class {} already exists",
                    r.to
                ));
            }
            classes[i].name.clone_from(&r.to);
        }
        let new = m.new_classes.iter().map(|c| (c, false));
        for (c, sqlite) in new.chain(m.new_sqlite_classes.iter().map(|c| (c, true))) {
            if find(&classes, c, "new").is_ok() {
                return Err(format!("migrations: new class {c} already exists"));
            }
            let key = key(c);
            classes.push(Class {
                name: c.clone(),
                key,
                sqlite,
            });
        }
    }
    for b in bound {
        if !classes.iter().any(|c| c.name == b.class_name) {
            let key = key(&b.class_name);
            classes.push(Class {
                name: b.class_name.clone(),
                key,
                sqlite: false,
            });
        }
    }
    Ok(classes)
}

/// `main` and the modules beside it, as files (`no_bundle`).
fn unbundled(root: &Path, main: &str, watch: Watch) -> Result<Vec<Source>, String> {
    let main_path = root.join(main);
    if !matches!(kind_of(&main_path), Some(Kind::EsModule)) {
        return Err(format!(
            "main: {main}: must be a .js or .mjs ES module under \"no_bundle\""
        ));
    }
    let base = main_path.parent().unwrap_or(root);
    let others = files(base).into_iter().filter(|p| *p != main_path);
    std::iter::once(main_path.clone())
        .chain(others)
        .filter_map(|m| Some((kind_of(&m)?, m)))
        .map(|(kind, m)| {
            watch(&m)?;
            let name = m.strip_prefix(base).unwrap_or(&m).to_string_lossy();
            let bytes = fs::read(&m).map_err(|e| format!("{}: {e}", m.display()))?;
            Ok(Source {
                name: name.replace('\\', "/"),
                kind,
                bytes,
                file: Some(m),
            })
        })
        .collect()
}

/// The esbuild to run: `WORKERD_ESBUILD`, else the nearest `node_modules/.bin/esbuild` at or
/// above the project, else `esbuild` on `PATH`.
fn esbuild(root: &Path) -> PathBuf {
    if let Some(path) = std::env::var_os("WORKERD_ESBUILD") {
        return path.into();
    }
    root.ancestors()
        .map(|dir| dir.join("node_modules/.bin/esbuild"))
        .find(|path| path.is_file())
        .unwrap_or_else(|| "esbuild".into())
}

/// Node's builtin modules, which workerd provides under `nodejs_compat`. esbuild leaves them,
/// their subpaths and their `node:` spellings external, as wrangler does.
#[rustfmt::skip]
const NODE_BUILTINS: &[&str] = &[
    "assert", "async_hooks", "buffer", "child_process", "cluster", "console", "constants",
    "crypto", "dgram", "diagnostics_channel", "dns", "domain", "events", "fs", "http", "http2",
    "https", "inspector", "module", "net", "os", "path", "perf_hooks", "process", "punycode",
    "querystring", "readline", "repl", "stream", "string_decoder", "sys", "timers", "tls",
    "trace_events", "tty", "url", "util", "v8", "vm", "wasi", "worker_threads", "zlib",
];

/// esbuild leaves a CJS dependency's `require()` of an external builtin behind its
/// `__require` helper, which throws in a module Worker. wrangler rewrites those calls with a
/// plugin the esbuild CLI cannot run, so the bundle gets a `require` that resolves builtins.
const REQUIRE_BRIDGE: &str = r#"var require = (id) => {
  const builtin = process.getBuiltinModule(String(id));
  if (builtin === undefined) {
    const error = new Error(`Cannot find module '${id}'`);
    error.code = "MODULE_NOT_FOUND";
    throw error;
  }
  return builtin;
};"#;

/// Bundles `main` with esbuild into an ES module plus the `.wasm` files it imports, watching every
/// input esbuild read outside `node_modules`.
fn bundle(esbuild: &Path, root: &Path, main: &str, watch: Watch) -> Result<Vec<Source>, String> {
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;

    static COUNTER: AtomicUsize = AtomicUsize::new(0);
    let out = root.join(format!(
        ".wrangler/tmp/bundle-{}-{}",
        std::process::id(),
        COUNTER.fetch_add(1, Ordering::Relaxed)
    ));
    let _ = fs::remove_dir_all(&out);
    fs::create_dir_all(&out).map_err(|e| {
        format!(
            "{}: {e}. esbuild bundles `main` there. Set \"no_bundle\": true in the wrangler config \
             to serve the modules as they are.",
            out.display()
        )
    })?;
    let result = run_esbuild(esbuild, root, main, &out, watch);
    let _ = fs::remove_dir_all(&out);
    result
}

fn run_esbuild(
    esbuild: &Path,
    root: &Path,
    main: &str,
    out: &Path,
    watch: Watch,
) -> Result<Vec<Source>, String> {
    // Watched up front: if `main` is missing, creating it reloads.
    watch(&root.join(main))?;
    let metafile = out.join("meta.json");
    let command = || esbuild_command(esbuild, root, main, out, &metafile);
    let mut output = esbuild_output(esbuild, command().args(import_source_args(root)?))?;
    // esbuild before 0.25 has no `import source` and rejects the feature's name. Without the
    // feature it bundles as it does for a Worker without `import source`.
    let old_esbuild = !output.status.success()
        && String::from_utf8_lossy(&output.stderr)
            .contains(r#""import-source" is not a valid feature name"#);
    if old_esbuild {
        output = esbuild_output(esbuild, &mut command())?;
    }
    if !output.status.success() {
        // No metafile names the inputs, so watch the project's sources: fixing the error reloads.
        const SOURCES: &[&str] = &["js", "mjs", "cjs", "jsx", "ts", "mts", "cts", "tsx", "json"];
        for p in files(root) {
            if p.extension()
                .and_then(|e| e.to_str())
                .is_some_and(|e| SOURCES.contains(&e))
            {
                watch(&p)?;
            }
        }
        let old = if old_esbuild {
            "\nThis esbuild is older than 0.25, which bundling `import source` needs: install a \
             newer one (`npm i -D esbuild@latest`), set WORKERD_ESBUILD to its path, or set \
             \"no_bundle\": true."
        } else {
            ""
        };
        return Err(format!(
            "esbuild failed:\n{}{old}",
            String::from_utf8_lossy(&output.stderr).trim()
        ));
    }
    eprint!("{}", String::from_utf8_lossy(&output.stderr));

    let meta: Value = serde_json::from_slice(&fs::read(&metafile).map_err(|e| e.to_string())?)
        .map_err(|e| e.to_string())?;
    for input in meta["inputs"]
        .as_object()
        .into_iter()
        .flat_map(|m| m.keys())
    {
        let path = root.join(input);
        if !input.contains("node_modules/") && path.is_file() {
            watch(&path)?;
        }
    }

    let read = |p: &Path| fs::read(p).map_err(|e| format!("{}: {e}", p.display()));
    let mut sources = vec![Source {
        name: "index.js".to_owned(),
        kind: Kind::EsModule,
        bytes: read(&out.join("index.js"))?,
        file: None,
    }];
    // The file the `copy` loader copied to the output `name`: the output's one input.
    let copied_from = |name: &str| {
        let outputs = meta["outputs"].as_object()?;
        let (_, output) = outputs
            .iter()
            .find(|(output, _)| output.rsplit('/').next() == Some(name))?;
        let mut inputs = output["inputs"].as_object()?.keys();
        match (inputs.next(), inputs.next()) {
            (Some(input), None) => Some(root.join(input)).filter(|p| p.is_file()),
            _ => None,
        }
    };
    let mut emitted: Vec<PathBuf> = fs::read_dir(out)
        .map_err(|e| e.to_string())?
        .filter_map(Result::ok)
        .map(|e| e.path())
        .filter(|p| matches!(kind_of(p), Some(Kind::Wasm)))
        .collect();
    emitted.sort();
    for p in emitted {
        let name = p
            .file_name()
            .unwrap_or_default()
            .to_string_lossy()
            .into_owned();
        sources.push(Source {
            file: copied_from(&name),
            name,
            kind: Kind::Wasm,
            bytes: read(&p)?,
        });
    }
    sources.extend(external_wasm(&meta, root, watch)?);
    Ok(sources)
}

/// esbuild bundling `main` into `out`, as wrangler does.
fn esbuild_command(
    esbuild: &Path,
    root: &Path,
    main: &str,
    out: &Path,
    metafile: &Path,
) -> std::process::Command {
    // esbuild rewrites an import of an external file to the file's path from `--outdir`, so that
    // is the project, and the output names put the output in `out`.
    let out_name = out
        .strip_prefix(root)
        .unwrap_or(out)
        .to_string_lossy()
        .replace('\\', "/");
    let mut command = std::process::Command::new(esbuild);
    command
        .current_dir(root)
        .arg(main)
        .args([
            "--bundle",
            "--format=esm",
            "--platform=browser",
            "--target=es2024",
            "--conditions=workerd,worker,browser",
            "--log-level=warning",
            "--external:node:*",
            "--external:cloudflare:*",
            "--external:workerd:*",
            "--loader:.wasm=copy",
            "--loader:.txt=text",
            "--loader:.html=text",
            "--loader:.sql=text",
            "--loader:.bin=binary",
        ])
        .args(
            NODE_BUILTINS
                .iter()
                .flat_map(|m| [format!("--external:{m}"), format!("--external:{m}/*")]),
        )
        .arg(format!("--banner:js={REQUIRE_BRIDGE}"))
        .arg("--outdir=.")
        .arg(format!("--entry-names={out_name}/index"))
        .arg(format!("--asset-names={out_name}/[name]-[hash]"))
        .arg(format!("--metafile={}", metafile.display()));
    command
}

/// What `import source` of the project's `.wasm` files needs: the feature, which esbuild 0.25
/// added, and the files external. esbuild matches external files by their real path, which on
/// Windows is not `canonicalize`'s `\\?\` one.
fn import_source_args(root: &Path) -> Result<[String; 2], String> {
    let real_root = if cfg!(windows) {
        root.to_owned()
    } else {
        fs::canonicalize(root).map_err(|e| format!("{}: {e}", root.display()))?
    };
    Ok([
        "--supported:import-source=true".to_owned(),
        format!("--external:{}/*.wasm", real_root.display()),
    ])
}

/// Runs `command`, explaining a missing esbuild.
fn esbuild_output(
    esbuild: &Path,
    command: &mut std::process::Command,
) -> Result<std::process::Output, String> {
    command.output().map_err(|e| match e.kind() {
        std::io::ErrorKind::NotFound => format!(
            "esbuild not found ({}). wrangler configs are bundled with esbuild: install it \
             (`npm i -D esbuild`), set WORKERD_ESBUILD to its path, or set \"no_bundle\": true.",
            esbuild.display()
        ),
        _ => format!("{}: {e}", esbuild.display()),
    })
}

/// The project's `.wasm` files that the bundle imports, as externals, by their paths from the
/// project root. Those outside `node_modules` are watched.
fn external_wasm(meta: &Value, root: &Path, watch: Watch) -> Result<Vec<Source>, String> {
    let mut names: Vec<&str> = meta["outputs"]
        .as_object()
        .into_iter()
        .flat_map(|outputs| outputs.values())
        .flat_map(|output| output["imports"].as_array().into_iter().flatten())
        .filter(|import| import["external"] == true)
        .filter_map(|import| import["path"].as_str()?.strip_prefix("./"))
        .filter(|name| matches!(kind_of(Path::new(name)), Some(Kind::Wasm)))
        .collect();
    names.sort_unstable();
    names.dedup();
    names
        .into_iter()
        .map(|name| {
            let file = root.join(name);
            if !name.contains("node_modules/") {
                watch(&file)?;
            }
            let bytes = fs::read(&file).map_err(|e| format!("{}: {e}", file.display()))?;
            Ok(Source {
                name: name.to_owned(),
                kind: Kind::Wasm,
                bytes,
                file: Some(file),
            })
        })
        .collect()
}

/// Removes `//` and `/* */` comments and trailing commas outside strings, so `serde_json` can
/// parse JSONC. A comment becomes a space; a comma is held until the next token shows whether it
/// trails.
fn strip_jsonc(src: &str) -> String {
    let mut out = String::with_capacity(src.len());
    let mut comma = false;
    let mut chars = src.chars().peekable();
    while let Some(c) = chars.next() {
        match c {
            '/' if chars.peek() == Some(&'/') => {
                while chars.next_if(|&c| c != '\n').is_some() {}
                out.push(' ');
            }
            '/' if chars.peek() == Some(&'*') => {
                chars.next();
                let mut prev = '\0';
                for c in chars.by_ref() {
                    if prev == '*' && c == '/' {
                        break;
                    }
                    prev = c;
                }
                out.push(' ');
            }
            c if c.is_whitespace() => out.push(c),
            ',' => {
                if comma {
                    out.push(',');
                }
                comma = true;
            }
            _ => {
                if comma && !matches!(c, '}' | ']') {
                    out.push(',');
                }
                comma = false;
                out.push(c);
                if c == '"' {
                    while let Some(c) = chars.next() {
                        out.push(c);
                        match c {
                            '\\' => out.extend(chars.next()),
                            '"' => break,
                            _ => {}
                        }
                    }
                }
            }
        }
    }
    if comma {
        out.push(',');
    }
    out
}

#[cfg(test)]
#[path = "wrangler-test.rs"]
mod tests;
