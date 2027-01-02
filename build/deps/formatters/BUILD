load("@bazel_skylib//rules:native_binary.bzl", "native_binary")
load("@npm//:prettier/package_json.bzl", prettier = "bin")
load("@platforms//host:constraints.bzl", "HOST_CONSTRAINTS")
load(":tools.bzl", "formatter_tools")

config_setting(
    name = "linux_amd64",
    constraint_values = [
        "@platforms//os:linux",
        "@platforms//cpu:x86_64",
    ],
)

config_setting(
    name = "linux_arm64",
    constraint_values = [
        "@platforms//os:linux",
        "@platforms//cpu:arm64",
    ],
)

config_setting(
    name = "darwin_amd64",
    constraint_values = [
        "@platforms//os:macos",
        "@platforms//cpu:x86_64",
    ],
)

config_setting(
    name = "darwin_arm64",
    constraint_values = [
        "@platforms//os:macos",
        "@platforms//cpu:arm64",
    ],
)

config_setting(
    name = "windows_amd64",
    constraint_values = [
        "@platforms//os:windows",
        "@platforms//cpu:x86_64",
    ],
)

native_binary(
    name = "clang-format@rule",
    src = select({
        ":linux_amd64": "@clang-format-linux-amd64//file:file",
        ":linux_arm64": "@clang-format-linux-arm64//file:file",
        ":darwin_arm64": "@clang-format-darwin-arm64//file:file",
        "//conditions:default": "@clang-format-linux-amd64//file:file",
    }),
    out = "clang-format",
    tags = ["manual"],
    visibility = ["//visibility:public"],
)

native_binary(
    name = "ruff@rule",
    src = select({
        ":linux_amd64": "@ruff-linux-amd64//:file",
        ":linux_arm64": "@ruff-linux-arm64//:file",
        ":darwin_arm64": "@ruff-darwin-arm64//:file",
        "//conditions:default": "@ruff-linux-amd64//:file",
    }),
    out = "ruff",
    tags = ["manual"],
    visibility = ["//visibility:public"],
)

native_binary(
    name = "buildifier@rule",
    src = select({
        ":linux_amd64": "@buildifier-linux-amd64//file:file",
        ":linux_arm64": "@buildifier-linux-arm64//file:file",
        ":darwin_amd64": "@buildifier-darwin-amd64//file:file",
        ":darwin_arm64": "@buildifier-darwin-arm64//file:file",
        ":windows_amd64": "@buildifier-windows-amd64//file:file",
        "//conditions:default": "@buildifier-linux-amd64//file:file",
    }),
    out = "buildifier",
    tags = ["manual"],
    visibility = ["//visibility:public"],
)

native_binary(
    name = "rustfmt@rule",
    src = select({
        ":linux_amd64": "@rustfmt-standalone-linux-amd64//:rustfmt",
        ":linux_arm64": "@rustfmt-standalone-linux-arm64//:rustfmt",
        ":darwin_arm64": "@rustfmt-standalone-darwin-arm64//:rustfmt",
        "//conditions:default": "@rustfmt-standalone-linux-amd64//:rustfmt",
    }),
    out = "rustfmt",
    tags = ["manual"],
    visibility = ["//visibility:public"],
)

formatter_tools(
    name = "tools",
    prettier = "@@//:node_modules/prettier",
    tags = ["manual"],
    target_compatible_with = HOST_CONSTRAINTS,
    tools = {
        ":buildifier@rule": "buildifier",
        ":clang-format@rule": "clang-format",
        ":ruff@rule": "ruff",
        ":rustfmt@rule": "rustfmt",
        "@nodejs//:node_bin": "node",
    },
    visibility = ["//visibility:public"],
)

prettier.prettier_binary(
    name = "prettier@rule",
    # Include this js_library and its dependencies in the runfiles (runtime dependencies)
    data = ["//:prettierrc"],
    # Allow the binary to be run outside bazel
    env = {"BAZEL_BINDIR": "."},
    fixed_args = [
        # `require` statements in the config file will be resolved relative to its location
        # Therefore to make it hermetic, prettier must be pointed at the copy of the config file
        # in the runfiles folder rather than the one in the source folder.
        "--config=\"$$JS_BINARY__RUNFILES\"/$(rlocationpath //:prettierrc)",
        "--log-level=warn",
    ],
)
