load("@bazel_skylib//rules:copy_file.bzl", "copy_file")
load("@bazel_skylib//rules:expand_template.bzl", "expand_template")
load("//:build/python_metadata.bzl", "BUNDLE_VERSION_INFO", "DEFAULT_PYTHON_TEST_FLAGS")
load("//:build/wd_test.bzl", "wd_test")

def _get_enable_flags(python_flag):
    flags = [BUNDLE_VERSION_INFO[python_flag]["enable_flag_name"]]
    if "python_workers" not in flags:
        flags.append("python_workers")
    for key, value in BUNDLE_VERSION_INFO.items():
        # With all-compat-flags variant we might end up accidently using a newer python bundle than
        # intended. To make sure we get the speicific intended version we also need to disable newer
        # python versions.
        if python_flag != key and value["enable_flag_name"] not in ["python_workers", "python_workers_development"]:
            flags.append("no_" + value["enable_flag_name"])
    return flags

def _feature_flags_txt(python_flag, feature_flags):
    flags = _get_enable_flags(python_flag) + feature_flags

    # Deduplicate flag list because passing the same flag multiple times fails with "Compatibility
    # flag specified multiple times".
    flags = list({flag: 1 for flag in flags})
    return ",".join(['"{}"'.format(flag) for flag in flags])

def _select_snapshots_disabled(value, fallback):
    return select({
        "//build/config:python_snapshots_disabled": fallback,
        "//conditions:default": value,
    })

def _get_compatibility_date_flag(python_flag):
    version_info = BUNDLE_VERSION_INFO[python_flag]
    if python_flag != "development":
        return version_info["flag"]

    for name, info in BUNDLE_VERSION_INFO.items():
        if name != "development" and info["pyodide_version"] == version_info["real_pyodide_version"]:
            return info["flag"]
    fail("No released Python bundle matches the development bundle")

def _py_wd_test_helper(
        name,
        src,
        python_flag,
        *,
        make_snapshot,
        use_snapshot,
        create_baseline_snapshot,
        args,
        feature_flags,
        generate_all_autogates_variant,
        data = [],
        **kwargs):
    name_flag = name + "_" + python_flag
    templated_src = name_flag.replace("/", "-") + "@template"
    templated_src = "/".join(src.split("/")[:-1] + [templated_src])
    compatibility_dates_src = name_flag.replace("/", "-") + "@compatibility-dates.capnp"
    compatibility_dates_src = "/".join(src.split("/")[:-1] + [compatibility_dates_src])

    compatibility_dates_rule = name_flag + "@compatibility-dates"
    copy_file(
        name = compatibility_dates_rule,
        src = "//src/pyodide/tests:python-compatibility-dates",
        out = compatibility_dates_src,
    )
    data = data + [":" + compatibility_dates_rule]

    pyodide_version = BUNDLE_VERSION_INFO[python_flag]["real_pyodide_version"]

    load_snapshot = None
    snapshot_data = []
    snapshot_args = []
    snapshot_feature_flags = []
    if use_snapshot == "stacked":
        if create_baseline_snapshot:
            # Start Pyodide from scratch, and save a baseline snapshot rather than a dedicated one.
            use_snapshot = None
        elif pyodide_version == "0.26.0a2":
            # 0.26.0a2 can't stack a snapshot on the baseline one. Creating a snapshot from scratch
            # instead takes over 10 CPU-seconds in debug builds, so its variants just load the
            # baseline snapshot.
            use_snapshot = "baseline"
            make_snapshot = False
        else:
            use_snapshot = "baseline"
            if make_snapshot:
                snapshot_feature_flags.append("python_dedicated_snapshot")
    elif use_snapshot and not make_snapshot:
        # The test exists only to load this specific pre-existing snapshot, so it is meaningless
        # without one.
        if not BUNDLE_VERSION_INFO[python_flag][use_snapshot + "_snapshot"]:
            fail("%s: no %s_snapshot in python_metadata.bzl for version %s (generate it with src/pyodide/scripts/make_snapshots.py)" % (name, use_snapshot, python_flag))
    if use_snapshot:
        version_info = BUNDLE_VERSION_INFO[python_flag]

        snapshot = version_info[use_snapshot + "_snapshot"]
        snapshot_data = ["//src/pyodide/tests:python_snapshots"]
        load_snapshot = "//src/pyodide/tests:" + snapshot if snapshot else None
    if make_snapshot and pyodide_version != "0.26.0a2" and not create_baseline_snapshot:
        snapshot_feature_flags.append("python_dedicated_snapshot")

    # python_external_sdk mostly doesn't work in tests. The interal sdk is
    # frozen, all tests for new sdk are in workers-py.
    if "enable_python_external_sdk" not in feature_flags and "disable_python_external_sdk" not in feature_flags:
        feature_flags = feature_flags + ["disable_python_external_sdk"]

    if load_snapshot and not make_snapshot:
        snapshot_args = ["--python-load-snapshot", "load_snapshot.bin"]

    feature_flags_txt = _feature_flags_txt(python_flag, feature_flags + snapshot_feature_flags)
    no_snapshot_feature_flags_txt = _feature_flags_txt(python_flag, feature_flags)
    compatibility_date_flag = _get_compatibility_date_flag(python_flag)
    compat_date_substitutions = {
        "%PYTHON_COMPAT_DATES_IMPORT": 'using PythonCompatibilityDates = import "%s"' % compatibility_dates_src.rsplit("/", 1)[-1],
        "%COMPAT_DATE": "compatibilityDate = PythonCompatibilityDates.%s" % compatibility_date_flag,
    }

    expand_template(
        name = name_flag + "@rule",
        out = templated_src,
        template = src,
        substitutions = _select_snapshots_disabled(
            compat_date_substitutions | {
                "%PYTHON_FEATURE_FLAGS": feature_flags_txt,
            },
            compat_date_substitutions | {
                "%PYTHON_FEATURE_FLAGS": no_snapshot_feature_flags_txt,
            },
        ),
    )

    # Since we bumped the development flag to point to 0.28.2, it doesn't work on windows CI.
    # TODO: Fix this.
    if python_flag == "development":
        kwargs["target_compatible_with"] = select({
            "@platforms//os:windows": ["@platforms//:incompatible"],
            "//conditions:default": [],
        })

    wd_test(
        src = templated_src,
        name = name_flag,
        args = args + _select_snapshots_disabled(snapshot_args, []),
        python_snapshot_test = _select_snapshots_disabled(make_snapshot, False),
        data = data,
        _configurable_data = _select_snapshots_disabled(snapshot_data, []),
        load_snapshot = _select_snapshots_disabled(load_snapshot, None),
        no_default_compat_date = True,
        # TODO(soon): at the time of disabling these they all passed but because of how slow python
        #             tests are we disabled them for now. We should re-enable them when we have
        #             a better way to run them. Until then a test that covers what an autogate
        #             changes for Python opts in with `generate_all_autogates_variant = True`.
        generate_all_autogates_variant = generate_all_autogates_variant,
        generate_all_compat_flags_variant = False,
        **kwargs
    )

def _snapshot_names(
        name,
        baseline_snapshot = None,
        dedicated_fastapi_snapshot = None,
        dedicated_numpy_vendor_snapshot = None,
        **_kwds):
    if name == "development":
        return []
    return [s for s in [baseline_snapshot, dedicated_fastapi_snapshot, dedicated_numpy_vendor_snapshot] if s]

def _snapshot_file_group():
    # Deduplicate so that a snapshot shared by several versions is only copied once.
    snapshots = {}
    for x in BUNDLE_VERSION_INFO.values():
        for snapshot in _snapshot_names(**x):
            snapshots[snapshot] = 1

    for snapshot in snapshots:
        copy_file(
            name = "pyodide-snapshot-%s@copy" % snapshot,
            src = "@pyodide-snapshot-%s//file" % snapshot,
            out = snapshot,
            visibility = ["//visibility:public"],
        )

    native.filegroup(
        name = "python_snapshots",
        data = [":" + snapshot for snapshot in snapshots],
        visibility = ["//visibility:public"],
    )

def _capnp_bundle(id, **_kwds):
    if id == "dev":
        return
    name = "pyodide_%s.capnp.bin" % id
    copy_file(
        name = name + "@rule",
        src = "@%s//file" % name,
        out = "pyodide-bundle-cache/" + name,
        visibility = ["//visibility:public"],
    )

def _capnp_bundles_file_group():
    # pyodide_dev.capnp.bin represents a custom pyodide version "dev" that is generated
    # at build time using the latest contents of the src/pyodide directory.
    # This is used to run tests to ensure that they are always run against the latest build of
    # the Pyodide bundle.
    copy_file(
        name = "pyodide_dev.capnp.bin@rule",
        src = "//src/pyodide:pyodide.capnp.bin",
        out = "pyodide-bundle-cache/pyodide_dev.capnp.bin",
        visibility = ["//visibility:public"],
    )
    for info in BUNDLE_VERSION_INFO.values():
        _capnp_bundle(**info)

def _capnp_rules():
    return ["//src/pyodide/tests:pyodide_%s.capnp.bin@rule" % info["id"] for info in BUNDLE_VERSION_INFO.values()]

# workerd arguments that make it read Pyodide bundles from the directory that `PYODIDE_BUNDLE_DATA`
# puts in a test's runfiles, rather than download them.
PYODIDE_BUNDLE_ARGS = [
    "--pyodide-bundle-disk-cache-dir",
    "$(location //src/pyodide/tests:pyodide_dev.capnp.bin@rule)/..",
]

PYODIDE_BUNDLE_DATA = _capnp_rules()

def python_test_setup():
    _capnp_bundles_file_group()
    _snapshot_file_group()

def compute_python_flags(python_flags, skip_python_flags):
    if python_flags == "all":
        python_flags = DEFAULT_PYTHON_TEST_FLAGS
    python_flags = [flag for flag in python_flags if flag not in skip_python_flags and flag in BUNDLE_VERSION_INFO]
    return python_flags

def py_wd_test(
        directory = None,
        *,
        src = None,
        data = None,
        name = None,
        python_flags = "all",
        skip_python_flags = [],
        feature_flags = [],
        args = [],
        size = "enormous",
        tags = [],
        make_snapshot = True,
        use_snapshot = "stacked",
        create_baseline_snapshot = False,
        skip_default_data = False,
        generate_all_autogates_variant = False,
        **kwargs):
    """A wd_test of a Python worker for each Pyodide version in `python_flags`.

    Args:
      generate_all_autogates_variant: also generate the @all-autogates variants, which run with
        every autogate on. Python tests are slow, so only tests that cover what an autogate changes
        for Python opt in, such as the arguments a handler is given.
      create_baseline_snapshot: with the default `use_snapshot` and `make_snapshot`, each variant
        starts Pyodide from scratch, creates a baseline snapshot and then restores it, rather than
        stacking a dedicated snapshot on the released baseline snapshot.
    """
    python_flags = compute_python_flags(python_flags, skip_python_flags)
    if data == None:
        data = []
    if directory and not skip_default_data:
        data += native.glob(
            [
                directory + "/**",
            ],
            exclude = ["**/*.wd-test"],
        )
    if src == None:
        src = native.glob([directory + "/*.wd-test"])[0]
    if name == None and directory != None:
        name = directory
    elif name == None:
        name = src.removesuffix(".wd-test")
    data += PYODIDE_BUNDLE_DATA
    args = args + PYODIDE_BUNDLE_ARGS + [
        "--experimental",
        "--python-snapshot-dir",
        ".",
    ]

    # Python tests are extremely slow with coverage instrumentation, skip them
    tags = tags + ["py_wd_test", "python", "no-coverage"]

    for python_flag in python_flags:
        _py_wd_test_helper(
            name,
            src,
            python_flag,
            make_snapshot = make_snapshot,
            use_snapshot = use_snapshot,
            create_baseline_snapshot = create_baseline_snapshot,
            feature_flags = feature_flags,
            generate_all_autogates_variant = generate_all_autogates_variant,
            data = data,
            args = args,
            size = size,
            tags = tags,
            **kwargs
        )
