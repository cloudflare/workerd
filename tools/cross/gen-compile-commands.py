#!/usr/bin/env python3
#
# Generates compile_commands.json for clangd. Every C++ source file under the given source
# directories gets the same command: the compiler followed by the flags in compile_flags.txt.
# Bazel compiles each file with its own flags, so this is approximate, but it lets clangd enumerate
# the project, which features such as "Find References" need.
#
# It reads compile_flags.txt from the repository root and writes compile_commands.json there. The
# root is the current directory, as for `just compile-commands`, unless --root names another. The
# source directories are arguments so that a repository that contains workerd can run it for its
# own tree too.

import argparse
import json
import os
import platform
import sys
from collections.abc import Iterator
from pathlib import Path

EXTENSIONS = (".c++", ".cc")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate compile_commands.json from compile_flags.txt."
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=Path.cwd(),
        help="repository root, which source files are listed relative to "
        "(default: the current directory)",
    )
    parser.add_argument(
        "--src-dir",
        action="append",
        required=True,
        help="directory to scan for C++ sources, relative to the root or an absolute path "
        "under it; repeatable",
    )
    parser.add_argument(
        "--compiler",
        default="/usr/bin/clang++",
        help="compiler that starts each command (default: %(default)s)",
    )
    parser.add_argument(
        "--rewrite-for-arm64",
        action="store_true",
        help="on arm64 Linux hosts, change x64 and x86_64 in the flags to arm64 and aarch64, "
        "and target aarch64-unknown-linux-gnu",
    )
    return parser.parse_args()


def read_flags(root: Path, rewrite_for_arm64: bool) -> list[str]:
    flags = [
        line for line in (root / "compile_flags.txt").read_text().split("\n") if line
    ]
    if rewrite_for_arm64 and platform.machine() == "aarch64":
        flags = [
            flag.replace("x64", "arm64").replace("x86_64", "aarch64") for flag in flags
        ]
        flags.append("--target=aarch64-unknown-linux-gnu")
    return flags


def find_sources(root: Path, src_dirs: list[str]) -> Iterator[str]:
    for src_dir in src_dirs:
        # Joining keeps an absolute path as it is. Neither is resolved, so that a directory
        # reached through a symlink, such as bazel-bin, is listed by that path.
        path = root / src_dir
        if not path.is_relative_to(root):
            sys.exit(f"--src-dir {src_dir} is not under --root {root}")
        if not path.is_dir():
            print(f"Skipping {src_dir}, which doesn't exist.", file=sys.stderr)
            continue
        for dirpath, _, filenames in os.walk(path):
            for name in filenames:
                if name.endswith(EXTENSIONS):
                    yield str(Path(dirpath, name).relative_to(root))


def main() -> None:
    args = parse_args()
    root = args.root.absolute()
    arguments = [args.compiler, *read_flags(root, args.rewrite_for_arm64)]
    entries = [
        {"directory": str(root), "arguments": arguments, "file": file}
        for file in sorted(find_sources(root, args.src_dir))
    ]
    # Replace the file atomically, so that clangd never reads a partial one.
    out = root / "compile_commands.json"
    tmp = out.with_name(out.name + ".tmp")
    tmp.write_text(json.dumps(entries, indent=2) + "\n")
    tmp.replace(out)
    print(f"Wrote {len(entries)} entries to {out}")


if __name__ == "__main__":
    main()
