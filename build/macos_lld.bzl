"""Downloads hermetic-llvm's minimal macOS distribution and keeps only ld64.lld.

hermetic-llvm packages the LLVM tools into a single multicall binary (bin/llvm) in a
~36 MiB .tar.zst archive. Moving bin/llvm to bin/ld64.lld selects the Mach-O linker
driver via argv[0], yields a single self-contained Mach-O executable (linking only
against macOS system frameworks/dylibs) with no symlink indirection in the linker
sandbox, and drops the rest of the archive from disk.
"""

def _macos_lld_impl(rctx):
    if rctx.os.arch in ("aarch64", "arm64"):
        urls = rctx.attr.arm64_urls
        sha256 = rctx.attr.arm64_sha256
    elif rctx.os.arch in ("amd64", "x86_64"):
        urls = rctx.attr.amd64_urls
        sha256 = rctx.attr.amd64_sha256
    else:
        fail("Unsupported macOS architecture for ld64.lld: " + rctx.os.arch)

    rctx.download_and_extract(
        url = urls,
        sha256 = sha256,
        output = "archive",
    )
    llvm_bin = rctx.path("archive/bin/llvm")
    if not llvm_bin.exists:
        fail("Expected archive/bin/llvm in hermetic-llvm macOS archive")

    mkdir_res = rctx.execute(["mkdir", "-p", "bin"])
    if mkdir_res.return_code != 0:
        fail("Failed to create bin directory: " + mkdir_res.stderr)

    # LLVM's multicall driver dispatches on argv[0], so naming the binary ld64.lld selects
    # the Mach-O lld driver.
    mv_res = rctx.execute(["mv", "archive/bin/llvm", "bin/ld64.lld"])
    if mv_res.return_code != 0:
        fail("Failed to move bin/llvm to bin/ld64.lld: " + mv_res.stderr)

    rctx.delete("archive")

    rctx.file(
        "BUILD.bazel",
        'exports_files(["bin/ld64.lld"])\n',
    )

    # Host rctx.os.arch selects the downloaded binary, so mark non-reproducible to prevent
    # cross-arch collisions in a shared repository contents cache.
    return rctx.repo_metadata(reproducible = False)

macos_lld = repository_rule(
    implementation = _macos_lld_impl,
    attrs = {
        "amd64_sha256": attr.string(mandatory = True),
        "amd64_urls": attr.string_list(mandatory = True),
        "arm64_sha256": attr.string(mandatory = True),
        "arm64_urls": attr.string_list(mandatory = True),
    },
)
