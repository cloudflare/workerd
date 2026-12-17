// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Bundles `worker.entrypoint` or Wrangler's `main` with esbuild. The project's Wasm modules
//! stay external for `import source`. esbuild before 0.25 copies them all.

use std::fs;
use std::path::Path;
use std::path::PathBuf;

use serde_json::Value;

use super::Kind;
use super::Source;
use super::Watch;
use super::files;

/// The esbuild to run: `WORKERD_ESBUILD`, else the nearest `node_modules/.bin/esbuild` at or
/// above the project, else `esbuild` on `PATH`.
fn esbuild(root: &Path) -> PathBuf {
    if let Some(path) = std::env::var_os("WORKERD_ESBUILD") {
        return path.into();
    }
    let local = if cfg!(windows) {
        windows_esbuild(root, &std::env::var_os("PATH").unwrap_or_default())
    } else {
        root.ancestors()
            .map(|dir| dir.join("node_modules/.bin/esbuild"))
            .find(|path| path.is_file())
    };
    local.unwrap_or_else(|| "esbuild".into())
}

/// npm's Windows shims need a shell. Run the native executable directly.
fn windows_esbuild(root: &Path, path: &std::ffi::OsStr) -> Option<PathBuf> {
    const EXE: &str = "@esbuild/win32-x64/esbuild.exe";
    let local = root.ancestors().flat_map(|dir| {
        let modules = dir.join("node_modules");
        [
            modules.join(".bin/esbuild.exe"),
            modules.join("esbuild/node_modules").join(EXE),
            modules.join(EXE),
        ]
    });
    let global = std::env::split_paths(path).flat_map(|dir| {
        [
            dir.join("esbuild.exe"),
            dir.join("node_modules/esbuild/node_modules").join(EXE),
        ]
    });
    local.chain(global).find(|exe| exe.is_file())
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
pub(super) fn bundle_main(
    root: &Path,
    main: &str,
    tmp: &str,
    watch: Watch,
) -> Result<Vec<Source>, String> {
    bundle(&esbuild(root), root, main, tmp, watch)
}

fn bundle(
    esbuild: &Path,
    root: &Path,
    main: &str,
    tmp: &str,
    watch: Watch,
) -> Result<Vec<Source>, String> {
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;

    static COUNTER: AtomicUsize = AtomicUsize::new(0);
    let out = root.join(format!(
        "{tmp}/bundle-{}-{}",
        std::process::id(),
        COUNTER.fetch_add(1, Ordering::Relaxed)
    ));
    let _ = fs::remove_dir_all(&out);
    fs::create_dir_all(&out).map_err(|e| {
        format!(
            "{}: {e}. esbuild needs a writable {tmp} directory. In a Wrangler config, \
             set \"no_bundle\": true to serve the modules as they are.",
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
             \"no_bundle\": true in a Wrangler config."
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
        .filter(|p| p.extension().is_some_and(|ext| ext == "wasm"))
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
            "esbuild not found ({}). Install it (`npm i -D esbuild`), set WORKERD_ESBUILD to its \
             path, or set \"no_bundle\": true in a Wrangler config.",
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
        .filter(|name| Path::new(name).extension().is_some_and(|ext| ext == "wasm"))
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

#[cfg(test)]
#[path = "esbuild-test.rs"]
mod tests;
