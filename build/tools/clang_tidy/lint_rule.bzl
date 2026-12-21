"""Linting only what ships.

As a command-line aspect, clang-tidy lints the targets that the command line names: every
library, tool, benchmark and test under a pattern such as `//...`. A rule made by
`clang_tidy_lint_rule` starts instead from the binaries that are released and follows what they
depend on. A file is then linted only if a released binary is built from it, and nothing has to
say which files are tests.

The rule's `roots` carry an aspect that follows the attributes in LINT_DEPENDENCY_ATTRS, in the
configuration of the lint build: a dependency that a `select()` leaves out of that build is not
reached. The aspect lints each target that it reaches, apart from tests and test-only targets, and
returns a ClangTidyInfo made by `collect_markers`. The rule's output groups are the markers that
its roots collected, so building one of them runs the actions.
"""

ClangTidyInfo = provider(
    doc = "What clang-tidy does to a target and to everything that the target depends on.",
    fields = {
        "markers": "Dict from output group to a depset of the marker files that the clang-tidy " +
                   "actions write.",
        "notes": "Depset of strings that the aspect leaves for its lint rule, which fails if a " +
                 "note that it expects is missing.",
    },
)

# The attributes through which a binary reaches the code that it is built from. Tools that only
# run during the build are reached through other attributes, and are not followed.
LINT_DEPENDENCY_ATTRS = [
    "deps",
    "implementation_deps",
    "dynamic_deps",
    # The C++ libraries that a Rust target links.
    "link_deps",
]

def is_test_only(ctx):
    """Returns whether the target that an aspect is visiting is a test or is only for tests."""
    return ctx.rule.kind.endswith("_test") or getattr(ctx.rule.attr, "testonly", False)

def collect_markers(ctx, markers = {}, notes = []):
    """Returns the ClangTidyInfo of the target that an aspect is visiting.

    Args:
        ctx: the aspect's context.
        markers: dict from output group to the marker files of the target's own actions.
        notes: strings for the lint rule; see ClangTidyInfo.

    Returns:
        A ClangTidyInfo with the target's markers and notes and those of its dependencies.
    """
    infos = []
    for attr in LINT_DEPENDENCY_ATTRS:
        value = getattr(ctx.rule.attr, attr, None)
        for dep in (value if type(value) == "list" else [value]):
            if type(dep) == "Target" and ClangTidyInfo in dep:
                infos.append(dep[ClangTidyInfo])
    groups = {group: True for group in markers}
    for info in infos:
        for group in info.markers:
            groups[group] = True
    return ClangTidyInfo(
        markers = {
            group: depset(
                markers.get(group, []),
                transitive = [info.markers[group] for info in infos if group in info.markers],
            )
            for group in groups
        },
        notes = depset(notes, transitive = [info.notes for info in infos]),
    )

def clang_tidy_lint_rule(aspect, expected_notes = [], missing_notes_message = "{}"):
    """Returns a rule that runs clang-tidy on what its `roots` are built from.

    Args:
        aspect: an aspect that follows LINT_DEPENDENCY_ATTRS and returns a ClangTidyInfo.
        expected_notes: notes that some target has to leave; see ClangTidyInfo.
        missing_notes_message: the error for missing notes, with `{}` where they are listed.

    Returns:
        The rule. Its output groups are those of the ClangTidyInfo that the roots return.
    """

    def _clang_tidy_lint_impl(ctx):
        infos = [root[ClangTidyInfo] for root in ctx.attr.roots]
        notes = {note: True for info in infos for note in info.notes.to_list()}
        missing = [note for note in expected_notes if note not in notes]
        if missing:
            fail(missing_notes_message.format(", ".join(missing)))
        groups = {}
        for info in infos:
            for group, files in info.markers.items():
                groups.setdefault(group, []).append(files)
        return [OutputGroupInfo(**{
            group: depset(transitive = files)
            for group, files in groups.items()
        })]

    return rule(
        implementation = _clang_tidy_lint_impl,
        doc = "Runs clang-tidy on the code that the binaries in `roots` are built from. " +
              "Build its output groups, such as clang_tidy_checks, to run it.",
        attrs = {
            "roots": attr.label_list(
                aspects = [aspect],
                mandatory = True,
                doc = "The binaries that are released.",
            ),
        },
    )
