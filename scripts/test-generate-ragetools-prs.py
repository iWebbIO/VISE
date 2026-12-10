#!/usr/bin/env python3
"""Unit tests for scripts/generate-ragetools-prs.py.

Verifies:
  - Partition completeness: sum of all 3 phases == 1,051 and matches
    docs/ragetools-pr-patches.json hashes exactly.
  - Zero overlap between phase1, phase2, and phase3.
  - Exact per-phase counts (45, 192, 814) and strict severity isolation.
  - Phase 3 extras (2 baseline signature-differs confirmations, 10 impl alias
    groups covering 23 natives).
  - `--check` passes against committed docs/ragetools-prs/ and fails on drift
    or missing files.
  - Deterministic regeneration matches committed outputs byte-for-byte.
"""

from __future__ import annotations

import importlib.util
import io
import json
import pathlib
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "scripts" / "generate-ragetools-prs.py"
INPUT_CATALOG_PATH = REPO_ROOT / "docs" / "ragetools-pr-patches.json"
OUTPUT_DIR = REPO_ROOT / "docs" / "ragetools-prs"


def _load_generator_module():
    spec = importlib.util.spec_from_file_location("generate_ragetools_prs", SCRIPT_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    import sys

    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


GEN = _load_generator_module()


class GenerateRagetoolsPrsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.catalog = json.loads(INPUT_CATALOG_PATH.read_text(encoding="utf-8"))
        cls.p1 = json.loads((OUTPUT_DIR / "phase1-critical-45.json").read_text(encoding="utf-8"))
        cls.p2 = json.loads((OUTPUT_DIR / "phase2-high-192.json").read_text(encoding="utf-8"))
        cls.p3 = json.loads((OUTPUT_DIR / "phase3-medium-cleanup.json").read_text(encoding="utf-8"))

    def test_expected_files_exist(self) -> None:
        expected = {
            "README.md",
            "phase1-critical-45.md",
            "phase1-critical-45.json",
            "phase2-high-192.md",
            "phase2-high-192.json",
            "phase3-medium-cleanup.md",
            "phase3-medium-cleanup.json",
        }
        actual = {p.name for p in OUTPUT_DIR.iterdir() if p.is_file()}
        self.assertEqual(actual, expected)

    def test_partition_completeness_and_zero_overlap(self) -> None:
        h1 = {p["hash"] for p in self.p1["patches"]}
        h2 = {p["hash"] for p in self.p2["patches"]}
        h3 = {p["hash"] for p in self.p3["patches"]}

        # No duplicates within any phase
        self.assertEqual(len(h1), len(self.p1["patches"]))
        self.assertEqual(len(h2), len(self.p2["patches"]))
        self.assertEqual(len(h3), len(self.p3["patches"]))

        # Pairwise zero overlap
        self.assertEqual(h1 & h2, set())
        self.assertEqual(h1 & h3, set())
        self.assertEqual(h2 & h3, set())

        # Exact counts & total == 1,051
        self.assertEqual(len(h1), 45)
        self.assertEqual(len(h2), 192)
        self.assertEqual(len(h3), 814)
        self.assertEqual(len(h1) + len(h2) + len(h3), 1051)

        # Exact hash set equality with source catalog
        catalog_hashes = {p["hash"] for p in self.catalog["patches"]}
        self.assertEqual(h1 | h2 | h3, catalog_hashes)

    def test_severity_isolation_and_schemas(self) -> None:
        for phase_num, payload, allowed_sevs in (
            (1, self.p1, {"critical_crash_hazard"}),
            (2, self.p2, {"high_abi_mismatch"}),
            (3, self.p3, {"medium_behavior_stub", "info_any_upgrade"}),
        ):
            self.assertEqual(payload["schema"], GEN.PHASE_OUTPUT_SCHEMA)
            self.assertEqual(payload["phase"], phase_num)
            self.assertEqual(payload["summary"]["total_patches"], len(payload["patches"]))
            actual_sevs = {p["severity"] for p in payload["patches"]}
            self.assertEqual(actual_sevs, allowed_sevs)

        self.assertEqual(self.p3["summary"]["by_severity"]["medium_behavior_stub"], 361)
        self.assertEqual(self.p3["summary"]["by_severity"]["info_any_upgrade"], 453)

    def test_phase3_extras(self) -> None:
        baseline = self.p3.get("baseline_signature_differs_confirmations", [])
        aliases = self.p3.get("impl_aliases", [])
        self.assertEqual(len(baseline), 2)
        self.assertEqual(len(aliases), 10)
        alias_natives = sum(len(g["natives"]) for g in aliases)
        self.assertEqual(alias_natives, 23)
        self.assertEqual(self.p3["summary"]["impl_alias_groups"], 10)
        self.assertEqual(self.p3["summary"]["impl_alias_natives"], 23)

    def test_cli_check_passes_on_committed_dir(self) -> None:
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = GEN.main(["--check", "--json"])
        self.assertEqual(rc, 0)
        out = json.loads(buf.getvalue())
        self.assertTrue(out["ok"])
        self.assertEqual(out["total_patches"], 1051)
        self.assertEqual(out["drifts"], [])

    def test_cli_check_detects_drift_and_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            # Generate fresh copy into temp dir
            with redirect_stdout(io.StringIO()):
                rc_gen = GEN.main(["--output-dir", str(tmp_dir)])
            self.assertEqual(rc_gen, 0)

            # Byte-for-byte match against committed docs/ragetools-prs/
            for target in OUTPUT_DIR.iterdir():
                if target.is_file():
                    self.assertEqual(
                        (tmp_dir / target.name).read_text(encoding="utf-8"),
                        target.read_text(encoding="utf-8"),
                        f"Non-deterministic output for {target.name}",
                    )

            # Mutate one file -> --check must fail with DRIFT
            readme = tmp_dir / "README.md"
            readme.write_text(readme.read_text(encoding="utf-8") + "\n<!-- drift -->\n", encoding="utf-8")
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc_drift = GEN.main(["--output-dir", str(tmp_dir), "--check"])
            self.assertEqual(rc_drift, 1)
            self.assertIn("DRIFT:", err_buf.getvalue())

            # Delete one file -> --check must fail with MISSING
            (tmp_dir / "phase1-critical-45.json").unlink()
            err_buf2 = io.StringIO()
            with redirect_stderr(err_buf2):
                rc_missing = GEN.main(["--output-dir", str(tmp_dir), "--check"])
            self.assertEqual(rc_missing, 1)
            self.assertIn("MISSING:", err_buf2.getvalue())


    def test_partition_validation_and_cli_error_handling(self) -> None:
        with self.assertRaisesRegex(ValueError, "JSON must be an object"):
            GEN.partition_patches([])  # type: ignore[arg-type]

        with self.assertRaisesRegex(ValueError, "Unexpected input schema"):
            GEN.partition_patches({"schema": "wrong.v1", "patches": []})

        with self.assertRaisesRegex(ValueError, "Duplicate patch hash"):
            GEN.partition_patches(
                {
                    "schema": GEN.EXPECTED_INPUT_SCHEMA,
                    "patches": [
                        {"hash": "0x0000000000000001", "severity": "critical_crash_hazard"},
                        {"hash": "0x0000000000000001", "severity": "critical_crash_hazard"},
                    ],
                }
            )

        with self.assertRaisesRegex(ValueError, "Unmapped severity"):
            GEN.partition_patches(
                {
                    "schema": GEN.EXPECTED_INPUT_SCHEMA,
                    "patches": [{"hash": "0x0000000000000001", "severity": "unknown_sev"}],
                }
            )

        with self.assertRaisesRegex(ValueError, "Malformed patch record"):
            GEN.partition_patches(
                {
                    "schema": GEN.EXPECTED_INPUT_SCHEMA,
                    "patches": [{"hash": "0x0000000000000001"}],
                }
            )

        self.assertEqual(GEN._escape_md_cell("a|b\nc"), "a\\|b c")

        err_buf = io.StringIO()
        with redirect_stderr(err_buf):
            rc = GEN.main(["--input", "/nonexistent/ragetools-pr-patches.json", "--check"])
        self.assertEqual(rc, 1)
        self.assertIn("ERROR:", err_buf.getvalue())

if __name__ == "__main__":
    unittest.main()
