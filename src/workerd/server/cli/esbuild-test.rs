// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::super::tests::project;
use super::*;

#[test]
fn windows_prefers_local_esbuild_then_the_first_install_on_path() {
    let npm = "npm/node_modules/esbuild/node_modules/@esbuild/win32-x64/esbuild.exe";
    let dir = project(&[("npm/esbuild.cmd", ""), (npm, ""), ("bin/esbuild.exe", "")]);
    let path = std::env::join_paths([dir.join("npm"), dir.join("bin")]).unwrap();
    assert_eq!(windows_esbuild(&dir, &path), Some(dir.join(npm)));
    let path = std::env::join_paths([dir.join("bin"), dir.join("npm")]).unwrap();
    assert_eq!(
        windows_esbuild(&dir, &path),
        Some(dir.join("bin/esbuild.exe"))
    );
    let local = "node_modules/@esbuild/win32-x64/esbuild.exe";
    let nested = "node_modules/esbuild/node_modules/@esbuild/win32-x64/esbuild.exe";
    let dir = project(&[(local, ""), (nested, "")]);
    let app = dir.join("app");
    assert_eq!(windows_esbuild(&app, &path), Some(dir.join(nested)));
    fs::remove_file(dir.join(nested)).unwrap();
    assert_eq!(windows_esbuild(&app, &path), Some(dir.join(local)));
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
    let error = bundle(
        Path::new("/nonexistent/esbuild"),
        &dir,
        "index.ts",
        ".wrangler/tmp",
        &|_| Ok(()),
    )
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
    let sources = bundle(&esbuild, &dir, "index.ts", ".wrangler/tmp", &|p| {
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
    let sources = bundle(&esbuild, &dir, "build/index.js", ".wrangler/tmp", &|_| {
        Ok(())
    })
    .unwrap();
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
    let sources = bundle(&esbuild, &link, "build/index.js", ".wrangler/tmp", &|p| {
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
    let sources = bundle(&esbuild, &dir, "index.js", ".wrangler/tmp", &|_| Ok(())).unwrap();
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
    let error = bundle(&esbuild, &dir, "index.js", ".wrangler/tmp", &|_| Ok(()))
        .err()
        .unwrap();
    assert!(error.contains(r#"Expected "from""#), "{error}");
    assert!(error.contains("older than 0.25"), "{error}");
    assert!(error.contains("WORKERD_ESBUILD"), "{error}");
    assert!(error.contains("no_bundle"), "{error}");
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
    let error = bundle(&esbuild, &dir, "index.ts", ".wrangler/tmp", &|p| {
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
