"""Aspect that emits CppCompileHeader actions for the targets it is applied to.

Request the `parsed_headers` output group to parse each target's headers (plus whatever generates
their inputs) without compiling or linking anything else and without setting
`--features=parse_headers` globally. Because it only enables an aspect and output group rather than
BuildOptions, toggling `--config=parse_headers` preserves Bazel's analysis cache.

The aspect does not propagate, so only headers owned by the requested targets are parsed, and
`--process_headers_in_dependencies` is not needed.
"""

load("@bazel_skylib//lib:paths.bzl", "paths")
load("@rules_cc//cc:find_cc_toolchain.bzl", "find_cc_toolchain")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

# Matches Bazel's CppFileTypes.CPP_HEADER extensions parsed by cc_library/cc_binary/cc_test.
_HEADER_EXTENSIONS = (
    ".h",
    ".hh",
    ".hpp",
    ".ipp",
    ".hxx",
    ".h++",
    ".inc",
    ".inl",
    ".tlh",
    ".tli",
    ".H",
    ".tcc",
)

def _is_header(file):
    return file.basename.endswith(_HEADER_EXTENSIONS)

def _expand_opts(ctx, attr_name, flags, tokenize):
    result = []
    for flag in flags:
        expanded = ctx.expand_make_variables(attr_name, ctx.expand_location(flag), {})
        if tokenize:
            result.extend(ctx.tokenize(expanded))
        else:
            result.append(expanded)
    return result

def _expand_defines(ctx, attr_name, defines):
    result = []
    for define in defines:
        expanded = ctx.expand_make_variables(attr_name, ctx.expand_location(define), {})
        tokens = ctx.tokenize(expanded)
        result.append(tokens[0] if len(tokens) == 1 else expanded)
    return result

def _resolve_includes(ctx, includes):
    if not includes:
        return []
    pkg_dir = (
        paths.join(ctx.label.workspace_root, ctx.label.package) if ctx.label.workspace_root else ctx.label.package
    )
    result = []
    for inc in includes:
        expanded = ctx.expand_make_variables("includes", inc, {})
        rel = paths.normalize(paths.join(pkg_dir, expanded) if pkg_dir else expanded)
        result.append(rel)
        if ctx.bin_dir.path:
            result.append(paths.normalize(paths.join(ctx.bin_dir.path, rel)))
    return result

def _parse_headers_aspect_impl(target, ctx):
    if ctx.rule.kind not in ("cc_library", "cc_binary", "cc_test"):
        return []

    rule_features = getattr(ctx.rule.attr, "features", [])
    if "-parse_headers" in rule_features or "parse_headers" in ctx.disabled_features:
        return []

    public_hdrs = [f for f in getattr(ctx.rule.files, "hdrs", []) if _is_header(f)]
    private_hdrs = [f for f in getattr(ctx.rule.files, "srcs", []) if _is_header(f)]
    if not public_hdrs and not private_hdrs:
        return []

    cc_toolchain = find_cc_toolchain(ctx)
    requested_features = list(ctx.features) + [
        f
        for f in rule_features
        if not f.startswith("-")
    ] + ["parse_headers"]
    unsupported_features = list(ctx.disabled_features) + [
        f[1:]
        for f in rule_features
        if f.startswith("-")
    ]
    feature_configuration = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = cc_toolchain,
        requested_features = requested_features,
        unsupported_features = unsupported_features,
    )
    if not cc_common.is_enabled(
        feature_configuration = feature_configuration,
        feature_name = "parse_headers",
    ):
        return []

    if CcInfo in target:
        compilation_contexts = [target[CcInfo].compilation_context] + [
            dep[CcInfo].compilation_context
            for dep in getattr(ctx.rule.attr, "implementation_deps", [])
            if CcInfo in dep
        ]
        defines = []
        local_defines = target[CcInfo].compilation_context.local_defines.to_list()
        includes = []
    else:
        compilation_contexts = [
            dep[CcInfo].compilation_context
            for dep in getattr(ctx.rule.attr, "deps", [])
            if CcInfo in dep
        ]
        defines = _expand_defines(ctx, "defines", getattr(ctx.rule.attr, "defines", []))
        local_defines = _expand_defines(
            ctx,
            "local_defines",
            getattr(ctx.rule.attr, "local_defines", []),
        )
        includes = _resolve_includes(ctx, getattr(ctx.rule.attr, "includes", []))

    tokenize = not cc_common.is_enabled(
        feature_configuration = feature_configuration,
        feature_name = "no_copts_tokenization",
    )
    (_compilation_context, compilation_outputs) = cc_common.compile(
        name = ctx.label.name + ".parse_headers",
        actions = ctx.actions,
        feature_configuration = feature_configuration,
        cc_toolchain = cc_toolchain,
        srcs = [],
        public_hdrs = public_hdrs,
        private_hdrs = private_hdrs,
        defines = defines,
        local_defines = local_defines,
        includes = includes,
        user_compile_flags = _expand_opts(ctx, "copts", getattr(ctx.rule.attr, "copts", []), tokenize),
        conly_flags = _expand_opts(ctx, "conlyopts", getattr(ctx.rule.attr, "conlyopts", []), tokenize),
        cxx_flags = _expand_opts(ctx, "cxxopts", getattr(ctx.rule.attr, "cxxopts", []), tokenize),
        compilation_contexts = compilation_contexts,
        additional_inputs = getattr(ctx.rule.files, "additional_compiler_inputs", []),
    )

    return [OutputGroupInfo(parsed_headers = depset(compilation_outputs._header_tokens))]

parse_headers_aspect = aspect(
    implementation = _parse_headers_aspect_impl,
    fragments = ["cpp"],
    toolchains = ["@bazel_tools//tools/cpp:toolchain_type"],
)
