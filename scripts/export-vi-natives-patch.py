#!/usr/bin/env python3
"""Export a deterministic, machine-importable GTA VI 1.0.2.1 ABI patch catalog
for upstreaming to ragetools/vi-natives.

Cross-references:
  - F:\\temp\\gta6_re\\vi-natives.json   (upstream ragetools/vi-natives snapshot)
  - F:\\temp\\gta6_re\\handlers.tsv      (verified 1.0.2.1 handler RVAs)
  - F:\\temp\\gta6_re\\shards\\*.json    (all 15 x64 disassembly audit shards)
  - docs/ragetools-diff-report.md        (master human-readable ABI diff report)

Generates:
  - docs/ragetools-pr-patches.json       (vise.vi-natives-abi-audit.v1)
"""

from __future__ import annotations

import argparse
import collections
import csv
import json
import re
import sys
from pathlib import Path
from typing import Any

SCHEMA_ID = "vise.vi-natives-abi-audit.v1"
GAME_BUILD = "xboxsx-930 (1.0.2.1)"
BINARY_NAME = "game_scarlett_master.exe"
IMAGE_BASE = "0x140000000"

# Profiler enter/exit helpers used by every RAGE native stub; never treat these
# as native implementation callees when scanning prose evidence strings.
PROFILER_HELPER_VAS: frozenset[str] = frozenset(
    {
        "0x140004B40",
        "0x144D9DAB0",
    }
)

# Baseline spawner_models.json entries that resolve upstream `signature-differs`
# flags outside the 9 deep/sweep discrepancy arrays (total = 9 + 2 = 11 / 11).
BASELINE_SIGNATURE_DIFFERS_HASHES: tuple[str, ...] = (
    "0x62D7F2A8EC299D67",
    "0xB5D931480F975EE7",
)

# Canonical categories ordered by engineering impact (matching Sections 1.1..7.3
# of docs/ragetools-diff-report.md).
CATEGORY_ORDER: tuple[str, ...] = (
    "multi_cell_struct_return",
    "out_ptr_or_split_handle_mismatch",
    "unzeroed_partial_return",
    "misnamed_or_misattributed",
    "u64_width_mismatch",
    "avx2_byval_struct_param",
    "packed_vec2_or_u8_pair_abi",
    "signature_differs_resolved",
    "noop_or_const_stub",
    "skipped_internal_slot",
    "hard_scalar_or_vector_type_mismatch",
    "unused_trailing_params",
    "scenario_point_16b_low_qword",
    "u32_zext_return_vs_int",
    "any_concrete_type_upgrade",
)
CATEGORY_RANK: dict[str, int] = {cat: idx for idx, cat in enumerate(CATEGORY_ORDER)}

# Mapping from docs/ragetools-diff-report.md section ID to canonical category.
REPORT_SECTION_TO_CATEGORY: dict[str, str] = {
    "1.1": "multi_cell_struct_return",
    "1.2": "out_ptr_or_split_handle_mismatch",
    "1.3": "unzeroed_partial_return",
    "2.1": "misnamed_or_misattributed",
    "2.3": "signature_differs_resolved",
    "3": "u64_width_mismatch",
    "4": "noop_or_const_stub",
    "5.1": "avx2_byval_struct_param",
    "5.2": "packed_vec2_or_u8_pair_abi",
    "6.1": "skipped_internal_slot",
    "6.2": "unused_trailing_params",
    "6.3": "scenario_point_16b_low_qword",
    "7.1": "hard_scalar_or_vector_type_mismatch",
    "7.2": "u32_zext_return_vs_int",
}

SEVERITY_ORDER: tuple[str, ...] = (
    "critical_crash_hazard",
    "high_abi_mismatch",
    "medium_behavior_stub",
    "info_any_upgrade",
)
SEVERITY_RANK: dict[str, int] = {sev: idx for idx, sev in enumerate(SEVERITY_ORDER)}

CATEGORY_SEVERITY: dict[str, str] = {
    "multi_cell_struct_return": "critical_crash_hazard",
    "out_ptr_or_split_handle_mismatch": "critical_crash_hazard",
    "unzeroed_partial_return": "high_abi_mismatch",
    "misnamed_or_misattributed": "high_abi_mismatch",
    "u64_width_mismatch": "high_abi_mismatch",
    "avx2_byval_struct_param": "high_abi_mismatch",
    "packed_vec2_or_u8_pair_abi": "high_abi_mismatch",
    "signature_differs_resolved": "medium_behavior_stub",
    "noop_or_const_stub": "medium_behavior_stub",
    "skipped_internal_slot": "medium_behavior_stub",
    "hard_scalar_or_vector_type_mismatch": "medium_behavior_stub",
    "unused_trailing_params": "medium_behavior_stub",
    "scenario_point_16b_low_qword": "medium_behavior_stub",
    "u32_zext_return_vs_int": "medium_behavior_stub",
    "any_concrete_type_upgrade": "info_any_upgrade",
}

HEX_VA_RE = re.compile(r"^0x[0-9A-Fa-f]{8,16}$")
IMPL_VA_TEXT_RE = re.compile(
    r"(?:->\s*calls|calls\s+impl|calls|callee|impl|jumps\s+to)\s+`?(0x14[0-9A-Fa-f]{7})`?",
    re.IGNORECASE,
)


def _parse_uint_hex(value: str, *, max_value: int, label: str) -> int:
    if not isinstance(value, str):
        raise ValueError(f"Invalid {label}: expected hex string, got {type(value).__name__}")
    raw = value.strip()
    if not raw or raw.startswith(("+", "-")):
        raise ValueError(f"Invalid {label}: {value!r}")
    parsed = int(raw, 16)
    if parsed < 0 or parsed > max_value:
        raise ValueError(f"Out-of-range {label}: {value!r}")
    return parsed


def norm_hash(value: str) -> str:
    parsed = _parse_uint_hex(value, max_value=0xFFFFFFFFFFFFFFFF, label="64-bit hash")
    return f"0x{parsed:016X}"


def norm_rva(value: str) -> str:
    parsed = _parse_uint_hex(value, max_value=0xFFFFFFFF, label="32-bit RVA")
    return f"0x{parsed:08X}"


def norm_va(value: str) -> str:
    parsed = _parse_uint_hex(value, max_value=0xFFFFFFFFFFFFFFFF, label="64-bit VA")
    return f"0x{parsed:09X}"


def format_upstream_sig(entry: dict[str, Any]) -> str:
    params = entry.get("params") or []
    parts = [f"{p['type']} {p['name']}".strip() for p in params]
    ret = entry.get("return_type", "void")
    return f"({', '.join(parts)}) -> {ret}"


def load_handlers_tsv(path: Path) -> dict[str, str]:
    handlers: dict[str, str] = {}
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle, delimiter="\t")
        fieldnames = reader.fieldnames or []
        if "hash" not in fieldnames or "rva" not in fieldnames:
            raise ValueError(f"Missing required 'hash'/'rva' columns in {path}")
        for line_no, row in enumerate(reader, start=2):
            raw_hash = row.get("hash")
            raw_rva = row.get("rva")
            if raw_hash is None or raw_rva is None or not raw_hash.strip() or not raw_rva.strip():
                raise ValueError(f"Missing hash or rva value at {path}:{line_no}")
            h = norm_hash(raw_hash)
            rva = norm_rva(raw_rva)
            if h in handlers:
                raise ValueError(f"Duplicate hash {h} in {path}")
            handlers[h] = rva
    return handlers


def load_vi_natives(path: Path) -> tuple[dict[str, tuple[str, dict[str, Any]]], dict[str, int]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    by_hash: dict[str, tuple[str, dict[str, Any]]] = {}
    ns_totals: dict[str, int] = {}
    for namespace, entries in sorted(data.items()):
        ns_totals[namespace] = len(entries)
        for raw_hash, info in entries.items():
            h = norm_hash(raw_hash)
            if h in by_hash:
                raise ValueError(f"Duplicate hash {h} in {path}")
            by_hash[h] = (namespace, info)
    return by_hash, ns_totals


def load_shards(
    shards_dir: Path,
) -> tuple[
    dict[str, list[tuple[str, dict[str, Any]]]],
    dict[str, list[tuple[str, dict[str, Any]]]],
    list[dict[str, Any]],
    int,
]:
    shard_paths = sorted(shards_dir.glob("*.json"))
    if not shard_paths:
        raise FileNotFoundError(f"No shard JSON files found in {shards_dir}")

    entries_by_hash: dict[str, list[tuple[str, dict[str, Any]]]] = collections.defaultdict(list)
    disc_by_hash: dict[str, list[tuple[str, dict[str, Any]]]] = collections.defaultdict(list)
    raw_alias_groups: dict[str, set[str]] = collections.defaultdict(set)

    for shard_path in shard_paths:
        shard_name = shard_path.name
        payload = json.loads(shard_path.read_text(encoding="utf-8"))

        for entry in payload.get("entries", []):
            h = norm_hash(entry["hash"])
            entries_by_hash[h].append((shard_name, entry))

        for disc in payload.get("discrepancies", []):
            h = norm_hash(disc["hash"])
            disc_by_hash[h].append((shard_name, disc))

        aliases = payload.get("impl_aliases")
        if isinstance(aliases, list):
            for grp in aliases:
                va_raw = grp.get("final_impl_va") or grp.get("resolved_impl_va")
                if not va_raw:
                    continue
                va = norm_va(va_raw)
                members = grp.get("natives") or grp.get("members") or []
                for m in members:
                    if isinstance(m, dict) and "hash" in m:
                        raw_alias_groups[va].add(norm_hash(m["hash"]))
                    elif isinstance(m, str):
                        for hm in re.findall(r"0x[0-9A-Fa-f]{16}", m):
                            raw_alias_groups[va].add(norm_hash(hm))
        elif isinstance(aliases, dict):
            for va_raw, members in aliases.items():
                va = norm_va(va_raw)
                for m in members:
                    if isinstance(m, dict) and "hash" in m:
                        raw_alias_groups[va].add(norm_hash(m["hash"]))
                    elif isinstance(m, str):
                        for hm in re.findall(r"0x[0-9A-Fa-f]{16}", m):
                            raw_alias_groups[va].add(norm_hash(hm))

    alias_groups = [
        {"final_impl_va": va, "hashes": sorted(hashes)}
        for va, hashes in sorted(raw_alias_groups.items())
        if len(hashes) >= 2
    ]
    return entries_by_hash, disc_by_hash, alias_groups, len(shard_paths)


def classify_discrepancy_records(recs: list[tuple[str, dict[str, Any]]]) -> list[str]:
    cats: set[str] = set()
    for _shard, rec in recs:
        raw_cats = rec.get("categories")
        if raw_cats is None:
            if "category" in rec:
                raw_cats = [rec["category"]]
            else:
                raw_cats = [rec.get("discrepancy_type", "")]
        if isinstance(raw_cats, str):
            raw_cats = [raw_cats]

        detail = str(rec.get("detail") or rec.get("details") or "")
        dl = detail.lower()

        for rc in raw_cats:
            if rc in ("return_any_is_16byte", "return_multi_cell_struct"):
                cats.add("multi_cell_struct_return")
            elif rc == "return_type_mismatch" and (
                "1-cell `any` return" in dl or "1-cell any return" in dl
            ):
                cats.add("multi_cell_struct_return")
            elif rc == "avx2_struct_by_value" and "return writes 80-byte" in dl:
                cats.add("multi_cell_struct_return")
            elif (
                rc == "any_concrete_type_upgrade"
                and "returns 16-byte script-tag scope handle" in dl
            ):
                cats.add("multi_cell_struct_return")
                cats.add("any_concrete_type_upgrade")
            elif rc == "any_merged_16byte_handle":
                cats.add("out_ptr_or_split_handle_mismatch")
            elif rc == "scenario_point_16b_handle_abi" and "p0+p1" in dl:
                cats.add("out_ptr_or_split_handle_mismatch")
            elif rc == "param_type_mismatch" and (
                "loaded as 16-byte `xmmword`" in dl
                or "64-bit pointer/handle, not 32-bit int" in dl
                or "two 64-bit out-pointers" in dl
            ):
                cats.add("out_ptr_or_split_handle_mismatch")
            elif rc in (
                "return_unzeroed_sub64",
                "return_12b_partial_struct",
                "packed_u16_partial_return",
            ):
                cats.add("unzeroed_partial_return")
            elif (
                rc == "return_type_mismatch"
                and "without zero-clearing upper 32 bits" in dl
            ):
                cats.add("unzeroed_partial_return")
            elif rc == "packed_u8_pair_struct_abi":
                cats.add("packed_vec2_or_u8_pair_abi")
                if "upper 32 bits untouched" in dl:
                    cats.add("unzeroed_partial_return")
            elif rc in (
                "misnamed_alias",
                "misidentified_or_const_hash",
                "label_resolution_and_upgrade",
            ):
                cats.add("misnamed_or_misattributed")
            elif rc == "misattributed_namespace_and_skipped_arg":
                cats.add("misnamed_or_misattributed")
                cats.add("skipped_internal_slot")
            elif rc in ("signature_differs_resolved", "signature_differs_confirmed"):
                cats.add("signature_differs_resolved")
            elif rc in (
                "u64_hash_vs_32bit",
                "param_width_64bit_mismatch",
                "u64_model_hash_vs_32bit_hash",
                "u64_model_or_asset_hash_vs_32bit_hash",
                "u64_asset_hash_vs_32bit_hash",
                "return_width_64bit_mismatch",
                "u64_model_hash_and_u8_enum_return",
            ):
                cats.add("u64_width_mismatch")
            elif rc == "u64_hash_and_ignored_trailing_arg":
                cats.add("u64_width_mismatch")
                cats.add("unused_trailing_params")
            elif rc in (
                "noop_stub",
                "noop_const_stub",
                "noop_void_stub",
                "const_return_after_call",
                "const_return",
                "hardcoded_return_value",
                "hardcoded_zero_return",
                "noop_constant_return",
                "inline_passthrough_stub",
                "constant_return_stub",
            ):
                cats.add("noop_or_const_stub")
            elif rc == "noop_stub_and_ignored_args":
                cats.add("noop_or_const_stub")
                cats.add("unused_trailing_params")
            elif rc in (
                "avx2_struct_by_value",
                "struct_copy_abi",
                "byval_avx2_struct_abi",
            ):
                cats.add("avx2_byval_struct_param")
            elif rc in (
                "param_float_is_vec2",
                "packed_vector2_vs_float",
                "packed_vector2_abi",
            ):
                cats.add("packed_vec2_or_u8_pair_abi")
            elif rc == "param_type_mismatch" and (
                "packed 64-bit `vector2`" in dl
                or "packed xy floats" in dl
                or "vmovsd" in dl
            ):
                cats.add("packed_vec2_or_u8_pair_abi")
            elif rc in (
                "skipped_internal_slot",
                "ignored_arg_slot",
                "skipped_middle_or_leading_args",
            ):
                cats.add("skipped_internal_slot")
            elif rc in (
                "unused_trailing_params",
                "ignored_trailing_args",
                "unused_arg_slot",
            ):
                cats.add("unused_trailing_params")
            elif rc in (
                "handle_16b_low_qword_abi",
                "scenario_point_16b_handle_abi",
                "scenario_handle_half_read",
            ):
                cats.add("scenario_point_16b_low_qword")
            elif rc == "param_type_mismatch" and "reads only 8-byte" in dl:
                cats.add("scenario_point_16b_low_qword")
            elif rc in (
                "param_type_mismatch",
                "return_type_mismatch",
                "narrow_u8_u16_arg",
            ):
                cats.add("hard_scalar_or_vector_type_mismatch")
            elif rc in ("u32_zext_return_vs_int", "u32_hash_return_vs_int"):
                cats.add("u32_zext_return_vs_int")
            elif rc in (
                "any_concrete_type_upgrade",
                "any_resolved_concrete",
                "any_type_resolved",
            ):
                cats.add("any_concrete_type_upgrade")
            else:
                raise ValueError(f"Unmapped raw discrepancy category: {rc!r} ({detail[:80]})")

    if not cats:
        raise ValueError("Discrepancy record produced empty category set")
    return sorted(cats, key=lambda c: CATEGORY_RANK[c])


def resolve_severity(categories: list[str]) -> str:
    return min(
        (CATEGORY_SEVERITY[c] for c in categories),
        key=lambda s: SEVERITY_RANK[s],
    )


def extract_impl_va(
    disc_recs: list[tuple[str, dict[str, Any]]],
    entry_recs: list[tuple[str, dict[str, Any]]],
) -> str | None:
    for _shard, rec in disc_recs:
        iv = rec.get("impl_va")
        if iv and HEX_VA_RE.match(str(iv)):
            va = norm_va(str(iv))
            if va not in PROFILER_HELPER_VAS:
                return va

    for _shard, entry in entry_recs:
        iv = entry.get("impl_va")
        if iv and HEX_VA_RE.match(str(iv)):
            va = norm_va(str(iv))
            if va not in PROFILER_HELPER_VAS:
                return va

    # Fallback for shards without a dedicated impl_va field (e.g., re_combat_law_deep.json)
    # while carefully skipping pure NOOP descriptions that mention profiler lock helpers.
    texts = [
        str(rec.get("detail") or rec.get("details") or "") for _s, rec in disc_recs
    ] + [str(entry.get("evidence") or "") for _s, entry in entry_recs]
    for text in texts:
        tl = text.lower()
        if "calls no implementation" in tl or "no impl call" in tl or "no implementation call" in tl:
            continue
        for match in IMPL_VA_TEXT_RE.finditer(text):
            va = norm_va(match.group(1))
            if va not in PROFILER_HELPER_VAS:
                return va
    return None


def pick_verified_sig(
    disc_recs: list[tuple[str, dict[str, Any]]],
    entry_recs: list[tuple[str, dict[str, Any]]],
) -> str:
    for _shard, rec in disc_recs:
        sig = rec.get("verified_disasm_sig") or rec.get("verified_sig")
        if sig:
            return str(sig).strip()
    for _shard, entry in entry_recs:
        sig = entry.get("sig")
        if sig:
            return str(sig).strip()
    raise ValueError("Missing verified x64 signature across shard records")


def build_concise_note(disc_recs: list[tuple[str, dict[str, Any]]]) -> str:
    parts: list[str] = []
    seen_norm: set[str] = set()
    for _shard, rec in disc_recs:
        raw = str(rec.get("detail") or rec.get("details") or "").strip()
        if not raw:
            continue
        cleaned = re.sub(r"\s+", " ", raw)
        key = cleaned.lower()
        if key in seen_norm:
            continue
        seen_norm.add(key)
        parts.append(cleaned)
    note = " ".join(parts)
    if len(note) > 420:
        note = note[:417].rstrip(" ;,") + "..."
    return note


def parse_diff_report_sections(
    report_path: Path,
) -> tuple[dict[str, set[str]], dict[str, tuple[int, int]]]:
    text = report_path.read_text(encoding="utf-8")
    section: str | None = None
    section_hashes: dict[str, set[str]] = collections.defaultdict(set)
    ns_counts: dict[str, tuple[int, int]] = {}

    for line in text.splitlines():
        m_cov = re.match(
            r"^\|\s*`([A-Z0-9_]+)`\s*\|\s*(\d+)\s*\|\s*(\d+)\s*\|\s*100\.0%\s*\|\s*(\d+)\s*\|\s*(\d+)\s*\|",
            line,
        )
        if m_cov:
            ns_counts[m_cov.group(1)] = (int(m_cov.group(4)), int(m_cov.group(5)))

        m_sec = re.match(r"^#{2,3}\s+([0-9]+(?:\.[0-9]+)?)\.?\s+(.*)$", line)
        if m_sec:
            section = m_sec.group(1)
            continue

        if section and line.startswith("|"):
            if (
                line.startswith("| ---")
                or line.startswith("| :---")
                or "| Hash |" in line
                or "| Native |" in line
                or "| Final Impl VA |" in line
            ):
                continue
            cols = [c.strip() for c in line.split("|")[1:-1]]
            if section == "2.2" and len(cols) >= 2:
                for hm in re.findall(r"0x[0-9A-Fa-f]{16}", cols[1]):
                    section_hashes[section].add(norm_hash(hm))
            elif section == "4" and len(cols) >= 3:
                hm = re.search(r"0x[0-9A-Fa-f]{16}", cols[2])
                if hm:
                    section_hashes[section].add(norm_hash(hm.group(0)))
            elif len(cols) >= 2:
                hm = re.search(r"0x[0-9A-Fa-f]{16}", cols[1])
                if hm:
                    section_hashes[section].add(norm_hash(hm.group(0)))

    return section_hashes, ns_counts


def build_export_document(
    vi_natives_path: Path,
    handlers_path: Path,
    shards_dir: Path,
    diff_report_path: Path,
) -> dict[str, Any]:
    handlers = load_handlers_tsv(handlers_path)
    vn_by_hash, ns_totals = load_vi_natives(vi_natives_path)
    entries_by_hash, disc_by_hash, raw_alias_groups, shard_count = load_shards(shards_dir)

    # Verify 100.0% catalog coverage across all 6,829 natives and 58 namespaces.
    if not handlers:
        raise ValueError("handlers.tsv contains no native entries")
    if len(handlers) != len(vn_by_hash):
        raise ValueError(
            f"handlers.tsv count ({len(handlers)}) != vi-natives.json count ({len(vn_by_hash)})"
        )
    if set(handlers.keys()) != set(vn_by_hash.keys()):
        raise ValueError("Hash set mismatch between handlers.tsv and vi-natives.json")
    if set(entries_by_hash.keys()) != set(handlers.keys()):
        missing = sorted(set(handlers.keys()) - set(entries_by_hash.keys()))
        extra = sorted(set(entries_by_hash.keys()) - set(handlers.keys()))
        raise ValueError(
            f"Shard coverage mismatch: missing={len(missing)}, extra={len(extra)}"
        )

    for h, (ns, info) in vn_by_hash.items():
        research = info.get("research")
        if not isinstance(research, dict) or "rva" not in research:
            raise ValueError(f"Missing research.rva for {ns}::{info.get('name', '?')} ({h})")
        vn_rva = norm_rva(research["rva"])
        if vn_rva != handlers[h]:
            raise ValueError(
                f"RVA mismatch for {ns}::{info['name']} ({h}): "
                f"vi-natives={vn_rva} vs handlers.tsv={handlers[h]}"
            )

    # Build deduplicated patch list (1 entry per unique discrepant native hash).
    patches: list[dict[str, Any]] = []
    hashes_by_category: dict[str, set[str]] = collections.defaultdict(set)
    ns_structural: collections.Counter[str] = collections.Counter()
    ns_pure_any: collections.Counter[str] = collections.Counter()

    for h, recs in disc_by_hash.items():
        if h not in handlers or h not in vn_by_hash:
            raise ValueError(f"Discrepancy hash {h} missing from handlers.tsv or vi-natives.json")

        namespace, vn_info = vn_by_hash[h]
        rva = handlers[h]
        name = str(vn_info["name"])
        upstream_confidence = str(vn_info.get("confidence", ""))
        categories = classify_discrepancy_records(recs)
        severity = resolve_severity(categories)
        upstream_sig = format_upstream_sig(vn_info)
        verified_sig = pick_verified_sig(recs, entries_by_hash[h])
        impl_va = extract_impl_va(recs, entries_by_hash[h])
        note = build_concise_note(recs)

        for cat in categories:
            hashes_by_category[cat].add(h)

        if severity == "info_any_upgrade":
            ns_pure_any[namespace] += 1
        else:
            ns_structural[namespace] += 1

        patch: dict[str, Any] = {
            "hash": h,
            "rva": rva,
            "namespace": namespace,
            "name": name,
            "upstream_confidence": upstream_confidence,
            "severity": severity,
            "categories": categories,
            "upstream_sig": upstream_sig,
            "verified_x64_sig": verified_sig,
        }
        if impl_va is not None:
            patch["impl_va"] = impl_va
        patch["note"] = note
        patches.append(patch)

    patches.sort(
        key=lambda p: (
            SEVERITY_RANK[p["severity"]],
            p["namespace"],
            p["name"],
            p["hash"],
        )
    )

    # Enrich shared implementation alias groups (Section 2.2).
    impl_aliases: list[dict[str, Any]] = []
    alias_native_count = 0
    for grp in raw_alias_groups:
        natives = []
        for h in grp["hashes"]:
            ns, info = vn_by_hash[h]
            natives.append(
                {
                    "hash": h,
                    "rva": handlers[h],
                    "namespace": ns,
                    "name": str(info["name"]),
                }
            )
        natives.sort(key=lambda n: (n["namespace"], n["name"], n["hash"]))
        alias_native_count += len(natives)
        impl_aliases.append(
            {
                "final_impl_va": grp["final_impl_va"],
                "natives": natives,
            }
        )

    # Baseline spawner_models.json `signature-differs` confirmations (Section 2.3).
    baseline_confirmations: list[dict[str, Any]] = []
    for raw_h in BASELINE_SIGNATURE_DIFFERS_HASHES:
        h = norm_hash(raw_h)
        ns, info = vn_by_hash[h]
        spawner_entries = [
            e for shard, e in entries_by_hash[h] if shard == "spawner_models.json"
        ]
        if not spawner_entries:
            raise ValueError(f"Expected baseline spawner_models.json entry for {h}")
        se = spawner_entries[0]
        rec: dict[str, Any] = {
            "hash": h,
            "rva": handlers[h],
            "namespace": ns,
            "name": str(info["name"]),
            "upstream_confidence": str(info.get("confidence", "")),
            "upstream_sig": format_upstream_sig(info),
            "verified_x64_sig": str(se["sig"]),
            "source_shard": "spawner_models.json",
        }
        iv = extract_impl_va([], [("spawner_models.json", se)])
        if iv is not None:
            rec["impl_va"] = iv
        rec["note"] = re.sub(r"\s+", " ", str(se.get("evidence", "")).strip())
        baseline_confirmations.append(rec)
    baseline_confirmations.sort(key=lambda r: (r["namespace"], r["name"], r["hash"]))

    # Cross-validate 100% against docs/ragetools-diff-report.md.
    md_sections, md_ns_counts = parse_diff_report_sections(diff_report_path)
    for sec_id, cat in REPORT_SECTION_TO_CATEGORY.items():
        md_set = set(md_sections.get(sec_id, set()))
        if sec_id == "2.3":
            md_set -= {norm_hash(h) for h in BASELINE_SIGNATURE_DIFFERS_HASHES}
        got_set = hashes_by_category.get(cat, set())
        if md_set != got_set:
            extra = sorted(got_set - md_set)[:5]
            missing = sorted(md_set - got_set)[:5]
            raise ValueError(
                f"Diff-report mismatch in Section {sec_id} ({cat}): "
                f"report={len(md_set)} vs export={len(got_set)} "
                f"(extra={extra}, missing={missing})"
            )

    md_alias_hashes = md_sections.get("2.2", set())
    export_alias_hashes = {n["hash"] for grp in impl_aliases for n in grp["natives"]}
    if md_alias_hashes != export_alias_hashes:
        raise ValueError(
            f"Diff-report mismatch in Section 2.2 (impl_aliases): "
            f"report={len(md_alias_hashes)} vs export={len(export_alias_hashes)}"
        )

    for ns, total in sorted(ns_totals.items()):
        want_pair = md_ns_counts.get(ns)
        got_pair = (ns_structural[ns], ns_pure_any[ns])
        if want_pair != got_pair:
            raise ValueError(
                f"Diff-report namespace mismatch for {ns}: "
                f"report={want_pair} vs export={got_pair}"
            )

    severity_counts = {
        sev: sum(1 for p in patches if p["severity"] == sev) for sev in SEVERITY_ORDER
    }
    if sum(severity_counts.values()) != len(patches):
        raise ValueError("Severity counts do not sum to total patches")

    category_counts = {cat: len(hashes_by_category.get(cat, set())) for cat in CATEGORY_ORDER}
    structural_total = sum(ns_structural.values())
    pure_any_total = sum(ns_pure_any.values())

    by_namespace = {
        ns: {
            "total": ns_totals[ns],
            "verified": ns_totals[ns],
            "structural": ns_structural[ns],
            "pure_any": ns_pure_any[ns],
        }
        for ns in sorted(ns_totals.keys())
    }

    return {
        "schema": SCHEMA_ID,
        "game_build": GAME_BUILD,
        "binary": {
            "name": BINARY_NAME,
            "image_base": IMAGE_BASE,
        },
        "source_audit": {
            "shards_audited": shard_count,
            "diff_report": "docs/ragetools-diff-report.md",
            "hash_and_rva_mismatches": 0,
        },
        "coverage": {
            "total_natives": len(handlers),
            "verified_disasm": len(entries_by_hash),
            "namespaces": len(ns_totals),
            "coverage_pct": round(100.0 * len(entries_by_hash) / len(handlers), 1),
        },
        "summary": {
            "total_patches": len(patches),
            "structural_discrepancies": structural_total,
            "pure_any_upgrades": pure_any_total,
            "baseline_signature_differs_confirmations": len(baseline_confirmations),
            "upstream_signature_differs_resolved": (
                category_counts["signature_differs_resolved"] + len(baseline_confirmations)
            ),
            "impl_alias_groups": len(impl_aliases),
            "impl_alias_natives": alias_native_count,
            "by_severity": severity_counts,
            "by_category": category_counts,
            "by_namespace": by_namespace,
        },
        "impl_aliases": impl_aliases,
        "baseline_signature_differs_confirmations": baseline_confirmations,
        "patches": patches,
    }


def serialize_json(doc: dict[str, Any]) -> str:
    return json.dumps(doc, indent=2, ensure_ascii=False) + "\n"


def validate_document(
    doc: dict[str, Any],
    handlers: dict[str, str],
    vn_by_hash: dict[str, tuple[str, dict[str, Any]]],
) -> None:
    if doc.get("schema") != SCHEMA_ID:
        raise ValueError(f"Unexpected schema: {doc.get('schema')!r}")
    patches = doc["patches"]
    seen_hashes: set[str] = set()
    prev_sort_key: tuple[int, str, str, str] | None = None
    for p in patches:
        h = p["hash"]
        if h in seen_hashes:
            raise ValueError(f"Duplicate hash in patches: {h}")
        seen_hashes.add(h)
        if h not in handlers or h not in vn_by_hash:
            raise ValueError(f"Patch hash {h} not found in handlers.tsv / vi-natives.json")
        if p["rva"] != handlers[h]:
            raise ValueError(f"Patch RVA mismatch for {h}: {p['rva']} != {handlers[h]}")
        sort_key = (SEVERITY_RANK[p["severity"]], p["namespace"], p["name"], p["hash"])
        if prev_sort_key is not None and sort_key < prev_sort_key:
            raise ValueError(f"Patches are not deterministically sorted at {h}")
        prev_sort_key = sort_key


DEFAULT_VI_NATIVES_PATH = Path(r"F:\temp\gta6_re\vi-natives.json")
DEFAULT_HANDLERS_PATH = Path(r"F:\temp\gta6_re\handlers.tsv")
DEFAULT_SHARDS_DIR = Path(r"F:\temp\gta6_re\shards")


def verify_committed_patch_catalog(
    out_path: Path,
    diff_report_path: Path,
    natives_map_path: Path,
) -> tuple[int, int, dict[str, int]]:
    """Standalone CI verification when external RE inputs are absent."""
    if not out_path.is_file():
        raise FileNotFoundError(f"Missing output file: {out_path}")
    if not diff_report_path.is_file():
        raise FileNotFoundError(f"Missing diff report: {diff_report_path}")
    if not natives_map_path.is_file():
        raise FileNotFoundError(f"Missing natives catalog: {natives_map_path}")

    existing = out_path.read_text(encoding="utf-8")
    doc = json.loads(existing)
    rendered = serialize_json(doc)
    if existing != rendered:
        raise ValueError(f"{out_path} is not canonically serialized")

    if doc.get("schema") != SCHEMA_ID:
        raise ValueError(f"Unexpected schema: {doc.get('schema')!r}")
    if doc.get("game_build") != GAME_BUILD:
        raise ValueError(f"Unexpected game_build: {doc.get('game_build')!r}")

    natives_doc = json.loads(natives_map_path.read_text(encoding="utf-8"))
    catalog_rvas: dict[str, str] = {}
    for entry in natives_doc.get("natives", []):
        catalog_rvas[norm_hash(entry["hash"])] = norm_rva(entry["rva"])

    patches = doc.get("patches")
    if not isinstance(patches, list) or not patches:
        raise ValueError("patches must be a non-empty list")

    seen_hashes: set[str] = set()
    prev_sort_key: tuple[int, str, str, str] | None = None
    hashes_by_category: dict[str, set[str]] = collections.defaultdict(set)
    ns_structural: collections.Counter[str] = collections.Counter()
    ns_pure_any: collections.Counter[str] = collections.Counter()
    severity_counts: dict[str, int] = {sev: 0 for sev in SEVERITY_ORDER}

    for p in patches:
        h = p["hash"]
        if norm_hash(h) != h:
            raise ValueError(f"Non-canonical patch hash format: {h!r}")
        if h in seen_hashes:
            raise ValueError(f"Duplicate hash in patches: {h}")
        seen_hashes.add(h)
        if h not in catalog_rvas:
            raise ValueError(f"Patch hash {h} not found in {natives_map_path.name}")
        if norm_rva(p["rva"]) != p["rva"]:
            raise ValueError(f"Non-canonical patch RVA format for {h}: {p['rva']!r}")
        if p["rva"] != catalog_rvas[h]:
            raise ValueError(
                f"Patch RVA mismatch for {h}: {p['rva']} != {catalog_rvas[h]}"
            )
        sev = p["severity"]
        if sev not in SEVERITY_RANK:
            raise ValueError(f"Unknown severity {sev!r} for {h}")
        severity_counts[sev] += 1

        sort_key = (SEVERITY_RANK[sev], p["namespace"], p["name"], h)
        if prev_sort_key is not None and sort_key < prev_sort_key:
            raise ValueError(f"Patches are not deterministically sorted at {h}")
        prev_sort_key = sort_key

        cats = p.get("categories", [])
        if not isinstance(cats, list) or not cats:
            raise ValueError(f"Patch {h} has empty categories")
        for cat in cats:
            if cat not in CATEGORY_RANK:
                raise ValueError(f"Unknown category {cat!r} for {h}")
            hashes_by_category[cat].add(h)
        expected_cats = sorted(set(cats), key=lambda c: CATEGORY_RANK[c])
        if cats != expected_cats:
            raise ValueError(
                f"Patch {h} categories are duplicated or unsorted: {cats!r} != {expected_cats!r}"
            )
        expected_sev = resolve_severity(cats)
        if sev != expected_sev:
            raise ValueError(
                f"Patch {h} severity {sev!r} does not match categories {cats!r} (expected {expected_sev!r})"
            )
        if sev == "info_any_upgrade":
            ns_pure_any[p["namespace"]] += 1
        else:
            ns_structural[p["namespace"]] += 1

    summary = doc["summary"]
    if summary["total_patches"] != len(patches):
        raise ValueError("summary.total_patches does not match len(patches)")
    if summary["by_severity"] != severity_counts:
        raise ValueError("summary.by_severity does not match patches")
    expected_cat_counts = {cat: len(hashes_by_category.get(cat, set())) for cat in CATEGORY_ORDER}
    if summary["by_category"] != expected_cat_counts:
        raise ValueError("summary.by_category does not match patches")
    if summary["structural_discrepancies"] != sum(ns_structural.values()):
        raise ValueError("summary.structural_discrepancies mismatch")
    if summary["pure_any_upgrades"] != sum(ns_pure_any.values()):
        raise ValueError("summary.pure_any_upgrades mismatch")

    impl_aliases = doc.get("impl_aliases", [])
    baseline_confirmations = doc.get("baseline_signature_differs_confirmations", [])
    alias_natives_total = sum(len(grp.get("natives", [])) for grp in impl_aliases)
    if summary.get("impl_alias_groups") != len(impl_aliases):
        raise ValueError("summary.impl_alias_groups does not match impl_aliases")
    if summary.get("impl_alias_natives") != alias_natives_total:
        raise ValueError("summary.impl_alias_natives does not match impl_aliases")
    if summary.get("baseline_signature_differs_confirmations") != len(baseline_confirmations):
        raise ValueError(
            "summary.baseline_signature_differs_confirmations does not match baseline confirmations"
        )
    expected_sig_resolved = (
        expected_cat_counts["signature_differs_resolved"] + len(baseline_confirmations)
    )
    if summary.get("upstream_signature_differs_resolved") != expected_sig_resolved:
        raise ValueError("summary.upstream_signature_differs_resolved mismatch")

    # Cross-validate summary.by_namespace against actual patches.
    by_ns = summary.get("by_namespace", {})
    patch_namespaces = set(ns_structural.keys()) | set(ns_pure_any.keys())
    missing_ns = sorted(patch_namespaces - set(by_ns.keys()))
    if missing_ns:
        raise ValueError(f"summary.by_namespace missing patch namespaces: {missing_ns}")
    for ns, ns_info in by_ns.items():
        actual_pair = (ns_structural[ns], ns_pure_any[ns])
        recorded_pair = (ns_info["structural"], ns_info["pure_any"])
        if actual_pair != recorded_pair:
            raise ValueError(
                f"summary.by_namespace mismatch for {ns}: patches={actual_pair} vs summary={recorded_pair}"
            )

    # Cross-validate against committed docs/ragetools-diff-report.md.
    md_sections, md_ns_counts = parse_diff_report_sections(diff_report_path)
    for sec_id, cat in REPORT_SECTION_TO_CATEGORY.items():
        md_set = set(md_sections.get(sec_id, set()))
        if sec_id == "2.3":
            md_set -= {norm_hash(h) for h in BASELINE_SIGNATURE_DIFFERS_HASHES}
        got_set = hashes_by_category.get(cat, set())
        if md_set != got_set:
            raise ValueError(
                f"Diff-report mismatch in Section {sec_id} ({cat}): "
                f"report={len(md_set)} vs committed={len(got_set)}"
            )

    md_alias_hashes = md_sections.get("2.2", set())
    export_alias_hashes = {
        n["hash"] for grp in doc.get("impl_aliases", []) for n in grp.get("natives", [])
    }
    if md_alias_hashes != export_alias_hashes:
        raise ValueError(
            f"Diff-report mismatch in Section 2.2 (impl_aliases): "
            f"report={len(md_alias_hashes)} vs committed={len(export_alias_hashes)}"
        )

    for ns, ns_info in summary.get("by_namespace", {}).items():
        want_pair = md_ns_counts.get(ns)
        got_pair = (ns_info["structural"], ns_info["pure_any"])
        if want_pair != got_pair:
            raise ValueError(
                f"Diff-report namespace mismatch for {ns}: report={want_pair} vs committed={got_pair}"
            )

    return len(patches), len(rendered.encode("utf-8")), severity_counts


def main(argv: list[str]) -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description=(
            "Export deterministic GTA VI 1.0.2.1 ABI discrepancies from x64 "
            "disassembly shards into docs/ragetools-pr-patches.json."
        )
    )
    parser.add_argument(
        "--vi-natives",
        type=Path,
        default=DEFAULT_VI_NATIVES_PATH,
        help="Path to ragetools/vi-natives vi-natives.json",
    )
    parser.add_argument(
        "--handlers",
        type=Path,
        default=DEFAULT_HANDLERS_PATH,
        help="Path to 1.0.2.1 handlers.tsv",
    )
    parser.add_argument(
        "--shards-dir",
        type=Path,
        default=DEFAULT_SHARDS_DIR,
        help="Directory containing all 15 disassembly audit shard JSON files",
    )
    parser.add_argument(
        "--diff-report",
        type=Path,
        default=repo_root / "docs" / "ragetools-diff-report.md",
        help="Path to docs/ragetools-diff-report.md for exact count cross-checking",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=repo_root / "docs" / "ragetools-pr-patches.json",
        help="Output JSON path (default: docs/ragetools-pr-patches.json)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify existing output matches regenerated JSON without modifying disk.",
    )
    parser.add_argument(
        "--standalone",
        action="store_true",
        help="Verify committed patch catalog against repo natives & diff report without external RE inputs (requires --check).",
    )
    args = parser.parse_args(argv)

    if args.standalone and not args.check:
        print("ERROR: --standalone requires --check.", file=sys.stderr)
        return 1

    using_default_inputs = (
        args.vi_natives == DEFAULT_VI_NATIVES_PATH
        and args.handlers == DEFAULT_HANDLERS_PATH
        and args.shards_dir == DEFAULT_SHARDS_DIR
    )
    inputs_present = (
        args.vi_natives.is_file() and args.handlers.is_file() and args.shards_dir.is_dir()
    )

    try:
        if args.check and (args.standalone or (using_default_inputs and not inputs_present)):
            total_patches, byte_len, sev = verify_committed_patch_catalog(
                args.out,
                args.diff_report,
                repo_root / "profiles" / "natives.1.0.2.1.json",
            )
            print(
                f"OK: {args.out} verified (standalone CI check; {total_patches} patches, "
                f"{byte_len:,} bytes; critical={sev['critical_crash_hazard']}, "
                f"high={sev['high_abi_mismatch']}, medium={sev['medium_behavior_stub']}, "
                f"info={sev['info_any_upgrade']})."
            )
            return 0

        handlers = load_handlers_tsv(args.handlers)
        vn_by_hash, _ = load_vi_natives(args.vi_natives)
        doc = build_export_document(
            args.vi_natives,
            args.handlers,
            args.shards_dir,
            args.diff_report,
        )
        validate_document(doc, handlers, vn_by_hash)
        rendered = serialize_json(doc)

        summary = doc["summary"]
        sev = summary["by_severity"]
        byte_len = len(rendered.encode("utf-8"))

        if args.check:
            if not args.out.exists():
                print(f"ERROR: Missing output file: {args.out}", file=sys.stderr)
                return 1
            existing = args.out.read_text(encoding="utf-8")
            if existing != rendered:
                print(
                    f"ERROR: {args.out} is out of date. Re-run scripts/export-vi-natives-patch.py.",
                    file=sys.stderr,
                )
                return 1
            # Verify serialized JSON parses cleanly.
            parsed = json.loads(existing)
            validate_document(parsed, handlers, vn_by_hash)
            print(
                f"OK: {args.out} is up to date ({summary['total_patches']} patches, "
                f"{byte_len:,} bytes; critical={sev['critical_crash_hazard']}, "
                f"high={sev['high_abi_mismatch']}, medium={sev['medium_behavior_stub']}, "
                f"info={sev['info_any_upgrade']})."
            )
            return 0

        args.out.parent.mkdir(parents=True, exist_ok=True)
        with args.out.open("w", encoding="utf-8", newline="\n") as handle:
            handle.write(rendered)

        print(
            f"Exported {summary['total_patches']} verified 1.0.2.1 ABI patches "
            f"({summary['structural_discrepancies']} structural + {summary['pure_any_upgrades']} pure Any) "
            f"across {doc['coverage']['namespaces']} namespaces "
            f"({doc['coverage']['verified_disasm']}/{doc['coverage']['total_natives']} = "
            f"{doc['coverage']['coverage_pct']:.1f}% coverage)."
        )
        print(
            f"  Severities: critical_crash_hazard={sev['critical_crash_hazard']}, "
            f"high_abi_mismatch={sev['high_abi_mismatch']}, "
            f"medium_behavior_stub={sev['medium_behavior_stub']}, "
            f"info_any_upgrade={sev['info_any_upgrade']}"
        )
        print(f"  Output    : {args.out} ({byte_len:,} bytes)")
        return 0
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
