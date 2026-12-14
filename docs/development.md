# Development

## Building workerd

In theory, `workerd` works on any POSIX system supported by V8, and on Windows.
In practice, it is tested on Linux (`x86_64` and `arm64`), macOS (`x86_64` and
`arm64`), and Windows (`x86_64`).

To build `workerd`, you need:

- **Bazel** — [Bazelisk](https://github.com/bazelbuild/bazelisk) (recommended)
  automatically downloads and uses the right version of Bazel.
- **Linux:** Nothing else. The build downloads its own LLVM toolchain (`clang`,
  `lld`, and `libc++`) and a Debian sysroot (see
  [`build/deps/llvm.MODULE.bazel`](../build/deps/llvm.MODULE.bazel)), and uses
  no compiler or libraries from the host.
- **macOS:** Xcode 27 (available on macOS 26 and higher). Building with only
  the Xcode Command Line Tools is not tested, though it should work.
- **FreeBSD (14.5+ amd64):** Install `bazel9`, `bash`, `llvm19-lite`, `node24`, `openjdk21`,
  `python3`, `python313`, and `rust-coreutils` with `pkg`. Check that `bazel --version` matches `.bazelversion`
  and set `JAVA_HOME=/usr/local/openjdk21` in the build environment. The build uses
  FreeBSD's base Clang and bsdtar, plus libclang from `llvm19-lite` for bindgen.
  Bazel builds `cargo-bazel` from the pinned
  `rules_rust` sources on first use; no separate generator installation is needed.
- **Windows:**
  - Install
    [App Installer](https://learn.microsoft.com/en-us/windows/package-manager/winget/#install-winget)
    from the Microsoft Store for the `winget` package manager, then run
    [`tools/windows/install-deps.bat`](../tools/windows/install-deps.bat) from
    an administrator prompt to install Bazelisk, LLVM, and other dependencies.
  - Add `startup --output_user_root=C:/tmp` to the `.bazelrc` file in your user
    directory.
  - When developing at the command line, run
    [`tools/windows/bazel-env.bat`](../tools/windows/bazel-env.bat) in your
    shell first to select tools and Windows SDK versions before running `bazel`.

Build `workerd`:

```sh
bazel build //src/workerd/server:workerd
```

Pass `--config=release` to compile in release mode:

```sh
bazel build //src/workerd/server:workerd --config=release
```

If you have recent `clang` packages installed, you can build a faster release
version with ThinLTO:

```sh
bazel build --config=thin-lto //src/workerd/server:workerd
```

You can also build from Visual Studio Code using [docs/vscode.md](vscode.md).
The compiled binary is written to `bazel-bin/src/workerd/server/workerd`.

If you run a Bazel build before installing dependencies (such as Xcode) and
install them afterward, resync locally cached toolchains:

```sh
bazel fetch --configure --force
```

If errors persist, clean Bazel's cache and retry:

```sh
bazel clean --expunge
```

### Local Worker development with Wrangler

You can use [Wrangler](https://developers.cloudflare.com/workers/wrangler/)
(v3.0 or greater) to develop Cloudflare Workers locally against a build of
`workerd`:

```sh
export MINIFLARE_WORKERD_PATH="<WORKERD_REPO_DIR>/bazel-bin/src/workerd/server/workerd"
wrangler dev
```

## Clangd

To get language support in VSCode and other IDEs we recommend using `clangd`-based language server.
The server reads supplied `compile_flags.txt` file for correct options and include paths to resolve symbols
in opened files.

To support `clangd` project-level operations like `Find References` `compile_commands.json` file needs to
be generated that will list all files in the project. If you do this, then it needs to be re-generated periodically
when new files appear:

```sh
just compile-commands
```

## Dependencies

See [Building workerd](#building-workerd) above for build prerequisites by
platform. On Ubuntu, you can also install optional development tools with:

```sh
just prepare-ubuntu
```

## Remote execution

Cloudflare employees can build and test on bazelflare, which runs every action on Linux x86_64
executors and shares its cache with CI. Log in once with
`cloudflared access login https://bazelflare-workerd.runtime-playground.workers.dev`, then add
`--config=bazelflare` to a `bazel build`, `bazel test` or `bazel coverage` command, from macOS or
Linux. It combines, in either order, with the configs that pick a build, such as `asan`, `tsan`,
`coverage` or `release_linux`. CI gives `--config=bazelflare` first, and a build shares CI's cache
only with the same flags in the same order, since the order of compiler flags is part of each
action's key:

```sh
bazel test --config=bazelflare --config=asan //src/...
```

Tests that need the network or a container engine run on executors that have them; the container
tests are `enormous`, which Bazel skips without `--test_size_filters=`. Elsewhere, tests tagged
`requires-container-engine` are incompatible unless `--//build/config:has_container_engine` says
the machine has one (see `build/test_attrs.bzl`).

A bazelflare build downloads only the outputs it needs locally, so the generated headers and Rust
sources that clangd and rust-analyzer read from `bazel-bin` (Cap'n Proto and cxx bridge code, the
`_virtual_includes` trees) stay remote. `just fetch-generated [targets]` downloads them, by default
for `//src/...`, without compiling or downloading anything else. A later build that regenerates one
of them removes the local copy; rerun the command to download it again.

To download them on every build instead, add `--config=bazelflare-generated` to a bazelflare build,
or enable it for all of them by adding this line to `.local/bazelrc`, which `.bazelrc` imports and
git ignores:

```
common:bazelflare --config=bazelflare-generated
```

The config adds the output group of `just fetch-generated` to the build and downloads each generated
header and Rust source that it produces or finds missing locally, so the files of the targets you
build stay up to date. It doesn't change action keys, so builds still share the cache with CI. With
the line above, `just fetch-generated` isn't needed, and it and `--config=bazelflare-generated` fail:
Bazel rejects the config's aspect when it is added twice.

## Formatting and Linting

`just format` formats the repository using clang-format, prettier, ruff, buildifier, and rustfmt.
`tools/cross/format.json` defines which formatter applies to which files.

```sh
just format                    # everything
just format path/to/file ...   # specific files
just format-head               # files changed since HEAD~
```

The formatters are built by Bazel at pinned versions, so nothing needs to be installed beyond what
`just prepare` sets up. To check without modifying files, run `python3 tools/cross/format.py --check`.

### Pre-commit hook

To enable the pre-commit hook, run:

```sh
git config core.hooksPath githooks
```

The hook rejects commits that add `KJ_DBG` and checks formatting of staged files. Skip it with
`git commit --no-verify`.

### CI

CI checks formatting with `format.py --check`, runs clippy and rustfmt via `--config=lint`, and runs
ESLint as `<target>@eslint` test targets.

### Other linters

- `just lint`: ESLint
- `just clippy [package]`: Rust clippy; see [src/rust/AGENTS.md](../src/rust/AGENTS.md)
- `just clang-tidy [target]`: clang-tidy with workerd's custom checks; see
  [build/AGENTS.md](../build/AGENTS.md)
