#!/usr/bin/env python3
"""Generate phased, ready-to-submit upstream PR packages for ragetools/vi-natives.

Partitions the 1,051 binary-verified GTA VI 1.0.2.1 ABI discrepancies from
`docs/ragetools-pr-patches.json` (`vise.vi-natives-abi-audit.v1`) into three
disjoint, deterministic PR packages under `docs/ragetools-prs/`:

  - Phase 1 (`phase1-critical-45.{md,json}`):
      45 `critical_crash_hazard` natives (multi-cell struct returns & out-pointer
      / split-handle mismatches).
  - Phase 2 (`phase2-high-192.{md,json}`):
      192 `high_abi_mismatch` natives (64-bit u64 width mismatches, AVX2 by-val
      struct params, packed Vector2/{u8,u8} ABIs, unzeroed partial returns, and
      misnamed/misattributed handlers).
  - Phase 3 (`phase3-medium-cleanup.{md,json}`):
      814 cleanup natives (361 `medium_behavior_stub` + 453 `info_any_upgrade`),
      plus the 2 baseline `signature-differs` confirmations (11/11 total) and
      the 10 shared-implementation alias groups (23 natives).

Usage:
  python scripts/generate-ragetools-prs.py
  python scripts/generate-ragetools-prs.py --check
  python scripts/generate-ragetools-prs.py --input docs/ragetools-pr-patches.json --output-dir docs/ragetools-prs
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
import json
import pathlib
import sys
from typing import Any


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_INPUT_PATH = REPO_ROOT / "docs" / "ragetools-pr-patches.json"
DEFAULT_OUTPUT_DIR = REPO_ROOT / "docs" / "ragetools-prs"

EXPECTED_INPUT_SCHEMA = "vise.vi-natives-abi-audit.v1"
PHASE_OUTPUT_SCHEMA = "vise.vi-natives-pr-phase.v1"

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

CATEGORY_LABELS: dict[str, str] = {
    "multi_cell_struct_return": "Multi-Cell Struct Return (`16B`–`80B` declared as 1-cell `Any`)",
    "out_ptr_or_split_handle_mismatch": "Out-Pointer / Split-Handle ABI Mismatch",
    "unzeroed_partial_return": "Unzeroed Sub-64-Bit / Partial Return Slot",
    "misnamed_or_misattributed": "Misnamed / Misattributed Native Handler",
    "u64_width_mismatch": "64-Bit `u64` Hash / Handle Width Mismatch",
    "avx2_byval_struct_param": "AVX2 `ymm` Multi-Slot By-Value Struct Parameter",
    "packed_vec2_or_u8_pair_abi": "Packed 8-Byte `Vector2` / `{u8, u8}` ABI",
    "signature_differs_resolved": "Upstream `signature-differs` Resolved",
    "noop_or_const_stub": "NOOP / Constant-Return Stub",
    "skipped_internal_slot": "Skipped Internal Parameter Slot",
    "hard_scalar_or_vector_type_mismatch": "Hard Scalar / Vector Type Mismatch",
    "unused_trailing_params": "Unused Trailing Parameter Slots",
    "scenario_point_16b_low_qword": "16-Byte Scenario Point (Low Qword Only)",
    "u32_zext_return_vs_int": "Zero-Extended `u32` Return vs. Signed `int`",
    "any_concrete_type_upgrade": "`Any` -> Concrete x64 Type Upgrade",
}


@dataclasses.dataclass(frozen=True)
class PhaseSpec:
    phase: int
    slug: str
    title: str
    pr_title: str
    severities: tuple[str, ...]
    summary_blurb: str
    risk_rationale: str
    include_extras: bool = False


PHASE_SPECS: tuple[PhaseSpec, ...] = (
    PhaseSpec(
        phase=1,
        slug="phase1-critical-45",
        title="Phase 1 — Critical Crash Hazards (45 Natives)",
        pr_title="fix(abi): correct 45 critical multi-cell struct return and out-pointer/handle ABI hazards (1.0.2.1)",
        severities=("critical_crash_hazard",),
        summary_blurb=(
            "Fixes 45 binary-verified crash hazards in GTA VI `xboxsx-930 (1.0.2.1)`: "
            "28 multi-cell struct returns (`16B`–`80B`) misdeclared as 1-cell `-> Any` "
            "(causing return-buffer stack corruption) and 17 out-pointer vs. by-value / "
            "split-merged 16-byte handle ABI mismatches."
        ),
        risk_rationale=(
            "Invoking any native in this phase using the current upstream signature either "
            "overflows a 1-cell `scrNativeCallContext` return buffer (`16B`–`80B` written "
            "into an 8-byte slot) or dereferences/corrupts a mismatched pointer or 16-byte "
            "handle slot. Merge this PR first so downstream script extenders and binding "
            "generators immediately eliminate hard crash vectors."
        ),
    ),
    PhaseSpec(
        phase=2,
        slug="phase2-high-192",
        title="Phase 2 — High-Severity ABI & Naming Fixes (192 Natives)",
        pr_title="fix(abi): correct 192 high-severity u64, AVX2 struct, packed vec2, partial return, and naming mismatches (1.0.2.1)",
        severities=("high_abi_mismatch",),
        summary_blurb=(
            "Fixes 192 high-severity ABI and attribution discrepancies in GTA VI "
            "`xboxsx-930 (1.0.2.1)`: 64-bit `u64` MurmurHash3/handle width mismatches, "
            "AVX2 `ymm` multi-slot by-value struct parameters, packed 8-byte `Vector2` / "
            "`{u8, u8}` ABIs, unzeroed partial return slots, and 4 misnamed/misattributed "
            "handlers."
        ),
        risk_rationale=(
            "Calling these natives with truncated 32-bit hashes, wrong struct cell counts, "
            "or misattributed names silently fails, reads garbage upper bits, or invokes "
            "unrelated engine logic. Merge after Phase 1."
        ),
    ),
    PhaseSpec(
        phase=3,
        slug="phase3-medium-cleanup",
        title="Phase 3 — Medium Behavioral Stubs, Aliases & `Any` Upgrades (814 Natives)",
        pr_title="chore(abi): document stubs, resolve signature-differs, map impl aliases, and upgrade 453 Any types (1.0.2.1)",
        severities=("medium_behavior_stub", "info_any_upgrade"),
        summary_blurb=(
            "Completes the remaining 814 binary-verified discrepancies in GTA VI "
            "`xboxsx-930 (1.0.2.1)`: 361 medium behavioral/structural cleanups (NOOP/const "
            "stubs, skipped/unused parameter slots, hard scalar/vector mismatches, `u32` "
            "zero-extended returns, 16B scenario-point low-qword reads, and 9+2=11/11 "
            "`signature-differs` promotions), 10 shared-implementation alias groups (23 "
            "natives), and 453 pure `Any` -> concrete x64 type upgrades."
        ),
        risk_rationale=(
            "Low-risk documentation, typing, and cleanup pass that brings `ragetools/vi-natives` "
            "to 100% parity with the 6,829 / 6,829 binary-verified `1.0.2.1` handler audit. "
            "Can optionally be split by namespace or `medium_behavior_stub` vs. `info_any_upgrade` "
            "if upstream maintainers prefer smaller diffs."
        ),
        include_extras=True,
    ),
)


def _escape_md_cell(text: Any) -> str:
    if text is None:
        return ""
    s = str(text).replace("\r\n", " ").replace("\n", " ").strip()
    return s.replace("|", "\\|")


def _primary_category(patch: dict[str, Any]) -> str:
    cats = patch.get("categories") or []
    if not cats:
        return "uncategorized"
    return min(cats, key=lambda c: (CATEGORY_RANK.get(c, 999), c))


def _patch_sort_key(patch: dict[str, Any]) -> tuple[int, str, str, str, str]:
    primary = _primary_category(patch)
    return (
        CATEGORY_RANK.get(primary, 999),
        primary,
        str(patch.get("namespace", "")),
        str(patch.get("name", "")),
        str(patch.get("hash", "")),
    )


def _summarize_patches(patches: list[dict[str, Any]]) -> dict[str, Any]:
    by_severity: dict[str, int] = collections.Counter(p["severity"] for p in patches)
    by_category: dict[str, int] = collections.Counter(
        c for p in patches for c in p.get("categories", [])
    )
    by_primary_category: dict[str, int] = collections.Counter(
        _primary_category(p) for p in patches
    )
    by_namespace: dict[str, int] = collections.Counter(p["namespace"] for p in patches)

    ordered_categories = {
        cat: by_category[cat]
        for cat in sorted(by_category, key=lambda c: (CATEGORY_RANK.get(c, 999), c))
    }
    ordered_primary = {
        cat: by_primary_category[cat]
        for cat in sorted(by_primary_category, key=lambda c: (CATEGORY_RANK.get(c, 999), c))
    }
    ordered_namespaces = {ns: by_namespace[ns] for ns in sorted(by_namespace)}

    return {
        "total_patches": len(patches),
        "by_severity": dict(sorted(by_severity.items())),
        "by_primary_category": ordered_primary,
        "by_category_tag": ordered_categories,
        "by_namespace": ordered_namespaces,
    }


def partition_patches(catalog: dict[str, Any]) -> dict[PhaseSpec, list[dict[str, Any]]]:
    """Partition all catalog patches strictly by PhaseSpec.severities."""
    if not isinstance(catalog, dict):
        raise ValueError("Input catalog root JSON must be an object")
    if catalog.get("schema") != EXPECTED_INPUT_SCHEMA:
        raise ValueError(
            f"Unexpected input schema: expected {EXPECTED_INPUT_SCHEMA!r}, "
            f"got {catalog.get('schema')!r}"
        )

    patches = catalog.get("patches")
    if not isinstance(patches, list) or not patches:
        raise ValueError("Input catalog has missing or empty 'patches' list")

    sev_to_spec: dict[str, PhaseSpec] = {}
    for spec in PHASE_SPECS:
        for sev in spec.severities:
            if sev in sev_to_spec:
                raise ValueError(f"Duplicate severity mapping for {sev!r}")
            sev_to_spec[sev] = spec

    buckets: dict[PhaseSpec, list[dict[str, Any]]] = {spec: [] for spec in PHASE_SPECS}
    seen_hashes: set[str] = set()

    for idx, patch in enumerate(patches):
        if not isinstance(patch, dict) or "hash" not in patch or "severity" not in patch:
            raise ValueError(f"Malformed patch record at index {idx}")
        h = patch["hash"]
        if h in seen_hashes:
            raise ValueError(f"Duplicate patch hash in input catalog: {h}")
        seen_hashes.add(h)

        sev = patch["severity"]
        spec = sev_to_spec.get(sev)
        if spec is None:
            raise ValueError(f"Unmapped severity {sev!r} on patch {h}")
        buckets[spec].append(patch)

    for spec in PHASE_SPECS:
        buckets[spec].sort(key=_patch_sort_key)

    return buckets


def build_phase_json(
    catalog: dict[str, Any],
    spec: PhaseSpec,
    patches: list[dict[str, Any]],
) -> dict[str, Any]:
    payload: dict[str, Any] = {
        "schema": PHASE_OUTPUT_SCHEMA,
        "phase": spec.phase,
        "slug": spec.slug,
        "title": spec.title,
        "pr_title": spec.pr_title,
        "game_build": catalog["game_build"],
        "binary": catalog["binary"],
        "source_schema": catalog["schema"],
        "source_audit": catalog["source_audit"],
        "severities": list(spec.severities),
        "summary": _summarize_patches(patches),
        "patches": patches,
    }
    if spec.include_extras:
        aliases = catalog.get("impl_aliases") or []
        baseline = catalog.get("baseline_signature_differs_confirmations") or []
        payload["baseline_signature_differs_confirmations"] = baseline
        payload["impl_aliases"] = aliases
        payload["summary"]["baseline_signature_differs_confirmations"] = len(baseline)
        payload["summary"]["impl_alias_groups"] = len(aliases)
        payload["summary"]["impl_alias_natives"] = sum(
            len(grp.get("natives", [])) for grp in aliases
        )
    return payload


def _render_patch_table(patches: list[dict[str, Any]], include_note: bool = True) -> list[str]:
    lines: list[str] = []
    if include_note:
        lines.append("| Hash | RVA | Native | Upstream Signature | Verified x64 Signature | Impl VA | Evidence |")
        lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    else:
        lines.append("| Hash | RVA | Native | Upstream Signature | Verified x64 Signature | Impl VA |")
        lines.append("| :--- | :--- | :--- | :--- | :--- | :--- |")

    for p in patches:
        native = f"`{p['namespace']}::{p['name']}`"
        impl_va = f"`{p['impl_va']}`" if p.get("impl_va") else "—"
        up_sig = f"`{_escape_md_cell(p.get('upstream_sig', ''))}`"
        x64_sig = f"`{_escape_md_cell(p.get('verified_x64_sig', ''))}`"
        if include_note:
            note = _escape_md_cell(p.get("note", ""))
            lines.append(
                f"| `{p['hash']}` | `{p['rva']}` | {native} | {up_sig} | {x64_sig} | {impl_va} | {note} |"
            )
        else:
            lines.append(
                f"| `{p['hash']}` | `{p['rva']}` | {native} | {up_sig} | {x64_sig} | {impl_va} |"
            )
    return lines


def build_phase_markdown(
    catalog: dict[str, Any],
    spec: PhaseSpec,
    phase_json: dict[str, Any],
) -> str:
    patches: list[dict[str, Any]] = phase_json["patches"]
    summary: dict[str, Any] = phase_json["summary"]
    coverage = catalog["coverage"]
    binary = catalog["binary"]

    lines: list[str] = [
        f"# {spec.title}",
        "",
        f"> **Suggested PR Title:** `{spec.pr_title}`",
        f"> **Target Repository:** `ragetools/vi-natives`",
        f"> **Machine-Readable Patch File:** [`{spec.slug}.json`]({spec.slug}.json) (`{PHASE_OUTPUT_SCHEMA}`)",
        f"> **Verified Build:** `{catalog['game_build']}` — `{binary['name']}` (ImageBase `{binary['image_base']}`, {coverage['verified_disasm']:,} / {coverage['total_natives']:,} handlers audited, `0` hash/RVA mismatches)",
        "",
        "## Summary",
        "",
        spec.summary_blurb,
        "",
        "### Why This Phase Matters",
        "",
        spec.risk_rationale,
        "",
        "## Breakdown by Primary Category",
        "",
        "| Primary Category | Description | Patch Count |",
        "| :--- | :--- | ---: |",
    ]

    for cat, count in summary["by_primary_category"].items():
        label = CATEGORY_LABELS.get(cat, cat)
        lines.append(f"| `{cat}` | {label} | {count} |")
    lines.append(f"| **Total** | **All patches in Phase {spec.phase}** | **{summary['total_patches']}** |")

    lines.extend(
        [
            "",
            "## Breakdown by Namespace",
            "",
            "| Namespace | Patches |",
            "| :--- | ---: |",
        ]
    )
    for ns, count in summary["by_namespace"].items():
        lines.append(f"| `{ns}` | {count} |")

    if spec.include_extras:
        baseline = phase_json.get("baseline_signature_differs_confirmations") or []
        aliases = phase_json.get("impl_aliases") or []

        lines.extend(
            [
                "",
                "## Baseline `signature-differs` Confirmations (2 + 9 = 11 / 11 Resolved)",
                "",
                "In addition to the 9 `signature_differs_resolved` discrepancy patches below, the following "
                "2 baseline handlers resolve the remaining upstream `rage.tools exe-behaviour+list-signature-differs` flags:",
                "",
                "| Hash | RVA | Native | Upstream Signature | Verified x64 Signature | Impl VA | Evidence |",
                "| :--- | :--- | :--- | :--- | :--- | :--- | :--- |",
            ]
        )
        for entry in baseline:
            native = f"`{entry['namespace']}::{entry['name']}`"
            impl_va = f"`{entry['impl_va']}`" if entry.get("impl_va") else "—"
            lines.append(
                f"| `{entry['hash']}` | `{entry['rva']}` | {native} | "
                f"`{_escape_md_cell(entry.get('upstream_sig', ''))}` | "
                f"`{_escape_md_cell(entry.get('verified_x64_sig', ''))}` | "
                f"{impl_va} | {_escape_md_cell(entry.get('note', ''))} |"
            )

        lines.extend(
            [
                "",
                f"## Shared-Implementation Alias Groups ({len(aliases)} Groups, {summary.get('impl_alias_natives', 0)} Natives)",
                "",
                "These native hashes resolve to the exact same final engine implementation VA in `game_scarlett_master.exe` (`1.0.2.1`):",
                "",
                "| Final Impl VA | Count | Aliased Natives |",
                "| :--- | ---: | :--- |",
            ]
        )
        for grp in aliases:
            members = grp.get("natives", [])
            member_str = ", ".join(
                f"`{m['namespace']}::{m['name']}` (`{m['hash']}`)" for m in members
            )
            lines.append(f"| `{grp['final_impl_va']}` | {len(members)} | {member_str} |")

    lines.extend(["", "## Patch Details", ""])

    grouped: dict[str, list[dict[str, Any]]] = collections.defaultdict(list)
    for p in patches:
        grouped[_primary_category(p)].append(p)

    ordered_cats = sorted(grouped.keys(), key=lambda c: (CATEGORY_RANK.get(c, 999), c))
    for cat in ordered_cats:
        group = grouped[cat]
        label = CATEGORY_LABELS.get(cat, cat)
        lines.append(f"### `{cat}` — {label} ({len(group)})")
        lines.append("")
        include_note = cat != "any_concrete_type_upgrade"
        lines.extend(_render_patch_table(group, include_note=include_note))
        lines.append("")

    lines.extend(
        [
            "## Verification",
            "",
            "Generated deterministically from `docs/ragetools-pr-patches.json` (`vise.vi-natives-abi-audit.v1`):",
            "",
            "```bash",
            "python scripts/generate-ragetools-prs.py --check",
            "python scripts/test-generate-ragetools-prs.py",
            "python scripts/check-repo-integrity.py",
            "```",
            "",
        ]
    )

    return "\n".join(lines)


def build_readme_markdown(
    catalog: dict[str, Any],
    phase_payloads: list[tuple[PhaseSpec, dict[str, Any]]],
) -> str:
    summary = catalog["summary"]
    coverage = catalog["coverage"]
    binary = catalog["binary"]
    total_packaged = sum(p["summary"]["total_patches"] for _, p in phase_payloads)

    lines: list[str] = [
        "# Upstream `ragetools/vi-natives` Phased PR Packages",
        "",
        "Ready-to-submit, severity-ordered pull request packages partitioning all "
        f"**{total_packaged:,}** binary-verified GTA VI `{catalog['game_build']}` ABI discrepancies "
        f"from [`docs/ragetools-pr-patches.json`](../ragetools-pr-patches.json) "
        f"(`{catalog['schema']}`).",
        "",
        f"- **Source Binary:** `{binary['name']}` (ImageBase `{binary['image_base']}`)",
        f"- **Audit Coverage:** {coverage['verified_disasm']:,} / {coverage['total_natives']:,} handlers across {coverage['namespaces']} namespaces (`{coverage['coverage_pct']:.1f}%`, `{catalog['source_audit']['hash_and_rva_mismatches']}` hash/RVA mismatches)",
        f"- **Partition Invariant:** `45 + 192 + 814 = {total_packaged:,}` patches (`0` overlap, `0` dropped)",
        "",
        "## Phased Submission Plan",
        "",
        "| Phase | PR Package (Markdown) | Machine-Readable JSON | Severities | Patches | Focus |",
        "| :---: | :--- | :--- | :--- | ---: | :--- |",
    ]

    for spec, payload in phase_payloads:
        sevs = ", ".join(f"`{s}`" for s in spec.severities)
        count = payload["summary"]["total_patches"]
        lines.append(
            f"| **{spec.phase}** | [`{spec.slug}.md`]({spec.slug}.md) | "
            f"[`{spec.slug}.json`]({spec.slug}.json) | {sevs} | **{count}** | "
            f"{_escape_md_cell(spec.summary_blurb)} |"
        )
    lines.append(
        f"| **Total** | — | [`../ragetools-pr-patches.json`](../ragetools-pr-patches.json) | "
        f"All 4 severities | **{total_packaged}** | "
        f"100% of audited ABI discrepancies + {summary['baseline_signature_differs_confirmations']} baseline "
        f"`signature-differs` confirmations + {summary['impl_alias_groups']} impl alias groups ({summary['impl_alias_natives']} natives) |"
    )

    lines.extend(
        [
            "",
            "## Recommended Upstream Submission Order",
            "",
            "1. **Submit Phase 1 first (`phase1-critical-45`):** Eliminates all 45 hard crash hazards "
            "(28 multi-cell `16B`–`80B` struct returns declared as 1-cell `Any` + 17 out-pointer / "
            "split-handle ABI mismatches). Smallest diff, highest safety impact.",
            "2. **Submit Phase 2 second (`phase2-high-192`):** Fixes 192 silent-failure & wrong-data "
            "ABI mismatches (`u64` hash/handle widths, AVX2 `ymm` by-val structs, packed 8B `Vector2`/"
            "`{u8,u8}` params, unzeroed partial returns, and 4 misnamed handlers).",
            "3. **Submit Phase 3 last (`phase3-medium-cleanup`):** Documents 109 NOOP/const stubs, "
            "completes all 11/11 `signature-differs` promotions, maps 10 shared-implementation alias "
            "groups (23 natives), cleans up skipped/unused parameter slots, and upgrades 453 `Any` "
            "types to concrete x64 types. If upstream maintainers prefer smaller PRs, Phase 3 can be "
            "split into `medium_behavior_stub` (361) and `info_any_upgrade` (453) directly from "
            "`phase3-medium-cleanup.json`.",
            "",
            "## Regenerating & Verifying Packages",
            "",
            "All files in this directory are generated deterministically by "
            "[`scripts/generate-ragetools-prs.py`](../../scripts/generate-ragetools-prs.py). "
            "Do not hand-edit generated files; regenerate or verify drift with:",
            "",
            "```bash",
            "# Regenerate all phased PR packages",
            "python scripts/generate-ragetools-prs.py",
            "",
            "# Drift check (CI / pre-commit)",
            "python scripts/generate-ragetools-prs.py --check",
            "",
            "# Unit tests (partition completeness, zero overlap, check mode)",
            "python scripts/test-generate-ragetools-prs.py",
            "",
            "# Full repo integrity check",
            "python scripts/check-repo-integrity.py",
            "```",
            "",
        ]
    )

    return "\n".join(lines)


def render_all_files(
    catalog: dict[str, Any],
    *,
    buckets: dict[PhaseSpec, list[dict[str, Any]]] | None = None,
) -> dict[str, str]:
    """Return mapping of filename -> UTF-8 text for all files under docs/ragetools-prs/."""
    if buckets is None:
        buckets = partition_patches(catalog)
    rendered: dict[str, str] = {}
    phase_payloads: list[tuple[PhaseSpec, dict[str, Any]]] = []

    for spec in PHASE_SPECS:
        patches = buckets[spec]
        payload = build_phase_json(catalog, spec, patches)
        phase_payloads.append((spec, payload))
        rendered[f"{spec.slug}.json"] = json.dumps(payload, indent=2, ensure_ascii=False) + "\n"
        rendered[f"{spec.slug}.md"] = build_phase_markdown(catalog, spec, payload)

    rendered["README.md"] = build_readme_markdown(catalog, phase_payloads)
    return rendered


def write_or_check(
    rendered: dict[str, str],
    output_dir: pathlib.Path,
    *,
    check_only: bool,
) -> tuple[bool, list[str]]:
    """Write rendered files or verify they match on disk byte-for-byte."""
    drifts: list[str] = []

    if check_only:
        for filename, expected_text in sorted(rendered.items()):
            target = output_dir / filename
            if not target.is_file():
                drifts.append(f"MISSING: {target}")
                continue
            actual_text = target.read_text(encoding="utf-8")
            if actual_text != expected_text:
                drifts.append(f"DRIFT: {target}")
        return (len(drifts) == 0), drifts

    output_dir.mkdir(parents=True, exist_ok=True)
    for filename, text in sorted(rendered.items()):
        target = output_dir / filename
        target.write_text(text, encoding="utf-8", newline="\n")
    return True, []


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Partition docs/ragetools-pr-patches.json into phased upstream PR packages."
    )
    parser.add_argument(
        "--input",
        type=pathlib.Path,
        default=DEFAULT_INPUT_PATH,
        help="Path to docs/ragetools-pr-patches.json",
    )
    parser.add_argument(
        "--output-dir",
        type=pathlib.Path,
        default=DEFAULT_OUTPUT_DIR,
        help="Output directory for phased PR packages (default: docs/ragetools-prs)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify generated files exist and match deterministically without modifying disk",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="emit_json",
        help="Emit machine-readable summary JSON to stdout",
    )
    args = parser.parse_args(argv)

    try:
        catalog = json.loads(args.input.read_text(encoding="utf-8"))
        buckets = partition_patches(catalog)
        rendered = render_all_files(catalog, buckets=buckets)
        ok, drifts = write_or_check(rendered, args.output_dir, check_only=args.check)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    counts = {spec.slug: len(buckets[spec]) for spec in PHASE_SPECS}
    total = sum(counts.values())

    if args.emit_json:
        print(
            json.dumps(
                {
                    "ok": ok,
                    "mode": "check" if args.check else "generate",
                    "total_patches": total,
                    "phases": counts,
                    "files": sorted(rendered.keys()),
                    "drifts": drifts,
                },
                indent=2,
            )
        )
    else:
        if args.check:
            if ok:
                print(
                    f"OK: {len(rendered)} phased PR package files verified "
                    f"({counts['phase1-critical-45']} + {counts['phase2-high-192']} + "
                    f"{counts['phase3-medium-cleanup']} = {total} patches, 0 drift)"
                )
            else:
                print("FAIL: Phased PR packages are out of sync:", file=sys.stderr)
                for msg in drifts:
                    print(f"  - {msg}", file=sys.stderr)
        else:
            print(
                f"Generated {len(rendered)} files in {args.output_dir} "
                f"({counts['phase1-critical-45']} + {counts['phase2-high-192']} + "
                f"{counts['phase3-medium-cleanup']} = {total} patches)"
            )

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
