# Copyright (c) 2017-2022 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

load("@bazel_skylib//lib:paths.bzl", "paths")
load("//:build/wd_test.bzl", "wd_test")

PORT_BINDINGS = [
    "HTTP_PORT",
    "HTTPS_PORT",
    # The remaining ports are not currently used by tests but need to be assigned to wptserve anyway.
    # Every server wptserve starts needs one: for a server left out of its config it picks an
    # "auto" port itself, by binding port 0 and closing the socket, which can hand it a port that
    # the supervisor has already allocated and closed but wptserve has not bound yet.
    "HTTP_PORT_2",
    "HTTPS_PORT_2",
    "HTTP_PUBLIC_PORT",
    "HTTPS_PUBLIC_PORT",
    "HTTP_LOCAL_PORT",
    "HTTPS_LOCAL_PORT",
    "WSS_PORT",
    "WS_PORT",
]

WptArchiveInfo = provider(fields = {
    "cacert": "The extracted tools/certs/cacert.pem File.",
    "zip": "The patched, repacked WPT zip archive for indexed reads.",
})

def _exec_python(ctx):
    """The Python runtime of the platform that actions run on.

    `_python` is built in the exec configuration, so the toolchain it resolves is the exec one.
    """
    return ctx.attr._python[platform_common.ToolchainInfo].py3_runtime

def _served_dir_name(test_name):
    return "{}_wpt_served".format(test_name)

### wpt_archive rule
### (Repacks and patches @wpt//file .tar.gz once into an indexed .zip + cacert.pem)
### -------------------------------------------------------------------------------

def _wpt_archive_impl(ctx):
    python = _exec_python(ctx)
    out_zip = ctx.actions.declare_file("{}.zip".format(ctx.label.name))
    out_cacert = ctx.actions.declare_file("{}_cacert.pem".format(ctx.label.name))

    args = ctx.actions.args()
    args.add(ctx.file._tool)
    args.add("repack")
    args.add("--archive", ctx.file.archive)
    args.add("--out-zip", out_zip)
    args.add("--out-cacert", out_cacert)
    for p in ctx.files.patches:
        args.add("--patch", p)

    ctx.actions.run(
        executable = python.interpreter,
        arguments = [args],
        inputs = depset(
            [ctx.file.archive, ctx.file._tool] + ctx.files.patches,
            transitive = [python.files],
        ),
        outputs = [out_zip, out_cacert],
        mnemonic = "WptRepack",
        progress_message = "Repacking WPT archive %{label}",
    )

    return [
        DefaultInfo(files = depset([out_zip, out_cacert])),
        WptArchiveInfo(zip = out_zip, cacert = out_cacert),
    ]

wpt_archive = rule(
    implementation = _wpt_archive_impl,
    attrs = {
        "archive": attr.label(allow_single_file = True, mandatory = True),
        "patches": attr.label_list(allow_files = [".patch"]),
        "_python": attr.label(
            default = Label("@rules_python//python:current_py_toolchain"),
            cfg = "exec",
        ),
        "_tool": attr.label(
            default = Label("//:build/wpt_tool.py"),
            allow_single_file = True,
        ),
    },
)

### wpt_test macro
### (Invokes _wpt_suite_gen and wd_test to assemble a complete test suite.)
### -----------------------------------------------------------------------

def wpt_test(name, wpt_directory, config, compat_date = "", compat_flags = [], autogates = [], start_server = False, include_tentative = False, extra_wpt_directories = [], extra_wpt_files = [], served_wpt_files = [], exclude_test_dirs = [], tags = [], target_compatible_with = None, **kwargs):
    """
    Main entry point.

    1. Runs a cacheable build action to read the suite's files from the WPT archive and emit:
       - a generated JS runner (<name>-test.generated.js),
       - a single packed JSON bundle (<name>-wpt-files.json) of embedded JS/JSON/IDL/Wasm files,
       - a .wd-test Cap'n Proto config (<name>.wd-test), and
       - when start_server is True, a TreeArtifact of raw files for wptserve.
    2. Delegates to wd_test with only the bundle (plus the served TreeArtifact for server tests).

    wpt_directory is a path within the WPT tree (e.g. "fetch/api").

    extra_wpt_directories lists further WPT directory paths whose JS and JSON files the tests load
    from outside wpt_directory, by absolute path (e.g. `// META: script=/wasm/jsapi/assertions.js`)
    or by a relative path that leaves wpt_directory (e.g.
    `fetch('../../../fetch/data-urls/resources/base64.json')`). They are bound under their
    absolute path.

    extra_wpt_files lists individual WPT resource paths (.wasm or .json) that tests fetch by
    absolute path (e.g. `fetch('/wasm/incrementer.wasm')`). They are bound under that absolute
    path, which the harness's fetch() serves when no wptserve sidecar runs.

    served_wpt_files lists WPT file paths outside the test's directories (including cross-suite
    Python handlers, since wpt@entrypoint carries only wpt and tools/) that tests fetch from the
    wptserve sidecar (start_server). Paths are checked when generating the suite; omitting a file
    needed at runtime surfaces as a 404 from wptserve.
    """

    test_config_as_js = config.removesuffix(".ts") + ".js"
    harness = "//src/wpt:harness@js"
    wpt_archive_target = "//src/wpt:wpt@archive"
    suite_gen_rule = "{}@_wpt_suite_gen".format(name)

    if compat_date == "":
        compat_date = "2999-12-31"

    _wpt_suite_gen(
        name = suite_gen_rule,
        test_name = name,
        wpt_archive = wpt_archive_target,
        wpt_path = wpt_directory,
        test_config = test_config_as_js,
        harness = harness,
        autogates = autogates,
        extra_wpt_directories = extra_wpt_directories,
        extra_wpt_files = extra_wpt_files,
        served_wpt_files = served_wpt_files,
        start_server = start_server,
        include_tentative = include_tentative,
        exclude_test_dirs = exclude_test_dirs,
        target_compatible_with = target_compatible_with,
        compat_flags = compat_flags + ["immutable_api_prototypes", "spec_compliant_property_attributes", "pedantic_wpt", "experimental", "nodejs_compat", "unsupported_process_actual_platform"],
    )

    wpt_data_rule = "{}@_wpt_data".format(name)
    native.filegroup(
        name = wpt_data_rule,
        srcs = [suite_gen_rule],
        output_group = "data",
        target_compatible_with = target_compatible_with,
    )

    data = [
        test_config_as_js,  # e.g. "url-test.js"
        harness,  # e.g. wpt/harness/*.ts
        wpt_data_rule,
    ]

    # Every run prints the report and stats that tools/cross/wpt_logs.py collects.
    env = {"GEN_TEST_REPORT": "1", "GEN_TEST_STATS": "1"} | kwargs.pop("env", {})
    if start_server:
        pkg = native.package_name()
        served_rel = "{}/{}".format(pkg, _served_dir_name(name)) if pkg else _served_dir_name(name)
        env = env | {"WPT_DOC_ROOT": served_rel}

    wd_test(
        name = "{}".format(name),
        src = suite_gen_rule,
        args = ["--experimental"],
        sidecar_port_bindings = PORT_BINDINGS if start_server else [],
        sidecar = "//src/wpt:wpt@entrypoint" if start_server else None,
        # The WPT entrypoint is a shell wrapper around upstream wpt.py that reads $HTTP_PORT,
        # $HTTPS_PORT, etc. from the environment, so it can't participate in the report-on-stdout
        # protocol that other sidecars use. Fall back to the preallocate flow.
        sidecar_port_mode = "preallocate",
        compat_date = compat_date,
        generate_all_compat_flags_variant = False,  # Already using future date where possible.
        # Predictable mode enables V8's --expose-gc, which can trigger additional JIT events
        # that produce INFO log lines on stdout. Those lines land after the JSON report/stats
        # blobs emitted by the WPT harness and break tools/cross/wpt_logs.py parsing.
        predictable = False,
        env = env,
        data = data,
        # The harness runs a shard's share of the test units when the target has `shard_count`.
        supports_sharding = True,
        tags = tags,
        target_compatible_with = target_compatible_with,
        **kwargs
    )

### _wpt_suite_gen rule
### (Generates .generated.js, packed WPT file bundle, .wd-test, and optional served tree)
### -------------------------------------------------------------------------------------

def _wpt_suite_gen_impl(ctx):
    python = _exec_python(ctx)
    archive_info = ctx.attr.wpt_archive[WptArchiveInfo]

    js_out = ctx.actions.declare_file("{}-test.generated.js".format(ctx.attr.test_name))
    bundle_out = ctx.actions.declare_file("{}-wpt-files.json".format(ctx.attr.test_name))
    wd_test_out = ctx.actions.declare_file("{}.wd-test".format(ctx.attr.test_name))
    config_file = ctx.actions.declare_file("{}.wpt-gen-config.json".format(ctx.attr.test_name))

    outputs = [js_out, bundle_out, wd_test_out]
    served_dir = None
    if ctx.attr.start_server:
        served_dir = ctx.actions.declare_directory(_served_dir_name(ctx.attr.test_name))
        outputs.append(served_dir)

    harness_modules = []
    for f in ctx.files.harness:
        rel = wd_test_relative_path(wd_test_out, f)
        imp = paths.basename(rel).removesuffix(".js")
        harness_modules.append([imp, rel])

    config_data = {
        "zip": archive_info.zip.path,
        "test_name": ctx.attr.test_name,
        "wpt_path": ctx.attr.wpt_path,
        "test_config_basename": ctx.file.test_config.basename,
        "harness_modules": harness_modules,
        "cacert_rel_path": wd_test_relative_path(wd_test_out, archive_info.cacert),
        "js_out": js_out.path,
        "bundle_out": bundle_out.path,
        "bundle_rel_path": wd_test_relative_path(wd_test_out, bundle_out),
        "wd_test_out": wd_test_out.path,
        "served_dir": served_dir.path if served_dir else "",
        "include_tentative": ctx.attr.include_tentative,
        "exclude_test_dirs": ctx.attr.exclude_test_dirs,
        "extra_wpt_directories": ctx.attr.extra_wpt_directories,
        "extra_wpt_files": ctx.attr.extra_wpt_files,
        "served_wpt_files": ctx.attr.served_wpt_files,
        "autogates": ctx.attr.autogates,
        "compat_flags": ctx.attr.compat_flags,
    }
    ctx.actions.write(
        output = config_file,
        content = json.encode(config_data),
    )

    args = ctx.actions.args()
    args.add(ctx.file._tool)
    args.add("suite")
    args.add("--config", config_file)

    ctx.actions.run(
        executable = python.interpreter,
        arguments = [args],
        inputs = depset(
            [archive_info.zip, config_file, ctx.file._tool],
            transitive = [python.files],
        ),
        outputs = outputs,
        mnemonic = "WptSuiteGen",
        progress_message = "Generating WPT suite %{label}",
    )

    runtime_files = [js_out, bundle_out, archive_info.cacert]
    if served_dir:
        runtime_files.append(served_dir)

    return [
        DefaultInfo(files = depset([wd_test_out])),
        OutputGroupInfo(data = depset(runtime_files)),
    ]

_wpt_suite_gen = rule(
    implementation = _wpt_suite_gen_impl,
    attrs = {
        "test_name": attr.string(mandatory = True),
        "wpt_archive": attr.label(
            providers = [WptArchiveInfo],
            cfg = "exec",
            mandatory = True,
        ),
        "wpt_path": attr.string(mandatory = True),
        "test_config": attr.label(allow_single_file = True, mandatory = True),
        "harness": attr.label(mandatory = True),
        "autogates": attr.string_list(),
        "compat_flags": attr.string_list(),
        "extra_wpt_directories": attr.string_list(),
        "extra_wpt_files": attr.string_list(),
        "served_wpt_files": attr.string_list(),
        "start_server": attr.bool(default = False),
        "include_tentative": attr.bool(default = False),
        "exclude_test_dirs": attr.string_list(default = []),
        "_python": attr.label(
            default = Label("@rules_python//python:current_py_toolchain"),
            cfg = "exec",
        ),
        "_tool": attr.label(
            default = Label("//:build/wpt_tool.py"),
            allow_single_file = True,
        ),
    },
)

### WPT server entrypoint
### ---------------------
### (Extracts patched wptserve runtime once and generates the sidecar launcher script)

WPT_ENTRYPOINT_SCRIPT_TEMPLATE = """#!/bin/bash
set -euo pipefail

# Make /usr/sbin/sysctl visible (Python needs to call it on macOS)
export PATH="$PATH:/usr/sbin"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR{to_repo_root}" && pwd)"
PYTHON="$PWD/{python}"
DOC_ROOT="$REPO_ROOT/$WPT_DOC_ROOT"
# pywebsocket ignores handlers whose realpath is outside ws_doc_root, and Bazel's Linux sandbox
# stages each file as a symlink into the execroot, so give it copies. wptserve needs ws_doc_root
# to exist even for suites without WebSocket handlers.
WS_DOC_ROOT="$(mktemp -d "${{TEST_TMPDIR:-/tmp}}/ws_doc_root.XXXXXX")"
if [[ -d "$DOC_ROOT/websockets/handlers" ]]; then
  cp -RL "$DOC_ROOT/websockets/handlers/." "$WS_DOC_ROOT"
fi

cd "$SCRIPT_DIR/{runtime_dir}"
# -B keeps concurrent wptserve processes from writing __pycache__/*.pyc into the shared tree.
exec "$PYTHON" -B wpt.py serve --no-h2 --config /dev/stdin <<EOF
{{
  "doc_root": "$DOC_ROOT",
  "ws_doc_root": "$WS_DOC_ROOT",
  "server_host": "$SIDECAR_HOSTNAME",
  "check_subdomains": false,
  "ports": {{
    "http": [$HTTP_PORT, $HTTP_PORT_2],
    "https": [$HTTPS_PORT, $HTTPS_PORT_2],
    "http-public": [$HTTP_PUBLIC_PORT],
    "https-public": [$HTTPS_PUBLIC_PORT],
    "http-local": [$HTTP_LOCAL_PORT],
    "https-local": [$HTTPS_LOCAL_PORT],
    "wss": [$WSS_PORT],
    "ws": [$WS_PORT]
  }}
}}
EOF
"""

def _wpt_server_entrypoint_impl(ctx):
    """Extracts wptserve runtime files into a TreeArtifact and creates a sidecar launcher."""
    build_python = _exec_python(ctx)
    runtime_python = ctx.toolchains["@rules_python//python:toolchain_type"].py3_runtime
    archive_info = ctx.attr.wpt_archive[WptArchiveInfo]

    runtime_dir = ctx.actions.declare_directory("{}_runtime".format(ctx.label.name))

    args = ctx.actions.args()
    args.add(ctx.file._tool)
    args.add("serve-runtime")
    args.add("--zip", archive_info.zip)
    args.add("--out-dir", runtime_dir.path)

    ctx.actions.run(
        executable = build_python.interpreter,
        arguments = [args],
        inputs = depset(
            [archive_info.zip, ctx.file._tool],
            transitive = [build_python.files],
        ),
        outputs = [runtime_dir],
        mnemonic = "WptServeRuntime",
        progress_message = "Extracting wptserve runtime %{label}",
    )

    pkg_depth = len(ctx.label.package.split("/")) if ctx.label.package else 0
    to_repo_root = "/.." * pkg_depth

    start_src = ctx.actions.declare_file("{}_start.sh".format(ctx.label.name))
    ctx.actions.write(
        output = start_src,
        is_executable = True,
        content = WPT_ENTRYPOINT_SCRIPT_TEMPLATE.format(
            to_repo_root = to_repo_root,
            python = runtime_python.interpreter.short_path,
            runtime_dir = runtime_dir.basename,
        ),
    )

    return DefaultInfo(
        runfiles = ctx.runfiles(
            files = [start_src, runtime_dir],
            transitive_files = runtime_python.files,
        ),
        executable = start_src,
    )

wpt_server_entrypoint = rule(
    implementation = _wpt_server_entrypoint_impl,
    attrs = {
        "wpt_archive": attr.label(
            providers = [WptArchiveInfo],
            cfg = "exec",
            mandatory = True,
        ),
        "_python": attr.label(
            default = Label("@rules_python//python:current_py_toolchain"),
            cfg = "exec",
        ),
        "_tool": attr.label(
            default = Label("//:build/wpt_tool.py"),
            allow_single_file = True,
        ),
    },
    toolchains = ["@rules_python//python:toolchain_type"],
)

### Path manipulation
### -----------------

def relative_path(from_path, to_path):
    """
    Finds the relative path from from_path to to_path.
    Based on <https://github.com/nodejs/node/blob/0a91e988cfe2a994e60780a4ce001e44812a9ad9/lib/path.js#L1280>
    """

    # The algorithm we got from Node assumes both paths are absolute,
    # so add a slash rather than change all the logic below
    from_path = "/{}".format(from_path)
    to_path = "/{}".format(to_path)

    from_start = 1
    from_end = len(from_path)
    from_len = from_end - from_start
    to_start = 1
    to_len = len(to_path) - to_start

    length = from_len if from_len < to_len else to_len
    last_common_sep = -1

    # Unlike a JS for loop, a Starlark loop variable doesn't advance past the last element, so
    # count matching characters explicitly. i == length means one path is a prefix of the other.
    i = 0
    for _ in range(length):
        from_ch = from_path[from_start + i]
        if from_ch != to_path[to_start + i]:
            break
        elif from_ch == "/":
            last_common_sep = i
        i += 1

    # Compare paths to find the longest common path from root
    if i == length:
        if to_len > length:
            if to_path[to_start + i] == "/":
                # We get here if `from_path` is the exact base path for `to_path`.
                # For example: from='/foo/bar'; to='/foo/bar/baz'
                return to_path[to_start + i + 1:]

            if i == 0:
                # We get here if `from` is the root
                # For example: from='/'; to='/foo'
                return to_path[to_start + i:]
        elif from_len > length:
            if from_path[from_start + i] == "/":
                # We get here if `to` is the exact base path for `from`.
                # For example: from='/foo/bar/baz'; to='/foo/bar'
                last_common_sep = i
            elif i == 0:
                # We get here if `to` is the root.
                # For example: from='/foo/bar'; to='/'
                last_common_sep = 0

    out = ""

    # Generate the relative path based on the path difference between `to`
    # and `from`.
    for i in range(from_start + last_common_sep + 1, from_end + 1):
        if i == from_end or from_path[i] == "/":
            out += ".." if len(out) == 0 else "/.."

    # Lastly, append the rest of the destination (`to`) path that comes after
    # the common path parts.
    return out + to_path[to_start + last_common_sep:]

def wd_test_relative_path(wd_test_file, file):
    """
    Generates a path that can be used in a .wd-test file to refer to another file.

    Paths are relative to the .wd-test file.
    """
    return relative_path(paths.dirname(wd_test_file.short_path), file.short_path)
