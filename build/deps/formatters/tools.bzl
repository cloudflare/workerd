"""Rule that collects host formatter binaries and writes a JSON manifest."""

def _formatter_tools_impl(ctx):
    tools = {}
    files = []
    for target, name in ctx.attr.tools.items():
        info = target[DefaultInfo]
        exe = info.files_to_run.executable
        if exe == None:
            target_files = info.files.to_list()
            if len(target_files) != 1:
                fail("Tool %r (%s) must provide a single executable file" % (name, target.label))
            exe = target_files[0]
        tools[name] = exe.path
        files.append(exe)

    if ctx.attr.prettier != None:
        prettier_files = ctx.attr.prettier[DefaultInfo].files.to_list()
        files.extend(prettier_files)
        prettier_dirs = [f.path for f in prettier_files if f.short_path == "node_modules/prettier"]
        if len(prettier_dirs) != 1:
            fail(
                "Expected a single node_modules/prettier directory in %s, got %r" % (
                    ctx.attr.prettier.label,
                    [f.short_path for f in prettier_files],
                ),
            )
        tools["prettier"] = prettier_dirs[0] + "/bin/prettier.cjs"

    manifest = ctx.outputs.manifest
    ctx.actions.write(
        output = manifest,
        content = json.encode_indent(
            {
                "manifest": manifest.path,
                "tools": tools,
            },
            indent = "  ",
        ) + "\n",
    )
    all_files = [manifest] + files
    return [DefaultInfo(
        files = depset(all_files),
        runfiles = ctx.runfiles(files = all_files),
    )]

formatter_tools = rule(
    implementation = _formatter_tools_impl,
    attrs = {
        "prettier": attr.label(
            allow_files = True,
            doc = "npm package target providing node_modules/prettier.",
        ),
        "tools": attr.label_keyed_string_dict(
            allow_files = True,
            doc = "Mapping from tool target to its logical name in format.py.",
            mandatory = True,
        ),
    },
    outputs = {"manifest": "%{name}.json"},
)
