#!/usr/bin/env python3
"""Unit tests for scripts/export-vi-natives-patch.py (pure Python stdlib unittest)."""

from __future__ import annotations

import copy
import importlib.util
import io
import json
import pathlib
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "scripts" / "export-vi-natives-patch.py"
COMMITTED_PATCHES_PATH = REPO_ROOT / "docs" / "ragetools-pr-patches.json"
COMMITTED_DIFF_REPORT_PATH = REPO_ROOT / "docs" / "ragetools-diff-report.md"
COMMITTED_NATIVES_PATH = REPO_ROOT / "profiles" / "natives.1.0.2.1.json"


def _load_exporter_module():
    spec = importlib.util.spec_from_file_location("export_vi_natives_patch", SCRIPT_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


EXP = _load_exporter_module()


class TestHexNormalization(unittest.TestCase):
    def test_valid_hex_normalization(self) -> None:
        self.assertEqual(EXP.norm_hash("0x1a2b"), "0x0000000000001A2B")
        self.assertEqual(EXP.norm_hash("  0xffffffffffffffff  "), "0xFFFFFFFFFFFFFFFF")
        self.assertEqual(EXP.norm_rva("0x10"), "0x00000010")
        self.assertEqual(EXP.norm_rva("0xffffffff"), "0xFFFFFFFF")
        self.assertEqual(EXP.norm_va("0x140004b40"), "0x140004B40")

    def test_rejects_negative_overflow_and_malformed_hex(self) -> None:
        for bad in ("", "   ", "-0x1", "+0x1", "0xZZZ", "0x10000000000000000"):
            with self.assertRaises(ValueError):
                EXP.norm_hash(bad)
        for bad in ("", "-0x10", "+0x10", "0x100000000", "not_hex"):
            with self.assertRaises(ValueError):
                EXP.norm_rva(bad)
        for bad in ("", "-0x140000000", "0x10000000000000000"):
            with self.assertRaises(ValueError):
                EXP.norm_va(bad)


class TestClassificationAndHelpers(unittest.TestCase):
    def test_classify_discrepancy_records_and_severity(self) -> None:
        cats = EXP.classify_discrepancy_records(
            [
                ("shard1.json", {"category": "any_concrete_type_upgrade", "detail": "upgrades Any"}),
                (
                    "shard2.json",
                    {
                        "category": "return_type_mismatch",
                        "detail": "Upstream declares 1-cell `Any` return but writes 16B",
                    },
                ),
            ]
        )
        self.assertEqual(cats, ["multi_cell_struct_return", "any_concrete_type_upgrade"])
        self.assertEqual(EXP.resolve_severity(cats), "critical_crash_hazard")

        packed = EXP.classify_discrepancy_records(
            [
                (
                    "shard3.json",
                    {
                        "category": "packed_u8_pair_struct_abi",
                        "detail": "writes 16-bit pair leaving upper 32 bits untouched",
                    },
                )
            ]
        )
        self.assertEqual(packed, ["unzeroed_partial_return", "packed_vec2_or_u8_pair_abi"])
        self.assertEqual(EXP.resolve_severity(packed), "high_abi_mismatch")

    def test_classify_rejects_unknown_or_empty(self) -> None:
        with self.assertRaises(ValueError):
            EXP.classify_discrepancy_records([("s.json", {"category": "unknown_cat"})])
        with self.assertRaises(ValueError):
            EXP.classify_discrepancy_records([("s.json", {"categories": []})])

    def test_extract_impl_va_filters_profiler_helpers_and_noops(self) -> None:
        # Profiler helper VA is skipped in favor of real impl VA in prose
        va = EXP.extract_impl_va(
            [("s.json", {"impl_va": "0x140004B40", "detail": "calls impl `0x141234560`"})],
            [],
        )
        self.assertEqual(va, "0x141234560")

        # Pure NOOP prose mentioning profiler helper must return None
        noop_va = EXP.extract_impl_va(
            [
                (
                    "s.json",
                    {"detail": "Calls no implementation; only calls 0x140004B40"},
                )
            ],
            [],
        )
        self.assertIsNone(noop_va)

    def test_build_concise_note_dedups_and_truncates(self) -> None:
        long_detail = "word " * 120
        note = EXP.build_concise_note(
            [
                ("a.json", {"detail": "  First   note  "}),
                ("b.json", {"detail": "first note"}),
                ("c.json", {"details": long_detail}),
            ]
        )
        self.assertTrue(note.startswith("First note word "))
        self.assertLessEqual(len(note), 420)
        self.assertTrue(note.endswith("..."))

    def test_load_handlers_tsv_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            good = tmp_dir / "good.tsv"
            good.write_text("hash\trva\n0x1\t0x100\n", encoding="utf-8")
            self.assertEqual(EXP.load_handlers_tsv(good), {"0x0000000000000001": "0x00000100"})

            bad_cols = tmp_dir / "bad_cols.tsv"
            bad_cols.write_text("foo\tbar\n0x1\t0x100\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                EXP.load_handlers_tsv(bad_cols)

            missing_val = tmp_dir / "missing_val.tsv"
            missing_val.write_text("hash\trva\n0x1\t\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                EXP.load_handlers_tsv(missing_val)

            dup = tmp_dir / "dup.tsv"
            dup.write_text("hash\trva\n0x1\t0x100\n0x0000000000000001\t0x200\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                EXP.load_handlers_tsv(dup)


class TestCommittedCatalogVerification(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.committed_text = COMMITTED_PATCHES_PATH.read_text(encoding="utf-8")
        cls.committed_doc = json.loads(cls.committed_text)

    def _write_mutated(self, tmp_dir: pathlib.Path, doc: dict) -> pathlib.Path:
        out = tmp_dir / "patches.json"
        out.write_text(EXP.serialize_json(doc), encoding="utf-8", newline="\n")
        return out

    def test_verify_committed_catalog_passes(self) -> None:
        total, byte_len, sev = EXP.verify_committed_patch_catalog(
            COMMITTED_PATCHES_PATH,
            COMMITTED_DIFF_REPORT_PATH,
            COMMITTED_NATIVES_PATH,
        )
        self.assertEqual(total, 1051)
        self.assertGreater(byte_len, 100000)
        self.assertEqual(sev["critical_crash_hazard"], 45)
        self.assertEqual(sev["high_abi_mismatch"], 192)
        self.assertEqual(sev["medium_behavior_stub"], 361)
        self.assertEqual(sev["info_any_upgrade"], 453)

    def test_verify_rejects_inconsistent_severity_and_unsorted_categories(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)

            # Duplicate category on a patch
            dup_cat_doc = copy.deepcopy(self.committed_doc)
            first_cat = dup_cat_doc["patches"][0]["categories"][0]
            dup_cat_doc["patches"][0]["categories"] = [first_cat, first_cat]
            out = self._write_mutated(tmp_dir, dup_cat_doc)
            with self.assertRaisesRegex(ValueError, "duplicated or unsorted"):
                EXP.verify_committed_patch_catalog(
                    out, COMMITTED_DIFF_REPORT_PATH, COMMITTED_NATIVES_PATH
                )

            # Severity inconsistent with categories (swap severity of a critical patch to info
            # and adjust summary.by_severity so only per-patch severity check catches it)
            bad_sev_doc = copy.deepcopy(self.committed_doc)
            # Pick a patch at the end (info_any_upgrade) and give it a critical category
            last_patch = bad_sev_doc["patches"][-1]
            self.assertEqual(last_patch["severity"], "info_any_upgrade")
            last_patch["categories"] = ["multi_cell_struct_return"]
            out2 = self._write_mutated(tmp_dir, bad_sev_doc)
            with self.assertRaisesRegex(ValueError, "severity .* does not match categories"):
                EXP.verify_committed_patch_catalog(
                    out2, COMMITTED_DIFF_REPORT_PATH, COMMITTED_NATIVES_PATH
                )

    def test_verify_rejects_summary_namespace_and_alias_tampering(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)

            # Tamper impl_alias_groups
            bad_alias = copy.deepcopy(self.committed_doc)
            bad_alias["summary"]["impl_alias_groups"] = 999
            out = self._write_mutated(tmp_dir, bad_alias)
            with self.assertRaisesRegex(ValueError, "impl_alias_groups"):
                EXP.verify_committed_patch_catalog(
                    out, COMMITTED_DIFF_REPORT_PATH, COMMITTED_NATIVES_PATH
                )

            # Tamper summary.by_namespace count vs patches (even if diff report is bypassed later)
            bad_ns = copy.deepcopy(self.committed_doc)
            some_ns = next(iter(bad_ns["summary"]["by_namespace"]))
            bad_ns["summary"]["by_namespace"][some_ns]["structural"] += 1
            out2 = self._write_mutated(tmp_dir, bad_ns)
            with self.assertRaisesRegex(ValueError, "summary.by_namespace mismatch"):
                EXP.verify_committed_patch_catalog(
                    out2, COMMITTED_DIFF_REPORT_PATH, COMMITTED_NATIVES_PATH
                )

            # Non-canonical formatting (extra trailing blank line)
            non_canon = tmp_dir / "non_canon.json"
            non_canon.write_text(self.committed_text + "\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "not canonically serialized"):
                EXP.verify_committed_patch_catalog(
                    non_canon, COMMITTED_DIFF_REPORT_PATH, COMMITTED_NATIVES_PATH
                )


class TestSyntheticBuildAndCli(unittest.TestCase):
    def test_synthetic_build_export_and_cli_check_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            h_base1 = EXP.BASELINE_SIGNATURE_DIFFERS_HASHES[0]
            h_base2 = EXP.BASELINE_SIGNATURE_DIFFERS_HASHES[1]
            h_disc = "0x00000000000000AA"

            handlers_tsv = tmp_dir / "handlers.tsv"
            handlers_tsv.write_text(
                f"hash\trva\n"
                f"{h_base1}\t0x00001000\n"
                f"{h_base2}\t0x00002000\n"
                f"{h_disc}\t0x00003000\n",
                encoding="utf-8",
            )

            vi_natives = tmp_dir / "vi-natives.json"
            vi_natives.write_text(
                json.dumps(
                    {
                        "ENTITY": {
                            h_base1: {
                                "name": "BASE_ONE",
                                "params": [],
                                "return_type": "void",
                                "confidence": "signature-differs",
                                "research": {"rva": "0x00001000"},
                            },
                            h_base2: {
                                "name": "BASE_TWO",
                                "params": [],
                                "return_type": "void",
                                "confidence": "signature-differs",
                                "research": {"rva": "0x00002000"},
                            },
                        },
                        "MISC": {
                            h_disc: {
                                "name": "SYNTHETIC_STUB",
                                "params": [{"type": "int", "name": "a"}],
                                "return_type": "int",
                                "confidence": "high",
                                "research": {"rva": "0x00003000"},
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )

            shards_dir = tmp_dir / "shards"
            shards_dir.mkdir()
            (shards_dir / "spawner_models.json").write_text(
                json.dumps(
                    {
                        "entries": [
                            {"hash": h_base1, "sig": "() -> void", "evidence": "verified base1"},
                            {"hash": h_base2, "sig": "() -> void", "evidence": "verified base2"},
                        ],
                        "discrepancies": [],
                    }
                ),
                encoding="utf-8",
            )
            (shards_dir / "misc_shard.json").write_text(
                json.dumps(
                    {
                        "entries": [
                            {"hash": h_disc, "sig": "(int a) -> int", "evidence": "const 0"},
                        ],
                        "discrepancies": [
                            {
                                "hash": h_disc,
                                "category": "noop_stub",
                                "verified_sig": "() -> int",
                                "detail": "Always returns 0 without calling impl.",
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )

            diff_report = tmp_dir / "diff-report.md"
            diff_report.write_text(
                "\n".join(
                    [
                        "# Synthetic Diff Report",
                        "| `ENTITY` | 2 | 2 | 100.0% | 0 | 0 |",
                        "| `MISC` | 1 | 1 | 100.0% | 1 | 0 |",
                        "### 2.3 Signature Differs",
                        "| Native | Hash |",
                        "| --- | --- |",
                        f"| `ENTITY::BASE_ONE` | `{h_base1}` |",
                        f"| `ENTITY::BASE_TWO` | `{h_base2}` |",
                        "## 4. NOOP Stubs",
                        "| Namespace | Native | Hash |",
                        "| --- | --- | --- |",
                        f"| `MISC` | `SYNTHETIC_STUB` | `{h_disc}` |",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )

            out_json = tmp_dir / "out.json"
            stdout_buf = io.StringIO()
            with redirect_stdout(stdout_buf):
                rc = EXP.main(
                    [
                        "--vi-natives",
                        str(vi_natives),
                        "--handlers",
                        str(handlers_tsv),
                        "--shards-dir",
                        str(shards_dir),
                        "--diff-report",
                        str(diff_report),
                        "--out",
                        str(out_json),
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertTrue(out_json.is_file())
            exported = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(exported["summary"]["total_patches"], 1)
            self.assertEqual(exported["summary"]["baseline_signature_differs_confirmations"], 2)

            # --check against freshly generated file passes
            check_buf = io.StringIO()
            with redirect_stdout(check_buf):
                rc_check = EXP.main(
                    [
                        "--vi-natives",
                        str(vi_natives),
                        "--handlers",
                        str(handlers_tsv),
                        "--shards-dir",
                        str(shards_dir),
                        "--diff-report",
                        str(diff_report),
                        "--out",
                        str(out_json),
                        "--check",
                    ]
                )
            self.assertEqual(rc_check, 0)
            self.assertIn("is up to date", check_buf.getvalue())

    def test_cli_standalone_requires_check_and_handles_missing_files_cleanly(self) -> None:
        err_buf = io.StringIO()
        with redirect_stderr(err_buf):
            rc = EXP.main(["--standalone"])
        self.assertEqual(rc, 1)
        self.assertIn("--standalone requires --check", err_buf.getvalue())

        out_buf = io.StringIO()
        with redirect_stdout(out_buf):
            rc_ok = EXP.main(["--check", "--standalone"])
        self.assertEqual(rc_ok, 0)
        self.assertIn("standalone CI check", out_buf.getvalue())

        err_buf2 = io.StringIO()
        with redirect_stderr(err_buf2):
            rc_missing = EXP.main(["--check", "--standalone", "--out", "/nonexistent/patches.json"])
        self.assertEqual(rc_missing, 1)
        self.assertIn("ERROR:", err_buf2.getvalue())


if __name__ == "__main__":
    unittest.main()
