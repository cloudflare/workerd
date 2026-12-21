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

def _wpt_path(file):
    """Returns a @wpt root-package File's path within the WPT tree."""
    return file.owner.name

def _wpt_top_tree(wpt_path):
    return "@wpt//:{}@tree".format(wpt_path.split("/", 1)[0])

def _files_under(files, wpt_path):
    prefix = wpt_path + "/"
    matched = [f for f in files if _wpt_path(f).startswith(prefix)]
    if not matched:
        fail("No files found under WPT directory '{}'".format(wpt_path))
    return matched

def _files_by_path(files, paths):
    if not paths:
        return []
    by_name = {_wpt_path(f): f for f in files}
    result = []
    for p in paths:
        if p not in by_name:
            fail("WPT file '{}' not found".format(p))
        result.append(by_name[p])
    return result

def wpt_repository_targets():
    """Declares @wpt targets from a single recursive glob.

    Partitions non-tool files by top-level directory into disjoint filegroups
    (<top>@tree); wpt_test slices any nested subdirectory at analysis time.
    Collects wptserve's own files into :entrypoint in the same pass.
    """
    always_exclude = [
        ".*/**",  # dotfiles
        "_venv*/**",  # virtualenv created at runtime by wpt server
    ]

    by_top = {}
    entrypoint_srcs = []
    for path in native.glob(["**/*"], exclude = always_exclude):
        if "/" not in path:
            if path == "wpt" or path.endswith(".py"):
                entrypoint_srcs.append(path)
            continue
        top = path.split("/", 1)[0]
        if path.endswith("/commands.json"):
            entrypoint_srcs.append(path)
        if top == "tools":
            if (
                path.endswith(".py") or
                path.startswith("tools/certs/") or
                path == "tools/wpt/paths"
            ):
                entrypoint_srcs.append(path)
            continue
        if top not in by_top:
            by_top[top] = []
        by_top[top].append(path)

    for top, srcs in sorted(by_top.items()):
        native.filegroup(
            name = "{}@tree".format(top),
            srcs = srcs,
            visibility = ["//visibility:public"],
        )

    wpt_server_entrypoint(
        name = "entrypoint",
        srcs = entrypoint_srcs,
        visibility = ["//visibility:public"],
    )

    native.exports_files(["tools/certs/cacert.pem"])

### wpt_test macro
### (Invokes wpt_js_test_gen, wpt_wd_test_gen and wd_test to assemble a complete test suite.)
### -----------------------------------------------------------------------------------------

def wpt_test(name, wpt_directory, config, compat_date = "", compat_flags = [], autogates = [], start_server = False, include_tentative = False, extra_wpt_directories = [], extra_wpt_files = [], served_wpt_files = [], exclude_test_dirs = [], tags = [], **kwargs):
    """
    Main entry point.

    1. Generates a workerd test suite in JS. This contains the logic to run
       each WPT test file, applying the relevant test config.
    2. Generates a wd-test file for this test suite. This contains all of the
       paths to modules needed to run the test: generated test suite, test config
       file, WPT test scripts, associated JSON resources.

    wpt_directory is a path within the WPT tree (e.g. "fetch/api").

    extra_wpt_directories lists further WPT directory paths whose JS and JSON files the tests load
    from outside wpt_directory, by absolute path (e.g. `// META: script=/wasm/jsapi/assertions.js`)
    or by a relative path that leaves wpt_directory (e.g.
    `fetch('../../../fetch/data-urls/resources/base64.json')`). They are bound under their
    absolute path.

    extra_wpt_files lists individual WPT resource paths that tests fetch by absolute path (e.g.
    `fetch('/wasm/incrementer.wasm')`). They are bound under that absolute path as data, which the
    harness's fetch() serves when no wptserve sidecar runs.

    served_wpt_files lists WPT file paths outside the test's directories (including cross-suite
    Python handlers, since :entrypoint carries only wpt and tools/) that tests fetch from the
    wptserve sidecar (start_server). Paths are checked at analysis time; omitting a file needed at
    runtime surfaces as a 404 from wptserve.
    """

    js_test_gen_rule = "{}@_wpt_js_test_gen".format(name)
    test_config_as_js = config.removesuffix(".ts") + ".js"
    wpt_tsproject = "//src/wpt:wpt-all@tsproject"
    harness = "//src/wpt:harness@js"
    wpt_cacert = "@wpt//:tools/certs/cacert.pem"
    wpt_tree = _wpt_top_tree(wpt_directory)
    wpt_common = "@wpt//:common@tree"
    wpt_resources = "@wpt//:resources@tree"
    wpt_interfaces = "@wpt//:interfaces@tree"

    seen_trees = {wpt_tree: True}
    extra_wpt_trees = []
    for p in extra_wpt_directories + extra_wpt_files + served_wpt_files:
        tree = _wpt_top_tree(p)
        if tree not in seen_trees:
            seen_trees[tree] = True
            extra_wpt_trees.append(tree)

    if compat_date == "":
        compat_date = "2999-12-31"

    _wpt_js_test_gen(
        name = js_test_gen_rule,
        test_name = name,
        wpt_tree = wpt_tree,
        wpt_path = wpt_directory,
        test_config = test_config_as_js,
        wpt_tsproject = wpt_tsproject,
        include_tentative = include_tentative,
        exclude_test_dirs = exclude_test_dirs,
    )

    wd_test_gen_rule = "{}@_wpt_wd_test_gen".format(name)
    _wpt_wd_test_gen(
        name = wd_test_gen_rule,
        test_name = name,
        wpt_tree = wpt_tree,
        wpt_path = wpt_directory,
        test_config = test_config_as_js,
        test_js_generated = js_test_gen_rule,
        harness = harness,
        autogates = autogates,
        wpt_cacert = wpt_cacert,
        wpt_common = wpt_common,
        wpt_resources = wpt_resources,
        wpt_interfaces = wpt_interfaces,
        extra_wpt_trees = extra_wpt_trees,
        extra_wpt_directories = extra_wpt_directories,
        extra_wpt_files = extra_wpt_files,
        served_wpt_files = served_wpt_files,
        start_server = start_server,
        include_tentative = include_tentative,
        exclude_test_dirs = exclude_test_dirs,
        compat_flags = compat_flags + ["immutable_api_prototypes", "spec_compliant_property_attributes", "pedantic_wpt", "experimental", "nodejs_compat", "unsupported_process_actual_platform"],
    )

    wpt_data_rule = "{}@_wpt_data".format(name)
    native.filegroup(
        name = wpt_data_rule,
        srcs = [wd_test_gen_rule],
        output_group = "data",
    )

    data = [
        test_config_as_js,  # e.g. "url-test.js"
        js_test_gen_rule,  # e.g. "url-test.generated.js",
        harness,  # e.g. wpt/harness/*.ts
        wpt_data_rule,
    ]

    # Every run prints the report and stats that tools/cross/wpt_logs.py collects.
    env = {"GEN_TEST_REPORT": "1", "GEN_TEST_STATS": "1"} | kwargs.pop("env", {})

    wd_test(
        name = "{}".format(name),
        src = wd_test_gen_rule,
        args = ["--experimental"],
        sidecar_port_bindings = PORT_BINDINGS if start_server else [],
        sidecar = "@wpt//:entrypoint" if start_server else None,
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
        **kwargs
    )

### wpt_js_test_gen rule
### (Generates a .js file for each test)
### ------------------------------------

def _wpt_js_test_gen_impl(ctx):
    """
    Generates a workerd test suite in JS.

    This contains the logic to run each WPT test file, applying the relevant test config.
    """

    src = ctx.actions.declare_file("{}-test.generated.js".format(ctx.attr.test_name))
    wpt_path = ctx.attr.wpt_path
    dir_files = _files_under(ctx.files.wpt_tree, wpt_path)

    test_files = [
        file
        for file in dir_files
        if is_test_file(file, ctx.attr.include_tentative) and
           not in_excluded_dir(wpt_path, file, ctx.attr.exclude_test_dirs)
    ]

    ctx.actions.write(
        output = src,
        content = WPT_JS_TEST_TEMPLATE.format(
            test_config = ctx.file.test_config.basename,
            cases = generate_external_cases(wpt_path, test_files),
            all_test_files = generate_external_file_list(wpt_path, test_files),
            test_name = ctx.attr.test_name,
            wpt_path = wpt_path,
        ),
    )

    return DefaultInfo(
        files = depset([src]),
    )

_wpt_js_test_gen = rule(
    implementation = _wpt_js_test_gen_impl,
    attrs = {
        # A string to use as the test name. Used in the wd-test filename and the worker's name
        "test_name": attr.string(),
        # Top-level @wpt filegroup containing wpt_path.
        "wpt_tree": attr.label(),
        # WPT-root-relative directory path (e.g. "fetch/api").
        "wpt_path": attr.string(),
        # A JS file containing the test configuration.
        "test_config": attr.label(allow_single_file = True),
        # Dependency: The ts_project rule that compiles the tests to JS
        "wpt_tsproject": attr.label(),
        # Whether to include tentative test files
        "include_tentative": attr.bool(default = False),
        # Subdirectories of wpt_path whose tests are not run
        "exclude_test_dirs": attr.string_list(default = []),
    },
)

WPT_JS_TEST_TEMPLATE = """// This file is autogenerated by wpt_test.bzl
// DO NOT EDIT.
import {{ env }} from 'cloudflare:workers';
import {{ createRunner }} from 'harness/harness';
import config from '{test_config}';

const allTestFiles = {all_test_files};
const {{ run, printResults }} = createRunner(config, '{test_name}', '{wpt_path}', allTestFiles, env);

{cases}

export const zzz_results = printResults();
"""

def in_excluded_dir(wpt_path, file, excluded_dirs):
    """Whether file is under one of excluded_dirs, given relative to wpt_path."""
    path = module_relative_path(wpt_path, file)
    return any([path.startswith(d + "/") for d in excluded_dirs])

def is_test_file(file, include_tentative = False):
    if not file.path.endswith(".js"):
        # Not JS code, not a test
        return False

    if is_in_resources_directory(file):
        # If it's in a subdirectory named resources/, then it's meant to be included by tests,
        # not to run on its own. This logic still isn't perfect; sometimes resources are dropped
        # into the main directory, and would need to manually be marked as skipAllTests
        return False

    if not include_tentative and (".tentative." in file.path or "/tentative/" in file.path):
        # Tentative tests are for proposed features that are not yet standardized.
        # We skip these to avoid noise from unstable specifications.
        return False

    # Probably an actual test
    return True

def generate_external_cases(wpt_path, files):
    """
    Generate a workerd test case that runs each test file in the WPT module.
    """

    result = []
    for file in files:
        relative_path = module_relative_path(wpt_path, file)
        result.append("export const {} = run('{}');".format(test_case_name(relative_path), relative_path))

    return "\n".join(result)

def generate_external_file_list(wpt_path, files):
    """
    Generate a JS list containing the name of every test file in the WPT module
    """

    return "[{}];".format(", ".join([
        "'{}'".format(module_relative_path(wpt_path, file))
        for file in files
    ]))

### wpt_wd_test_gen rule
### (Generates a .wd-test file for each test)
### -----------------------------------------

def _wpt_wd_test_gen_impl(ctx):
    """
    Generates a wd-test file for this test suite.

    This contains all of the paths to modules needed to run the test: generated test suite, test
    config file, WPT test scripts, associated JSON resources.
    """
    src = ctx.actions.declare_file("{}.wd-test".format(ctx.attr.test_name))
    wpt_path = ctx.attr.wpt_path
    dir_files = _files_under(ctx.files.wpt_tree, wpt_path)
    non_excluded_files = [
        file
        for file in dir_files
        if not in_excluded_dir(wpt_path, file, ctx.attr.exclude_test_dirs)
    ]

    # Only suites with an idlharness test need /interfaces/*.idl bindings.
    # WPT names IDL tests *idlharness*.js; a differently named test loading
    # /resources/idlharness.js would fail loudly in fetch_spec().
    needs_interfaces = any([
        "idlharness" in file.basename
        for file in non_excluded_files
        if is_test_file(file, ctx.attr.include_tentative)
    ])

    binding_results = [
        generate_external_bindings(src, wpt_path, non_excluded_files),
        generate_common_bindings(src, ctx.files.wpt_common),
        generate_resources_bindings(src, ctx.files.wpt_resources),
    ]
    if needs_interfaces:
        binding_results.append(generate_interfaces_bindings(src, ctx.files.wpt_interfaces))

    all_extra_tree_files = ctx.files.wpt_tree + ctx.files.extra_wpt_trees
    extra_dir_all_files = []
    for extra_path in ctx.attr.extra_wpt_directories:
        extra_files = _files_under(all_extra_tree_files, extra_path)
        extra_dir_all_files.extend(extra_files)
        binding_results.append(generate_absolute_bindings(src, extra_files))

    extra_file_objs = _files_by_path(all_extra_tree_files, ctx.attr.extra_wpt_files)
    binding_results.append(generate_extra_file_bindings(src, extra_file_objs))
    served_file_objs = _files_by_path(all_extra_tree_files, ctx.attr.served_wpt_files)

    all_bindings = ",\n".join([b for b, _ in binding_results if b])
    embedded_files = [f for _, files in binding_results for f in files]
    ctx.actions.write(
        output = src,
        content = WPT_WD_TEST_TEMPLATE.format(
            test_name = ctx.attr.test_name,
            test_config = ctx.file.test_config.basename,
            test_js_generated = ctx.file.test_js_generated.basename,
            bindings = all_bindings,
            harness_modules = generate_harness_modules(src, ctx.files.harness),
            wpt_cacert = wd_test_relative_path(src, ctx.file.wpt_cacert),
            autogates = generate_autogates_field(ctx.attr.autogates),
            compat_flags = generate_compat_flags_field(ctx.attr.compat_flags),
        ),
    )

    runtime_files = [ctx.file.wpt_cacert] + embedded_files + served_file_objs
    if ctx.attr.start_server:
        runtime_files.extend(non_excluded_files)
        runtime_files.extend(ctx.files.wpt_common)
        runtime_files.extend(ctx.files.wpt_resources)
        runtime_files.extend(extra_dir_all_files)

    return [
        DefaultInfo(files = depset([src])),
        OutputGroupInfo(data = depset(runtime_files)),
    ]

_wpt_wd_test_gen = rule(
    implementation = _wpt_wd_test_gen_impl,
    attrs = {
        # Subdirectories of wpt_path whose tests and resources are not bound
        "exclude_test_dirs": attr.string_list(default = []),
        # A string to use as the test name. Used in the wd-test filename and the worker's name
        "test_name": attr.string(),
        # Top-level @wpt filegroup containing wpt_path.
        "wpt_tree": attr.label(),
        # WPT-root-relative directory path (e.g. "fetch/api").
        "wpt_path": attr.string(),
        # A JS file containing the test configuration.
        "test_config": attr.label(allow_single_file = True),
        # An auto-generated JS file containing the test logic.
        "test_js_generated": attr.label(allow_single_file = True),
        # Target specifying the files in the WPT test harness
        "harness": attr.label(),
        # Target specifying the location of the WPT CA certificate
        "wpt_cacert": attr.label(allow_single_file = True),
        # Target specifying the WPT common top-level filegroup
        "wpt_common": attr.label(),
        # Target specifying the WPT resources top-level filegroup
        "wpt_resources": attr.label(),
        # Target specifying the WPT interfaces top-level filegroup
        "wpt_interfaces": attr.label(),
        # Additional top-level @wpt filegroups for extra_wpt_* / served_wpt_files.
        "extra_wpt_trees": attr.label_list(),
        # Further WPT directory paths whose JS and JSON files are bound by absolute path
        "extra_wpt_directories": attr.string_list(),
        # Individual WPT resource paths bound as data by absolute path
        "extra_wpt_files": attr.string_list(),
        # Individual WPT file paths served by wptserve
        "served_wpt_files": attr.string_list(),
        # Whether wptserve runs as a sidecar and serves raw files from runfiles
        "start_server": attr.bool(default = False),
        # Whether tentative test files are included
        "include_tentative": attr.bool(default = False),
        # A list of autogates to specify in the generated wd-test file
        "autogates": attr.string_list(),
        # A list of compatibility flags to specify in the generated wd-test file
        "compat_flags": attr.string_list(),
    },
)

WPT_WD_TEST_TEMPLATE = """
using Workerd = import "/workerd/workerd.capnp";
const unitTests :Workerd.Config = (
  services = [
    ( name = "{test_name}",
      worker = (
        modules = [
          (name = "worker", esModule = embed "{test_js_generated}"),
          (name = "{test_config}", esModule = embed "{test_config}"),
          {harness_modules}
        ],
        bindings = [
          (name = "unsafe", unsafeEval = void),
          (name = "SIDECAR_HOSTNAME", fromEnvironment = "SIDECAR_HOSTNAME"),
          (name = "HTTP_PORT", fromEnvironment = "HTTP_PORT"),
          (name = "HTTPS_PORT", fromEnvironment = "HTTPS_PORT"),
          (name = "WS_PORT", fromEnvironment = "WS_PORT"),
          (name = "WSS_PORT", fromEnvironment = "WSS_PORT"),
          (name = "GEN_TEST_CONFIG", fromEnvironment = "GEN_TEST_CONFIG"),
          (name = "GEN_TEST_REPORT", fromEnvironment = "GEN_TEST_REPORT"),
          (name = "GEN_TEST_STATS", fromEnvironment = "GEN_TEST_STATS"),
          (name = "TEST_TOTAL_SHARDS", fromEnvironment = "TEST_TOTAL_SHARDS"),
          (name = "TEST_SHARD_INDEX", fromEnvironment = "TEST_SHARD_INDEX"),
          {bindings}
        ],
        {compat_flags}
      )
    ),
    ( name = "internet",
      network = (
        allow = ["private"],
        tlsOptions = (
          trustedCertificates = [
            embed "{wpt_cacert}"
          ]
        )
      )
    )
  ],
  v8Flags = ["--expose-gc"],
  {autogates}
);"""

def generate_autogates_field(autogates):
    """
    Generates a capnproto fragment listing the specified autogates.
    """

    if not autogates:
        return ""

    autogate_list = ", ".join(['"{}"'.format(autogate) for autogate in autogates])
    return "autogates = [{}],".format(autogate_list)

def generate_compat_flags_field(flags):
    """
    Generates a capnproto fragment listing the specified compatibility flags.
    """

    if not flags:
        return ""

    flag_list = ", ".join(['"{}"'.format(flag) for flag in flags])
    return "compatibilityFlags = [{}],".format(flag_list)

def generate_external_bindings(wd_test_file, wpt_path, files):
    """
    Generates appropriate bindings for each file in the WPT module:

    - JS files: text binding to allow code to be evaluated
    - JSON files: JSON binding to allow test code to fetch resources

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []

    for file in files:
        if file.extension == "js":
            binding_type = "text"
        elif file.extension == "json":
            binding_type = "json"
        else:
            # Unknown binding type, skip for now
            continue

        bound_files.append(file)
        result.append('(name = "{}", {} = embed "{}")'.format(module_relative_path(wpt_path, file), binding_type, wd_test_relative_path(wd_test_file, file)))

    return ",\n".join(result), bound_files

def generate_common_bindings(wd_test_file, files):
    """
    Generates appropriate bindings for each file in the WPT common module.
    Files are prefixed with /common/ path.

    Only JS files are included as some JSON files in common/ contain
    non-standard JSON (e.g., with comments) that would cause parsing errors.

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []

    for file in files:
        if file.extension == "js":
            binding_type = "text"
        else:
            # Skip non-JS files to avoid issues with non-standard JSON
            continue

        bound_files.append(file)
        result.append('(name = "/{}", {} = embed "{}")'.format(_wpt_path(file), binding_type, wd_test_relative_path(wd_test_file, file)))

    return ",\n".join(result), bound_files

def generate_absolute_bindings(wd_test_file, files):
    """
    Generates a binding for each JS and JSON file in a WPT module, named by its absolute path
    within the WPT tree (e.g. /wasm/jsapi/assertions.js).

    - JS files: text binding to allow code to be evaluated
    - JSON files: JSON binding to allow test code to fetch resources

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []

    for file in files:
        if file.extension == "js":
            binding_type = "text"
        elif file.extension == "json":
            binding_type = "json"
        else:
            continue

        bound_files.append(file)
        result.append('(name = "/{}", {} = embed "{}")'.format(_wpt_path(file), binding_type, wd_test_relative_path(wd_test_file, file)))

    return ",\n".join(result), bound_files

def generate_extra_file_bindings(wd_test_file, files):
    """
    Generates a binding for each individual WPT resource file, named by its absolute path within
    the WPT tree (e.g. /wasm/incrementer.wasm), matching what the harness's fetch() serves:
    .wasm as binary data, .json as JSON.

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []

    for file in files:
        if file.extension == "wasm":
            binding_type = "data"
        elif file.extension == "json":
            binding_type = "json"
        else:
            fail("Unsupported extra_wpt_files extension for '{}' (expected .wasm or .json)".format(_wpt_path(file)))
        bound_files.append(file)
        result.append('(name = "/{}", {} = embed "{}")'.format(_wpt_path(file), binding_type, wd_test_relative_path(wd_test_file, file)))

    return ",\n".join(result), bound_files

def generate_resources_bindings(wd_test_file, files):
    """
    Generates appropriate bindings for each file in the WPT resources module.
    Files are prefixed with /resources/ path.

    Only JS files are included. Also adds an alias for /resources/WebIDLParser.js
    which points to /resources/webidl2/lib/webidl2.js (matching the WPT server
    rewrite rule in tools/serve/serve.py).

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []
    webidl2_file = None

    for file in files:
        if file.extension != "js":
            # Skip non-JS files
            continue

        bound_files.append(file)
        wpt_file_path = _wpt_path(file)
        file_path = wd_test_relative_path(wd_test_file, file)
        result.append('(name = "/{}", text = embed "{}")'.format(wpt_file_path, file_path))

        # Track the webidl2.js file for the alias
        if wpt_file_path == "resources/webidl2/lib/webidl2.js":
            webidl2_file = file_path

    # Add the WebIDLParser.js alias (WPT server rewrites this to webidl2/lib/webidl2.js)
    if webidl2_file:
        result.append('(name = "/resources/WebIDLParser.js", text = embed "{}")'.format(webidl2_file))

    return ",\n".join(result), bound_files

def generate_interfaces_bindings(wd_test_file, files):
    """
    Generates appropriate bindings for each file in the WPT interfaces module.
    Files are prefixed with /interfaces/ path.

    Only IDL files are included (*.idl) which are used by idlharness tests.

    Returns (bindings_str, bound_files).
    """

    result = []
    bound_files = []

    for file in files:
        if file.extension != "idl":
            # Skip non-IDL files
            continue

        bound_files.append(file)
        file_path = wd_test_relative_path(wd_test_file, file)
        result.append('(name = "/{}", text = embed "{}")'.format(_wpt_path(file), file_path))

    return ",\n".join(result), bound_files

def generate_harness_modules(wd_test_file, files):
    """
    Generates a module entry for each file in the harness package
    """
    result = []

    for file in files:
        relative_path = wd_test_relative_path(wd_test_file, file)
        import_path = paths.basename(relative_path).removesuffix(".js")
        result.append('(name = "harness/{}", esModule = embed "{}")'.format(import_path, relative_path))

    return ",\n".join(result)

### WPT server entrypoint
### ---------------------
### (Create a single no-args script that starts the WPT server)

WPT_ENTRYPOINT_SCRIPT_TEMPLATE = """
# Make /usr/sbin/sysctl visible (Python needs to call it on macOS)
export PATH="$PATH:/usr/sbin"

cd $(dirname $0)
# -B keeps concurrent wptserve processes from writing __pycache__/*.pyc into the shared tree.
{python} -B wpt.py serve --no-h2 --config /dev/stdin <<EOF
{{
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
    """
    This rule generates a script that starts the wpt server.

    This script is passed as the sidecar to wd_test.
    We generate a script because Bazel doesn't want arguments in this context, and we use a custom
    rule to do so because we want more control over paths and dependencies than with a genrule.
    """
    python = ctx.toolchains["@rules_python//python:toolchain_type"].py3_runtime
    start_src = ctx.actions.declare_file("start.sh")
    ctx.actions.write(
        output = start_src,
        is_executable = True,
        content = WPT_ENTRYPOINT_SCRIPT_TEMPLATE.format(
            python = python.interpreter.short_path,
        ),
    )

    return DefaultInfo(
        runfiles = ctx.runfiles(
            files = [start_src],
            transitive_files = depset(ctx.files.srcs, transitive = [python.files]),
        ),
        executable = start_src,
    )

wpt_server_entrypoint = rule(
    implementation = _wpt_server_entrypoint_impl,
    attrs = {
        # All the Python code that should be visible
        "srcs": attr.label_list(allow_files = True),
    },
    toolchains = ["@rules_python//python:toolchain_type"],
)

### Path manipulation
### -----------------

def module_relative_path(wpt_path, file):
    """
    Return the relative path of a file inside its parent WPT directory.

    For example, within 'dom/abort', the path
    'dom/abort/resources/abort-signal-any-tests.js' would be referred to as
    'resources/abort-signal-any-tests.js'
    """

    return _wpt_path(file).removeprefix(wpt_path + "/")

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

def is_in_resources_directory(file):
    """
    True if a given file is in the resources/ directory of a WPT module.
    """
    immediate_parent = paths.basename(file.dirname)
    return immediate_parent == "resources"

def test_case_name(filename):
    """
    Converts a JS filename to a valid JS identifier for use as a test case name.

    WPT files are named with the convention some-words-with-hyphens.some-suffix.js.
    We would turn this into someWordsWithHyphensSomeSuffix.
    """

    words = (filename
        .removesuffix(".js")
        .replace(".", "-")
        .replace("/", "-")
        .split("-"))

    return words[0] + "".join([word.capitalize() for word in words[1:]])
