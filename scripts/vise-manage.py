#!/usr/bin/env python3
"""VISE One-Command Installer, Diagnostics Doctor & Mod Manager CLI.

Zero-dependency Python 3 standard library tool for installing, diagnosing,
and managing VISE plugins and Luau scripts on Windows (ReVIctory/Vesper)
and Linux (PengVIn/xmem/Linux Vesper).
"""

from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import math
import os
import re
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import zipfile
import zlib
from dataclasses import dataclass, field
from fnmatch import fnmatchcase
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

CLI_VERSION = "0.1.0"

DEFAULT_VISE_INI = (
    "[vise]\n"
    "tick_hz = 60\n"
    "game_tick = frame\n"
    "poll_interval_ms = 25\n"
    "log_level = info\n"
    "enable_luau_watch = true\n"
    "enable_plugin_watch = false\n"
    "enable_overlay = true\n"
    "profiles_dir = profiles\n"
    "plugins_dir = plugins\n"
    "scripts_dir = scripts\n"
    "\n[luau]\n"
    "max_scripts = 32\n"
)

DEFAULT_VICEHOOK_INI = b"[keys]\r\nreload_key=145\r\n"

DEFAULT_CONFIG: Dict[str, Any] = {
    "tick_hz": 60,
    "game_tick": "frame",
    "poll_interval_ms": 25,
    "log_level": "info",
    "enable_luau_watch": True,
    "enable_plugin_watch": False,
    "enable_overlay": True,
    "enable_save_blob": True,
    "stop_game_watchdog": False,
    "text_label_max_overrides": 256,
    "text_label_store_kib": 256,
    "profiles_dir": "profiles",
    "plugins_dir": "plugins",
    "scripts_dir": "scripts",
    "max_scripts": 32,
    "max_source_bytes": 256 * 1024,
    "max_storage_bytes": 64 * 1024,
}

VALID_LOG_LEVELS = frozenset({"trace", "debug", "info", "warn", "error"})
VALID_GAME_TICKS = frozenset({"frame", "fixed"})
LUAU_MAX_SCRIPT_BYTES = 256 * 1024
LUAU_MAX_DIRECTORY_ENTRIES = 64
LUAU_MIN_SCRIPTS = 1
LUAU_MAX_SCRIPTS_UPPER = 64
LUAU_MIN_SOURCE_BYTES = 4 * 1024
LUAU_MAX_SOURCE_BYTES_UPPER = 1024 * 1024
LUAU_MIN_STORAGE_BYTES = 4 * 1024
LUAU_MAX_STORAGE_BYTES_UPPER = 1024 * 1024
LUAU_MAX_MODULE_NAME_BYTES = 128
LUAU_MAX_MODULE_SEGMENT_BYTES = 64
LUAU_MAX_MODULE_DEPTH = 4
LUAU_MAX_REQUIRE_DEPTH = 16
LUAU_LIMIT_BOUNDS: Dict[str, Tuple[int, int]] = {
    "max_scripts": (LUAU_MIN_SCRIPTS, LUAU_MAX_SCRIPTS_UPPER),
    "max_source_bytes": (LUAU_MIN_SOURCE_BYTES, LUAU_MAX_SOURCE_BYTES_UPPER),
    "max_storage_bytes": (LUAU_MIN_STORAGE_BYTES, LUAU_MAX_STORAGE_BYTES_UPPER),
}
MAX_CONFIG_BYTES = 256 * 1024
MAX_BUNDLE_FILES = 512
MAX_BUNDLE_ENTRY_BYTES = 128 * 1024 * 1024
MAX_BUNDLE_TOTAL_BYTES = 256 * 1024 * 1024
MAX_BINARY_INSPECT_BYTES = 256 * 1024 * 1024

CORE_INT_BOUNDS: Dict[str, Tuple[int, int]] = {
    "tick_hz": (1, 240),
    "poll_interval_ms": (5, 1000),
}
TEXT_LABEL_LIMIT_BOUNDS: Dict[str, Tuple[int, int]] = {
    "text_label_max_overrides": (1, 1024),
    "text_label_store_kib": (64, 1024),
}
ALL_KNOWN_INI_KEYS: Tuple[str, ...] = (
    "tick_hz",
    "game_tick",
    "poll_interval_ms",
    "log_level",
    "enable_luau_watch",
    "enable_plugin_watch",
    "enable_overlay",
    "enable_save_blob",
    "stop_game_watchdog",
    *TEXT_LABEL_LIMIT_BOUNDS,
    "profiles_dir",
    "plugins_dir",
    "scripts_dir",
    "max_scripts",
    "max_source_bytes",
    "max_storage_bytes",
)
INI_KEY_ALIAS_HINTS: Dict[str, str] = {
    "tick_rate": "tick_hz",
    "tickrate": "tick_hz",
    "tick_fps": "tick_hz",
    "tick_mode": "game_tick",
    "frame_tick": "game_tick",
    "poll_ms": "poll_interval_ms",
    "poll_interval": "poll_interval_ms",
    "max_script_bytes": "max_source_bytes",
    "max_script_size": "max_source_bytes",
    "script_max_bytes": "max_source_bytes",
    "max_scripts_count": "max_scripts",
    "storage_max_bytes": "max_storage_bytes",
    "overlay": "enable_overlay",
    "luau_watch": "enable_luau_watch",
    "loglevel": "log_level",
}

WINDOWS_RESERVED_NAMES = frozenset(
    {
        "con",
        "prn",
        "aux",
        "nul",
        *(f"com{i}" for i in range(1, 10)),
        *(f"lpt{i}" for i in range(1, 10)),
    }
)

MANIFEST_FILE_NAME = ".vise-manage-manifest.json"
MANIFEST_SCHEMA = "vise.manage-manifest.v1"
WINDOWS_INSTALL_RECORD = ".vise-install-manifest.json"
TRAINER_PLUGIN = "plugins/vise-menu.asi"
VODKA_NON_RUNNER_EXES = ("vodka-launcher.exe", "vodka-setup.exe")

WINDOWS_RUNNER_PATTERNS: Tuple[str, ...] = (
    "larp*.exe",
    "cnf-larp*.exe",
    "aura*.exe",
    "scarlett*.exe",
    "thanos*.exe",
    "kittygasm*.exe",
    "dilih*.exe",
    "jaxe*.exe",
    "sousa*.exe",
    "vodka*.exe",
    "gimzzy*.exe",
    "gimmzy*.exe",
    "minixs*.exe",
    "minivi*.exe",
    "darner*.exe",
    "victory*.exe",
    "oceandrive*.exe",
    "revictory*.exe",
    "nvictory*.exe",
    "bandaid.exe",
    "clancy.exe",
    "ctavi.exe",
    "darlinglucia.exe",
    "fatality.exe",
    "flint-vi*.exe",
    "justcity.exe",
    "kestrel-next.exe",
    "kovak.exe",
    "leila.exe",
    "leonida.exe",
    "palmline.exe",
    "pengvin*.exe",
    "port.exe",
    "ravana.exe",
    "revive-runtime.exe",
    "sixmoon.exe",
    "vivid.exe",
    "xcl.exe",
    "whiskey.exe",
    "vice-tay.exe",
    "vesper.exe",
    "foxhound.exe",
    "ditto.exe",
    "xmem.exe",
    "xmem-win.exe",
    "vice.exe",
)
# Downloaded setup programs and uninstallers match the patterns above (vodka-setup.exe) but are
# not runners: a folder that only holds one of them (Downloads) is not a runner folder.
NOT_RUNNER_PATTERNS: Tuple[str, ...] = (
    "*setup*", "*install*", "unins*", "*crash*", "*updat*", "*launcher*", "*helper*",
    "vc_redist*", "build-script-*", "game_*", "gta6", "gtavi", "ignition", "xsemu",
    "revive", "larpgpufixer", "dxc", "cargo", "rustc",
)
RUNNER_FOLDER_PATTERNS = (
    "cnf*", "app.skuza.vodka", "cgbj*", "sandbar*", "slaktarnvi*", "whiplash*",
    "smoothlarp*", "darlinglucia*", "delusion*", "project*kovak*", "project*revive*", "revive*", "mandy*",
    "hitman-v7*", "longroad*", "kilo-nvidia*", "cool_fox*", "oldwolf*", "razda4a*",
) + tuple(pattern[:-4].rstrip("*") + "*" for pattern in WINDOWS_RUNNER_PATTERNS)
LAUNCHER_FOLDERS = ("americaslauncher", "ignition", "xsemu", "vilauncher", "vicelauncher", "larplauncher", "larp-launcher")
RUST_OUTPUT_FOLDERS = ("release", "diag", "dist", "fast")
RUNNER_MARKERS = ("config.toml", "victory.toml", "larp.toml", "pengvin.toml", ".larp-root")
RUNNER_ASSET_DIRS = ("game", "larp", "xenon", "scarlett", "xmem", "mods", "shaders")
LINUX_RUNNER_BINS: Tuple[str, ...] = (
    "pengvin",
    "pengvin-linux",
    "xmem",
    "vesper",
    "victory",
    "revictory",
    "larp",
    "larpcity",
    "vodka",
    "minixs",
    "jaxe",
    "dilih",
    "darner",
    "foxhound",
    "oceandrive",
)
PENGVIN_PROTON_WINEDLLOVERRIDES = "mmdevapi=b;d3dcompiler_47=n,b;xinput1_4=n,b;winemenubuilder.exe=d"

# Layer 1 & Layer 2 VFS limits (mirrors plugins/vise-vfs/src/vfs_index.hpp & stream_index.hpp)
VFS_MAX_LOCAL_PATH_BYTES = 250
RSC8_MAGIC = 0x38435352  # Little-endian "RSC8"
STREAM_IGNORED_EXTENSIONS = frozenset({"txt", "md", "ini"})

# Mouse & Keyboard config defaults & clamp bounds (mirrors plugins/vise-mnk/src/mnk_config.hpp)
MNK_DEFAULTS: Dict[str, Any] = {
    "enabled": True,
    "mouse_look_on_start": False,
    "sensitivity": 1.00,
    "aim_sens_mult": 0.60,
    "deadzone_comp": 0.14,
    "mouse_smoothing": 0.35,
    "invert_y": False,
    "walk_scale": 0.45,
    "mouse_wheel_enabled": False,
}
MNK_FLOAT_BOUNDS: Dict[str, Tuple[float, float]] = {
    "sensitivity": (0.10, 5.00),
    "aim_sens_mult": (0.15, 1.50),
    "deadzone_comp": (0.00, 0.35),
    "mouse_smoothing": (0.00, 0.80),
    "walk_scale": (0.20, 0.80),
}

# ---------------------------------------------------------------------------
# Path & Input Validation
# ---------------------------------------------------------------------------


class CliError(Exception):
    """User-facing CLI error."""


def is_safe_relative_subdir(value: str) -> bool:
    """Matches core/src/core_config.cpp is_safe_relative_subdir."""
    if not value:
        return False
    for ch in value:
        code = ord(ch)
        if code < 0x20 or code == 0x7F or ch == ":":
            return False
    if value[0] in ("/", "\\"):
        return False
    parts = re.split(r"[/\\]", value)
    if any(part == ".." for part in parts):
        return False
    p = Path(value)
    if p.is_absolute() or p.anchor:
        return False
    if ".." in p.parts:
        return False
    return True


def normalize_archive_relpath(raw_path: str) -> Optional[str]:
    """Validate and normalize a relative archive path; return None if unsafe."""
    if not raw_path or "\x00" in raw_path:
        return None
    normalized = raw_path.replace("\\", "/")
    # Reject drive letters or absolute paths
    if normalized.startswith("/") or re.match(r"^[A-Za-z]:", normalized):
        return None
    parts = [part for part in normalized.split("/") if part not in ("", ".")]
    if not parts:
        return None
    for part in parts:
        if part == ".." or ":" in part:
            return None
        if any(ord(c) < 0x20 or ord(c) == 0x7F for c in part):
            return None
        if windows_cannot_store(part):
            return None
    return "/".join(parts)


def windows_cannot_store(part: str) -> bool:
    """True for a path part Windows would not keep as named: it drops a trailing dot or space
    (so 'a.dll.' writes over 'a.dll'), and CON, NUL, AUX.txt, COM1.log ... open devices."""
    if part.endswith((".", " ")):
        return True
    return part.split(".", 1)[0].rstrip(" ").lower() in WINDOWS_RESERVED_NAMES


def validate_single_filename(raw_name: str, kind: str) -> str:
    """Strictly validate a plugin or script name (no path traversal or separators)."""
    name = raw_name.strip()
    if not name:
        raise CliError(f"Invalid {kind} name: name must not be empty.")
    if "\x00" in name or any(ord(c) < 0x20 or ord(c) == 0x7F for c in name):
        raise CliError(f"Invalid {kind} name '{raw_name}': control characters are not allowed.")
    if "/" in name or "\\" in name or ":" in name:
        raise CliError(
            f"Invalid {kind} name '{raw_name}': path separators and drive letters are not allowed."
        )
    if name in (".", "..", ".disabled") or ".." in name:
        raise CliError(
            f"Invalid {kind} name '{raw_name}': path traversal segments are not allowed."
        )
    if name.startswith("."):
        raise CliError(f"Invalid {kind} name '{raw_name}': hidden filenames are not allowed.")
    stem = Path(name).stem.lower()
    if name.lower() in WINDOWS_RESERVED_NAMES or stem in WINDOWS_RESERVED_NAMES:
        raise CliError(f"Invalid {kind} name '{raw_name}': reserved filename.")
    return name


def ensure_within_dir(base_dir: Path, candidate: Path) -> Path:
    """Resolve candidate and guarantee it stays strictly inside base_dir."""
    base_resolved = base_dir.resolve()
    cand_resolved = candidate.resolve()
    try:
        cand_resolved.relative_to(base_resolved)
    except ValueError as exc:
        raise CliError(f"Path '{candidate}' escapes managed directory '{base_dir}'.") from exc
    if cand_resolved == base_resolved:
        raise CliError(f"Path '{candidate}' must reference a file inside '{base_dir}'.")
    return cand_resolved


def ensure_safe_write_target(base_dir: Path, candidate: Path) -> Path:
    """Ensure candidate is strictly inside base_dir and traverses no symlinks below base_dir."""
    base_resolved = base_dir.resolve()
    if candidate.is_absolute():
        try:
            rel = candidate.relative_to(base_resolved)
        except ValueError:
            try:
                rel = candidate.relative_to(base_dir)
            except ValueError as exc:
                raise CliError(
                    f"Path '{candidate}' escapes managed directory '{base_dir}'."
                ) from exc
    else:
        rel = candidate

    if not rel.parts or ".." in rel.parts:
        raise CliError(f"Path '{candidate}' must reference a file inside '{base_dir}'.")

    cur = base_resolved
    for part in rel.parts:
        cur = cur / part
        if cur.is_symlink():
            raise CliError(
                f"Refusing to follow symlink inside managed directory: '{cur}'."
            )

    return ensure_within_dir(base_resolved, cur)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest().lower()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().lower()


# ---------------------------------------------------------------------------
# vise.ini Parser (mirrors core/src/core_config.cpp)
# ---------------------------------------------------------------------------


@dataclass
class ConfigParseResult:
    ok: bool = True
    file_found: bool = False
    config: Dict[str, Any] = field(default_factory=lambda: dict(DEFAULT_CONFIG))
    errors: List[str] = field(default_factory=list)
    error_details: List[Dict[str, Any]] = field(default_factory=list)
    explicit_keys: Dict[str, str] = field(default_factory=dict)
    duplicate_keys: List[Dict[str, Any]] = field(default_factory=list)
    clamped_limits: List[Dict[str, Any]] = field(default_factory=list)
    # Keys under [luau] other than the Luau limits: the core skips them, so they have no effect.
    ignored_luau_keys: List[Dict[str, Any]] = field(default_factory=list)


def _strip_inline_comment(line: str) -> str:
    for idx, ch in enumerate(line):
        if ch in ("#", ";"):
            line = line[:idx]
            break
    return line.strip(" \t\r")


def _suggest_vise_ini_key(raw_key: str) -> Optional[str]:
    lower = raw_key.lower()
    if lower in INI_KEY_ALIAS_HINTS:
        return INI_KEY_ALIAS_HINTS[lower]
    matches = difflib.get_close_matches(lower, ALL_KNOWN_INI_KEYS, n=1, cutoff=0.6)
    return matches[0] if matches else None


def parse_vise_ini_text(text: str) -> ConfigParseResult:
    result = ConfigParseResult(ok=True, file_found=True, config=dict(DEFAULT_CONFIG))

    def _add_error(kind: str, line_no: int, message: str, fix: str, key: Optional[str] = None) -> None:
        result.ok = False
        full_msg = f"line {line_no}: {message}"
        result.errors.append(full_msg)
        result.error_details.append(
            {
                "kind": kind,
                "line": line_no,
                "key": key,
                "message": full_msg,
                "fix": fix,
            }
        )

    if "\x00" in text:
        _add_error(
            "nul_byte",
            1,
            "unexpected NUL byte in config",
            "Save vise.ini as plain UTF-8 text without binary NUL bytes.",
        )
        return result

    if text.startswith("\ufeff"):
        text = text[1:]

    seen_keys: Dict[str, Tuple[int, str]] = {}
    active_section = "vise"  # Keys before any header belong to [vise], as in core_config.cpp.
    lines = text.split("\n")
    for line_no, raw_line in enumerate(lines, start=1):
        line = _strip_inline_comment(raw_line)
        if not line:
            continue

        if line.startswith("["):
            if not line.endswith("]") or len(line) < 2:
                _add_error(
                    "malformed_section",
                    line_no,
                    "malformed section header",
                    "Use a properly closed '[vise]' or '[luau]' section header in vise.ini.",
                )
                continue
            section = line[1:-1].strip(" \t\r")
            if section.lower() in ("vise", "luau"):
                active_section = section.lower()
            else:
                _add_error(
                    "unknown_section",
                    line_no,
                    f"unsupported section '[{section}]'",
                    f"Remove unsupported section '[{section}]'. vise.ini accepts [vise] for core "
                    "settings and [luau] for " + ", ".join(LUAU_LIMIT_BOUNDS) + ".",
                )
            continue

        if "=" not in line:
            _add_error(
                "syntax",
                line_no,
                "expected 'key = value'",
                "Format each entry as 'key = value' or comment it out with '#' or ';'.",
            )
            continue

        raw_key, raw_val = line.split("=", 1)
        raw_key = raw_key.strip(" \t\r")
        value = raw_val.strip(" \t\r")
        if not raw_key:
            _add_error(
                "syntax",
                line_no,
                "empty key name",
                "Provide a valid vise.ini key name before '=' or remove the line.",
            )
            continue
        if not value:
            _add_error(
                "empty_value",
                line_no,
                f"empty value for key '{raw_key}'",
                f"Assign a valid value to '{raw_key}' or remove the line to use the default.",
                key=raw_key.lower(),
            )
            continue

        key = raw_key.lower()
        if active_section == "luau" and key not in LUAU_LIMIT_BOUNDS:
            suggestion = _suggest_vise_ini_key(raw_key)
            result.ignored_luau_keys.append(
                {
                    "key": key,
                    "line": line_no,
                    "value": value,
                    "suggestion": suggestion if suggestion in LUAU_LIMIT_BOUNDS else None,
                    "core_key": key in ALL_KNOWN_INI_KEYS,
                }
            )
            continue

        if key in seen_keys:
            first_line, first_value = seen_keys[key]
            result.duplicate_keys.append(
                {
                    "key": key,
                    "first_line": first_line,
                    "line": line_no,
                    "first_value": first_value,
                    "value": value,
                }
            )
        else:
            seen_keys[key] = (line_no, value)
        result.explicit_keys[key] = value

        if key in CORE_INT_BOUNDS:
            min_v, max_v = CORE_INT_BOUNDS[key]
            if re.fullmatch(r"[+-]?\d+", value):
                parsed_int = int(value)
                if not value.isdigit() or not (min_v <= parsed_int <= max_v):
                    _add_error(
                        "out_of_range",
                        line_no,
                        f"{key}={value} is out of range [{min_v}, {max_v}]",
                        f"Set {key} in vise.ini to an integer between {min_v} and {max_v} (default {DEFAULT_CONFIG[key]}).",
                        key=key,
                    )
                else:
                    result.config[key] = parsed_int
            else:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid integer for {key}: '{value}' (expected integer in [{min_v}, {max_v}])",
                    f"Set {key} in vise.ini to a plain integer between {min_v} and {max_v} (default {DEFAULT_CONFIG[key]}).",
                    key=key,
                )
        elif key in TEXT_LABEL_LIMIT_BOUNDS:
            min_v, max_v = TEXT_LABEL_LIMIT_BOUNDS[key]
            if re.fullmatch(r"[0-9]+", value):
                digits = value.lstrip("0") or "0"
                # Very long decimal integers still clamp to the ceiling.
                configured = int(digits) if len(digits) <= 10 else digits
                clamped = max(min_v, min(max_v, configured)) if isinstance(configured, int) else max_v
                result.config[key] = clamped
                if configured != clamped:
                    result.clamped_limits.append(
                        {
                            "key": key,
                            "line": line_no,
                            "configured": configured,
                            "clamped": clamped,
                            "min": min_v,
                            "max": max_v,
                        }
                    )
            else:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid integer for {key}: '{value}' (expected unsigned integer)",
                    f"Set {key} in vise.ini to a plain integer in [{min_v}, {max_v}].",
                    key=key,
                )
        elif key == "game_tick":
            lower = value.lower()
            if lower not in VALID_GAME_TICKS:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid game_tick '{value}' (must be frame or fixed)",
                    "Set game_tick in vise.ini to frame (tick on every game frame) or fixed (tick at tick_hz).",
                    key=key,
                )
            else:
                result.config["game_tick"] = lower
        elif key == "log_level":
            lower = value.lower()
            if lower not in VALID_LOG_LEVELS:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid log_level '{value}' (must be one of trace, debug, info, warn, error)",
                    "Set log_level in vise.ini to one of: trace, debug, info, warn, error.",
                    key=key,
                )
            else:
                result.config["log_level"] = lower
        elif key in (
            "enable_luau_watch",
            "enable_plugin_watch",
            "enable_overlay",
            "enable_save_blob",
            "stop_game_watchdog",
        ):
            lower = value.lower()
            if lower in ("true", "1"):
                result.config[key] = True
            elif lower in ("false", "0"):
                result.config[key] = False
            else:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid boolean for {key}: '{value}' (must be true, false, 1, or 0)",
                    f"Set {key} in vise.ini to true, false, 1, or 0.",
                    key=key,
                )
        elif key in ("profiles_dir", "plugins_dir", "scripts_dir"):
            if not is_safe_relative_subdir(value):
                _add_error(
                    "invalid_path",
                    line_no,
                    f"{key}='{value}' must be a safe relative subdirectory",
                    f"Set {key} to a relative folder inside the runner directory (e.g. '{DEFAULT_CONFIG[key]}').",
                    key=key,
                )
            else:
                result.config[key] = value
        elif key in LUAU_LIMIT_BOUNDS:
            min_v, max_v = LUAU_LIMIT_BOUNDS[key]
            if re.fullmatch(r"[+-]?\d+", value):
                raw_int = int(value)
                if not value.isdigit() or not (min_v <= raw_int <= max_v):
                    _add_error(
                        "out_of_range",
                        line_no,
                        f"{key}={value} is out of range [{min_v}, {max_v}]",
                        f"Set {key} in vise.ini to an integer in [{min_v}, {max_v}] (default {DEFAULT_CONFIG[key]}).",
                        key=key,
                    )
                    if value.isdigit():
                        clamped_val = max(min_v, min(max_v, raw_int))
                        result.config[key] = clamped_val
                        result.clamped_limits.append(
                            {
                                "key": key,
                                "line": line_no,
                                "configured": raw_int,
                                "clamped": clamped_val,
                                "min": min_v,
                                "max": max_v,
                            }
                        )
                else:
                    result.config[key] = raw_int
            else:
                _add_error(
                    "invalid_type",
                    line_no,
                    f"invalid integer for {key}: '{value}' (expected integer in [{min_v}, {max_v}])",
                    f"Set {key} in vise.ini to a plain integer in [{min_v}, {max_v}] (default {DEFAULT_CONFIG[key]}).",
                    key=key,
                )
        else:
            suggestion = _suggest_vise_ini_key(raw_key)
            if suggestion:
                fix_hint = f"Replace unknown key '{raw_key}' with '{suggestion}' in vise.ini."
            else:
                fix_hint = (
                    f"Remove unknown key '{raw_key}' from vise.ini (valid keys: "
                    + ", ".join(ALL_KNOWN_INI_KEYS)
                    + ")."
                )
            _add_error(
                "unknown_key",
                line_no,
                f"unknown key '{raw_key}'",
                fix_hint,
                key=key,
            )

    return result


def load_vise_ini(path: Path) -> ConfigParseResult:
    if not path.exists() and not path.is_symlink():
        return ConfigParseResult(ok=True, file_found=False, config=dict(DEFAULT_CONFIG))
    if path.is_symlink() and not path.exists():
        msg = "vise.ini is a broken symlink"
        return ConfigParseResult(
            ok=False,
            file_found=True,
            config=dict(DEFAULT_CONFIG),
            errors=[msg],
            error_details=[
                {
                    "kind": "broken_symlink",
                    "line": 0,
                    "key": None,
                    "message": msg,
                    "fix": "Remove the broken vise.ini symlink or regenerate it with 'vise-manage install --force-config'.",
                }
            ],
        )
    if not path.is_file():
        msg = "vise.ini path is not a regular file"
        return ConfigParseResult(
            ok=False,
            file_found=True,
            config=dict(DEFAULT_CONFIG),
            errors=[msg],
            error_details=[
                {
                    "kind": "not_regular_file",
                    "line": 0,
                    "key": None,
                    "message": msg,
                    "fix": "Ensure vise.ini is a regular UTF-8 text file.",
                }
            ],
        )
    size = path.stat().st_size
    if size > MAX_CONFIG_BYTES:
        msg = f"vise.ini exceeds maximum allowed size ({MAX_CONFIG_BYTES} bytes)"
        return ConfigParseResult(
            ok=False,
            file_found=True,
            config=dict(DEFAULT_CONFIG),
            errors=[msg],
            error_details=[
                {
                    "kind": "file_size",
                    "line": 0,
                    "key": None,
                    "message": msg,
                    "fix": f"Trim vise.ini below {MAX_CONFIG_BYTES:,} bytes.",
                }
            ],
        )
    raw_bytes = path.read_bytes()
    if b"\x00" in raw_bytes:
        return parse_vise_ini_text("\x00")
    text = raw_bytes.decode("utf-8", errors="replace")
    return parse_vise_ini_text(text)


def apply_install_ini_defaults(raw_bytes: Optional[bytes]) -> bytes:
    """Apply the current defaults to a bundle config used for a fresh or forced install."""
    if raw_bytes is None:
        return DEFAULT_VISE_INI.encode("utf-8")

    text = raw_bytes.decode("utf-8-sig", errors="replace")
    if not parse_vise_ini_text(text).ok:
        return DEFAULT_VISE_INI.encode("utf-8")

    defaults = {"[vise]": "enable_overlay = true", "[luau]": "max_scripts = 32"}
    written = set()
    lines = []
    for line in text.splitlines():
        content = _strip_inline_comment(line)
        key = content.partition("=")[0].strip().lower()
        if "=" in content and key in ("enable_overlay", "max_scripts"):
            continue
        lines.append(line)
        section = content.strip().lower()
        if section in defaults and section not in written:
            lines.append(defaults[section])
            written.add(section)
    for section, setting in defaults.items():
        if section not in written:
            lines.extend(("", section, setting))
    return ("\n".join(lines) + "\n").encode("utf-8")


# ---------------------------------------------------------------------------
# Pure-Python PE64 & ELF64 Binary Inspector
# ---------------------------------------------------------------------------


@dataclass
class BinaryInfo:
    format: str  # "PE64", "ELF64", "UNKNOWN"
    valid: bool
    arch: str
    error: Optional[str] = None
    exports: List[str] = field(default_factory=list)
    imports: List[str] = field(default_factory=list)

    @property
    def exports_vise_plugin_init(self) -> bool:
        return "vise_plugin_init" in self.exports

    @property
    def exports_vise_plugin_shutdown(self) -> bool:
        return "vise_plugin_shutdown" in self.exports

    @property
    def exports_vise_luau_watch(self) -> bool:
        return "vise_luau_watch_directory" in self.exports

    @property
    def exports_vise_core_bootstrap(self) -> bool:
        return (
            "vise_core_bootstrap" in self.exports
            or "vise_core_bootstrap_utf8" in self.exports
        )

    @property
    def exports_shvi_plugin_load(self) -> bool:
        return "shvi_plugin_load" in self.exports

    @property
    def imports_vicehook_dll(self) -> bool:
        return any(imp.lower() == "vicehook.dll" for imp in self.imports)

    @property
    def exports_vicehook_bridge(self) -> bool:
        return "scriptRegister" in self.exports and "nativeCall" in self.exports

    @property
    def exports_vise_vicehook_bind(self) -> bool:
        return "vise_compat_vicehook_init" in self.exports


def _read_c_string(data: bytes, offset: int, max_len: int = 512) -> Optional[str]:
    if offset < 0 or offset >= len(data):
        return None
    end = data.find(b"\x00", offset, min(len(data), offset + max_len))
    if end == -1:
        return None
    return data[offset:end].decode("ascii", errors="replace")


def _rva_to_offset(rva: int, sections: Sequence[Tuple[int, int, int, int]]) -> Optional[int]:
    for virt_addr, virt_size, raw_ptr, raw_size in sections:
        span = max(virt_size, raw_size)
        if virt_addr <= rva < virt_addr + span:
            file_off = raw_ptr + (rva - virt_addr)
            if file_off < raw_ptr + raw_size:
                return file_off
    return None


def inspect_pe64_bytes(data: bytes) -> BinaryInfo:
    if len(data) < 64 or data[:2] != b"MZ":
        return BinaryInfo(format="UNKNOWN", valid=False, arch="unknown", error="missing MZ header")

    e_lfanew = struct.unpack_from("<I", data, 60)[0]
    if e_lfanew < 64 or e_lfanew + 24 > len(data):
        return BinaryInfo(
            format="PE64", valid=False, arch="unknown", error=f"invalid PE offset ({e_lfanew})"
        )
    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        return BinaryInfo(format="PE64", valid=False, arch="unknown", error="missing PE signature")

    coff_off = e_lfanew + 4
    machine, num_sections, _, _, _, opt_header_size, _ = struct.unpack_from(
        "<HHIIIHH", data, coff_off
    )
    if machine != 0x8664:
        return BinaryInfo(
            format="PE64",
            valid=False,
            arch=f"0x{machine:04X}",
            error=f"not x86_64 PE image (machine=0x{machine:04X})",
        )

    opt_off = coff_off + 20
    if opt_header_size < 112 or opt_off + opt_header_size > len(data):
        return BinaryInfo(
            format="PE64", valid=False, arch="x86_64", error="truncated PE optional header"
        )

    opt_magic = struct.unpack_from("<H", data, opt_off)[0]
    if opt_magic != 0x020B:
        return BinaryInfo(
            format="PE64",
            valid=False,
            arch="x86_64",
            error=f"not PE32+ image (magic=0x{opt_magic:04X})",
        )

    num_rva_and_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]
    export_rva = 0
    export_size = 0
    import_rva = 0
    import_size = 0
    delay_import_rva = 0
    delay_import_size = 0
    if num_rva_and_sizes >= 1 and opt_header_size >= 120:
        export_rva, export_size = struct.unpack_from("<II", data, opt_off + 112)
    if num_rva_and_sizes >= 2 and opt_header_size >= 128:
        import_rva, import_size = struct.unpack_from("<II", data, opt_off + 120)
    if num_rva_and_sizes >= 14 and opt_header_size >= 224:
        delay_import_rva, delay_import_size = struct.unpack_from("<II", data, opt_off + 216)

    sec_off = opt_off + opt_header_size
    sections: List[Tuple[int, int, int, int]] = []
    for i in range(num_sections):
        entry_off = sec_off + i * 40
        if entry_off + 40 > len(data):
            break
        virt_size, virt_addr, raw_size, raw_ptr = struct.unpack_from(
            "<IIII", data, entry_off + 8
        )
        sections.append((virt_addr, virt_size, raw_ptr, raw_size))

    exports: List[str] = []
    if export_rva and export_size:
        exp_off = _rva_to_offset(export_rva, sections)
        if exp_off is not None and exp_off + 40 <= len(data):
            num_names = struct.unpack_from("<I", data, exp_off + 24)[0]
            addr_of_names_rva = struct.unpack_from("<I", data, exp_off + 32)[0]
            names_off = _rva_to_offset(addr_of_names_rva, sections)
            if names_off is not None:
                # Cap iteration defensively against corrupt headers
                limit = min(num_names, 65536)
                for idx in range(limit):
                    ptr_off = names_off + idx * 4
                    if ptr_off + 4 > len(data):
                        break
                    name_rva = struct.unpack_from("<I", data, ptr_off)[0]
                    name_file_off = _rva_to_offset(name_rva, sections)
                    if name_file_off is None:
                        continue
                    sym = _read_c_string(data, name_file_off)
                    if sym:
                        exports.append(sym)

    imports: List[str] = []
    seen_imports: set[str] = set()

    def _record_import(dll_name: Optional[str]) -> None:
        if not dll_name:
            return
        low_dll = dll_name.lower()
        if low_dll not in seen_imports:
            seen_imports.add(low_dll)
            imports.append(dll_name)

    if import_rva and import_size:
        imp_off = _rva_to_offset(import_rva, sections)
        if imp_off is not None:
            for idx in range(4096):
                desc_off = imp_off + idx * 20
                if desc_off + 20 > len(data):
                    break
                orig_ft, ts, fwd, name_rva, first_ft = struct.unpack_from("<IIIII", data, desc_off)
                if orig_ft == 0 and ts == 0 and fwd == 0 and name_rva == 0 and first_ft == 0:
                    break
                if name_rva:
                    name_file_off = _rva_to_offset(name_rva, sections)
                    if name_file_off is not None:
                        _record_import(_read_c_string(data, name_file_off))

    if delay_import_rva and delay_import_size:
        dimp_off = _rva_to_offset(delay_import_rva, sections)
        if dimp_off is not None:
            for idx in range(4096):
                desc_off = dimp_off + idx * 32
                if desc_off + 32 > len(data):
                    break
                fields = struct.unpack_from("<IIIIIIII", data, desc_off)
                if all(f == 0 for f in fields):
                    break
                attrs, dll_name_rva = fields[0], fields[1]
                if (attrs & 1) and dll_name_rva:
                    name_file_off = _rva_to_offset(dll_name_rva, sections)
                    if name_file_off is not None:
                        _record_import(_read_c_string(data, name_file_off))

    return BinaryInfo(format="PE64", valid=True, arch="x86_64", exports=exports, imports=imports)


def inspect_elf64_bytes(data: bytes) -> BinaryInfo:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return BinaryInfo(
            format="UNKNOWN", valid=False, arch="unknown", error="missing ELF magic"
        )

    ei_class = data[4]
    ei_data = data[5]
    if ei_class != 2:
        return BinaryInfo(
            format="ELF64", valid=False, arch="unknown", error=f"not ELF64 (class={ei_class})"
        )
    if ei_data != 1:
        return BinaryInfo(
            format="ELF64",
            valid=False,
            arch="unknown",
            error=f"not little-endian ELF64 (data={ei_data})",
        )

    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_machine != 62:  # EM_X86_64
        return BinaryInfo(
            format="ELF64",
            valid=False,
            arch=f"machine={e_machine}",
            error=f"not x86_64 ELF64 (e_machine={e_machine})",
        )
    if e_type != 3:  # ET_DYN
        return BinaryInfo(
            format="ELF64",
            valid=False,
            arch="x86_64",
            error=f"not ELF shared object (e_type={e_type}, expected ET_DYN=3)",
        )

    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 54)

    exports: List[str] = []

    # Primary path: parse SHT_DYNSYM (11) section headers
    if e_shoff and e_shnum and e_shentsize >= 64:
        shdrs: List[Tuple[int, int, int, int, int]] = []
        for idx in range(min(e_shnum, 4096)):
            off = e_shoff + idx * e_shentsize
            if off + 64 > len(data):
                break
            sh_type = struct.unpack_from("<I", data, off + 4)[0]
            sh_offset, sh_size = struct.unpack_from("<QQ", data, off + 24)
            sh_link = struct.unpack_from("<I", data, off + 40)[0]
            sh_entsize = struct.unpack_from("<Q", data, off + 56)[0]
            shdrs.append((sh_type, sh_offset, sh_size, sh_link, sh_entsize))

        for sh_type, sh_offset, sh_size, sh_link, sh_entsize in shdrs:
            if sh_type != 11:  # SHT_DYNSYM
                continue
            if sh_link >= len(shdrs):
                continue
            _, str_off, str_size, _, _ = shdrs[sh_link]
            if str_off + str_size > len(data):
                continue
            strtab = data[str_off : str_off + str_size]
            entsize = sh_entsize if sh_entsize >= 24 else 24
            count = min(sh_size // entsize, 65536)
            for s_idx in range(count):
                sym_off = sh_offset + s_idx * entsize
                if sym_off + 24 > len(data):
                    break
                st_name, st_info, _, st_shndx = struct.unpack_from("<IBBH", data, sym_off)
                st_bind = st_info >> 4
                # Defined global (1) or weak (2) symbol
                if st_shndx == 0 or st_bind not in (1, 2):
                    continue
                sym = _read_c_string(strtab, st_name)
                if sym:
                    exports.append(sym)

    # Fallback path: if section headers stripped, walk PT_DYNAMIC
    if not exports and e_phoff and e_phnum and e_phentsize >= 56:
        loads: List[Tuple[int, int, int]] = []  # (p_vaddr, p_offset, p_filesz)
        dyn_off = None
        dyn_size = 0
        for idx in range(min(e_phnum, 1024)):
            off = e_phoff + idx * e_phentsize
            if off + 56 > len(data):
                break
            p_type = struct.unpack_from("<I", data, off)[0]
            p_offset, p_vaddr, _, p_filesz = struct.unpack_from("<QQQQ", data, off + 8)
            if p_type == 1:  # PT_LOAD
                loads.append((p_vaddr, p_offset, p_filesz))
            elif p_type == 2:  # PT_DYNAMIC
                dyn_off = p_offset
                dyn_size = p_filesz

        def vaddr_to_off(vaddr: int) -> Optional[int]:
            for pv, po, pfs in loads:
                if pv <= vaddr < pv + pfs:
                    return po + (vaddr - pv)
            return None

        if dyn_off is not None and dyn_off + dyn_size <= len(data):
            dt_strtab = None
            dt_symtab = None
            dt_strsz = None
            dt_syment = 24
            dt_hash = None
            for off in range(dyn_off, dyn_off + dyn_size - 15, 16):
                d_tag, d_val = struct.unpack_from("<qQ", data, off)
                if d_tag == 0:
                    break
                if d_tag == 5:  # DT_STRTAB
                    dt_strtab = d_val
                elif d_tag == 6:  # DT_SYMTAB
                    dt_symtab = d_val
                elif d_tag == 10:  # DT_STRSZ
                    dt_strsz = d_val
                elif d_tag == 11:  # DT_SYMENT
                    dt_syment = d_val or 24
                elif d_tag == 4:  # DT_HASH
                    dt_hash = d_val

            if dt_strtab is not None and dt_symtab is not None and dt_strsz:
                str_off = vaddr_to_off(dt_strtab)
                sym_off = vaddr_to_off(dt_symtab)
                if str_off is not None and sym_off is not None and str_off + dt_strsz <= len(data):
                    strtab = data[str_off : str_off + dt_strsz]
                    nchain = 0
                    if dt_hash is not None:
                        h_off = vaddr_to_off(dt_hash)
                        if h_off is not None and h_off + 8 <= len(data):
                            _, nchain = struct.unpack_from("<II", data, h_off)
                    if nchain == 0 and str_off > sym_off:
                        nchain = (str_off - sym_off) // dt_syment
                    for s_idx in range(min(nchain, 65536)):
                        cur = sym_off + s_idx * dt_syment
                        if cur + 24 > len(data):
                            break
                        st_name, st_info, _, st_shndx = struct.unpack_from("<IBBH", data, cur)
                        st_bind = st_info >> 4
                        if st_shndx == 0 or st_bind not in (1, 2):
                            continue
                        sym = _read_c_string(strtab, st_name)
                        if sym:
                            exports.append(sym)

    return BinaryInfo(format="ELF64", valid=True, arch="x86_64", exports=exports)


def inspect_binary_file(path: Path) -> BinaryInfo:
    try:
        st = path.stat()
        if st.st_size > MAX_BINARY_INSPECT_BYTES:
            return BinaryInfo(
                format="UNKNOWN",
                valid=False,
                arch="unknown",
                error=f"binary exceeds maximum inspection size ({MAX_BINARY_INSPECT_BYTES} bytes)",
            )
        data = path.read_bytes()
    except OSError as exc:
        return BinaryInfo(format="UNKNOWN", valid=False, arch="unknown", error=str(exc))

    if len(data) == 0:
        return BinaryInfo(
            format="EMPTY",
            valid=False,
            arch="unknown",
            error="zero-byte binary file",
        )
    if data[:2] == b"MZ":
        return inspect_pe64_bytes(data)
    if data[:4] == b"\x7fELF":
        return inspect_elf64_bytes(data)
    return BinaryInfo(
        format="UNKNOWN",
        valid=False,
        arch="unknown",
        error="unrecognized binary magic (expected PE64 'MZ' or ELF64 '\\x7fELF')",
    )


# ---------------------------------------------------------------------------
# Platform Detection
# ---------------------------------------------------------------------------


def detect_platform(
    requested: str,
    target_dir: Optional[Path] = None,
    bundle_paths: Optional[Iterable[str]] = None,
) -> str:
    if requested in ("windows", "linux"):
        return requested

    if target_dir is not None and target_dir.is_dir():
        win_hints = (
            (target_dir / "vise_core.dll").is_file()
            or (target_dir / "xinput1_4.dll").is_file()
            or (target_dir / "xinput1_4.dll.off").is_file()
            or (target_dir / "victory.exe").is_file()
            or any(target_dir.glob("*.exe"))
            or any((target_dir / "plugins").glob("*.asi"))
        )
        linux_hints = (
            (target_dir / "libvise_core.so").is_file()
            or any(_is_linux_runner_bin(entry) for entry in _runner_dir_entries(target_dir))
            or any((target_dir / "plugins").glob("*.so"))
        )
        if win_hints and not linux_hints:
            return "windows"
        if linux_hints and not win_hints:
            return "linux"

    if bundle_paths is not None:
        paths = list(bundle_paths)
        has_win = any(
            p.lower() in ("vise_core.dll", "xinput1_4.dll") or p.lower().endswith(".asi")
            for p in paths
        )
        has_linux = any(
            p == "libvise_core.so" or p.endswith(".so")
            for p in paths
        )
        if has_win and not has_linux:
            return "windows"
        if has_linux and not has_win:
            return "linux"

    return "windows" if os.name == "nt" else "linux"


# ---------------------------------------------------------------------------
# vise.log Parser & Actionable Fix Recommendations
# ---------------------------------------------------------------------------

RE_BOOTSTRAP = re.compile(
    r"^(?:\[INFO\]\s+)?(?:vise_core|libvise_core\.so)\s+bootstrap started;\s+root=(.+)$"
)
RE_MATCHED_IMAGE = re.compile(
    r"matched target image(?:\s+via\s+/proc/self/maps)?:\s*"
    r"build='([^']+)'\s+executable='([^']+)'\s+base=(0x[0-9A-Fa-f]+)"
    r"(?:\s+image_size=(\d+))?(?:\s+coff_timestamp=(0x[0-9A-Fa-f]+))?"
)
RE_NATIVE_VERIFY = re.compile(
    r"live native handler verification:\s*verified=(\d+),\s*skipped=(\d+)"
)
RE_NATIVE_DISCOVERY = re.compile(
    r"live native discovery complete:\s*named=(\d+),\s*pdata_total=(\d+),\s*total_registered=(\d+)"
)
RE_NATIVE_REGISTRY = re.compile(r"native registry attached to core\s*\(count=(\d+)\)")
RE_LOADED_PLUGIN = re.compile(r"loaded plugin\s+'([^']+)'")
RE_PLUGIN_SUMMARY = re.compile(
    r"plugin directory load complete:\s*loaded=(\d+),\s*failed=(\d+)"
)
RE_LUAU_WATCH_ACTIVE = re.compile(r"luau directory watch active:\s*'([^']+)'")
RE_LUAU_WATCH_SKIPPED = re.compile(r"luau directory watch skipped;\s*(.+)")
RE_HOOK_INSTALLED = re.compile(
    r"script-thread inline hook installed at\s+(0x[0-9A-Fa-f]+)\s*"
    r"\(rva=(0x[0-9A-Fa-f]+),\s*patch_len=(\d+)\)"
)
RE_HOOK_SKIPPED = re.compile(r"script-thread inline hook skipped\s*\((.+)\)")
RE_HOOK_UNINSTALLED = re.compile(r"script-thread inline hook uninstalled")
RE_OVERLAY_STATUS = re.compile(r"DX12 ImGui overlay\s+(.+)")


def suggest_fix_for_log_line(level: str, message: str) -> str:
    low = message.lower()
    if "vise.ini" in low or "config" in low:
        return "Check vise.ini syntax/keys or regenerate a clean config with 'vise-manage install --force-config'."
    if "script-thread inline hook skipped" in low:
        return (
            "Verify runner W^X/SELinux permissions and ensure nothing else patched RVA 0x03DE2550; "
            "VISE fell back to its worker tick loop."
        )
    if "luau directory watch skipped" in low:
        return "Create the scripts/ directory as a regular folder (not a symlink) and ensure enable_luau_watch = true."
    if "profile" in low or "native map" in low:
        return "Verify profiles/1.0.2.1.json and profiles/natives.1.0.2.1.json or reinstall profiles via 'vise-manage install'."
    if "vise_plugin_init" in low or "abi" in low or "plugin" in low or "failed to load" in low:
        return (
            "Rebuild the failing plugin against VISE C ABI 1.1 or temporarily disable it with "
            "'vise-manage plugins disable <name> --target <runner_dir>'."
        )
    if "1.0.2.1" in low:
        return "Verify profiles/1.0.2.1.json and profiles/natives.1.0.2.1.json or reinstall profiles via 'vise-manage install'."
    if "vise_linux_skip_tls_check" in low:
        return "Unset VISE_LINUX_SKIP_TLS_CHECK unless your Linux runner uses a non-standard %gs TLS layout."
    if "overlay" in low or "dx12" in low:
        return "Set enable_overlay = false in vise.ini to disable the DX12 ImGui overlay."
    if level == "ERROR":
        return "Inspect vise.log around this error and verify installed core binaries, plugins, and profiles."
    return "Review this warning in vise.log to confirm it is expected for your runner setup."


def parse_vise_log(path: Path) -> Dict[str, Any]:
    info: Dict[str, Any] = {
        "exists": path.is_file(),
        "path": str(path),
        "line_count": 0,
        "bootstrap_root": None,
        "matched_image": None,
        "verified_natives": None,
        "skipped_natives": None,
        "pdata_natives": None,
        "total_registered_natives": None,
        "loaded_plugins": [],
        "plugin_load_counts": None,
        "luau_watch": {"status": "not_observed", "path": None, "detail": None},
        "script_thread_hook": {
            "status": "not_observed",
            "address": None,
            "rva": None,
            "patch_len": None,
            "detail": None,
        },
        "overlay_status": None,
        "warnings": [],
        "errors": [],
    }
    if not path.is_file():
        return info

    text = path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    info["line_count"] = len(lines)

    for idx, raw_line in enumerate(lines, start=1):
        line = raw_line.strip()
        if not line:
            continue

        level = "INFO"
        body = line
        m_lvl = re.match(r"^\[(TRACE|DEBUG|INFO|WARN|ERROR)\]\s*(.*)$", line)
        if m_lvl:
            level = m_lvl.group(1)
            body = m_lvl.group(2)

        if level == "ERROR":
            info["errors"].append(
                {
                    "line": idx,
                    "message": body,
                    "fix": suggest_fix_for_log_line("ERROR", body),
                }
            )
        elif level == "WARN":
            info["warnings"].append(
                {
                    "line": idx,
                    "message": body,
                    "fix": suggest_fix_for_log_line("WARN", body),
                }
            )

        m = RE_BOOTSTRAP.match(line)
        if m:
            info["bootstrap_root"] = m.group(1).strip()
            continue

        m = RE_MATCHED_IMAGE.search(body)
        if m:
            info["matched_image"] = {
                "build": m.group(1),
                "executable": m.group(2),
                "base": m.group(3),
                "image_size": int(m.group(4)) if m.group(4) else None,
                "coff_timestamp": m.group(5),
            }
            continue

        m = RE_NATIVE_VERIFY.search(body)
        if m:
            info["verified_natives"] = int(m.group(1))
            info["skipped_natives"] = int(m.group(2))
            continue

        m = RE_NATIVE_DISCOVERY.search(body)
        if m:
            info["pdata_natives"] = int(m.group(2))
            info["total_registered_natives"] = int(m.group(3))
            if info["verified_natives"] is None:
                info["verified_natives"] = int(m.group(1))
            continue

        m = RE_NATIVE_REGISTRY.search(body)
        if m and info["total_registered_natives"] is None:
            info["total_registered_natives"] = int(m.group(1))
            continue

        m = RE_LOADED_PLUGIN.search(body)
        if m:
            plugin_name = m.group(1)
            if plugin_name not in info["loaded_plugins"]:
                info["loaded_plugins"].append(plugin_name)
            continue

        m = RE_PLUGIN_SUMMARY.search(body)
        if m:
            info["plugin_load_counts"] = {
                "loaded": int(m.group(1)),
                "failed": int(m.group(2)),
            }
            continue

        m = RE_LUAU_WATCH_ACTIVE.search(body)
        if m:
            info["luau_watch"] = {"status": "active", "path": m.group(1), "detail": None}
            continue

        m = RE_LUAU_WATCH_SKIPPED.search(body)
        if m:
            info["luau_watch"] = {"status": "skipped", "path": None, "detail": m.group(1)}
            continue

        m = RE_HOOK_INSTALLED.search(body)
        if m:
            info["script_thread_hook"] = {
                "status": "installed",
                "address": m.group(1),
                "rva": m.group(2),
                "patch_len": int(m.group(3)),
                "detail": None,
            }
            continue

        m = RE_HOOK_SKIPPED.search(body)
        if m:
            info["script_thread_hook"] = {
                "status": "skipped",
                "address": None,
                "rva": None,
                "patch_len": None,
                "detail": m.group(1),
            }
            continue

        if RE_HOOK_UNINSTALLED.search(body):
            if info["script_thread_hook"]["status"] == "not_observed":
                info["script_thread_hook"]["status"] = "uninstalled"
            else:
                info["script_thread_hook"]["detail"] = "cleanly uninstalled on exit"
            continue

        m = RE_OVERLAY_STATUS.search(body)
        if m:
            info["overlay_status"] = m.group(1)

    return info


LOG_TAIL_BYTES = 64 * 1024
RE_LOG_RUNTIME_FAULT = re.compile(r"\[ERROR\]|\b(?:SEH|fault(?:ed|s)?|exception|unhandled)\b", re.IGNORECASE)


def scan_vise_log_runtime_faults(path: Path) -> Dict[str, Any]:
    """Tail-scan vise.log for runtime fault lines. Missing logs are non-fatal."""
    info: Dict[str, Any] = {
        "exists": path.is_file(),
        "path": str(path),
        "scanned_bytes": 0,
        "fault_count": 0,
        "last_snippet": None,
    }
    if not path.is_file():
        return info
    try:
        size = path.stat().st_size
        with path.open("rb") as fh:
            if size > LOG_TAIL_BYTES:
                fh.seek(size - LOG_TAIL_BYTES)
            raw = fh.read(LOG_TAIL_BYTES)
        if size > LOG_TAIL_BYTES:
            nl = raw.find(b"\n")
            if nl != -1:
                raw = raw[nl + 1 :]
        info["scanned_bytes"] = len(raw)
        text = raw.decode("utf-8", errors="replace")
    except OSError as exc:
        info["error"] = str(exc)
        return info

    last: Optional[str] = None
    count = 0
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line and RE_LOG_RUNTIME_FAULT.search(line):
            count += 1
            last = line
    info["fault_count"] = count
    if last is not None and len(last) > 180:
        last = last[:177] + "..."
    info["last_snippet"] = last
    return info


# ---------------------------------------------------------------------------
# Bundle Loading (Directory, ZIP, TAR.GZ) & Safe Installer
# ---------------------------------------------------------------------------


def _strip_single_top_dir(entries: Dict[str, bytes]) -> Dict[str, bytes]:
    """Strip a single wrapper folder like 'VISE-Runner-Bundle-0.1.0-windows-x64/' if present."""
    if not entries:
        return entries
    first_segments = {rel.split("/", 1)[0] for rel in entries}
    if len(first_segments) == 1 and all("/" in rel for rel in entries):
        top = next(iter(first_segments))
        if top.lower() not in ("plugins", "profiles", "scripts", "licenses"):
            prefix = top + "/"
            return {rel[len(prefix) :]: data for rel, data in entries.items()}
    return entries


def _read_bounded_stream(
    stream: Any,
    max_entry_bytes: int,
    remaining_total_bytes: int,
    entry_label: str,
) -> bytes:
    limit = min(max_entry_bytes, remaining_total_bytes)
    chunks: List[bytes] = []
    read_total = 0
    while True:
        chunk = stream.read(min(65536, limit - read_total + 1))
        if not chunk:
            break
        read_total += len(chunk)
        if read_total > max_entry_bytes:
            raise CliError(
                f"Bundle entry '{entry_label}' exceeds maximum allowed size ({max_entry_bytes} bytes)."
            )
        if read_total > remaining_total_bytes:
            raise CliError(
                f"Bundle total uncompressed size exceeds maximum allowed limit ({MAX_BUNDLE_TOTAL_BYTES} bytes)."
            )
        chunks.append(chunk)
    return b"".join(chunks)


def _record_bundle_entry(
    entries: Dict[str, bytes],
    seen_lower: Dict[str, str],
    rel: str,
    payload: bytes,
    source_label: str,
) -> None:
    if len(entries) >= MAX_BUNDLE_FILES:
        raise CliError(
            f"{source_label} exceeds maximum allowed file count ({MAX_BUNDLE_FILES})."
        )
    low = rel.lower()
    if low in seen_lower:
        raise CliError(
            f"Duplicate or case-colliding entry in {source_label}: "
            f"'{rel}' conflicts with '{seen_lower[low]}'."
        )
    seen_lower[low] = rel
    entries[rel] = payload


def load_bundle_from_zip(zip_path: Path) -> Dict[str, bytes]:
    entries: Dict[str, bytes] = {}
    seen_lower: Dict[str, str] = {}
    total_bytes = 0
    try:
        with zipfile.ZipFile(zip_path, "r") as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                # Reject symlinks and special Unix file types stored in ZIP external_attr
                unix_mode = (info.external_attr >> 16) & 0xFFFF
                if stat.S_ISLNK(unix_mode):
                    raise CliError(f"Unsafe symlink entry in ZIP archive: '{info.filename}'")
                if (
                    stat.S_ISFIFO(unix_mode)
                    or stat.S_ISCHR(unix_mode)
                    or stat.S_ISBLK(unix_mode)
                    or stat.S_ISSOCK(unix_mode)
                ):
                    raise CliError(f"Unsafe special file entry in ZIP archive: '{info.filename}'")
                rel = normalize_archive_relpath(info.filename)
                if rel is None:
                    raise CliError(
                        f"Unsafe entry in ZIP archive (path traversal, an absolute path, or a name "
                        f"Windows cannot store): '{info.filename}'"
                    )
                if info.file_size > MAX_BUNDLE_ENTRY_BYTES:
                    raise CliError(
                        f"Bundle entry '{info.filename}' exceeds maximum allowed size ({MAX_BUNDLE_ENTRY_BYTES} bytes)."
                    )
                with zf.open(info, "r") as fh:
                    payload = _read_bounded_stream(
                        fh,
                        MAX_BUNDLE_ENTRY_BYTES,
                        MAX_BUNDLE_TOTAL_BYTES - total_bytes,
                        info.filename,
                    )
                total_bytes += len(payload)
                _record_bundle_entry(entries, seen_lower, rel, payload, "ZIP archive")
    except CliError:
        raise
    except (zipfile.BadZipFile, zipfile.LargeZipFile, zlib.error, EOFError, OSError) as exc:
        raise CliError(f"Failed to read ZIP bundle '{zip_path}': {exc}") from exc
    return _strip_single_top_dir(entries)


def load_bundle_from_tar(tar_path: Path) -> Dict[str, bytes]:
    entries: Dict[str, bytes] = {}
    seen_lower: Dict[str, str] = {}
    total_bytes = 0
    try:
        with tarfile.open(tar_path, "r:*") as tf:
            for member in tf.getmembers():
                if member.isdir():
                    continue
                if member.issym() or member.islnk():
                    raise CliError(f"Unsafe link entry in tar archive: '{member.name}'")
                if member.isdev() or member.isfifo() or member.ischr() or member.isblk():
                    raise CliError(f"Unsafe special file entry in tar archive: '{member.name}'")
                if not member.isfile():
                    continue
                rel = normalize_archive_relpath(member.name)
                if rel is None:
                    raise CliError(
                        f"Unsafe entry in tar archive (path traversal, an absolute path, or a name "
                        f"Windows cannot store): '{member.name}'"
                    )
                if member.size > MAX_BUNDLE_ENTRY_BYTES:
                    raise CliError(
                        f"Bundle entry '{member.name}' exceeds maximum allowed size ({MAX_BUNDLE_ENTRY_BYTES} bytes)."
                    )
                fh = tf.extractfile(member)
                if fh is None:
                    continue
                with fh:
                    payload = _read_bounded_stream(
                        fh,
                        MAX_BUNDLE_ENTRY_BYTES,
                        MAX_BUNDLE_TOTAL_BYTES - total_bytes,
                        member.name,
                    )
                total_bytes += len(payload)
                _record_bundle_entry(entries, seen_lower, rel, payload, "tar archive")
    except CliError:
        raise
    except (tarfile.TarError, EOFError, OSError) as exc:
        raise CliError(f"Failed to read tar bundle '{tar_path}': {exc}") from exc
    return _strip_single_top_dir(entries)


def load_bundle_from_dir(dir_path: Path) -> Dict[str, bytes]:
    entries: Dict[str, bytes] = {}
    seen_lower: Dict[str, str] = {}
    total_bytes = 0
    root = dir_path.resolve()
    try:
        for item in sorted(root.rglob("*")):
            if item.is_symlink():
                raise CliError(f"Refusing to read symlink from bundle directory: '{item}'")
            if not item.is_file():
                continue
            rel = item.relative_to(root).as_posix()
            norm = normalize_archive_relpath(rel)
            if norm is None:
                raise CliError(f"Unsafe path in bundle directory: '{rel}'")
            size = item.stat().st_size
            if size > MAX_BUNDLE_ENTRY_BYTES:
                raise CliError(
                    f"Bundle entry '{rel}' exceeds maximum allowed size ({MAX_BUNDLE_ENTRY_BYTES} bytes)."
                )
            if total_bytes + size > MAX_BUNDLE_TOTAL_BYTES:
                raise CliError(
                    f"Bundle total uncompressed size exceeds maximum allowed limit ({MAX_BUNDLE_TOTAL_BYTES} bytes)."
                )
            payload = item.read_bytes()
            total_bytes += len(payload)
            _record_bundle_entry(entries, seen_lower, norm, payload, "bundle directory")
    except CliError:
        raise
    except OSError as exc:
        raise CliError(f"Failed to read bundle directory '{dir_path}': {exc}") from exc
    return _strip_single_top_dir(entries)


def discover_default_bundle(platform: str) -> Dict[str, bytes]:
    """Auto-discover a built bundle or repo build tree when --bundle is omitted."""
    repo_root = Path(__file__).resolve().parent.parent
    entries: Dict[str, bytes] = {}

    # An extracted release carries its own CLI. Never infer a bundle from an
    # installed runner's tools directory, which may contain unrelated mods.
    if Path(__file__).parent.name == "tools":
        if (repo_root / "vise-bundle.json").is_file() and (repo_root / "SHA256SUMS.txt").is_file():
            return load_bundle_from_dir(repo_root)
        raise CliError("Pass --bundle or run the CLI from a freshly extracted runner bundle.")

    # 1. Prefer packaged runner bundle archive if present under build*/dist/
    dist_patterns = (
        ["VISE-Runner-Bundle-*-windows-x64.zip"]
        if platform == "windows"
        else ["VISE-Linux-Runner-Bundle-*-linux-x64.tar.gz"]
    )
    for build_candidate in ("build", "build/luau-x64", "build-linux", "build-release"):
        dist_dir = repo_root / build_candidate / "dist"
        if not dist_dir.is_dir():
            continue
        for pat in dist_patterns:
            matches = sorted(dist_dir.glob(pat))
            if matches:
                archive = matches[-1]
                if archive.suffix == ".zip":
                    return load_bundle_from_zip(archive)
                return load_bundle_from_tar(archive)

    # 2. Otherwise assemble from build tree + repo profiles/
    if platform == "windows":
        search_roots = [
            repo_root / "build",
            repo_root / "build" / "luau-x64",
            repo_root / "build-release",
        ]
        for bdir in search_roots:
            for cfg in ("Release", "Debug"):
                core_dll = bdir / "core" / cfg / "vise_core.dll"
                if not core_dll.is_file():
                    continue
                entries["vise_core.dll"] = core_dll.read_bytes()
                proxy_dll = bdir / "adapters" / "xinput1_4" / cfg / "xinput1_4.dll"
                if proxy_dll.is_file():
                    entries["xinput1_4.dll"] = proxy_dll.read_bytes()
                for vh_cand in (
                    bdir / "compat" / cfg / "ViceHook.dll",
                    bdir / "compat" / "ViceHook.dll",
                    bdir / "compat" / "vicehook" / cfg / "ViceHook.dll",
                ):
                    if vh_cand.is_file():
                        entries["ViceHook.dll"] = vh_cand.read_bytes()
                        break
                for plugin_rel, sub in (
                    ("plugins/vise-menu.asi", Path("plugins/vise-menu") / cfg / "vise-menu.asi"),
                    ("plugins/vise-vfs.asi", Path("plugins/vise-vfs") / cfg / "vise-vfs.asi"),
                    ("plugins/vise-mnk.asi", Path("plugins/vise-mnk") / cfg / "vise-mnk.asi"),
                    ("plugins/vise-luau.asi", Path("plugins/luau") / cfg / "vise-luau.asi"),
                    ("plugins/hello.asi", Path("plugins/hello-asi") / cfg / "hello.asi"),
                ):
                    p = bdir / sub
                    if p.is_file():
                        entries[plugin_rel] = p.read_bytes()
                break
            if "vise_core.dll" in entries:
                break
    else:
        for bdir in (repo_root / "build-linux", repo_root / "build"):
            core_so = bdir / "adapters" / "linux_preload" / "libvise_core.so"
            if not core_so.is_file():
                continue
            entries["libvise_core.so"] = core_so.read_bytes()
            luau_so = bdir / "plugins" / "luau" / "libvise-luau.so"
            if luau_so.is_file():
                entries["plugins/libvise-luau.so"] = luau_so.read_bytes()
            for cand in (
                bdir / "plugins" / "hello-asi" / "hello.so",
                bdir / "plugins" / "hello-asi" / "libhello.so",
            ):
                if cand.is_file():
                    entries["plugins/hello.so"] = cand.read_bytes()
                    break
            break

    if ("vise_core.dll" if platform == "windows" else "libvise_core.so") not in entries:
        names = ("build", "build/luau-x64", "build-release") if platform == "windows" else ("build-linux", "build")
        raise CliError(
            f"No --bundle provided and no {platform} VISE build or runner bundle archive was found under: "
            + ", ".join(str(repo_root / n) for n in names)
            + ". Build VISE first or pass --bundle <dir_or_zip_or_tar.gz>."
        )

    # Always pull profiles from repo if present
    profiles_dir = repo_root / "profiles"
    if profiles_dir.is_dir():
        for prof_name in ("1.0.2.1.json", "natives.1.0.2.1.json"):
            p = profiles_dir / prof_name
            if p.is_file():
                entries[f"profiles/{prof_name}"] = p.read_bytes()

    return entries


def load_bundle_entries(bundle_arg: Optional[str], platform_hint: str) -> Dict[str, bytes]:
    if not bundle_arg:
        return discover_default_bundle(platform_hint)

    bundle_path = Path(bundle_arg)
    if not bundle_path.exists():
        raise CliError(f"Bundle path does not exist: '{bundle_path}'")
    if bundle_path.is_dir():
        return load_bundle_from_dir(bundle_path)
    low_name = bundle_path.name.lower()
    if low_name.endswith(".zip"):
        return load_bundle_from_zip(bundle_path)
    if low_name.endswith((".tar.gz", ".tgz", ".tar", ".tar.xz", ".tar.bz2")):
        return load_bundle_from_tar(bundle_path)
    raise CliError(
        f"Unsupported bundle format '{bundle_path}'. Expected a directory, .zip, or .tar.gz archive."
    )


def _is_installable_vise_file(rel: str, platform: str) -> bool:
    """Strict allowlist of VISE runtime files so install NEVER touches user save files or runner binaries."""
    low = rel.lower()
    if low in ("vise.ini", "vise-bundle.json"):
        return True
    if platform == "windows":
        if low in ("vise_core.dll", "xinput1_4.dll", "vicehook.dll", "vicehook.ini", "plugins/locales/readme.txt"):
            return True
        if low.startswith("plugins/") and rel.count("/") == 1 and low.endswith(".asi"):
            return True
    else:
        if rel == "libvise_core.so":
            return True
        if rel.startswith("plugins/") and rel.count("/") == 1 and rel.endswith(".so"):
            return True

    if low.startswith("profiles/") and rel.count("/") == 1 and low.endswith(".json"):
        return True
    if low in (
        "scripts/examples/game_ui_quadrants.png",
        "scripts/examples/game_ui_demo/icon.png",
        "scripts/examples/game_ui_demo/wallpaper.png",
        "scripts/examples/game_ui_demo/wallpaper_blurred.png",
        "scripts/examples/game_ui_demo/click.wav",
    ):
        return True
    if low.endswith(".png") and low.rpartition("/")[0] in ("scripts/lib", "scripts/examples/ui_kit_examples"):
        return True
    if low.startswith("scripts/") and low.endswith(".luau") and "/.disabled/" not in low:
        return True
    return False


def _vise_ini_backup(target_dir: Path, data: Optional[bytes] = None) -> Path:
    """First free vise.ini.bak-<YYYYmmdd-HHMMSS>[-N]; with data, also creates it holding data.

    Creation is exclusive ("xb"), so a backup another install made first is never replaced:
    a name that turns out to be taken moves on to the next -N.
    """
    base = target_dir / f"vise.ini.bak-{time.strftime('%Y%m%d-%H%M%S')}"
    candidate = base
    counter = 2
    while True:
        if not (candidate.exists() or candidate.is_symlink()):
            if data is None:
                return candidate
            try:
                with open(candidate, "xb") as fh:
                    fh.write(data)
                return candidate
            except FileExistsError:
                pass
        candidate = base.with_name(f"{base.name}-{counter}")
        counter += 1


def _verify_bundle_checksums(entries: Dict[str, bytes], platform: str) -> Optional[int]:
    """Verify raw payloads before config normalization or destination remapping."""
    name = next((key for key in entries if key.lower() == "sha256sums.txt"), None)
    if name is None:
        return None
    checked = set()
    try:
        lines = entries[name].decode("utf-8-sig").splitlines()
    except UnicodeDecodeError as exc:
        raise CliError(f"{name} must be UTF-8.") from exc
    for number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        match = re.fullmatch(r"([0-9a-fA-F]{64}) [ *](.+)", line)
        rel = normalize_archive_relpath(match[2]) if match else None
        if not match or not rel or rel == name:
            raise CliError(f"Invalid {name} entry on line {number}.")
        if rel in checked:
            raise CliError(f"Duplicate {name} entry for '{rel}'.")
        if rel not in entries:
            raise CliError(f"{name} references missing bundle file '{rel}'.")
        if sha256_bytes(entries[rel]) != match[1].lower():
            raise CliError(f"SHA-256 mismatch for '{rel}' in {name}.")
        checked.add(rel)
    for rel in entries:
        if _is_installable_vise_file(rel, platform) and rel not in checked:
            raise CliError(f"{name} has no checksum for '{rel}'.")
    return len(checked)


def _atomic_write(dest: Path, data: bytes, *, executable: bool = False) -> None:
    """Replace only after the new contents and permissions are ready."""
    fh = tempfile.NamedTemporaryFile(dir=dest.parent, prefix=".vise-new-", delete=False)
    tmp = Path(fh.name)
    try:
        with fh:
            fh.write(data)
        if os.name != "nt":
            if executable:
                tmp.chmod(0o755)
            elif dest.is_file():
                shutil.copymode(dest, tmp)
        os.replace(tmp, dest)
    finally:
        tmp.unlink(missing_ok=True)


def _apply_install(target: Path, writes: List[Tuple[Path, Optional[bytes], bool]]) -> None:
    """Snapshot changed files beside their destinations. Commit the manifest last."""
    snapshots: Dict[Path, Optional[Path]] = {}
    committed: List[Path] = []
    interrupted = False

    # Ctrl+C can arrive after os.replace succeeds but before the journal records it.
    # Defer cancellation to file boundaries and let rollback finish uninterrupted.
    def request_cancel(_signum: int, _frame: Any) -> None:
        nonlocal interrupted
        interrupted = True

    handle_interrupt = (threading.current_thread() is threading.main_thread()
                        and signal.getsignal(signal.SIGINT) is signal.default_int_handler)
    if handle_interrupt:
        signal.signal(signal.SIGINT, request_cancel)
    try:
        for dest, _, _ in writes:
            if interrupted:
                raise CliError("cancelled by user")
            ensure_safe_write_target(target, dest)
            dest.parent.mkdir(parents=True, exist_ok=True)
            snapshots[dest] = None
            if dest.exists():
                with tempfile.NamedTemporaryFile(dir=dest.parent, prefix=".vise-old-", delete=False) as fh:
                    backup = Path(fh.name)
                snapshots[dest] = backup
                shutil.copy2(dest, backup)
        for dest, payload, executable in writes:
            if interrupted:
                raise CliError("cancelled by user")
            ensure_safe_write_target(target, dest)
            if payload is None:
                dest.unlink()
            else:
                _atomic_write(dest, payload, executable=executable)
            committed.append(dest)
        if interrupted:
            raise CliError("cancelled by user")
    except (OSError, CliError, KeyboardInterrupt) as exc:
        failures = []
        for dest in reversed(committed):
            backup = snapshots[dest]
            try:
                ensure_safe_write_target(target, dest)
                if backup is None:
                    dest.unlink(missing_ok=True)
                else:
                    os.replace(backup, dest)
            except (OSError, CliError) as error:
                snapshots.pop(dest)  # Keep the recovery copy for manual restoration.
                recovery = f"original saved at {backup}" if backup else "new file remains"
                failures.append(f"{dest} ({recovery}): {error}")
        status = "Rollback incomplete: " + "; ".join(failures) if failures else "No runtime changes retained."
        reason = "cancelled by user" if isinstance(exc, KeyboardInterrupt) else str(exc)
        raise CliError(f"Install failed: {reason}. {status}") from exc
    finally:
        if handle_interrupt:
            signal.signal(signal.SIGINT, signal.default_int_handler)
        for backup in snapshots.values():
            if backup is not None:
                try:
                    backup.unlink(missing_ok=True)
                except OSError as cleanup_error:
                    print(f"Warning: could not remove snapshot {backup}: {cleanup_error}", file=sys.stderr)


def _latest_install_record(target: Path, platform: str) -> Path:
    """The CLI and the one-click installer each commit their own manifest last."""
    cli = target / MANIFEST_FILE_NAME
    if platform == "windows":
        other = target / WINDOWS_INSTALL_RECORD
        if other.is_file() and (not cli.is_file() or other.stat().st_mtime_ns > cli.stat().st_mtime_ns):
            return other
    return cli


def _manifest_hashes(path: Path, platform: str) -> Tuple[Dict[str, str], List[str]]:
    """Keep unambiguous records for upgrades, but never certify a partial manifest."""
    data = json.loads(path.read_text(encoding="utf-8"))
    one_click = path.name == WINDOWS_INSTALL_RECORD and platform == "windows"
    schema = "vise.installer_manifest.v1" if one_click else MANIFEST_SCHEMA
    if not isinstance(data, dict) or data.get("schema") != schema:
        raise ValueError("unrecognized install manifest schema")
    if one_click:
        recorded = data.get("file_hashes")
        if not isinstance(recorded, dict):
            raise ValueError("missing one-click file hashes")
        data = {"platform": "windows", "files": [
            {"path": name, "sha256": digest} for name, digest in recorded.items()
        ]}
    if data.get("platform") != platform:
        raise ValueError(f"install manifest does not describe a {platform} runner")
    if not isinstance(data.get("files"), list) or not data["files"]:
        raise ValueError("empty or missing 'files' list")

    hashes: Dict[str, str] = {}
    seen: Dict[str, str] = {}
    errors: List[str] = []
    for index, row in enumerate(data["files"], 1):
        rel = row.get("path") if isinstance(row, dict) else None
        extra = one_click and isinstance(rel, str) and re.fullmatch(
            r"(?:tools/[^/]+\.(?:py|ps1|sh|json)|mods/(?:stream/)?README\.txt|plugins/\.disabled/[^/]+\.asi)",
            rel, re.IGNORECASE,
        )
        if (not isinstance(rel, str) or normalize_archive_relpath(rel) != rel
                or not (extra or _is_installable_vise_file(rel, platform))):
            errors.append(f"invalid file path at entry {index}")
            continue
        key = rel.lower() if platform == "windows" else rel
        if key in seen:
            errors.append(f"duplicate file '{rel}'")
            hashes.pop(seen[key], None)
            continue
        seen[key] = rel
        digest = row.get("sha256")
        if not isinstance(digest, str) or not re.fullmatch(r"[a-fA-F0-9]{64}", digest):
            errors.append(f"invalid SHA-256 for '{rel}'")
            continue
        hashes[rel] = digest.lower()
    core = "vise_core.dll" if platform == "windows" else "libvise_core.so"
    if core not in hashes:
        errors.append(f"missing valid core entry '{core}'")
    return hashes, errors


def _install_rel(target_dir: Path, rel: str) -> str:
    """Map logical manifest names to the current proxy, plugin or script location."""
    if rel == "xinput1_4.dll" and not (target_dir / rel).exists():
        if (target_dir / "xinput1_4.dll.off").is_file():
            return "xinput1_4.dll.off"
    folder, _, name = rel.partition("/")
    if folder.lower() in ("plugins", "scripts") and name and "/" not in name:
        disabled = f"{folder}/.disabled/{name}"
        if (target_dir / disabled).is_file() and not (target_dir / rel).exists():
            return disabled
    return rel


def _pre_vise_backup_path(target_dir: Path, source: Path, digest: str) -> Path:
    """<source>.pre-vise.bak[-N]: the first name that is free or already holds data."""
    base = source.with_name(f"{source.name}.pre-vise.bak")
    candidate = base
    counter = 2
    while True:
        ensure_safe_write_target(target_dir, candidate)
        if not candidate.exists() or (candidate.is_file() and sha256_file(candidate) == digest):
            return candidate
        candidate = base.with_name(f"{base.name}-{counter}")
        counter += 1


def _newest_pre_vise_backup(dest: Path) -> Optional[Path]:
    pattern = re.compile(re.escape(f"{dest.name}.pre-vise.bak") + r"(?:-(\d+))?")
    found: List[Tuple[int, Path]] = []
    if dest.parent.is_dir():
        for path in dest.parent.iterdir():
            match = pattern.fullmatch(path.name)
            if match and path.is_file() and not path.is_symlink():
                found.append((int(match.group(1) or 1), path))
    return max(found)[1] if found else None


def _recorded_install_hashes(target_dir: Path) -> Dict[str, str]:
    """Both installers' records, the newer one winning where they overlap, as Install-VISE.cmd reads them."""
    records: List[Tuple[int, Dict[str, str]]] = []
    for name, platforms in ((MANIFEST_FILE_NAME, ("windows", "linux")), (WINDOWS_INSTALL_RECORD, ("windows",))):
        path = ensure_safe_write_target(target_dir, target_dir / name)
        for platform in platforms:
            try:
                records.append((path.stat().st_mtime_ns, _manifest_hashes(path, platform)[0]))
                break
            except (OSError, ValueError, RecursionError):
                continue
    hashes: Dict[str, str] = {}
    for _, recorded in sorted(records, key=lambda r: r[0]):
        hashes.update(recorded)
    return hashes


def cmd_uninstall(args: argparse.Namespace) -> int:
    target_dir = Path(args.target).resolve()
    recorded = _recorded_install_hashes(target_dir)
    if not recorded and target_dir.is_dir():
        resolved, _, redirected, _ = resolve_runner_dir(str(target_dir))
        if redirected:
            target_dir = resolved
            recorded = _recorded_install_hashes(target_dir)
    if not recorded:
        raise CliError(f"'{target_dir}' has no install record, so nothing was removed.")

    actions: List[Dict[str, str]] = []
    removals: List[Tuple[Path, str]] = []  # (file, name it was installed as)
    restores: List[Tuple[Path, Path]] = []
    for rel, installed_sha in sorted(recorded.items()):
        # The record is a file on disk: only act on names VISE itself installs.
        if not any(_is_installable_vise_file(rel, p) for p in ("windows", "linux")):
            actions.append({"action": "keep", "path": rel, "detail": "not a file VISE installs"})
            continue
        dest = ensure_safe_write_target(target_dir, target_dir / _install_rel(target_dir, rel))
        if not dest.is_file():
            if rel.lower() == "vicehook.dll" and not dest.exists():
                if backup := _newest_pre_vise_backup(dest):
                    restores.append((backup, dest))
                    actions.append({"action": "restore", "path": rel, "detail": f"from {backup.name}"})
            continue
        if sha256_file(dest) != installed_sha:
            actions.append({"action": "keep", "path": rel, "detail": "changed since install"})
            continue
        removals.append((dest, rel))
        actions.append({"action": "remove", "path": rel})
        backup = _newest_pre_vise_backup(dest)
        if backup is not None:
            actions.append({"action": "restore", "path": rel, "detail": f"from {backup.name}"})

    if any(rel.lower() == "vicehook.dll" for rel in recorded):
        plugin_bridge = ensure_safe_write_target(target_dir, target_dir / "plugins" / "ViceHook.dll")
        if not plugin_bridge.exists() and (backup := _newest_pre_vise_backup(plugin_bridge)):
            restores.append((backup, plugin_bridge))
            actions.append({"action": "restore", "path": "plugins/ViceHook.dll", "detail": f"from {backup.name}"})

    if not args.dry_run:
        if os.name == "nt":  # a running game keeps its DLLs open; find out before changing anything
            for dest, _ in removals:
                try:
                    with open(dest, "r+b"):
                        pass
                except OSError as exc:
                    raise CliError(
                        f"Cannot remove '{dest}': {exc.strerror}. Close the game and retry; nothing was changed."
                    ) from exc
        for dest, rel in removals:
            backup = _newest_pre_vise_backup(dest)
            if backup is not None and dest == target_dir / rel:
                os.replace(backup, dest)
            else:
                dest.unlink()
                if backup is not None:
                    os.replace(backup, ensure_safe_write_target(target_dir, target_dir / rel))
        for backup, dest in restores:
            # Restore atomically while preserving any newly installed standalone DLL.
            if os.name == "nt":
                backup.rename(dest)
            else:
                os.link(backup, dest)
                backup.unlink()
        for name in (MANIFEST_FILE_NAME, WINDOWS_INSTALL_RECORD):
            (target_dir / name).unlink(missing_ok=True)
        # Drop folders the removal emptied, never the target itself.
        emptied = {parent for dest, _ in removals for parent in dest.parents if target_dir in parent.parents}
        for folder in sorted(emptied, key=lambda p: len(p.parts), reverse=True):
            try:
                folder.rmdir()
            except OSError:
                pass  # still holds the user's files

    if args.json:
        print(json.dumps({"target": str(target_dir), "dry_run": args.dry_run, "actions": actions}, indent=2))
    else:
        for action in actions:
            detail = f" ({action['detail']})" if "detail" in action else ""
            print(f"{action['action']:8} {action['path']}{detail}")
        print("Dry run: nothing was changed." if args.dry_run else "Uninstall complete.")
    return 0


def _find_external_mods_vicehook(target_dir: Path) -> Optional[Path]:
    """Find a usable third-party ViceHook DLL without executing it."""
    mods_dir = target_dir / "mods"
    if not mods_dir.is_dir():
        return None
    try:
        for entry in mods_dir.iterdir():
            if entry.name.lower() != "vicehook.dll" or not entry.is_file():
                continue
            info = inspect_binary_file(entry)
            if info.valid and info.format == "PE64" and info.exports_vicehook_bridge and not info.exports_vise_vicehook_bind:
                return entry
    except OSError:
        pass
    return None


def _vicehook_importers(
    plugins_dir: Path, incoming: Optional[Dict[str, bytes]] = None
) -> List[str]:
    """List enabled ASIs with a direct or locally resolvable ViceHook import."""
    incoming_names = {name.lower(): name for name in (incoming or {})}
    incoming = {name.lower(): payload for name, payload in (incoming or {}).items()}
    local_files: Dict[Path, Dict[str, Path]] = {}
    for directory in (plugins_dir, plugins_dir.parent):
        local_files[directory] = {
            entry.name.lower(): entry for entry in directory.iterdir() if entry.is_file()
        } if directory.is_dir() else {}

    cache: Dict[Path, BinaryInfo] = {}

    def plugin_needs_bridge(name: str) -> bool:
        info = (
            inspect_pe64_bytes(incoming[name]) if name in incoming
            else inspect_binary_file(local_files[plugins_dir][name])
        )
        visited: set[Path] = set()
        pending = [info]
        while pending:
            info = pending.pop()
            if not info.valid or info.format != "PE64":
                continue
            for dll in info.imports:
                dll = dll.lower()
                if dll == "vicehook.dll":
                    return True
                if not dll.endswith(".dll"):
                    continue
                dependency = local_files[plugins_dir].get(dll) or local_files[plugins_dir.parent].get(dll)
                if dependency is None or dependency in visited:
                    continue
                visited.add(dependency)
                if dependency not in cache:
                    cache[dependency] = inspect_binary_file(dependency)
                pending.append(cache[dependency])
        return False

    plugins = {
        name: path.name for name, path in local_files[plugins_dir].items()
        if name.endswith(".asi") and not path.is_symlink()
    }
    plugins.update(incoming_names)
    return [plugins[name] for name in sorted(plugins) if plugin_needs_bridge(name)]


def _ensure_vicehook_ini_reload_key(raw: bytes) -> Optional[bytes]:
    """Return updated ViceHook.ini bytes with reload_key=145 under [keys], or None if already set."""
    text = raw.decode("utf-8", errors="replace")
    lines = text.splitlines()
    in_keys = False
    keys_header_idx = -1
    for idx, line in enumerate(lines):
        sec_match = re.match(r"^\s*\[([^\]]+)\]\s*(?:[#;].*)?$", line)
        if sec_match:
            if sec_match.group(1).strip().lower() == "keys":
                in_keys = True
                if keys_header_idx < 0:
                    keys_header_idx = idx
            else:
                in_keys = False
            continue
        if in_keys and re.match(r"^\s*reload_key\s*=", line, flags=re.IGNORECASE):
            return None
    if keys_header_idx >= 0:
        out_lines = list(lines[: keys_header_idx + 1]) + ["reload_key=145"] + list(lines[keys_header_idx + 1 :])
    else:
        out_lines = list(lines)
        if out_lines and out_lines[-1].strip():
            out_lines.append("")
        out_lines.extend(["[keys]", "reload_key=145"])
    return ("\r\n".join(out_lines) + "\r\n").encode("utf-8")


def _vicehook_conflict_message(importers: List[str]) -> str:
    return (
        f"Enabled plugins depend on ViceHook.dll ({', '.join(importers)}). "
        "Windows load order determines whether VISE's bridge or external mods/ViceHook.dll "
        "satisfies ViceHook imports."
    )


def cmd_install(args: argparse.Namespace) -> int:
    target_dir = Path(args.target).resolve() if args.target else _detect_install_runner(args.platform, args.bundle)
    if target_dir.exists() and not target_dir.is_dir():
        raise CliError(f"Target path exists and is not a directory: '{target_dir}'")

    runner_exes: List[str] = []
    if target_dir.is_dir():
        target_dir, _, _, runner_exes = resolve_runner_dir(str(target_dir))
        if not runner_exes and _is_game_data_folder(target_dir):
            raise CliError(
                f"Raw GTA VI game data folder selected: '{target_dir}'. "
                "Select the runner folder containing the executable that starts your runner."
            )
        if not runner_exes and any((target_dir / name).is_file() for name in VODKA_NON_RUNNER_EXES):
            raise CliError(
                f"Select the folder containing vodka.exe. No VODKA runner was found in '{target_dir}'."
            )
        if not runner_exes:
            exes = [entry for entry in _runner_dir_entries(target_dir) if entry.suffix.lower() == ".exe" and entry.is_file()]
            if exes and all(_is_non_runner_exe(entry.name) for entry in exes):
                raise CliError(f"No runner executable was found in '{target_dir}'. Select the runner folder.")

    raw_entries = load_bundle_entries(args.bundle, detect_platform(args.platform, target_dir))
    platform = detect_platform(args.platform, target_dir, raw_entries.keys())

    verified = _verify_bundle_checksums(raw_entries, platform)

    # Filter bundle strictly through VISE allowlist (never touch saves or unrelated files)
    selected: Dict[str, bytes] = {}
    skipped_unrecognized: List[str] = []
    canonical_root_names = (
        {
            "vise.ini": "vise.ini",
            "vise-bundle.json": "vise-bundle.json",
            "vise_core.dll": "vise_core.dll",
            "xinput1_4.dll": "xinput1_4.dll",
            "vicehook.dll": "ViceHook.dll",
        }
        if platform == "windows"
        else {
            "vise.ini": "vise.ini",
            "vise-bundle.json": "vise-bundle.json",
        }
    )
    for rel, payload in sorted(raw_entries.items()):
        # ViceHook.ini is managed below. Copying a bundled INI afterwards can
        # overwrite custom bindings and put the reload key back on Insert.
        if platform == "windows" and rel.lower() == "vicehook.ini":
            continue
        if args.no_trainer and rel.lower() == TRAINER_PLUGIN:
            continue
        if _is_installable_vise_file(rel, platform):
            dest_rel = canonical_root_names.get(rel.lower(), rel)
            selected[dest_rel] = payload
        else:
            skipped_unrecognized.append(rel)

    core_name = "vise_core.dll" if platform == "windows" else "libvise_core.so"
    if core_name not in selected:
        raise CliError(
            f"Bundle does not contain required {platform} core runtime '{core_name}'. "
            f"Check --platform ({platform}) or --bundle."
        )

    # Validate binary headers on core, compatibility bridges, and plugins before writing anything
    for rel, payload in selected.items():
        low = rel.lower()
        if platform == "windows" and (low in ("vise_core.dll", "xinput1_4.dll", "vicehook.dll") or low.endswith(".asi")):
            binfo = inspect_pe64_bytes(payload)
            if not binfo.valid:
                raise CliError(f"Bundle binary '{rel}' failed PE64 validation: {binfo.error}")
        elif platform == "linux" and (rel == "libvise_core.so" or rel.endswith(".so")):
            binfo = inspect_elf64_bytes(payload)
            if not binfo.valid:
                raise CliError(f"Bundle binary '{rel}' failed ELF64 validation: {binfo.error}")

    # Apply defaults to the bundle config used for fresh or forced installs.
    ini_dest = ensure_safe_write_target(target_dir, target_dir / "vise.ini")
    bundle_ini_bytes: Optional[bytes] = None
    for ini_key in [k for k in list(selected) if k.lower() == "vise.ini"]:
        raw_ini = selected.pop(ini_key)
        if ini_key == "vise.ini" or bundle_ini_bytes is None:
            bundle_ini_bytes = raw_ini
    safe_ini_bytes = apply_install_ini_defaults(bundle_ini_bytes)

    actions: List[Dict[str, str]] = []
    ini_backup: Optional[Path] = None
    ini_backup_bytes: Optional[bytes] = None
    ini_backup_action: Dict[str, str] = {}
    if not target_dir.exists():
        actions.append({"action": "mkdir", "path": "."})

    # Respect existing vise.ini unless --force-config
    if ini_dest.is_file() and not args.force_config:
        actions.append(
            {
                "action": "keep",
                "path": "vise.ini",
                "detail": "existing vise.ini preserved (use --force-config to overwrite)",
            }
        )
    else:
        act = "update" if ini_dest.is_file() else "create"
        # ini_dest already passed ensure_safe_write_target: it is inside target_dir and not a symlink.
        current_ini = ini_dest.read_bytes() if ini_dest.is_file() else None
        if current_ini == safe_ini_bytes:
            act = "unchanged"
        elif current_ini is not None:
            ini_backup_bytes = current_ini
            ini_backup = _vise_ini_backup(target_dir)  # planned name; the real one is set on write
            ini_backup_action = {
                "action": "backup",
                "path": "vise.ini",
                "detail": f"existing vise.ini -> {ini_backup.name}",
            }
            actions.append(ini_backup_action)
        actions.append(
            {
                "action": act,
                "path": "vise.ini",
                "detail": "enable_overlay=true and max_scripts=32",
            }
        )
        if act != "unchanged":
            selected["vise.ini"] = safe_ini_bytes

    unchanged = set()
    manifest_path = ensure_safe_write_target(target_dir, target_dir / MANIFEST_FILE_NAME)
    previous_record = ensure_safe_write_target(target_dir, _latest_install_record(target_dir, platform))
    try:
        installed, _ = _manifest_hashes(previous_record, platform)
        if platform == "windows":
            installed = {name.lower(): digest for name, digest in installed.items()}
    except (OSError, ValueError, RecursionError):
        installed = {}

    plugin_bridge = target_dir / "plugins" / "ViceHook.dll"
    root_bridge = target_dir / "ViceHook.dll"
    local_bridge_present = root_bridge.is_file() or plugin_bridge.is_file()
    if platform == "windows" and "ViceHook.dll" in selected and _find_external_mods_vicehook(target_dir):
        effective_config = (
            load_vise_ini(ini_dest)
            if ini_dest.is_file() and not args.force_config
            else parse_vise_ini_text(safe_ini_bytes.decode("utf-8"))
        )
        plugins_dir = target_dir / effective_config.config["plugins_dir"]
        incoming = {}
        for rel, payload in selected.items():
            if not rel.lower().endswith(".asi"):
                continue
            dest = target_dir / _install_rel(target_dir, rel)
            if dest.parent.as_posix().lower() == plugins_dir.as_posix().lower():
                incoming[dest.name] = payload
        importers = _vicehook_importers(plugins_dir, incoming)
        if importers:
            actions.append({
                "action": "warn",
                "path": "ViceHook.dll",
                "detail": _vicehook_conflict_message(importers),
            })
        elif not local_bridge_present:
            selected.pop("ViceHook.dll")
            actions.append({
                "action": "skip",
                "path": "ViceHook.dll",
                "detail": "external mods/ViceHook.dll detected; omitted root bridge for clean coexistence",
            })

    extra_manifest_hashes: Dict[str, str] = {}
    extra_writes: List[Tuple[Path, bytes, bool]] = []
    if platform == "windows" and "ViceHook.dll" in selected:
        vh_ini_dest = ensure_safe_write_target(target_dir, target_dir / "ViceHook.ini")
        if not vh_ini_dest.is_file():
            selected["ViceHook.ini"] = DEFAULT_VICEHOOK_INI
        else:
            updated_vh_ini = _ensure_vicehook_ini_reload_key(vh_ini_dest.read_bytes())
            if updated_vh_ini is not None:
                extra_writes.append((vh_ini_dest, updated_vh_ini, False))
                actions.append(
                    {
                        "action": "update",
                        "path": "ViceHook.ini",
                        "detail": "added reload_key=145 (Scroll Lock)",
                    }
                )
            else:
                actions.append(
                    {
                        "action": "keep",
                        "path": "ViceHook.ini",
                        "detail": "existing ViceHook.ini preserved",
                    }
                )
            if "vicehook.ini" in installed:
                extra_manifest_hashes["ViceHook.ini"] = installed["vicehook.ini"]

    destinations: Dict[str, str] = {}
    kept: Dict[str, str] = {}  # user-edited scripts: rel -> sha256 originally installed
    backups: List[Tuple[Path, Path, str]] = []

    retired_bridge: Optional[Path] = None
    if platform == "windows" and "ViceHook.dll" in selected and plugin_bridge.is_file():
        ensure_safe_write_target(target_dir, plugin_bridge)
        current = sha256_file(plugin_bridge)
        if current != sha256_bytes(selected["ViceHook.dll"]):
            retired_bridge = plugin_bridge
            backup = _pre_vise_backup_path(target_dir, retired_bridge, current)
            backups.append((retired_bridge, backup, current))
            actions.append({
                "action": "backup", "path": "plugins/ViceHook.dll",
                "detail": f"conflicting DLL saved as {backup.name}; uninstall restores it",
            })
            actions.append({
                "action": "remove", "path": "plugins/ViceHook.dll",
                "detail": "using the bundled ViceHook 0.9.1 / Kerosene-compatible bridge at the runner root",
            })

    for rel, payload in sorted(selected.items()):
        if rel == "vise.ini":
            continue
        dest_rel = destinations[rel] = _install_rel(target_dir, rel)
        dest = ensure_safe_write_target(target_dir, target_dir / dest_rel)
        note = ", stays disabled" if dest_rel != rel else ""
        if not dest.is_file():
            actions.append({"action": "create", "path": rel, "detail": f"{len(payload)} bytes"})
            continue
        current = sha256_file(dest)
        if current == sha256_bytes(payload):
            unchanged.add(rel)
            actions.append({"action": "unchanged", "path": rel, "detail": f"already up to date{note}"})
            continue
        is_script = rel.lower().startswith("scripts/")
        previous = installed.get(rel.lower() if platform == "windows" else rel)
        changed_since_install = previous is not None and current != previous
        if is_script and previous is not None and changed_since_install:
            kept[rel] = previous
            actions.append(
                {
                    "action": "keep",
                    "path": rel,
                    "detail": f"edited since install{note}; delete it and reinstall to get the new version",
                }
            )
            continue
        # Preserve local builds and same-named third-party plugins/bridges. The incoming
        # binaries still upgrade together so the core and plugins stay compatible.
        is_binary = rel.lower() in (core_name.lower(), "xinput1_4.dll", "vicehook.dll") or rel.lower().startswith("plugins/")
        if (is_binary and (previous is None or changed_since_install)) or (
            is_script and previous is None
        ):
            backup = _pre_vise_backup_path(target_dir, dest, current)
            backups.append((dest, backup, current))
            detail = f"existing {dest.name} -> {backup.name}"
            if rel == "ViceHook.dll" and not inspect_binary_file(dest).exports_vise_vicehook_bind:
                detail = (f"replacing standalone ViceHook.dll with the bundled ViceHook 0.9.1 / "
                          f"Kerosene-compatible bridge; uninstall restores {backup.name}")
            actions.append({"action": "backup", "path": rel, "detail": detail})
        actions.append({"action": "update", "path": rel, "detail": f"{len(payload)} bytes{note}"})

    # Validate manifest and standard subdir paths before any filesystem mutation (also catches in --dry-run)
    standard_subdirs = [
        ensure_safe_write_target(target_dir, target_dir / sub)
        for sub in ("plugins", "profiles", "scripts")
    ]

    writes: List[Tuple[Path, Optional[bytes], bool]] = list(extra_writes)
    if retired_bridge is not None:
        writes.append((retired_bridge, None, False))
    manifest_files: List[Dict[str, str]] = []
    for rel, payload in sorted(selected.items()):
        digest = kept.get(rel) or sha256_bytes(payload)
        manifest_files.append({"path": rel, "sha256": digest})
        if rel in kept or rel in unchanged:
            continue
        dest = target_dir / destinations.get(rel, rel)
        writes.append((dest, payload, platform == "linux" and rel.endswith(".so")))

    for rel, digest in sorted(extra_manifest_hashes.items()):
        if rel not in selected:
            manifest_files.append({"path": rel, "sha256": digest})

    if args.no_trainer and TRAINER_PLUGIN in installed:
        manifest_files.append({"path": TRAINER_PLUGIN, "sha256": installed[TRAINER_PLUGIN]})
    manifest = {"schema": MANIFEST_SCHEMA, "platform": platform, "files": manifest_files}
    manifest_bytes = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
    if previous_record != manifest_path or not manifest_path.is_file() or manifest_path.read_bytes() != manifest_bytes:
        writes.append((manifest_path, manifest_bytes, False))

    directories = set(standard_subdirs)
    files = {dest for dest, _, _ in writes}
    for dest in files:
        if dest.exists() and not dest.is_file():
            raise CliError(f"Expected a regular file at '{dest}'.")
        parent = dest.parent
        while parent != target_dir:
            directories.add(parent)
            parent = parent.parent
    for directory in sorted(directories):
        if directory in files or (directory.exists() and not directory.is_dir()):
            raise CliError(f"Expected a directory at '{directory}'.")

    if not args.dry_run:
        if os.name == "nt":  # a running game keeps its DLLs open; find out before changing anything
            for dest, _, _ in writes:
                if dest.is_file():
                    try:
                        with open(dest, "r+b"):
                            pass
                    except OSError as exc:
                        raise CliError(
                            f"Cannot write '{dest}': {exc.strerror}. Close the game and retry; nothing was changed."
                        ) from exc
        for directory in sorted(directories):
            directory.mkdir(parents=True, exist_ok=True)
        for source, backup, expected in backups:
            ensure_safe_write_target(target_dir, backup)
            if not backup.exists():
                with source.open("rb") as src, backup.open("xb") as dst:
                    shutil.copyfileobj(src, dst)
            if sha256_file(backup) != expected or sha256_file(source) != expected:
                raise CliError(f"File changed while backing up '{source}'. Retry the install.")
        if ini_backup_bytes is not None:
            ini_backup = _vise_ini_backup(target_dir, ini_backup_bytes)
            ini_backup_action["detail"] = f"existing vise.ini -> {ini_backup.name}"
        _apply_install(target_dir, writes)

    pengvin_ctx = _detect_pengvin_context(target_dir, runner_exes, platform)

    result = {
        "schema": "vise.install.v1",
        "target": str(target_dir),
        "platform": platform,
        "dry_run": bool(args.dry_run),
        "actions": actions,
        "verified_checksums": verified,
        "skipped_non_runtime_entries": skipped_unrecognized,
        "vise_ini_backup": str(ini_backup) if ini_backup is not None else None,
        "pengvin": pengvin_ctx,
    }

    if args.json:
        print(json.dumps(result, indent=2))
    else:
        prefix = "[dry-run] " if args.dry_run else ""
        print(f"{prefix}VISE install ({platform}) -> {target_dir}")
        if verified is not None:
            print(f"Verified {verified} bundle SHA-256 checksums.")
        else:
            print("Bundle has no SHA256SUMS.txt. Checksums unavailable.")
        for act in actions:
            tag = act["action"].upper().ljust(9)
            detail = f" ({act['detail']})" if act.get("detail") else ""
            print(f"  [{tag}] {act['path']}{detail}")
        if args.dry_run:
            print("Dry run complete: no files were modified.")
        else:
            if ini_backup is not None:
                print(f"Previous vise.ini saved to {ini_backup}")
            print("Install complete. Run 'vise-manage doctor --target ...' to verify.")
            plugins_dir = target_dir / "plugins"
            scripts_dir = target_dir / "scripts"
            if platform == "windows":
                print(f"Drop .asi mods into {plugins_dir}{os.sep}")
                print("Keep VISE's xinput1_4.dll in place. Another loader's xinput1_4.dll would replace it.")
                if pengvin_ctx is not None:
                    print(f"PengVIn (Proton/Wine) launch hint: {pengvin_ctx['launch_hint']}")
            else:
                print(f"Drop native .so plugins into {plugins_dir}{os.sep}")
                launch_bin = next((e for e in runner_exes if not e.lower().endswith(".exe")), "xmem")
                print(f"Linux launch hint: LD_PRELOAD=\"{target_dir / 'libvise_core.so'}\" ./{launch_bin} ...")
                if pengvin_ctx is not None and pengvin_ctx.get("run_sh"):
                    print(
                        "PengVIn wrapper note: set LD_PRELOAD on the runner exec invocation "
                        "(or export VISE_LINUX_DISABLE=1 for helper subshells)."
                    )
            print(f"Drop .luau scripts into {scripts_dir}{os.sep}")
    return 0


# ---------------------------------------------------------------------------
# Runner Directory Resolution, Bundle Manifest, Mods Scanner & Doctor
# ---------------------------------------------------------------------------


def _runner_dir_entries(directory: Path) -> List[Path]:
    try:
        return sorted(directory.iterdir(), key=lambda path: path.name.lower())
    except OSError:
        return []


def _is_non_runner_exe(name: str) -> bool:
    return any(fnmatchcase(Path(name).stem.lower(), pattern) for pattern in NOT_RUNNER_PATTERNS)


def _has_raw_game_files(directory: Path) -> bool:
    return (directory / "game_scarlett_master.exe").is_file() or any(
        entry.is_file() for entry in directory.glob("*.[rR][pP][fF]")
    )


def _is_game_data_folder(directory: Path) -> bool:
    return ((directory / "bin").is_dir() or _has_raw_game_files(directory)
            or (directory.name.lower() == "bin" and _has_raw_game_files(directory.parent)))


def _has_runner_markers(directory: Path) -> bool:
    if any((directory / name).is_file() for name in RUNNER_MARKERS):
        return True
    if sum((directory / name).is_dir() for name in RUNNER_ASSET_DIRS) >= 2:
        return True
    return any(
        entry.is_file() and entry.suffix.lower() == ".dll"
        and entry.name.lower().startswith(("xinput", "d3d12", "xenon", "scarlett", "xmem"))
        for entry in _runner_dir_entries(directory)
    )


def _configured_launcher_dir(config_path: Path, *keys: str) -> Optional[Path]:
    try:
        config = json.loads(config_path.read_text(encoding="utf-8-sig"))
        if isinstance(config, dict):
            for key in keys:
                custom = config.get(key)
                if isinstance(custom, str) and Path(custom.strip()).is_absolute():
                    return Path(custom.strip())
    except (OSError, ValueError):
        pass
    return None


def _americas_sources(launcher: Path) -> Iterable[Path]:
    yield launcher / "sources"
    custom = _configured_launcher_dir(launcher / "config.json", "CustomRunnersDir", "customRunnersDir")
    if custom is not None:
        yield custom / "sources"


def _is_americas_build(directory: Path) -> bool:
    if directory.name.lower() not in RUST_OUTPUT_FOLDERS:
        return False
    target = directory.parent
    if target.name.lower() == "x86_64-pc-windows-msvc":
        target = target.parent
    sources = target.parent.parent
    if target.name.lower() != "target" or sources.name.lower() != "sources":
        return False
    if sources.parent.name.lower() == "americaslauncher":
        return True
    return any(sources.resolve() == root.resolve() for path in _appdata_roots()
               for root in _americas_sources(path / "AmericasLauncher"))


def _is_linux_runner_bin(entry: Path) -> bool:
    if entry.suffix != "" or not entry.is_file():
        return False
    low = entry.name.lower()
    if _is_non_runner_exe(low):
        return False
    return low in LINUX_RUNNER_BINS or fnmatchcase(low, "pengvin*")


def _find_runner_executables(
    directory: Path, *, primary_only: bool = False, linux_only: bool = False
) -> List[str]:
    """Prefer known runner names. Infer a renamed Windows runner only in a runner layout."""
    if not directory.is_dir():
        return []
    entries = _runner_dir_entries(directory)
    if linux_only:
        return [entry.name for entry in entries if _is_linux_runner_bin(entry)]
    windows_exes = [entry.name for entry in entries if entry.suffix.lower() == ".exe"
                    and not _is_non_runner_exe(entry.name) and entry.is_file()]
    known = {name.lower(): name for name in reversed(windows_exes)
             if any(fnmatchcase(name.lower(), pattern) for pattern in WINDOWS_RUNNER_PATTERNS)}
    if known:
        return sorted(known.values(), key=str.lower)
    if len(windows_exes) == 1 and not _has_raw_game_files(directory):
        if _is_americas_build(directory) or (
            directory.name.lower() == "bin" and not _has_raw_game_files(directory.parent)
            and (_has_runner_markers(directory) or _has_runner_markers(directory.parent))
        ):
            return windows_exes
    if not primary_only:
        return [entry.name for entry in entries if _is_linux_runner_bin(entry)]
    return []


def _configured_vodka_runner() -> Optional[Path]:
    appdata = os.environ.get("APPDATA")
    if not appdata:
        return None
    config_path = Path(appdata) / "app.skuza.vodka" / "launcher-config.json"
    try:
        config = json.loads(config_path.read_text(encoding="utf-8-sig"))
        paths = config.get("paths") if isinstance(config, dict) else None
        raw_exe = paths.get("larpExe") if isinstance(paths, dict) else None
        if isinstance(raw_exe, str) and raw_exe:
            exe = Path(raw_exe)
            name = exe.name.lower()
            if exe.is_absolute() and fnmatchcase(name, "vodka*.exe") and not _is_non_runner_exe(name):
                if exe.is_file():
                    return exe.parent.resolve()
    except (OSError, ValueError):
        pass
    return None


def _appdata_roots() -> Iterable[Path]:
    for variable in ("LOCALAPPDATA", "APPDATA"):
        value = os.environ.get(variable)
        if value:
            yield Path(value)


def _runner_folders(root: Path) -> Iterable[Path]:
    """Try the package itself, then release package and Rust output directories."""
    if root.is_dir():
        yield root
        for subdir in ("bin", "engine", "runtime", *RUST_OUTPUT_FOLDERS):
            yield root / subdir
        for build_root in (
            root / "target",
            root / "target" / "x86_64-pc-windows-msvc",
            root / "target" / "x86_64-unknown-linux-gnu",
            root / "runtime" / "target",
        ):
            if build_root.is_dir():
                yield from (build_root / output for output in RUST_OUTPUT_FOLDERS)


def _is_runner_folder_name(name: str) -> bool:
    return any(fnmatchcase(name.lower(), pattern) for pattern in RUNNER_FOLDER_PATTERNS)


def _launcher_kind(root: Path) -> str:
    name = root.name.lower()
    if name in LAUNCHER_FOLDERS:
        return name
    if name in ("minixs launcher", "minixs-launcher", "minivi launcher", "minivi-launcher"):
        return "minixs-launcher"
    if (root / "Ignition.exe").is_file():
        return "ignition"
    if (root / "LarpLauncher.exe").is_file():
        return "larplauncher"
    return ""


def _runner_packages(root: Path) -> Iterable[Path]:
    yield root
    launcher = _launcher_kind(root)
    if launcher == "americaslauncher":
        for sources in _americas_sources(root):
            yield from (path for path in _runner_dir_entries(sources) if path.is_dir())
    elif launcher in ("xsemu", "vilauncher", "vicelauncher", "minixs-launcher"):
        subdir = {"xsemu": "runners", "vilauncher": "target", "vicelauncher": "ports", "minixs-launcher": "builds"}[launcher]
        containers = [root / subdir]
        if launcher == "vilauncher":
            custom = _configured_launcher_dir(root / "settings.json", "install_dir")
            if custom is not None:
                containers.append(custom / "target")
        if launcher == "vicelauncher":
            custom = _configured_launcher_dir(root / "settings.json", "WorkspaceRoot", "workspaceRoot")
            if custom is not None:
                containers.append(custom)
        for container in containers:
            for package in _runner_dir_entries(container):
                if package.is_dir():
                    if launcher == "vicelauncher":
                        yield package / "app"
                        yield package / "game"
                    else:
                        yield package
    for child in _runner_dir_entries(root):
        if child.is_dir() and (launcher in ("ignition", "larplauncher", "larp-launcher")
                               or _is_runner_folder_name(child.name)):
            yield child


def _runner_locations(root: Path, *, linux_only: bool = False) -> Iterable[Tuple[Path, List[str]]]:
    for package in _runner_packages(root):
        packages = [package]
        if package != root:
            packages.extend(child for child in _runner_dir_entries(package)
                            if child.is_dir() and _is_runner_folder_name(child.name))
        for nested in packages:
            for folder in _runner_folders(nested):
                exes = _find_runner_executables(folder, primary_only=not linux_only, linux_only=linux_only)
                if exes:
                    yield folder, exes


def _bundle_platform_hint(bundle: Optional[str]) -> Optional[str]:
    if not bundle:
        return None
    bundle_path = Path(bundle)
    low = bundle_path.name.lower()
    if low.endswith((".tar.gz", ".tgz")):
        return "linux"
    if low.endswith(".zip"):
        return "windows"
    if bundle_path.is_dir():
        has_linux = (bundle_path / "libvise_core.so").is_file()
        has_win = (bundle_path / "vise_core.dll").is_file() or (bundle_path / "xinput1_4.dll").is_file()
        if has_linux and not has_win:
            return "linux"
        if has_win and not has_linux:
            return "windows"
    return None


def _linux_runner_search_roots() -> Iterable[Tuple[Path, bool]]:
    """Yield (directory, direct_scan) pairs for Linux / SteamOS / PengVIn runner discovery."""
    seen: set[Path] = set()

    def _emit(candidate: Path, direct: bool) -> Optional[Tuple[Path, bool]]:
        if not candidate.is_dir():
            return None
        try:
            resolved = candidate.resolve()
        except OSError:
            return None
        if resolved in seen:
            return None
        seen.add(resolved)
        return resolved, direct

    pengvin_env = os.environ.get("PENGVIN_DIR", "").strip()
    if pengvin_env:
        item = _emit(Path(pengvin_env), True)
        if item is not None:
            yield item

    custom_dirs = os.environ.get("VISE_LINUX_RUNNERS_DIR", "").strip()
    if custom_dirs:
        for part in custom_dirs.split(os.pathsep):
            part = part.strip()
            if not part:
                continue
            base = Path(part)
            item = _emit(base, True)
            if item is not None:
                yield item
            for child in _runner_dir_entries(base):
                if child.is_dir():
                    child_item = _emit(child, True)
                    if child_item is not None:
                        yield child_item

    containers: List[Path] = []
    xdg_data = os.environ.get("XDG_DATA_HOME", "").strip()
    if xdg_data:
        containers.append(Path(xdg_data))
    home_env = os.environ.get("HOME", "").strip()
    if home_env:
        home = Path(home_env)
        containers.extend(
            [
                home,
                home / "Games",
                home / "games",
                home / "opt",
                home / ".local" / "share",
                home / ".local" / "opt",
            ]
        )
    if os.name != "nt" and not os.environ.get("VISE_SKIP_SYSTEM_SCAN"):
        containers.append(Path("/opt"))

    for container in containers:
        if not container.is_dir():
            continue
        for child in _runner_dir_entries(container):
            if child.is_dir() and (child.name.lower() in LAUNCHER_FOLDERS or _is_runner_folder_name(child.name)):
                item = _emit(child, False)
                if item is not None:
                    yield item


def _detect_pengvin_context(
    target_dir: Path, runner_exes: Sequence[str], platform: str
) -> Optional[Dict[str, Any]]:
    """Detect PengVIn runner installations (both Proton/Wine run.sh and native Linux ELF)."""
    ancestors: List[Path] = [target_dir]
    cur = target_dir
    for _ in range(3):
        parent = cur.parent
        if parent == cur:
            break
        ancestors.append(parent)
        cur = parent

    has_pengvin_bin = any(fnmatchcase(exe.lower(), "pengvin*") for exe in runner_exes)
    pengvin_root: Optional[Path] = None
    run_sh: Optional[Path] = None

    for anc in ancestors:
        if (anc / "pengvin.toml").is_file() or fnmatchcase(anc.name.lower(), "pengvin*"):
            pengvin_root = anc
        if run_sh is None and (anc / "run.sh").is_file():
            run_sh = anc / "run.sh"

    if pengvin_root is None and has_pengvin_bin:
        pengvin_root = target_dir

    run_sh_text = ""
    if run_sh is not None:
        try:
            run_sh_text = run_sh.read_text(encoding="utf-8", errors="replace")[:65536]
        except OSError:
            run_sh_text = ""
        if pengvin_root is None and "pengvin" in run_sh_text.lower():
            pengvin_root = run_sh.parent

    if pengvin_root is None:
        return None

    win_exes = [e for e in runner_exes if e.lower().endswith(".exe")]
    linux_bins = [e for e in runner_exes if not e.lower().endswith(".exe")]

    if win_exes and not linux_bins:
        runner_mode = "proton"
        primary_bin = win_exes[0]
    elif linux_bins and not win_exes:
        runner_mode = "native"
        primary_bin = linux_bins[0]
    else:
        runner_mode = "proton" if platform == "windows" else "native"
        primary_bin = runner_exes[0] if runner_exes else ("pengvin.exe" if runner_mode == "proton" else "pengvin")

    run_sh_has_xinput = "xinput1_4" in run_sh_text.lower() if run_sh_text else False
    if runner_mode == "proton":
        if run_sh is not None:
            launch_hint = (
                f"cd \"{run_sh.parent}\" && ./run.sh play "
                f"'WINEDLLOVERRIDES={PENGVIN_PROTON_WINEDLLOVERRIDES}'"
            )
        else:
            launch_hint = (
                f"WINEDLLOVERRIDES=\"xinput1_4=n,b\" wine \"{target_dir / primary_bin}\""
            )
    else:
        launch_hint = f"LD_PRELOAD=\"{target_dir / 'libvise_core.so'}\" \"{target_dir / primary_bin}\""

    return {
        "detected": True,
        "mode": runner_mode,
        "root": str(pengvin_root),
        "binary": primary_bin,
        "run_sh": str(run_sh) if run_sh is not None else None,
        "run_sh_has_xinput_override": run_sh_has_xinput,
        "launch_hint": launch_hint,
    }


def _detect_install_runner(platform: str, bundle: Optional[str] = None) -> Path:
    effective_platform = (
        platform
        if platform in ("windows", "linux")
        else (_bundle_platform_hint(bundle) or ("windows" if os.name == "nt" else "linux"))
    )
    found: set[Path] = set()
    if effective_platform != "linux":
        vodka_runner = _configured_vodka_runner()
        if vodka_runner is not None:
            found.add(vodka_runner)
        xsemu_runners = Path(os.environ.get("XSEMU_RUNNERS_DIR", ""))
        if xsemu_runners.is_absolute():
            for package in _runner_dir_entries(xsemu_runners):
                found.update(folder.resolve() for folder, _ in _runner_locations(package))
        for path in _appdata_roots():
            for container in (path, path / "Programs"):
                for root in _runner_dir_entries(container):
                    if root.is_dir() and (root.name.lower() in LAUNCHER_FOLDERS or _is_runner_folder_name(root.name)):
                        found.update(folder.resolve() for folder, _ in _runner_locations(root))
        if (
            os.name != "nt"
            or os.environ.get("PENGVIN_DIR")
            or os.environ.get("VISE_LINUX_RUNNERS_DIR")
        ):
            for root, _ in _linux_runner_search_roots():
                found.update(folder.resolve() for folder, _ in _runner_locations(root, linux_only=False))
        if not found:
            roots = {Path.cwd()}
            if bundle:
                bundle_path = Path(bundle)
                if bundle_path.exists():
                    roots.add(bundle_path.resolve().parent)
            for root in roots:
                found.update(folder.resolve() for folder, _ in _runner_locations(root))
    else:
        for root, _ in _linux_runner_search_roots():
            found.update(folder.resolve() for folder, _ in _runner_locations(root, linux_only=True))
        if not found:
            roots = {Path.cwd()}
            if bundle:
                bundle_path = Path(bundle)
                if bundle_path.exists():
                    roots.add(bundle_path.resolve().parent)
            for root in roots:
                found.update(folder.resolve() for folder, _ in _runner_locations(root, linux_only=True))
    candidates = sorted(found)
    if len(candidates) == 1:
        return candidates[0]
    if candidates:
        locations = "\n  ".join(str(path) for path in candidates)
        raise CliError(f"Multiple runner folders found. Choose one with --target:\n  {locations}")
    raise CliError("No runner folder was auto-detected. Pass --target <runner_dir>.")


def resolve_runner_dir(raw_path: str) -> Tuple[Path, Path, bool, List[str]]:
    """Resolve runner directory with automatic subfolder redirect matching Install-VISE.cmd.

    Returns (resolved_dir, requested_dir, redirected, runner_executables).
    """
    requested_dir = Path(raw_path).resolve()
    if not requested_dir.is_dir():
        raise CliError(f"Target runner directory does not exist: '{requested_dir}'")

    for linux_only in (False, True):
        locations = _runner_locations(requested_dir, linux_only=linux_only)
        first = next(locations, None)
        if first:
            candidate, exes = first
            if candidate != requested_dir and _launcher_kind(requested_dir):
                matches = {folder.resolve() for folder, _ in locations}
                matches.add(candidate.resolve())
                if len(matches) > 1:
                    choices = "\n  ".join(str(folder) for folder in sorted(matches))
                    raise CliError(f"Multiple runner folders found. Choose one with --target:\n  {choices}")
            return candidate.resolve(), requested_dir, candidate != requested_dir, exes

    fallback_exes = _find_runner_executables(requested_dir, primary_only=False)
    return requested_dir, requested_dir, False, fallback_exes


def _extract_runner_dir_arg(args: argparse.Namespace) -> str:
    """Support both positional <runner_dir> and legacy --target <runner_dir>."""
    pos = getattr(args, "runner_dir", None)
    opt = getattr(args, "target_opt", None)
    if pos and opt:
        if Path(pos).resolve() != Path(opt).resolve():
            raise CliError("Specify either positional <runner_dir> or --target, not both.")
        return pos
    chosen = pos or opt
    if not chosen:
        raise CliError("Missing runner directory. Pass <runner_dir> or --target <dir>.")
    return chosen


def _validate_bundle_manifest_json(path: Path) -> Dict[str, Any]:
    """Read and validate vise-bundle.json (schema vise.bundle_manifest.v1)."""
    info: Dict[str, Any] = {
        "path": str(path),
        "present": path.is_file(),
        "valid": False,
        "schema": None,
        "version": None,
        "platform": None,
        "target_build": None,
        "abi": None,
        "entry_proxy": None,
        "core_library": None,
        "compat_libraries": [],
        "bundled_plugins": [],
        "preserved_user_files": [],
        "error": None,
    }
    if not info["present"]:
        return info

    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        info["error"] = f"Failed to parse vise-bundle.json: {exc}"
        return info

    if not isinstance(data, dict):
        info["error"] = "vise-bundle.json root must be a JSON object."
        return info

    info["schema"] = data.get("schema")
    info["version"] = data.get("version")
    info["platform"] = data.get("platform")
    info["target_build"] = data.get("target_build")
    info["abi"] = data.get("abi")
    info["entry_proxy"] = data.get("entry_proxy")
    info["core_library"] = data.get("core_library")
    if isinstance(data.get("compat_libraries"), list):
        info["compat_libraries"] = [str(c) for c in data["compat_libraries"]]
    if isinstance(data.get("bundled_plugins"), list):
        info["bundled_plugins"] = [str(p) for p in data["bundled_plugins"]]
    if isinstance(data.get("preserved_user_files"), list):
        info["preserved_user_files"] = [str(p) for p in data["preserved_user_files"]]

    errors: List[str] = []
    if info["schema"] != "vise.bundle_manifest.v1":
        errors.append(
            f"unexpected schema '{info['schema']}' (expected 'vise.bundle_manifest.v1')"
        )
    for req_key in ("version", "target_build", "abi"):
        val = info[req_key]
        if not isinstance(val, str) or not val.strip():
            errors.append(f"missing or empty '{req_key}'")

    if errors:
        info["error"] = "; ".join(errors)
        return info

    info["valid"] = True
    return info


def _is_ignored_stream_file(name: str) -> bool:
    """Matches plugins/vise-vfs/src/stream_index.hpp is_ignored_stream_file."""
    dot = name.rfind(".")
    if dot > 0 and dot + 1 < len(name):
        ext = name[dot + 1 :].lower()
        return ext in STREAM_IGNORED_EXTENSIONS
    return name.lower() == "readme"


def _scan_mods(target_dir: Path) -> Dict[str, Any]:
    """Scan mods/ Layer 1 loose overrides and mods/stream/ Layer 2 streaming assets."""
    mods_dir = target_dir / "mods"
    stream_dir = mods_dir / "stream"
    exists = mods_dir.is_dir() and not mods_dir.is_symlink()

    layer1: List[Dict[str, Any]] = []
    layer2: List[Dict[str, Any]] = []
    mounts_set: set[str] = set()
    layer1_bytes = 0
    layer2_bytes = 0
    layer1_long_paths = 0
    layer2_long_paths = 0
    layer2_rsc8_valid = 0
    layer2_non_rsc8 = 0
    skipped_stream_ignored = 0

    def _walk_layer1(current: Path, mount_raw: str, rel_subparts: List[str]) -> None:
        nonlocal layer1_bytes, layer1_long_paths
        try:
            entries = sorted(current.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            return
        for entry in entries:
            is_sym = entry.is_symlink()
            if entry.is_dir() and not is_sym:
                _walk_layer1(entry, mount_raw, rel_subparts + [entry.name])
                continue
            if not is_sym and not entry.is_file():
                continue
            subparts = rel_subparts + [entry.name]
            mount_low = mount_raw.lower()
            vfs_path = f"{mount_low}:/" + "/".join(p.lower() for p in subparts)
            rel_posix = "/".join([mount_raw] + subparts)
            local_str = str(entry)
            path_bytes = len(local_str.encode("utf-8", errors="replace"))
            too_long = path_bytes > VFS_MAX_LOCAL_PATH_BYTES
            size_bytes = 0
            if not is_sym:
                try:
                    size_bytes = entry.stat().st_size
                except OSError:
                    size_bytes = 0
            layer1_bytes += size_bytes
            if too_long:
                layer1_long_paths += 1
            mounts_set.add(mount_low)
            layer1.append(
                {
                    "vfs_path": vfs_path,
                    "mount": mount_low,
                    "rel_path": rel_posix,
                    "local_path": local_str,
                    "size_bytes": size_bytes,
                    "path_bytes": path_bytes,
                    "path_ok": (not too_long) and (not is_sym),
                    "path_too_long": too_long,
                    "is_symlink": is_sym,
                }
            )

    def _walk_layer2(current: Path, rel_parts: List[str]) -> None:
        nonlocal layer2_bytes, layer2_long_paths, layer2_rsc8_valid, layer2_non_rsc8, skipped_stream_ignored
        try:
            entries = sorted(current.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            return
        for entry in entries:
            is_sym = entry.is_symlink()
            if entry.is_dir() and not is_sym:
                _walk_layer2(entry, rel_parts + [entry.name])
                continue
            if not is_sym and not entry.is_file():
                continue
            if _is_ignored_stream_file(entry.name):
                skipped_stream_ignored += 1
                continue
            rel_posix = "/".join(rel_parts + [entry.name])
            dot = entry.name.rfind(".")
            if dot > 0 and dot + 1 < len(entry.name):
                stem = entry.name[:dot].lower()
                ext = entry.name[dot + 1 :].lower()
            else:
                stem = entry.name.lower()
                ext = ""
            local_str = str(entry)
            path_bytes = len(local_str.encode("utf-8", errors="replace"))
            too_long = path_bytes > VFS_MAX_LOCAL_PATH_BYTES
            size_bytes = 0
            is_rsc8 = False
            magic_hex: Optional[str] = None
            if not is_sym:
                try:
                    size_bytes = entry.stat().st_size
                    with entry.open("rb") as fh:
                        hdr = fh.read(4)
                    if len(hdr) == 4:
                        magic_u32 = struct.unpack_from("<I", hdr, 0)[0]
                        magic_hex = f"0x{magic_u32:08X}"
                        is_rsc8 = magic_u32 == RSC8_MAGIC
                except OSError:
                    size_bytes = 0
            layer2_bytes += size_bytes
            if too_long:
                layer2_long_paths += 1
            if is_rsc8:
                layer2_rsc8_valid += 1
            else:
                layer2_non_rsc8 += 1
            layer2.append(
                {
                    "rel_path": rel_posix,
                    "name": entry.name,
                    "stem": stem,
                    "ext": ext,
                    "local_path": local_str,
                    "size_bytes": size_bytes,
                    "path_bytes": path_bytes,
                    "path_ok": (not too_long) and (not is_sym),
                    "path_too_long": too_long,
                    "is_rsc8": is_rsc8,
                    "magic_hex": magic_hex,
                    "is_symlink": is_sym,
                }
            )

    if exists:
        try:
            top_entries = sorted(mods_dir.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            top_entries = []
        for top in top_entries:
            if top.is_symlink() or not top.is_dir():
                continue
            if top.name.lower() == "stream":
                continue
            _walk_layer1(top, top.name, [])

        if stream_dir.is_dir() and not stream_dir.is_symlink():
            _walk_layer2(stream_dir, [])

    return {
        "mods_dir": str(mods_dir),
        "stream_dir": str(stream_dir),
        "exists": exists,
        "stream_exists": stream_dir.is_dir() and not stream_dir.is_symlink(),
        "layer1_count": len(layer1),
        "layer1_mounts": sorted(mounts_set),
        "layer1_bytes": layer1_bytes,
        "layer1_long_paths": layer1_long_paths,
        "layer2_count": len(layer2),
        "layer2_bytes": layer2_bytes,
        "layer2_rsc8_valid": layer2_rsc8_valid,
        "layer2_non_rsc8": layer2_non_rsc8,
        "layer2_long_paths": layer2_long_paths,
        "skipped_stream_ignored": skipped_stream_ignored,
        "total_files": len(layer1) + len(layer2),
        "total_bytes": layer1_bytes + layer2_bytes,
        "layer1": layer1,
        "layer2": layer2,
    }


def _validate_profile_json(path: Path) -> Tuple[bool, Dict[str, Any], Optional[str]]:
    if not path.is_file():
        return False, {}, f"Missing build profile '{path.name}'."
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return False, {}, f"Failed to parse '{path.name}': {exc}"

    if not isinstance(data, dict):
        return False, {}, f"'{path.name}' root must be a JSON object."
    if data.get("schema") != "vise.profile.v1":
        return (
            False,
            data,
            f"'{path.name}' has unexpected schema '{data.get('schema')}' (expected 'vise.profile.v1').",
        )
    missing = [k for k in ("build", "executable", "pe_image_size", "coff_timestamp") if k not in data]
    if missing:
        return False, data, f"'{path.name}' missing required key(s): {', '.join(missing)}."
    hook = (data.get("hooks") or {}).get("script_tick")
    if not isinstance(hook, dict) or not hook.get("rva") or not hook.get("prologue"):
        return False, data, f"'{path.name}' missing valid hooks.script_tick descriptor."
    return True, data, None


def _validate_natives_json(path: Path) -> Tuple[bool, Dict[str, Any], Optional[str]]:
    if not path.is_file():
        return False, {}, f"Missing native catalog '{path.name}'."
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return False, {}, f"Failed to parse '{path.name}': {exc}"

    if not isinstance(data, dict):
        return False, {}, f"'{path.name}' root must be a JSON object."
    if data.get("schema") != "vise.native_map.v1":
        return (
            False,
            {},
            f"'{path.name}' has unexpected schema '{data.get('schema')}' (expected 'vise.native_map.v1').",
        )
    natives = data.get("natives")
    if not isinstance(natives, list) or len(natives) == 0:
        return False, {}, f"'{path.name}' has empty or invalid 'natives' array."

    malformed = 0
    for entry in natives:
        if (
            not isinstance(entry, dict)
            or not isinstance(entry.get("hash"), str)
            or not isinstance(entry.get("name"), str)
            or not isinstance(entry.get("rva"), str)
        ):
            malformed += 1
    if malformed > 0:
        return False, {"count": len(natives)}, f"'{path.name}' has {malformed} malformed native entry/entries."

    summary = {
        "schema": data.get("schema"),
        "build": data.get("build"),
        "count": len(natives),
    }
    return True, summary, None


def _scan_plugins(plugins_dir: Path) -> List[Dict[str, Any]]:
    results: List[Dict[str, Any]] = []
    pairs = [(plugins_dir, "enabled"), (plugins_dir / ".disabled", "disabled")]
    for directory, state in pairs:
        if not directory.is_dir():
            continue
        for entry in sorted(directory.iterdir(), key=lambda p: p.name.lower()):
            if not entry.is_file():
                continue
            ext = entry.suffix.lower()
            if ext not in (".asi", ".so"):
                continue
            binfo = inspect_binary_file(entry)
            if binfo.exports_vise_plugin_init:
                compat_layer = "vise"
            elif binfo.exports_shvi_plugin_load:
                compat_layer = "scripthook-vi"
            elif binfo.imports_vicehook_dll:
                compat_layer = "vicehook"
            else:
                compat_layer = "plain"
            results.append(
                {
                    "name": entry.name,
                    "state": state,
                    "path": str(entry),
                    "size_bytes": entry.stat().st_size,
                    "format": binfo.format,
                    "arch": binfo.arch,
                    "valid_binary": binfo.valid,
                    "binary_error": binfo.error,
                    "exports_vise_plugin_init": binfo.exports_vise_plugin_init,
                    "exports_vise_plugin_shutdown": binfo.exports_vise_plugin_shutdown,
                    "exports_vise_luau_watch": binfo.exports_vise_luau_watch,
                    "exports_shvi_plugin_load": binfo.exports_shvi_plugin_load,
                    "imports_vicehook_dll": binfo.imports_vicehook_dll,
                    "compat_layer": compat_layer,
                }
            )
    return results


def _inspect_plugins_layout(plugins_dir: Path) -> Dict[str, Any]:
    """Inspect plugins/ and plugins/.disabled/ for basename collisions, broken symlinks, and zero-byte binaries."""
    info: Dict[str, Any] = {
        "broken_symlinks": [],
        "zero_byte_plugins": [],
        "basename_conflicts": [],
        "enabled_disabled_conflicts": [],
    }
    if not plugins_dir.is_dir():
        return info

    enabled_by_stem: Dict[str, List[Path]] = {}
    enabled_by_lower_name: Dict[str, Path] = {}
    pairs = [(plugins_dir, "enabled"), (plugins_dir / ".disabled", "disabled")]

    for directory, state in pairs:
        if not directory.is_dir():
            continue
        try:
            entries = sorted(directory.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            continue
        for entry in entries:
            is_sym = entry.is_symlink()
            if is_sym and not entry.exists():
                try:
                    link_target = os.readlink(entry)
                except OSError:
                    link_target = "<unreadable>"
                info["broken_symlinks"].append(
                    {
                        "name": entry.name,
                        "path": str(entry),
                        "target": link_target,
                        "state": state,
                    }
                )
                continue
            if not entry.is_file():
                continue
            ext = entry.suffix.lower()
            if ext not in (".asi", ".so"):
                continue
            try:
                size_bytes = entry.stat().st_size
            except OSError:
                size_bytes = 0
            if size_bytes == 0:
                info["zero_byte_plugins"].append(
                    {
                        "name": entry.name,
                        "path": str(entry),
                        "state": state,
                    }
                )
            if state == "enabled":
                enabled_by_stem.setdefault(entry.stem.lower(), []).append(entry)
                enabled_by_lower_name[entry.name.lower()] = entry
            else:
                if entry.name.lower() in enabled_by_lower_name:
                    info["enabled_disabled_conflicts"].append(
                        {
                            "name": entry.name,
                            "enabled_path": str(enabled_by_lower_name[entry.name.lower()]),
                            "disabled_path": str(entry),
                        }
                    )

    for stem_lower, group in sorted(enabled_by_stem.items()):
        if len(group) < 2:
            continue
        ext_counts: Dict[str, int] = {}
        for item in group:
            e = item.suffix.lower()
            ext_counts[e] = ext_counts.get(e, 0) + 1
        same_extension = any(cnt >= 2 for cnt in ext_counts.values())
        info["basename_conflicts"].append(
            {
                "stem": stem_lower,
                "names": [item.name for item in group],
                "paths": [str(item) for item in group],
                "same_extension": same_extension,
                "severity": "error" if same_extension else "warn",
            }
        )

    return info


def _extract_luau_require_calls(raw_bytes: bytes) -> List[Tuple[int, str]]:
    """Extract string-literal require(...) targets from Luau source, ignoring comments."""
    if b"\x00" in raw_bytes:
        return []
    try:
        text = raw_bytes.decode("utf-8")
    except UnicodeDecodeError:
        return []
    if text.startswith("\ufeff"):
        text = text[1:]

    # Match calls only at code positions. A quoted example or method named
    # require is not a request to load a sandbox module.
    pattern = re.compile(
        r"""(?<![\w.:])require\s*(?:\(\s*["']([^"'\n]*)["']\s*\)|["']([^"'\n]*)["'])"""
    )
    positions: List[Tuple[int, int]] = []
    code = list(text)
    i = 0
    line = 1
    while i < len(text):
        start = i
        comment = text.startswith("--", i)
        bracket = _match_long_bracket_open(text, i + 2 if comment else i)
        if bracket is not None:
            equals, body = bracket
            close = "]" + "=" * equals + "]"
            end = text.find(close, body)
            if end < 0:
                break
            i = end + len(close)
        elif comment:
            i = text.find("\n", i + 2)
            if i < 0:
                break
        elif text[i] in ('"', "'", "`"):
            quote = text[i]
            i += 1
            while i < len(text):
                if text[i] == "\\":
                    i += 2
                elif text[i] == quote:
                    i += 1
                    break
                else:
                    i += 1
        else:
            if text.startswith("require", i):
                positions.append((i, line))
            i += 1
        if comment:
            code[start:i] = " " * (i - start)
        line += text.count("\n", start, i)
    stripped = "".join(code)
    calls: List[Tuple[int, str]] = []
    for pos, line in positions:
        match = pattern.match(stripped, pos)
        if match:
            calls.append((line, match[1] if match[1] is not None else match[2]))
    return calls


def _validate_luau_require_target(scripts_dir: Path, target: str) -> Optional[Dict[str, str]]:
    """Validate a Luau require() module name and check its resolution under scripts/lib/<target>.luau.

    Mirrors plugins/luau/src/luau_config.cpp resolve_module_path().
    Returns None when valid and resolvable, otherwise a dict with 'reason' and 'fix'.
    """
    if not target:
        return {
            "reason": "empty module name",
            "fix": "Pass a non-empty module name inside scripts/lib/ to require().",
        }
    if len(target.encode("utf-8", errors="replace")) > LUAU_MAX_MODULE_NAME_BYTES:
        return {
            "reason": f"module name exceeds {LUAU_MAX_MODULE_NAME_BYTES}-byte limit",
            "fix": f"Shorten the require() module name below {LUAU_MAX_MODULE_NAME_BYTES} UTF-8 bytes.",
        }
    if (
        "\x00" in target
        or "\\" in target
        or ":" in target
        or target.startswith("/")
        or target.endswith("/")
    ):
        return {
            "reason": "unsafe module path rejected by vise-luau require() sandbox",
            "fix": "Use a relative '/'-separated module name inside scripts/lib/ (no '..', '\\', ':', or leading/trailing '/').",
        }

    segments = target.split("/")
    if len(segments) > LUAU_MAX_MODULE_DEPTH:
        return {
            "reason": f"module nesting depth ({len(segments)}) exceeds limit of {LUAU_MAX_MODULE_DEPTH}",
            "fix": f"Flatten the module path under scripts/lib/ to at most {LUAU_MAX_MODULE_DEPTH} segments.",
        }
    for seg in segments:
        if not _is_valid_luau_module_segment(seg):
            return {
                "reason": f"invalid module path segment '{seg}'",
                "fix": "Use only ASCII letters, digits, '_', '-', '.' (no '..', leading/trailing '.', or Windows reserved names).",
            }

    lib_dir = scripts_dir / "lib"
    if lib_dir.is_symlink():
        return {
            "reason": "scripts/lib/ is a symlink (rejected by vise-luau require() sandbox)",
            "fix": "Replace scripts/lib/ with a regular directory.",
        }
    if not lib_dir.is_dir():
        return {
            "reason": f"missing module 'scripts/lib/{target}.luau' (scripts/lib/ directory does not exist)",
            "fix": f"Create 'scripts/lib/{target}.luau' or fix the require('{target}') target.",
        }

    current = lib_dir
    for seg in segments[:-1]:
        current = current / seg
        if current.is_symlink():
            return {
                "reason": f"module directory '{current.relative_to(scripts_dir).as_posix()}' is a symlink (rejected by sandbox)",
                "fix": "Replace symlinked subdirectories under scripts/lib/ with regular directories.",
            }
        if not current.is_dir():
            return {
                "reason": f"missing module 'scripts/lib/{target}.luau'",
                "fix": f"Create 'scripts/lib/{target}.luau' or fix the require('{target}') target.",
            }

    mod_path = current / f"{segments[-1]}.luau"
    if mod_path.is_symlink():
        return {
            "reason": f"module 'scripts/lib/{target}.luau' is a symlink (rejected by vise-luau require() sandbox)",
            "fix": f"Replace symlink 'scripts/lib/{target}.luau' with a regular .luau file.",
        }
    if not mod_path.is_file():
        return {
            "reason": f"missing module 'scripts/lib/{target}.luau'",
            "fix": f"Create 'scripts/lib/{target}.luau' or update require('{target}') to an existing module.",
        }
    return None


def _diagnose_luau_imports(
    scripts_dir: Path, source: bytes, max_bytes: int,
) -> List[Dict[str, Any]]:
    """Follow literal imports once per script, matching the VM's per-script cache."""
    errors: List[Dict[str, Any]] = []
    visited = set()

    def visit(raw: bytes, chain: List[str]) -> None:
        for line, target in _extract_luau_require_calls(raw):
            if target in visited:
                continue
            issue = _validate_luau_require_target(scripts_dir, target)
            if issue is None and target in chain:
                issue = {
                    "reason": "circular require: " + " -> ".join(chain + [target]),
                    "fix": "Move shared definitions to a module outside the cycle.",
                }
            if issue is None and len(chain) >= LUAU_MAX_REQUIRE_DEPTH:
                issue = {
                    "reason": f"require() nesting exceeds {LUAU_MAX_REQUIRE_DEPTH} modules",
                    "fix": "Shorten the chain of nested imports.",
                }
            if issue is None:
                visited_path = scripts_dir / "lib" / (target + ".luau")
                try:
                    with visited_path.open("rb") as stream:
                        data = stream.read(max_bytes + 1)
                    if len(data) <= max_bytes:
                        visit(data, chain + [target])
                except OSError as exc:
                    issue = {"reason": str(exc), "fix": "Check the module's read permissions."}
                visited.add(target)
            if issue is not None:
                errors.append({"line": line, "target": target, "chain": chain, **issue})

    visit(source, [])
    return errors


def _scan_scripts(scripts_dir: Path, max_source_bytes: int = LUAU_MAX_SCRIPT_BYTES) -> List[Dict[str, Any]]:
    results: List[Dict[str, Any]] = []
    pairs = [(scripts_dir, "enabled"), (scripts_dir / ".disabled", "disabled")]
    for directory, state in pairs:
        if not directory.is_dir():
            continue
        for entry in sorted(directory.iterdir(), key=lambda p: p.name.lower()):
            if entry.suffix.lower() != ".luau":
                continue
            is_sym = entry.is_symlink()
            broken_sym = is_sym and not entry.exists()
            if not is_sym and not entry.is_file():
                continue
            if broken_sym:
                size = 0
                broken_requires: List[Dict[str, Any]] = []
            else:
                try:
                    size = entry.stat().st_size
                except OSError:
                    size = 0
                broken_requires = []
                if state == "enabled" and not is_sym and size <= max_source_bytes:
                    try:
                        with entry.open("rb") as stream:
                            raw = stream.read(max_source_bytes + 1)
                    except OSError:
                        raw = b""
                    broken_requires = _diagnose_luau_imports(scripts_dir, raw, max_source_bytes)
            results.append(
                {
                    "name": entry.name,
                    "state": state,
                    "path": str(entry),
                    "size_bytes": size,
                    "over_size_limit": size > max_source_bytes,
                    "is_symlink": is_sym,
                    "broken_symlink": broken_sym,
                    "broken_requires": broken_requires,
                }
            )
    return results


def _is_valid_luau_module_segment(segment: str) -> bool:
    """Matches plugins/luau/src/luau_config.cpp is_valid_module_segment."""
    if not segment or len(segment) > LUAU_MAX_MODULE_SEGMENT_BYTES:
        return False
    if segment.startswith(".") or segment.endswith(".") or ".." in segment:
        return False
    for ch in segment:
        if not (ch.isascii() and (ch.isalnum() or ch in "_-.")):
            return False
    base = segment.split(".", 1)[0].lower()
    if base in WINDOWS_RESERVED_NAMES:
        return False
    return True


def _match_long_bracket_open(text: str, pos: int) -> Optional[Tuple[int, int]]:
    """If text[pos:] begins with `[=*[`, return (eq_count, end_index_after_open)."""
    n = len(text)
    if pos >= n or text[pos] != "[":
        return None
    idx = pos + 1
    while idx < n and text[idx] == "=":
        idx += 1
    if idx < n and text[idx] == "[":
        return (idx - pos - 1, idx + 1)
    return None


def _check_luau_module_syntax_and_safety(raw_bytes: bytes) -> Tuple[List[str], List[str]]:
    """Lightweight zero-dependency Luau syntax and sandbox safety check for scripts/lib/*.luau."""
    syntax_errors: List[str] = []
    safety_warnings: List[str] = []

    if b"\x00" in raw_bytes:
        syntax_errors.append("contains embedded NUL byte")
        return syntax_errors, safety_warnings

    try:
        text = raw_bytes.decode("utf-8")
    except UnicodeDecodeError as exc:
        syntax_errors.append(f"invalid UTF-8 encoding: {exc}")
        return syntax_errors, safety_warnings

    if text.startswith("\ufeff"):
        text = text[1:]

    if not text.strip():
        safety_warnings.append("module is empty")
        return syntax_errors, safety_warnings

    n = len(text)
    i = 0
    line = 1
    stack: List[Tuple[str, int]] = []
    matching_close = {"(": ")", "[": "]", "{": "}"}
    code_chars: List[str] = []
    no_comment_chars: List[str] = []

    while i < n:
        ch = text[i]
        if ch == "\n":
            line += 1
            code_chars.append("\n")
            no_comment_chars.append("\n")
            i += 1
            continue

        # Comments: -- or --[=*[ ... ]=*]
        if ch == "-" and i + 1 < n and text[i + 1] == "-":
            long_open = _match_long_bracket_open(text, i + 2)
            if long_open is not None:
                eq_count, body_start = long_open
                close_tok = "]" + ("=" * eq_count) + "]"
                close_pos = text.find(close_tok, body_start)
                if close_pos == -1:
                    syntax_errors.append(f"unterminated long comment starting at line {line}")
                    break
                segment = text[i : close_pos + len(close_tok)]
                line += segment.count("\n")
                code_chars.append(" ")
                no_comment_chars.append(" ")
                i = close_pos + len(close_tok)
                continue
            # Single-line comment
            nl = text.find("\n", i + 2)
            if nl == -1:
                break
            code_chars.append(" ")
            no_comment_chars.append(" ")
            i = nl
            continue

        # Long string literal: [=*[ ... ]=*]
        if ch == "[":
            long_open = _match_long_bracket_open(text, i)
            if long_open is not None:
                eq_count, body_start = long_open
                close_tok = "]" + ("=" * eq_count) + "]"
                close_pos = text.find(close_tok, body_start)
                if close_pos == -1:
                    syntax_errors.append(f"unterminated long string starting at line {line}")
                    break
                segment = text[i : close_pos + len(close_tok)]
                line += segment.count("\n")
                code_chars.append(" ")
                no_comment_chars.append(segment)
                i = close_pos + len(close_tok)
                continue

        # Quoted strings: "..." or '...'
        if ch in ('"', "'"):
            quote = ch
            start_line = line
            start_i = i
            i += 1
            closed = False
            while i < n:
                c = text[i]
                if c == "\\":
                    if i + 1 < n:
                        if text[i + 1] == "\n":
                            line += 1
                        i += 2
                        continue
                    i += 1
                    continue
                if c == "\n":
                    syntax_errors.append(f"unterminated string literal at line {start_line}")
                    break
                if c == quote:
                    closed = True
                    i += 1
                    break
                i += 1
            if not closed and not syntax_errors:
                syntax_errors.append(f"unterminated string literal at line {start_line}")
            code_chars.append(" ")
            no_comment_chars.append(text[start_i:i])
            continue

        # Luau interpolated strings: `...{expr}...`
        if ch == "`":
            start_line = line
            start_i = i
            i += 1
            interp_depth = 0
            closed = False
            while i < n:
                c = text[i]
                if c == "\n":
                    line += 1
                if c == "\\":
                    if i + 1 < n:
                        if text[i + 1] == "\n":
                            line += 1
                        i += 2
                        continue
                    i += 1
                    continue
                if interp_depth == 0:
                    if c == "`":
                        closed = True
                        i += 1
                        break
                    if c == "{":
                        interp_depth = 1
                else:
                    if c == "{":
                        interp_depth += 1
                    elif c == "}":
                        interp_depth -= 1
                i += 1
            if not closed:
                syntax_errors.append(f"unterminated interpolated string starting at line {start_line}")
            code_chars.append(" ")
            no_comment_chars.append(text[start_i:i])
            continue

        # Delimiter balance
        if ch in matching_close:
            stack.append((ch, line))
        elif ch in (")", "]", "}"):
            if not stack:
                syntax_errors.append(f"unmatched '{ch}' at line {line}")
            else:
                open_ch, open_line = stack.pop()
                if matching_close[open_ch] != ch:
                    syntax_errors.append(
                        f"mismatched delimiter '{open_ch}' (line {open_line}) closed by '{ch}' (line {line})"
                    )

        code_chars.append(ch)
        no_comment_chars.append(ch)
        i += 1

    if stack and not syntax_errors:
        open_ch, open_line = stack[-1]
        syntax_errors.append(f"unclosed '{open_ch}' opened at line {open_line}")

    code_only = "".join(code_chars)
    no_comments = "".join(no_comment_chars)

    if not re.search(r"\breturn\b", code_only):
        safety_warnings.append("module has no 'return' statement; require() expects a returned value")

    for req_match in re.finditer(r"""\brequire\s*\(\s*["']([^"']+)["']\s*\)""", no_comments):
        target = req_match.group(1)
        if (
            ".." in target
            or "\\" in target
            or ":" in target
            or target.startswith("/")
            or target.endswith("/")
        ):
            safety_warnings.append(
                f"unsafe require('{target}') target will be rejected by vise-luau module sandbox"
            )

    forbidden_hits = sorted(
        set(re.findall(r"\b(?:io\.[A-Za-z_][A-Za-z0-9_]*|os\.execute|loadstring|dofile|loadfile)\b", code_only))
    )
    if forbidden_hits:
        safety_warnings.append(
            f"uses sandbox-restricted Lua API(s): {', '.join(forbidden_hits)}"
        )

    return syntax_errors, safety_warnings


def _scan_lib_modules(
    scripts_dir: Path, max_source_bytes: int
) -> Tuple[Dict[str, Any], List[Dict[str, Any]]]:
    """Scan scripts/lib/**/*.luau shared modules for count, size, path safety, and syntax."""
    lib_dir = scripts_dir / "lib"
    is_lib_symlink = lib_dir.is_symlink()
    exists = lib_dir.exists() or is_lib_symlink
    lib_info: Dict[str, Any] = {
        "path": str(lib_dir),
        "exists": exists and lib_dir.is_dir() and not is_lib_symlink,
        "is_symlink": is_lib_symlink,
        "count": 0,
        "max_source_bytes": max_source_bytes,
    }
    if not lib_info["exists"]:
        return lib_info, []

    modules: List[Dict[str, Any]] = []

    def _walk(current: Path, rel_parts: List[str]) -> None:
        try:
            entries = sorted(current.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            return
        for entry in entries:
            entry_is_symlink = entry.is_symlink()
            if entry.is_dir() and not entry_is_symlink:
                _walk(entry, rel_parts + [entry.name])
                continue
            if entry.suffix.lower() != ".luau":
                continue
            if not entry_is_symlink and not entry.is_file():
                continue

            rel_posix = "/".join(rel_parts + [entry.name])
            stem_parts = rel_parts + [entry.stem]
            module_name = "/".join(stem_parts)

            path_valid = True
            path_error: Optional[str] = None
            if len(module_name.encode("utf-8", errors="replace")) > LUAU_MAX_MODULE_NAME_BYTES:
                path_valid = False
                path_error = f"module name '{module_name}' exceeds {LUAU_MAX_MODULE_NAME_BYTES}-byte limit"
            elif len(stem_parts) > LUAU_MAX_MODULE_DEPTH:
                path_valid = False
                path_error = f"module nesting depth ({len(stem_parts)}) exceeds limit of {LUAU_MAX_MODULE_DEPTH}"
            else:
                for seg in stem_parts:
                    if not _is_valid_luau_module_segment(seg):
                        path_valid = False
                        path_error = f"invalid module path segment '{seg}'"
                        break

            size_bytes = 0
            syntax_errors: List[str] = []
            safety_warnings: List[str] = []
            if entry_is_symlink:
                safety_warnings.append("symlink rejected by vise-luau require() sandbox")
            else:
                try:
                    size_bytes = entry.stat().st_size
                    if size_bytes <= max_source_bytes:
                        with entry.open("rb") as stream:
                            raw = stream.read(max_source_bytes + 1)
                        size_bytes = len(raw)
                        if size_bytes <= max_source_bytes:
                            syntax_errors, safety_warnings = _check_luau_module_syntax_and_safety(raw)
                except OSError as exc:
                    syntax_errors.append(f"failed to read module: {exc}")

            modules.append(
                {
                    "name": entry.name,
                    "module_name": module_name,
                    "rel_path": rel_posix,
                    "path": str(entry),
                    "size_bytes": size_bytes,
                    "max_source_bytes": max_source_bytes,
                    "over_size_limit": size_bytes > max_source_bytes,
                    "is_symlink": entry_is_symlink,
                    "path_valid": path_valid,
                    "path_error": path_error,
                    "syntax_ok": not syntax_errors if size_bytes <= max_source_bytes else None,
                    "syntax_errors": syntax_errors,
                    "safety_warnings": safety_warnings,
                }
            )

    _walk(lib_dir, [])
    lib_info["count"] = len(modules)
    return lib_info, modules


def cmd_doctor(args: argparse.Namespace) -> int:
    raw_target = _extract_runner_dir_arg(args)
    target_dir, requested_dir, redirected, runner_exes = resolve_runner_dir(raw_target)

    platform = detect_platform(args.platform, target_dir)
    checks: List[Dict[str, Any]] = []

    def add_check(
        check_id: str,
        status: str,
        message: str,
        fix: Optional[str] = None,
        path: Optional[str] = None,
    ) -> None:
        item: Dict[str, Any] = {
            "id": check_id,
            "status": status,
            "severity": status,
            "message": message,
        }
        if path:
            item["path"] = path
        if fix:
            item["fix"] = fix
        checks.append(item)

    # 0. Runner folder & executable detection
    if redirected:
        add_check(
            "runner.redirect",
            "ok",
            f"Auto-redirected '{requested_dir}' -> '{target_dir}' (runner exe in subfolder)",
        )
    if runner_exes:
        add_check(
            "runner.executable",
            "ok",
            f"Runner executable detected: {', '.join(runner_exes)}",
        )
    else:
        add_check(
            "runner.executable",
            "ok",
            "No known runner executable found in target directory (isolated/staged folder)",
        )

    pengvin_ctx = _detect_pengvin_context(target_dir, runner_exes, platform)
    if pengvin_ctx is not None:
        if pengvin_ctx["mode"] == "proton" and platform == "linux":
            add_check(
                "runner.pengvin",
                "warn",
                (
                    f"PengVIn Proton/Wine runner ({pengvin_ctx['binary']}) detected, "
                    "but Linux LD_PRELOAD mode was selected"
                ),
                (
                    "Install VISE-Runner-Bundle-*-windows-x64.zip with '--platform windows' "
                    f"and launch via: {pengvin_ctx['launch_hint']}"
                ),
            )
        elif pengvin_ctx["mode"] == "native" and platform == "windows":
            add_check(
                "runner.pengvin",
                "warn",
                (
                    f"PengVIn native Linux ELF runner ({pengvin_ctx['binary']}) detected, "
                    "but Windows DLL mode was selected"
                ),
                (
                    "Install VISE-Linux-Runner-Bundle-*-linux-x64.tar.gz with '--platform linux' "
                    f"and launch via: {pengvin_ctx['launch_hint']}"
                ),
            )
        elif pengvin_ctx["mode"] == "proton":
            detail = (
                "run.sh includes xinput1_4 override"
                if pengvin_ctx["run_sh_has_xinput_override"]
                else f"launch with: {pengvin_ctx['launch_hint']}"
            )
            add_check(
                "runner.pengvin",
                "ok",
                f"PengVIn (Proton/Wine) runner detected ({pengvin_ctx['binary']}; {detail})",
            )
        else:
            add_check(
                "runner.pengvin",
                "ok",
                f"PengVIn (native Linux) runner detected ({pengvin_ctx['binary']}; launch with: {pengvin_ctx['launch_hint']})",
            )

    # 1. Core runtime binaries & VISE proxy state
    runtime_binaries: Dict[str, Any] = {}
    proxy_state = "n/a"
    if platform == "windows":
        proxy_path = target_dir / "xinput1_4.dll"
        proxy_off_path = target_dir / "xinput1_4.dll.off"
        if proxy_path.is_file():
            proxy_state = "active"
            pinfo = inspect_binary_file(proxy_path)
            runtime_binaries["xinput1_4.dll"] = {
                "exists": True,
                "disabled": False,
                "state": "active",
                "format": pinfo.format,
                "valid": pinfo.valid,
                "error": pinfo.error,
            }
            if pinfo.valid and pinfo.format == "PE64":
                add_check("core.xinput_proxy", "ok", "xinput1_4.dll active (valid PE64 x86_64)")
            else:
                add_check(
                    "core.xinput_proxy",
                    "error",
                    f"xinput1_4.dll invalid: {pinfo.error or pinfo.format}",
                    "Reinstall VISE Windows runner bundle via 'vise-manage install'.",
                )
            if proxy_off_path.is_file():
                add_check(
                    "core.xinput_proxy_conflict",
                    "warn",
                    "Both xinput1_4.dll and xinput1_4.dll.off exist in the runner directory",
                    "Remove the stale copy so 'vise-manage toggle' can switch cleanly.",
                )
        elif proxy_off_path.is_file():
            proxy_state = "disabled"
            pinfo = inspect_binary_file(proxy_off_path)
            runtime_binaries["xinput1_4.dll"] = {
                "exists": False,
                "disabled": True,
                "state": "disabled",
                "off_path": str(proxy_off_path),
                "format": pinfo.format,
                "valid": pinfo.valid,
                "error": pinfo.error,
            }
            if pinfo.valid and pinfo.format == "PE64":
                add_check(
                    "core.xinput_proxy",
                    "warn",
                    "VISE proxy is disabled (xinput1_4.dll.off present; valid PE64 x86_64)",
                    f"Run 'vise-manage toggle \"{target_dir}\" --on' to re-enable VISE.",
                )
            else:
                add_check(
                    "core.xinput_proxy",
                    "error",
                    f"xinput1_4.dll.off invalid: {pinfo.error or pinfo.format}",
                    "Reinstall VISE Windows runner bundle via 'vise-manage install'.",
                )
        else:
            proxy_state = "missing"
            runtime_binaries["xinput1_4.dll"] = {
                "exists": False,
                "disabled": False,
                "state": "missing",
            }
            add_check(
                "core.xinput_proxy",
                "error",
                "Missing xinput1_4.dll proxy loader",
                "Install VISE Windows runner bundle via 'vise-manage install --target <runner_dir>'.",
            )

        core_path = target_dir / "vise_core.dll"
        if core_path.is_file():
            cinfo = inspect_binary_file(core_path)
            runtime_binaries["vise_core.dll"] = {
                "exists": True,
                "format": cinfo.format,
                "valid": cinfo.valid,
                "exports_bootstrap": cinfo.exports_vise_core_bootstrap,
                "error": cinfo.error,
            }
            if cinfo.valid and cinfo.format == "PE64" and cinfo.exports_vise_core_bootstrap:
                add_check(
                    "core.runtime",
                    "ok",
                    "vise_core.dll present (valid PE64 x86_64, exports vise_core_bootstrap)",
                )
            elif cinfo.valid and cinfo.format == "PE64":
                add_check(
                    "core.runtime",
                    "warn",
                    "vise_core.dll is valid PE64 but missing vise_core_bootstrap export",
                    "Reinstall vise_core.dll from an official VISE build.",
                )
            else:
                add_check(
                    "core.runtime",
                    "error",
                    f"vise_core.dll invalid: {cinfo.error or cinfo.format}",
                    "Reinstall VISE Windows runner bundle via 'vise-manage install'.",
                )
        else:
            runtime_binaries["vise_core.dll"] = {"exists": False}
            add_check(
                "core.runtime",
                "error",
                "Missing vise_core.dll core runtime",
                "Install VISE Windows runner bundle via 'vise-manage install --target <runner_dir>'.",
            )
    else:
        core_path = target_dir / "libvise_core.so"
        if core_path.is_file():
            cinfo = inspect_binary_file(core_path)
            runtime_binaries["libvise_core.so"] = {
                "exists": True,
                "format": cinfo.format,
                "valid": cinfo.valid,
                "exports_bootstrap": cinfo.exports_vise_core_bootstrap,
                "error": cinfo.error,
            }
            if cinfo.valid and cinfo.format == "ELF64":
                add_check(
                    "core.runtime",
                    "ok",
                    "libvise_core.so present (valid ELF64 x86_64 shared object)",
                )
            else:
                add_check(
                    "core.runtime",
                    "error",
                    f"libvise_core.so invalid: {cinfo.error or cinfo.format}",
                    "Reinstall VISE Linux runner bundle via 'vise-manage install --platform linux'.",
                )
        else:
            runtime_binaries["libvise_core.so"] = {"exists": False}
            add_check(
                "core.runtime",
                "error",
                "Missing libvise_core.so Linux LD_PRELOAD runtime",
                "Install VISE Linux runner bundle via 'vise-manage install --platform linux --target <runner_dir>'.",
            )

    # 1b. Bundle metadata manifest (vise-bundle.json)
    bundle_info = _validate_bundle_manifest_json(target_dir / "vise-bundle.json")
    if bundle_info["present"]:
        if bundle_info["valid"]:
            add_check(
                "bundle.manifest",
                "ok",
                (
                    f"vise-bundle.json valid (version={bundle_info['version']}, "
                    f"target_build={bundle_info['target_build']}, abi={bundle_info['abi']})"
                ),
            )
        else:
            add_check(
                "bundle.manifest",
                "warn",
                f"vise-bundle.json invalid: {bundle_info['error']}",
                "Reinstall VISE from an official release bundle to refresh vise-bundle.json.",
            )

    # 2. vise.ini
    ini_path = target_dir / "vise.ini"
    cfg_result = load_vise_ini(ini_path)
    if not cfg_result.file_found:
        add_check(
            "config.vise_ini",
            "ok",
            "vise.ini not present (runtime will use built-in defaults; enable_overlay=true)",
            path=str(ini_path),
        )
    elif cfg_result.ok:
        add_check(
            "config.vise_ini",
            "ok",
            (
                f"vise.ini valid (tick_hz={cfg_result.config['tick_hz']}, "
                f"log_level={cfg_result.config['log_level']}, "
                f"enable_luau_watch={str(cfg_result.config['enable_luau_watch']).lower()}, "
                f"enable_plugin_watch={str(cfg_result.config['enable_plugin_watch']).lower()}, "
                f"enable_overlay={str(cfg_result.config['enable_overlay']).lower()})"
            ),
            path=str(ini_path),
        )
        if any(k in cfg_result.explicit_keys for k in LUAU_LIMIT_BOUNDS):
            add_check(
                "config.luau_limits",
                "ok",
                (
                    f"Luau limits valid (max_scripts={cfg_result.config['max_scripts']}, "
                    f"max_source_bytes={cfg_result.config['max_source_bytes']}, "
                    f"max_storage_bytes={cfg_result.config['max_storage_bytes']})"
                ),
                path=str(ini_path),
            )
        if cfg_result.config["enable_overlay"]:
            add_check(
                "config.overlay_opt_in",
                "ok",
                "Core overlay enabled (enable_overlay=true)",
                path=str(ini_path),
            )
        if cfg_result.config["stop_game_watchdog"]:
            add_check(
                "config.game_watchdog_stopped",
                "warn",
                "stop_game_watchdog=true in vise.ini: the game no longer ends itself after 30 s "
                "without progress, so a real hang lasts until the game is closed",
                "Set stop_game_watchdog = false when you are not debugging a plugin.",
            )
    else:
        if cfg_result.error_details:
            for detail in cfg_result.error_details:
                add_check(
                    "config.vise_ini",
                    "error",
                    f"vise.ini error: {detail['message']}",
                    detail["fix"],
                    path=str(ini_path),
                )
        else:
            for err in cfg_result.errors:
                add_check(
                    "config.vise_ini",
                    "error",
                    f"vise.ini error: {err}",
                    "Fix the invalid line in vise.ini or run 'vise-manage install --force-config'.",
                    path=str(ini_path),
                )

    for dup in cfg_result.duplicate_keys:
        add_check(
            f"config.vise_ini.duplicate_key.{dup['key']}",
            "warn",
            (
                f"vise.ini duplicate key '{dup['key']}' on line {dup['line']} "
                f"(overrides line {dup['first_line']}: '{dup['first_value']}' -> '{dup['value']}')"
            ),
            f"Remove the duplicate '{dup['key']}' entry in vise.ini and keep a single definition.",
            path=str(ini_path),
        )

    for ignored in cfg_result.ignored_luau_keys:
        if ignored["core_key"]:
            fix = f"Move '{ignored['key']}' under [vise]; [luau] only takes {', '.join(LUAU_LIMIT_BOUNDS)}."
        elif ignored["suggestion"]:
            fix = f"Replace '{ignored['key']}' with '{ignored['suggestion']}' under [luau]."
        else:
            fix = f"Remove '{ignored['key']}'; [luau] only takes {', '.join(LUAU_LIMIT_BOUNDS)}."
        add_check(
            f"config.vise_ini.ignored_luau_key.{ignored['key']}",
            "warn",
            f"vise.ini key '{ignored['key']}' on line {ignored['line']} is under [luau], so VISE ignores it",
            fix,
            path=str(ini_path),
        )

    for clamped in cfg_result.clamped_limits:
        key = clamped["key"]
        is_text_label_limit = key in TEXT_LABEL_LIMIT_BOUNDS
        check = "text_label_limit_clamped" if is_text_label_limit else "luau_limit_clamped"
        component = "VISE core" if is_text_label_limit else "vise-luau"
        add_check(
            f"config.{check}.{key}",
            "warn",
            (
                f"vise.ini {clamped['key']}={clamped['configured']} is outside "
                f"[{clamped['min']}, {clamped['max']}] and will be clamped to "
                f"{clamped['clamped']} by {component}"
            ),
            f"Set {clamped['key']} in vise.ini to an integer in [{clamped['min']}, {clamped['max']}].",
            path=str(ini_path),
        )

    cfg = cfg_result.config
    profiles_dir = target_dir / cfg["profiles_dir"]
    plugins_dir = target_dir / cfg["plugins_dir"]
    scripts_dir = target_dir / cfg["scripts_dir"]

    # 3. Profiles integrity
    profile_path = profiles_dir / "1.0.2.1.json"
    natives_path = profiles_dir / "natives.1.0.2.1.json"
    prof_ok, prof_data, prof_err = _validate_profile_json(profile_path)
    nat_ok, nat_data, nat_err = _validate_natives_json(natives_path)

    if prof_ok:
        hook_rva = prof_data["hooks"]["script_tick"]["rva"]
        add_check(
            "profiles.build",
            "ok",
            f"profiles/1.0.2.1.json valid (exe={prof_data['executable']}, script_tick={hook_rva})",
        )
    else:
        add_check(
            "profiles.build",
            "error",
            prof_err or "Invalid profiles/1.0.2.1.json",
            "Reinstall profiles/1.0.2.1.json via 'vise-manage install'.",
        )

    if profile_path.is_file():
        try:
            parsed_profile = json.loads(profile_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            parsed_profile = None
        if isinstance(parsed_profile, dict):
            hooks = parsed_profile.get("hooks")
            script_context = hooks.get("script_context") if isinstance(hooks, dict) else None
            has_script_context = isinstance(script_context, dict) and (
                bool(script_context.get("rva"))
                or (isinstance(script_context.get("locate"), list) and len(script_context["locate"]) > 0)
            )
            if has_script_context:
                add_check(
                    "profiles.script_context",
                    "ok",
                    "profiles/1.0.2.1.json includes hooks.script_context",
                )
            else:
                add_check(
                    "profiles.script_context",
                    "warn",
                    (
                        "profiles/1.0.2.1.json is missing hooks.script_context "
                        "(profile looks like a pre-v0.3.1 release)"
                    ),
                    "Re-run Install-VISE.cmd to install the v0.3.1 script-context crash guard.",
                )

    if nat_ok:
        nat_count = nat_data["count"]
        add_check(
            "profiles.natives",
            "ok",
            f"profiles/natives.1.0.2.1.json valid ({nat_count:,} native entries)",
        )
        if nat_count < 1000:
            add_check(
                "profiles.natives_count",
                "warn",
                f"profiles/natives.1.0.2.1.json contains only {nat_count} entries (expected ~6,829)",
                "Update profiles/natives.1.0.2.1.json from the latest VISE release.",
            )
    else:
        add_check(
            "profiles.natives",
            "error",
            nat_err or "Invalid profiles/natives.1.0.2.1.json",
            "Reinstall profiles/natives.1.0.2.1.json via 'vise-manage install'.",
        )

    # 4. Plugins inventory, conflict/layout & PE64/ELF64 + vise_plugin_init checks
    plugins = _scan_plugins(plugins_dir)
    plugins_layout = _inspect_plugins_layout(plugins_dir)
    expected_format = "PE64" if platform == "windows" else "ELF64"
    expected_ext = ".asi" if platform == "windows" else ".so"
    enabled_plugins = [p for p in plugins if p["state"] == "enabled"]
    disabled_plugins = [p for p in plugins if p["state"] == "disabled"]
    has_enabled_luau_plugin = False

    if not plugins_dir.is_dir():
        add_check(
            "plugins.dir",
            "warn",
            f"Plugins directory '{cfg['plugins_dir']}' does not exist",
            f"Create '{plugins_dir}' or run 'vise-manage install'.",
            path=str(plugins_dir),
        )
    else:
        for bsym in plugins_layout["broken_symlinks"]:
            if bsym["state"] == "enabled":
                add_check(
                    f"plugins.broken_symlink.{bsym['name']}",
                    "error",
                    f"Broken symlink in plugins/: '{bsym['name']}' -> '{bsym['target']}'",
                    f"Remove the broken symlink '{bsym['path']}' or point it to a valid {expected_ext} plugin binary.",
                    path=bsym["path"],
                )
            else:
                add_check(
                    f"plugins.broken_symlink.disabled.{bsym['name']}",
                    "warn",
                    f"Broken symlink in plugins/.disabled/: '{bsym['name']}' -> '{bsym['target']}'",
                    f"Remove the stale broken symlink '{bsym['path']}'.",
                    path=bsym["path"],
                )

        for conflict in plugins_layout["basename_conflicts"]:
            add_check(
                f"plugins.conflict.basename.{conflict['stem']}",
                conflict["severity"],
                (
                    f"Colliding plugin basenames in plugins/ for '{conflict['stem']}': "
                    + ", ".join(conflict["names"])
                ),
                (
                    f"Remove or disable duplicate plugin binaries so only one '{conflict['stem']}' "
                    "plugin remains active in plugins/."
                ),
                path=str(plugins_dir),
            )

        for ed_conflict in plugins_layout["enabled_disabled_conflicts"]:
            add_check(
                f"plugins.conflict.enabled_disabled.{ed_conflict['name'].lower()}",
                "warn",
                f"Plugin '{ed_conflict['name']}' exists in both plugins/ and plugins/.disabled/",
                f"Remove the stale copy '{ed_conflict['disabled_path']}' so 'vise-manage plugins enable/disable' works cleanly.",
                path=ed_conflict["disabled_path"],
            )

        for p in enabled_plugins:
            if p["exports_vise_luau_watch"]:
                has_enabled_luau_plugin = True
            if p["size_bytes"] == 0:
                add_check(
                    f"plugins.zero_byte.{p['name']}",
                    "error",
                    f"Plugin '{p['name']}' is a 0-byte empty binary",
                    f"Remove the empty file or reinstall '{p['name']}' from a valid VISE/mod build.",
                    path=p["path"],
                )
            elif not p["name"].lower().endswith(expected_ext):
                add_check(
                    f"plugin.{p['name']}",
                    "warn",
                    f"Plugin '{p['name']}' does not match {platform} extension '{expected_ext}'",
                    f"Disable or replace with a {platform} ({expected_ext}) build.",
                    path=p["path"],
                )
            elif not p["valid_binary"] or p["format"] != expected_format:
                add_check(
                    f"plugin.{p['name']}",
                    "error",
                    f"Plugin '{p['name']}' is not a valid {expected_format} binary ({p['binary_error'] or p['format']})",
                    f"Rebuild or disable with 'vise-manage plugins disable {p['name']} --target {target_dir}'.",
                    path=p["path"],
                )
            elif p["exports_vise_plugin_init"]:
                add_check(
                    f"plugin.{p['name']}",
                    "ok",
                    f"Plugin '{p['name']}' valid ({p['format']} {p['arch']}, exports vise_plugin_init)",
                    path=p["path"],
                )
            elif p["exports_shvi_plugin_load"]:
                add_check(
                    f"plugin.{p['name']}",
                    "ok",
                    f"Plugin '{p['name']}' valid ({p['format']} {p['arch']}, ScriptHook-VI compat: exports shvi_plugin_load)",
                    path=p["path"],
                )
            elif p["imports_vicehook_dll"]:
                add_check(
                    f"plugin.{p['name']}",
                    "ok",
                    f"Plugin '{p['name']}' valid ({p['format']} {p['arch']}, ViceHook compat: imports ViceHook.dll)",
                    path=p["path"],
                )
            else:
                add_check(
                    f"plugin.{p['name']}",
                    "warn",
                    f"Plugin '{p['name']}' is valid {expected_format} without 'vise_plugin_init', so VISE keeps it loaded as a plain module but does not call it",
                    f"Nothing to do for a plain ASI. A VISE plugin needs VISE_PLUGIN_ENTRY / vise_plugin_init; disable it with 'vise-manage plugins disable {p['name']} --target {target_dir}'.",
                    path=p["path"],
                )

        for p in disabled_plugins:
            if p["size_bytes"] == 0:
                add_check(
                    f"plugins.zero_byte.disabled.{p['name']}",
                    "warn",
                    f"Disabled plugin '{p['name']}' in plugins/.disabled/ is a 0-byte empty file",
                    f"Remove the empty file '{p['path']}' so it is not accidentally re-enabled.",
                    path=p["path"],
                )

        if not enabled_plugins:
            add_check(
                "plugins.inventory",
                "ok",
                f"No active plugins installed ({len(disabled_plugins)} disabled)",
                path=str(plugins_dir),
            )

    # 4b. Windows ViceHook compatibility bridge (ViceHook.dll) presence & integrity
    if platform == "windows":
        vh_candidates = (
            target_dir / "ViceHook.dll",
            target_dir / "vicehook.dll",
            target_dir / "compat" / "ViceHook.dll",
            target_dir / "compat" / "vicehook.dll",
            plugins_dir / "ViceHook.dll",
            plugins_dir / "vicehook.dll",
        )
        vh_path = next((cand for cand in vh_candidates if cand.is_file()), None)
        vh_importing_plugins = _vicehook_importers(plugins_dir)
        ext_vh_path = _find_external_mods_vicehook(target_dir)
        if vh_path is not None:
            vh_info = inspect_binary_file(vh_path)
            runtime_binaries["ViceHook.dll"] = {
                "exists": True,
                "path": str(vh_path),
                "format": vh_info.format,
                "valid": vh_info.valid,
                "exports_vicehook_api": vh_info.exports_vicehook_bridge,
                "exports_vise_compat_bind": vh_info.exports_vise_vicehook_bind,
                "error": vh_info.error,
            }
            if not vh_info.valid or vh_info.format != "PE64":
                add_check(
                    "compat.vicehook",
                    "error",
                    f"ViceHook.dll invalid: {vh_info.error or vh_info.format}",
                    "Reinstall VISE Windows runner bundle via 'vise-manage install' or Install-VISE.cmd.",
                    path=str(vh_path),
                )
            elif vh_info.exports_vicehook_bridge and vh_info.exports_vise_vicehook_bind and (
                ext_vh_path is not None and vh_importing_plugins
            ):
                add_check(
                    "compat.vicehook",
                    "warn",
                    _vicehook_conflict_message(vh_importing_plugins),
                    "Disable the conflicting plugins to let the external mods use their ViceHook.dll.",
                    path=str(vh_path),
                )
            elif vh_info.exports_vicehook_bridge and vh_info.exports_vise_vicehook_bind:
                add_check(
                    "compat.vicehook",
                    "ok",
                    "ViceHook.dll present (valid PE64 x86_64, VISE compatibility bridge)",
                    path=str(vh_path),
                )
            elif vh_info.exports_vicehook_bridge:
                add_check(
                    "compat.vicehook",
                    "warn",
                    "ViceHook.dll is valid PE64 but missing vise_compat_vicehook_init export (may be a third-party ViceHook.dll)",
                    "Reinstall VISE's ViceHook.dll via 'vise-manage install' so ViceHook .asi plugins bind to VISE Core.",
                    path=str(vh_path),
                )
            else:
                add_check(
                    "compat.vicehook",
                    "warn",
                    "ViceHook.dll is valid PE64 but missing expected ViceHook exports (scriptRegister, nativeCall, vise_compat_vicehook_init)",
                    "Reinstall ViceHook.dll from an official VISE build.",
                    path=str(vh_path),
                )
        else:
            if ext_vh_path is not None:
                runtime_binaries["ViceHook.dll"] = {
                    "exists": False,
                    "external_mods_path": str(ext_vh_path),
                }
                if vh_importing_plugins:
                    names = ", ".join(vh_importing_plugins)
                    add_check(
                        "compat.vicehook",
                        "warn",
                        (
                            f"{len(vh_importing_plugins)} enabled plugin(s) depend on ViceHook.dll ({names}) "
                            "while an external mods/ViceHook.dll is present without VISE's root ViceHook.dll"
                        ),
                        (
                            "Run 'vise-manage install --target <runner_dir>' to install VISE's ViceHook.dll bridge "
                            "or disable conflicting plugins if the runner loads mods/ViceHook.dll first."
                        ),
                        path=str(ext_vh_path),
                    )
                else:
                    add_check(
                        "compat.vicehook",
                        "ok",
                        "External mods/ViceHook.dll detected; root VISE ViceHook bridge omitted for clean coexistence",
                        path=str(ext_vh_path),
                    )
            else:
                runtime_binaries["ViceHook.dll"] = {"exists": False}
                if vh_importing_plugins:
                    names = ", ".join(vh_importing_plugins)
                    add_check(
                        "compat.vicehook",
                        "warn",
                        f"ViceHook.dll is missing, but {len(vh_importing_plugins)} ViceHook plugin(s) in plugins/ import it ({names})",
                        "Install VISE's ViceHook.dll next to vise_core.dll via 'vise-manage install' or Install-VISE.cmd.",
                        path=str(target_dir / "ViceHook.dll"),
                    )

    # 5. Luau scripts inventory & health checks (using effective limits from vise.ini)
    effective_max_scripts = int(cfg["max_scripts"])
    effective_max_source_bytes = int(cfg["max_source_bytes"])
    effective_directory_limit = max(LUAU_MAX_DIRECTORY_ENTRIES, effective_max_scripts * 4)

    if scripts_dir.is_symlink():
        add_check(
            "scripts.dir_symlink",
            "error",
            f"Scripts directory '{cfg['scripts_dir']}' is a symlink; DirectoryWatch rejects symlinked script directories",
            f"Replace '{scripts_dir}' with a regular directory containing .luau scripts.",
            path=str(scripts_dir),
        )

    scripts = _scan_scripts(scripts_dir, max_source_bytes=effective_max_source_bytes)
    enabled_scripts = [s for s in scripts if s["state"] == "enabled"]
    regular_enabled_scripts = [s for s in enabled_scripts if not s.get("is_symlink")]
    disabled_scripts = [s for s in scripts if s["state"] == "disabled"]

    if enabled_scripts:
        add_check(
            "scripts.inventory",
            "ok",
            f"Found {len(enabled_scripts)} active Luau script(s), {len(disabled_scripts)} disabled",
            path=str(scripts_dir),
        )
        if not has_enabled_luau_plugin:
            expected_luau = "vise-luau.asi" if platform == "windows" else "libvise-luau.so"
            add_check(
                "scripts.luau_plugin",
                "warn",
                f"Active Luau scripts found, but no enabled Luau plugin ({expected_luau}) exporting vise_luau_watch_directory",
                f"Install or enable {expected_luau} so scripts/*.luau will execute.",
                path=str(plugins_dir),
            )
        if not cfg["enable_luau_watch"]:
            add_check(
                "scripts.luau_watch_disabled",
                "warn",
                "Active Luau scripts found, but enable_luau_watch=false in vise.ini",
                "Set enable_luau_watch = true in vise.ini to run scripts automatically.",
                path=str(ini_path),
            )
        if len(regular_enabled_scripts) > effective_max_scripts:
            add_check(
                "scripts.count_limit",
                "warn",
                f"{len(regular_enabled_scripts)} active Luau scripts exceed the watcher limit of {effective_max_scripts}",
                "Disable unused scripts with 'vise-manage scripts disable <name> --target <runner_dir>' or raise max_scripts in vise.ini.",
                path=str(scripts_dir),
            )
        for s in enabled_scripts:
            if s.get("broken_symlink"):
                add_check(
                    f"script.{s['name']}.symlink",
                    "error",
                    f"Script '{s['name']}' is a broken symlink (rejected by DirectoryWatch)",
                    f"Remove the broken symlink '{s['path']}' or replace it with a regular .luau file.",
                    path=s["path"],
                )
                continue
            if s.get("is_symlink"):
                add_check(
                    f"script.{s['name']}.symlink",
                    "warn",
                    f"Script '{s['name']}' is a symlink; DirectoryWatch skips symlinked .luau scripts",
                    f"Replace the symlink '{s['path']}' with a regular .luau file inside scripts/.",
                    path=s["path"],
                )
            if s["over_size_limit"]:
                add_check(
                    f"script.{s['name']}",
                    "warn",
                    (
                        f"Script '{s['name']}' ({s['size_bytes']} bytes) exceeds configured "
                        f"max_source_bytes ({effective_max_source_bytes} bytes)"
                    ),
                    (
                        f"Trim script size below {effective_max_source_bytes:,} bytes, split shared code into "
                        "scripts/lib/, or raise max_source_bytes in vise.ini."
                    ),
                    path=s["path"],
                )
            broken_reqs = s.get("broken_requires") or []
            if broken_reqs:
                summary_parts = [
                    (f"lib/{r['chain'][-1]}.luau " if r['chain'] else "")
                    + f"line {r['line']}: require('{r['target']}') ({r['reason']})"
                    for r in broken_reqs[:5]
                ]
                extra = f" (+{len(broken_reqs) - 5} more)" if len(broken_reqs) > 5 else ""
                add_check(
                    f"script.{s['name']}.require",
                    "error",
                    (
                        f"Script '{s['name']}' has {len(broken_reqs)} broken require() target(s): "
                        + "; ".join(summary_parts)
                        + extra
                    ),
                    broken_reqs[0]["fix"],
                    path=s["path"],
                )
    else:
        add_check(
            "scripts.inventory",
            "ok",
            f"No active Luau scripts ({len(disabled_scripts)} disabled)",
            path=str(scripts_dir),
        )

    legacy_demos: List[str] = []
    if (scripts_dir / "reminder.luau").is_file():
        legacy_demos.append(f"{cfg['scripts_dir']}/reminder.luau")
    if (plugins_dir / "hello.asi").is_file():
        legacy_demos.append(f"{cfg['plugins_dir']}/hello.asi")
    if legacy_demos:
        add_check(
            "runtime.legacy_demos",
            "warn",
            (
                "Legacy starter demo(s) present: "
                + ", ".join(legacy_demos)
                + ". These can cause periodic log flushing/stutter or unnecessary noise."
            ),
            (
                "Disable them with 'vise-manage scripts disable reminder' / "
                "'vise-manage plugins disable hello', or 'vise-manage toggle', "
                "or move them out of the runner directory."
            ),
        )
    else:
        add_check(
            "runtime.legacy_demos",
            "ok",
            "No legacy starter demos (scripts/reminder.luau, plugins/hello.asi)",
        )

    if scripts_dir.is_dir():
        try:
            direct_script_entries = sum(1 for _ in scripts_dir.iterdir())
        except OSError:
            direct_script_entries = 0
        if direct_script_entries > effective_directory_limit:
            add_check(
                "scripts.directory_limit",
                "warn",
                (
                    f"scripts/ contains {direct_script_entries} direct entries, exceeding "
                    f"DirectoryWatch's directory_limit of {effective_directory_limit}"
                ),
                "Remove or move excess files/subdirectories out of scripts/ so DirectoryWatch can monitor all scripts.",
            )

    # 5a. Shared Luau library modules (scripts/lib/*.luau)
    lib_dir_info, lib_modules = _scan_lib_modules(scripts_dir, effective_max_source_bytes)
    if lib_dir_info["is_symlink"]:
        add_check(
            "scripts.lib_symlink",
            "warn",
            "scripts/lib/ is a symlink; vise-luau rejects symlinked require() module directories",
            "Replace scripts/lib/ with a regular directory containing .luau modules.",
        )
    elif lib_dir_info["exists"]:
        add_check(
            "scripts.lib_modules",
            "ok",
            (
                f"Found {len(lib_modules)} shared Luau module(s) in scripts/lib/ "
                f"(max_source_bytes={effective_max_source_bytes})"
            ),
        )
        for mod in lib_modules:
            mod_id = mod["module_name"]
            if mod["is_symlink"]:
                add_check(
                    f"lib_module.{mod_id}.symlink",
                    "warn",
                    f"Shared module 'scripts/lib/{mod['rel_path']}' is a symlink (rejected by vise-luau)",
                    "Replace the symlink with a regular .luau file inside scripts/lib/.",
                )
            if not mod["path_valid"]:
                add_check(
                    f"lib_module.{mod_id}.path",
                    "warn",
                    f"Shared module 'scripts/lib/{mod['rel_path']}' has invalid require() path: {mod['path_error']}",
                    "Rename the module using ASCII letters, digits, '_', '-', '.' (max depth 4).",
                )
            if mod["over_size_limit"]:
                add_check(
                    f"lib_module.{mod_id}.size",
                    "warn",
                    (
                        f"Shared module 'scripts/lib/{mod['rel_path']}' ({mod['size_bytes']} bytes) "
                        f"exceeds configured max_source_bytes ({effective_max_source_bytes} bytes)"
                    ),
                    (
                        f"Trim module below {effective_max_source_bytes:,} bytes or raise "
                        "max_source_bytes in vise.ini (up to 1048576)."
                    ),
                )
            if mod["syntax_errors"]:
                add_check(
                    f"lib_module.{mod_id}.syntax",
                    "error",
                    (
                        f"Shared module 'scripts/lib/{mod['rel_path']}' syntax/encoding error: "
                        + "; ".join(mod["syntax_errors"])
                    ),
                    f"Fix syntax or UTF-8 encoding errors in 'scripts/lib/{mod['rel_path']}'.",
                )
            for sw in mod["safety_warnings"]:
                if mod["is_symlink"] and "symlink" in sw:
                    continue
                add_check(
                    f"lib_module.{mod_id}.safety",
                    "warn",
                    f"Shared module 'scripts/lib/{mod['rel_path']}' safety warning: {sw}",
                    f"Review 'scripts/lib/{mod['rel_path']}' for sandbox compatibility.",
                )

    # 5b. Install manifest SHA-256 verification (when present)
    manifest_path = _latest_install_record(target_dir, platform)
    manifest_info: Dict[str, Any] = {
        "source": manifest_path.name if manifest_path.is_file() else None,
        "present": manifest_path.is_file(),
        "checked": 0,
        "modified": [],
        "missing": [],
    }
    if manifest_path.is_file():
        try:
            ensure_safe_write_target(target_dir, manifest_path)
            hashes, problems = _manifest_hashes(manifest_path, platform)
        except (OSError, ValueError, RecursionError, CliError) as exc:
            hashes, problems = {}, [str(exc)]
        if problems:
            manifest_info["error"] = "; ".join(problems[:5])
            add_check(
                "manifest.integrity",
                "warn",
                f"{manifest_path.name} is unreadable or malformed: {manifest_info['error']}",
                "Re-run 'vise-manage install' to regenerate the install manifest.",
            )
        if hashes:
            missing_files: List[str] = []
            modified_files: List[str] = []
            for norm_rel, expected_sha in hashes.items():
                try:
                    actual_rel = _install_rel(target_dir, norm_rel)
                    file_path = ensure_safe_write_target(target_dir, target_dir / actual_rel)
                    if not file_path.is_file():
                        missing_files.append(norm_rel)
                    elif sha256_file(file_path) != expected_sha:
                        modified_files.append(norm_rel)
                except (CliError, OSError):
                    modified_files.append(norm_rel)
            manifest_info["checked"] = len(hashes)
            manifest_info["missing"] = missing_files
            manifest_info["modified"] = modified_files
            if missing_files:
                add_check(
                    "manifest.missing",
                    "warn",
                    f"Install manifest reports {len(missing_files)} missing file(s): {', '.join(missing_files)}",
                    "Re-run 'vise-manage install' to restore missing files.",
                )
            if modified_files:
                add_check(
                    "manifest.modified",
                    "warn",
                    f"Install manifest reports {len(modified_files)} modified file(s): {', '.join(modified_files)}",
                    "Verify intentional edits. To restore a file, delete it and re-run 'vise-manage install'.",
                )
            if not problems and not missing_files and not modified_files:
                add_check(
                    "manifest.integrity",
                    "ok",
                    f"Install manifest verified ({len(hashes)} file(s) match SHA-256)",
                )

    # 5c. mods/ Layer 1 loose overrides & mods/stream/ Layer 2 streaming assets
    mods_info = _scan_mods(target_dir)
    if mods_info["exists"]:
        add_check(
            "mods.inventory",
            "ok",
            (
                f"mods/ inventory: {mods_info['layer1_count']} Layer 1 override(s), "
                f"{mods_info['layer2_count']} Layer 2 stream asset(s) "
                f"({mods_info['layer2_rsc8_valid']} RSC8 valid)"
            ),
        )
        if mods_info["layer2_non_rsc8"] > 0:
            bad_names = [a["rel_path"] for a in mods_info["layer2"] if not a["is_rsc8"]][:5]
            extra = (
                f" (+{mods_info['layer2_non_rsc8'] - len(bad_names)} more)"
                if mods_info["layer2_non_rsc8"] > len(bad_names)
                else ""
            )
            add_check(
                "mods.stream_rsc8",
                "warn",
                (
                    f"{mods_info['layer2_non_rsc8']} Layer 2 asset(s) in mods/stream/ lack "
                    f"RSC8 magic (0x38435352): {', '.join(bad_names)}{extra}"
                ),
                "Verify non-RSC8 files in mods/stream/ are valid RAGE9 streaming resources or move loose data into mods/<mount>/.",
            )
        total_long = mods_info["layer1_long_paths"] + mods_info["layer2_long_paths"]
        if total_long > 0:
            add_check(
                "mods.path_length",
                "warn",
                (
                    f"{total_long} mod file(s) exceed RAGE's {VFS_MAX_LOCAL_PATH_BYTES}-byte local path limit "
                    f"(Layer 1={mods_info['layer1_long_paths']}, Layer 2={mods_info['layer2_long_paths']})"
                ),
                "Move the runner folder closer to drive root or shorten mod filenames below 250 UTF-8 bytes.",
            )

    # 5d. Plugin user configs (plugins/vise-mnk.ini & plugins/vise-menu-settings.json, when present)
    plugin_configs = _inspect_plugin_user_configs(plugins_dir)
    mnk_cfg_info = plugin_configs["vise_mnk_ini"]
    if mnk_cfg_info["exists"]:
        if mnk_cfg_info["errors"]:
            for err in mnk_cfg_info["errors"]:
                add_check(
                    "config.vise_mnk_ini",
                    "error",
                    f"plugins/vise-mnk.ini error: {err}",
                    "Fix plugins/vise-mnk.ini or reset it with 'vise-manage mnk --target <runner_dir> --enable'.",
                )
        else:
            vals = mnk_cfg_info["values"]
            add_check(
                "config.vise_mnk_ini",
                "ok",
                (
                    f"plugins/vise-mnk.ini valid (enabled={str(vals['enabled']).lower()}, "
                    f"sens={vals['sensitivity']:.2f}, aim={vals['aim_sens_mult']:.2f}, "
                    f"deadzone={vals['deadzone_comp']:.2f})"
                ),
            )
        for clamped in mnk_cfg_info["clamped"]:
            add_check(
                f"config.vise_mnk_ini.clamped.{clamped['key']}",
                "warn",
                (
                    f"plugins/vise-mnk.ini {clamped['key']}={clamped['configured']} is outside "
                    f"[{clamped['min']:.2f}, {clamped['max']:.2f}] and will be clamped to "
                    f"{clamped['clamped']:.2f}"
                ),
                f"Set {clamped['key']} in plugins/vise-mnk.ini within [{clamped['min']:.2f}, {clamped['max']:.2f}] or via 'vise-manage mnk'.",
            )
        for warn_msg in mnk_cfg_info["warnings"]:
            add_check(
                "config.vise_mnk_ini.warn",
                "warn",
                f"plugins/vise-mnk.ini: {warn_msg}",
                "Remove unknown or malformed lines from plugins/vise-mnk.ini or rewrite it via 'vise-manage mnk'.",
            )

    menu_cfg_info = plugin_configs["vise_menu_settings_json"]
    if menu_cfg_info["exists"]:
        if menu_cfg_info["ok"]:
            add_check(
                "config.vise_menu_settings",
                "ok",
                "plugins/vise-menu-settings.json valid (JSON object)",
            )
        else:
            add_check(
                "config.vise_menu_settings",
                "warn",
                f"plugins/vise-menu-settings.json invalid: {menu_cfg_info['error']}",
                "Back up and remove plugins/vise-menu-settings.json so vise-menu.asi regenerates clean defaults.",
            )

    locales_info = plugin_configs["locales"]
    if locales_info["exists"]:
        if locales_info["invalid"]:
            for bad in locales_info["invalid"]:
                add_check(
                    f"config.vise_menu_locales.{bad['name']}",
                    "warn",
                    f"plugins/locales/{bad['name']} invalid: {bad['error']}",
                    f"Fix the JSON syntax in plugins/locales/{bad['name']} or remove the file.",
                    path=bad["path"],
                )
        elif locales_info["files"]:
            add_check(
                "config.vise_menu_locales",
                "ok",
                f"plugins/locales/ valid ({len(locales_info['files'])} community locale override(s))",
                path=locales_info["path"],
            )

    # 6. vise.log analysis
    log_path = target_dir / "vise.log"
    log_info = parse_vise_log(log_path)
    log_faults = scan_vise_log_runtime_faults(log_path)
    log_info["runtime_faults"] = log_faults
    if not log_info["exists"]:
        add_check(
            "log.presence",
            "ok",
            "No vise.log yet (launch the runner once to capture live runtime diagnostics)",
        )
        add_check(
            "log.runtime_health",
            "ok",
            "No vise.log yet (game not launched yet)",
        )
    else:
        if log_info["matched_image"]:
            mi = log_info["matched_image"]
            add_check(
                "log.matched_image",
                "ok",
                f"Matched {mi['executable']} ({mi['build']}) at base {mi['base']}",
            )
        else:
            add_check(
                "log.matched_image",
                "warn",
                "vise.log has no matched target image (runner may have stayed in WAITING_FOR_IMAGE)",
                "Verify profiles/1.0.2.1.json matches your title build and the runner mapped game_scarlett_master.exe.",
            )

        if log_info["verified_natives"] is not None:
            skipped = log_info["skipped_natives"] or 0
            add_check(
                "log.natives",
                "ok",
                f"Live natives verified: {log_info['verified_natives']} verified, {skipped} skipped",
            )

        hook_st = log_info["script_thread_hook"]
        if hook_st["status"] == "installed":
            add_check(
                "log.script_hook",
                "ok",
                f"Script-thread inline hook installed at {hook_st['address']} (rva={hook_st['rva']}, len={hook_st['patch_len']})",
            )
        elif hook_st["status"] == "skipped":
            add_check(
                "log.script_hook",
                "warn",
                f"Script-thread inline hook skipped ({hook_st['detail']})",
                "Check runner W^X/SELinux settings or conflicting hooks at 0x03DE2550.",
            )

        if log_info["plugin_load_counts"] and log_info["plugin_load_counts"]["failed"] > 0:
            failed_n = log_info["plugin_load_counts"]["failed"]
            add_check(
                "log.plugin_failures",
                "error",
                f"vise.log reports {failed_n} plugin load failure(s)",
                "Check the [ERROR] lines in vise.log and disable or rebuild failing plugins.",
            )

        for w in log_info["warnings"]:
            add_check("log.warn", "warn", f"vise.log:{w['line']}: {w['message']}", w["fix"])
        for e in log_info["errors"]:
            add_check("log.error", "error", f"vise.log:{e['line']}: {e['message']}", e["fix"])

        fault_count = int(log_faults.get("fault_count") or 0)
        if fault_count == 0:
            add_check(
                "log.runtime_health",
                "ok",
                "vise.log tail shows no runtime faults",
            )
        else:
            snippet = log_faults.get("last_snippet") or ""
            add_check(
                "log.runtime_health",
                "warn",
                f"vise.log tail has {fault_count} runtime fault line(s); last: {snippet}",
                "Review recent [ERROR], SEH, fault, exception, or unhandled lines in vise.log.",
            )

    error_count = sum(1 for c in checks if c["status"] == "error")
    warn_count = sum(1 for c in checks if c["status"] == "warn")
    ok_count = sum(1 for c in checks if c["status"] == "ok")
    overall = "unhealthy" if error_count > 0 else ("warnings" if warn_count > 0 else "healthy")

    report = {
        "schema": "vise.doctor.v1",
        "target": str(target_dir),
        "requested_target": str(requested_dir),
        "redirected": redirected,
        "platform": platform,
        "status": overall,
        "summary": {"ok": ok_count, "warnings": warn_count, "errors": error_count},
        "runner": {
            "executables": runner_exes,
            "present": bool(runner_exes),
            "redirected": redirected,
            "pengvin": pengvin_ctx,
        },
        "proxy_state": proxy_state,
        "bundle": bundle_info,
        "runtime_binaries": runtime_binaries,
        "config": {
            "path": str(ini_path),
            "exists": cfg_result.file_found,
            "ok": cfg_result.ok,
            "values": cfg_result.config,
            "errors": cfg_result.errors,
            "duplicate_keys": cfg_result.duplicate_keys,
            "clamped_limits": cfg_result.clamped_limits,
            "ignored_luau_keys": cfg_result.ignored_luau_keys,
        },
        "profiles": {
            "dir": str(profiles_dir),
            "build_profile_ok": prof_ok,
            "build_profile": prof_data if prof_ok else None,
            "natives_catalog_ok": nat_ok,
            "natives_catalog": nat_data if nat_ok else None,
        },
        "plugins": plugins,
        "plugins_layout": plugins_layout,
        "scripts": scripts,
        "lib_dir": lib_dir_info,
        "lib_modules": lib_modules,
        "mods": mods_info,
        "plugin_configs": plugin_configs,
        "manifest": manifest_info,
        "log": log_info,
        "checks": checks,
    }

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"VISE Doctor ({platform}) - {target_dir}")
        print(f"Status: {overall.upper()} ({ok_count} ok, {warn_count} warning(s), {error_count} error(s))")
        print()
        for chk in checks:
            tag = {"ok": "OK  ", "warn": "WARN", "error": "ERR "}[chk["status"]]
            print(f"  [{tag}] {chk['message']}")
            if chk.get("fix"):
                print(f"         Fix: {chk['fix']}")

        if log_info["exists"]:
            print()
            print("Runtime Log Summary (vise.log):")
            if log_info["matched_image"]:
                mi = log_info["matched_image"]
                print(f"  Image Base     : {mi['base']} ({mi['executable']} {mi['build']})")
            if log_info["verified_natives"] is not None:
                print(
                    f"  Verified Native: {log_info['verified_natives']} "
                    f"(skipped={log_info['skipped_natives']}, registered={log_info['total_registered_natives']})"
                )
            if log_info["loaded_plugins"]:
                print(f"  Loaded Plugins : {', '.join(log_info['loaded_plugins'])}")
            hook_st = log_info["script_thread_hook"]
            print(
                f"  Script Hook    : {hook_st['status']}"
                + (f" @ {hook_st['address']}" if hook_st.get("address") else "")
            )
            if log_info["luau_watch"]["status"] != "not_observed":
                lw = log_info["luau_watch"]
                print(f"  Luau Watch     : {lw['status']}" + (f" ({lw['path']})" if lw.get("path") else ""))

    return 1 if error_count > 0 else 0


# ---------------------------------------------------------------------------
# Plugins & Scripts Enable / Disable / List
# ---------------------------------------------------------------------------


def _resolve_managed_dirs(target_dir: Path, key: str, default_subdir: str) -> Tuple[Path, Path]:
    if not target_dir.is_dir():
        raise CliError(f"Target runner directory does not exist: '{target_dir}'")
    cfg = load_vise_ini(target_dir / "vise.ini").config
    rel = cfg.get(key, default_subdir)
    if not is_safe_relative_subdir(rel):
        rel = default_subdir
    active_dir = ensure_within_dir(target_dir, target_dir / rel)
    disabled_dir = active_dir / ".disabled"
    return active_dir, disabled_dir


def _find_item_in_dir(
    directory: Path, validated_name: str, extensions: Sequence[str], kind: str
) -> Path:
    if directory.is_symlink():
        raise CliError(f"Refusing to operate on symlinked {kind} directory: '{directory}'")
    if not directory.is_dir():
        raise CliError(f"Directory does not exist: '{directory}'")

    allowed_exts = tuple(ext.lower() for ext in extensions)

    def _has_allowed_ext(name: str) -> bool:
        low = name.lower()
        return any(low.endswith(ext) for ext in allowed_exts)

    direct = directory / validated_name
    if direct.is_symlink():
        raise CliError(f"Refusing to move symlinked {kind}: '{direct}'")
    if direct.is_file():
        if not _has_allowed_ext(direct.name):
            ext_list = ", ".join(allowed_exts)
            raise CliError(
                f"Refusing to move non-{kind} file '{direct.name}' (expected extension: {ext_list})."
            )
        return ensure_safe_write_target(directory, direct)

    # Case-insensitive exact match or extension-completed match
    candidates: List[Path] = []
    lower_target = validated_name.lower()
    possible_names = {lower_target} if _has_allowed_ext(lower_target) else set()
    if not _has_allowed_ext(lower_target):
        for ext in allowed_exts:
            possible_names.add(lower_target + ext)

    for entry in sorted(directory.iterdir(), key=lambda p: p.name.lower()):
        if entry.name.lower() in possible_names:
            if entry.is_symlink():
                raise CliError(f"Refusing to move symlinked {kind}: '{entry}'")
            if entry.is_file():
                candidates.append(entry)

    if len(candidates) == 1:
        return ensure_safe_write_target(directory, candidates[0])
    if len(candidates) > 1:
        names = ", ".join(c.name for c in candidates)
        raise CliError(
            f"Ambiguous {kind} name '{validated_name}': matches {names}. Specify the full filename."
        )
    raise CliError(f"{kind.capitalize()} '{validated_name}' not found in '{directory}'.")


def _toggle_item(
    src_dir: Path,
    dst_dir: Path,
    raw_name: str,
    extensions: Sequence[str],
    kind: str,
    action_label: str,
    force: bool = False,
) -> Dict[str, str]:
    safe_name = validate_single_filename(raw_name, kind)
    if src_dir.is_symlink():
        raise CliError(f"Refusing to operate on symlinked {kind} directory: '{src_dir}'")
    if dst_dir.is_symlink():
        raise CliError(f"Refusing to operate on symlinked {kind} directory: '{dst_dir}'")
    try:
        src_file = _find_item_in_dir(src_dir, safe_name, extensions, kind)
    except CliError as src_err:
        err_msg = str(src_err)
        if (
            not err_msg.startswith(("Ambiguous ", "Refusing "))
            and dst_dir.is_dir()
            and not dst_dir.is_symlink()
        ):
            try:
                existing_dst = _find_item_in_dir(dst_dir, safe_name, extensions, kind)
            except CliError:
                existing_dst = None
            if existing_dst is not None:
                raise CliError(
                    f"{kind.capitalize()} '{existing_dst.name}' is already {action_label} ('{existing_dst}')."
                ) from None
        raise src_err
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst_file = ensure_safe_write_target(dst_dir, dst_dir / src_file.name)

    if dst_file.exists() and not force:
        raise CliError(
            f"Destination '{dst_file}' already exists. Re-run with --force to replace it."
        )

    shutil.move(str(src_file), str(dst_file))
    return {
        "name": src_file.name,
        "action": action_label,
        "from": str(src_file),
        "to": str(dst_file),
    }


def cmd_plugins(args: argparse.Namespace) -> int:
    target_dir = Path(args.target).resolve()
    plugins_dir, disabled_dir = _resolve_managed_dirs(target_dir, "plugins_dir", "plugins")

    if args.action == "list":
        items = _scan_plugins(plugins_dir)
        payload = {
            "schema": "vise.plugins.v1",
            "target": str(target_dir),
            "plugins_dir": str(plugins_dir),
            "plugins": items,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"VISE Plugins - {plugins_dir}")
            if not items:
                print("  (no plugins found)")
            for p in items:
                state = "ENABLED " if p["state"] == "enabled" else "DISABLED"
                if p["exports_vise_plugin_init"]:
                    abi = "ABI-OK"
                elif p.get("exports_shvi_plugin_load"):
                    abi = "SHVI-COMPAT"
                elif p.get("imports_vicehook_dll"):
                    abi = "VICEHOOK-COMPAT"
                else:
                    abi = "NO-INIT"
                print(
                    f"  [{state}] {p['name']} ({p['format']} {p['arch']}, {abi}, {p['size_bytes']} bytes)"
                )
        return 0

    if not args.name:
        raise CliError(f"'plugins {args.action}' requires a plugin <name>.")

    if args.action == "disable":
        res = _toggle_item(
            plugins_dir,
            disabled_dir,
            args.name,
            (".asi", ".so"),
            "plugin",
            "disabled",
            force=args.force,
        )
    elif args.action == "enable":
        res = _toggle_item(
            disabled_dir,
            plugins_dir,
            args.name,
            (".asi", ".so"),
            "plugin",
            "enabled",
            force=args.force,
        )
    else:
        raise CliError(f"Unknown plugins action '{args.action}'.")

    if args.json:
        print(json.dumps(res, indent=2))
    else:
        print(f"Plugin '{res['name']}' {res['action']}: {res['to']}")
    return 0


def cmd_scripts(args: argparse.Namespace) -> int:
    target_dir = Path(args.target).resolve()
    scripts_dir, disabled_dir = _resolve_managed_dirs(target_dir, "scripts_dir", "scripts")

    if args.action == "list":
        items = _scan_scripts(scripts_dir)
        payload = {
            "schema": "vise.scripts.v1",
            "target": str(target_dir),
            "scripts_dir": str(scripts_dir),
            "scripts": items,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"VISE Luau Scripts - {scripts_dir}")
            if not items:
                print("  (no .luau scripts found)")
            for s in items:
                state = "ENABLED " if s["state"] == "enabled" else "DISABLED"
                warn = " [over the size limit]" if s["over_size_limit"] else ""
                print(f"  [{state}] {s['name']} ({s['size_bytes']} bytes){warn}")
        return 0

    if not args.name:
        raise CliError(f"'scripts {args.action}' requires a script <name>.")

    if args.action == "disable":
        res = _toggle_item(
            scripts_dir,
            disabled_dir,
            args.name,
            (".luau",),
            "script",
            "disabled",
            force=args.force,
        )
    elif args.action == "enable":
        res = _toggle_item(
            disabled_dir,
            scripts_dir,
            args.name,
            (".luau",),
            "script",
            "enabled",
            force=args.force,
        )
    else:
        raise CliError(f"Unknown scripts action '{args.action}'.")

    if args.json:
        print(json.dumps(res, indent=2))
    else:
        print(f"Script '{res['name']}' {res['action']}: {res['to']}")
    return 0


# ---------------------------------------------------------------------------
# Offline Terminal Lookup (1.0.2.1 Binary-Verified Datasets)
# ---------------------------------------------------------------------------

LOOKUP_KINDS = ("all", "native", "vehicle", "weapon", "explosion", "radio", "mod", "protagonist", "landmark")

_LOOKUP_KIND_ORDER: Dict[str, int] = {
    "native": 0,
    "vehicle": 1,
    "weapon": 2,
    "explosion": 3,
    "radio": 4,
    "mod": 5,
    "protagonist": 6,
    "landmark": 7,
}

_KNOWN_NATIVE_ABI_NOTES: Dict[str, str] = {
    "0X895CEAF912BFC7FF": "DEAD write-only queue in 1.0.2.1; use PERSCHAR swap",
    "0X91D0AAF83DCF226A": "Returns RADIANS (not degrees) in 1.0.2.1",
    "0XA7D6A859FDAD2D4A": "Returns RADIANS (not degrees) in 1.0.2.1",
    "0XA0A1CFBB9A79C349": "Always pass scriptResourceId=0 (-1 crashes on bit 30)",
}


def discover_repo_root(repo_arg: Optional[str] = None) -> Path:
    """Resolve the VISE repository root containing profiles/ and docs/re-deep/."""
    if repo_arg:
        repo_path = Path(repo_arg).resolve()
        if not repo_path.is_dir():
            raise CliError(f"Repository path does not exist or is not a directory: '{repo_path}'")
        return repo_path

    candidates = [
        Path(__file__).resolve().parent.parent,
        Path.cwd().resolve(),
    ]
    for cand in candidates:
        if (cand / "profiles" / "natives.1.0.2.1.json").is_file() or (
            cand / "docs" / "re-deep"
        ).is_dir():
            return cand
    return candidates[0]


def _abi_patches_path(root: Path) -> Path:
    source = root / "docs" / "ragetools-pr-patches.json"
    return source if source.is_file() else root / "tools" / source.name


def _normalize_hex_str(raw: str) -> str:
    s = raw.strip().lower()
    if s.startswith("0x"):
        s = s[2:]
    return s.lstrip("0") or "0"


def _parse_hex_query(query: str) -> Optional[str]:
    s = query.strip().lower()
    if s.startswith("0x"):
        body = s[2:]
        if body and all(ch in "0123456789abcdef" for ch in body):
            return body.lstrip("0") or "0"
        return None
    if len(s) in (8, 16) and all(ch in "0123456789abcdef" for ch in s):
        return s.lstrip("0") or "0"
    return None


def _compact_note(text: str, limit: int = 120) -> str:
    clean = " ".join(text.split())
    if len(clean) <= limit:
        return clean
    return clean[: limit - 3].rstrip() + "..."


def _score_lookup_candidate(
    query_low: str,
    query_hex: Optional[str],
    *,
    name: str,
    hashes: Sequence[str],
    exact_ids: Sequence[str] = (),
    primary_fields: Sequence[str] = (),
    secondary_fields: Sequence[str] = (),
) -> Optional[int]:
    """Return a match tier (0=best .. 4=broadest) or None if no match."""
    name_low = name.lower()
    short_name_low = name_low.split("::", 1)[1] if "::" in name_low else name_low

    # Tier 0: Exact match on hash, canonical/short name, or explicit numeric ID
    if query_hex is not None:
        for h in hashes:
            if h and _normalize_hex_str(h) == query_hex:
                return 0
    if query_low == name_low or query_low == short_name_low:
        return 0
    for eid in exact_ids:
        if eid and query_low == eid.lower():
            return 0
    if name_low.startswith("exp_tag_") and query_low == name_low[8:]:
        return 0
    if name_low.startswith("radio_genre_") and query_low == name_low[12:]:
        return 0
    if name_low.startswith("weapon_") and query_low == name_low[7:]:
        return 0

    # Tier 1: Prefix match on name, short name, or stripped enum prefix
    if (
        name_low.startswith(query_low)
        or short_name_low.startswith(query_low)
        or (name_low.startswith("exp_tag_") and name_low[8:].startswith(query_low))
        or (name_low.startswith("radio_genre_") and name_low[12:].startswith(query_low))
        or (name_low.startswith("weapon_") and name_low[7:].startswith(query_low))
    ):
        return 1
    for pf in primary_fields:
        if pf and pf.lower() == query_low:
            return 1

    # Tier 2: Underscore/space token match in name or primary fields
    tokens = [t for t in re.split(r"[^a-z0-9]+", name_low) if t]
    if query_low in tokens:
        return 2
    for pf in primary_fields:
        if not pf:
            continue
        p_low = pf.lower()
        if p_low.startswith(query_low) or query_low in [
            t for t in re.split(r"[^a-z0-9]+", p_low) if t
        ]:
            return 2

    # Tier 3: Substring match in name, hashes, or primary fields
    if query_low in name_low:
        return 3
    if query_hex is not None:
        for h in hashes:
            if h and query_hex in _normalize_hex_str(h):
                return 3
    for pf in primary_fields:
        if pf and query_low in pf.lower():
            return 3

    # Tier 4: Substring match in secondary metadata/notes
    for sf in secondary_fields:
        if sf and query_low in sf.lower():
            return 4

    return None


def _load_json_optional(
    path: Path,
    rel_label: str,
    loaded: List[str],
    missing: List[str],
) -> Optional[Dict[str, Any]]:
    if not path.is_file():
        missing.append(rel_label)
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise CliError(f"Failed to parse dataset '{path}': {exc}") from exc
    if not isinstance(data, dict):
        raise CliError(f"Dataset '{path}' root must be a JSON object.")
    loaded.append(rel_label)
    return data


def perform_lookup(
    query: str,
    *,
    kind: str = "all",
    limit: int = 25,
    repo_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """Search VISE's offline binary-verified 1.0.2.1 datasets."""
    clean_query = query.strip()
    if not clean_query:
        raise CliError("Lookup query must not be empty.")
    if kind not in LOOKUP_KINDS:
        raise CliError(f"Invalid --kind '{kind}'. Expected one of: {', '.join(LOOKUP_KINDS)}.")
    if limit < 1:
        raise CliError("--limit must be a positive integer (>= 1).")

    root = repo_root if repo_root is not None else discover_repo_root()
    q_low = clean_query.lower()
    q_hex = _parse_hex_query(clean_query)

    datasets_loaded: List[str] = []
    datasets_missing: List[str] = []
    scored: List[Tuple[Tuple[int, int, int, str], Dict[str, Any]]] = []
    native_names: List[str] = []

    def add_match(tier: int, entry: Dict[str, Any]) -> None:
        sort_key = (
            tier,
            _LOOKUP_KIND_ORDER.get(str(entry["kind"]), 99),
            len(str(entry["name"])),
            str(entry["name"]).lower(),
        )
        scored.append((sort_key, entry))

    # 1. Natives: profiles/natives.1.0.2.1.json + docs/re-deep/discovered-unnamed-natives.json
    #    (+ optional ABI audit enrichment from docs/ragetools-pr-patches.json)
    if kind in ("all", "native"):
        natives_data = _load_json_optional(
            root / "profiles" / "natives.1.0.2.1.json",
            "profiles/natives.1.0.2.1.json",
            datasets_loaded,
            datasets_missing,
        )
        disc_data = _load_json_optional(
            root / "docs" / "re-deep" / "discovered-unnamed-natives.json",
            "docs/re-deep/discovered-unnamed-natives.json",
            datasets_loaded,
            datasets_missing,
        )
        patches_path = _abi_patches_path(root)
        patches_by_hash: Dict[str, Dict[str, Any]] = {}
        if patches_path.is_file():
            try:
                pdata = json.loads(patches_path.read_text(encoding="utf-8"))
                for patch in pdata.get("patches", []):
                    ph = str(patch.get("hash", "")).strip().upper()
                    if ph:
                        patches_by_hash[ph] = patch
                datasets_loaded.append(patches_path.relative_to(root).as_posix())
            except (OSError, json.JSONDecodeError):
                pass

        disc_by_hash: Dict[str, Dict[str, Any]] = {}
        if disc_data:
            for item in disc_data.get("discoveries", []):
                dh = str(item.get("hash", "")).strip().upper()
                if dh:
                    disc_by_hash[dh] = item

        seen_native_hashes: Dict[str, bool] = {}

        def evaluate_native(
            h_raw: str,
            name: str,
            rva: str,
            source: str,
            disc_item: Optional[Dict[str, Any]],
        ) -> None:
            h_upper = h_raw.upper()
            patch = patches_by_hash.get(h_upper)
            ns = name.split("::", 1)[0] if "::" in name else (
                str(disc_item.get("namespace", "")) if disc_item else ""
            )

            primary: List[str] = [ns, rva]
            secondary: List[str] = []
            notes_parts: List[str] = []

            if rva:
                notes_parts.append(f"RVA {rva}")

            if disc_item:
                prop = str(disc_item.get("proposed_name", "")).strip()
                orig = str(disc_item.get("original_handlers_name", "")).strip()
                prior = str(disc_item.get("prior_vi_name", "")).strip()
                abi_sig = str(disc_item.get("abi_sig", "")).strip()
                conf = str(disc_item.get("confidence", "")).strip()
                if prop and prop != name:
                    primary.append(prop)
                    notes_parts.append(f"proposed={prop}")
                if orig:
                    primary.append(orig)
                if prior and prior != name:
                    secondary.append(prior)
                if abi_sig:
                    notes_parts.append(f"sig={abi_sig}")
                    secondary.append(abi_sig)
                if conf:
                    notes_parts.append(f"discovered:{conf}")
                for ev in disc_item.get("evidence_strings") or []:
                    secondary.append(str(ev))

            if patch:
                vsig = str(patch.get("verified_x64_sig", "")).strip()
                sev = str(patch.get("severity", "")).strip()
                cats = [str(c) for c in (patch.get("categories") or [])]
                if vsig:
                    notes_parts.append(f"x64={vsig}")
                    secondary.append(vsig)
                if sev == "critical_crash_hazard":
                    notes_parts.append("CRASH-HAZARD")
                elif "noop_or_const_stub" in cats:
                    notes_parts.append("NOOP/STUB")
                elif "u64_width_mismatch" in cats:
                    notes_parts.append("u64-arg")
                pnote = str(patch.get("note", "")).strip()
                if pnote:
                    secondary.append(pnote)

            known_note = _KNOWN_NATIVE_ABI_NOTES.get(h_upper)
            if known_note:
                notes_parts.append(known_note)
                secondary.append(known_note)

            tier = _score_lookup_candidate(
                q_low,
                q_hex,
                name=name,
                hashes=[h_raw],
                primary_fields=primary,
                secondary_fields=secondary,
            )
            if tier is None:
                return

            entry: Dict[str, Any] = {
                "kind": "native",
                "name": name,
                "hash": h_raw,
                "id_or_class": ns or "-",
                "rva": rva,
                "abi_notes": "; ".join(notes_parts) if notes_parts else "-",
                "source": source,
            }
            if disc_item:
                entry["discovered_unnamed"] = True
                entry["confidence"] = disc_item.get("confidence")
                if disc_item.get("abi_sig"):
                    entry["abi_sig"] = disc_item["abi_sig"]
                if disc_item.get("proposed_name"):
                    entry["proposed_name"] = disc_item["proposed_name"]
                if disc_item.get("original_handlers_name"):
                    entry["original_handlers_name"] = disc_item["original_handlers_name"]
            if patch:
                if patch.get("verified_x64_sig"):
                    entry["verified_x64_sig"] = patch["verified_x64_sig"]
                if patch.get("severity"):
                    entry["abi_severity"] = patch["severity"]
                if patch.get("categories"):
                    entry["abi_categories"] = list(patch["categories"])
            add_match(tier, entry)

        if natives_data:
            for n in natives_data.get("natives", []):
                h_raw = str(n.get("hash", "")).strip()
                name = str(n.get("name", "")).strip()
                rva = str(n.get("rva", "")).strip()
                if not h_raw or not name:
                    continue
                h_upper = h_raw.upper()
                seen_native_hashes[h_upper] = True
                native_names.append(name)
                disc_item = disc_by_hash.get(h_upper)
                src = (
                    "profiles/natives.1.0.2.1.json+discovered-unnamed-natives.json"
                    if disc_item
                    else "profiles/natives.1.0.2.1.json"
                )
                evaluate_native(h_raw, name, rva, src, disc_item)

        if disc_data:
            for item in disc_data.get("discoveries", []):
                h_raw = str(item.get("hash", "")).strip()
                if not h_raw or h_raw.upper() in seen_native_hashes:
                    continue
                name = str(
                    item.get("proposed_name")
                    or item.get("original_handlers_name")
                    or h_raw
                ).strip()
                rva = str(item.get("rva", "")).strip()
                evaluate_native(
                    h_raw,
                    name,
                    rva,
                    "docs/re-deep/discovered-unnamed-natives.json",
                    item,
                )

    # 2. Vehicles & Landmarks: docs/re-deep/scarlett-1.0.2.1-assets.json
    if kind in ("all", "vehicle", "landmark"):
        assets_data = _load_json_optional(
            root / "docs" / "re-deep" / "scarlett-1.0.2.1-assets.json",
            "docs/re-deep/scarlett-1.0.2.1-assets.json",
            datasets_loaded,
            datasets_missing,
        )
        if assets_data:
            veh_sec = (assets_data.get("vehicles") or {}) if kind in ("all", "vehicle") else {}
            for v in veh_sec.get("catalog", []):
                model = str(v.get("model", "")).strip()
                mm3 = str(v.get("mm3_lo64", "")).strip()
                joaat = str(v.get("joaat32", "")).strip()
                disp = str(v.get("display_name", "")).strip()
                cat = str(v.get("category", "")).strip()
                gxt = str(v.get("gxt_label", "")).strip()
                verified = bool(v.get("binary_verified", False))
                tier = _score_lookup_candidate(
                    q_low,
                    q_hex,
                    name=model,
                    hashes=[mm3, joaat],
                    primary_fields=[disp, cat, gxt],
                )
                if tier is not None:
                    v_tag = "binary-verified" if verified else "catalog"
                    notes = f"{disp} ({v_tag}); MM3_lo64 u64 model hash"
                    if joaat:
                        notes += f"; joaat32={joaat}"
                    add_match(
                        tier,
                        {
                            "kind": "vehicle",
                            "name": model,
                            "hash": mm3,
                            "id_or_class": cat or "-",
                            "display_name": disp,
                            "category": cat,
                            "mm3_lo64": mm3,
                            "joaat32": joaat,
                            "binary_verified": verified,
                            "abi_notes": notes,
                            "source": "docs/re-deep/scarlett-1.0.2.1-assets.json",
                        },
                    )

            for v in veh_sec.get("binary_only_extra_vehicle_hashes", []):
                model = str(v.get("model", "")).strip()
                mm3 = str(v.get("mm3_lo64", "")).strip()
                vnotes = str(v.get("notes", "")).strip()
                tier = _score_lookup_candidate(
                    q_low,
                    q_hex,
                    name=model,
                    hashes=[mm3],
                    secondary_fields=[vnotes],
                )
                if tier is not None:
                    add_match(
                        tier,
                        {
                            "kind": "vehicle",
                            "name": model,
                            "hash": mm3,
                            "id_or_class": "binary_only_extra",
                            "mm3_lo64": mm3,
                            "binary_verified": True,
                            "abi_notes": f"MM3_lo64 u64; {_compact_note(vnotes, 90)}"
                            if vnotes
                            else "MM3_lo64 u64 (binary-only extra)",
                            "source": "docs/re-deep/scarlett-1.0.2.1-assets.json",
                        },
                    )

            # Landmarks included in `all` and `landmark` queries
            if kind in ("all", "landmark"):
                coords_sec = assets_data.get("leonida_map_coordinates") or {}
                for lm in coords_sec.get("binary_verified_coordinates", []):
                    lm_id = str(lm.get("id", "")).strip()
                    region = str(lm.get("region", "")).strip()
                    x = lm.get("x")
                    y = lm.get("y")
                    z = lm.get("z")
                    safe_z = lm.get("safe_teleport_z", z)
                    proof = str(lm.get("proof", "")).strip()
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=lm_id,
                        hashes=[],
                        primary_fields=[region, str(lm.get("kind", ""))],
                        secondary_fields=[proof],
                    )
                    if tier is not None:
                        coord_str = f"({x:.1f}, {y:.1f}, {z:.1f})" if isinstance(x, (int, float)) else "-"
                        add_match(
                            tier,
                            {
                                "kind": "landmark",
                                "name": lm_id,
                                "hash": str(lm.get("rdata_rva", "-")),
                                "id_or_class": region or "leonida",
                                "coords": {"x": x, "y": y, "z": z, "safe_teleport_z": safe_z},
                                "abi_notes": f"pos={coord_str} safe_z={safe_z}",
                                "source": "docs/re-deep/scarlett-1.0.2.1-assets.json",
                            },
                        )

                for anc in coords_sec.get("live_gameplay_reference_anchors", []):
                    aname = str(anc.get("name", "")).strip()
                    x = anc.get("x")
                    y = anc.get("y")
                    z = anc.get("z")
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=aname,
                        hashes=[],
                        primary_fields=["leonida", "anchor"],
                        secondary_fields=[str(anc.get("source", ""))],
                    )
                    if tier is not None:
                        coord_str = f"({x:.2f}, {y:.2f}, {z:.2f})" if isinstance(x, (int, float)) else "-"
                        add_match(
                            tier,
                            {
                                "kind": "landmark",
                                "name": aname,
                                "hash": "-",
                                "id_or_class": "live_anchor",
                                "coords": {"x": x, "y": y, "z": z},
                                "abi_notes": f"live-verified pos={coord_str}",
                                "source": "docs/re-deep/scarlett-1.0.2.1-assets.json",
                            },
                        )

    # 3. Explosions, Radio Genres & Weapons: docs/re-deep/explosions-radio-weapons-1.0.2.1.json
    if kind in ("all", "explosion", "radio", "weapon"):
        erw_data = _load_json_optional(
            root / "docs" / "re-deep" / "explosions-radio-weapons-1.0.2.1.json",
            "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
            datasets_loaded,
            datasets_missing,
        )
        if erw_data:
            if kind in ("all", "explosion"):
                exp_sec = erw_data.get("explosions") or {}
                for tag in exp_sec.get("tags", []):
                    tid = tag.get("id")
                    tname = str(tag.get("name") or f"EXP_TAG_#{tid}").strip()
                    jl = str(tag.get("joaat32_lower", "")).strip()
                    jcs = str(tag.get("joaat32_case_sensitive", "")).strip()
                    status = str(tag.get("status", "")).strip()
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=tname,
                        hashes=[jl, jcs],
                        exact_ids=[str(tid)],
                        primary_fields=["eExplosionTag", status],
                    )
                    if tier is not None:
                        add_match(
                            tier,
                            {
                                "kind": "explosion",
                                "name": tname,
                                "hash": jl or jcs or "-",
                                "id_or_class": f"id={tid}",
                                "id": tid,
                                "joaat32_lower": jl,
                                "joaat32_case_sensitive": jcs,
                                "status": status,
                                "abi_notes": (
                                    f"eExplosionTag={tid} ({status}); "
                                    "FIRE::ADD_EXPLOSION takes 7-cell packed Vec3"
                                ),
                                "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                            },
                        )

            if kind in ("all", "radio"):
                radio_sec = erw_data.get("radio") or {}
                genre_enum = radio_sec.get("radio_genre_enum") or {}
                for g in genre_enum.get("entries", []):
                    idx = g.get("index")
                    gname = str(g.get("name") or f"RadioGenre_{idx}").strip()
                    jl = str(g.get("joaat32_lower", "")).strip()
                    jcs = str(g.get("joaat32_case_sensitive", "")).strip()
                    status = str(g.get("status", "")).strip()
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=gname,
                        hashes=[jl, jcs],
                        exact_ids=[str(idx)],
                        primary_fields=["RadioGenre", status],
                    )
                    if tier is not None:
                        add_match(
                            tier,
                            {
                                "kind": "radio",
                                "name": gname,
                                "hash": jl or jcs or "-",
                                "id_or_class": f"genre[{idx}]",
                                "index": idx,
                                "joaat32_lower": jl,
                                "joaat32_case_sensitive": jcs,
                                "status": status,
                                "abi_notes": f"RadioGenre[{idx}] ({status}); JOAAT32 u32",
                                "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                            },
                        )

                for st in radio_sec.get("binary_verified_station_identifiers", []):
                    sname = str(st.get("name", "")).strip()
                    jl = str(st.get("joaat32_lower", "")).strip()
                    proof = str(st.get("proof", "")).strip()
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=sname,
                        hashes=[jl] if ".." not in jl else [],
                        primary_fields=["radio_station"],
                        secondary_fields=[proof],
                    )
                    if tier is not None:
                        add_match(
                            tier,
                            {
                                "kind": "radio",
                                "name": sname,
                                "hash": jl or "-",
                                "id_or_class": "station_id",
                                "abi_notes": f"JOAAT32 u32; {_compact_note(proof, 90)}",
                                "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                            },
                        )

            if kind in ("all", "weapon"):
                weap_sec = erw_data.get("weapons_and_ammo") or {}
                for w in weap_sec.get("binary_verified_weapon_hashes", []):
                    wname = str(w.get("name", "")).strip()
                    jl = str(w.get("joaat32_lower", "")).strip()
                    fn_rva = str(w.get("example_fn_rva", "")).strip()
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=wname,
                        hashes=[jl],
                        primary_fields=["weapon_hash", fn_rva],
                        secondary_fields=[str(w.get("example_disasm", ""))],
                    )
                    if tier is not None:
                        add_match(
                            tier,
                            {
                                "kind": "weapon",
                                "name": wname,
                                "hash": jl,
                                "id_or_class": "weapon_hash",
                                "joaat32_lower": jl,
                                "abi_notes": f"JOAAT32 u32 weapon hash (verified @ {fn_rva})",
                                "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                            },
                        )

                for wg in weap_sec.get("binary_verified_weapon_groups", []):
                    gname = str(wg.get("name", "")).strip()
                    jl = str(wg.get("joaat32_lower", "")).strip()
                    sw_idx = wg.get("switch_index_0x0049F170")
                    tier = _score_lookup_candidate(
                        q_low,
                        q_hex,
                        name=gname,
                        hashes=[jl],
                        primary_fields=["weapon_group"],
                    )
                    if tier is not None:
                        add_match(
                            tier,
                            {
                                "kind": "weapon",
                                "name": gname,
                                "hash": jl,
                                "id_or_class": "weapon_group",
                                "joaat32_lower": jl,
                                "abi_notes": f"JOAAT32 u32 weapon group (switch_idx={sw_idx})",
                                "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                            },
                        )

                for enum_name, enum_obj in (weap_sec.get("enums") or {}).items():
                    if not isinstance(enum_obj, dict):
                        continue
                    for item in enum_obj.get("entries", []):
                        ename = str(item.get("name", "")).strip()
                        val = item.get("value")
                        ehash = str(
                            item.get("joaat32_lower")
                            or item.get("joaat32_case_sensitive")
                            or ""
                        ).strip()
                        tier = _score_lookup_candidate(
                            q_low,
                            q_hex,
                            name=ename,
                            hashes=[ehash],
                            exact_ids=[str(val)] if val is not None else (),
                            primary_fields=[enum_name],
                        )
                        if tier is not None:
                            add_match(
                                tier,
                                {
                                    "kind": "weapon",
                                    "name": ename,
                                    "hash": ehash or "-",
                                    "id_or_class": f"{enum_name}={val}",
                                    "value": val,
                                    "abi_notes": f"{enum_name} value={val}",
                                    "source": "docs/re-deep/explosions-radio-weapons-1.0.2.1.json",
                                },
                            )

    # 4. Vehicle Mod Slots/Parts & Protagonist PersChar Hashes:
    #    docs/re-deep/player-swap-and-mods-1.0.2.1.json
    if kind in ("all", "mod", "protagonist"):
        pm_data = _load_json_optional(
            root / "docs" / "re-deep" / "player-swap-and-mods-1.0.2.1.json",
            "docs/re-deep/player-swap-and-mods-1.0.2.1.json",
            datasets_loaded,
            datasets_missing,
        )
        if pm_data:
            vm_sec = (pm_data.get("vehicle_mod_system") or {}) if kind in ("all", "mod") else {}
            for slot in vm_sec.get("binary_verified_mod_slots_and_categories", []):
                sname = str(slot.get("name", "")).strip()
                shash = str(slot.get("hash", "")).strip()
                tier = _score_lookup_candidate(
                    q_low,
                    q_hex,
                    name=sname,
                    hashes=[shash],
                    primary_fields=["mod_slot", "vehicle_mod"],
                )
                if tier is not None:
                    add_match(
                        tier,
                        {
                            "kind": "mod",
                            "name": sname,
                            "hash": shash,
                            "id_or_class": "mod_slot",
                            "abi_notes": "Vehicle mod slot/category (JOAAT32 u32; hash-addressed Mod Shop)",
                            "source": "docs/re-deep/player-swap-and-mods-1.0.2.1.json",
                        },
                    )

            for part in vm_sec.get("binary_verified_mod_parts", []):
                pname = str(part.get("name", "")).strip()
                phash = str(part.get("hash", "")).strip()
                pslot = str(part.get("slot", "")).strip()
                proofs = [str(p) for p in (part.get("proof") or [])]
                tier = _score_lookup_candidate(
                    q_low,
                    q_hex,
                    name=pname,
                    hashes=[phash],
                    primary_fields=["mod_part", pslot],
                    secondary_fields=proofs,
                )
                if tier is not None:
                    add_match(
                        tier,
                        {
                            "kind": "mod",
                            "name": pname,
                            "hash": phash,
                            "id_or_class": f"slot:{pslot}" if pslot else "mod_part",
                            "slot": pslot,
                            "abi_notes": f"Vehicle mod shop item (slot={pslot or 'unknown'}, JOAAT32 u32)",
                            "source": "docs/re-deep/player-swap-and-mods-1.0.2.1.json",
                        },
                    )

            ps_sec = pm_data.get("player_swap_and_perschar") or {}
            for prot in ps_sec.get("protagonists", []):
                pname = str(prot.get("name", "")).strip()
                short = str(prot.get("short_name", "")).strip()
                pchash = str(prot.get("perschar_hash", "")).strip()
                short_j = str(prot.get("short_name_joaat32", "")).strip()
                slot_id = str(prot.get("story_slot_id", "")).strip()
                mm3 = str(prot.get("mm3_lo64", "")).strip()
                tier = _score_lookup_candidate(
                    q_low,
                    q_hex,
                    name=pname,
                    hashes=[pchash, short_j, slot_id, mm3],
                    primary_fields=[short, "protagonist", "perschar"],
                )
                if tier is not None:
                    add_match(
                        tier,
                        {
                            "kind": "protagonist",
                            "name": pname,
                            "hash": pchash,
                            "id_or_class": f"perschar ({slot_id})",
                            "short_name": short,
                            "perschar_hash": pchash,
                            "short_name_joaat32": short_j,
                            "story_slot_id": slot_id,
                            "mm3_lo64": mm3,
                            "abi_notes": (
                                f"MM3_lo64={mm3}; swap via _CHANGE_PLAYER_PERSCHAR_ASYNC(hash, 0)"
                            ),
                            "source": "docs/re-deep/player-swap-and-mods-1.0.2.1.json",
                        },
                    )

    if not datasets_loaded:
        raise CliError(
            f"No VISE 1.0.2.1 lookup datasets found under '{root}'. "
            "Run from the VISE repository root or pass --repo <path>."
        )

    scored.sort(key=lambda pair: pair[0])
    total_matches = len(scored)
    results = [item for _, item in scored[:limit]]
    suggestions = _suggest_native_names(clean_query, native_names) if total_matches == 0 else []

    return {
        "schema": "vise.lookup.v1",
        "build": "1.0.2.1",
        "repo_root": str(root),
        "query": clean_query,
        "kind": kind,
        "limit": limit,
        "total_matches": total_matches,
        "returned": len(results),
        "datasets_loaded": datasets_loaded,
        "datasets_missing": datasets_missing,
        "results": results,
        "suggestions": suggestions,
    }


def _suggest_native_names(query: str, native_names: Sequence[str], limit: int = 5) -> List[str]:
    """Closest catalog names for a query that matched nothing, with or without NAMESPACE::."""
    by_lower: Dict[str, str] = {}
    for full in native_names:
        by_lower.setdefault(full.lower(), full)
        by_lower.setdefault(full.split("::", 1)[-1].lower(), full)
    suggestions: List[str] = []
    for close in difflib.get_close_matches(query.lower(), list(by_lower), n=limit * 2, cutoff=0.75):
        full = by_lower[close]
        if full not in suggestions:
            suggestions.append(full)
    return suggestions[:limit]


def _format_lookup_table(payload: Dict[str, Any]) -> str:
    results = payload["results"]
    header = (
        f"VISE Lookup ({payload['build']}) - query='{payload['query']}' "
        f"kind={payload['kind']} ({payload['returned']} of {payload['total_matches']} match(es))"
    )
    if not results:
        if payload.get("suggestions"):
            return header + "\n  No matches found. Did you mean: " + ", ".join(payload["suggestions"]) + "?"
        return header + "\n  No matches found."

    rows: List[Tuple[str, str, str, str, str]] = []
    for item in results:
        rows.append(
            (
                str(item.get("kind", "-")),
                str(item.get("name", "-")),
                str(item.get("hash", "-")),
                str(item.get("id_or_class", "-")),
                _compact_note(str(item.get("abi_notes", "-")), 96),
            )
        )

    cols = ("KIND", "NAME", "HASH", "ID / CLASS", "ABI / NOTES")
    widths = [
        max(len(cols[i]), max(len(r[i]) for r in rows))
        for i in range(4)
    ]
    # Cap overly wide NAME / ID columns so table remains readable in terminals
    widths[1] = min(widths[1], 46)
    widths[3] = min(widths[3], 24)

    def fmt_row(vals: Tuple[str, str, str, str, str]) -> str:
        parts = []
        for idx in range(4):
            cell = vals[idx]
            if len(cell) > widths[idx]:
                cell = cell[: widths[idx] - 3] + "..."
            parts.append(cell.ljust(widths[idx]))
        parts.append(vals[4])
        return "  ".join(parts)

    lines = [
        header,
        "",
        fmt_row(cols),
        "  ".join("-" * w for w in widths) + "  " + ("-" * 11),
    ]
    for r in rows:
        lines.append(fmt_row(r))

    if payload["total_matches"] > payload["returned"]:
        lines.append(
            f"\nShowing top {payload['returned']} of {payload['total_matches']} matches "
            "(pass --limit N to show more)."
        )
    return "\n".join(lines)


def cmd_lookup(args: argparse.Namespace) -> int:
    repo_root = discover_repo_root(args.repo)
    payload = perform_lookup(
        args.query,
        kind=args.kind,
        limit=args.limit,
        repo_root=repo_root,
    )
    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        print(_format_lookup_table(payload))
    return 0


# ---------------------------------------------------------------------------
# validate Subcommand (delegates to scripts/validate-luau-scripts.py)
# ---------------------------------------------------------------------------


def cmd_validate(args: argparse.Namespace) -> int:
    scripts_root = Path(__file__).resolve().parent
    validator = scripts_root / "validate-luau-scripts.py"
    if not validator.is_file():
        msg = (
            f"Luau validator script not found: '{validator}'. "
            "Ensure scripts/validate-luau-scripts.py is present."
        )
        if args.json:
            print(json.dumps({"error": msg}, indent=2))
            return 2
        raise CliError(msg)

    cmd = [sys.executable, "-B", str(validator)]
    if args.paths:
        cmd.extend(args.paths)
    if args.repo:
        repo_root = discover_repo_root(args.repo)
        cmd.extend(["--natives", str(repo_root / "profiles" / "natives.1.0.2.1.json")])
        cmd.extend(["--patches", str(_abi_patches_path(repo_root))])
    if args.strict:
        cmd.append("--strict")
    if args.check:
        cmd.append("--check")
    if args.max_source_bytes is not None:
        cmd.extend(["--max-source-bytes", str(args.max_source_bytes)])
    if args.json:
        cmd.append("--json")

    proc = subprocess.run(cmd, check=False)
    return int(proc.returncode)


# ---------------------------------------------------------------------------
# test Subcommand (runs a Luau mod's tests offline with vise-mod-test)
# ---------------------------------------------------------------------------

MOD_TEST_EXE = "vise-mod-test.exe" if os.name == "nt" else "vise-mod-test"


def find_mod_test_runner(repo_root: Path, explicit: Optional[str] = None) -> Path:
    """Locate vise-mod-test: --runner, $VISE_MOD_TEST, a bundle's bin/, or the newest build."""
    chosen = explicit or os.environ.get("VISE_MOD_TEST")
    if chosen:
        path = Path(chosen).expanduser().resolve()
        if not path.is_file():
            raise CliError(f"vise-mod-test not found at '{path}'.")
        return path
    bundled = repo_root / "bin" / MOD_TEST_EXE
    if bundled.is_file():
        return bundled
    # A build folder at the top (build/, build-linux/) or one level down (build/luau-x64/),
    # with or without a configuration folder (Release/, Debug/).
    built = [
        p
        for pattern in (
            f"*/hosts/mod-test/{MOD_TEST_EXE}",
            f"*/hosts/mod-test/*/{MOD_TEST_EXE}",
            f"*/*/hosts/mod-test/{MOD_TEST_EXE}",
            f"*/*/hosts/mod-test/*/{MOD_TEST_EXE}",
        )
        for p in repo_root.glob(pattern)
        if p.is_file()
    ]
    if built:
        return max(built, key=lambda p: p.stat().st_mtime)
    on_path = shutil.which(MOD_TEST_EXE)
    if on_path:
        path = Path(on_path).resolve()
        if path.is_file():
            return path
    raise CliError(
        "vise-mod-test was not found. Build VISE with -DVISE_BUILD_LUAU_PLUGIN=ON "
        "(it is built next to the Luau plugin), or pass --runner <path>."
    )


def _snapshot_luau_tree(mod_dir: Path, tests_dir: Optional[Path] = None) -> Dict[str, Tuple[int, int]]:
    """Return {posix_path: (mtime_ns, size)} for all .luau files in mod_dir/tests_dir."""
    roots = [mod_dir]
    if tests_dir is not None and tests_dir.is_dir():
        try:
            tests_dir.relative_to(mod_dir)
        except ValueError:
            roots.append(tests_dir)
    snapshot: Dict[str, Tuple[int, int]] = {}
    for root in roots:
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if not d.startswith("."))
            for fname in sorted(filenames):
                if not fname.endswith(".luau"):
                    continue
                fpath = Path(dirpath) / fname
                try:
                    st = fpath.stat()
                except OSError:
                    continue
                snapshot[fpath.as_posix()] = (st.st_mtime_ns, st.st_size)
    return snapshot


def _run_mod_test_watch(
    cmd: List[str],
    mod_dir: Path,
    tests_dir: Optional[Path],
    poll_interval: float = 0.25,
    max_runs: Optional[int] = None,
) -> int:
    last_rc = 0
    runs = 0
    prev = _snapshot_luau_tree(mod_dir, tests_dir)
    try:
        while True:
            proc = subprocess.run(cmd, check=False)
            last_rc = int(proc.returncode)
            runs += 1
            if max_runs is not None and runs >= max_runs:
                return last_rc
            print("[watch] Waiting for .luau changes (Ctrl+C to stop)...", flush=True)
            while True:
                time.sleep(poll_interval)
                curr = _snapshot_luau_tree(mod_dir, tests_dir)
                if curr != prev:
                    prev = curr
                    print("\n[watch] Change detected; re-running tests...", flush=True)
                    break
    except KeyboardInterrupt:
        return last_rc


def cmd_test(args: argparse.Namespace) -> int:
    repo_root = discover_repo_root(args.repo)
    runner = find_mod_test_runner(repo_root, args.runner)
    mod_dir = Path(args.path).resolve()
    if not mod_dir.is_dir():
        raise CliError(f"Mod folder does not exist: '{mod_dir}'")

    cmd = [str(runner), str(mod_dir)]
    lib_dir = repo_root / "scripts" / "lib"
    if (lib_dir / "vise_test.luau").is_file():
        cmd.extend(["--lib", str(lib_dir)])
    natives = repo_root / "profiles" / "natives.1.0.2.1.json"
    if natives.is_file():
        cmd.extend(["--natives", str(natives)])
    tests_dir: Optional[Path] = None
    if args.tests:
        tests_dir = Path(args.tests).resolve()
        cmd.extend(["--tests", str(tests_dir)])
    if args.filter:
        cmd.extend(["--filter", args.filter])
    if args.seconds is not None:
        cmd.extend(["--seconds", str(args.seconds)])
    if args.verbose:
        cmd.append("--verbose")
    if args.keep:
        cmd.append("--keep")
    if getattr(args, "bail", False):
        cmd.append("--bail")
    if getattr(args, "list_tests", False):
        cmd.append("--list")
    if getattr(args, "json_out", None):
        json_arg = "-" if args.json_out == "-" else str(Path(args.json_out).resolve())
        cmd.extend(["--json", json_arg])
    if getattr(args, "junit_out", None):
        cmd.extend(["--junit", str(Path(args.junit_out).resolve())])

    if getattr(args, "watch", False):
        return _run_mod_test_watch(cmd, mod_dir, tests_dir)

    proc = subprocess.run(cmd, check=False)
    return int(proc.returncode)


# ---------------------------------------------------------------------------
# diff Subcommand (delegates to scripts/profile-diff.py)
# ---------------------------------------------------------------------------


def cmd_diff(args: argparse.Namespace) -> int:
    scripts_root = Path(__file__).resolve().parent
    diff_tool = scripts_root / "profile-diff.py"
    if not diff_tool.is_file():
        raise CliError(
            f"Profile diff script not found: '{diff_tool}'. "
            "Ensure scripts/profile-diff.py is present."
        )

    old_path = Path(args.old_profile)
    new_path = Path(args.new_profile)
    if not old_path.is_file():
        raise CliError(f"Old profile file not found: '{old_path}'")
    if not new_path.is_file():
        raise CliError(f"New profile file not found: '{new_path}'")

    cmd = [
        sys.executable,
        "-B",
        str(diff_tool),
        str(old_path),
        str(new_path),
        "--format",
        "json" if args.json else "markdown",
    ]
    if args.fail_on_breaking:
        cmd.append("--fail-on-breaking")
    if args.markdown_out:
        cmd.extend(["--markdown-out", args.markdown_out])
    if args.json_out:
        cmd.extend(["--json-out", args.json_out])

    if args.json:
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode == 1 and not proc.stdout.strip():
            err_msg = proc.stderr.strip() or "profile-diff failed"
            print(json.dumps({"error": err_msg}, indent=2))
            return 1
        if proc.stdout:
            sys.stdout.write(proc.stdout)
        if proc.stderr:
            sys.stderr.write(proc.stderr)
        return int(proc.returncode)

    proc = subprocess.run(cmd, check=False)
    return int(proc.returncode)


# ---------------------------------------------------------------------------
# new-mod Subcommand (delegates to create-vise-mod.ps1 / create-vise-mod.sh)
# ---------------------------------------------------------------------------


def _install_vscode_kit(out_dir: Path, vise_root: Optional[str]) -> List[str]:
    """Copy the VISE VS Code Modder Kit from sdk/vscode/ into <out_dir>/.vscode/."""
    candidates: List[Path] = []
    if vise_root:
        candidates.append(Path(vise_root) / "sdk" / "vscode")
    candidates.append(Path(__file__).resolve().parent.parent / "sdk" / "vscode")

    kit_src: Optional[Path] = None
    for cand in candidates:
        if cand.is_dir():
            kit_src = cand
            break
    if kit_src is None:
        raise CliError("VS Code Modder Kit directory 'sdk/vscode' not found.")

    resolved_root = kit_src.parent.parent.resolve()
    is_standalone_mod = out_dir.resolve() != resolved_root
    vise_root_posix = resolved_root.as_posix().rstrip("/")

    vscode_dir = out_dir / ".vscode"
    vscode_dir.mkdir(parents=True, exist_ok=True)

    copied: List[str] = []
    for filename in (
        "vise.ini.schema.json",
        "vise-luau.code-snippets",
        "vise-cpp.code-snippets",
    ):
        src_file = kit_src / filename
        if src_file.is_file():
            dst_file = vscode_dir / filename
            shutil.copy2(src_file, dst_file)
            copied.append(str(dst_file))

    tasks_src = kit_src / "tasks.json"
    if tasks_src.is_file():
        tasks_dst = vscode_dir / "tasks.json"
        if is_standalone_mod:
            tasks_doc = json.loads(tasks_src.read_text(encoding="utf-8"))
            for task in tasks_doc.get("tasks", []):
                if not isinstance(task, dict):
                    continue
                for key in ("command",):
                    val = task.get(key)
                    if isinstance(val, str) and val.startswith("${workspaceFolder}/build/"):
                        task[key] = f"{vise_root_posix}/{val[len('${workspaceFolder}/'):]}"
                for plat in ("windows", "linux", "osx"):
                    plat_cfg = task.get(plat)
                    if isinstance(plat_cfg, dict):
                        cmd_val = plat_cfg.get("command")
                        if isinstance(cmd_val, str) and cmd_val.startswith("${workspaceFolder}/build/"):
                            plat_cfg["command"] = f"{vise_root_posix}/{cmd_val[len('${workspaceFolder}/'):]}"
                args_list = task.get("args")
                if isinstance(args_list, list):
                    rewritten: List[Any] = []
                    for arg in args_list:
                        if arg == "${workspaceFolder}/scripts/vise-manage.py":
                            rewritten.append(f"{vise_root_posix}/scripts/vise-manage.py")
                        elif arg == "${workspaceFolder}/scripts":
                            rewritten.append("${workspaceFolder}")
                        else:
                            rewritten.append(arg)
                    task["args"] = rewritten
            tasks_dst.write_text(json.dumps(tasks_doc, indent=2) + "\n", encoding="utf-8")
        else:
            shutil.copy2(tasks_src, tasks_dst)
        copied.append(str(tasks_dst))

    recommended_settings = kit_src / "settings.recommended.json"
    target_settings = vscode_dir / "settings.json"
    if recommended_settings.is_file() and not target_settings.exists():
        if is_standalone_mod:
            settings_doc = json.loads(recommended_settings.read_text(encoding="utf-8"))
            defs = settings_doc.get("luau-lsp.types.definitionFiles")
            if isinstance(defs, list):
                settings_doc["luau-lsp.types.definitionFiles"] = [
                    f"{vise_root_posix}/sdk/luau/vise.d.luau" if item == "sdk/luau/vise.d.luau" else item
                    for item in defs
                ]
            target_settings.write_text(json.dumps(settings_doc, indent=2) + "\n", encoding="utf-8")
        else:
            shutil.copy2(recommended_settings, target_settings)
        copied.append(str(target_settings))

    return copied


def cmd_new_mod(args: argparse.Namespace) -> int:
    scripts_root = Path(__file__).resolve().parent
    ps1 = scripts_root / "create-vise-mod.ps1"
    sh = scripts_root / "create-vise-mod.sh"

    if os.name == "nt":
        if not ps1.is_file():
            raise CliError(f"Mod scaffolder not found: '{ps1}'")
        shell = shutil.which("pwsh") or shutil.which("powershell")
        if not shell:
            raise CliError("Neither 'pwsh' nor 'powershell' was found on PATH.")
        cmd = [
            shell,
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-File",
            str(ps1),
            "-Name",
            args.name,
            "-Language",
            args.template,
            "-OutDir",
            args.out,
        ]
        if args.author:
            cmd.extend(["-Author", args.author])
        if args.vise_root:
            cmd.extend(["-ViseRoot", args.vise_root])
        if args.force:
            cmd.append("-Force")
    else:
        if not sh.is_file():
            raise CliError(f"Mod scaffolder not found: '{sh}'")
        bash = shutil.which("bash")
        if not bash:
            raise CliError("'bash' was not found on PATH.")
        cmd = [
            bash,
            str(sh),
            "--name",
            args.name,
            "--lang",
            args.template,
            "--out",
            args.out,
        ]
        if args.author:
            cmd.extend(["--author", args.author])
        if args.vise_root:
            cmd.extend(["--vise-root", args.vise_root])
        if args.force:
            cmd.append("--force")

    proc = subprocess.run(cmd, check=False)
    rc = int(proc.returncode)
    if rc == 0 and getattr(args, "with_vscode", False):
        copied = _install_vscode_kit(Path(args.out), args.vise_root)
        print(f"Installed VS Code Modder Kit ({len(copied)} file(s)) into '{Path(args.out) / '.vscode'}'.")
    return rc


# ---------------------------------------------------------------------------
# mods Subcommand (Layer 1 Loose Overrides & Layer 2 Streaming Assets)
# ---------------------------------------------------------------------------


def _format_size_human(size_bytes: int) -> str:
    if size_bytes < 1024:
        return f"{size_bytes} B"
    if size_bytes < 1024 * 1024:
        return f"{size_bytes / 1024.0:.1f} KiB"
    return f"{size_bytes / (1024.0 * 1024.0):.2f} MiB"


def cmd_mods(args: argparse.Namespace) -> int:
    raw_target = _extract_runner_dir_arg(args)
    target_dir, requested_dir, redirected, _ = resolve_runner_dir(raw_target)
    mods_info = _scan_mods(target_dir)

    payload: Dict[str, Any] = {
        "schema": "vise.mods.v1",
        "target": str(target_dir),
        "requested_target": str(requested_dir),
        "redirected": redirected,
        "mods_dir": mods_info["mods_dir"],
        "stream_dir": mods_info["stream_dir"],
        "exists": mods_info["exists"],
        "summary": {
            "layer1_count": mods_info["layer1_count"],
            "layer1_mounts": mods_info["layer1_mounts"],
            "layer1_bytes": mods_info["layer1_bytes"],
            "layer1_long_paths": mods_info["layer1_long_paths"],
            "layer2_count": mods_info["layer2_count"],
            "layer2_bytes": mods_info["layer2_bytes"],
            "layer2_rsc8_valid": mods_info["layer2_rsc8_valid"],
            "layer2_non_rsc8": mods_info["layer2_non_rsc8"],
            "layer2_long_paths": mods_info["layer2_long_paths"],
            "skipped_stream_ignored": mods_info["skipped_stream_ignored"],
            "total_files": mods_info["total_files"],
            "total_bytes": mods_info["total_bytes"],
        },
        "layer1": mods_info["layer1"],
        "layer2": mods_info["layer2"],
    }

    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        print(f"VISE Mods Inventory - {target_dir}")
        if redirected:
            print(f"  (Auto-redirected from {requested_dir})")
        if not mods_info["exists"]:
            print("  mods/ directory not found (0 Layer 1 overrides, 0 Layer 2 stream assets).")
            return 0

        print()
        print(
            f"Layer 1 Loose Overrides ({mods_info['layer1_count']} file(s), "
            f"{_format_size_human(mods_info['layer1_bytes'])}):"
        )
        if not mods_info["layer1"]:
            print("  (none)")
        for item in mods_info["layer1"]:
            flags: List[str] = []
            if item["path_too_long"]:
                flags.append(f"PATH>{VFS_MAX_LOCAL_PATH_BYTES}B ({item['path_bytes']}B)")
            if item["is_symlink"]:
                flags.append("SYMLINK")
            flag_str = f" [{' | '.join(flags)}]" if flags else ""
            print(
                f"  {item['vfs_path']}  ({item['rel_path']}, {_format_size_human(item['size_bytes'])}){flag_str}"
            )

        print()
        print(
            f"Layer 2 Streaming Assets - mods/stream/ ({mods_info['layer2_count']} file(s), "
            f"{mods_info['layer2_rsc8_valid']} RSC8 valid, {mods_info['layer2_non_rsc8']} non-RSC8, "
            f"{_format_size_human(mods_info['layer2_bytes'])}):"
        )
        if not mods_info["layer2"]:
            print("  (none)")
        for item in mods_info["layer2"]:
            rsc_tag = "RSC8" if item["is_rsc8"] else f"NON-RSC8:{item['magic_hex'] or 'SHORT'}"
            flags = [rsc_tag]
            if item["path_too_long"]:
                flags.append(f"PATH>{VFS_MAX_LOCAL_PATH_BYTES}B ({item['path_bytes']}B)")
            if item["is_symlink"]:
                flags.append("SYMLINK")
            print(
                f"  {item['rel_path']}  ({_format_size_human(item['size_bytes'])}, {', '.join(flags)})"
            )

    return 0


# ---------------------------------------------------------------------------
# toggle Subcommand (xinput1_4.dll <-> xinput1_4.dll.off)
# ---------------------------------------------------------------------------


def cmd_toggle(args: argparse.Namespace) -> int:
    raw_target = _extract_runner_dir_arg(args)
    target_dir, requested_dir, redirected, _ = resolve_runner_dir(raw_target)

    active_path = target_dir / "xinput1_4.dll"
    off_path = target_dir / "xinput1_4.dll.off"
    core_path = target_dir / "vise_core.dll"

    has_active = active_path.is_file()
    has_off = off_path.is_file()
    has_core = core_path.is_file()

    def _current_state() -> str:
        if has_active and has_off:
            return "conflict"
        if has_active:
            return "on" if has_core else "non_vise"
        if has_off:
            return "off"
        return "missing"

    if args.status:
        state = _current_state()
        payload: Dict[str, Any] = {
            "schema": "vise.toggle.v1",
            "action": "status",
            "target": str(target_dir),
            "requested_target": str(requested_dir),
            "redirected": redirected,
            "state": state,
            "changed": False,
            "active_proxy_exists": has_active,
            "disabled_proxy_exists": has_off,
            "vise_core_exists": has_core,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            labels = {
                "on": "ON (xinput1_4.dll active)",
                "off": "OFF (xinput1_4.dll.off disabled)",
                "non_vise": "NON-VISE (xinput1_4.dll present without vise_core.dll)",
                "conflict": "CONFLICT (both xinput1_4.dll and xinput1_4.dll.off exist)",
                "missing": "MISSING (no xinput1_4.dll or xinput1_4.dll.off found)",
            }
            print(f"VISE Proxy Status ({target_dir}): {labels[state]}")
        return 0

    if args.off or args.on:
        for proxy_candidate in (active_path, off_path, core_path):
            if proxy_candidate.is_symlink():
                raise CliError(
                    f"Refusing to toggle symlinked proxy or core file: '{proxy_candidate}'."
                )

    if args.off:
        if not has_core:
            raise CliError(
                "Refusing to toggle xinput1_4.dll because vise_core.dll is absent "
                "(xinput1_4.dll may belong to another tool or runner)."
            )
        if has_active and has_off:
            raise CliError(
                "Both xinput1_4.dll and xinput1_4.dll.off exist; resolve the conflict manually before toggling off."
            )
        if has_off and not has_active:
            payload = {
                "schema": "vise.toggle.v1",
                "action": "off",
                "target": str(target_dir),
                "requested_target": str(requested_dir),
                "redirected": redirected,
                "state": "off",
                "changed": False,
                "active_proxy_exists": False,
                "disabled_proxy_exists": True,
                "vise_core_exists": True,
            }
            if args.json:
                print(json.dumps(payload, indent=2))
            else:
                print(f"VISE is already OFF ({off_path}).")
            return 0
        if not has_active:
            raise CliError(f"No xinput1_4.dll found in '{target_dir}' to disable.")

        active_path.rename(off_path)
        payload = {
            "schema": "vise.toggle.v1",
            "action": "off",
            "target": str(target_dir),
            "requested_target": str(requested_dir),
            "redirected": redirected,
            "state": "off",
            "changed": True,
            "from": str(active_path),
            "to": str(off_path),
            "active_proxy_exists": False,
            "disabled_proxy_exists": True,
            "vise_core_exists": True,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"VISE toggled OFF: {active_path.name} -> {off_path.name} ({target_dir})")
        return 0

    if args.on:
        if not has_core:
            raise CliError(
                "Refusing to enable VISE proxy because vise_core.dll is absent "
                "(will not clobber or activate without a VISE installation)."
            )
        if has_active and has_off:
            raise CliError(
                "Refusing to clobber existing xinput1_4.dll while xinput1_4.dll.off is also present; "
                "back up or remove xinput1_4.dll first."
            )
        if has_active and not has_off:
            payload = {
                "schema": "vise.toggle.v1",
                "action": "on",
                "target": str(target_dir),
                "requested_target": str(requested_dir),
                "redirected": redirected,
                "state": "on",
                "changed": False,
                "active_proxy_exists": True,
                "disabled_proxy_exists": False,
                "vise_core_exists": True,
            }
            if args.json:
                print(json.dumps(payload, indent=2))
            else:
                print(f"VISE is already ON ({active_path}).")
            return 0
        if not has_off:
            raise CliError(f"No xinput1_4.dll.off found in '{target_dir}' to enable.")

        off_path.rename(active_path)
        payload = {
            "schema": "vise.toggle.v1",
            "action": "on",
            "target": str(target_dir),
            "requested_target": str(requested_dir),
            "redirected": redirected,
            "state": "on",
            "changed": True,
            "from": str(off_path),
            "to": str(active_path),
            "active_proxy_exists": True,
            "disabled_proxy_exists": False,
            "vise_core_exists": True,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"VISE toggled ON: {off_path.name} -> {active_path.name} ({target_dir})")
        return 0

    raise CliError("Specify one of --on, --off, or --status.")


# ---------------------------------------------------------------------------
# mnk Subcommand (plugins/vise-mnk.ini reader & writer)
# ---------------------------------------------------------------------------


def _inspect_plugin_user_configs(plugins_dir: Path) -> Dict[str, Any]:
    """Validate optional plugins/vise-mnk.ini and plugins/vise-menu-settings.json if present."""
    mnk_path = plugins_dir / "vise-mnk.ini"
    mnk_info: Dict[str, Any] = {
        "path": str(mnk_path),
        "exists": mnk_path.is_file(),
        "ok": True,
        "values": dict(MNK_DEFAULTS),
        "errors": [],
        "warnings": [],
        "clamped": [],
    }
    if mnk_path.is_file():
        try:
            raw_text = mnk_path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            mnk_info["ok"] = False
            mnk_info["errors"].append(f"could not read UTF-8 text: {exc}")
        else:
            if raw_text.startswith("\ufeff"):
                raw_text = raw_text[1:]
            cfg = dict(MNK_DEFAULTS)
            bool_keys = {
                "enabled": "enabled",
                "mouse_look_on_start": "mouse_look_on_start",
                "invert_y": "invert_y",
                "mouse_wheel_enabled": "mouse_wheel_enabled",
                "wheel_dpad": "mouse_wheel_enabled",
            }
            float_keys = {
                "sensitivity": "sensitivity",
                "aim_sens_mult": "aim_sens_mult",
                "aim_sensitivity": "aim_sens_mult",
                "deadzone_comp": "deadzone_comp",
                "mouse_smoothing": "mouse_smoothing",
                "walk_scale": "walk_scale",
            }
            for lineno, raw_line in enumerate(raw_text.splitlines(), start=1):
                line = _strip_inline_comment(raw_line)
                if not line:
                    continue
                if line.startswith("[") and line.endswith("]"):
                    continue
                if "=" not in line:
                    mnk_info["warnings"].append(f"line {lineno}: missing '=' separator")
                    continue
                raw_k, raw_v = line.split("=", 1)
                key = raw_k.strip().lower()
                val = raw_v.strip()
                if not key:
                    mnk_info["warnings"].append(f"line {lineno}: empty key")
                    continue
                if key in bool_keys:
                    low_v = val.lower()
                    if low_v in ("1", "true", "yes", "on"):
                        cfg[bool_keys[key]] = True
                    elif low_v in ("0", "false", "no", "off"):
                        cfg[bool_keys[key]] = False
                    else:
                        mnk_info["ok"] = False
                        mnk_info["errors"].append(
                            f"line {lineno}: invalid boolean '{val}' for '{key}'"
                        )
                elif key in float_keys:
                    norm_key = float_keys[key]
                    try:
                        parsed_f = float(val)
                    except ValueError:
                        mnk_info["ok"] = False
                        mnk_info["errors"].append(
                            f"line {lineno}: invalid number '{val}' for '{key}'"
                        )
                        continue
                    if not math.isfinite(parsed_f):
                        mnk_info["ok"] = False
                        mnk_info["errors"].append(
                            f"line {lineno}: non-finite number '{val}' for '{key}'"
                        )
                        continue
                    min_v, max_v = MNK_FLOAT_BOUNDS[norm_key]
                    clamped_f = round(max(min_v, min(max_v, parsed_f)), 2)
                    cfg[norm_key] = clamped_f
                    if parsed_f < min_v or parsed_f > max_v:
                        mnk_info["clamped"].append(
                            {
                                "key": norm_key,
                                "configured": parsed_f,
                                "clamped": clamped_f,
                                "min": min_v,
                                "max": max_v,
                            }
                        )
                else:
                    mnk_info["warnings"].append(f"line {lineno}: unknown key '{key}'")
            mnk_info["values"] = cfg

    menu_path = plugins_dir / "vise-menu-settings.json"
    menu_info: Dict[str, Any] = {
        "path": str(menu_path),
        "exists": menu_path.is_file(),
        "ok": True,
        "error": None,
    }
    if menu_path.is_file():
        try:
            data = json.loads(menu_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            menu_info["ok"] = False
            menu_info["error"] = str(exc)
        else:
            if not isinstance(data, dict):
                menu_info["ok"] = False
                menu_info["error"] = "expected top-level JSON object"

    locales_dir = plugins_dir / "locales"
    locales_info: Dict[str, Any] = {
        "path": str(locales_dir),
        "exists": locales_dir.is_dir(),
        "files": [],
        "invalid": [],
    }
    if locales_dir.is_dir():
        try:
            locale_entries = sorted(locales_dir.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            locale_entries = []
        for entry in locale_entries:
            if not entry.is_file() or entry.suffix.lower() != ".json":
                continue
            locales_info["files"].append(entry.name)
            try:
                loc_data = json.loads(entry.read_text(encoding="utf-8"))
            except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
                locales_info["invalid"].append(
                    {"name": entry.name, "path": str(entry), "error": str(exc)}
                )
            else:
                if not isinstance(loc_data, dict):
                    locales_info["invalid"].append(
                        {
                            "name": entry.name,
                            "path": str(entry),
                            "error": "expected top-level JSON object",
                        }
                    )

    return {
        "vise_mnk_ini": mnk_info,
        "vise_menu_settings_json": menu_info,
        "locales": locales_info,
    }


def _parse_mnk_bool(raw: str, *, flag_name: Optional[str] = None, fallback: Optional[bool] = None) -> bool:
    low = raw.strip().lower()
    if low in ("1", "true", "yes", "on"):
        return True
    if low in ("0", "false", "no", "off"):
        return False
    if fallback is not None:
        return fallback
    label = f" for {flag_name}" if flag_name else ""
    raise CliError(f"Invalid boolean value '{raw}'{label}: expected true or false.")


def _clamp_mnk_float(key: str, val: float) -> Tuple[float, bool]:
    min_v, max_v = MNK_FLOAT_BOUNDS[key]
    if not math.isfinite(val):
        raise CliError(f"Invalid non-finite float value for '{key}'.")
    clamped = max(min_v, min(max_v, val))
    return round(clamped, 2), (clamped != val)


def _parse_mnk_ini_text(text: str) -> Dict[str, Any]:
    """Parse plugins/vise-mnk.ini matching plugins/vise-mnk/src/mnk_config.hpp."""
    if text.startswith("\ufeff"):
        text = text[1:]
    cfg = dict(MNK_DEFAULTS)
    for raw_line in text.splitlines():
        line = _strip_inline_comment(raw_line)
        if not line or line.startswith("[") or "=" not in line:
            continue
        raw_k, raw_v = line.split("=", 1)
        key = raw_k.strip().lower()
        val = raw_v.strip()
        if not key or not val:
            continue

        if key == "enabled":
            cfg["enabled"] = _parse_mnk_bool(val, fallback=cfg["enabled"])
        elif key == "mouse_look_on_start":
            cfg["mouse_look_on_start"] = _parse_mnk_bool(val, fallback=cfg["mouse_look_on_start"])
        elif key == "invert_y":
            cfg["invert_y"] = _parse_mnk_bool(val, fallback=cfg["invert_y"])
        elif key in ("mouse_wheel_enabled", "wheel_dpad"):
            cfg["mouse_wheel_enabled"] = _parse_mnk_bool(val, fallback=cfg["mouse_wheel_enabled"])
        elif key in ("sensitivity", "aim_sens_mult", "aim_sensitivity", "deadzone_comp", "mouse_smoothing", "walk_scale"):
            norm_key = "aim_sens_mult" if key == "aim_sensitivity" else key
            try:
                parsed_f = float(val)
            except ValueError:
                continue
            if math.isfinite(parsed_f):
                min_v, max_v = MNK_FLOAT_BOUNDS[norm_key]
                cfg[norm_key] = round(max(min_v, min(max_v, parsed_f)), 2)
    return cfg


def _serialize_mnk_ini(cfg: Dict[str, Any]) -> str:
    """Serialize plugins/vise-mnk.ini matching plugins/vise-mnk/src/mnk_config.hpp."""
    clamped_cfg = dict(cfg)
    for key, (min_v, max_v) in MNK_FLOAT_BOUNDS.items():
        val = float(clamped_cfg.get(key, MNK_DEFAULTS[key]))
        if not math.isfinite(val):
            val = float(MNK_DEFAULTS[key])
        clamped_cfg[key] = max(min_v, min(max_v, val))

    lines = [
        "# VISE Universal PC Mouse & Keyboard Plugin (vise-mnk.asi)",
        "[vise-mnk]",
        f"enabled = {'1' if clamped_cfg['enabled'] else '0'}",
        f"mouse_look_on_start = {'1' if clamped_cfg['mouse_look_on_start'] else '0'}",
        f"sensitivity = {clamped_cfg['sensitivity']:.2f}",
        f"aim_sens_mult = {clamped_cfg['aim_sens_mult']:.2f}",
        f"deadzone_comp = {clamped_cfg['deadzone_comp']:.2f}",
        f"mouse_smoothing = {clamped_cfg['mouse_smoothing']:.2f}",
        f"invert_y = {'1' if clamped_cfg['invert_y'] else '0'}",
        f"walk_scale = {clamped_cfg['walk_scale']:.2f}",
        f"mouse_wheel_enabled = {'1' if clamped_cfg['mouse_wheel_enabled'] else '0'}",
    ]
    return "\n".join(lines) + "\n"


def cmd_mnk(args: argparse.Namespace) -> int:
    raw_target = _extract_runner_dir_arg(args)
    target_dir, requested_dir, redirected, _ = resolve_runner_dir(raw_target)
    plugins_dir, _ = _resolve_managed_dirs(target_dir, "plugins_dir", "plugins")
    ini_path = ensure_safe_write_target(plugins_dir, plugins_dir / "vise-mnk.ini")

    file_exists = ini_path.is_file()
    if file_exists:
        cfg = _parse_mnk_ini_text(ini_path.read_text(encoding="utf-8", errors="replace"))
    else:
        cfg = dict(MNK_DEFAULTS)

    clamped_notes: List[Dict[str, Any]] = []
    updated = False

    if args.enable:
        cfg["enabled"] = True
        updated = True
    elif args.disable:
        cfg["enabled"] = False
        updated = True

    float_flag_map = (
        ("sens", "sensitivity"),
        ("aim_sens", "aim_sens_mult"),
        ("deadzone", "deadzone_comp"),
        ("smoothing", "mouse_smoothing"),
        ("walk_scale", "walk_scale"),
    )
    for attr_name, cfg_key in float_flag_map:
        raw_val = getattr(args, attr_name, None)
        if raw_val is not None:
            clamped_val, was_clamped = _clamp_mnk_float(cfg_key, float(raw_val))
            cfg[cfg_key] = clamped_val
            updated = True
            if was_clamped:
                min_v, max_v = MNK_FLOAT_BOUNDS[cfg_key]
                clamped_notes.append(
                    {
                        "key": cfg_key,
                        "requested": float(raw_val),
                        "clamped": clamped_val,
                        "min": min_v,
                        "max": max_v,
                    }
                )

    if args.invert_y is not None:
        cfg["invert_y"] = _parse_mnk_bool(args.invert_y, flag_name="--invert-y")
        updated = True
    if args.mouse_look_on_start is not None:
        cfg["mouse_look_on_start"] = _parse_mnk_bool(
            args.mouse_look_on_start, flag_name="--mouse-look-on-start"
        )
        updated = True
    if args.mouse_wheel is not None:
        cfg["mouse_wheel_enabled"] = _parse_mnk_bool(
            args.mouse_wheel, flag_name="--mouse-wheel"
        )
        updated = True

    if updated:
        ini_path.parent.mkdir(parents=True, exist_ok=True)
        ini_path.write_text(_serialize_mnk_ini(cfg), encoding="utf-8")
        file_exists = True

    payload: Dict[str, Any] = {
        "schema": "vise.mnk.v1",
        "target": str(target_dir),
        "requested_target": str(requested_dir),
        "redirected": redirected,
        "config_path": str(ini_path),
        "file_exists": file_exists,
        "updated": updated,
        "config": cfg,
        "clamped": clamped_notes,
        "bounds": {k: {"min": v[0], "max": v[1]} for k, v in MNK_FLOAT_BOUNDS.items()},
    }

    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        status_note = "updated" if updated else ("loaded" if file_exists else "defaults (file not yet created)")
        print(f"VISE Mouse & Keyboard Config ({status_note}) - {ini_path}")
        print(f"  enabled             : {'true' if cfg['enabled'] else 'false'}")
        print(f"  sensitivity         : {cfg['sensitivity']:.2f}  [0.10..5.00]")
        print(f"  aim_sens_mult       : {cfg['aim_sens_mult']:.2f}  [0.15..1.50]")
        print(f"  deadzone_comp       : {cfg['deadzone_comp']:.2f}  [0.00..0.35]")
        print(f"  mouse_smoothing     : {cfg['mouse_smoothing']:.2f}  [0.00..0.80]")
        print(f"  invert_y            : {'true' if cfg['invert_y'] else 'false'}")
        print(f"  walk_scale          : {cfg['walk_scale']:.2f}  [0.20..0.80]")
        print(f"  mouse_look_on_start : {'true' if cfg['mouse_look_on_start'] else 'false'}")
        print(f"  mouse_wheel_enabled : {'true' if cfg['mouse_wheel_enabled'] else 'false'}")
        for note in clamped_notes:
            print(
                f"  [CLAMPED] {note['key']}: requested {note['requested']} -> "
                f"{note['clamped']:.2f} (valid range [{note['min']:.2f}, {note['max']:.2f}])"
            )

    return 0


# ---------------------------------------------------------------------------
# CLI Argument Parser
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="vise-manage",
        description="VISE One-Command Installer, Diagnostics Doctor & Mod Manager CLI.",
    )
    parser.add_argument("--version", action="version", version=f"vise-manage {CLI_VERSION}")
    sub = parser.add_subparsers(dest="command", required=True)

    # install
    p_install = sub.add_parser(
        "install",
        help="Install or update VISE runtime, profiles, plugins, and config into a runner directory.",
    )
    p_install.add_argument("--target", help="Runner directory. If omitted, detect a Windows runner or launcher build.")
    p_install.add_argument(
        "--no-trainer", "--without-menu",
        action="store_true",
        help="Skip copying the built-in F4 trainer plugin. An existing trainer is kept.",
    )
    p_install.add_argument(
        "--bundle",
        default=None,
        help="Path to VISE runner bundle directory, .zip, or .tar.gz (auto-discovered if omitted).",
    )
    p_install.add_argument(
        "--platform",
        choices=("auto", "windows", "linux"),
        default="auto",
        help="Target platform (default: auto).",
    )
    p_install.add_argument(
        "--dry-run",
        action="store_true",
        help="Preview planned file operations without modifying the filesystem.",
    )
    p_install.add_argument(
        "--force-config",
        action="store_true",
        help="Overwrite existing vise.ini using the current defaults.",
    )
    p_install.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_install.set_defaults(func=cmd_install)

    # uninstall
    p_uninstall = sub.add_parser(
        "uninstall",
        help="Remove the files the installer wrote, keeping anything changed since.",
    )
    p_uninstall.add_argument("--target", required=True, help="Runner directory VISE was installed into.")
    p_uninstall.add_argument("--dry-run", action="store_true", help="List what would happen and change nothing.")
    p_uninstall.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_uninstall.set_defaults(func=cmd_uninstall)

    # doctor
    p_doctor = sub.add_parser(
        "doctor",
        help="Run comprehensive health checks on a VISE runner installation and vise.log.",
    )
    p_doctor.add_argument(
        "runner_dir",
        nargs="?",
        default=None,
        help="Target runner directory to inspect (auto-redirects <root> -> <root>/bin when applicable).",
    )
    p_doctor.add_argument(
        "--target",
        dest="target_opt",
        default=None,
        help="Target runner directory to inspect (alias for positional runner_dir).",
    )
    p_doctor.add_argument(
        "--platform",
        choices=("auto", "windows", "linux"),
        default="auto",
        help="Runner platform (default: auto).",
    )
    p_doctor.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_doctor.set_defaults(func=cmd_doctor)

    # mods
    p_mods = sub.add_parser(
        "mods",
        help="List Layer 1 loose overrides (mods/<mount>/) and Layer 2 streaming assets (mods/stream/).",
    )
    p_mods.add_argument(
        "runner_dir",
        nargs="?",
        default=None,
        help="Target runner directory (auto-redirects <root> -> <root>/bin when applicable).",
    )
    p_mods.add_argument(
        "--target",
        dest="target_opt",
        default=None,
        help="Target runner directory (alias for positional runner_dir).",
    )
    p_mods.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_mods.set_defaults(func=cmd_mods)

    # toggle
    p_toggle = sub.add_parser(
        "toggle",
        help="Cleanly enable, disable, or inspect the VISE proxy (xinput1_4.dll <-> xinput1_4.dll.off).",
    )
    p_toggle.add_argument(
        "runner_dir",
        nargs="?",
        default=None,
        help="Target runner directory (auto-redirects <root> -> <root>/bin when applicable).",
    )
    p_toggle.add_argument(
        "--target",
        dest="target_opt",
        default=None,
        help="Target runner directory (alias for positional runner_dir).",
    )
    toggle_grp = p_toggle.add_mutually_exclusive_group(required=True)
    toggle_grp.add_argument("--on", action="store_true", help="Enable VISE proxy (xinput1_4.dll.off -> xinput1_4.dll).")
    toggle_grp.add_argument("--off", action="store_true", help="Disable VISE proxy (xinput1_4.dll -> xinput1_4.dll.off).")
    toggle_grp.add_argument("--status", action="store_true", help="Inspect current VISE proxy toggle state.")
    p_toggle.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_toggle.set_defaults(func=cmd_toggle)

    # mnk
    p_mnk = sub.add_parser(
        "mnk",
        help="Read or update plugins/vise-mnk.ini for the PC Mouse & Keyboard plugin.",
    )
    p_mnk.add_argument(
        "runner_dir",
        nargs="?",
        default=None,
        help="Target runner directory (auto-redirects <root> -> <root>/bin when applicable).",
    )
    p_mnk.add_argument(
        "--target",
        dest="target_opt",
        default=None,
        help="Target runner directory (alias for positional runner_dir).",
    )
    mnk_en_grp = p_mnk.add_mutually_exclusive_group(required=False)
    mnk_en_grp.add_argument("--enable", action="store_true", help="Enable vise-mnk plugin (enabled = 1).")
    mnk_en_grp.add_argument("--disable", action="store_true", help="Disable vise-mnk plugin (enabled = 0).")
    p_mnk.add_argument("--sens", type=float, default=None, help="Camera sensitivity [0.10..5.00].")
    p_mnk.add_argument("--aim-sens", dest="aim_sens", type=float, default=None, help="Aim sensitivity multiplier [0.15..1.50].")
    p_mnk.add_argument("--deadzone", type=float, default=None, help="Deadzone compensation [0.00..0.35].")
    p_mnk.add_argument("--invert-y", dest="invert_y", default=None, help="Invert mouse Y axis (true|false).")
    p_mnk.add_argument("--smoothing", type=float, default=None, help="Mouse smoothing [0.00..0.80].")
    p_mnk.add_argument("--walk-scale", dest="walk_scale", type=float, default=None, help="Walk stick scale [0.20..0.80].")
    p_mnk.add_argument("--mouse-look-on-start", dest="mouse_look_on_start", default=None, help="Start with mouse look enabled (true|false).")
    p_mnk.add_argument("--mouse-wheel", dest="mouse_wheel", default=None, help="Enable mouse wheel D-pad mapping (true|false).")
    p_mnk.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_mnk.set_defaults(func=cmd_mnk)

    # plugins
    p_plugins = sub.add_parser(
        "plugins",
        help="List, enable, or disable native VISE plugins (.asi / .so).",
    )
    p_plugins.add_argument("action", choices=("list", "enable", "disable"), help="Plugin action.")
    p_plugins.add_argument("name", nargs="?", default=None, help="Plugin filename or stem (for enable/disable).")
    p_plugins.add_argument("--target", required=True, help="Target runner directory.")
    p_plugins.add_argument("--force", action="store_true", help="Overwrite if destination already exists.")
    p_plugins.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_plugins.set_defaults(func=cmd_plugins)

    # scripts
    p_scripts = sub.add_parser(
        "scripts",
        help="List, enable, or disable Luau scripts (.luau).",
    )
    p_scripts.add_argument("action", choices=("list", "enable", "disable"), help="Script action.")
    p_scripts.add_argument("name", nargs="?", default=None, help="Script filename or stem (for enable/disable).")
    p_scripts.add_argument("--target", required=True, help="Target runner directory.")
    p_scripts.add_argument("--force", action="store_true", help="Overwrite if destination already exists.")
    p_scripts.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_scripts.set_defaults(func=cmd_scripts)

    # new-mod
    p_new = sub.add_parser(
        "new-mod",
        help="Scaffold a new C++20, C11, or Luau VISE mod project.",
    )
    p_new.add_argument("name", help="Mod display name (e.g. MyCoolMod).")
    p_new.add_argument(
        "--template",
        "--lang",
        dest="template",
        choices=("cpp", "c", "luau"),
        required=True,
        help="Mod template language.",
    )
    p_new.add_argument("--out", "--out-dir", dest="out", required=True, help="Output directory.")
    p_new.add_argument("--author", default=None, help="Author name embedded in plugin metadata.")
    p_new.add_argument("--vise-root", default=None, help="Optional path to VISE repository or SDK root.")
    p_new.add_argument(
        "--with-vscode",
        action="store_true",
        help="Copy the VISE VS Code Modder Kit (tasks, vise.ini schema, snippets, settings) into .vscode/.",
    )
    p_new.add_argument("--force", action="store_true", help="Allow writing into a non-empty directory.")
    p_new.set_defaults(func=cmd_new_mod)

    # lookup
    p_lookup = sub.add_parser(
        "lookup",
        help="Instant offline search across VISE 1.0.2.1 natives, vehicles, weapons, explosions, radio, and mods.",
    )
    p_lookup.add_argument(
        "query",
        help="Search term, native name, numeric ID, or 0x... hash.",
    )
    p_lookup.add_argument(
        "--kind",
        choices=LOOKUP_KINDS,
        default="all",
        help="Filter dataset category (default: all).",
    )
    p_lookup.add_argument(
        "--limit",
        type=int,
        default=25,
        help="Maximum number of results to display (default: 25).",
    )
    p_lookup.add_argument(
        "--repo",
        default=None,
        help="Path to VISE repository root (auto-discovered if omitted).",
    )
    p_lookup.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_lookup.set_defaults(func=cmd_lookup)

    # validate
    p_validate = sub.add_parser(
        "validate",
        help="Validate .luau mod script(s) or a scripts/ folder against 1.0.2.1 native & ABI profiles.",
    )
    p_validate.add_argument(
        "paths",
        nargs="*",
        default=None,
        help="One or more .luau files or directories to validate (default: scripts/).",
    )
    p_validate.add_argument(
        "--strict",
        action="store_true",
        help="Treat warnings as validation failures (exit code 1).",
    )
    p_validate.add_argument(
        "--check",
        action="store_true",
        help="Concise CI check mode.",
    )
    p_validate.add_argument(
        "--repo",
        default=None,
        help="Optional path to VISE repository root for native & ABI profiles.",
    )
    p_validate.add_argument(
        "--max-source-bytes",
        type=int,
        default=None,
        metavar="N",
        help="Source size limit to check against: the max_source_bytes value from vise.ini (default: 262144).",
    )
    p_validate.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_validate.set_defaults(func=cmd_validate)

    # test
    p_test = sub.add_parser(
        "test",
        help="Run a Luau mod's tests (tests/*.test.luau) offline against a fake game.",
    )
    p_test.add_argument("path", nargs="?", default=".", help="The mod's scripts folder (default: current folder).")
    p_test.add_argument("--tests", default=None, help="Folder with the *.test.luau files (default: <path>/tests).")
    p_test.add_argument("--filter", default=None, help="Only report tests whose name contains this text.")
    p_test.add_argument(
        "--seconds",
        type=float,
        default=None,
        help="Game seconds each test file may run before it counts as stuck (default: 120).",
    )
    p_test.add_argument("--verbose", action="store_true", help="Also print the scripts' vise.log lines.")
    p_test.add_argument("--keep", action="store_true", help="Keep each test's temporary copy of the mod.")
    p_test.add_argument("--bail", action="store_true", help="Stop after the first failing test file.")
    p_test.add_argument("--list", dest="list_tests", action="store_true", help="List discovered test files without running them.")
    p_test.add_argument("--json", dest="json_out", default=None, help="Write JSON test report to <path> (or '-' for stdout).")
    p_test.add_argument("--junit", dest="junit_out", default=None, help="Write JUnit XML test report to <path>.")
    p_test.add_argument("--watch", action="store_true", help="Re-run tests automatically when .luau files change.")
    p_test.add_argument("--runner", default=None, help="Path to vise-mod-test (default: found in the VISE build).")
    p_test.add_argument("--repo", default=None, help="Optional path to the VISE repository or bundle root.")
    p_test.set_defaults(func=cmd_test)

    # diff
    p_diff = sub.add_parser(
        "diff",
        help="Diff two GTA VI build profiles or native-map profiles (delegates to scripts/profile-diff.py).",
    )
    p_diff.add_argument("old_profile", help="Baseline/old profile JSON path.")
    p_diff.add_argument("new_profile", help="Candidate/new profile JSON path.")
    p_diff.add_argument(
        "--fail-on-breaking",
        action="store_true",
        help="Exit with code 2 if any breaking ABI or profile changes are detected.",
    )
    p_diff.add_argument(
        "--markdown-out",
        default=None,
        help="Optional path to also write a Markdown diff report.",
    )
    p_diff.add_argument(
        "--json-out",
        default=None,
        help="Optional path to also write a JSON diff report.",
    )
    p_diff.add_argument("--json", action="store_true", help="Output machine-readable JSON.")
    p_diff.set_defaults(func=cmd_diff)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except (CliError, OSError) as exc:
        if getattr(args, "json", False):
            print(json.dumps({"error": str(exc)}))
        else:
            print(f"Error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
