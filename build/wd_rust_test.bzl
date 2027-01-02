load("@rules_rust//rust:defs.bzl", "rust_clippy_aspect", "rust_test", "rustfmt_aspect")
load("//:build/test_attrs.bzl", "test_attrs")
load("//:build/wd_test.bzl", "all_autogates_except_env")

def split_rust_test_srcs(srcs):
    """Partitions a crate's sources into (production sources, unit test sources).

    A module's unit tests live beside it in <module>-test.rs, which the module declares as
    `#[cfg(test)] #[path = "<module>-test.rs"] mod tests;`. Only the crate's test target compiles
    those files, so they are inputs of the test and not of the crate itself. A rust_test built
    from a `crate` rejects `srcs`, so the test takes them as `compile_data`.
    """
    test_srcs = [src for src in srcs if src.endswith("-test.rs")]
    return [src for src in srcs if src not in test_srcs], test_srcs

def _sharded_rust_test_impl(ctx):
    test = ctx.attr.test
    sharder = ctx.executable._sharder
    is_windows = ctx.target_platform_has_constraint(
        ctx.attr._platforms_os_windows[platform_common.ConstraintValueInfo],
    )

    # A test's executable must be its own output.
    name = ctx.label.name
    runfiles_files = [ctx.executable.test]
    if is_windows:
        if sharder.extension:
            name += "." + sharder.extension
        executable = ctx.actions.declare_file(name)
        ctx.actions.symlink(output = executable, target_file = sharder, is_executable = True)
    else:
        # Run the sharder from its own runfiles path rather than symlinking it into this package:
        # its relative $ORIGIN / @loader_path rpaths are computed for build/rust/test_sharder, so
        # staging the binary at a different package depth breaks loading shared libraries (such as
        # libc++.so or libunwind.so.1).
        sharder_rlocation = ctx.expand_location(
            "$(rlocationpath {})".format(ctx.attr._sharder.label),
            [ctx.attr._sharder],
        )
        executable = ctx.actions.declare_file(name)
        ctx.actions.write(
            output = executable,
            content = "\n".join([
                "#!/bin/sh",
                'runfiles="${RUNFILES_DIR:-${TEST_SRCDIR:-$0.runfiles}}"',
                'export RUNFILES_DIR="$runfiles"',
                'exec "$runfiles/' + sharder_rlocation + '" "$@"',
                "",
            ]),
            is_executable = True,
        )
        runfiles_files.append(sharder)

    runfiles = ctx.runfiles(files = runfiles_files)
    runfiles = runfiles.merge_all([
        test[DefaultInfo].default_runfiles,
        ctx.attr._sharder[DefaultInfo].default_runfiles,
    ])
    rlocation = ctx.expand_location("$(rlocationpath {})".format(test.label), [test])

    return [
        DefaultInfo(executable = executable, runfiles = runfiles),
        RunEnvironmentInfo(environment = ctx.attr.env | {"WD_SHARDED_RUST_TEST": rlocation}),
    ]

_ShardedClippyInfo = provider(
    doc = "Forwards clippy_checks from a sharded rust_test's underlying manual test.",
    fields = {"checks": "depset[File]"},
)

_ShardedRustfmtInfo = provider(
    doc = "Forwards rustfmt_checks from a sharded rust_test's underlying manual test.",
    fields = {"checks": "depset[File]"},
)

def _sharded_lint_aspect_impl(target, ctx, group, info_provider):
    if ctx.rule.kind == "_sharded_rust_test":
        test = ctx.rule.attr.test
        if info_provider in test:
            return [OutputGroupInfo(**{group: test[info_provider].checks})]
        return []
    if OutputGroupInfo in target and hasattr(target[OutputGroupInfo], group):
        return [info_provider(checks = getattr(target[OutputGroupInfo], group))]
    return []

def _sharded_rust_clippy_aspect_impl(target, ctx):
    return _sharded_lint_aspect_impl(target, ctx, "clippy_checks", _ShardedClippyInfo)

def _sharded_rust_rustfmt_aspect_impl(target, ctx):
    return _sharded_lint_aspect_impl(target, ctx, "rustfmt_checks", _ShardedRustfmtInfo)

# Forward clippy_checks and rustfmt_checks from each _sharded_rust_test's manual rust_test
# target only when lint aspects are requested on the command line (build/rust_lint.bazelrc),
# instead of attaching the aspects directly to _sharded_rust_test.test. Attaching rustfmt_aspect
# directly to the rule attribute would resolve the nightly rustfmt toolchain during every
# non-lint `bazel build //...` and `bazel test //...`.
sharded_rust_clippy_aspect = aspect(
    implementation = _sharded_rust_clippy_aspect_impl,
    attr_aspects = ["test"],
    requires = [rust_clippy_aspect],
)

sharded_rust_rustfmt_aspect = aspect(
    implementation = _sharded_rust_rustfmt_aspect_impl,
    attr_aspects = ["test"],
    requires = [rustfmt_aspect],
)

_sharded_rust_test = rule(
    implementation = _sharded_rust_test_impl,
    test = True,
    attrs = {
        # The rust_test to shard. It is a manual target, which `bazel build //...` does not lint;
        # sharded_rust_clippy_aspect and sharded_rust_rustfmt_aspect propagate lint checks to it.
        "test": attr.label(
            mandatory = True,
            executable = True,
            cfg = "target",
        ),
        "env": attr.string_dict(),
        "_platforms_os_windows": attr.label(default = "@platforms//os:windows"),
        "_sharder": attr.label(
            default = "//build/rust/test_sharder:sharder",
            executable = True,
            cfg = "target",
        ),
    },
)

def wd_rust_test(
        name,
        env = {},
        link_deps = [],
        tags = [],
        shard_count = None,
        size = "medium",
        target_compatible_with = None,
        exec_properties = {},
        generate_autogate_variants = False,
        all_autogates_variant_excludes = [],
        main_thread_setup = False,
        **kwargs):
    """Defines a Rust test.

    Args:
        name: the test's name.
        env: additional environment variables of the test.
        link_deps: C/C++ libraries to link with the test.
        tags: the test's tags.
        shard_count: the number of Bazel test shards to split the test cases between, each run
            in its own process. The cases of one shard still run serially. Shard a test whose
            cases together take too long but can run in separate processes. The rust_test is then
            `<name>@unsharded`, run through //build/rust/test_sharder.
        size: the test's size.
        target_compatible_with: platform constraints of the test.
        exec_properties: the test's own exec_properties; see test_attrs.
        generate_autogate_variants: define the test as `<name>@` and `<name>@all-autogates`, as
            kj_test does, the latter with every autogate on but those named, without the
            `workerd-autogate-` prefix, in all_autogates_variant_excludes. Both run the
            rust_test `<name>@unsharded`, sharded if shard_count is set.
        all_autogates_variant_excludes: see generate_autogate_variants.
        main_thread_setup: build the test with its own `main`, from //build/rust/test_main's
            `main!`, in place of libtest's, for tests that need state set up on the main thread
            before any of them runs, such as V8 under ASan. Its tests are declared with that
            crate's `tests!` rather than `#[test]`; filters, --exact, --skip and --list work as
            with libtest, so sharding does too.
        **kwargs: further rust_test attributes.
    """
    env = {
        "RUST_BACKTRACE": "1",
        # Rust's test runner captures stderr by default, which makes debugging tests difficult.
        "RUST_TEST_NOCAPTURE": "1",
        # Rust tests in this repository are often heavyweight or rely on process-global state.
        "RUST_TEST_THREADS": "1",
    } | env
    attrs = test_attrs(tags + ["no-coverage"], size, target_compatible_with, exec_properties)
    if main_thread_setup:
        kwargs = kwargs | {
            "deps": kwargs.get("deps", []) + ["//build/rust/test_main:wd_test_main"],
            "use_libtest_harness": False,
        }
    test_name = name
    if generate_autogate_variants:
        test_name = name + "@unsharded"
        all_autogates_env = {"WORKERD_ALL_AUTOGATES": "1"} | all_autogates_except_env(all_autogates_variant_excludes)
        for suffix, variant_env in [("@", {}), ("@all-autogates", all_autogates_env)]:
            _sharded_rust_test(
                name = name + suffix,
                test = ":" + test_name,
                env = env | variant_env,
                shard_count = shard_count,
                size = size,
                **attrs
            )
        attrs = attrs | {"tags": attrs["tags"] + ["manual"]}
    elif shard_count:
        test_name = name + "@unsharded"
        _sharded_rust_test(
            name = name,
            test = ":" + test_name,
            env = env,
            shard_count = shard_count,
            size = size,
            **attrs
        )

        # Run through the sharded test only, not on its own as well.
        attrs = attrs | {"tags": attrs["tags"] + ["manual"]}

    rust_test(
        name = test_name,
        env = env,
        experimental_use_cc_common_link = 1,
        # linkopts_default limits linker parallelism to avoid resource exhaustion.
        link_deps = link_deps + [
            "//build/deps:linkopts_default",
            "@@//deps:rust_runtime",
        ],
        malloc = "//src/workerd/server:malloc",
        size = size,
        **(kwargs | attrs)
    )
