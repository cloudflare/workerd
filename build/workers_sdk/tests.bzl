"""workers-sdk's tests: slow files run solo or sharded, fast files are batched per suite."""

load("@bazel_skylib//rules:write_file.bzl", "write_file")
load("@workerd//:build/wd_js_test.bzl", "wd_js_test")

# Skipped files (still counted by each suite's `_files` completeness check):
# - miniflare browser tests: either launch Chrome (desktop libs missing on remote executors) or
#   call Google's Chrome-for-Testing API (`launch.spec.ts`).
# - vitest-plugin/container-app: pulls `node:22-alpine` from Docker Hub via `docker build`.
_SKIP = {
    "miniflare/test/plugins/browser/index.spec.ts": True,
    "miniflare/test/plugins/browser/launch.spec.ts": True,
    "miniflare/test/plugins/browser/quick-actions.spec.ts": True,
    "vitest-plugin/container-app": True,
}

# Slow files kept out of batches (1 = solo target; >=2 = sharded across top-level tests/suites via
# shard_runner.mjs) so every test fits well inside workerd's 60-second timeout without flaky retries.
_SOLO_OR_SHARDS = {
    "miniflare/test/dev-registry.spec.ts": 3,
    "miniflare/test/index.spec.ts": 4,
    "miniflare/test/loopback-auth.spec.ts": 2,
    "miniflare/test/plugins/artifacts/index.spec.ts": 3,
    "miniflare/test/plugins/do/index.spec.ts": 2,
    "miniflare/test/plugins/email/index.spec.ts": 2,
    "miniflare/test/plugins/local-explorer/artifacts.spec.ts": 2,
    "miniflare/test/plugins/local-explorer/email.spec.ts": 2,
    "miniflare/test/plugins/stream/index.spec.ts": 3,
    "miniflare/test/plugins/workflows/index.spec.ts": 2,
    "miniflare/test/storage-owner.spec.ts": 2,
    "vite-plugin/src/__tests__/artifacts-local.spec.ts": 2,
    "vite-plugin/src/__tests__/containers-server.spec.ts": 1,
    "vite-plugin/src/__tests__/local-explorer.spec.ts": 2,
    "vite-plugin/src/__tests__/resolve-plugin-config.spec.ts": 4,
    "vite-plugin/src/__tests__/sequential-dev-servers.spec.ts": 2,
    "wrangler-nodejs-e2e/e2e/unenv-preset/preset.test.ts": 8,
    "wrangler/src/__tests__/api/startDevWorker/BundleController.test.ts": 1,
    "wrangler/src/__tests__/api/startDevWorker/LocalRuntimeController.test.ts": 3,
    "wrangler/src/__tests__/api/startDevWorker/ProxyWorker.security.test.ts": 3,
    "wrangler/src/__tests__/dev.test.ts": 1,
    "wrangler/src/__tests__/dev/remote-bindings.test.ts": 2,
    "wrangler/src/__tests__/flagship.test.ts": 2,
    "wrangler/src/__tests__/kv/local.test.ts": 2,
    "wrangler/src/__tests__/middleware.test.ts": 2,
    "wrangler/src/__tests__/pages/pages.test.ts": 1,
    "wrangler/src/__tests__/r2/local.test.ts": 2,
    "wrangler/src/__tests__/type-generation.test.ts": 2,
    "wrangler/src/__tests__/utils/retry.test.ts": 1,
}

# Fast files are grouped into batches of this size so Vitest's startup/transform and workspace
# unpack are amortized and the entire suite fits in a single remote execution wave.
_BATCH_SIZE = {
    "miniflare": 8,
    "vite-plugin": 6,
    "vitest-plugin": 2,
    "wrangler": 8,
    "wrangler-nodejs-e2e": 1,
}

_SUITE_DEPS = {
    "miniflare": "@workerd//build/workers_sdk:miniflare-deps.tar.zst",
    "vite-plugin": "@workerd//build/workers_sdk:vite-plugin-deps.tar.zst",
    "vitest-plugin": "@workerd//build/workers_sdk:vitest-plugin-deps.tar.zst",
    "wrangler": "@workerd//build/workers_sdk:wrangler-deps.tar.zst",
    "wrangler-nodejs-e2e": "@workerd//build/workers_sdk:wrangler-deps.tar.zst",
}

_BUILD_TAR = "@workerd//build/workers_sdk:build.tar.zst"
_RUNNER = "@workerd//build/workers_sdk:shard_runner"

def _test(name, suite, args, tags, data = [], env = {}, shards = None, size = "large"):
    suite_deps = _SUITE_DEPS[suite]
    wd_js_test(
        name = name,
        size = size,
        args = [
            "test",
            "--deps",
            "$(rlocationpath %s)" % suite_deps,
            "--build",
            "$(rlocationpath %s)" % _BUILD_TAR,
            "--workerd",
            "$(rlocationpath @workerd//src/workerd/server:workerd)",
            "--suite",
            suite,
        ] + args,
        copy_data_to_bin = False,
        data = [
            suite_deps,
            _BUILD_TAR,
            "@workerd//src/workerd/server:workerd",
        ] + data,
        entry_point = "@workerd//build/workers_sdk:runner_mjs",
        env = env,
        patch_node_fs = False,
        shard_count = shards,
        tags = ["manual"] + tags,
    )

def _declare_suite_test(suite, name, files, shards = None):
    # One 4-vCPU executor per test so Vitest's 4 fork workers and /dev/shm unpack don't contend
    # with another test slot.
    tags = ["cpu:4"]
    data = []
    env = {}
    if suite in ("wrangler", "wrangler-nodejs-e2e") or any(["artifacts" in f for f in files]):
        data += [
            "@workerd//build/workers_sdk:git",
            "@workerd//build/workers_sdk:git_bin",
        ]
        env["WORKERS_SDK_GIT"] = "$(rlocationpath @workerd//build/workers_sdk:git_bin)"
    if suite in ("wrangler", "wrangler-nodejs-e2e", "vite-plugin"):
        env["WORKERS_SDK_NEEDS_PS"] = "1"
    if shards and shards > 1:
        data.append(_RUNNER)
        env["WORKERS_SDK_SHARD_RUNNER"] = "$(rlocationpath %s)" % _RUNNER
    else:
        shards = None
    file_args = []
    for f in files:
        file_args += ["--file", f]
    _test(name, suite, file_args, tags, data = data, env = env, shards = shards)

def workers_sdk_tests(name, tests):
    """Declares tests for each suite, a `_files` completeness check per suite, and `name`."""
    discovered = {
        suite + "/" + f.removesuffix("/"): True
        for suite, files in tests.items()
        for f in files
    }
    for table_name, table in (("_SKIP", _SKIP), ("_SOLO_OR_SHARDS", _SOLO_OR_SHARDS)):
        stale = [k for k in table if k not in discovered]
        if stale:
            fail("%s contains entries matching no discovered test: %s" % (table_name, stale))

    names = []
    for suite, files in tests.items():
        batchable = []
        for f in sorted(files):
            n = suite + "/" + f.removesuffix("/")
            if n in _SKIP:
                continue
            shards = _SOLO_OR_SHARDS.get(n)
            if shards:
                _declare_suite_test(suite, n, [f], shards = shards)
                names.append(n)
            else:
                batchable.append(f)

        batch_size = _BATCH_SIZE.get(suite, 1)
        if batchable:
            num_batches = (len(batchable) + batch_size - 1) // batch_size
            batches = [[] for _ in range(num_batches)]

            # Round-robin spreads files from the same directory evenly across batches.
            for idx, f in enumerate(batchable):
                batches[idx % num_batches].append(f)
            for idx, batch in enumerate(batches):
                n = "%s/batch_%s" % (suite, ("0" + str(idx))[-2:])
                _declare_suite_test(suite, n, batch)
                names.append(n)

        tests_file = suite + ".tests"
        write_file(
            name = suite + "_tests_list",
            out = tests_file,
            content = files,
            tags = ["manual"],
        )
        _test(
            suite + "_files",
            suite,
            ["--check", "$(rlocationpath :%s)" % tests_file],
            [],
            data = [":" + tests_file],
        )
        names.append(suite + "_files")

    native.test_suite(
        name = name,
        tags = ["manual"],
        tests = names,
    )
