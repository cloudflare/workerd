"""Repository rule exposing the host's registered stable Rust toolchain as `host_tools`.

By default, `crate.from_cargo()` uses `@rules_rust`'s `@rust_host_tools`, which downloads and
extracts a second copy of the Rust toolchain at `rules_rust`'s default version solely for
`cargo-bazel` to query `cargo --version` / `rustc --version` (and run `cargo` when repinning).
Pointing `host_tools` here reuses the host's already-fetched stable Rust toolchain instead,
avoiding the duplicate download and extraction on every platform.
"""

load("@rules_rust//rust/platform:triple.bzl", "get_host_triple")

def _rust_host_tools_alias_impl(repository_ctx):
    host_triple = get_host_triple(repository_ctx).str
    target_build = None
    for label, triple in repository_ctx.attr.toolchains.items():
        if triple == host_triple:
            target_build = label
            break
    if target_build == None:
        fail(
            ("Unsupported host triple `{}` for workerd_rust_host_tools; add it to the " +
             "`toolchains` dict in build/deps/rust.MODULE.bazel (configured: {}).").format(
                host_triple,
                ", ".join(sorted(repository_ctx.attr.toolchains.values())),
            ),
        )

    target_root = repository_ctx.path(target_build).dirname
    for entry in target_root.readdir():
        # Symlink only directories (creating junctions on Windows) so this works without
        # Developer Mode / symlink privileges while providing bin/, lib/, and libexec/ to
        # cargo and rustc.
        if entry.basename in ("bin", "lib", "libexec"):
            repository_ctx.symlink(entry, entry.basename)

    repository_ctx.file("BUILD.bazel", 'exports_files(["BUILD.bazel"])\n')
    return repository_ctx.repo_metadata(reproducible = False)

rust_host_tools_alias = repository_rule(
    implementation = _rust_host_tools_alias_impl,
    attrs = {
        "toolchains": attr.label_keyed_string_dict(
            doc = "Mapping from stable Rust tools repo BUILD.bazel label to its host triple.",
            mandatory = True,
        ),
    },
)
