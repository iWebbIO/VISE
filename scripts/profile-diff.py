#!/usr/bin/env python3
"""Multi-build profile diff and onboarding analysis CLI for VISE.

Pure Python 3.11+ stdlib tool (zero external dependencies) that compares any two
VISE build profiles (`vise.profile.v1`) or native map profiles
(`vise.native_map.v1`) and reports:
  - Added, removed, renamed, rehashed, and RVA-shifted natives grouped by namespace.
  - Added, removed, RVA-shifted, and prologue/pattern-changed hooks/patterns.
  - Signature, return-type, parameter, cell-count, interface-slot, and ABI
    compatibility breakage warnings.
  - RVA delta statistics to assist onboarding new game builds.
  - Human-readable Markdown (`--markdown-out`) and machine-readable JSON
    (`--json-out`), plus `--fail-on-breaking` for CI gating.

Usage:
  python3 scripts/profile-diff.py OLD.json NEW.json \
      [--markdown-out diff.md] [--json-out diff.json] [--fail-on-breaking]
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
import json
import pathlib
import sys
from typing import Any, Optional


DIFF_REPORT_SCHEMA = "vise.profile_diff.v1"
SCHEMA_NATIVE_MAP = "vise.native_map.v1"
SCHEMA_BUILD_PROFILE = "vise.profile.v1"


def _parse_int_hex(value: Any) -> Optional[int]:
    """Parse a hex string ('0x...') or integer into an int, or None."""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        s = value.strip()
        if not s:
            return None
        try:
            return int(s, 16) if s.lower().startswith("0x") else int(s, 10)
        except ValueError:
            return None
    return None


def _parse_uint_hex(value: Any, *, max_value: int) -> Optional[int]:
    parsed = _parse_int_hex(value)
    if parsed is None or parsed < 0 or parsed > max_value:
        return None
    return parsed


def _parse_rva_int(value: Any) -> Optional[int]:
    return _parse_uint_hex(value, max_value=0xFFFFFFFF)


def _norm_hex64(value: Any) -> Optional[str]:
    parsed = _parse_uint_hex(value, max_value=0xFFFFFFFFFFFFFFFF)
    if parsed is None:
        return None
    return f"0x{parsed:016X}"


def _norm_rva(value: Any) -> Optional[str]:
    parsed = _parse_rva_int(value)
    if parsed is None:
        return None
    return f"0x{parsed:08X}"


def _escape_md_cell(value: Any) -> str:
    if value is None:
        return ""
    return str(value).replace("\r\n", " ").replace("\n", " ").replace("|", "\\|")


def _format_signed_hex(delta: int) -> str:
    if delta == 0:
        return "+0x0"
    sign = "+" if delta > 0 else "-"
    return f"{sign}0x{abs(delta):X}"


def _split_namespace(name: str) -> tuple[str, str]:
    if "::" in name:
        ns, short = name.split("::", 1)
        return (ns.strip() or "<UNKNOWN>", short.strip())
    return ("<GLOBAL>", name.strip())


def _is_unnamed_placeholder(name: str) -> bool:
    _, short = _split_namespace(name)
    return short.startswith("_0x") or short.startswith("0x")


@dataclasses.dataclass(frozen=True)
class BreakingWarning:
    code: str
    severity: str  # "breaking" | "warning"
    namespace: str
    subject: str
    message: str
    old_value: Any = None
    new_value: Any = None

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "code": self.code,
            "severity": self.severity,
            "namespace": self.namespace,
            "subject": self.subject,
            "message": self.message,
        }
        if self.old_value is not None:
            out["old_value"] = self.old_value
        if self.new_value is not None:
            out["new_value"] = self.new_value
        return out


def _normalize_params(raw_params: Any) -> Optional[list[dict[str, Any]]]:
    if raw_params is None:
        return None
    if not isinstance(raw_params, list):
        return [{"raw": raw_params}]
    norm: list[dict[str, Any]] = []
    for item in raw_params:
        if isinstance(item, dict):
            norm.append({k: item[k] for k in sorted(item.keys())})
        else:
            norm.append({"type": str(item)})
    return norm


def _check_native_abi_changes(
    *,
    key_label: str,
    namespace: str,
    old_entry: dict[str, Any],
    new_entry: dict[str, Any],
) -> list[BreakingWarning]:
    """Compare optional ABI / signature / return-type metadata between two native entries."""
    warnings: list[BreakingWarning] = []

    old_ret = old_entry.get("return_type")
    new_ret = new_entry.get("return_type")
    if old_ret is not None and new_ret is not None and old_ret != new_ret:
        warnings.append(
            BreakingWarning(
                code="RETURN_TYPE_CHANGED",
                severity="breaking",
                namespace=namespace,
                subject=key_label,
                message=f"Return type changed from {old_ret!r} to {new_ret!r}",
                old_value=old_ret,
                new_value=new_ret,
            )
        )

    old_sig = old_entry.get("signature")
    new_sig = new_entry.get("signature")
    if old_sig is not None and new_sig is not None and old_sig != new_sig:
        warnings.append(
            BreakingWarning(
                code="SIGNATURE_CHANGED",
                severity="breaking",
                namespace=namespace,
                subject=key_label,
                message=f"Signature changed from {old_sig!r} to {new_sig!r}",
                old_value=old_sig,
                new_value=new_sig,
            )
        )

    old_params = _normalize_params(old_entry.get("params"))
    new_params = _normalize_params(new_entry.get("params"))
    if old_params is not None and new_params is not None and old_params != new_params:
        # Check if only parameter names changed (non-breaking) vs types/count changed (breaking)
        old_types = [p.get("type", p.get("raw")) for p in old_params]
        new_types = [p.get("type", p.get("raw")) for p in new_params]
        if len(old_params) != len(new_params) or old_types != new_types:
            warnings.append(
                BreakingWarning(
                    code="PARAMS_ABI_CHANGED",
                    severity="breaking",
                    namespace=namespace,
                    subject=key_label,
                    message=(
                        f"Parameter ABI changed ({len(old_params)} -> {len(new_params)} params, "
                        f"types {old_types!r} -> {new_types!r})"
                    ),
                    old_value=old_params,
                    new_value=new_params,
                )
            )
        else:
            warnings.append(
                BreakingWarning(
                    code="PARAM_NAMES_CHANGED",
                    severity="warning",
                    namespace=namespace,
                    subject=key_label,
                    message="Parameter names changed while types and arity remained compatible",
                    old_value=old_params,
                    new_value=new_params,
                )
            )

    for field, code, label in (
        ("abi", "ABI_METADATA_CHANGED", "ABI metadata"),
        ("cell_count", "CELL_COUNT_CHANGED", "Script cell count"),
        ("interface_type_id", "INTERFACE_TYPE_CHANGED", "Interface type ID"),
        ("method_slot", "METHOD_SLOT_CHANGED", "Interface method slot"),
    ):
        old_val = old_entry.get(field)
        new_val = new_entry.get(field)
        if old_val is not None and new_val is not None and old_val != new_val:
            warnings.append(
                BreakingWarning(
                    code=code,
                    severity="breaking",
                    namespace=namespace,
                    subject=key_label,
                    message=f"{label} changed from {old_val!r} to {new_val!r}",
                    old_value=old_val,
                    new_value=new_val,
                )
            )

    return warnings


def diff_native_maps(
    old_data: dict[str, Any],
    new_data: dict[str, Any],
    *,
    old_path: str = "",
    new_path: str = "",
) -> dict[str, Any]:
    """Compute a structured diff between two `vise.native_map.v1` profiles."""
    old_natives_raw = old_data.get("natives")
    new_natives_raw = new_data.get("natives")
    if not isinstance(old_natives_raw, list) or not isinstance(new_natives_raw, list):
        raise ValueError("Both native map profiles must contain a 'natives' list")

    added: list[dict[str, Any]] = []
    removed: list[dict[str, Any]] = []
    renamed: list[dict[str, Any]] = []
    rehashed: list[dict[str, Any]] = []
    rva_shifted: list[dict[str, Any]] = []
    warnings: list[BreakingWarning] = []

    old_by_hash: dict[str, dict[str, Any]] = {}
    old_by_name_no_hash: dict[str, dict[str, Any]] = {}
    for entry in old_natives_raw:
        if not isinstance(entry, dict):
            continue
        h = _norm_hex64(entry.get("hash"))
        name = str(entry.get("name", "")).strip()
        if h is not None:
            if h in old_by_hash:
                ns, _ = _split_namespace(name or h)
                warnings.append(
                    BreakingWarning(
                        code="DUPLICATE_NATIVE_HASH",
                        severity="warning",
                        namespace=ns,
                        subject=name or h,
                        message=f"Duplicate native hash {h} in old profile (later entry overwrote earlier)",
                        old_value=old_by_hash[h].get("name"),
                        new_value=name or h,
                    )
                )
            old_by_hash[h] = entry
        elif name:
            old_by_name_no_hash[name] = entry

    new_by_hash: dict[str, dict[str, Any]] = {}
    new_by_name_no_hash: dict[str, dict[str, Any]] = {}
    for entry in new_natives_raw:
        if not isinstance(entry, dict):
            continue
        h = _norm_hex64(entry.get("hash"))
        name = str(entry.get("name", "")).strip()
        if h is not None:
            if h in new_by_hash:
                ns, _ = _split_namespace(name or h)
                warnings.append(
                    BreakingWarning(
                        code="DUPLICATE_NATIVE_HASH",
                        severity="warning",
                        namespace=ns,
                        subject=name or h,
                        message=f"Duplicate native hash {h} in new profile (later entry overwrote earlier)",
                        old_value=new_by_hash[h].get("name"),
                        new_value=name or h,
                    )
                )
            new_by_hash[h] = entry
        elif name:
            new_by_name_no_hash[name] = entry

    matched_old_hashes: set[str] = set()
    matched_new_hashes: set[str] = set()
    rva_deltas: list[int] = []

    # 1. Match entries sharing the exact same 64-bit native hash.
    for h in sorted(old_by_hash.keys() & new_by_hash.keys()):
        matched_old_hashes.add(h)
        matched_new_hashes.add(h)
        old_e = old_by_hash[h]
        new_e = new_by_hash[h]
        old_name = str(old_e.get("name", "")).strip()
        new_name = str(new_e.get("name", "")).strip()
        old_ns, _ = _split_namespace(old_name)
        new_ns, _ = _split_namespace(new_name)

        if old_name != new_name:
            promoted = _is_unnamed_placeholder(old_name) and not _is_unnamed_placeholder(new_name)
            renamed.append(
                {
                    "hash": h,
                    "old_name": old_name,
                    "new_name": new_name,
                    "old_namespace": old_ns,
                    "new_namespace": new_ns,
                    "promoted_from_unnamed": promoted,
                }
            )
            if old_ns != new_ns and not promoted:
                warnings.append(
                    BreakingWarning(
                        code="NAMESPACE_CHANGED",
                        severity="warning",
                        namespace=new_ns,
                        subject=f"{old_name} -> {new_name}",
                        message=(
                            f"Native {h} moved across namespaces ({old_ns} -> {new_ns}); "
                            f"C++/Luau symbol references may need updating"
                        ),
                        old_value=old_name,
                        new_value=new_name,
                    )
                )

        old_rva_int = _parse_rva_int(old_e.get("rva"))
        new_rva_int = _parse_rva_int(new_e.get("rva"))
        if old_rva_int != new_rva_int and (old_rva_int is not None or new_rva_int is not None):
            delta = (
                (new_rva_int - old_rva_int)
                if (old_rva_int is not None and new_rva_int is not None)
                else None
            )
            if delta is not None:
                rva_deltas.append(delta)
            rva_shifted.append(
                {
                    "hash": h,
                    "name": new_name or old_name,
                    "namespace": new_ns or old_ns,
                    "old_rva": _norm_rva(old_rva_int),
                    "new_rva": _norm_rva(new_rva_int),
                    "delta": delta,
                    "delta_hex": _format_signed_hex(delta) if delta is not None else None,
                }
            )

        warnings.extend(
            _check_native_abi_changes(
                key_label=new_name or old_name or h,
                namespace=new_ns or old_ns,
                old_entry=old_e,
                new_entry=new_e,
            )
        )

    # 2. Detect rehashed natives (same canonical name, different 64-bit hash).
    unmatched_old_by_name: dict[str, tuple[str, dict[str, Any]]] = {}
    for h in sorted(old_by_hash.keys() - matched_old_hashes):
        e = old_by_hash[h]
        name = str(e.get("name", "")).strip()
        if name:
            unmatched_old_by_name[name] = (h, e)

    unmatched_new_by_name: dict[str, tuple[str, dict[str, Any]]] = {}
    for h in sorted(new_by_hash.keys() - matched_new_hashes):
        e = new_by_hash[h]
        name = str(e.get("name", "")).strip()
        if name:
            unmatched_new_by_name[name] = (h, e)

    for name in sorted(unmatched_old_by_name.keys() & unmatched_new_by_name.keys()):
        old_h, old_e = unmatched_old_by_name[name]
        new_h, new_e = unmatched_new_by_name[name]
        matched_old_hashes.add(old_h)
        matched_new_hashes.add(new_h)
        ns, _ = _split_namespace(name)
        old_rva_int = _parse_rva_int(old_e.get("rva"))
        new_rva_int = _parse_rva_int(new_e.get("rva"))
        delta = (
            (new_rva_int - old_rva_int)
            if (old_rva_int is not None and new_rva_int is not None)
            else None
        )
        rehashed.append(
            {
                "name": name,
                "namespace": ns,
                "old_hash": old_h,
                "new_hash": new_h,
                "old_rva": _norm_rva(old_rva_int),
                "new_rva": _norm_rva(new_rva_int),
                "delta": delta,
                "delta_hex": _format_signed_hex(delta) if delta is not None else None,
            }
        )
        warnings.append(
            BreakingWarning(
                code="NATIVE_REHASHED",
                severity="breaking",
                namespace=ns,
                subject=name,
                message=(
                    f"Native {name} hash changed from {old_h} to {new_h}; "
                    f"compiled plugins referencing the old hash will fail to resolve"
                ),
                old_value=old_h,
                new_value=new_h,
            )
        )
        warnings.extend(
            _check_native_abi_changes(
                key_label=name,
                namespace=ns,
                old_entry=old_e,
                new_entry=new_e,
            )
        )

    # 3. Remaining unmatched hashes are removed or added.
    for h in sorted(old_by_hash.keys() - matched_old_hashes):
        e = old_by_hash[h]
        name = str(e.get("name", "")).strip() or h
        ns, _ = _split_namespace(name)
        rva = _norm_rva(e.get("rva"))
        removed.append({"hash": h, "name": name, "namespace": ns, "rva": rva})
        warnings.append(
            BreakingWarning(
                code="NATIVE_REMOVED",
                severity="breaking",
                namespace=ns,
                subject=name,
                message=f"Native {name} ({h}) was removed in the new profile",
                old_value={"hash": h, "rva": rva},
            )
        )

    for h in sorted(new_by_hash.keys() - matched_new_hashes):
        e = new_by_hash[h]
        name = str(e.get("name", "")).strip() or h
        ns, _ = _split_namespace(name)
        rva = _norm_rva(e.get("rva"))
        added.append({"hash": h, "name": name, "namespace": ns, "rva": rva})

    # 4. Handle hashless interface-slot entries (as in profiles/natives.example.json).
    for name in sorted(old_by_name_no_hash.keys() & new_by_name_no_hash.keys()):
        ns, _ = _split_namespace(name)
        warnings.extend(
            _check_native_abi_changes(
                key_label=name,
                namespace=ns,
                old_entry=old_by_name_no_hash[name],
                new_entry=new_by_name_no_hash[name],
            )
        )
    for name in sorted(old_by_name_no_hash.keys() - new_by_name_no_hash.keys()):
        ns, _ = _split_namespace(name)
        removed.append({"hash": None, "name": name, "namespace": ns, "rva": None})
        warnings.append(
            BreakingWarning(
                code="NATIVE_REMOVED",
                severity="breaking",
                namespace=ns,
                subject=name,
                message=f"Interface entry {name} was removed in the new profile",
            )
        )
    for name in sorted(new_by_name_no_hash.keys() - old_by_name_no_hash.keys()):
        ns, _ = _split_namespace(name)
        added.append({"hash": None, "name": name, "namespace": ns, "rva": None})

    # Group changes by namespace for crisp reporting.
    by_namespace: dict[str, dict[str, Any]] = {}

    def _ns_bucket(ns: str) -> dict[str, Any]:
        if ns not in by_namespace:
            by_namespace[ns] = {
                "added": [],
                "removed": [],
                "renamed": [],
                "rehashed": [],
                "rva_shifted": [],
            }
        return by_namespace[ns]

    for item in added:
        _ns_bucket(item["namespace"])["added"].append(item)
    for item in removed:
        _ns_bucket(item["namespace"])["removed"].append(item)
    for item in renamed:
        _ns_bucket(item["new_namespace"])["renamed"].append(item)
    for item in rehashed:
        _ns_bucket(item["namespace"])["rehashed"].append(item)
    for item in rva_shifted:
        _ns_bucket(item["namespace"])["rva_shifted"].append(item)

    rva_shift_stats: dict[str, Any] = {}
    if rva_deltas:
        counts = collections.Counter(rva_deltas)
        dominant_delta, dominant_count = min(counts.items(), key=lambda kv: (-kv[1], kv[0]))
        rva_shift_stats = {
            "count": len(rva_deltas),
            "min_delta": min(rva_deltas),
            "min_delta_hex": _format_signed_hex(min(rva_deltas)),
            "max_delta": max(rva_deltas),
            "max_delta_hex": _format_signed_hex(max(rva_deltas)),
            "dominant_delta": dominant_delta,
            "dominant_delta_hex": _format_signed_hex(dominant_delta),
            "dominant_count": dominant_count,
            "uniform_shift": len(counts) == 1,
        }

    breaking_count = sum(1 for w in warnings if w.severity == "breaking")
    non_breaking_warning_count = sum(1 for w in warnings if w.severity != "breaking")

    return {
        "schema": DIFF_REPORT_SCHEMA,
        "profile_kind": SCHEMA_NATIVE_MAP,
        "old": {
            "path": old_path,
            "build": old_data.get("build"),
            "total_natives": len(old_natives_raw),
        },
        "new": {
            "path": new_path,
            "build": new_data.get("build"),
            "total_natives": len(new_natives_raw),
        },
        "summary": {
            "added": len(added),
            "removed": len(removed),
            "renamed": len(renamed),
            "rehashed": len(rehashed),
            "rva_shifted": len(rva_shifted),
            "namespaces_affected": len(by_namespace),
            "breaking_changes": breaking_count,
            "warnings": non_breaking_warning_count,
            "has_changes": bool(
                added or removed or renamed or rehashed or rva_shifted or warnings
            ),
        },
        "rva_shift_stats": rva_shift_stats,
        "by_namespace": {ns: by_namespace[ns] for ns in sorted(by_namespace.keys())},
        "warnings": [w.to_dict() for w in warnings],
    }


def _collect_pattern_entries(profile: dict[str, Any]) -> dict[str, dict[str, Any]]:
    """Collect hook and pattern descriptors into a uniform keyed dictionary."""
    entries: dict[str, dict[str, Any]] = {}
    for section in ("hooks", "patterns"):
        block = profile.get(section)
        if isinstance(block, dict):
            for name, desc in block.items():
                if isinstance(desc, dict):
                    entries[f"{section}::{name}"] = dict(desc)
        elif isinstance(block, list):
            for idx, desc in enumerate(block):
                if isinstance(desc, dict):
                    name = str(desc.get("name", f"item_{idx}"))
                    entries[f"{section}::{name}"] = dict(desc)
    return entries


def diff_build_profiles(
    old_data: dict[str, Any],
    new_data: dict[str, Any],
    *,
    old_path: str = "",
    new_path: str = "",
) -> dict[str, Any]:
    """Compute a structured diff between two `vise.profile.v1` build profiles."""
    metadata_changes: list[dict[str, Any]] = []
    warnings: list[BreakingWarning] = []

    for field in ("build", "executable", "sha256", "pe_image_size", "coff_timestamp"):
        old_v = old_data.get(field)
        new_v = new_data.get(field)
        if old_v != new_v:
            metadata_changes.append({"field": field, "old": old_v, "new": new_v})

    old_caps_raw = old_data.get("capabilities")
    new_caps_raw = new_data.get("capabilities")
    for label, raw_caps in (("old", old_caps_raw), ("new", new_caps_raw)):
        if raw_caps is not None:
            if not isinstance(raw_caps, list) or not all(isinstance(c, str) for c in raw_caps):
                raise ValueError(f"{label} profile 'capabilities' must be a list of strings")
    old_caps = set(old_caps_raw or [])
    new_caps = set(new_caps_raw or [])
    added_caps = sorted(new_caps - old_caps)
    removed_caps = sorted(old_caps - new_caps)
    for cap in removed_caps:
        warnings.append(
            BreakingWarning(
                code="CAPABILITY_REMOVED",
                severity="breaking",
                namespace="capabilities",
                subject=cap,
                message=f"Host capability {cap!r} was removed in the new build profile",
                old_value=cap,
            )
        )

    old_entries = _collect_pattern_entries(old_data)
    new_entries = _collect_pattern_entries(new_data)

    added: list[dict[str, Any]] = []
    removed: list[dict[str, Any]] = []
    rva_shifted: list[dict[str, Any]] = []
    rva_deltas: list[int] = []

    for key in sorted(old_entries.keys() - new_entries.keys()):
        ns, short = _split_namespace(key)
        removed.append({"name": short, "namespace": ns, **old_entries[key]})
        warnings.append(
            BreakingWarning(
                code="HOOK_OR_PATTERN_REMOVED",
                severity="breaking",
                namespace=ns,
                subject=short,
                message=f"Hook/pattern {key!r} was removed in the new build profile",
                old_value=old_entries[key],
            )
        )

    for key in sorted(new_entries.keys() - old_entries.keys()):
        ns, short = _split_namespace(key)
        added.append({"name": short, "namespace": ns, **new_entries[key]})

    for key in sorted(old_entries.keys() & new_entries.keys()):
        ns, short = _split_namespace(key)
        old_e = old_entries[key]
        new_e = new_entries[key]

        old_rva_int = _parse_rva_int(old_e.get("rva"))
        new_rva_int = _parse_rva_int(new_e.get("rva"))
        if old_rva_int != new_rva_int and (old_rva_int is not None or new_rva_int is not None):
            delta = (
                (new_rva_int - old_rva_int)
                if (old_rva_int is not None and new_rva_int is not None)
                else None
            )
            if delta is not None:
                rva_deltas.append(delta)
            rva_shifted.append(
                {
                    "name": short,
                    "namespace": ns,
                    "old_rva": _norm_rva(old_rva_int),
                    "new_rva": _norm_rva(new_rva_int),
                    "delta": delta,
                    "delta_hex": _format_signed_hex(delta) if delta is not None else None,
                }
            )

        for field, code, label in (
            ("prologue", "PROLOGUE_CHANGED", "Hook prologue bytes"),
            ("pattern", "PATTERN_CHANGED", "Byte pattern"),
            ("patch_len", "PATCH_LEN_CHANGED", "Detour patch length"),
            ("signature", "SIGNATURE_CHANGED", "Signature"),
            ("abi", "ABI_METADATA_CHANGED", "ABI metadata"),
        ):
            if old_e.get(field) != new_e.get(field):
                warnings.append(
                    BreakingWarning(
                        code=code,
                        severity="breaking",
                        namespace=ns,
                        subject=short,
                        message=(
                            f"{label} for {key!r} changed from "
                            f"{old_e.get(field)!r} to {new_e.get(field)!r}"
                        ),
                        old_value=old_e.get(field),
                        new_value=new_e.get(field),
                    )
                )

    by_namespace: dict[str, dict[str, Any]] = {}

    def _ns_bucket(ns: str) -> dict[str, Any]:
        if ns not in by_namespace:
            by_namespace[ns] = {
                "added": [],
                "removed": [],
                "renamed": [],
                "rehashed": [],
                "rva_shifted": [],
            }
        return by_namespace[ns]

    for item in added:
        _ns_bucket(item["namespace"])["added"].append(item)
    for item in removed:
        _ns_bucket(item["namespace"])["removed"].append(item)
    for item in rva_shifted:
        _ns_bucket(item["namespace"])["rva_shifted"].append(item)

    rva_shift_stats: dict[str, Any] = {}
    if rva_deltas:
        counts = collections.Counter(rva_deltas)
        dominant_delta, dominant_count = min(counts.items(), key=lambda kv: (-kv[1], kv[0]))
        rva_shift_stats = {
            "count": len(rva_deltas),
            "min_delta": min(rva_deltas),
            "min_delta_hex": _format_signed_hex(min(rva_deltas)),
            "max_delta": max(rva_deltas),
            "max_delta_hex": _format_signed_hex(max(rva_deltas)),
            "dominant_delta": dominant_delta,
            "dominant_delta_hex": _format_signed_hex(dominant_delta),
            "dominant_count": dominant_count,
            "uniform_shift": len(counts) == 1,
        }

    breaking_count = sum(1 for w in warnings if w.severity == "breaking")
    non_breaking_warning_count = sum(1 for w in warnings if w.severity != "breaking")

    return {
        "schema": DIFF_REPORT_SCHEMA,
        "profile_kind": SCHEMA_BUILD_PROFILE,
        "old": {
            "path": old_path,
            "build": old_data.get("build"),
            "executable": old_data.get("executable"),
            "total_patterns": len(old_entries),
        },
        "new": {
            "path": new_path,
            "build": new_data.get("build"),
            "executable": new_data.get("executable"),
            "total_patterns": len(new_entries),
        },
        "metadata_changes": metadata_changes,
        "capabilities": {
            "added": added_caps,
            "removed": removed_caps,
        },
        "summary": {
            "added": len(added),
            "removed": len(removed),
            "renamed": 0,
            "rehashed": 0,
            "rva_shifted": len(rva_shifted),
            "namespaces_affected": len(by_namespace),
            "breaking_changes": breaking_count,
            "warnings": non_breaking_warning_count,
            "has_changes": bool(
                metadata_changes
                or added_caps
                or removed_caps
                or added
                or removed
                or rva_shifted
                or warnings
            ),
        },
        "rva_shift_stats": rva_shift_stats,
        "by_namespace": {ns: by_namespace[ns] for ns in sorted(by_namespace.keys())},
        "warnings": [w.to_dict() for w in warnings],
    }


def diff_profiles(
    old_data: dict[str, Any],
    new_data: dict[str, Any],
    *,
    old_path: str = "",
    new_path: str = "",
) -> dict[str, Any]:
    """Dispatch profile diff based on schema (`vise.native_map.v1` or `vise.profile.v1`)."""
    if not isinstance(old_data, dict) or not isinstance(new_data, dict):
        raise ValueError("Both profiles must be JSON objects")

    old_schema = old_data.get("schema")
    new_schema = new_data.get("schema")
    if old_schema != new_schema:
        raise ValueError(
            f"Cannot diff mismatched profile schemas: {old_schema!r} vs {new_schema!r}"
        )

    if old_schema == SCHEMA_NATIVE_MAP:
        return diff_native_maps(old_data, new_data, old_path=old_path, new_path=new_path)
    if old_schema == SCHEMA_BUILD_PROFILE:
        return diff_build_profiles(old_data, new_data, old_path=old_path, new_path=new_path)
    raise ValueError(
        f"Unsupported profile schema {old_schema!r}; expected {SCHEMA_NATIVE_MAP!r} "
        f"or {SCHEMA_BUILD_PROFILE!r}"
    )


def render_markdown(report: dict[str, Any]) -> str:
    """Render a profile diff report to clean, GitHub-Flavored Markdown."""
    kind = report["profile_kind"]
    old_info = report["old"]
    new_info = report["new"]
    summary = report["summary"]
    old_build = old_info.get("build") or "unknown"
    new_build = new_info.get("build") or "unknown"

    lines: list[str] = [
        f"# VISE Profile Diff Report (`{old_build}` -> `{new_build}`)",
        "",
        f"- **Profile Kind:** `{kind}`",
        f"- **Old Profile:** `{old_info.get('path') or '<memory>'}` (build `{old_build}`)",
        f"- **New Profile:** `{new_info.get('path') or '<memory>'}` (build `{new_build}`)",
        "",
        "## Summary",
        "",
        "| Metric | Count |",
        "| :--- | ---: |",
        f"| Added | {summary['added']} |",
        f"| Removed | {summary['removed']} |",
        f"| Renamed | {summary['renamed']} |",
        f"| Rehashed | {summary['rehashed']} |",
        f"| RVA-Shifted | {summary['rva_shifted']} |",
        f"| Namespaces Affected | {summary['namespaces_affected']} |",
        f"| **Breaking Changes** | **{summary['breaking_changes']}** |",
        f"| Non-Breaking Warnings | {summary['warnings']} |",
        "",
    ]

    rva_stats = report.get("rva_shift_stats") or {}
    if rva_stats:
        lines.extend(
            [
                "## RVA Shift Statistics",
                "",
                f"- **Shifted Entries:** {rva_stats['count']}",
                f"- **Min / Max Delta:** `{rva_stats['min_delta_hex']}` / `{rva_stats['max_delta_hex']}`",
                (
                    f"- **Dominant Delta:** `{rva_stats['dominant_delta_hex']}` "
                    f"({rva_stats['dominant_count']} entries, "
                    f"uniform={'yes' if rva_stats['uniform_shift'] else 'no'})"
                ),
                "",
            ]
        )

    meta_changes = report.get("metadata_changes") or []
    if meta_changes:
        lines.extend(
            [
                "## Build Identity Changes",
                "",
                "| Field | Old | New |",
                "| :--- | :--- | :--- |",
            ]
        )
        for mc in meta_changes:
            lines.append(
                f"| `{_escape_md_cell(mc['field'])}` | `{_escape_md_cell(mc['old'])}` | `{_escape_md_cell(mc['new'])}` |"
            )
        lines.append("")

    caps = report.get("capabilities")
    if isinstance(caps, dict) and (caps.get("added") or caps.get("removed")):
        lines.append("## Capabilities Changes")
        lines.append("")
        if caps.get("added"):
            lines.append("- **Added:** " + ", ".join(f"`{c}`" for c in caps["added"]))
        if caps.get("removed"):
            lines.append("- **Removed (Breaking):** " + ", ".join(f"`{c}`" for c in caps["removed"]))
        lines.append("")

    warnings = report.get("warnings") or []
    if warnings:
        lines.extend(
            [
                "## ABI & Compatibility Warnings",
                "",
                "| Severity | Code | Namespace | Subject | Details |",
                "| :--- | :--- | :--- | :--- | :--- |",
            ]
        )
        for w in warnings:
            lines.append(
                f"| `{_escape_md_cell(w['severity'])}` | `{_escape_md_cell(w['code'])}` | `{_escape_md_cell(w['namespace'])}` "
                f"| `{_escape_md_cell(w['subject'])}` | {_escape_md_cell(w['message'])} |"
            )
        lines.append("")

    by_ns = report.get("by_namespace") or {}
    if by_ns:
        lines.append("## Changes by Namespace")
        lines.append("")
        for ns, bucket in by_ns.items():
            counts = (
                f"+{len(bucket['added'])} added, "
                f"-{len(bucket['removed'])} removed, "
                f"~{len(bucket['renamed'])} renamed, "
                f"!{len(bucket['rehashed'])} rehashed, "
                f"@ {len(bucket['rva_shifted'])} RVA-shifted"
            )
            lines.append(f"### `{ns}` ({counts})")
            lines.append("")
            for item in bucket["added"]:
                h = f" (`{item['hash']}`)" if item.get("hash") else ""
                rva = f" @ `{item['rva']}`" if item.get("rva") else ""
                lines.append(f"- **ADDED** `{item['name']}`{h}{rva}")
            for item in bucket["removed"]:
                h = f" (`{item['hash']}`)" if item.get("hash") else ""
                rva = f" @ `{item['rva']}`" if item.get("rva") else ""
                lines.append(f"- **REMOVED** `{item['name']}`{h}{rva}")
            for item in bucket["renamed"]:
                tag = "PROMOTED" if item.get("promoted_from_unnamed") else "RENAMED"
                lines.append(
                    f"- **{tag}** `{item['old_name']}` -> `{item['new_name']}` (`{item['hash']}`)"
                )
            for item in bucket["rehashed"]:
                lines.append(
                    f"- **REHASHED** `{item['name']}`: `{item['old_hash']}` -> `{item['new_hash']}`"
                )
            for item in bucket["rva_shifted"]:
                delta = f" ({item['delta_hex']})" if item.get("delta_hex") else ""
                lines.append(
                    f"- **RVA SHIFT** `{item['name']}`: `{item['old_rva']}` -> `{item['new_rva']}`{delta}"
                )
            lines.append("")
    else:
        lines.append("## Changes by Namespace")
        lines.append("")
        lines.append("No differences detected.")
        lines.append("")

    return "\n".join(lines)


def _load_json(path: pathlib.Path) -> dict[str, Any]:
    if not path.is_file():
        raise FileNotFoundError(f"Profile file not found: {path}")
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"Profile {path} root JSON must be an object")
    return data


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Compare two VISE build or native-map profiles for multi-build onboarding."
    )
    parser.add_argument("old_profile", type=pathlib.Path, help="Baseline/old profile JSON path")
    parser.add_argument("new_profile", type=pathlib.Path, help="Candidate/new profile JSON path")
    parser.add_argument(
        "--markdown-out",
        type=pathlib.Path,
        default=None,
        help="Write human-readable Markdown diff report to this file",
    )
    parser.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=None,
        help="Write machine-readable JSON diff report to this file",
    )
    parser.add_argument(
        "--format",
        choices=("markdown", "json", "quiet"),
        default="markdown",
        help="Format printed to stdout (default: markdown)",
    )
    parser.add_argument(
        "--fail-on-breaking",
        action="store_true",
        help="Exit with code 2 if any breaking ABI/profile changes are detected",
    )
    args = parser.parse_args(argv)

    try:
        old_data = _load_json(args.old_profile)
        new_data = _load_json(args.new_profile)
        report = diff_profiles(
            old_data,
            new_data,
            old_path=args.old_profile.as_posix(),
            new_path=args.new_profile.as_posix(),
        )
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"profile-diff error: {exc}", file=sys.stderr)
        return 1

    md_text = render_markdown(report)
    json_text = json.dumps(report, indent=2) + "\n"

    if args.markdown_out is not None:
        args.markdown_out.parent.mkdir(parents=True, exist_ok=True)
        args.markdown_out.write_text(md_text, encoding="utf-8", newline="\n")

    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json_text, encoding="utf-8", newline="\n")

    if args.format == "markdown":
        print(md_text)
    elif args.format == "json":
        print(json_text, end="")

    if args.fail_on_breaking and report["summary"]["breaking_changes"] > 0:
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
