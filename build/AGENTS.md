# build/ — Bazel Build Rules

## OVERVIEW

Custom Bazel rules (`wd_*` macros) for C++, TypeScript, Rust, Cap'n Proto, and test orchestration. Uses bzlmod (`MODULE.bazel`), not WORKSPACE. This is build system definitions, NOT build output (`bazel-bin/`).

## KEY RULES

| Rule                                       | Purpose                                                                                           |
| ------------------------------------------ | ------------------------------------------------------------------------------------------------- |
| `wd_cc_library.bzl`                        | Wraps `cc_library`; `strip_include_prefix="/src"`, arch-specific CPU flags (CRC32C)               |
| `wd_cc_binary.bzl`                         | Wraps `cc_binary`; macOS dead-strip linkopts                                                      |
| `wd_cc_embed.bzl`                          | Binary/text data -> C++ via C23 `#embed`; auto-detects text vs binary by extension                |
| `wd_cc_benchmark.bzl`                      | Google Benchmark wrapper; dry run under `bazel test`; generates CSV report genrule                |
| `wd_test.bzl`                              | `.wd-test` config test runner; generates up to 3 variants per test                                |
| `kj_test.bzl`                              | C++ unit test wrapper; also generates test variants                                               |
| `wpt_test.bzl`                             | Web Platform Tests (`wpt_archive`, `wpt_server_entrypoint`, `wpt_test`); `build/wpt_tool.py` repacks/patches `@wpt//file` and generates JS runner + bundle + `.wd-test`; delegates to `wd_test` |
| `wd_ts_bundle.bzl`                         | TypeScript compilation + JS bundle generation                                                     |
| `wd_js_bundle.bzl`                         | JS bundle -> Cap'n Proto `Modules.Bundle` embedding via generated `.capnp`                        |
| `wd_capnp_library.bzl`                     | Cap'n Proto schema compilation                                                                    |
| `wd_rust_crate.bzl` / `wd_rust_binary.bzl` | Rust build rules; apply `//build/rust:lints` to every crate, test code excepted                   |
| `wd_rust_compile_test.bzl`                 | Rust compile tests checked against `//~ ERROR` annotations; harness in `rust/compile_test_harness/` |
| `lint_test.bzl`                            | ESLint integration                                                                                |
| `//tools/clang-tidy:workerd-lint`          | Custom clang-tidy plugin (source: `tools/clang-tidy/workerd-lint.c++`); ships several custom checks |

**Conventions:**

- Test tags: `off-by-default`, `requires-container-engine`, `no-asan`, `no-coverage`
- Test rules pass their attributes through `test_attrs()` (`test_attrs.bzl`), which derives
  `exec_properties` and `target_compatible_with` from tags; use `wd_js_test`, `wd_sh_test` and
  `wd_py_test` rather than `js_test`, `sh_test` and `py_test`
- Variant generation controllable per-test via `generate_*_variant` booleans
- `BUILD.*` files: overlay build files for third-party deps (sqlite3, zlib, simdutf, pyodide)

## WHAT CLANG-TIDY LINTS

`tools/cross/lint.sh` lints what ships. `//tools/clang-tidy:released` (a `clang_tidy_lint`
target, see `build/tools/clang_tidy/lint_rule.bzl`) starts from the released binary and follows
its dependencies, so a file is linted only if the binary is built from it; tests and test-only
targets are never linted. To lint any other target, name it: `just clang-tidy <target>`.

## CLANG-TIDY PLUGIN

`//tools/clang-tidy:workerd-lint` builds a shared-object clang-tidy plugin
that adds workerd-specific static checks:

- `jsg-shared-visit`: flags visiting through a shared owner (`kj::Rc`,
  `kj::Arc`, `jsg::IsolateRc`, or a `kj::Own` of a refcounted type) from a function handed the
  `jsg::GcVisitor`. A handle visited from two owners is strong or traced
  depending on which visited last. Suppress a deliberate shared visit with
  `// NOLINT(jsg-shared-visit)` plus the reason. Test:
  `//tools/clang-tidy:shared-visit-test`.
- `jsg-stable-visit`: flags a visit, from a function handed the `jsg::GcVisitor`, that runs
  under a condition that does not name the visited member: an `if`, an early return (including
  one inside a `KJ_IF_SOME` or `KJ_SWITCH_ONEOF`), a `switch`, a loop condition, or a `&&`/`||`
  operand. A handle that one trace visits and a later one skips while the object still holds it
  is freed under it. Conditions on the member's own `kj::Maybe` or `kj::OneOf` state pass, and so
  do conditions made only of constants and `util::Autogate::isEnabled()` reads with a constant
  key (directly or through a static helper called with constant arguments that reads no mutable
  static or global). Suppress a deliberate site, where the
  holder makes the handle strong before the condition changes, with
  `// NOLINT(jsg-stable-visit)` plus the reason. Test:
  `//tools/clang-tidy:stable-visit-test`.
- `jsg-js-reentry`: flags a local reference, pointer, iterator, or view into
  JSG-owned state that is used after, or is the receiver of, a call that can run
  JavaScript. A call can run JavaScript when its callee takes a `jsg::Lock&`, is
  marked `JSG_MAY_RUN_JS`, is a V8 entry point that runs script, or has a body
  in the translation unit that makes such a call; callees marked `JSG_NO_JS`
  never do. Enabled for the directories listed in
  `check_path_filters.bzl`; run it elsewhere with `--config=clang-tidy-js-reentry`.
- `jsg-visit-for-gc`: flags JSG resource types whose visitable fields
  (`jsg::Ref`, `jsg::JsRef`, `jsg::V8Ref`, `jsg::Function`, `jsg::Promise`,
  `jsg::Value`, etc., plus `kj::Maybe`/`Array`/`Vector`/
  `OneOf` and `jsg::Optional` wrappers thereof) are missing from `visitForGc()`.
- `jsg-thread-bound-member`: flags state stored on the V8 heap that only an
  IoContext's thread may touch: non-atomic shared ownership (`kj::Rc`,
  `kj::WeakRc`, or a `kj::Own` of a `kj::Refcounted` type, another
  resource's included) and KJ async, I/O, or Cap'n Proto RPC objects
  (`capnp::Capability::Client`, `capnp::Response`, `capnp::AnyPointer::Pipeline`,
  `capnp::RemotePromise`) not held in an `IoOwn`. It checks members of JSG
  resource types as well as call sites that park values on the V8 heap:
  `jsg::wrapOpaque()` / `Lock::opaque()` arguments, `jsg::Promise::then()` /
  `catch_()` continuations and results, `Resolver::resolve()`,
  `Lock::resolvedPromise()`, `Lock::evalNow()`, and `IoContext::awaitIo*()` /
  `awaitDeferredProxy()` results. It looks through library containers,
  `workerd::RingBuffer`, `jsg::MemoizedIdentity`, `jsg::VisitableLambda`,
  structs held by value, exclusive `kj::Own`s and `jsg::TracedOwn`s, and
  `jsg::IsolateRc`s, and for async objects only through `kj::Arc`s and owners
  of atomically counted types, whose last reference may drop on any thread. It
  stops at `IoOwn`, `IoPtr`, `jsg::Ref` and other jsg handles. Suppress a
  member or call known to be safe with `// NOLINT(jsg-thread-bound-member)`
  plus the reason. Run only this check with
  `--config=clang-tidy-thread-bound-member`.
  Test: `//tools/clang-tidy:thread-bound-member-test`.
- `jsg-traced-own`: flags visiting through a `kj::Own` (directly, through
  `get()`, or through a local reference or pointer to its object) from a
  function handed the `jsg::GcVisitor`, and moving, swapping or
  `std::exchange`-ing a whole container whose elements hold a `jsg::TracedOwn`,
  or a struct holding one, or releasing its storage with `releaseAsArray()` or
  `ArrayBuilder::finish()`; either leaves visited handles traced with nothing
  visiting them. Moving a non-reference local isn't flagged. Test:
  `//tools/clang-tidy:traced-own-test`.
- `workerd-angled-includes` - requires includes of workers/capnproto code from
    different directories to use angled brackets
- `workerd-ctor-initializer-this-capture`: flags a lambda in a constructor's
  initializer list that captures `this`, since it could run before the object is
  fully constructed. Create the lambda in the constructor body instead. Where the
  callee only stores the callback, suppress it with
  `// NOLINT(workerd-ctor-initializer-this-capture)` plus the reason. Test:
  `//tools/clang-tidy:ctor-initializer-this-capture-test`.
- `workerd-consume`: flags calls to methods annotated with `WD_CONSUME` when
  the call is made directly through `kj::Ptr` instead of through
  `consume(kj::mv(ptr))->method(...)`.
- `workerd-legacy-stream-alloc`: flags direct allocation of the legacy C++
  `ReadableStream` / `WritableStream` (`js.alloc<ReadableStream>(...)`,
  `js.allocAccounted<...>`, `jsg::alloc<...>`) anywhere other than inside
  `JsReadableStream::create()` / `JsWritableStream::create()`, the dispatch
  points that select the stream implementation by the
  `typescript_implemented_streams` compatibility flag. The legacy
  implementation's own internals and tests of the legacy implementation
  suppress it with `NOLINT(workerd-legacy-stream-alloc)` plus a comment
  explaining why the allocation has to be legacy.
- `workerd-promise-borrow`: flags escaping `kj::Promise` (and
  `kj::Maybe<kj::Promise>`) calls that borrow from a `StateMachine` member, a
  temporary owning pointer, an unattached owner derived from a `StateMachine`
  borrow, or a local stack/heap output buffer without attaching an owner or
  canceling inside the active state. Test:
  `//tools/clang-tidy:promise-borrow-test`.
- `workerd-promise-ignore-result` - warns on superfluous `ignoreResult()` calls:
  on promises that are immediately `co_await`ed, and on `capnp::Request::send()`
  results, which should use `sendIgnoringResult()` instead
- `workerd-unsafe-continuation-capture`: flags lambdas passed to async sinks
  (e.g. `kj::Promise::then`) that capture bare references, raw pointers, or
  non-owning views.

Usage:

- Run via `just clang-tidy <target>` (e.g., `just clang-tidy //src/workerd/api/...`).
- Plugin sources live in `tools/clang-tidy/`: one `.h`/`.c++` pair per check,
  registered in `workerd-lint.c++`, built as a `cc_shared_library` target
  `//tools/clang-tidy:workerd-lint`. Each check has
  `<check>-positive-test.c++` / `<check>-negative-test.c++` fixtures
  (`bazel test //tools/clang-tidy/...`). Run a new check's fixtures with
  `clang-tidy-test.sh`, which reads the expected diagnostics from their
  `// CHECK-MATCH` comments; older checks have their own `<check>-test.sh`. The sources are
  also exported via `exports_files` so downstream projects can rebuild
  against their own clang/LLVM headers.
- The clang-tidy binary itself is published to `cloudflare/workerd-tools`
  releases (see `deps/build_deps.jsonc`, entries `clang_tidy_*`); the matching
  `*_dev.tar.xz` archive provides the clang/LLVM headers needed to build the
  plugin out-of-tree. Available for Linux amd64/arm64 and macOS arm64; a
  single archive (linux-amd64) serves all platforms since the AST-matching
  plugin doesn't depend on the arch-specific config macros that vary.
- Wrapper script `build/tools/clang_tidy/clang_tidy_wrapper.sh` loads the
  plugin via `--load=`.
- Suppress an intentional non-visit with `// NOLINT(jsg-visit-for-gc)` plus a
  comment explaining why the field is safe to skip (see `src/workerd/api/streams/queue.h`
  for `ByteQueue::Entry::store`).

### Incremental check rollout

Some checks produce many warnings on existing code and need incremental rollout.
The `CHECK_PATH_FILTERS` dict in `build/tools/clang_tidy/check_path_filters.bzl`
supports this:

1. Add the check to `.clang-tidy` Checks list
2. Add an entry to `CHECK_PATH_FILTERS` with an empty list (runs nowhere)
3. Add file paths as they are cleaned up
4. Remove the entry once fully rolled out (runs everywhere)

Example:

```python
CHECK_PATH_FILTERS = {
    "workerd-new-check": [
        "src/workerd/io",
        "src/workerd/api",
    ],
}
```

Path prefixes match all files under that directory (`src/workerd/io`
matches `src/workerd/io/foo.c++` and `src/workerd/io/subdir/bar.c++`).

To run a filtered check everywhere during development:

```bash
bazel build --config=clang-tidy-unsafe-continuation-capture //src/...
```

### Slow files

clang-tidy runs all of a file's checks in one process. Where a few checks each take longer on a
file than parsing it does, `CHECK_SPLITS` in `build/tools/clang_tidy/check_splits.bzl` gives
groups of the file's checks an action each, and one more to the checks in no group, which Bazel
runs in parallel:

```python
CHECK_SPLITS = {
    "src/workerd/server/workerd-api.c++": [
        ["bugprone-use-after-move", "workerd-use-after-move", "clang-analyzer-*"],
    ],
}
```

Every check that the file's configuration enables still runs exactly once. Each action parses
the file again, so a split only pays for a file on which a group takes longer than the parse;
the comment in `check_splits.bzl` says how to measure that. Test:
`//tools/clang-tidy:split-checks-test`.

## DEPENDENCY MANAGEMENT

Whenever possible, code should be built via bazel. Using a different tool such as cmake through
rules_foreign_cc can seriously impair hermeticity, reproducibility, build parallelism and caching,
which are important to us. Always try to use an existing module on Bazel Central Repository first or
create a custom bazel build, agents generally do well at replacing a cmake build with bazel build
files.

Lives in `deps/`. Uses jsonc manifests + codegen:

- `deps.jsonc`, `build_deps.jsonc`, `shared_deps.jsonc` — dependency specifications
- `update-deps.py [dep_name]` — fetches latest versions, computes hashes, regenerates `gen/` MODULE.bazel fragments and refreshes `MODULE.bazel.lock`
- `gen/` — **autogenerated**; do not hand-edit
- `*.MODULE.bazel` (e.g., `rust.MODULE.bazel`, `v8.MODULE.bazel`) — included by root `MODULE.bazel`
- `workerd-v8/` — separate Bazel module wrapping V8 dependency

Pyodide package metadata lives in `build/python_metadata.bzl`; the checked-in, pre-filtered
package lock files live in `src/pyodide/bundle/python-lock/`.
