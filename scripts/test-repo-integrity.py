#!/usr/bin/env python3
"""Unit tests for scripts/check-repo-integrity.py (pure Python stdlib unittest)."""

from __future__ import annotations

import importlib.util
import io
import json
import pathlib
import sys
import tempfile
import unittest
from contextlib import redirect_stdout


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECKER_PATH = REPO_ROOT / "scripts" / "check-repo-integrity.py"


def load_checker_module():
    spec = importlib.util.spec_from_file_location("check_repo_integrity", CHECKER_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


checker = load_checker_module()


MINIMAL_CPP_KEYS = """\
namespace vise::luau {
namespace {
struct KeyNameEntry { const char* name; int vk; };
constexpr std::array<KeyNameEntry, 2> kNamedKeys{{
    {"LMB", 0x01},
    {"ENTER", 0x0D},
}};
constexpr std::array<KeyNameEntry, 1> kExtraPunctuation{{
    {"SLASH", 0xBF},
}};
}
int resolve_virtual_key(std::string_view name) noexcept {
    switch (ch) {
    case '-': return 0xBD;
    case '/': return 0xBF;
    default: return -1;
    }
}
}
"""

MINIMAL_PY_VALIDATOR = """\
INPUT_NAMED_KEYS: frozenset[str] = frozenset({
    "LMB", "ENTER", "SLASH",
})
INPUT_SINGLE_CHAR_SYMBOLS: frozenset[str] = frozenset("-/")
"""


def _write_valid_fixture_repo(root: pathlib.Path) -> None:
    (root / "profiles").mkdir(parents=True, exist_ok=True)
    (root / "docs" / "re-deep").mkdir(parents=True, exist_ok=True)
    (root / "plugins" / "luau" / "src").mkdir(parents=True, exist_ok=True)
    (root / "scripts" / "examples").mkdir(parents=True, exist_ok=True)
    (root / "scripts" / "lib").mkdir(parents=True, exist_ok=True)
    (root / "sdk" / "luau").mkdir(parents=True, exist_ok=True)
    (root / "sdk" / "luau" / "vise.d.luau").write_text(
        "type ViseApi = {\n    log: (message: string) -> (),\n}\ndeclare vise: ViseApi\n", encoding="utf-8"
    )

    (root / "profiles" / "natives.1.0.2.1.json").write_text(
        json.dumps(
            {
                "schema": "vise.native_map.v1",
                "build": "1.0.2.1",
                "natives": [
                    {
                        "hash": "0x5192505EB68D5FDD",
                        "name": "AICOVERPOINT::TASK_ENTER_COVER",
                        "rva": "0x04BF9EF0",
                    },
                    {
                        "hash": "0x6C2584EC05513F56",
                        "name": "WEAPON::_WEAPON_GET_OBJECT",
                        "rva": "0x03E93070",
                    },
                ],
            }
        ),
        encoding="utf-8",
    )

    (root / "docs" / "re-deep" / "sample.json").write_text(
        json.dumps(
            {
                "schema": "vise.re-deep.sample.v1",
                "build": "1.0.2.1",
                "binary": {"name": "game_scarlett_master.exe"},
                "findings": {"count": 1},
            }
        ),
        encoding="utf-8",
    )

    (root / "docs" / "ragetools-pr-patches.json").write_text(
        json.dumps(
            {
                "schema": "vise.vi-natives-abi-audit.v1",
                "game_build": "xboxsx-930 (1.0.2.1)",
                "binary": {"name": "game_scarlett_master.exe", "image_base": "0x140000000"},
                "source_audit": {"shards_audited": 1},
                "coverage": {"total_natives": 2},
                "summary": {"total_patches": 1},
                "patches": [
                    {
                        "hash": "0x5192505EB68D5FDD",
                        "rva": "0x04BF9EF0",
                        "namespace": "AICOVERPOINT",
                        "name": "TASK_ENTER_COVER",
                        "severity": "info",
                        "categories": ["param_type"],
                        "upstream_sig": "void()",
                        "verified_x64_sig": "void()",
                    }
                ],
            }
        ),
        encoding="utf-8",
    )

    (root / "plugins" / "luau" / "src" / "input_keys.cpp").write_text(
        MINIMAL_CPP_KEYS, encoding="utf-8"
    )
    (root / "plugins" / "luau" / "include").mkdir(parents=True, exist_ok=True)
    (root / "plugins" / "luau" / "include" / "vise_luau.h").write_text(
        "VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_luau_dev_eval(void);\n",
        encoding="utf-8",
    )
    (root / "plugins" / "luau" / "src").mkdir(parents=True, exist_ok=True)
    (root / "plugins" / "luau" / "src" / "plugin.cpp").write_text(
        'extern "C" VISE_PLUGIN_EXPORT int32_t VISE_CALL vise_luau_has_ui_handlers(int32_t) noexcept;\n',
        encoding="utf-8",
    )
    (root / "scripts" / "smoke-offline-sdk-consumer.ps1").write_text(
        "$abiExports = @('vise_plugin_init', 'vise_plugin_shutdown')\n"
        "$luauExports = $abiExports + @('vise_luau_dev_eval', 'vise_luau_has_ui_handlers')\n",
        encoding="utf-8",
    )
    (root / "plugins" / "vise-console" / "src").mkdir(parents=True, exist_ok=True)
    (root / "plugins" / "vise-console" / "src" / "console_engine.cpp").write_text(
        '// minimal console builtins fixture\n', encoding="utf-8"
    )
    (root / "scripts" / "validate-luau-scripts.py").write_text(
        MINIMAL_PY_VALIDATOR, encoding="utf-8"
    )
    (root / "scripts" / "vise-luau-prof.py").write_text(
        "# minimal profiler fixture\n", encoding="utf-8"
    )
    (root / "scripts" / "examples" / "demo.luau").write_text(
        "-- ok\nreturn true\n", encoding="utf-8"
    )
    (root / "scripts" / "lib" / "helpers.luau").write_text(
        "-- helper\nreturn {}\n", encoding="utf-8"
    )
    (root / "docs" / "releases").mkdir(parents=True, exist_ok=True)
    (root / "sdk" / "vscode").mkdir(parents=True, exist_ok=True)
    (root / "site" / "data").mkdir(parents=True, exist_ok=True)

    (root / "docs" / "re-deep" / "discovered-unnamed-natives.json").write_text(
        json.dumps(
            {
                "schema": "vise.discovered_unnamed_natives.v1",
                "build": "1.0.2.1",
                "binary": "game_scarlett_master.exe",
                "discoveries": [{"hash": "0x1111111111111111"}],
            }
        ),
        encoding="utf-8",
    )
    (root / "docs" / "re-deep" / "discovered-unnamed-natives-pass2.json").write_text(
        json.dumps(
            {
                "schema": "vise.discovered_unnamed_natives.v1",
                "build": "1.0.2.1",
                "binary": "game_scarlett_master.exe",
                "discoveries": [{"hash": "0x2222222222222222"}],
            }
        ),
        encoding="utf-8",
    )
    (root / "docs" / "re-deep" / "discovered-unnamed-natives-pass3.json").write_text(
        json.dumps(
            {
                "schema": "vise.discovered_unnamed_natives.v1",
                "build": "1.0.2.1",
                "binary": "game_scarlett_master.exe",
                "discoveries": [{"hash": "0x3333333333333333"}],
            }
        ),
        encoding="utf-8",
    )
    (root / "docs" / "re-deep" / "promotion-candidates-v0.3.json").write_text(
        json.dumps(
            {
                "schema": "vise.promotion_candidates.v1",
                "build": "1.0.2.1",
                "binary": "game_scarlett_master.exe",
                "summary": {"total_candidates": 3},
                "candidates": [
                    {"hash": "0x1111111111111111"},
                    {"hash": "0x2222222222222222"},
                    {"hash": "0x3333333333333333"},
                ],
            }
        ),
        encoding="utf-8",
    )

    (root / "sdk" / "vscode" / "vise.ini.schema.json").write_text(
        json.dumps(
            {
                "$schema": "https://json-schema.org/draft/2020-12/schema",
                "type": "object",
                "properties": {"vise": {"type": "object"}},
            }
        ),
        encoding="utf-8",
    )
    (root / "sdk" / "vscode" / "settings.recommended.json").write_text(
        json.dumps({"files.associations": {"*.luau": "luau"}}),
        encoding="utf-8",
    )
    (root / "sdk" / "vscode" / "tasks.json").write_text(
        json.dumps({"version": "2.0.0", "tasks": [{"label": "validate"}]}),
        encoding="utf-8",
    )
    (root / "profiles" / "schema.json").write_text(
        json.dumps(
            {
                "$schema": "https://json-schema.org/draft/2020-12/schema",
                "type": "object",
                "properties": {"build": {"type": "string"}},
            }
        ),
        encoding="utf-8",
    )
    (root / "profiles" / "1.0.2.1.json").write_text(
        json.dumps(
            {
                "schema": "vise.profile.v1",
                "build": "1.0.2.1",
                "executable": "game_scarlett_master.exe",
            }
        ),
        encoding="utf-8",
    )

    (root / "docs" / "releases" / "v0.3.2.md").write_text("# v0.3.2\n", encoding="utf-8")
    (root / "docs" / "guide.md").write_text(
        "# Guide\n\nSee [Release](releases/v0.3.2.md).\n", encoding="utf-8"
    )
    (root / "README.md").write_text(
        "# VISE\n\nSee [Guide](docs/guide.md#start) and [Deep RE](docs/re-deep/).\n",
        encoding="utf-8",
    )

    for fname, schema_name in (
        ("natives-index.json", "vise.docs_site_index.v2"),
        ("assets-index.json", "vise.docs_site_assets.v1"),
        ("ecs-index.json", "vise.docs_site_ecs.v1"),
        ("world-systems.json", "vise.docs_site_world_systems.v4"),
    ):
        (root / "site" / "data" / fname).write_text(
            json.dumps({"schema": schema_name}), encoding="utf-8"
        )
    (root / "site" / "data" / "meta.json").write_text(
        json.dumps(
            {
                "schema": "vise.docs_site_meta.v1",
                "natives": {"total": 2},
                "release": {"latest": "v0.3.2", "notes": "docs/releases/v0.3.2.md"},
            }
        ),
        encoding="utf-8",
    )


class NativeMapChecksTests(unittest.TestCase):
    def test_valid_native_map_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            res = checker.check_native_map(
                root / "profiles" / "natives.1.0.2.1.json", repo_root=root
            )
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["native_count"], 2)

    def test_duplicate_hash_fails_case_insensitively(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "natives.json"
            p.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v1",
                        "build": "1.0.2.1",
                        "natives": [
                            {"hash": "0x11223344556677ab", "name": "A::ONE", "rva": "0x00100000"},
                            {"hash": "0x11223344556677AB", "name": "A::TWO", "rva": "0x00100010"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_native_map(p)
            self.assertFalse(res.passed)
            self.assertTrue(any("Duplicate hash" in d.message for d in res.diagnostics))

    def test_duplicate_name_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "natives.json"
            p.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v1",
                        "build": "1.0.2.1",
                        "natives": [
                            {"hash": "0x1122334455667788", "name": "PED::FOO", "rva": "0x00100000"},
                            {"hash": "0x8877665544332211", "name": "PED::FOO", "rva": "0x00100010"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_native_map(p)
            self.assertFalse(res.passed)
            self.assertTrue(any("Duplicate native name" in d.message for d in res.diagnostics))

    def test_malformed_hash_and_rva_and_wrong_schema_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "natives.json"
            p.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v999",
                        "build": "1.0.2.1",
                        "natives": [
                            {"hash": "0x1234", "name": "PED::SHORT_HASH", "rva": "0x00100000"},
                            {"hash": "0x1122334455667788", "name": "PED::BAD_RVA", "rva": "not_hex"},
                            {"hash": "0x1122334455667789", "name": "PED::ZERO_RVA", "rva": "0x00000000"},
                            {"hash": "0x112233445566778A", "name": "PED::LONG_RVA", "rva": "0x123456789"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_native_map(p)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("Expected schema 'vise.native_map.v1'", msgs)
            self.assertIn("malformed 64-bit hex hash", msgs)
            self.assertEqual(msgs.count("malformed RVA"), 3)

    def test_invalid_json_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "natives.json"
            p.write_text("{not valid json", encoding="utf-8")
            res = checker.check_native_map(p)
            self.assertFalse(res.passed)
            self.assertTrue(any("Invalid JSON" in d.message for d in res.diagnostics))


class DocsJsonChecksTests(unittest.TestCase):
    def test_re_deep_missing_required_keys_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            (d / "broken.json").write_text(json.dumps({"build": "1.0.2.1"}), encoding="utf-8")
            res = checker.check_re_deep_json(d)
            self.assertFalse(res.passed)
            msgs = "\n".join(diag.message for diag in res.diagnostics)
            self.assertIn("'schema'", msgs)
            self.assertIn("'binary'", msgs)
            self.assertIn("No substantive payload sections", msgs)

    def test_ragetools_patches_missing_keys_and_bad_rva_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "patches.json"
            p.write_text(
                json.dumps(
                    {
                        "schema": "vise.vi-natives-abi-audit.v1",
                        "game_build": "1.0.2.1",
                        "binary": {},
                        "source_audit": {},
                        "coverage": {},
                        "summary": {},
                        "patches": [
                            {"hash": "0x1122334455667788", "rva": "0xZZZZ"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_ragetools_patches(p)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("missing required keys", msgs)
            self.assertIn("malformed RVA", msgs)


class InputKeyParityTests(unittest.TestCase):
    def test_matching_keys_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            cpp = root / "input_keys.cpp"
            py = root / "validate.py"
            cpp.write_text(MINIMAL_CPP_KEYS, encoding="utf-8")
            py.write_text(MINIMAL_PY_VALIDATOR, encoding="utf-8")
            res = checker.check_input_key_parity(cpp, py, repo_root=root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["cpp_named_keys"], 3)
            self.assertEqual(res.stats["py_named_keys"], 3)

    def test_key_drift_in_cpp_only_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            cpp = root / "input_keys.cpp"
            py = root / "validate.py"
            cpp.write_text(
                MINIMAL_CPP_KEYS.replace(
                    '{"ENTER", 0x0D},', '{"ENTER", 0x0D},\n    {"F25_EXTRA", 0x99},'
                ),
                encoding="utf-8",
            )
            py.write_text(MINIMAL_PY_VALIDATOR, encoding="utf-8")
            res = checker.check_input_key_parity(cpp, py, repo_root=root)
            self.assertFalse(res.passed)
            self.assertEqual(res.stats["only_in_cpp"], ["F25_EXTRA"])
            self.assertTrue(any("F25_EXTRA" in d.message for d in res.diagnostics))

    def test_key_drift_in_python_only_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            cpp = root / "input_keys.cpp"
            py = root / "validate.py"
            cpp.write_text(MINIMAL_CPP_KEYS, encoding="utf-8")
            py.write_text(
                MINIMAL_PY_VALIDATOR.replace('"SLASH",', '"SLASH", "GHOST_KEY",'),
                encoding="utf-8",
            )
            res = checker.check_input_key_parity(cpp, py, repo_root=root)
            self.assertFalse(res.passed)
            self.assertEqual(res.stats["only_in_py"], ["GHOST_KEY"])
            self.assertTrue(any("GHOST_KEY" in d.message for d in res.diagnostics))

    def test_single_char_symbol_drift_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            cpp = root / "input_keys.cpp"
            py = root / "validate.py"
            cpp.write_text(MINIMAL_CPP_KEYS, encoding="utf-8")
            py.write_text(
                MINIMAL_PY_VALIDATOR.replace('frozenset("-/")', 'frozenset("-/=")'),
                encoding="utf-8",
            )
            res = checker.check_input_key_parity(cpp, py, repo_root=root)
            self.assertFalse(res.passed)
            self.assertTrue(any("Single-char symbols" in d.message for d in res.diagnostics))


class WatcherSizeCapTests(unittest.TestCase):
    def test_exact_64kib_script_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            (d / "exact.luau").write_bytes(b"a" * checker.VISE_LUAU_MAX_SOURCE_BYTES)
            res = checker.check_watcher_size_cap([d])
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["min_headroom_bytes"], 0)

    def test_oversized_script_fails_with_excess_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            (d / "huge.luau").write_bytes(b"x" * (checker.VISE_LUAU_MAX_SOURCE_BYTES + 17))
            res = checker.check_watcher_size_cap([d])
            self.assertFalse(res.passed)
            self.assertTrue(any("by 17 bytes" in d.message for d in res.diagnostics))


class ReadmeDocLinksTests(unittest.TestCase):
    def test_valid_file_dir_anchor_and_fenced_links_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "docs" / "sub").mkdir(parents=True)
            (root / "docs" / "guide.md").write_text("# Guide\n", encoding="utf-8")
            (root / "docs" / "sub" / "notes.md").write_text("# Notes\n", encoding="utf-8")
            readme = root / "README.md"
            readme.write_text(
                "\n".join(
                    [
                        "# Demo",
                        "- [Guide](docs/guide.md#section-1)",
                        "- [DotSlash](./docs/sub/notes.md \"Notes\")",
                        "- [SubDir](docs/sub/)",
                        "- [External](https://example.com/docs/missing.md)",
                        "```markdown",
                        "[Fake](docs/does-not-exist.md)",
                        "```",
                        "[ref-guide]: docs/guide.md#footer",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res = checker.check_readme_doc_links(readme, repo_root=root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["links_checked"], 4)
            self.assertEqual(res.stats["unique_targets"], 3)
            self.assertEqual(res.stats["broken_links"], 0)

    def test_broken_doc_file_and_dir_links_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "docs").mkdir()
            (root / "docs" / "exists.md").write_text("# Ok\n", encoding="utf-8")
            readme = root / "README.md"
            readme.write_text(
                "\n".join(
                    [
                        "[Ok](docs/exists.md)",
                        "[MissingFile](docs/missing.md)",
                        "[MissingDir](docs/no-such-dir/)",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res = checker.check_readme_doc_links(readme, repo_root=root)
            self.assertFalse(res.passed)
            self.assertEqual(res.stats["broken_links"], 2)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("Line 2", msgs)
            self.assertIn("docs/missing.md", msgs)
            self.assertIn("Line 3", msgs)
            self.assertIn("docs/no-such-dir/", msgs)

    def test_escaping_repo_root_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "docs").mkdir()
            readme = root / "README.md"
            readme.write_text("[Escape](docs/../../outside.md)\n", encoding="utf-8")
            res = checker.check_readme_doc_links(readme, repo_root=root)
            self.assertFalse(res.passed)
            self.assertTrue(any("escapes repository root" in d.message for d in res.diagnostics))

    def test_missing_readme_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            res = checker.check_readme_doc_links(root / "README.md", repo_root=root)
            self.assertFalse(res.passed)
            self.assertTrue(any("Required file not found" in d.message for d in res.diagnostics))



class DocsInternalLinksTests(unittest.TestCase):
    def test_valid_relative_and_fenced_links_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "docs" / "sub").mkdir(parents=True)
            (root / "docs" / "a.md").write_text(
                "# A\n[Sub](sub/b.md#top)\n[Ext](https://example.com/x.md)\n"
                "```md\n[BrokenInFence](missing.md)\n```\n",
                encoding="utf-8",
            )
            (root / "docs" / "sub" / "b.md").write_text(
                "# B\n[Back](../a.md)\n[Dir](../sub/)\n",
                encoding="utf-8",
            )
            res = checker.check_docs_internal_links(root / "docs", repo_root=root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["links_checked"], 3)

    def test_broken_and_escaping_links_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "docs").mkdir(parents=True)
            (root / "docs" / "bad.md").write_text(
                "[Missing](nope.md)\n[Escape](../../outside.md)\n",
                encoding="utf-8",
            )
            res = checker.check_docs_internal_links(root / "docs", repo_root=root)
            self.assertFalse(res.passed)
            self.assertEqual(res.stats["broken_links"], 2)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("nope.md", msgs)
            self.assertIn("escapes repository root", msgs)


class DocsApiNamesTests(unittest.TestCase):
    DECL = (
        "type ViseTimerApi = {\n"
        "    after: (delay_ms: number, fn: () -> ()) -> number,\n"
        "}\n"
        "type ViseApi = {\n"
        "    log: (message: string) -> (),\n"
        "    timer: ViseTimerApi,\n"
        "    perf: {\n"
        "        now: () -> number,\n"
        "    },\n"
        "}\n"
        "declare vise: ViseApi\n"
    )

    def _repo(self, tmp: str, doc: str) -> pathlib.Path:
        root = pathlib.Path(tmp)
        (root / "sdk" / "luau").mkdir(parents=True)
        (root / "sdk" / "luau" / "vise.d.luau").write_text(self.DECL, encoding="utf-8")
        (root / "docs").mkdir()
        (root / "docs" / "a.md").write_text(doc, encoding="utf-8")
        return root

    def test_declared_calls_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._repo(
                tmp,
                "Call `vise.log(\"hi\")` and `vise.timer.after(10, f)`.\n"
                "```luau\nvise.perf.now()\nvise.timer.after (5, g)\n```\n"
                "Not calls: `vise.profile.v1`, the event `\"vise.mods.restore_all\"`, `vise.log`.\n",
            )
            res = checker.check_docs_api_names(root / "docs", root / "sdk" / "luau" / "vise.d.luau", repo_root=root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["calls_checked"], 4)

    def test_undeclared_calls_fail_with_line(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._repo(tmp, "ok\n```luau\nvise.log.info(\"x\")\nvise.timers.after(1, f)\n```\n")
            res = checker.check_docs_api_names(root / "docs", root / "sdk" / "luau" / "vise.d.luau", repo_root=root)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("Line 3: vise.log.info", msgs)
            self.assertIn("Line 4: vise.timers.after", msgs)

    def test_missing_declarations_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._repo(tmp, "x\n")
            res = checker.check_docs_api_names(root / "docs", root / "sdk" / "luau" / "missing.d.luau", repo_root=root)
            self.assertFalse(res.passed)


class VsCodeAndProfileSchemasTests(unittest.TestCase):
    def test_valid_schemas_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            res = checker.check_vscode_and_profile_schemas(root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["files_checked"], 5)

    def test_invalid_vise_ini_schema_and_empty_tasks_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            (root / "sdk" / "vscode" / "vise.ini.schema.json").write_text("{bad json", encoding="utf-8")
            (root / "sdk" / "vscode" / "tasks.json").write_text(json.dumps({"tasks": []}), encoding="utf-8")
            res = checker.check_vscode_and_profile_schemas(root)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("Invalid JSON", msgs)
            self.assertIn("'tasks' must be a non-empty list", msgs)


class ReDeepConsistencyTests(unittest.TestCase):
    def test_matching_passes_and_promotion_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            res = checker.check_re_deep_consistency(root / "docs" / "re-deep", repo_root=root)
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["pass_unique_hashes"], 3)
            self.assertEqual(res.stats["promotion_unique_hashes"], 3)

    def test_cross_pass_duplicate_and_promo_mismatch_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            (root / "docs" / "re-deep" / "discovered-unnamed-natives-pass2.json").write_text(
                json.dumps(
                    {
                        "schema": "vise.discovered_unnamed_natives.v1",
                        "discoveries": [{"hash": "0x1111111111111111"}],
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_re_deep_consistency(root / "docs" / "re-deep", repo_root=root)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("Duplicate discovery hash", msgs)
            self.assertIn("Promotion candidate hash mismatch", msgs)


class SiteDataParityTests(unittest.TestCase):
    def test_matching_site_data_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            res = checker.check_site_data_parity(
                root / "site" / "data",
                root / "profiles" / "natives.1.0.2.1.json",
                repo_root=root,
            )
            self.assertTrue(res.passed, res.diagnostics)
            self.assertEqual(res.stats["files_checked"], 5)

    def test_meta_native_count_drift_and_missing_release_notes_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            (root / "site" / "data" / "meta.json").write_text(
                json.dumps(
                    {
                        "schema": "vise.docs_site_meta.v1",
                        "natives": {"total": 9999},
                        "release": {"latest": "v9.9.9", "notes": "docs/releases/v9.9.9.md"},
                    }
                ),
                encoding="utf-8",
            )
            res = checker.check_site_data_parity(
                root / "site" / "data",
                root / "profiles" / "natives.1.0.2.1.json",
                repo_root=root,
            )
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("natives.total (9999) != profiles/natives.1.0.2.1.json count (2)", msgs)
            self.assertIn("release.notes path does not exist", msgs)

class CliAndRealRepoTests(unittest.TestCase):
    def test_cli_json_pass_and_fail_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)

            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = checker.main(["--repo-root", str(root), "--json"])
            self.assertEqual(rc, 0)
            payload = json.loads(buf.getvalue())
            self.assertTrue(payload["passed"])
            self.assertEqual(payload["checks_total"], 13)
            self.assertEqual(payload["checks_passed"], 13)
            self.assertEqual(payload["error_count"], 0)

            # Introduce an oversized script and verify non-zero exit + JSON error_count.
            (root / "scripts" / "examples" / "too_big.luau").write_bytes(
                b"z" * (checker.VISE_LUAU_MAX_SOURCE_BYTES + 1)
            )
            buf_fail = io.StringIO()
            with redirect_stdout(buf_fail):
                rc_fail = checker.main(["--repo-root", str(root), "--json"])
            self.assertNotEqual(rc_fail, 0)
            payload_fail = json.loads(buf_fail.getvalue())
            self.assertFalse(payload_fail["passed"])
            self.assertEqual(payload_fail["error_count"], 1)

    def test_real_repository_passes_all_integrity_checks(self) -> None:
        all_passed, results = checker.run_all_checks(REPO_ROOT)
        failures = [
            f"{r.name}: {[d.message for d in r.diagnostics]}"
            for r in results
            if not r.passed
        ]
        self.assertTrue(all_passed, f"Real repo integrity failures: {failures}")


    def test_luau_smoke_exports_detects_missing_and_stale(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _write_valid_fixture_repo(root)
            (root / "scripts" / "smoke-offline-sdk-consumer.ps1").write_text(
                "$abiExports = @('vise_plugin_init', 'vise_plugin_shutdown')\n"
                "$luauExports = $abiExports + @('vise_luau_dev_eval', 'vise_luau_stale')\n",
                encoding="utf-8",
            )
            res = checker.check_luau_smoke_exports(root)
            self.assertFalse(res.passed)
            msgs = "\n".join(d.message for d in res.diagnostics)
            self.assertIn("vise_luau_has_ui_handlers", msgs)
            self.assertIn("vise_luau_stale", msgs)

if __name__ == "__main__":
    unittest.main()
