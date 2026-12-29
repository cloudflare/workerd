"""Downloads the npm packages that a pnpm lockfile pins, so that `pnpm install` needs no network."""

_BUILD = """\
exports_files(["packages.txt"])

filegroup(
    name = "tarballs",
    srcs = glob(["registry/**"]),
    visibility = ["//visibility:public"],
)
"""

def _parse_list(value):
    items = [item.strip() for item in value.removeprefix("[").removesuffix("]").split(",")]
    if [item for item in items if not item.isalnum()]:
        fail("Unsupported platforms, such as negated ones: " + value)
    return items

def _parse_packages(lockfile):
    """Returns a dict of each entry in the lockfile's `packages` section to its one-line fields."""
    packages = {}
    fields = None
    in_packages = False
    for line in lockfile.split("\n"):
        if line and not line.startswith(" "):
            in_packages = line == "packages:"
        elif not in_packages or not line:
            continue
        elif not line.startswith("   "):
            fields = {}
            packages[line.strip().removesuffix(":").strip("'")] = fields
        elif line.startswith("    ") and line[4] != " ":
            key, _, value = line.strip().partition(": ")
            fields[key] = value
    return packages

def _npm_tarballs_impl(rctx):
    platform = {"cpu": rctx.attr.cpu, "libc": "glibc", "os": rctx.attr.os}
    downloads = []
    paths = []
    for package, fields in _parse_packages(rctx.read(rctx.attr.pnpm_lock)).items():
        if [k for k, v in platform.items() if k in fields and v not in _parse_list(fields[k])]:
            continue
        resolution = fields["resolution"]
        if "type: directory" in resolution:
            continue  # In the workspace itself.
        if not resolution.startswith("{integrity: ") or "," in resolution:
            fail("Unsupported resolution of {}: {}".format(package, resolution))

        name, _, version = package.rpartition("@")
        path = "{}/-/{}-{}.tgz".format(name, name.split("/")[-1], version)
        paths.append(path)
        downloads.append(rctx.download(
            url = "https://registry.npmjs.org/" + path,
            output = "registry/" + path,
            integrity = resolution.removeprefix("{integrity: ").removesuffix("}"),
            block = False,
        ))
    if not downloads:
        fail("Found no packages in {}".format(rctx.attr.pnpm_lock))
    for download in downloads:
        download.wait()

    rctx.file("packages.txt", "\n".join(paths) + "\n")
    rctx.file("BUILD.bazel", _BUILD)
    return rctx.repo_metadata(reproducible = True)

npm_tarballs = repository_rule(
    implementation = _npm_tarballs_impl,
    doc = """Downloads the packages in `pnpm_lock` that install on a platform.

The files under registry/ have the paths that npm's registry serves them at, so an HTTP server of
that directory can stand in for it. packages.txt, beside it, lists them.""",
    attrs = {
        "cpu": attr.string(mandatory = True, doc = "As in a package.json's `cpu`."),
        "os": attr.string(mandatory = True, doc = "As in a package.json's `os`."),
        "pnpm_lock": attr.label(mandatory = True, allow_single_file = True),
    },
)
