"""Checks the SSL inputs of a runtime executable's final C++ link."""

_LinkInputs = provider(fields = ["files"])

def _link_inputs_impl(target, ctx):
    binary = target[DefaultInfo].files_to_run.executable
    links = [
        action
        for action in target.actions
        if action.mnemonic == "CppLink" and binary in action.outputs.to_list()
    ]
    if len(links) != 1:
        fail("Expected one final CppLink for {}, found {}".format(ctx.label, len(links)))
    return [_LinkInputs(files = links[0].inputs)]

_link_inputs = aspect(implementation = _link_inputs_impl)

def _ssl_link_check_impl(ctx):
    approved = ctx.attr.crypto.label.repo_name
    static_inputs = {}
    for f in ctx.attr.binary[_LinkInputs].files.to_list():
        name = f.basename.lower()
        shared = name.endswith((".so", ".dylib", ".dll", ".dll.a", ".ifso", ".tbd")) or ".so." in name
        obj = f.extension.lower() in ["o", "obj"]
        if not (shared or obj or f.extension.lower() in ["a", "lo", "lib"]):
            continue
        repo = f.owner.repo_name
        if repo == approved and not shared:
            static_inputs[name] = True
            continue

        # Workerd itself has objects named crypto.pic.o. Only the implementation's objects
        # have a BoringSSL source path. Archives and DSOs can also come from a system SDK.
        # Windows import libraries can have a version suffix (libcrypto-3-x64.lib).
        # The runtime also has unrelated archives such as libcrypto-crc-impl.a.
        stem, dash, suffix = name.split(".")[0].partition("-")
        ssl_library = (not obj and stem in ["libboringssl", "libcrypto", "libssl", "crypto", "ssl"] and
                       (not dash or suffix[:1].isdigit()))
        if shared and ("boringssl" in name or "openssl" in name):
            ssl_library = True
        if (repo == approved or ssl_library or "/third_party/boringssl/" in f.path or
            "boringssl" in repo.split("+") or "openssl" in repo.split("+")):
            fail("{} links {}. SSL must be linked statically from {}.".format(ctx.attr.binary.label, f.path, ctx.attr.crypto.label))
    if not static_inputs:
        fail("{} has no static input from {}".format(ctx.attr.binary.label, ctx.attr.crypto.label))
    for archive in ctx.attr.required_archives:
        if archive not in static_inputs:
            fail("{} is missing {} from {}".format(ctx.attr.binary.label, archive, ctx.attr.crypto.label))
    return []

ssl_link_check = rule(
    implementation = _ssl_link_check_impl,
    attrs = {
        "binary": attr.label(mandatory = True, aspects = [_link_inputs]),
        "crypto": attr.label(mandatory = True),
        "required_archives": attr.string_list(),
    },
)
