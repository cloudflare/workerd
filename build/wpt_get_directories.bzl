def wpt_module_inputs():
    """Groups WPT files by directory for wpt_module.

    Returns:
        A sorted list of (directory, files) pairs, including nested files.
    """
    always_exclude = [
        ".*/**",  # dotfiles
        "tools/**",  # backend
        "_venv*/**",  # virtualenv created at runtime by wpt server
    ]

    # Sibling files share the same ancestor modules. Cache their source lists
    # and append in glob order so each module's files stay sorted.
    srcs_by_dir = {}
    ancestors = {}
    for path in native.glob(["**/*"], exclude = always_exclude):
        parent = path.rpartition("/")[0]
        if parent not in ancestors:
            parts = path.split("/")
            ancestors[parent] = [
                srcs_by_dir.setdefault("/".join(parts[:i]), [])
                for i in range(1, len(parts))
            ]
        for srcs in ancestors[parent]:
            srcs.append(path)

    return sorted(srcs_by_dir.items())
