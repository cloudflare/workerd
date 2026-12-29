"""The libc++ archive that the Linux toolchains link into every program.

Each toolchain (build/deps/llvm.MODULE.bazel) links @llvm_runtimes//:runtimes, which the toolchain
itself compiles. libcxx_archive breaks that cycle: it builds the archive in a configuration in which
the toolchain's own libcxx_archive is an empty placeholder, which nothing there links, because the
archive's build only compiles and archives.
"""

_BOOTSTRAP = "//build/toolchain:libcxx_bootstrap"

def _bootstrap_transition_impl(_settings, _attr):
    return {_BOOTSTRAP: True}

_bootstrap_transition = transition(
    implementation = _bootstrap_transition_impl,
    inputs = [],
    outputs = [_BOOTSTRAP],
)

def _libcxx_archive_impl(ctx):
    archives = ctx.files.archive
    if not archives:
        placeholder = ctx.actions.declare_file(ctx.label.name + "_placeholder.a")
        ctx.actions.write(placeholder, "!<arch>\n")
        archives = [placeholder]
    return [DefaultInfo(files = depset(archives))]

libcxx_archive = rule(
    implementation = _libcxx_archive_impl,
    doc = "Builds a static library in the bootstrap configuration, or is an empty one there.",
    attrs = {
        "archive": attr.label(
            allow_files = [".a"],
            cfg = _bootstrap_transition,
            doc = "The static library, or None in the bootstrap configuration.",
        ),
    },
)
