"""Fast single-Xcode repository rule for macOS.

Bazel's default `@local_config_xcode` compiles `xcode_locator.m`, enumerates every Xcode
installation on the machine via LaunchServices, and runs `xcrun xcodebuild -version -sdk`
serially for each one. On machines with several Xcode versions installed, this takes tens of
seconds even though the build only uses the active Xcode selected by `DEVELOPER_DIR` or
`xcode-select`.

This rule probes only the active Xcode installation (`xcrun xcodebuild -version` and
`xcrun --sdk macosx --show-sdk-version`) and emits matching `xcode_version` and `xcode_config`
targets, or a stub `xcode_config` when only Command Line Tools are active.
"""

_OSX_EXECUTE_TIMEOUT = 600

_VERSION_CONFIG_STUB = """\
load("@apple_support//xcode:xcode_config.bzl", "xcode_config")

package(default_visibility = ["//visibility:public"])

xcode_config(name = "host_xcodes")
"""

def _one_line(text):
    return " ".join([line.strip() for line in text.splitlines() if line.strip()])

def _extract_line_value(text, prefix):
    idx = text.find(prefix)
    if idx < 0:
        return ""
    start = idx + len(prefix)
    end = text.find("\n", start)
    if end < 0:
        end = len(text)
    return text[start:end].strip()

def _expand_version(short_version):
    parts = short_version.split(".")
    if len(parts) == 1:
        return short_version + ".0.0"
    if len(parts) == 2:
        return short_version + ".0"
    return short_version

def _build_aliases(expanded, full_version, build_version):
    aliases = []
    parts = expanded.split(".")
    for i in range(1, len(parts) + 1):
        alias = ".".join(parts[:i])
        if alias != full_version and alias not in aliases:
            aliases.append(alias)
    if build_version and build_version != full_version and build_version not in aliases:
        aliases.append(build_version)
    return aliases

def _darwin_build_file(repository_ctx):
    env = repository_ctx.os.environ
    timeout = int(env["BAZEL_OSX_EXECUTE_TIMEOUT"]) if "BAZEL_OSX_EXECUTE_TIMEOUT" in env else _OSX_EXECUTE_TIMEOUT

    env_prefix = ["env", "-i"]
    developer_dir = env.get("DEVELOPER_DIR", "")
    if developer_dir:
        env_prefix.append("DEVELOPER_DIR=" + developer_dir)

    repository_ctx.report_progress("Fetching the active Xcode version")
    xcodebuild_result = repository_ctx.execute(
        env_prefix + ["xcrun", "xcodebuild", "-version"],
        timeout = timeout,
    )
    if xcodebuild_result.return_code != 0:
        # Command Line Tools only (no Xcode.app) is expected and selects the stub xcode_config;
        # warn on any other failure (such as an unaccepted license) so the fallback isn't silent.
        if "command line tools" not in xcodebuild_result.stderr.lower():
            # buildifier: disable=print
            print(
                ("WARNING: active_xcode: `xcrun xcodebuild -version` failed (rc={code}): {err}; " +
                 "falling back to CLT stub (re-probe with `bazel fetch --configure --force`).").format(
                    code = xcodebuild_result.return_code,
                    err = _one_line(xcodebuild_result.stderr),
                ),
            )
        return _VERSION_CONFIG_STUB

    short_version = _extract_line_value(xcodebuild_result.stdout, "Xcode ")
    if not short_version:
        # buildifier: disable=print
        print(
            ("WARNING: active_xcode: `xcrun xcodebuild -version` produced no Xcode version " +
             "(stdout: {}); falling back to stub xcode_config.").format(
                _one_line(xcodebuild_result.stdout),
            ),
        )
        return _VERSION_CONFIG_STUB
    build_version = _extract_line_value(xcodebuild_result.stdout, "Build version ")

    expanded = _expand_version(short_version)
    full_version = "{}.{}".format(expanded, build_version) if build_version else expanded
    aliases = _build_aliases(expanded, full_version, build_version)

    repository_ctx.report_progress("Fetching macOS SDK version for Xcode " + short_version)
    sdk_result = repository_ctx.execute(
        env_prefix + ["xcrun", "--sdk", "macosx", "--show-sdk-version"],
        timeout = timeout,
    )
    macos_sdk_version = sdk_result.stdout.strip() if sdk_result.return_code == 0 else ""
    if not macos_sdk_version:
        fallback_sdk = repository_ctx.execute(
            env_prefix + ["xcrun", "xcodebuild", "-version", "-sdk", "macosx", "SDKVersion"],
            timeout = timeout,
        )
        if fallback_sdk.return_code == 0:
            macos_sdk_version = fallback_sdk.stdout.strip()
        if not macos_sdk_version:
            # buildifier: disable=print
            print(
                ("WARNING: active_xcode: failed to detect macOS SDK version " +
                 "(xcrun rc={rc1}: {err1}; xcodebuild rc={rc2}: {err2}).").format(
                    rc1 = sdk_result.return_code,
                    err1 = _one_line(sdk_result.stderr),
                    rc2 = fallback_sdk.return_code,
                    err2 = _one_line(fallback_sdk.stderr),
                ),
            )

    lines = [
        'load("@apple_support//xcode:xcode_config.bzl", "xcode_config")',
        'load("@apple_support//xcode:xcode_version.bzl", "xcode_version")',
        "",
        'package(default_visibility = ["//visibility:public"])',
        "",
        "xcode_version(",
        '    name = "active_xcode",',
    ]
    if aliases:
        lines.append("    aliases = [{}],".format(", ".join(['"' + a + '"' for a in aliases])))
    if macos_sdk_version:
        lines.append('    default_macos_sdk_version = "{}",'.format(macos_sdk_version))
    lines.extend([
        '    version = "{}",'.format(full_version),
        ")",
        "",
        "xcode_config(",
        '    name = "host_xcodes",',
        '    default = ":active_xcode",',
        '    versions = [":active_xcode"],',
        ")",
        "",
    ])
    return "\n".join(lines)

def _active_xcode_impl(repository_ctx):
    if repository_ctx.os.name.startswith("mac os"):
        build_contents = _darwin_build_file(repository_ctx)
    else:
        build_contents = _VERSION_CONFIG_STUB
    repository_ctx.file("BUILD.bazel", build_contents)
    return repository_ctx.repo_metadata(reproducible = False)

active_xcode = repository_rule(
    implementation = _active_xcode_impl,
    configure = True,
    environ = [
        "BAZEL_OSX_EXECUTE_TIMEOUT",
        "DEVELOPER_DIR",
    ],
)
