"""Files whose clang-tidy checks run as several actions.

clang-tidy runs all of a file's checks in one process, one after the other, so the file takes as
long as its checks take together. On the largest translation units a few checks each take longer
than parsing the file. A file listed here gets an action for each of its groups of checks and one
more for the checks in none of them, and Bazel runs these actions in parallel.

Keys are file paths relative to the repository root. Values are lists of groups, and a group is a
list of check name globs, as in clang-tidy's `Checks`. A check runs in the first group that has a
glob matching it.

Every check that the file's configuration enables still runs exactly once, with the options and
the `NOLINT` handling of a single action: clang_tidy_wrapper.sh lists the enabled checks, and
each action disables, by name, those that another action runs.

Each action parses the file again, and for most files the parse takes longer than any group of
checks, so list a file only if a group takes longer on it than the parse. To see where a file's
time goes, time clang-tidy with one group of checks enabled at a time: `--enable-check-profile`
inflates the checks that match AST nodes and leaves out the static analyzer.

Keep `clang-analyzer-*` in one group. Those checks share one path-sensitive exploration of the
file's functions, which every action that has one of them repeats in full. Keep checks that report
the same finding under two names in one group too: clang-tidy prints such a finding once, with
both names, only if one process runs both checks.
"""

CHECK_SPLITS = {
    # Instantiates the JSG glue of every API type, so each of these groups takes longer on it than
    # parsing it does.
    "src/workerd/server/workerd-api.c++": [
        ["readability-redundant-typename"],
        ["bugprone-use-after-move", "workerd-use-after-move", "clang-analyzer-*"],
    ],
}

def clang_tidy_runs(src, splits = CHECK_SPLITS):
    """Returns the clang-tidy actions to run on a file, as a struct for each.

    A file in `splits` gets an action for each of its groups of checks and one for the checks in
    none of them. clang_tidy_wrapper.sh reads the file's groups and the action's group from the
    environment. Any other file gets a single action, which runs every check.

    Args:
        src: the source File.
        splits: the table of splits: CHECK_SPLITS, or a table that adds to it.

    Returns:
        A list of structs with the fields `src`; `suffix`, which tells the outputs of a file's
        actions apart; `env`, the action's environment; and `checks`, which names the action's
        checks in its progress message.
    """
    groups = splits.get(src.path.removeprefix(src.owner.repo_root + "/"), [])
    if not groups:
        return [struct(src = src, suffix = "", env = {}, checks = "")]
    for group in groups:
        if not group or [glob for glob in group if not glob or "," in glob or ";" in glob]:
            fail(("CHECK_SPLITS: a group of {} is empty, or has a glob that is empty or " +
                  "contains a comma or a semicolon").format(src.path))
    names = [", ".join(group) for group in groups] + ["other checks"]
    return [
        struct(
            src = src,
            suffix = "." + str(index),
            env = {
                "CLANG_TIDY_CHECK_GROUP": str(index),
                "CLANG_TIDY_CHECK_GROUPS": ";".join([",".join(group) for group in groups]),
            },
            checks = " ({})".format(names[index]),
        )
        for index in range(len(names))
    ]
