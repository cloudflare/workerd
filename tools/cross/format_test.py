import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import format as formatter


def _write_manifest(execroot: Path, rel_manifest: str, tools: dict[str, str]) -> Path:
    manifest = execroot / rel_manifest
    manifest.parent.mkdir(parents=True, exist_ok=True)
    for rel_tool in tools.values():
        tool = execroot / rel_tool
        tool.parent.mkdir(parents=True, exist_ok=True)
        tool.touch()
    manifest.write_text(
        json.dumps({"manifest": rel_manifest, "tools": tools}),
        encoding="utf-8",
    )
    return manifest


class FormatterToolsTest(unittest.TestCase):
    def test_load_tools_manifest_through_runfiles_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            execroot = root / "execroot"
            rel_manifest = "bazel-out/k8-dbg/bin/build/deps/formatters/tools.json"
            manifest = _write_manifest(
                execroot,
                rel_manifest,
                {
                    "clang-format": "bazel-out/k8-dbg/bin/build/deps/formatters/clang-format",
                    "node": "external/+node+nodejs/bin/node",
                    "prettier": "bazel-out/k8-dbg/bin/node_modules/prettier/bin/prettier.cjs",
                },
            )
            runfiles_link = root / "runfiles/_main/build/deps/formatters/tools.json"
            runfiles_link.parent.mkdir(parents=True)
            runfiles_link.symlink_to(manifest)

            tools = formatter._load_tools_manifest(runfiles_link)
            self.assertEqual(
                tools,
                {
                    "clang-format": execroot
                    / "bazel-out/k8-dbg/bin/build/deps/formatters/clang-format",
                    "node": execroot / "external/+node+nodejs/bin/node",
                    "prettier": execroot
                    / "bazel-out/k8-dbg/bin/node_modules/prettier/bin/prettier.cjs",
                },
            )

    def test_load_tools_manifest_rejects_missing_tool_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            execroot = Path(tmp).resolve()
            rel_manifest = "bazel-out/k8-dbg/bin/build/deps/formatters/tools.json"
            manifest = execroot / rel_manifest
            manifest.parent.mkdir(parents=True)
            manifest.write_text(
                json.dumps(
                    {
                        "manifest": rel_manifest,
                        "tools": {"ruff": "bazel-out/k8-dbg/bin/ruff"},
                    }
                ),
                encoding="utf-8",
            )
            with self.assertRaises(FileNotFoundError):
                formatter._load_tools_manifest(manifest)

    def test_manifest_from_bep(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp).resolve()
            manifest = tmp_path / "tools.json"
            bep = tmp_path / "bep.json"
            bep.write_text(
                "\n".join(
                    [
                        json.dumps({"started": {}}),
                        json.dumps(
                            {
                                "namedSetOfFiles": {
                                    "files": [
                                        {
                                            "name": "ruff",
                                            "uri": (tmp_path / "ruff").as_uri(),
                                        },
                                        {
                                            "name": "external/+local_repository+workerd/build/deps/formatters/tools.json",
                                            "uri": manifest.as_uri(),
                                        },
                                    ]
                                }
                            }
                        ),
                    ]
                ),
                encoding="utf-8",
            )
            self.assertEqual(formatter._manifest_from_bep(bep), manifest)

    def test_prepare_formatters_uses_manifest_without_bazel(self):
        with tempfile.TemporaryDirectory() as tmp:
            execroot = Path(tmp).resolve()
            manifest = _write_manifest(
                execroot,
                "bazel-out/k8-dbg/bin/build/deps/formatters/tools.json",
                {
                    "ruff": "bazel-out/k8-dbg/bin/build/deps/formatters/ruff",
                },
            )
            with patch.object(formatter.subprocess, "run") as run_mock:
                tools = formatter._prepare_formatters({"ruff"}, tools_manifest=manifest)
                run_mock.assert_not_called()
            self.assertEqual(
                tools["ruff"],
                execroot / "bazel-out/k8-dbg/bin/build/deps/formatters/ruff",
            )

            with self.assertRaises(RuntimeError):
                formatter._prepare_formatters({"prettier"}, tools_manifest=manifest)

    def test_load_tools_manifest_rejects_malformed_json_or_schema(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bad_json = root / "bad.json"
            bad_json.write_text("{not valid json", encoding="utf-8")
            with self.assertRaises(RuntimeError):
                formatter._load_tools_manifest(bad_json)

            missing_key = root / "missing.json"
            missing_key.write_text(json.dumps({"manifest": "x"}), encoding="utf-8")
            with self.assertRaises(TypeError):
                formatter._load_tools_manifest(missing_key)

    def test_standalone_cache_builds_once_via_bep_then_hits_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            output_base = root / "output_base"
            output_base.mkdir()
            execroot = output_base / "execroot/_main"
            manifest = _write_manifest(
                execroot,
                "bazel-out/k8-dbg/bin/build/deps/formatters/tools.json",
                {
                    "ruff": "bazel-out/k8-dbg/bin/build/deps/formatters/ruff",
                },
            )

            def fake_bazel_run(cmd, **_kwargs):
                bep_arg = next(
                    a for a in cmd if a.startswith("--build_event_json_file=")
                )
                bep_path = Path(bep_arg.split("=", 1)[1])
                bep_path.write_text(
                    json.dumps(
                        {
                            "namedSetOfFiles": {
                                "files": [
                                    {
                                        "name": "build/deps/formatters/tools.json",
                                        "uri": manifest.as_uri(),
                                    }
                                ]
                            }
                        }
                    ),
                    encoding="utf-8",
                )

            with (
                patch.object(
                    formatter, "_formatter_output_base", return_value=output_base
                ),
                patch.object(formatter, "_manifest_digest", return_value="digest-v1"),
                patch.object(
                    formatter.subprocess, "run", side_effect=fake_bazel_run
                ) as run_mock,
            ):
                first = formatter._prepare_formatters({"ruff"})
                second = formatter._prepare_formatters({"ruff"})

            run_mock.assert_called_once()
            self.assertEqual(first, second)
            self.assertEqual(
                first["ruff"],
                execroot / "bazel-out/k8-dbg/bin/build/deps/formatters/ruff",
            )


if __name__ == "__main__":
    unittest.main()
