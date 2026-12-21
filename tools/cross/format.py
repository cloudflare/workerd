#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import json
import logging
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from argparse import ArgumentParser, Namespace
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional

# This file may be symlinked into a downstream workspace as tools/format.py, so the workspace root
# may be two or three levels above the invoked path, while the resolved path lives in workerd.
ROOT = Path(__file__).parents[1]
if not (ROOT / ".git").exists():
    ROOT = ROOT.parent
WORKERD_ROOT = Path(__file__).resolve().parents[2]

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

# Flags that keep the formatter Bazel server isolated from the workspace's main build config and
# symlinks, and always select host-native formatter binaries even when remote execution is enabled
# by default in bazelrc.
_BAZEL_LOCAL_FLAGS = (
    "--experimental_convenience_symlinks=ignore",
    "--remote_executor=",
    "--remote_cache=",
    "--remote_download_toplevel",
    "--spawn_strategy=local",
    "--platforms=@platforms//host",
    "--host_platform=@platforms//host",
    "--extra_execution_platforms=@platforms//host",
    "--cpu=",
    "--host_cpu=",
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
        sys.exit(1)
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


def _cache_root() -> Path:
    if env := os.environ.get("WORKERD_FORMATTERS_CACHE"):
        base = Path(env)
    elif xdg := os.environ.get("XDG_CACHE_HOME"):
        base = Path(xdg) / "workerd-formatters-bazel"
    elif sys.platform == "darwin":
        base = Path.home() / "Library/Caches/workerd-formatters-bazel"
    elif sys.platform == "win32":
        local_app_data = os.environ.get("LOCALAPPDATA")
        base = (
            Path(local_app_data) if local_app_data else Path.home() / "AppData/Local"
        ) / "workerd-formatters-bazel"
    else:
        base = Path.home() / ".cache/workerd-formatters-bazel"

    try:
        base.mkdir(parents=True, exist_ok=True)
    except OSError:
        tmp_root = Path(tempfile.gettempdir())
        if hasattr(os, "getuid"):
            uid = os.getuid()
            fallback = tmp_root / f"workerd-formatters-bazel-{uid}"
            if fallback.is_symlink():
                raise RuntimeError(
                    f"Refusing to use symlinked cache directory: {fallback}"
                ) from None
            fallback.mkdir(mode=0o700, parents=True, exist_ok=True)
            st = fallback.lstat()
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != uid:
                raise RuntimeError(
                    f"Cache directory {fallback} is not a directory owned by uid {uid}"
                ) from None
            fallback.chmod(0o700)
            return fallback
        fallback = tmp_root / "workerd-formatters-bazel"
        fallback.mkdir(parents=True, exist_ok=True)
        return fallback
    else:
        return base


def _formatter_output_base() -> Path:
    """Return a dedicated per-workspace Bazel output base for formatter tools."""
    ws_hash = hashlib.sha256(str(ROOT.resolve()).encode("utf-8")).hexdigest()[:16]
    output_base = _cache_root() / ws_hash
    output_base.mkdir(parents=True, exist_ok=True)
    return output_base


def _manifest_digest() -> str:
    """Hash the workspace files that pin formatter versions and targets."""
    candidates = (
        WORKERD_ROOT / "build/deps/gen/shared_deps.MODULE.bazel",
        WORKERD_ROOT / "build/deps/formatters/BUILD",
        WORKERD_ROOT / "build/deps/formatters/rustfmt.MODULE.bazel",
        WORKERD_ROOT / "build/deps/formatters/rustfmt_repository.bzl",
        WORKERD_ROOT / "build/deps/nodejs.MODULE.bazel",
        WORKERD_ROOT / "pnpm-lock.yaml",
        WORKERD_ROOT / "MODULE.bazel",
        WORKERD_ROOT / ".bazelversion",
        ROOT / "build/deps/formatters/rustfmt.MODULE.bazel",
        ROOT / "build/deps/formatters/rustfmt_repository.bzl",
        ROOT / "pnpm-lock.yaml",
        ROOT / "MODULE.bazel",
        ROOT / ".bazelversion",
    )
    digest = hashlib.sha256()
    seen: set[Path] = set()
    for path in candidates:
        resolved = path.resolve()
        if resolved in seen or not resolved.is_file():
            continue
        seen.add(resolved)
        digest.update(str(resolved).encode("utf-8"))
        digest.update(b"\0")
        digest.update(resolved.read_bytes())
        digest.update(b"\0")
    return digest.hexdigest()


def _bazel_cmd(output_base: Path, subcommand: str, *args: str) -> list[str]:
    return [
        "bazel",
        f"--output_base={output_base}",
        "--max_idle_secs=60",
        subcommand,
        *_BAZEL_LOCAL_FLAGS,
        *args,
    ]


def _formatter_path_in_bin(bazel_bin: Path, name: str) -> Path:
    """Locate a formatter binary inside a Bazel bin directory."""
    if name == "prettier":
        return bazel_bin / "node_modules/prettier/bin/prettier.cjs"

    tool_suffix = Path("build/deps/formatters") / name
    external_tool_path = bazel_bin / "external/+local_repository+workerd" / tool_suffix
    if external_tool_path.is_file():
        return external_tool_path
    return bazel_bin / tool_suffix


def _load_tool_cache(cache_file: Path, expected_digest: str) -> dict[str, Path]:
    if not cache_file.is_file():
        return {}
    try:
        data = json.loads(cache_file.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    if not isinstance(data, dict) or data.get("manifest_digest") != expected_digest:
        return {}
    raw_tools = data.get("tools")
    if not isinstance(raw_tools, dict):
        return {}
    tools: dict[str, Path] = {}
    for name, raw_path in raw_tools.items():
        if isinstance(name, str) and isinstance(raw_path, str):
            path = Path(raw_path)
            if path.is_file():
                tools[name] = path
    return tools


def _save_tool_cache(
    cache_file: Path, manifest_digest: str, tools: dict[str, Path]
) -> None:
    payload = json.dumps(
        {
            "manifest_digest": manifest_digest,
            "tools": {name: str(path) for name, path in sorted(tools.items())},
        },
        indent=2,
    )
    with tempfile.NamedTemporaryFile(
        mode="w",
        encoding="utf-8",
        dir=cache_file.parent,
        prefix=".cache.",
        delete=False,
    ) as tmp:
        tmp_path = Path(tmp.name)
        tmp.write(payload)
    try:
        tmp_path.replace(cache_file)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def _bazel_info(output_base: Path, key: str, env: dict[str, str]) -> Path:
    return Path(
        subprocess.check_output(
            _bazel_cmd(output_base, "info", key),
            cwd=ROOT,
            env=env,
            encoding="utf-8",
        ).strip()
    )


def _bazel_node_path(output_base: Path, env: dict[str, str]) -> Path:
    node_rel = subprocess.check_output(
        _bazel_cmd(output_base, "cquery", "--output=files", "@nodejs//:node_bin"),
        cwd=ROOT,
        env=env,
        encoding="utf-8",
    ).strip()
    node_path = output_base / node_rel
    if not node_path.is_file():
        node_path = _bazel_info(output_base, "execution_root", env) / node_rel
    if not node_path.is_file():
        raise FileNotFoundError(f"Node binary is missing: {node_path}")
    return node_path


def _prepare_formatters(names: set[str]) -> dict[str, Path]:
    """Materialize required formatters in an isolated Bazel output base.

    Using a dedicated output base with convenience symlinks ignored avoids discarding the
    workspace's main Bazel analysis cache or contending for its server lock. Once built for the
    current formatter manifests, subsequent runs reuse the cached binaries without invoking Bazel.
    """
    if not names:
        return {}

    output_base = _formatter_output_base()
    digest = _manifest_digest()
    cache_file = output_base / "formatters-cache.json"
    tools = _load_tool_cache(cache_file, digest)

    path_node = shutil.which("node") if "prettier" in names else None
    need_bazel_node = "prettier" in names and path_node is None and "node" not in tools
    missing = [name for name in sorted(names) if name not in tools]

    if missing or need_bazel_node:
        targets = [
            "//:node_modules/prettier"
            if name == "prettier"
            else f"@workerd//build/deps/formatters:{name}@rule"
            for name in missing
        ]
        if need_bazel_node:
            targets.append("@nodejs//:node_bin")

        env = _bazel_env()
        subprocess.run(
            _bazel_cmd(output_base, "build", *targets),
            cwd=ROOT,
            env=env,
            check=True,
        )

        if missing:
            bazel_bin = _bazel_info(output_base, "bazel-bin", env)
            for name in missing:
                path = _formatter_path_in_bin(bazel_bin, name)
                if not path.is_file():
                    raise FileNotFoundError(f"Formatter {name} is missing: {path}")
                tools[name] = path

        if need_bazel_node:
            tools["node"] = _bazel_node_path(output_base, env)

        _save_tool_cache(cache_file, digest, tools)

    if path_node is not None:
        tools["node"] = Path(path_node)

    return tools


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


def clang_format(
    files: list[Path], tools: dict[str, Path], check: bool = False
) -> bool:
    cmd = ["--dry-run", "--Werror"] if check else ["-i"]
    tool = tools["clang-format"]
    return _run_parallel(
        lambda args: subprocess.run([tool, *args], cwd=ROOT), files, cmd
    )


def prettier(files: list[Path], tools: dict[str, Path], check: bool = False) -> bool:
    mode = "--check" if check else "--write"
    cmd = [tools["node"], tools["prettier"], "--log-level=warn", mode]
    return _run_parallel(
        lambda args: subprocess.run(args, cwd=ROOT), files, cmd, max_workers=8
    )


def buildifier(files: list[Path], tools: dict[str, Path], check: bool = False) -> bool:
    cmd = ["--mode=check" if check else "--mode=fix"]
    result = subprocess.run([tools["buildifier"], *cmd, *files], cwd=ROOT)
    return result.returncode == 0


def rustfmt(files: list[Path], tools: dict[str, Path], check: bool = False) -> bool:
    if not files:
        return True
    cmd = ["--edition", "2024"]
    if check:
        cmd.append("--check")
    result = subprocess.run([tools["rustfmt"], *cmd, *files], cwd=ROOT)
    return result.returncode == 0


def ruff(files: list[Path], tools: dict[str, Path], check: bool = False) -> bool:
    if not files:
        return True

    tool = tools["ruff"]
    cmd = ["check"]
    if not check:
        cmd.append("--fix")
    result1 = subprocess.run([tool, *cmd, *files], cwd=ROOT)

    # format
    cmd = ["format"]
    if check:
        cmd.append("--diff")

    result2 = subprocess.run([tool, *cmd, *files], cwd=ROOT)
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


def format(
    config: FormatConfig, files: list[Path], tools: dict[str, Path], check: bool
) -> tuple[bool, str]:
    matching_files = filter_files_by_globs(
        files, Path(config.directory), config.globs, config.excludes
    )

    if not matching_files:
        return (
            True,
            f"No matching files for {config.directory} ({', '.join(config.globs)})",
        )

    result = FORMATTERS[config.formatter](matching_files, tools, check)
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
    try:
        tools = _prepare_formatters(needed_formatters)
    except (OSError, RuntimeError, subprocess.CalledProcessError):
        logging.exception("Formatter setup failed")
        sys.exit(2)

    all_ok = True

    with ThreadPoolExecutor() as executor:
        future_to_config = {
            executor.submit(format, config, files, tools, options.check): config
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
        sys.exit(1)


if __name__ == "__main__":
    main()
