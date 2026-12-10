#!/usr/bin/env python3
from __future__ import annotations

import json
import logging
import os
import shutil
import subprocess
from argparse import ArgumentParser, Namespace
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from sys import exit
from typing import Callable, Optional

# This file is symlinked into the internal repo as tools/format.py, so the root may be two levels up
# or three.
ROOT = Path(__file__).parents[1]
if not (ROOT / ".git").exists():
    ROOT = ROOT.parent
BAZEL_BIN = ROOT / "bazel-bin"

# Git hooks export repo-local variables that override git discovery in any repository Bazel
# inspects during workspace status or repository rules.
_GIT_LOCAL_ENV_VARS = frozenset(
    {
        "GIT_DIR",
        "GIT_WORK_TREE",
        "GIT_INDEX_FILE",
        "GIT_COMMON_DIR",
        "GIT_OBJECT_DIRECTORY",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES",
        "GIT_PREFIX",
        "GIT_SUPER_PREFIX",
    }
)


def _bazel_env() -> dict[str, str]:
    """Return the process environment without repo-local Git hook variables."""
    return {k: v for k, v in os.environ.items() if k not in _GIT_LOCAL_ENV_VARS}


def parse_args() -> Namespace:
    parser = ArgumentParser()
    parser.add_argument(
        "--check",
        help="only check for files requiring formatting; don't actually format them",
        action="store_true",
        default=False,
    )
    subparsers = parser.add_subparsers(dest="subcommand")
    git_parser = subparsers.add_parser(
        "git", help="Apply format to changes tracked by git"
    )
    git_parser.add_argument(
        "--source",
        help=(
            "consider files modified in the specified commit-ish; "
            "if not specified, defaults to all changes in the working directory"
        ),
        type=str,
        required=False,
        default=None,
    )
    git_parser.add_argument(
        "--target",
        help="consider files modified since the specified commit-ish; defaults to HEAD",
        type=str,
        required=False,
        default="HEAD",
    )
    git_parser.add_argument(
        "--staged",
        help="consider files with staged modifications only",
        action="store_true",
        default=False,
    )
    files_parser = subparsers.add_parser("files")
    files_parser.add_argument("files", nargs="*")

    options = parser.parse_args()
    if options.subcommand == "git":
        options.files = []
    elif options.subcommand is None:
        options.files = []
    if (
        options.subcommand == "git"
        and options.staged
        and (options.source is not None or options.target != "HEAD")
    ):
        logging.error(
            "--staged cannot be used with --source or --target; "
            "use --staged with --source=HEAD"
        )
        exit(1)
    return options


def filter_files_by_globs(
    files: list[Path], dir_path: Path, globs: tuple[str, ...], excludes: tuple[str, ...]
) -> list[Path]:
    return [
        file
        for file in files
        if file.is_relative_to(dir_path)
        and matches_any_glob(globs, file)
        and not relative_to_any(excludes, file)
    ]


def relative_to_any(excludes: tuple[str, ...], file: Path) -> bool:
    return any(file.is_relative_to(exclude) for exclude in excludes)


def matches_any_glob(globs: tuple[str, ...], file: Path) -> bool:
    return any(file.match(glob) for glob in globs)


def _formatter_path(name: str) -> Path:
    """Locate a formatter in either the edgeworker or standalone workerd build."""
    if name == "prettier":
        return BAZEL_BIN / "node_modules/prettier/bin/prettier.cjs"

    tool_suffix = Path("build/deps/formatters") / name
    internal_tool_path = BAZEL_BIN / "external/+local_repository+workerd" / tool_suffix
    if internal_tool_path.exists():
        return internal_tool_path
    return BAZEL_BIN / tool_suffix


def _prepare_formatters(names: set[str], verify_version: bool) -> None:
    """Materialize required tools together, before starting formatter subprocesses."""
    if not names or (
        not verify_version and all(_formatter_path(name).is_file() for name in names)
    ):
        return

    # Build all needed tools: Bazel may repoint bazel-bin to a different configuration.
    targets = [
        "//:node_modules/prettier"
        if name == "prettier"
        else f"@workerd//build/deps/formatters:{name}@rule"
        for name in sorted(names)
    ]
    # The formatters run locally even when bazelflare leaves build outputs remote by default.
    subprocess.run(
        ["bazel", "build", "--remote_download_toplevel", *targets],
        cwd=ROOT,
        env=_bazel_env(),
        check=True,
    )
    for name in sorted(names):
        path = _formatter_path(name)
        if not path.is_file():
            raise FileNotFoundError(f"Formatter {name} is missing: {path}")


def run_bazel_tool(tool_name: str, args: list[str]) -> subprocess.CompletedProcess:
    """Run a prepared native formatter with paths relative to the workspace."""
    return subprocess.run([_formatter_path(tool_name), *args], cwd=ROOT)


def _run_parallel(
    run_fn: Callable, files: list[Path], cmd: list, max_workers: int = 16
) -> bool:
    """Split files across parallel invocations of run_fn(cmd + chunk)."""
    n_workers = min(os.cpu_count() or 1, len(files), max_workers)
    if n_workers <= 1:
        return run_fn(cmd + files).returncode == 0

    chunks = [files[i::n_workers] for i in range(n_workers)]
    with ThreadPoolExecutor(max_workers=n_workers) as pool:
        results = list(pool.map(lambda chunk: run_fn(cmd + chunk), chunks))
    return all(r.returncode == 0 for r in results)


def clang_format(files: list[Path], check: bool = False) -> bool:
    cmd = ["--dry-run", "--Werror"] if check else ["-i"]
    tool = _formatter_path("clang-format")
    return _run_parallel(
        lambda args: subprocess.run([tool, *args], cwd=ROOT), files, cmd
    )


def node() -> str:
    """node from PATH, else Bazel's, as an embedder's CI may have none."""
    if path := shutil.which("node"):
        return path

    def bazel(*args: str) -> str:
        return subprocess.check_output(
            ["bazel", *args], cwd=ROOT, env=_bazel_env(), encoding="utf-8"
        ).strip()

    file = bazel("cquery", "--output=files", "@nodejs//:node_bin")
    return str(Path(bazel("info", "output_base")) / file)


def prettier(files: list[Path], check: bool = False) -> bool:
    mode = "--check" if check else "--write"
    cmd = [node(), _formatter_path("prettier"), "--log-level=warn", mode]
    return _run_parallel(
        lambda args: subprocess.run(args, cwd=ROOT), files, cmd, max_workers=8
    )


def buildifier(files: list[Path], check: bool = False) -> bool:
    cmd = ["--mode=check" if check else "--mode=fix"]
    result = run_bazel_tool("buildifier", cmd + files)
    return result.returncode == 0


def rustfmt(files: list[Path], check: bool = False) -> bool:
    if not files:
        return True
    cmd = ["--edition", "2024"]
    if check:
        cmd.append("--check")
    result = run_bazel_tool("rustfmt", cmd + files)
    return result.returncode == 0


def ruff(files: list[Path], check: bool = False) -> bool:
    if not files:
        return True

    cmd = ["check"]
    if not check:
        cmd.append("--fix")
    result1 = run_bazel_tool("ruff", cmd + files)

    # format
    cmd = ["format"]
    if check:
        cmd.append("--diff")

    result2 = run_bazel_tool("ruff", cmd + files)
    return result1.returncode == 0 and result2.returncode == 0


def git_get_modified_files(
    target: str, source: Optional[str], staged: bool
) -> list[Path]:
    if staged:
        files_in_diff = subprocess.check_output(
            ["git", "diff", "--diff-filter=d", "--name-only", "--relative", "--cached"],
            encoding="utf-8",
            cwd=ROOT,
        ).splitlines()
        return [Path(file) for file in files_in_diff]
    else:
        merge_base = subprocess.check_output(
            ["git", "merge-base", target, source or "HEAD"],
            encoding="utf-8",
            cwd=ROOT,
        ).strip()
        files_in_diff = subprocess.check_output(
            ["git", "diff", "--diff-filter=d", "--name-only", "--relative", merge_base]
            + ([source] if source else []),
            encoding="utf-8",
            cwd=ROOT,
        ).splitlines()
        return [Path(file) for file in files_in_diff]


def git_get_all_files() -> list[Path]:
    files = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard"],
        encoding="utf-8",
        cwd=ROOT,
    ).splitlines()
    # The index can list files the worktree no longer has.
    return [Path(file) for file in files if (ROOT / file).exists()]


@dataclass
class FormatConfig:
    directory: str
    globs: tuple[str, ...]
    formatter: str
    excludes: tuple[str, ...] = ()


FORMATTERS = {
    "clang-format": clang_format,
    "prettier": prettier,
    "ruff": ruff,
    "buildifier": buildifier,
    "rustfmt": rustfmt,
}


def format(config: FormatConfig, files: list[Path], check: bool) -> tuple[bool, str]:
    matching_files = filter_files_by_globs(
        files, Path(config.directory), config.globs, config.excludes
    )

    if not matching_files:
        return (
            True,
            f"No matching files for {config.directory} ({', '.join(config.globs)})",
        )

    result = FORMATTERS[config.formatter](matching_files, check)
    message = (
        f"{len(matching_files)} files in {config.directory} ({', '.join(config.globs)})"
    )
    return (
        result,
        f"{'Checked' if check else 'Formatted'} {message}",
    )


def main() -> None:
    options = parse_args()

    if options.files:
        files = [Path(file) for file in options.files]
    elif options.subcommand == "git":
        files = git_get_modified_files(options.target, options.source, options.staged)
    else:
        files = git_get_all_files()

    with (Path(__file__).parent / "format.json").open() as fp:
        configs = json.load(fp, object_hook=lambda o: FormatConfig(**o))

    needed_formatters = {
        config.formatter
        for config in configs
        if filter_files_by_globs(
            files, Path(config.directory), config.globs, config.excludes
        )
    }
    # Explicit formatting commands pick up tool version changes; hooks reuse tools already on disk.
    try:
        _prepare_formatters(
            needed_formatters, verify_version=options.subcommand != "git"
        )
    except (OSError, subprocess.CalledProcessError):
        logging.exception("Formatter setup failed")
        exit(2)

    all_ok = True

    with ThreadPoolExecutor() as executor:
        future_to_config = {
            executor.submit(format, config, files, options.check): config
            for config in configs
        }
        for future in as_completed(future_to_config):
            config = future_to_config[future]
            try:
                result, message = future.result()
                all_ok &= result
                logging.info(message)
            except Exception:
                logging.exception(
                    f"Formatter for {config.directory} generated an exception"
                )
                all_ok = False

    if not all_ok:
        logging.error(
            "Code has linting issues. Fix with python ./tools/cross/format.py"
        )
        exit(1)


if __name__ == "__main__":
    main()
