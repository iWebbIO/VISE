#!/usr/bin/env python3
"""Unit tests for scripts/profile-diff.py (pure Python stdlib unittest)."""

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
DIFF_SCRIPT_PATH = REPO_ROOT / "scripts" / "profile-diff.py"
REAL_NATIVES_PROFILE = REPO_ROOT / "profiles" / "natives.1.0.2.1.json"
REAL_BUILD_PROFILE = REPO_ROOT / "profiles" / "1.0.2.1.json"


def _load_profile_diff():
    spec = importlib.util.spec_from_file_location("profile_diff", DIFF_SCRIPT_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


profile_diff = _load_profile_diff()


class TestProfileDiffRealProfiles(unittest.TestCase):
    def test_real_natives_self_diff_zero_changes(self) -> None:
        self.assertTrue(REAL_NATIVES_PROFILE.is_file(), "profiles/natives.1.0.2.1.json missing")
        data = json.loads(REAL_NATIVES_PROFILE.read_text(encoding="utf-8"))
        report = profile_diff.diff_profiles(
            data,
            data,
            old_path=REAL_NATIVES_PROFILE.as_posix(),
            new_path=REAL_NATIVES_PROFILE.as_posix(),
        )
        self.assertEqual(report["schema"], "vise.profile_diff.v1")
        self.assertEqual(report["profile_kind"], "vise.native_map.v1")
        summary = report["summary"]
        self.assertEqual(summary["added"], 0)
        self.assertEqual(summary["removed"], 0)
        self.assertEqual(summary["renamed"], 0)
        self.assertEqual(summary["rehashed"], 0)
        self.assertEqual(summary["rva_shifted"], 0)
        self.assertEqual(summary["namespaces_affected"], 0)
        self.assertEqual(summary["breaking_changes"], 0)
        self.assertEqual(summary["warnings"], 0)
        self.assertFalse(summary["has_changes"])
        self.assertEqual(report["by_namespace"], {})
        self.assertEqual(report["warnings"], [])

    def test_real_build_profile_self_diff_zero_changes(self) -> None:
        self.assertTrue(REAL_BUILD_PROFILE.is_file(), "profiles/1.0.2.1.json missing")
        data = json.loads(REAL_BUILD_PROFILE.read_text(encoding="utf-8"))
        report = profile_diff.diff_profiles(data, data)
        self.assertEqual(report["profile_kind"], "vise.profile.v1")
        self.assertFalse(report["summary"]["has_changes"])
        self.assertEqual(report["summary"]["breaking_changes"], 0)

    def test_synthetic_modified_copy_of_1_0_2_1_natives(self) -> None:
        base = json.loads(REAL_NATIVES_PROFILE.read_text(encoding="utf-8"))
        # Take a deterministic slice of real 1.0.2.1 entries so the test stays fast.
        sample = {
            "schema": base["schema"],
            "build": "1.0.2.1",
            "natives": copy.deepcopy(base["natives"][:10]),
        }
        modified = copy.deepcopy(sample)
        modified["build"] = "1.0.3.0"

        # 0: Shift RVA by +0x1000
        old_rva_0 = int(modified["natives"][0]["rva"], 16)
        modified["natives"][0]["rva"] = f"0x{old_rva_0 + 0x1000:08X}"

        # 1: Shift RVA by +0x1000 and rename within same namespace
        old_rva_1 = int(modified["natives"][1]["rva"], 16)
        modified["natives"][1]["rva"] = f"0x{old_rva_1 + 0x1000:08X}"
        ns1, _ = modified["natives"][1]["name"].split("::", 1)
        modified["natives"][1]["name"] = f"{ns1}::RENAMED_HELPER"

        # 2: Rehash (same name, new 64-bit hash) -> breaking
        modified["natives"][2]["hash"] = "0xDEADBEEFCAFEBABE"

        # 3: Remove entry -> breaking
        removed_entry = modified["natives"].pop(3)

        # Add a brand new native -> non-breaking
        modified["natives"].append(
            {
                "hash": "0x1122334455667788",
                "name": "PATH::_NEW_LEONIDA_PATH_QUERY",
                "rva": "0x05001000",
            }
        )

        report = profile_diff.diff_profiles(sample, modified)
        summary = report["summary"]
        self.assertEqual(summary["added"], 1)
        self.assertEqual(summary["removed"], 1)
        self.assertEqual(summary["renamed"], 1)
        self.assertEqual(summary["rehashed"], 1)
        self.assertEqual(summary["rva_shifted"], 2)
        self.assertEqual(summary["breaking_changes"], 2)  # 1 removed + 1 rehashed
        self.assertTrue(summary["has_changes"])

        # Uniform +0x1000 RVA shift stats
        stats = report["rva_shift_stats"]
        self.assertEqual(stats["count"], 2)
        self.assertEqual(stats["dominant_delta"], 0x1000)
        self.assertEqual(stats["dominant_delta_hex"], "+0x1000")
        self.assertTrue(stats["uniform_shift"])

        # Verify namespace grouping
        self.assertIn("PATH", report["by_namespace"])
        self.assertEqual(len(report["by_namespace"]["PATH"]["added"]), 1)
        removed_ns = removed_entry["name"].split("::", 1)[0]
        self.assertIn(removed_ns, report["by_namespace"])
        self.assertEqual(
            report["by_namespace"][removed_ns]["removed"][0]["hash"],
            removed_entry["hash"],
        )

        codes = {w["code"] for w in report["warnings"]}
        self.assertIn("NATIVE_REMOVED", codes)
        self.assertIn("NATIVE_REHASHED", codes)


class TestProfileDiffAbiWarnings(unittest.TestCase):
    def test_abi_signature_return_and_param_breakages(self) -> None:
        old_profile = {
            "schema": "vise.native_map.v1",
            "build": "1.0.2.1",
            "natives": [
                {
                    "hash": "0x0000000000000001",
                    "name": "CAMERA::SET_CAM_COORD",
                    "rva": "0x04001000",
                    "return_type": "void",
                    "signature": "(int cam, Vector3 pos, BOOL p2) -> void",
                    "cell_count": 4,
                    "params": [
                        {"name": "cam", "type": "int"},
                        {"name": "pos", "type": "Vector3"},
                        {"name": "p2", "type": "BOOL"},
                    ],
                },
                {
                    "hash": "0x0000000000000002",
                    "name": "PATH::IS_POINT_ON_ROAD",
                    "rva": "0x04002000",
                    "return_type": "BOOL",
                    "params": [{"name": "pos", "type": "Vector3"}],
                },
                {
                    "hash": "0x0000000000000003",
                    "name": "MISC::_0x1234ABCD",
                    "rva": "0x04003000",
                },
                {
                    "hash": "0x0000000000000004",
                    "name": "ZONE::OLD_ZONE_HELPER",
                    "rva": "0x04004000",
                },
                {
                    "name": "ExampleInterface::SetLabel",
                    "interface_type_id": "0x00000100",
                    "method_slot": 1,
                },
            ],
        }
        new_profile = copy.deepcopy(old_profile)
        new_profile["build"] = "1.0.3.0"

        # Break return_type, signature, cell_count, and param types on CAMERA::SET_CAM_COORD
        new_profile["natives"][0]["return_type"] = "BOOL"
        new_profile["natives"][0]["signature"] = "(int cam, Vector3 pos) -> BOOL"
        new_profile["natives"][0]["cell_count"] = 3
        new_profile["natives"][0]["params"] = [
            {"name": "cam", "type": "int"},
            {"name": "pos", "type": "Vector3"},
        ]

        # Non-breaking param rename only on PATH::IS_POINT_ON_ROAD
        new_profile["natives"][1]["params"] = [{"name": "worldPos", "type": "Vector3"}]

        # Unnamed _0x promotion across namespaces (non-breaking)
        new_profile["natives"][2]["name"] = "MAP::_TRY_GET_ZONE_AT_COORD"

        # Named native moved across namespaces (warning, non-breaking)
        new_profile["natives"][3]["name"] = "MAP::NEW_ZONE_HELPER"

        # Interface method slot changed -> breaking
        new_profile["natives"][4]["method_slot"] = 2

        report = profile_diff.diff_profiles(old_profile, new_profile)
        by_code = {w["code"]: w for w in report["warnings"]}

        self.assertIn("RETURN_TYPE_CHANGED", by_code)
        self.assertEqual(by_code["RETURN_TYPE_CHANGED"]["severity"], "breaking")
        self.assertIn("SIGNATURE_CHANGED", by_code)
        self.assertIn("CELL_COUNT_CHANGED", by_code)
        self.assertIn("PARAMS_ABI_CHANGED", by_code)
        self.assertIn("METHOD_SLOT_CHANGED", by_code)
        self.assertEqual(by_code["METHOD_SLOT_CHANGED"]["severity"], "breaking")

        self.assertIn("PARAM_NAMES_CHANGED", by_code)
        self.assertEqual(by_code["PARAM_NAMES_CHANGED"]["severity"], "warning")
        self.assertIn("NAMESPACE_CHANGED", by_code)
        self.assertEqual(by_code["NAMESPACE_CHANGED"]["severity"], "warning")

        # 5 breaking: return_type, signature, cell_count, params_abi, method_slot
        self.assertEqual(report["summary"]["breaking_changes"], 5)
        self.assertEqual(report["summary"]["warnings"], 2)


class TestProfileDiffBuildProfile(unittest.TestCase):
    def test_build_profile_hooks_and_capabilities_diff(self) -> None:
        old_bp = json.loads(REAL_BUILD_PROFILE.read_text(encoding="utf-8"))
        old_bp["capabilities"] = ["script_tick", "natives"]
        new_bp = copy.deepcopy(old_bp)
        new_bp["build"] = "1.0.3.0"
        new_bp["sha256"] = "a" * 64
        new_bp["pe_image_size"] = old_bp["pe_image_size"] + 0x10000
        new_bp["capabilities"] = ["script_tick", "overlay"]
        new_bp["hooks"]["script_tick"]["rva"] = "0x03DF2550"
        new_bp["hooks"]["script_tick"]["prologue"] = "48 89 5C 24 08"
        new_bp["hooks"]["script_tick"]["patch_len"] = 14
        new_bp["patterns"] = {
            "native_table": {"rva": "0x0A100000", "pattern": "48 8B 05 ? ? ? ?"}
        }

        report = profile_diff.diff_profiles(old_bp, new_bp)
        self.assertEqual(report["profile_kind"], "vise.profile.v1")
        self.assertEqual(report["capabilities"]["added"], ["overlay"])
        self.assertEqual(report["capabilities"]["removed"], ["natives"])
        self.assertEqual(report["summary"]["added"], 1)
        self.assertEqual(report["summary"]["rva_shifted"], 1)

        codes = {w["code"] for w in report["warnings"]}
        self.assertIn("CAPABILITY_REMOVED", codes)
        self.assertIn("PROLOGUE_CHANGED", codes)
        self.assertIn("PATCH_LEN_CHANGED", codes)
        self.assertEqual(report["summary"]["breaking_changes"], 3)


class TestProfileDiffCli(unittest.TestCase):
    def test_cli_outputs_and_fail_on_breaking(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            old_p = tmp_dir / "old.json"
            new_ok = tmp_dir / "new_ok.json"
            new_brk = tmp_dir / "new_brk.json"
            md_out = tmp_dir / "diff.md"
            json_out = tmp_dir / "diff.json"

            base = {
                "schema": "vise.native_map.v1",
                "build": "1.0.2.1",
                "natives": [
                    {
                        "hash": "0x5192505EB68D5FDD",
                        "name": "AICOVERPOINT::TASK_ENTER_COVER",
                        "rva": "0x04BF9EF0",
                    }
                ],
            }
            shifted = copy.deepcopy(base)
            shifted["build"] = "1.0.2.2"
            shifted["natives"][0]["rva"] = "0x04BFAEF0"

            broken = copy.deepcopy(base)
            broken["build"] = "1.0.3.0"
            broken["natives"] = []

            old_p.write_text(json.dumps(base), encoding="utf-8")
            new_ok.write_text(json.dumps(shifted), encoding="utf-8")
            new_brk.write_text(json.dumps(broken), encoding="utf-8")

            # Non-breaking RVA shift passes --fail-on-breaking with exit 0
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = profile_diff.main(
                    [
                        str(old_p),
                        str(new_ok),
                        "--markdown-out",
                        str(md_out),
                        "--json-out",
                        str(json_out),
                        "--format",
                        "quiet",
                        "--fail-on-breaking",
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertEqual(buf.getvalue(), "")
            self.assertTrue(md_out.is_file())
            self.assertTrue(json_out.is_file())
            md_text = md_out.read_text(encoding="utf-8")
            self.assertIn("VISE Profile Diff Report", md_text)
            self.assertIn("RVA SHIFT", md_text)
            parsed_json = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertEqual(parsed_json["summary"]["rva_shifted"], 1)
            self.assertEqual(parsed_json["summary"]["breaking_changes"], 0)

            # Breaking removal fails --fail-on-breaking with exit 2
            with redirect_stdout(io.StringIO()):
                rc_brk = profile_diff.main(
                    [str(old_p), str(new_brk), "--format", "quiet", "--fail-on-breaking"]
                )
            self.assertEqual(rc_brk, 2)

            # Mismatched schema returns exit 1
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc_err = profile_diff.main(
                    [str(REAL_BUILD_PROFILE), str(old_p), "--format", "quiet"]
                )
            self.assertEqual(rc_err, 1)
            self.assertIn("mismatched profile schemas", err_buf.getvalue())



class TestProfileDiffHardening(unittest.TestCase):
    def test_rejects_negative_and_overflow_hex_bounds(self) -> None:
        self.assertIsNone(profile_diff._norm_hex64("-0x1"))
        self.assertIsNone(profile_diff._norm_hex64("0x10000000000000000"))
        self.assertIsNone(profile_diff._norm_rva("-0x10"))
        self.assertIsNone(profile_diff._norm_rva("0x100000000"))
        self.assertIsNone(profile_diff._parse_rva_int("-0x10"))
        self.assertIsNone(profile_diff._parse_rva_int("0x100000000"))
        self.assertEqual(profile_diff._norm_hex64("0xFFFFFFFFFFFFFFFF"), "0xFFFFFFFFFFFFFFFF")
        self.assertEqual(profile_diff._norm_rva("0xFFFFFFFF"), "0xFFFFFFFF")

    def test_duplicate_hash_emits_warning_and_dominant_delta_tiebreak_is_deterministic(self) -> None:
        old_p = {
            "schema": "vise.native_map.v1",
            "build": "1.0.2.1",
            "natives": [
                {"hash": "0x0000000000000001", "name": "MISC::ONE", "rva": "0x00001000"},
                {"hash": "0x0000000000000001", "name": "MISC::ONE_DUP", "rva": "0x00001000"},
                {"hash": "0x0000000000000002", "name": "MISC::TWO", "rva": "0x00002000"},
            ],
        }
        new_p = {
            "schema": "vise.native_map.v1",
            "build": "1.0.2.2",
            "natives": [
                # Tied RVA deltas: +0x200 vs +0x100 -> deterministic tie-break picks +0x100
                {"hash": "0x0000000000000001", "name": "MISC::ONE_DUP", "rva": "0x00001200"},
                {"hash": "0x0000000000000002", "name": "MISC::TWO", "rva": "0x00002100"},
            ],
        }
        report = profile_diff.diff_profiles(old_p, new_p)
        codes = [w["code"] for w in report["warnings"]]
        self.assertIn("DUPLICATE_NATIVE_HASH", codes)
        self.assertEqual(report["rva_shift_stats"]["dominant_delta"], 0x100)
        self.assertEqual(report["rva_shift_stats"]["dominant_delta_hex"], "+0x100")

    def test_malformed_capabilities_rejected_and_markdown_cells_escaped(self) -> None:
        old_bp = {"schema": "vise.profile.v1", "build": "1.0.2.1", "capabilities": "script_tick"}
        new_bp = {"schema": "vise.profile.v1", "build": "1.0.3.0", "capabilities": ["script_tick"]}
        with self.assertRaisesRegex(ValueError, "capabilities"):
            profile_diff.diff_profiles(old_bp, new_bp)

        # Markdown pipe/newline escaping in warning table cells
        old_nm = {
            "schema": "vise.native_map.v1",
            "build": "1.0.2.1",
            "natives": [
                {
                    "hash": "0x0000000000000001",
                    "name": "MISC::PIPE_TEST",
                    "rva": "0x00001000",
                    "signature": "(int a|b)\n-> void",
                }
            ],
        }
        new_nm = copy.deepcopy(old_nm)
        new_nm["natives"][0]["signature"] = "(int a|c) -> int"
        report = profile_diff.diff_profiles(old_nm, new_nm)
        md = profile_diff.render_markdown(report)
        self.assertIn("a\\|c", md)
        self.assertNotIn("(int a|c)", md)

if __name__ == "__main__":
    unittest.main()
